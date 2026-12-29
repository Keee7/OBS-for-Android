#!/usr/bin/env python3
"""Host C++17 (-Wall -Wextra -Werror) unit tests for OBSAndroidUpdateCoalescer.

Directly compiles against obs-studio/frontend/utility/OBSAndroidUpdateCoalescer.hpp
with -DOBS_UPDATE_COALESCER_LOGIC_ONLY (no Qt/Android headers) and verifies:
  1. Policy::Immediate: synchronous execution on every request, zero timers/VSync armed.
  2. Policy::FrameAligned: 20 burst requests -> 1 VSync subscribe -> 1 callback on tick
     -> immediate unsubscribe (0 subscriptions left!), plus 8ms fallback when VSync absent.
  3. Policy::LatestOnly: 10 burst requests with different payloads -> 1 queued flush
     delivering ONLY the 10th payload.
  4. Policy::Throttled: 50 rapid requests over 250ms with 66ms interval -> strictly
     <= ceil(250/66)+1 calls, trailing latest update always delivered, timer stopped
     completely when quiet, leading edge restored after cooldown.
  5. Policy::Debounced: continuous requests every 20ms with 100ms debounce -> 0 fires
     during burst, exactly 1 fire 100ms after last request.
  6. Re-entrancy: calling request() from inside callback in FrameAligned, LatestOnly,
     Throttled, Debounced (and Immediate) cleanly schedules a follow-up without infinite
     recursion or lost updates.
  7. cancel(), flushNow(), stale callback suppression, destroyed-target safety, and
     self-destruction inside callback safety.
"""
from __future__ import annotations

import glob
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
UTILITY_DIR = ROOT / "obs-studio" / "frontend" / "utility"
HEADER_PATH = UTILITY_DIR / "OBSAndroidUpdateCoalescer.hpp"


def find_compiler() -> str | None:
    env_cxx = os.environ.get("CXX")
    if env_cxx:
        if Path(env_cxx).is_file():
            return env_cxx
        hit = shutil.which(env_cxx)
        if hit:
            return hit
    for name in ("clang++", "g++", "c++"):
        hit = shutil.which(name)
        if hit:
            return hit
    for directory in (Path("C:/msys64/clang64/bin"), Path("C:/msys64/ucrt64/bin")):
        for name in ("clang++.exe", "g++.exe"):
            for hit in sorted(glob.glob(str(directory / name))):
                return hit
    return None


TEST_CPP = r"""
#define OBS_UPDATE_COALESCER_LOGIC_ONLY
#include "OBSAndroidUpdateCoalescer.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <vector>

using namespace obs_android_coalescer;

static int g_failures = 0;

#define CHECK(cond, msg)                                                                       \
	do {                                                                                   \
		if (!(cond)) {                                                                 \
			std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
			g_failures++;                                                          \
		}                                                                              \
	} while (0)

struct MockScheduler {
	int64_t nowMs = 0;
	bool targetAlive = true;
	bool vsyncAvailable = true;

	// Timer state
	bool timerActive = false;
	int64_t timerFireAtMs = 0;
	std::function<void()> timerCb;
	int timerStartCount = 0;
	int timerStopCount = 0;

	// Queued event loop
	std::deque<std::function<void()>> queued;
	int postQueuedCount = 0;

	// VSync subscriptions
	uint64_t nextVsyncId = 1;
	std::map<uint64_t, VsyncCallback> vsyncSubs;
	int vsyncSubscribeCount = 0;
	int vsyncUnsubscribeCount = 0;

	SchedulerBackend makeBackend()
	{
		SchedulerBackend b;
		b.nowMs = [this]() -> int64_t { return nowMs; };
		b.startTimer = [this](int64_t delayMs, std::function<void()> cb) {
			timerActive = true;
			timerFireAtMs = nowMs + (delayMs < 0 ? 0 : delayMs);
			timerCb = std::move(cb);
			timerStartCount++;
		};
		b.stopTimer = [this]() {
			if (timerActive) {
				timerActive = false;
				timerCb = nullptr;
				timerStopCount++;
			}
		};
		b.postQueued = [this](std::function<void()> cb) {
			queued.push_back(std::move(cb));
			postQueuedCount++;
		};
		b.subscribeVsync = [this](VsyncCallback cb) -> uint64_t {
			if (!vsyncAvailable)
				return 0;
			const uint64_t id = nextVsyncId++;
			vsyncSubs[id] = std::move(cb);
			vsyncSubscribeCount++;
			return id;
		};
		b.unsubscribeVsync = [this](uint64_t id) {
			auto it = vsyncSubs.find(id);
			if (it != vsyncSubs.end()) {
				vsyncSubs.erase(it);
				vsyncUnsubscribeCount++;
			}
		};
		b.isAlive = [this]() -> bool { return targetAlive; };
		return b;
	}

	// Advance mock clock to targetMs, firing any due timers in chronological order.
	void advanceTo(int64_t targetMs)
	{
		while (timerActive && timerFireAtMs <= targetMs) {
			nowMs = timerFireAtMs;
			auto cb = std::move(timerCb);
			timerActive = false;
			timerCb = nullptr;
			if (cb)
				cb();
		}
		if (targetMs > nowMs)
			nowMs = targetMs;
	}

	// Drain one wave of currently queued tasks (tasks posted during drain stay for next wave).
	int drainQueuedWave()
	{
		const size_t n = queued.size();
		int ran = 0;
		for (size_t i = 0; i < n; ++i) {
			auto cb = std::move(queued.front());
			queued.pop_front();
			if (cb)
				cb();
			ran++;
		}
		return ran;
	}

	// Fire a single VSync tick to all currently subscribed callbacks.
	int fireVsyncTick(int64_t frameTimeNs)
	{
		// Snapshot subscriptions so callbacks can safely unsubscribe/re-subscribe.
		std::vector<std::pair<uint64_t, VsyncCallback>> snapshot;
		snapshot.reserve(vsyncSubs.size());
		for (const auto &kv : vsyncSubs) {
			snapshot.push_back(kv);
		}
		int delivered = 0;
		for (auto &entry : snapshot) {
			if (vsyncSubs.find(entry.first) != vsyncSubs.end() && entry.second) {
				entry.second(frameTimeNs);
				delivered++;
			}
		}
		return delivered;
	}
};

static void testImmediatePolicy()
{
	MockScheduler sched;
	std::vector<int> executed;
	int defaultCalls = 0;

	CoalescerCore c(Policy::Immediate, 66, sched.makeBackend(), [&]() { defaultCalls++; });

	c.request();
	c.request([&]() { executed.push_back(1); });
	c.request([&]() { executed.push_back(2); });
	c.request([&]() { executed.push_back(3); });

	CHECK(defaultCalls == 1, "Immediate: default task ran synchronously");
	CHECK(executed.size() == 3 && executed[0] == 1 && executed[1] == 2 && executed[2] == 3,
	      "Immediate: all 3 custom tasks ran synchronously in order");
	CHECK(sched.timerStartCount == 0, "Immediate: zero timers armed");
	CHECK(sched.postQueuedCount == 0, "Immediate: zero queued invocations");
	CHECK(sched.vsyncSubscribeCount == 0, "Immediate: zero VSync subscriptions");
	CHECK(!c.isActive() && !c.isPending(), "Immediate: idle after requests");
}

static void testFrameAlignedPolicy()
{
	MockScheduler sched;
	std::vector<int> payloads;

	CoalescerCore c(Policy::FrameAligned, 0, sched.makeBackend());

	// 20 burst requests -> 1 VSync subscribe -> 1 callback on tick -> immediate unsubscribe.
	for (int i = 1; i <= 20; ++i) {
		c.request([&, i]() { payloads.push_back(i); });
	}

	CHECK(sched.vsyncSubscribeCount == 1, "FrameAligned: 20 burst requests -> exactly 1 VSync subscribe");
	CHECK(sched.vsyncSubs.size() == 1, "FrameAligned: 1 active VSync subscription while pending");
	CHECK(payloads.empty(), "FrameAligned: 0 executions before VSync tick");
	CHECK(c.isPending() && c.isVsyncSubscribed(), "FrameAligned: pending & subscribed before tick");

	sched.fireVsyncTick(16666666LL);

	CHECK(payloads.size() == 1 && payloads[0] == 20, "FrameAligned: exactly 1 callback with 20th payload");
	CHECK(sched.vsyncUnsubscribeCount == 1, "FrameAligned: unsubscribed immediately after firing");
	CHECK(sched.vsyncSubs.empty(), "FrameAligned: 0 active VSync subscriptions when idle");
	CHECK(!c.isActive(), "FrameAligned: completely inactive after firing");

	// Firing another VSync tick while idle produces 0 callbacks.
	CHECK(sched.fireVsyncTick(33333333LL) == 0, "FrameAligned: 0 idle VSync callbacks");
	CHECK(payloads.size() == 1, "FrameAligned: no extra execution on idle VSync");

	// Fallback test when VSync backend is unavailable (returns 0): uses 8ms timer.
	sched.vsyncAvailable = false;
	sched.nowMs = 100;
	c.request([&]() { payloads.push_back(99); });
	CHECK(sched.vsyncSubs.empty(), "FrameAligned fallback: no VSync subscription");
	CHECK(sched.timerActive && sched.timerFireAtMs == 108, "FrameAligned fallback: armed 8ms timer");
	sched.advanceTo(107);
	CHECK(payloads.size() == 1, "FrameAligned fallback: does not fire before 8ms");
	sched.advanceTo(108);
	CHECK(payloads.size() == 2 && payloads[1] == 99, "FrameAligned fallback: fires at 8ms");
	CHECK(!sched.timerActive, "FrameAligned fallback: timer stopped when idle");
}

static void testLatestOnlyPolicy()
{
	MockScheduler sched;
	std::vector<int> payloads;

	CoalescerCore c(Policy::LatestOnly, 0, sched.makeBackend());

	// 10 burst requests with different payloads -> 1 queued flush delivering ONLY the 10th payload.
	for (int i = 1; i <= 10; ++i) {
		c.request([&, i]() { payloads.push_back(i); });
	}

	CHECK(sched.postQueuedCount == 1, "LatestOnly: 10 burst requests -> exactly 1 queued invocation");
	CHECK(payloads.empty(), "LatestOnly: 0 executions before event loop drains");
	CHECK(c.isPending() && c.isQueuedArmed(), "LatestOnly: pending & queued armed");

	sched.drainQueuedWave();

	CHECK(payloads.size() == 1 && payloads[0] == 10, "LatestOnly: delivered ONLY the 10th payload");
	CHECK(!c.isActive(), "LatestOnly: idle after drain");
	CHECK(sched.queued.empty(), "LatestOnly: queue empty");
}

static void testThrottledPolicy()
{
	MockScheduler sched;
	std::vector<std::pair<int64_t, int>> fires;

	constexpr int64_t kIntervalMs = 66;
	CoalescerCore c(Policy::Throttled, kIntervalMs, sched.makeBackend());

	// Rapid 50 requests over 250ms (every ~5ms: t = 0, 5, 10, ..., 245ms).
	for (int i = 1; i <= 50; ++i) {
		const int64_t t = static_cast<int64_t>(i - 1) * 5;
		sched.advanceTo(t);
		c.request([&, i]() { fires.push_back({sched.nowMs, i}); });
	}

	// Let the final trailing flush fire.
	sched.advanceTo(500);

	const size_t maxAllowed = static_cast<size_t>(std::ceil(250.0 / static_cast<double>(kIntervalMs))) + 1;
	CHECK(fires.size() <= maxAllowed, "Throttled: total calls <= ceil(250/66)+1");
	CHECK(!fires.empty() && fires.front().first == 0 && fires.front().second == 1,
	      "Throttled: immediate leading edge on first request");
	CHECK(!fires.empty() && fires.back().second == 50,
	      "Throttled: trailing latest update (50th payload) always delivered");

	// Verify spacing between consecutive fires is >= intervalMs.
	for (size_t i = 1; i < fires.size(); ++i) {
		CHECK(fires[i].first - fires[i - 1].first >= kIntervalMs,
		      "Throttled: consecutive fires respect >= 66ms interval");
	}

	// Timer MUST be completely stopped when quiet!
	CHECK(!sched.timerActive, "Throttled: timer stopped completely when quiet");
	CHECK(!c.isActive(), "Throttled: inactive when quiet");

	// Advance further while quiet -> 0 extra fires.
	const size_t countBeforeQuiet = fires.size();
	sched.advanceTo(1000);
	CHECK(fires.size() == countBeforeQuiet, "Throttled: 0 fires while quiet");

	// After idle > intervalMs, next request fires immediately on leading edge again!
	c.request([&]() { fires.push_back({sched.nowMs, 100}); });
	CHECK(fires.size() == countBeforeQuiet + 1 && fires.back().first == 1000 && fires.back().second == 100,
	      "Throttled: leading edge restored after quiet interval");
	CHECK(!sched.timerActive, "Throttled: no trailing timer armed when single leading-edge request");
}

static void testDebouncedPolicy()
{
	MockScheduler sched;
	std::vector<std::pair<int64_t, int>> fires;

	constexpr int64_t kDebounceMs = 100;
	CoalescerCore c(Policy::Debounced, kDebounceMs, sched.makeBackend());

	// Continuous requests every 20ms for 200ms (11 requests: t = 0, 20, ..., 200ms).
	for (int i = 0; i <= 10; ++i) {
		const int64_t t = static_cast<int64_t>(i) * 20;
		sched.advanceTo(t);
		c.request([&, i]() { fires.push_back({sched.nowMs, i}); });
		CHECK(fires.empty(), "Debounced: 0 fires during continuous burst");
	}

	// Still 0 fires at 299ms (99ms after last request at 200ms).
	sched.advanceTo(299);
	CHECK(fires.empty(), "Debounced: 0 fires at 99ms after last request");

	// Exactly 1 fire at 300ms (100ms after last request at 200ms) with latest payload (10).
	sched.advanceTo(300);
	CHECK(fires.size() == 1 && fires[0].first == 300 && fires[0].second == 10,
	      "Debounced: exactly 1 fire 100ms after last request with latest payload");
	CHECK(!sched.timerActive && !c.isActive(), "Debounced: timer stopped after firing");
}

static void testReentrancyAllPolicies()
{
	// 1. FrameAligned re-entrancy
	{
		MockScheduler sched;
		std::vector<int> log;
		CoalescerCore c(Policy::FrameAligned, 0, sched.makeBackend());

		c.request([&]() {
			log.push_back(1);
			c.request([&]() { log.push_back(2); });
		});

		CHECK(sched.vsyncSubs.size() == 1, "Re-entrant FrameAligned: 1 initial sub");
		sched.fireVsyncTick(16000000LL);
		CHECK(log.size() == 1 && log[0] == 1, "Re-entrant FrameAligned: first tick runs #1 only (no recursion)");
		CHECK(sched.vsyncSubs.size() == 1, "Re-entrant FrameAligned: follow-up #2 subscribed for next frame");

		sched.fireVsyncTick(32000000LL);
		CHECK(log.size() == 2 && log[1] == 2, "Re-entrant FrameAligned: second tick runs #2");
		CHECK(sched.vsyncSubs.empty(), "Re-entrant FrameAligned: 0 subs left after follow-up");
	}

	// 2. LatestOnly re-entrancy
	{
		MockScheduler sched;
		std::vector<int> log;
		CoalescerCore c(Policy::LatestOnly, 0, sched.makeBackend());

		c.request([&]() {
			log.push_back(1);
			c.request([&]() { log.push_back(2); });
		});

		sched.drainQueuedWave();
		CHECK(log.size() == 1 && log[0] == 1, "Re-entrant LatestOnly: wave 1 runs #1 only");
		CHECK(sched.queued.size() == 1, "Re-entrant LatestOnly: #2 queued for next wave");

		sched.drainQueuedWave();
		CHECK(log.size() == 2 && log[1] == 2, "Re-entrant LatestOnly: wave 2 runs #2");
		CHECK(sched.queued.empty() && !c.isActive(), "Re-entrant LatestOnly: idle after wave 2");
	}

	// 3. Throttled re-entrancy
	{
		MockScheduler sched;
		std::vector<std::pair<int64_t, int>> log;
		CoalescerCore c(Policy::Throttled, 66, sched.makeBackend());

		c.request([&]() {
			log.push_back({sched.nowMs, 1});
			c.request([&]() { log.push_back({sched.nowMs, 2}); });
		});

		CHECK(log.size() == 1 && log[0].first == 0 && log[0].second == 1,
		      "Re-entrant Throttled: leading edge runs #1 without recursion");
		CHECK(sched.timerActive && sched.timerFireAtMs == 66,
		      "Re-entrant Throttled: follow-up #2 scheduled at t=66ms");

		sched.advanceTo(66);
		CHECK(log.size() == 2 && log[1].first == 66 && log[1].second == 2,
		      "Re-entrant Throttled: follow-up #2 fires at t=66ms");
		CHECK(!sched.timerActive && !c.isActive(), "Re-entrant Throttled: timer stopped when quiet");
	}

	// 4. Debounced re-entrancy
	{
		MockScheduler sched;
		std::vector<std::pair<int64_t, int>> log;
		CoalescerCore c(Policy::Debounced, 100, sched.makeBackend());

		c.request([&]() {
			log.push_back({sched.nowMs, 1});
			c.request([&]() { log.push_back({sched.nowMs, 2}); });
		});

		sched.advanceTo(100);
		CHECK(log.size() == 1 && log[0].first == 100 && log[0].second == 1,
		      "Re-entrant Debounced: first fire at 100ms runs #1");
		CHECK(sched.timerActive && sched.timerFireAtMs == 200,
		      "Re-entrant Debounced: follow-up #2 debounced to 200ms");

		sched.advanceTo(200);
		CHECK(log.size() == 2 && log[1].first == 200 && log[1].second == 2,
		      "Re-entrant Debounced: follow-up #2 fires at 200ms");
		CHECK(!sched.timerActive && !c.isActive(), "Re-entrant Debounced: timer stopped when quiet");
	}

	// 5. Immediate re-entrancy (iterative, no stack recursion)
	{
		MockScheduler sched;
		std::vector<int> log;
		CoalescerCore c(Policy::Immediate, 0, sched.makeBackend());

		int remaining = 3;
		std::function<void()> step;
		step = [&]() {
			log.push_back(remaining);
			if (--remaining > 0) {
				c.request(step);
			}
		};
		c.request(step);
		CHECK(log.size() == 3 && log[0] == 3 && log[1] == 2 && log[2] == 1,
		      "Re-entrant Immediate: iterative follow-ups execute cleanly");
	}
}

static void testCancelFlushAndLifetimeSafety()
{
	// 1. cancel() on FrameAligned, LatestOnly (stale queued suppression), Debounced
	{
		MockScheduler sched;
		int count = 0;

		CoalescerCore vsyncC(Policy::FrameAligned, 0, sched.makeBackend());
		vsyncC.request([&]() { count++; });
		CHECK(sched.vsyncSubs.size() == 1, "cancel FrameAligned: subscribed");
		vsyncC.cancel();
		CHECK(sched.vsyncSubs.empty(), "cancel FrameAligned: unsubscribed immediately");
		CHECK(!vsyncC.isActive(), "cancel FrameAligned: inactive");
		sched.fireVsyncTick(16000000LL);
		CHECK(count == 0, "cancel FrameAligned: 0 executions after cancel");

		CoalescerCore queuedC(Policy::LatestOnly, 0, sched.makeBackend());
		queuedC.request([&]() { count += 10; });
		queuedC.cancel();
		// Re-request a new task while the old queued callback is still in the queue!
		queuedC.request([&]() { count += 1; });
		CHECK(sched.queued.size() == 2, "cancel LatestOnly: stale + fresh queued callbacks in queue");
		sched.drainQueuedWave();
		CHECK(count == 1, "cancel LatestOnly: stale callback ignored, fresh callback ran once");

		CoalescerCore debouncedC(Policy::Debounced, 50, sched.makeBackend());
		debouncedC.request([&]() { count += 100; });
		CHECK(sched.timerActive, "cancel Debounced: timer armed");
		debouncedC.cancel();
		CHECK(!sched.timerActive, "cancel Debounced: timer stopped");
		sched.advanceTo(200);
		CHECK(count == 1, "cancel Debounced: 0 executions after cancel");
	}

	// 2. flushNow() executes immediately and releases VSync/timer/queued
	{
		MockScheduler sched;
		int value = 0;

		CoalescerCore c(Policy::FrameAligned, 0, sched.makeBackend());
		CHECK(!c.flushNow(), "flushNow on idle returns false");
		c.request([&]() { value = 42; });
		CHECK(sched.vsyncSubs.size() == 1, "flushNow: VSync subscribed before flush");
		CHECK(c.flushNow(), "flushNow on pending returns true");
		CHECK(value == 42, "flushNow: executed pending task immediately");
		CHECK(sched.vsyncSubs.empty() && !c.isActive(), "flushNow: unsubscribed VSync & idle");
		sched.fireVsyncTick(16000000LL);
		CHECK(value == 42, "flushNow: subsequent tick does not double-fire");
	}

	// 3. Destroyed target safety (isAlive() == false)
	{
		MockScheduler sched;
		int ran = 0;

		CoalescerCore c(Policy::LatestOnly, 0, sched.makeBackend());
		c.request([&]() { ran++; });
		sched.targetAlive = false;
		sched.drainQueuedWave();
		CHECK(ran == 0, "destroyed target: queued callback skipped safely");
		CHECK(!c.isActive(), "destroyed target: state cleared");

		// New request on dead target does not arm anything.
		c.request([&]() { ran++; });
		CHECK(sched.queued.empty() && !c.isActive(), "destroyed target: new request ignored");
	}

	// 4. Self-destruction of CoalescerCore inside its own callback
	{
		MockScheduler sched;
		int ran = 0;
		auto ptr = std::make_unique<CoalescerCore>(Policy::FrameAligned, 0, sched.makeBackend());
		ptr->request([&]() {
			ran++;
			ptr.reset(); // Destroy coalescer from inside callback!
		});
		sched.fireVsyncTick(16000000LL);
		CHECK(ran == 1, "self-destruction inside callback ran cleanly");
		CHECK(sched.vsyncSubs.empty(), "self-destruction left 0 VSync subscriptions");
	}

	// 5. Destructor cancels active timer / VSync subscription automatically
	{
		MockScheduler sched;
		{
			CoalescerCore c(Policy::FrameAligned, 0, sched.makeBackend());
			c.request([]() {});
			CHECK(sched.vsyncSubs.size() == 1, "dtor test: VSync subscribed");
		}
		CHECK(sched.vsyncSubs.empty(), "dtor test: VSync unsubscribed on destruction");

		{
			CoalescerCore c(Policy::Debounced, 100, sched.makeBackend());
			c.request([]() {});
			CHECK(sched.timerActive, "dtor test: timer armed");
		}
		CHECK(!sched.timerActive, "dtor test: timer stopped on destruction");
	}
}

int main()
{
	testImmediatePolicy();
	testFrameAlignedPolicy();
	testLatestOnlyPolicy();
	testThrottledPolicy();
	testDebouncedPolicy();
	testReentrancyAllPolicies();
	testCancelFlushAndLifetimeSafety();

	if (g_failures != 0) {
		std::fprintf(stderr, "FAILED: %d assertion(s) failed\n", g_failures);
		return 1;
	}
	std::printf("ALL PASS (7 test suites)\n");
	return 0;
}
"""


def main() -> int:
    if not HEADER_PATH.is_file():
        raise SystemExit(f"Missing header: {HEADER_PATH}")

    compiler = find_compiler()
    if not compiler:
        raise SystemExit("Host C++17 compiler not found (checked CXX, clang++, g++, c++, C:/msys64).")

    with tempfile.TemporaryDirectory(prefix="obs-update-coalescer-test-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_update_coalescer.cpp"
        exe = tmp_path / ("test_update_coalescer.exe" if os.name == "nt" else "test_update_coalescer")
        src.write_text(TEST_CPP, encoding="utf-8")

        compile_cmd = [
            compiler,
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{UTILITY_DIR}",
            str(src),
            "-o",
            str(exe),
        ]
        build = subprocess.run(compile_cmd, text=True, capture_output=True)
        if build.stdout:
            print(build.stdout.rstrip())
        if build.stderr:
            print(build.stderr.rstrip(), file=sys.stderr)
        if build.returncode != 0:
            raise SystemExit(f"Compile failed ({build.returncode}): {' '.join(compile_cmd)}")

        run = subprocess.run([str(exe)], text=True, capture_output=True)
        if run.stdout:
            print(run.stdout.rstrip())
        if run.stderr:
            print(run.stderr.rstrip(), file=sys.stderr)
        if run.returncode != 0:
            raise SystemExit(f"Unit tests failed ({run.returncode})")

    return 0


if __name__ == "__main__":
    sys.exit(main())
