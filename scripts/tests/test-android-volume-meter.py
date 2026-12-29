#!/usr/bin/env python3
"""Host C++17 (-Wall -Wextra -Werror) unit tests for VolumeMeter exact paint-region
containment and on-demand wake/sleep state machine.

Directly compiles against obs-studio/frontend/components/VolumeMeter.hpp
(-DOBS_VOLUME_METER_LOGIC_ONLY) and verifies:
  1. Exact region containment vs overlap (fixing Qt QRegion::contains(QRect) bug)
     and PaintMode selection (UsePending vs FullBar vs PartialFallback).
  2. Active -> Decay -> Idle lifecycle and timer refcount reaching 0 (0 Hz).
  3. Continuous silence (-inf dB) -> SilentAtFloor (stops 66ms updateTimer, 0 repaints),
     then audio stop (>500ms) -> single wake to clear input indicator -> Idle (0 timers).
  4. Audio burst wake-up coalescing (100 audio callbacks -> exactly 1 queued wake)
     and Dekker race protection.
  5. Clip flash hold & expiry waking sleeping meter, plus non-audio visual wakes.
  6. Multi-meter refcounting (active+idle, active+silent, hide active stops timer).
  7. Android background suspension and modal-occlusion pause/resume (fullscreen modal
     pauses behind-modal meters; non-modal floating windows do NOT freeze meters).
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
COMPONENTS_DIR = ROOT / "obs-studio" / "frontend" / "components"
HEADER_PATH = COMPONENTS_DIR / "VolumeMeter.hpp"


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
#define OBS_VOLUME_METER_LOGIC_ONLY
#include "VolumeMeter.hpp"

#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace obs_volume_meter_state;

static int g_failures = 0;

#define CHECK(cond, msg)                                                                       \
	do {                                                                                   \
		if (!(cond)) {                                                                 \
			std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
			g_failures++;                                                          \
		}                                                                              \
	} while (0)

static constexpr uint64_t MS(uint64_t ms)
{
	return ms * 1000000ULL;
}

// Exact grid-based coverage check for a union of rectangles (mirrors QRegion(target).subtracted(union).isEmpty()).
static bool regionCoversRect(const std::vector<RectI> &rects, const RectI &target)
{
	if (rects.empty() || target.isEmpty())
		return false;
	for (int y = target.y; y < target.bottom(); ++y) {
		for (int x = target.x; x < target.right(); ++x) {
			bool covered = false;
			for (const RectI &r : rects) {
				if (x >= r.x && x < r.right() && y >= r.y && y < r.bottom()) {
					covered = true;
					break;
				}
			}
			if (!covered)
				return false;
		}
	}
	return true;
}

static void testExactContainmentVsOverlap()
{
	const RectI barRect{0, 0, 100, 10};
	const RectI partialDelta{20, 0, 15, 10};

	// Partial delta overlaps barRect (what Qt QRegion::contains(QRect) returned true for!),
	// but does NOT fully contain barRect!
	CHECK(partialDelta.intersects(barRect), "partialDelta overlaps barRect");
	CHECK(!partialDelta.contains(barRect), "partialDelta does NOT fully contain barRect");
	CHECK(!regionCoversRect({partialDelta}, barRect), "single partial rect does not cover barRect");
	CHECK(regionCoversRect({partialDelta}, partialDelta), "partial rect covers pendingTimerRegion");

	// With exact containment, partial timer repaint selects UsePending (NOT FullBar!).
	CHECK(selectPaintMode(/*paintedRegionEmpty=*/false,
			      /*barRectCovered=*/regionCoversRect({partialDelta}, barRect),
			      /*hasPendingTimerSnapshot=*/true,
			      /*pendingRegionCovered=*/regionCoversRect({partialDelta}, partialDelta)) ==
		      PaintMode::UsePending,
	      "partial timer repaint must select UsePending");

	// Full widget paint covering barRect selects FullBar.
	const RectI fullWidget{0, 0, 100, 24};
	CHECK(regionCoversRect({fullWidget}, barRect), "full widget covers barRect");
	CHECK(selectPaintMode(false, true, true, true) == PaintMode::FullBar,
	      "full bar paint must select FullBar");

	// Multi-rect paintedRegion covering barRect exactly -> FullBar.
	const RectI leftHalf{0, 0, 50, 10};
	const RectI rightHalf{50, 0, 50, 10};
	CHECK(regionCoversRect({leftHalf, rightHalf}, barRect), "split halves cover barRect");
	const RectI rightWithGap{51, 0, 49, 10};
	CHECK(!regionCoversRect({leftHalf, rightWithGap}, barRect), "1px gap does not cover barRect");

	// Defensive: empty paintedRegion -> PartialFallback.
	CHECK(selectPaintMode(/*paintedRegionEmpty=*/true, true, true, true) == PaintMode::PartialFallback,
	      "empty paintedRegion falls back defensively");

	// Partial expose not covering pendingTimerRegion -> PartialFallback (invalidates lastSnapshot).
	const RectI unrelatedExpose{0, 0, 10, 10};
	CHECK(selectPaintMode(false,
			      regionCoversRect({unrelatedExpose}, barRect),
			      true,
			      regionCoversRect({unrelatedExpose}, partialDelta)) == PaintMode::PartialFallback,
	      "unrelated partial expose falls back to invalidate lastSnapshot");

	// Partial expose with no pending snapshot -> PartialFallback.
	CHECK(selectPaintMode(false, false, false, true) == PaintMode::PartialFallback,
	      "no pending snapshot cannot UsePending");
}

static void testActiveDecayIdleLifecycle()
{
	TimerPoolState pool;
	MeterActivityMachine m;

	CHECK(!pool.shouldRunUpdateTimer(), "initially updateTimer stopped");
	CHECK(!pool.shouldRunIdleCheckTimer(), "initially idleCheckTimer stopped");
	CHECK(m.state == MeterState::Hidden, "initially Hidden");

	// Show meter -> Active, timer starts.
	pool.apply(m.onShow(true));
	CHECK(m.state == MeterState::Active, "Active after show");
	CHECK(pool.activeCount == 1 && pool.shouldRunUpdateTimer(), "updateTimer running after show");
	CHECK(!pool.shouldRunIdleCheckTimer(), "idleCheckTimer stopped while Active");

	// Active audio signal -> stays Active.
	CHECK(!m.onAudioLevels(MS(100), true), "already Active: no queued wake");
	m.needsRedraw.store(false, std::memory_order_release);
	pool.apply(m.onTickResult(/*atFloor=*/false, /*deltaEmpty=*/false, /*paintedIdle=*/false,
				  /*clipping=*/false, /*hasPendingSnapshot=*/true, MS(100)));
	CHECK(m.state == MeterState::Decay, "moves to Decay when no new signal pending");
	CHECK(pool.activeCount == 1 && pool.shouldRunUpdateTimer(), "updateTimer still running in Decay");

	// Audio stops, meter finishes decaying and paints final floor + idle cleared frame.
	pool.apply(m.onTickResult(/*atFloor=*/true, /*deltaEmpty=*/false, /*paintedIdle=*/true,
				  /*clipping=*/false, /*hasPendingSnapshot=*/true, MS(100)));
	CHECK(m.state == MeterState::Decay, "waits for final floor paint before sleeping");
	CHECK(pool.activeCount == 1, "activeCount still 1 until paint completes");

	// Next tick after paintEvent cleared hasPendingSnapshot: delta is empty -> Idle!
	pool.apply(m.onTickResult(/*atFloor=*/true, /*deltaEmpty=*/true, /*paintedIdle=*/true,
				  /*clipping=*/false, /*hasPendingSnapshot=*/false, MS(100)));
	CHECK(m.state == MeterState::Idle, "transitions Decay -> Idle");
	CHECK(pool.activeCount == 0 && pool.silentCount == 0, "all refcounts hit 0");
	CHECK(!pool.shouldRunUpdateTimer(), "updateTimer STOPPED in Idle (0 Hz)");
	CHECK(!pool.shouldRunIdleCheckTimer(), "idleCheckTimer STOPPED in Idle (0 Hz)");
}

static void testContinuousSilenceEdgeCase()
{
	TimerPoolState pool;
	MeterActivityMachine m;

	pool.apply(m.onShow(true));
	// Audio callback arrives with -inf dB silence (anySignal == false).
	CHECK(!m.onAudioLevels(MS(1000), false), "already Active: no queued wake");
	m.needsRedraw.store(false, std::memory_order_release);

	// Floor + input indicator painted; next tick sees deltaEmpty, atFloor=true, paintedIdle=false.
	pool.apply(m.onTickResult(/*atFloor=*/true, /*deltaEmpty=*/true, /*paintedIdle=*/false,
				  /*clipping=*/false, /*hasPendingSnapshot=*/false, MS(1000)));
	CHECK(m.state == MeterState::SilentAtFloor, "transitions to SilentAtFloor on continuous silence");
	CHECK(pool.activeCount == 0 && !pool.shouldRunUpdateTimer(), "66ms updateTimer STOPPED during silence");
	CHECK(pool.silentCount == 1 && pool.shouldRunIdleCheckTimer(), "low-freq idleCheckTimer armed");

	// 200 continuous silent callbacks every 21ms -> 0 queued wakes, 0 repaints!
	uint64_t ts = MS(1021);
	int wakes = 0;
	for (int i = 0; i < 200; ++i, ts += MS(21)) {
		if (m.onAudioLevels(ts, false))
			wakes++;
	}
	CHECK(wakes == 0, "continuous silence must trigger 0 queued wakes");
	CHECK(!m.needsRedraw.load(std::memory_order_acquire), "continuous silence must not set needsRedraw");

	// idleCheckTimer fires 200ms after last silent callback (< 500ms) -> stays SilentAtFloor.
	const uint64_t lastSilentTs = ts - MS(21);
	pool.apply(m.onIdleCheckTick(lastSilentTs + MS(200), true));
	CHECK(m.state == MeterState::SilentAtFloor, "stays SilentAtFloor while silent callbacks continue");
	CHECK(!pool.shouldRunUpdateTimer(), "updateTimer still stopped");

	// Audio callbacks actually stop; idleCheckTimer fires 600ms after last silent callback (> 500ms).
	pool.apply(m.onIdleCheckTick(lastSilentTs + MS(600), true));
	CHECK(m.state == MeterState::Active, "wakes once when silent callbacks stop >500ms");
	CHECK(pool.activeCount == 1 && pool.silentCount == 0, "transfers refcount from silent to active");
	CHECK(pool.shouldRunUpdateTimer(), "updateTimer runs to clear input indicator");
	CHECK(!pool.shouldRunIdleCheckTimer(), "idleCheckTimer stops");

	// Meter clears input indicator (paintedIdle=true), then goes completely Idle (0 timers).
	m.needsRedraw.store(false, std::memory_order_release);
	pool.apply(m.onTickResult(/*atFloor=*/true, /*deltaEmpty=*/true, /*paintedIdle=*/true,
				  /*clipping=*/false, /*hasPendingSnapshot=*/false, lastSilentTs));
	CHECK(m.state == MeterState::Idle, "transitions to Idle after clearing input indicator");
	CHECK(!pool.shouldRunUpdateTimer() && !pool.shouldRunIdleCheckTimer(), "0 timers running in Idle");
}

static void testAudioBurstCoalescingAndDekkerRace()
{
	TimerPoolState pool;
	MeterActivityMachine m;

	// Put meter into Idle.
	pool.apply(m.onShow(true));
	m.needsRedraw.store(false, std::memory_order_release);
	pool.apply(m.onTickResult(true, true, true, false, false, 0));
	CHECK(m.state == MeterState::Idle, "meter is Idle");

	// Burst of 100 audio callbacks from audio thread -> EXACTLY 1 queued wake!
	int queuedWakes = 0;
	for (int i = 0; i < 100; ++i) {
		if (m.onAudioLevels(MS(2000 + i * 21), true))
			queuedWakes++;
	}
	CHECK(queuedWakes == 1, "100 audio callbacks from Idle must coalesce to exactly 1 queued wake");

	// GUI processes queued wake -> back to Active.
	pool.apply(m.onWakeFromAudio(true));
	CHECK(m.state == MeterState::Active && pool.activeCount == 1, "Active after onWakeFromAudio");

	// Put meter into SilentAtFloor, burst 50 silent then 100 signal callbacks -> exactly 1 wake!
	m.needsRedraw.store(false, std::memory_order_release);
	const uint64_t lastTs = m.lastUpdateTimeNs.load(std::memory_order_acquire);
	pool.apply(m.onTickResult(true, true, false, false, false, lastTs));
	CHECK(m.state == MeterState::SilentAtFloor, "meter is SilentAtFloor");

	queuedWakes = 0;
	for (int i = 0; i < 50; ++i) {
		if (m.onAudioLevels(lastTs + MS(21 * (i + 1)), false))
			queuedWakes++;
	}
	CHECK(queuedWakes == 0, "50 silent callbacks in SilentAtFloor produce 0 wakes");
	for (int i = 0; i < 100; ++i) {
		if (m.onAudioLevels(lastTs + MS(2000 + 21 * i), true))
			queuedWakes++;
	}
	CHECK(queuedWakes == 1, "100 signal callbacks from SilentAtFloor coalesce to exactly 1 queued wake");
	pool.apply(m.onWakeFromAudio(true));
	CHECK(m.state == MeterState::Active, "Active after SilentAtFloor wake");

	// Dekker race check: needsRedraw becomes true concurrently -> onTickResult aborts sleep!
	m.needsRedraw.store(true, std::memory_order_release);
	const uint64_t tsNow = m.lastUpdateTimeNs.load(std::memory_order_acquire);
	pool.apply(m.onTickResult(true, true, true, false, false, tsNow));
	CHECK(m.state == MeterState::Active && pool.activeCount == 1, "Dekker re-check aborts sleep on raced redraw");

	// Dekker race check: newer audio timestamp arrived while going to Idle -> aborts sleep!
	m.needsRedraw.store(false, std::memory_order_release);
	pool.apply(m.onTickResult(true, true, true, false, false, tsNow - MS(10)));
	CHECK(m.state == MeterState::Active && pool.activeCount == 1, "Dekker re-check aborts Idle on newer audio ts");

	// Hidden meter must never post audio wakes.
	pool.apply(m.onHide());
	queuedWakes = 0;
	for (int i = 0; i < 100; ++i) {
		if (m.onAudioLevels(tsNow + MS(5000 + i * 21), true))
			queuedWakes++;
	}
	CHECK(queuedWakes == 0, "Hidden meter posts 0 queued wakes");
}

static void testClipFlashAndNonAudioWakes()
{
	TimerPoolState pool;
	MeterActivityMachine m;

	pool.apply(m.onShow(true));
	m.needsRedraw.store(false, std::memory_order_release);

	// While clipping == true, meter must NOT sleep even if atFloor and deltaEmpty.
	pool.apply(m.onTickResult(/*atFloor=*/true, /*deltaEmpty=*/true, /*paintedIdle=*/true,
				  /*clipping=*/true, /*hasPendingSnapshot=*/false, 0));
	CHECK(m.state == MeterState::Active && pool.activeCount == 1, "clipping keeps meter Active");

	// Suppose meter is Idle; clip flash expiry / setMuted / resize / color refresh calls onVisualWake().
	pool.apply(m.onTickResult(true, true, true, false, false, 0));
	CHECK(m.state == MeterState::Idle && pool.activeCount == 0, "meter is Idle");

	pool.apply(m.onVisualWake(true));
	CHECK(m.state == MeterState::Active && pool.activeCount == 1, "onVisualWake wakes Idle meter");
	CHECK(m.needsRedraw.load(std::memory_order_acquire), "onVisualWake sets needsRedraw");

	// Zero-size visible meter does not hold active timer ref until resized non-empty.
	pool.apply(m.onHide());
	pool.apply(m.onShow(/*hasNonEmptySize=*/false));
	CHECK(pool.activeCount == 0 && !pool.shouldRunUpdateTimer(), "zero-size meter does not spin updateTimer");
	pool.apply(m.onVisualWake(/*hasNonEmptySize=*/true));
	CHECK(m.state == MeterState::Active && pool.activeCount == 1, "resize to non-empty wakes meter");
}

static void testMultipleMetersRefcounting()
{
	TimerPoolState pool;
	MeterActivityMachine m1;
	MeterActivityMachine m2;

	pool.apply(m1.onShow(true));
	pool.apply(m2.onShow(true));
	CHECK(pool.activeCount == 2 && pool.shouldRunUpdateTimer(), "2 active meters");

	// m2 goes Idle while m1 stays Active -> timer keeps running.
	m2.needsRedraw.store(false, std::memory_order_release);
	pool.apply(m2.onTickResult(true, true, true, false, false, 0));
	CHECK(m2.state == MeterState::Idle, "m2 Idle");
	CHECK(pool.activeCount == 1 && pool.shouldRunUpdateTimer(), "1 active + 1 idle keeps timer running");

	// Hide active m1 -> timer stops immediately!
	pool.apply(m1.onHide());
	CHECK(pool.activeCount == 0 && !pool.shouldRunUpdateTimer(), "hiding active meter stops timer");

	// Show m1 -> Active, put m2 in SilentAtFloor -> both timers active.
	pool.apply(m1.onShow(true));
	pool.apply(m2.onVisualWake(true));
	m2.needsRedraw.store(false, std::memory_order_release);
	pool.apply(m2.onTickResult(true, true, false, false, false, 0));
	CHECK(m2.state == MeterState::SilentAtFloor, "m2 SilentAtFloor");
	CHECK(pool.activeCount == 1 && pool.silentCount == 1, "1 active + 1 silent");
	CHECK(pool.shouldRunUpdateTimer() && pool.shouldRunIdleCheckTimer(), "both timers active");

	// m1 goes Idle and m2 is hidden -> both timers stop!
	m1.needsRedraw.store(false, std::memory_order_release);
	pool.apply(m1.onTickResult(true, true, true, false, false, 0));
	pool.apply(m2.onHide());
	CHECK(pool.activeCount == 0 && pool.silentCount == 0, "all refcounts 0");
	CHECK(!pool.shouldRunUpdateTimer() && !pool.shouldRunIdleCheckTimer(), "both timers stopped");
}

static void testBackgroundAndModalOcclusionPause()
{
	TimerPoolState pool;
	MeterActivityMachine m1;
	MeterActivityMachine m2;

	pool.apply(m1.onShow(true));
	pool.apply(m2.onShow(true));
	m2.needsRedraw.store(false, std::memory_order_release);
	pool.apply(m2.onTickResult(true, true, false, false, false, 0));
	CHECK(pool.shouldRunUpdateTimer() && pool.shouldRunIdleCheckTimer(), "timers running before suspend");

	// App suspended -> both timers paused immediately.
	pool.appSuspended = true;
	CHECK(!pool.shouldRunUpdateTimer(), "updateTimer paused on ApplicationSuspended");
	CHECK(!pool.shouldRunIdleCheckTimer(), "idleCheckTimer paused on ApplicationSuspended");

	// App resumed -> both timers resume.
	pool.appSuspended = false;
	CHECK(pool.shouldRunUpdateTimer(), "updateTimer resumes on ApplicationActive");
	CHECK(pool.shouldRunIdleCheckTimer(), "idleCheckTimer resumes on ApplicationActive");

	// Modal occlusion geometry checks:
	const RectI mainWin{0, 0, 2400, 1080};
	const RectI fullscreenModal{0, 0, 2400, 1080};
	const RectI smallDialog{600, 200, 1200, 600};

	// Fullscreen OBSBasicSettings modal covering OBSBasic -> occluded!
	CHECK(isOccludedByModalWindow(/*hasActiveModal=*/true, /*sameWindow=*/false, /*modalVisible=*/true,
				      fullscreenModal, mainWin),
	      "fullscreen modal covering main window must occlude");

	// Non-modal floating windows (Stats / Multiview Projector): hasActiveModal == false -> NOT occluded!
	CHECK(!isOccludedByModalWindow(/*hasActiveModal=*/false, false, true, fullscreenModal, mainWin),
	      "non-modal floating window must NOT freeze meters");

	// Meter inside the modal window itself -> NOT occluded!
	CHECK(!isOccludedByModalWindow(true, /*sameWindow=*/true, true, fullscreenModal, mainWin),
	      "meter inside modal window must NOT be occluded");

	// Hidden modal -> NOT occluded!
	CHECK(!isOccludedByModalWindow(true, false, /*modalVisible=*/false, fullscreenModal, mainWin),
	      "hidden modal must NOT occlude");

	// Small non-covering modal dialog -> NOT occluded!
	CHECK(!isOccludedByModalWindow(true, false, true, smallDialog, mainWin),
	      "small modal dialog not covering main window must NOT occlude");

	// Occluding all meters stops both timers (0 Hz behind Settings) and suppresses audio wakes.
	pool.apply(m1.onOccluded(true, true));
	pool.apply(m2.onOccluded(true, true));
	CHECK(pool.activeCount == 0 && pool.silentCount == 0, "occluded meters release all timer refs");
	CHECK(!pool.shouldRunUpdateTimer() && !pool.shouldRunIdleCheckTimer(), "0 Hz while behind fullscreen modal");
	CHECK(!m1.onAudioLevels(MS(9000), true), "occluded meter suppresses audio thread wakes");

	// Modal closes -> un-occlude wakes meters immediately!
	pool.apply(m1.onOccluded(false, true));
	pool.apply(m2.onOccluded(false, true));
	CHECK(m1.state == MeterState::Active && m2.state == MeterState::Active, "meters wake on modal close");
	CHECK(pool.activeCount == 2 && pool.shouldRunUpdateTimer(), "updateTimer resumes immediately on modal close");
}

int main()
{
	testExactContainmentVsOverlap();
	testActiveDecayIdleLifecycle();
	testContinuousSilenceEdgeCase();
	testAudioBurstCoalescingAndDekkerRace();
	testClipFlashAndNonAudioWakes();
	testMultipleMetersRefcounting();
	testBackgroundAndModalOcclusionPause();

	if (g_failures != 0) {
		std::fprintf(stderr, "VolumeMeter unit tests FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("PASS: VolumeMeter exact containment & on-demand wake/sleep tests (7/7 suites)\n");
	return 0;
}
"""


def main() -> int:
    if not HEADER_PATH.is_file():
        print(f"ERROR: missing header: {HEADER_PATH}", file=sys.stderr)
        return 1

    compiler = find_compiler()
    if not compiler:
        print("ERROR: no C++17 host compiler (clang++/g++) found", file=sys.stderr)
        return 1

    with tempfile.TemporaryDirectory(prefix="obs-volmeter-test-") as tmpdir:
        tmp = Path(tmpdir)
        src = tmp / "test_volume_meter.cpp"
        exe = tmp / ("test_volume_meter.exe" if os.name == "nt" else "test_volume_meter")
        src.write_text(TEST_CPP, encoding="utf-8")

        cmd = [
            compiler,
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{COMPONENTS_DIR}",
            str(src),
            "-o",
            str(exe),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            print("Compile failed:", " ".join(cmd), file=sys.stderr)
            print(res.stdout, file=sys.stderr)
            print(res.stderr, file=sys.stderr)
            return res.returncode

        run_res = subprocess.run([str(exe)], capture_output=True, text=True)
        if run_res.stdout:
            print(run_res.stdout, end="")
        if run_res.stderr:
            print(run_res.stderr, end="", file=sys.stderr)
        return run_res.returncode


if __name__ == "__main__":
    raise SystemExit(main())
