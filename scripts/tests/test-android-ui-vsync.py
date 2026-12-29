#!/usr/bin/env python3
"""Host C++17 (-Wall -Wextra -Werror) and JDK 17 unit tests for Android UI VSync driver.

Verifies both halves of the hardened Choreographer bridge directly against the real source files:
  1. C++17 (OBSAndroidVSyncAnimationDriver.hpp / obs_android_ui_vsync::UiVsyncController):
     - Session generation fencing & stale queued tick rejection across rapid stop/start.
     - Duplicate / non-monotonic VSync timestamp deduplication.
     - Monotonic foreground resume clock rebase (no backward or background-sleep jump).
     - Decoupled multi-subscriber refcounting (animation-only, subscriber-only without
       calling advance(), combined -> animation stop keeps Choreographer alive -> last
       unsubscribe stops Choreographer, unsubscribe-during-callback safety, background pause/resume).
  2. JDK 17 (ObsUiVsyncDriver.java compiled against lightweight Android stubs):
     - start(gen) / stale stop(oldGen) does NOT kill newer generation.
     - Stale start(oldGen) after stop(newGen) does NOT restart Choreographer.
     - Duplicate / non-monotonic frame timestamps are filtered while keeping callback armed.
     - Re-arm / restart removes pending callback before posting (no double-posting).
     - close() permanently silences callbacks; zero callbacks while idle.
  3. JNI signature lockstep check between ObsUiVsyncDriver.java and OBSAndroidVSyncAnimationDriver.cpp.
"""
from __future__ import annotations

import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
UTILITY_DIR = ROOT / "obs-studio" / "frontend" / "utility"
HPP_PATH = UTILITY_DIR / "OBSAndroidVSyncAnimationDriver.hpp"
CPP_PATH = UTILITY_DIR / "OBSAndroidVSyncAnimationDriver.cpp"
JAVA_PATH = ROOT / "obs-studio/frontend/cmake/android/java/com/obsproject/studio/ObsUiVsyncDriver.java"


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


def find_jdk_tool(name: str) -> str | None:
    candidates: list[Path] = []
    java_home = os.environ.get("JAVA_HOME")
    if java_home:
        candidates.append(Path(java_home) / "bin")
    tools_root = ROOT.parent / "build-tools"
    for pattern in ("jdk-17*", "jdk-21*"):
        candidates.extend(sorted(tools_root.glob(pattern)))
    candidates.append(ROOT / ".jdk")
    exe = name + (".exe" if os.name == "nt" else "")
    for base in candidates:
        path = base / "bin" / exe if base.name != "bin" else base / exe
        if path.is_file():
            return str(path)
    return shutil.which(name)


CPP_TEST_SRC = r"""
#define OBS_UI_VSYNC_LOGIC_ONLY 1
#include "OBSAndroidVSyncAnimationDriver.hpp"

#include <cstdio>
#include <vector>

using namespace obs_android_ui_vsync;

static int g_failures = 0;

#define CHECK(cond, msg)                                                                       \
	do {                                                                                   \
		if (!(cond)) {                                                                 \
			std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
			g_failures++;                                                          \
		}                                                                              \
	} while (0)

static constexpr int64_t MS(int64_t ms) { return ms * 1000000LL; }

static void testGenerationFencingAndStaleQueuedTick()
{
	UiVsyncController ctrl;

	// Start animation -> Choreographer Start(gen=1).
	const auto start1 = ctrl.onAnimationStarted(MS(1000));
	CHECK(start1.command == ChoreographerCommand::Start, "start1 issues Start");
	CHECK(start1.generation == 1, "start1 generation == 1");
	CHECK(ctrl.isChoreographerRunning(), "choreographer running after start1");

	// Stale/invalid generations rejected immediately on Android UI thread.
	CHECK(!ctrl.enqueueFromUiThread(0, MS(1016)), "gen 0 rejected on UI thread");
	CHECK(!ctrl.enqueueFromUiThread(99, MS(1016)), "future gen 99 rejected on UI thread");

	// Valid gen 1 tick enqueued (simulates queued QMetaObject::invokeMethod in flight).
	CHECK(ctrl.enqueueFromUiThread(1, MS(1016)), "gen 1 enqueued");
	// Second tick while pending coalesces cleanly.
	CHECK(!ctrl.enqueueFromUiThread(1, MS(1032)), "second gen 1 tick coalesces");

	// Rapid stop -> start BEFORE the queued gen 1 GUI tick executes!
	const auto stop2 = ctrl.onAnimationStopped();
	CHECK(stop2.command == ChoreographerCommand::Stop && stop2.generation == 2, "stop issues Stop(gen=2)");
	const auto start3 = ctrl.onAnimationStarted(MS(1040));
	CHECK(start3.command == ChoreographerCommand::Start && start3.generation == 3, "restart issues Start(gen=3)");

	// Now the stale queued tick from gen 1 arrives on the GUI thread.
	const auto staleOutcome = ctrl.processVsyncTick(MS(1041), 1, false);
	CHECK(!staleOutcome.accepted, "stale queued gen 1 tick rejected after restart to gen 3");
	CHECK(!staleOutcome.shouldAdvanceAnimation, "stale tick never advances animation");

	// New tick for gen 3 is accepted.
	CHECK(ctrl.enqueueFromUiThread(3, MS(1056)), "gen 3 enqueued");
	const auto validOutcome = ctrl.processVsyncTick(MS(1056), 16, false);
	CHECK(validOutcome.accepted && validOutcome.shouldAdvanceAnimation, "gen 3 tick accepted");
	CHECK(validOutcome.elapsedMs == 16, "gen 3 elapsedMs == 16");

	const auto stats = ctrl.takeStats();
	CHECK(stats.staleGenTicks >= 1, "staleGenTicks tracked");
	CHECK(stats.qtTicks == 1, "only 1 valid tick recorded");
}

static void testDuplicateTimestampDeduplication()
{
	UiVsyncController ctrl;
	int subCalls = 0;
	const auto sub = ctrl.subscribe([&](int64_t) { subCalls++; });
	CHECK(sub.command.command == ChoreographerCommand::Start, "subscriber starts choreographer");
	const uint64_t gen = sub.command.generation;

	// First frame at 100ms accepted.
	CHECK(ctrl.enqueueFromUiThread(gen, MS(100)), "t=100ms enqueued");
	const auto t1 = ctrl.processVsyncTick(MS(100), 0, false);
	CHECK(t1.accepted && !t1.shouldAdvanceAnimation, "t=100ms accepted without animation advance");
	ctrl.dispatchSubscribers(t1.sampleNs);
	CHECK(subCalls == 1, "subscriber invoked once");

	// Exact duplicate timestamp rejected.
	CHECK(ctrl.enqueueFromUiThread(gen, MS(100)), "dup t=100ms enqueued");
	const auto dup1 = ctrl.processVsyncTick(MS(101), 0, false);
	CHECK(!dup1.accepted, "duplicate timestamp rejected");

	// Non-monotonic backward timestamp rejected.
	CHECK(ctrl.enqueueFromUiThread(gen, MS(90)), "backward t=90ms enqueued");
	const auto dup2 = ctrl.processVsyncTick(MS(102), 0, false);
	CHECK(!dup2.accepted, "backward timestamp rejected");

	// Strictly greater timestamp accepted.
	CHECK(ctrl.enqueueFromUiThread(gen, MS(116)), "t=116ms enqueued");
	const auto t2 = ctrl.processVsyncTick(MS(116), 0, false);
	CHECK(t2.accepted, "t=116ms accepted");
	ctrl.dispatchSubscribers(t2.sampleNs);
	CHECK(subCalls == 2, "subscriber invoked only on non-duplicate ticks");

	const auto stats = ctrl.takeStats();
	CHECK(stats.dupTicks == 2, "dupTicks == 2");
	CHECK(stats.qtTicks == 2, "qtTicks == 2");
}

static void testForegroundResumeClockRebase()
{
	UiVsyncController ctrl;
	const auto start1 = ctrl.onAnimationStarted(MS(1000));
	CHECK(start1.command == ChoreographerCommand::Start, "initial start");

	// 3 normal frames: 16ms, 32ms, 48ms.
	for (int i = 1; i <= 3; ++i) {
		CHECK(ctrl.enqueueFromUiThread(start1.generation, MS(1000 + i * 16)), "frame enqueued");
		const auto out = ctrl.processVsyncTick(MS(1000 + i * 16), i * 16, false);
		CHECK(out.accepted && out.shouldAdvanceAnimation, "frame accepted");
		CHECK(out.elapsedMs == i * 16, "elapsed advances smoothly");
	}
	CHECK(ctrl.elapsed(48) == 48, "elapsed == 48 before pause");

	// Background pause stops Choreographer and bumps generation.
	const auto pauseCmd = ctrl.onBackgroundPausedChanged(true);
	CHECK(pauseCmd.command == ChoreographerCommand::Stop, "pause stops choreographer");
	CHECK(pauseCmd.generation > start1.generation, "pause bumps generation");
	CHECK(!ctrl.isChoreographerRunning(), "choreographer stopped while backgrounded");

	// Stale tick from pre-pause generation rejected.
	CHECK(!ctrl.enqueueFromUiThread(start1.generation, MS(1064)), "pre-pause gen rejected while paused");

	// Foreground resume 10 seconds later while animation is still running.
	const auto resumeCmd = ctrl.onBackgroundPausedChanged(false);
	CHECK(resumeCmd.command == ChoreographerCommand::Start, "resume restarts choreographer");
	CHECK(resumeCmd.generation > pauseCmd.generation, "resume bumps generation");

	// Before first post-resume VSync tick, elapsed() MUST stay at 48 (not jump to Qt's 10048ms!).
	CHECK(ctrl.elapsed(10048) == 48, "elapsed stays at 48 before first post-resume tick");

	// First post-resume VSync anchors startClockNs at 11064ms -> elapsed stays monotonic at 48ms.
	CHECK(ctrl.enqueueFromUiThread(resumeCmd.generation, MS(11064)), "first post-resume tick enqueued");
	const auto r1 = ctrl.processVsyncTick(MS(11064), 10064, false);
	CHECK(r1.accepted && r1.shouldAdvanceAnimation, "first post-resume tick accepted");
	CHECK(r1.elapsedMs == 48 && ctrl.elapsed(10064) == 48, "first post-resume elapsed == 48 (no jump)");

	// Second post-resume VSync (+16ms) -> elapsed == 64ms.
	CHECK(ctrl.enqueueFromUiThread(resumeCmd.generation, MS(11080)), "second post-resume tick enqueued");
	const auto r2 = ctrl.processVsyncTick(MS(11080), 10080, false);
	CHECK(r2.accepted && r2.elapsedMs == 64 && ctrl.elapsed(10080) == 64, "second post-resume elapsed == 64");

	// Third post-resume VSync (+32ms) -> elapsed == 80ms.
	CHECK(ctrl.enqueueFromUiThread(resumeCmd.generation, MS(11096)), "third post-resume tick enqueued");
	const auto r3 = ctrl.processVsyncTick(MS(11096), 10096, false);
	CHECK(r3.accepted && r3.elapsedMs == 80 && ctrl.elapsed(10096) == 80, "third post-resume elapsed == 80");
}

static void testMultiSubscriberRefcountingAndReentrancy()
{
	UiVsyncController ctrl;
	int sub1Count = 0;
	int sub2Count = 0;
	int sub3Count = 0;
	int64_t lastSub1Ns = 0;

	// 1. Subscriber-only: starts Choreographer, NEVER calls advance().
	const auto s1 = ctrl.subscribe([&](int64_t ns) {
		sub1Count++;
		lastSub1Ns = ns;
	});
	CHECK(s1.id != 0, "sub1 has non-zero id");
	CHECK(s1.command.command == ChoreographerCommand::Start, "first subscriber starts choreographer");
	const uint64_t gen1 = s1.command.generation;

	CHECK(ctrl.enqueueFromUiThread(gen1, MS(500)), "sub-only tick enqueued");
	const auto t1 = ctrl.processVsyncTick(MS(500), 0, false);
	CHECK(t1.accepted && !t1.shouldAdvanceAnimation, "subscriber-only tick does NOT advance animation");
	CHECK(ctrl.dispatchSubscribers(t1.sampleNs) == 1, "1 subscriber invoked");
	CHECK(sub1Count == 1 && lastSub1Ns == MS(500), "sub1 received sampleNs");

	// 2. Animation starts while subscriber is already active -> no redundant Start.
	const auto animStart = ctrl.onAnimationStarted(MS(505));
	CHECK(animStart.command == ChoreographerCommand::None, "no redundant Start when already running for subscriber");
	CHECK(ctrl.currentGeneration() == gen1, "generation preserved across shared run");

	// Tick advances animation AND dispatches subscriber.
	CHECK(ctrl.enqueueFromUiThread(gen1, MS(516)), "shared tick enqueued");
	const auto t2 = ctrl.processVsyncTick(MS(516), 11, false);
	CHECK(t2.accepted && t2.shouldAdvanceAnimation, "shared tick advances animation");
	CHECK(ctrl.dispatchSubscribers(t2.sampleNs) == 1, "shared tick dispatches subscriber");
	CHECK(sub1Count == 2, "sub1 count == 2");

	// 3. Animation stops while subscriber is STILL active -> Choreographer stays running!
	const auto animStop = ctrl.onAnimationStopped();
	CHECK(animStop.command == ChoreographerCommand::None, "Choreographer stays running for active subscriber");
	CHECK(ctrl.isChoreographerRunning(), "choreographer still running");

	CHECK(ctrl.enqueueFromUiThread(gen1, MS(532)), "post-anim-stop tick enqueued");
	const auto t3 = ctrl.processVsyncTick(MS(532), 0, false);
	CHECK(t3.accepted && !t3.shouldAdvanceAnimation, "post-anim-stop tick does not advance animation");
	CHECK(ctrl.dispatchSubscribers(t3.sampleNs) == 1, "subscriber still receives ticks");
	CHECK(sub1Count == 3, "sub1 count == 3");

	// 4. Unsubscribe-during-callback safety:
	//    subA unsubscribes itself AND subB during callback; subC stays alive and MUST run.
	uint64_t idA = 0;
	uint64_t idB = 0;
	uint64_t idC = 0;
	int countA = 0;
	const auto sA = ctrl.subscribe([&](int64_t) {
		countA++;
		const auto c1 = ctrl.unsubscribe(idA);
		CHECK(c1.command == ChoreographerCommand::None, "unsubscribing self while others active does not stop");
		const auto c2 = ctrl.unsubscribe(idB);
		CHECK(c2.command == ChoreographerCommand::None, "unsubscribing sibling while others active does not stop");
	});
	idA = sA.id;
	const auto sB = ctrl.subscribe([&](int64_t) { sub2Count++; });
	idB = sB.id;
	const auto sC = ctrl.subscribe([&](int64_t) { sub3Count++; });
	idC = sC.id;

	CHECK(ctrl.enqueueFromUiThread(gen1, MS(548)), "reentrant tick enqueued");
	const auto t4 = ctrl.processVsyncTick(MS(548), 0, false);
	CHECK(t4.accepted, "reentrant tick accepted");
	ctrl.dispatchSubscribers(t4.sampleNs);
	CHECK(countA == 1, "subA ran once");
	CHECK(sub2Count == 0, "subB skipped after being unsubscribed by subA");
	CHECK(sub3Count == 1, "subC still ran cleanly");
	CHECK(ctrl.subscriberCount() == 2, "only sub1 and subC remain");

	// 5. Background pause & resume with subscribers only.
	const auto bgPause = ctrl.onBackgroundPausedChanged(true);
	CHECK(bgPause.command == ChoreographerCommand::Stop, "background pause stops subscriber-only choreographer");
	const auto bgResume = ctrl.onBackgroundPausedChanged(false);
	CHECK(bgResume.command == ChoreographerCommand::Start, "foreground resume restarts subscriber-only choreographer");
	CHECK(bgResume.generation > bgPause.generation, "resume bumped generation");

	// 6. Unsubscribe sub1 -> still running for subC; then subC unsubscribes itself inside callback -> stops!
	CHECK(ctrl.unsubscribe(s1.id).command == ChoreographerCommand::None, "subC keeps choreographer running");
	CommandResult selfStopCmd;
	const auto sLast = ctrl.subscribe([&](int64_t) {
		selfStopCmd = ctrl.unsubscribe(idC);
		// idC was unsubscribed, now unsubscribe self too:
	});
	// Cleanly unsubscribe idC first, then let sLast unsubscribe itself as the final subscriber.
	CHECK(ctrl.unsubscribe(idC).command == ChoreographerCommand::None, "sLast keeps choreographer running");
	uint64_t lastId = sLast.id;
	CommandResult finalStopCmd;
	ctrl.unsubscribe(lastId);
	CHECK(!ctrl.isChoreographerRunning(), "removing last subscriber stops choreographer");

	// Test last subscriber unsubscribing itself INSIDE its own callback:
	uint64_t selfId = 0;
	const auto sSelf = ctrl.subscribe([&](int64_t) { finalStopCmd = ctrl.unsubscribe(selfId); });
	selfId = sSelf.id;
	CHECK(sSelf.command.command == ChoreographerCommand::Start, "restarted for self-unsubscribing test");
	CHECK(ctrl.enqueueFromUiThread(sSelf.command.generation, MS(600)), "self-unsub tick enqueued");
	const auto t5 = ctrl.processVsyncTick(MS(600), 0, false);
	CHECK(t5.accepted, "self-unsub tick accepted");
	ctrl.dispatchSubscribers(t5.sampleNs);
	CHECK(finalStopCmd.command == ChoreographerCommand::Stop, "self-unsubscribe of last subscriber emits Stop");
	CHECK(!ctrl.isChoreographerRunning(), "choreographer stopped after self-unsubscribe");
	(void)selfStopCmd;

	// 7. Subscribing while backgrounded does NOT start Choreographer until resume.
	CHECK(ctrl.onBackgroundPausedChanged(true).command == ChoreographerCommand::None, "pause while idle is None");
	const auto bgSub = ctrl.subscribe([](int64_t) {});
	CHECK(bgSub.command.command == ChoreographerCommand::None, "subscribing while backgrounded does not start");
	CHECK(!ctrl.isChoreographerRunning(), "still stopped while backgrounded");
	const auto fgResume = ctrl.onBackgroundPausedChanged(false);
	CHECK(fgResume.command == ChoreographerCommand::Start, "resuming starts choreographer for pending subscriber");
	CHECK(ctrl.unsubscribe(bgSub.id).command == ChoreographerCommand::Stop, "cleanup stop");
}

int main()
{
	testGenerationFencingAndStaleQueuedTick();
	testDuplicateTimestampDeduplication();
	testForegroundResumeClockRebase();
	testMultiSubscriberRefcountingAndReentrancy();

	if (g_failures != 0) {
		std::fprintf(stderr, "FAILED: %d C++ assertion(s) failed\n", g_failures);
		return 1;
	}
	std::printf("PASS: C++17 UiVsyncController (4 test suites)\n");
	return 0;
}
"""


ANDROID_STUBS = {
    "android/os/Looper.java": """\
package android.os;
public final class Looper {
    private static final Looper MAIN = new Looper();
    public static Looper getMainLooper() { return MAIN; }
}
""",
    "android/os/Handler.java": """\
package android.os;
import java.util.ArrayDeque;
public class Handler {
    public static boolean deferMode = false;
    public static final ArrayDeque<Runnable> pending = new ArrayDeque<>();
    public Handler(Looper looper) {}
    public boolean post(Runnable r) {
        if (deferMode) {
            pending.addLast(r);
        } else {
            r.run();
        }
        return true;
    }
    public static void drainAll() {
        while (!pending.isEmpty()) {
            pending.removeFirst().run();
        }
    }
}
""",
    "android/util/Log.java": """\
package android.util;
public final class Log {
    public static int i(String tag, String msg) { return 0; }
}
""",
    "android/view/Choreographer.java": """\
package android.view;
import java.util.ArrayList;
import java.util.List;
public final class Choreographer {
    public interface FrameCallback {
        void doFrame(long frameTimeNanos);
    }
    private static final Choreographer INSTANCE = new Choreographer();
    public final List<FrameCallback> posted = new ArrayList<>();
    public int postCount = 0;
    public int removeCount = 0;

    public static Choreographer getInstance() { return INSTANCE; }

    public void postFrameCallback(FrameCallback cb) {
        postCount++;
        posted.add(cb);
    }

    public void removeFrameCallback(FrameCallback cb) {
        removeCount++;
        posted.removeIf(item -> item == cb);
    }

    public void fireNextFrame(long frameTimeNanos) {
        List<FrameCallback> batch = new ArrayList<>(posted);
        posted.clear();
        for (FrameCallback cb : batch) {
            cb.doFrame(frameTimeNanos);
        }
    }

    public void reset() {
        posted.clear();
        postCount = 0;
        removeCount = 0;
    }
}
""",
    "com/obsproject/studio/ObsDisplayHost.java": """\
package com.obsproject.studio;
public final class ObsDisplayHost {
    public static String readSystemProperty(String key) { return "0"; }
}
""",
    "com/obsproject/studio/ObsUiVsyncDriverTest.java": """\
package com.obsproject.studio;

import android.os.Handler;
import android.view.Choreographer;
import java.util.ArrayList;
import java.util.List;

public final class ObsUiVsyncDriverTest {
    private static int failures = 0;

    private static void check(boolean cond, String msg) {
        if (!cond) {
            System.err.println("FAIL [Java]: " + msg);
            failures++;
        }
    }

    public static void main(String[] args) {
        Choreographer ch = Choreographer.getInstance();
        List<String> events = new ArrayList<>();
        ObsUiVsyncDriver.testSink = (tok, gen, ns) -> events.add(tok + ":" + gen + ":" + ns);

        // 1. start(1) arms exactly 1 callback and delivers generation 1.
        ch.reset();
        Handler.deferMode = false;
        ObsUiVsyncDriver driver = new ObsUiVsyncDriver(42L);
        driver.start(1L);
        check(ch.posted.size() == 1, "start(1) posts exactly 1 callback");

        ch.fireNextFrame(100_000_000L);
        check(events.size() == 1 && "42:1:100000000".equals(events.get(0)),
                "first frame delivered with token=42 gen=1");
        check(ch.posted.size() == 1, "callback re-armed after first frame");

        // 2. Duplicate and non-monotonic timestamps filtered while keeping Choreographer armed.
        ch.fireNextFrame(100_000_000L); // exact duplicate
        ch.fireNextFrame(99_000_000L);  // backward
        check(events.size() == 1, "duplicate and backward timestamps filtered");
        check(ch.posted.size() == 1, "callback remains armed after filtered duplicate");

        ch.fireNextFrame(116_000_000L);
        check(events.size() == 2 && "42:1:116000000".equals(events.get(1)),
                "next monotonic frame delivered");

        // 3. Stale stop(1) arriving AFTER start(2) MUST NOT stop generation 2!
        driver.start(2L);
        check(ch.posted.size() == 1, "restart to gen 2 keeps single callback (no double-post)");
        driver.stop(1L); // stale stop from older generation
        check(ch.posted.size() == 1, "stale stop(1) did not remove gen 2 callback");
        ch.fireNextFrame(132_000_000L);
        check(events.size() == 3 && "42:2:132000000".equals(events.get(2)),
                "gen 2 continues running after stale stop(1)");

        // 4. Stale start(2) arriving AFTER stop(3) MUST NOT restart Choreographer!
        driver.stop(3L);
        check(ch.posted.isEmpty(), "stop(3) removed callback");
        driver.start(2L); // stale start from older generation
        check(ch.posted.isEmpty(), "stale start(2) ignored after stop(3)");

        // 5. Idle emits zero callbacks even if a stale FrameCallback reference fires.
        driver.start(4L);
        check(ch.posted.size() == 1, "start(4) armed callback");
        Choreographer.FrameCallback captured = ch.posted.get(0);
        driver.stop(5L);
        check(ch.posted.isEmpty(), "stop(5) removed callback");
        captured.doFrame(200_000_000L);
        check(events.size() == 3, "zero callbacks emitted while idle");

        // 6. close() permanently silences callbacks.
        driver.start(6L);
        check(ch.posted.size() == 1, "start(6) armed callback");
        Choreographer.FrameCallback capturedBeforeClose = ch.posted.get(0);
        driver.close();
        check(ch.posted.isEmpty(), "close() removed callback");
        capturedBeforeClose.doFrame(250_000_000L);
        driver.start(7L);
        driver.start();
        check(ch.posted.isEmpty(), "start() after close() ignored");
        check(events.size() == 3, "zero callbacks after close()");

        if (failures != 0) {
            System.err.println("FAILED: " + failures + " Java assertion(s) failed");
            System.exit(1);
        }
        System.out.println("PASS: JDK 17 ObsUiVsyncDriver (6 test cases)");
    }
}
""",
}


def run_cpp_tests() -> None:
    compiler = find_compiler()
    if not compiler:
        raise SystemExit("Host C++17 compiler not found (checked CXX, clang++, g++, c++, C:/msys64).")

    with tempfile.TemporaryDirectory(prefix="obs-ui-vsync-cpp-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_ui_vsync.cpp"
        exe = tmp_path / ("test_ui_vsync.exe" if os.name == "nt" else "test_ui_vsync")
        src.write_text(CPP_TEST_SRC, encoding="utf-8")

        cmd = [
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
        build = subprocess.run(cmd, text=True, capture_output=True)
        if build.stdout:
            print(build.stdout.rstrip())
        if build.stderr:
            print(build.stderr.rstrip(), file=sys.stderr)
        if build.returncode != 0:
            raise SystemExit(f"C++ compile failed ({build.returncode}): {' '.join(cmd)}")

        run = subprocess.run([str(exe)], text=True, capture_output=True)
        if run.stdout:
            print(run.stdout.rstrip())
        if run.stderr:
            print(run.stderr.rstrip(), file=sys.stderr)
        if run.returncode != 0:
            raise SystemExit(f"C++ unit tests failed ({run.returncode})")


def run_java_tests() -> None:
    javac = find_jdk_tool("javac")
    java = find_jdk_tool("java")
    if not javac or not java:
        raise SystemExit("JDK 17 javac/java not found. Set JAVA_HOME or install under ../build-tools/jdk-17*.")

    with tempfile.TemporaryDirectory(prefix="obs-ui-vsync-java-") as tmp:
        tmp_path = Path(tmp)
        src_root = tmp_path / "src"
        out_root = tmp_path / "out"
        out_root.mkdir()

        java_files: list[str] = []
        for rel, content in ANDROID_STUBS.items():
            dest = src_root / rel
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_text(content, encoding="utf-8")
            java_files.append(str(dest))

        # Copy the real ObsUiVsyncDriver.java unmodified into the temp source tree.
        real_dest = src_root / "com/obsproject/studio/ObsUiVsyncDriver.java"
        real_dest.parent.mkdir(parents=True, exist_ok=True)
        real_dest.write_text(JAVA_PATH.read_text(encoding="utf-8"), encoding="utf-8")
        java_files.append(str(real_dest))

        compile_res = subprocess.run(
            [javac, "-Xlint:all", "-Werror", "-d", str(out_root), *java_files],
            text=True,
            capture_output=True,
        )
        if compile_res.stdout:
            print(compile_res.stdout.rstrip())
        if compile_res.stderr:
            print(compile_res.stderr.rstrip(), file=sys.stderr)
        if compile_res.returncode != 0:
            raise SystemExit(f"Java compile failed ({compile_res.returncode})")

        run_res = subprocess.run(
            [java, "-cp", str(out_root), "com.obsproject.studio.ObsUiVsyncDriverTest"],
            text=True,
            capture_output=True,
        )
        if run_res.stdout:
            print(run_res.stdout.rstrip())
        if run_res.stderr:
            print(run_res.stderr.rstrip(), file=sys.stderr)
        if run_res.returncode != 0:
            raise SystemExit(f"Java unit tests failed ({run_res.returncode})")


def check_jni_contract() -> None:
    java_text = JAVA_PATH.read_text(encoding="utf-8")
    cpp_text = CPP_PATH.read_text(encoding="utf-8")

    if not re.search(
        r"private\s+static\s+native\s+void\s+nativeOnVsync\s*\(\s*long\s+\w+\s*,\s*long\s+\w+\s*,\s*long\s+\w+\s*\)\s*;",
        java_text,
    ):
        raise SystemExit("JNI contract mismatch: ObsUiVsyncDriver.java missing nativeOnVsync(long, long, long)")
    if '{"nativeOnVsync", "(JJJ)V"' not in cpp_text:
        raise SystemExit('JNI contract mismatch: OBSAndroidVSyncAnimationDriver.cpp missing {"nativeOnVsync", "(JJJ)V"')
    if 'callMethod<void>("start", "(J)V"' not in cpp_text or 'callMethod<void>("stop", "(J)V"' not in cpp_text:
        raise SystemExit("JNI contract mismatch: C++ missing start(J)V / stop(J)V calls")
    print("PASS: JNI contract lockstep (nativeOnVsync (JJJ)V, start(J)V, stop(J)V)")


def main() -> int:
    for path in (HPP_PATH, CPP_PATH, JAVA_PATH):
        if not path.is_file():
            raise SystemExit(f"Missing required source file: {path}")

    check_jni_contract()
    run_cpp_tests()
    run_java_tests()
    print("ALL PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
