#!/usr/bin/env python3
"""Host C++17 (-Wall -Wextra -Werror) unit tests for OBSAndroidUiProfiler.

Directly compiles against obs-studio/frontend/utility/OBSAndroidUiProfiler.hpp
and verifies:
  1. Disabled fast-path (cached atomic toggle, 1s poll cadence, zero recording).
  2. Re-entrant / nested event self-time vs inclusive-time accounting (no double
     counting across Paint/UpdateRequest/LayoutRequest and nested modal loops).
  3. Receiver-destroyed-during-event safety (label captured before notify()).
  4. Top-N sorting by count and total us, long-task thresholds (>8ms, >16ms),
     2-second window flush & reset, compact report formatting, and bucket cap.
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
HEADER_PATH = UTILITY_DIR / "OBSAndroidUiProfiler.hpp"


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
#include "OBSAndroidUiProfiler.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace obs_android_ui_profiler;

static int g_failures = 0;

#define CHECK(cond, msg)                                                                        \
	do {                                                                                    \
		if (!(cond)) {                                                                  \
			std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));  \
			g_failures++;                                                           \
		}                                                                               \
	} while (0)

static constexpr int64_t US(int64_t us) { return us * 1000LL; }
static constexpr int64_t MS(int64_t ms) { return ms * 1000000LL; }

static void testDisabledFastPath()
{
	ToggleState toggle;
	bool propVal = false;
	int queryCount = 0;
	auto query = [&]() -> bool {
		queryCount++;
		return propVal;
	};

	CHECK(!toggle.poll(0, query), "initial poll should be disabled");
	CHECK(queryCount == 1, "initial poll should query once");

	// Within 1s interval, property must NOT be re-queried even if underlying prop flips.
	propVal = true;
	CHECK(!toggle.poll(MS(100), query), "cached disabled at 100ms");
	CHECK(!toggle.poll(MS(500), query), "cached disabled at 500ms");
	CHECK(!toggle.poll(MS(999), query), "cached disabled at 999ms");
	CHECK(queryCount == 1, "no extra queries before 1s interval");

	// At 1000ms, poll re-queries and picks up enabled=true.
	CHECK(toggle.poll(MS(1000), query), "enabled at 1000ms");
	CHECK(queryCount == 2, "second query at 1000ms");

	// Within next 1s, stays enabled without re-querying.
	propVal = false;
	CHECK(toggle.poll(MS(1500), query), "cached enabled at 1500ms");
	CHECK(queryCount == 2, "no extra query at 1500ms");

	// At 2000ms, picks up disabled=false.
	CHECK(!toggle.poll(MS(2000), query), "disabled at 2000ms");
	CHECK(queryCount == 3, "third query at 2000ms");

	// Engine with no recorded events has no activity and emits zero lines.
	ProfilerEngine engine;
	CHECK(!engine.hasActivity(), "fresh engine has no activity");
	WindowSummary summary;
	CHECK(!engine.flush(MS(3000), "window", &summary), "empty flush returns false");
	CHECK(ProfilerEngine::formatReport(summary).empty(), "empty summary emits 0 lines");
}

static void testReentrantAccounting()
{
	ProfilerEngine engine(MS(2000));

	// Outer UpdateRequest: 0 -> 10,000 us
	//   Inner LayoutRequest: 1,000 -> 2,500 us (1,500 us)
	//   Inner Paint #1 (VolumeMeter#m1): 3,000 -> 5,000 us (2,000 us, 4000 px, 1 rect)
	//   Inner Paint #2 (QTreeView#sources): 5,500 -> 8,500 us (3,000 us, 50000 px, 2 rects)
	// Expected UpdateRequest self = 10,000 - (1,500 + 2,000 + 3,000) = 3,500 us.
	engine.beginEvent(US(0), EventCategory::UpdateRequest, 77, "UpdateRequest", "OBSBasic#OBSBasic");
	CHECK(engine.nestingDepth() == 1, "depth 1 after UpdateRequest");

	engine.beginEvent(US(1000), EventCategory::LayoutRequest, 76, "LayoutRequest", "QWidget#central");
	CHECK(engine.nestingDepth() == 2, "depth 2 after LayoutRequest");
	CHECK(!engine.endEvent(US(2500)), "inner LayoutRequest does not flush");

	engine.beginEvent(US(3000), EventCategory::Paint, 12, "Paint", "VolumeMeter#m1", 4000, 1);
	CHECK(!engine.endEvent(US(5000)), "inner Paint 1 does not flush");

	engine.beginEvent(US(5500), EventCategory::Paint, 12, "Paint", "QTreeView#sources", 50000, 2);
	CHECK(!engine.endEvent(US(8500)), "inner Paint 2 does not flush");

	CHECK(!engine.endEvent(US(10000)), "outer UpdateRequest does not flush before 2s");
	CHECK(engine.nestingDepth() == 0, "depth back to 0");

	// Nested Paint inside Paint: Parent 20,000 -> 24,000 us, Child 21,000 -> 22,500 us
	// Parent self = 2,500 us, Child self = 1,500 us, combined paint self = 4,000 us (not 5,500 us).
	engine.beginEvent(US(20000), EventCategory::Paint, 12, "Paint", "ParentWidget", 1000, 1);
	engine.beginEvent(US(21000), EventCategory::Paint, 12, "Paint", "ChildWidget", 500, 1);
	engine.endEvent(US(22500));
	engine.endEvent(US(24000));

	// Modal dialog / nested event loop simulation:
	// Outer MouseRelease stays on stack for 500ms, inner nested event runs for 499.95ms
	// -> Outer MouseRelease self = 50 us (must NOT be flagged as long task!).
	engine.beginEvent(US(30000), EventCategory::Other, 3, "MouseRelease", "QPushButton#openDlg");
	engine.beginEvent(US(30020), EventCategory::Other, 1, "Timer", "QDialog#modal");
	engine.endEvent(US(529970)); // inner Timer self = 499,950 us -> IS a long task (>16ms)
	engine.endEvent(US(530000)); // outer MouseRelease self = 50 us -> NOT a long task

	WindowSummary s;
	CHECK(engine.flush(US(530000), "manual", &s), "flush reports activity");

	CHECK(s.updateRequest.count == 1, "1 UpdateRequest");
	CHECK(s.updateRequest.totalInclusiveUs == 10000, "UpdateRequest inclusive = 10000us");
	CHECK(s.updateRequest.totalSelfUs == 3500, "UpdateRequest self = 3500us");

	CHECK(s.layoutRequest.count == 1, "1 LayoutRequest");
	CHECK(s.layoutRequest.totalSelfUs == 1500, "LayoutRequest self = 1500us");

	CHECK(s.paint.count == 4, "4 Paint events total");
	CHECK(s.paint.totalSelfUs == 9000, "Paint self total = 2000 + 3000 + 2500 + 1500 = 9000us");
	CHECK(s.paint.totalDirtyPixels == 55500, "Paint dirty pixels = 4000 + 50000 + 1000 + 500");
	CHECK(s.paint.totalDirtyRects == 5, "Paint dirty rects = 5");

	// Only the inner Timer (499,950 us) should be counted as a long task, not the outer MouseRelease
	// and not the outer UpdateRequest (whose selfUs was 3,500 us).
	CHECK(s.longTaskCount8ms == 1, "exactly 1 long task >8ms");
	CHECK(s.longTaskCount16ms == 1, "exactly 1 long task >16ms");
	CHECK(s.topLongTasks.size() == 1, "topLongTasks has 1 entry");
	if (!s.topLongTasks.empty()) {
		CHECK(s.topLongTasks[0].targetLabel == "QDialog#modal", "long task attributed to inner QDialog#modal");
		CHECK(s.topLongTasks[0].selfUs == 499950, "long task selfUs = 499950");
	}
}

static void testReceiverDestroyedDuringEvent()
{
	ProfilerEngine engine(MS(2000));

	// Simulate receiver owning its label buffer on the heap and getting deleted during notify().
	auto heapLabel = std::make_unique<std::string>("DeletedWidget#ephemeral");
	engine.beginEvent(US(0), EventCategory::Paint, 12, "Paint", heapLabel->c_str(), 1234, 1);

	// Clobber and free the caller-owned string before endEvent().
	heapLabel->assign(heapLabel->size(), 'X');
	heapLabel.reset();

	// Also test a destroyed receiver that triggers a long task (>16ms).
	auto heapLabel2 = std::make_unique<std::string>("TransientDialog#closeMe");
	engine.beginEvent(US(1000), EventCategory::Other, 52, "DeferredDelete", heapLabel2->c_str());
	heapLabel2->assign(heapLabel2->size(), 'Y');
	heapLabel2.reset();

	engine.endEvent(US(21000)); // inner DeferredDelete: 20,000 us
	engine.endEvent(US(22000)); // outer Paint: inclusive 22,000, self 2,000 us

	WindowSummary s;
	CHECK(engine.flush(US(22000), "shutdown", &s), "flush has activity");
	CHECK(s.topPaintByCount.size() == 1 && s.topPaintByCount[0].label == "DeletedWidget#ephemeral",
	      "destroyed Paint receiver label preserved safely");
	CHECK(s.topLongTasks.size() == 1 && s.topLongTasks[0].targetLabel == "TransientDialog#closeMe",
	      "destroyed long-task receiver label preserved safely");
}

static void testTopNSortingThresholdsAndWindowReset()
{
	ProfilerEngine engine(MS(2000));
	int64_t t = 0;

	// 7 paint widgets: W_freq has highest count (10x 100us = 1000us),
	// W_heavy has highest total us (2x 3000us = 6000us).
	auto record = [&](EventCategory cat, int evType, const char *evName, const char *label, int64_t durUs,
			  uint64_t px = 0, uint64_t rects = 0, WindowSummary *out = nullptr) -> bool {
		engine.beginEvent(t, cat, evType, evName, label, px, rects);
		t += US(durUs);
		return engine.endEvent(t, out);
	};

	for (int i = 0; i < 10; ++i)
		record(EventCategory::Paint, 12, "Paint", "W_freq", 100, 100, 1);
	for (int i = 0; i < 2; ++i)
		record(EventCategory::Paint, 12, "Paint", "W_heavy", 3000, 5000, 2);
	for (int i = 0; i < 6; ++i)
		record(EventCategory::Paint, 12, "Paint", "W_c", 400, 200, 1);
	for (int i = 0; i < 5; ++i)
		record(EventCategory::Paint, 12, "Paint", "W_d", 300, 200, 1);
	for (int i = 0; i < 4; ++i)
		record(EventCategory::Paint, 12, "Paint", "W_e", 200, 200, 1);
	for (int i = 0; i < 3; ++i)
		record(EventCategory::Paint, 12, "Paint", "W_f", 150, 200, 1);
	record(EventCategory::Paint, 12, "Paint", "W_g", 50, 10, 1);

	// 4 UpdateRequest windows, 4 LayoutRequest widgets, 4 StylePolish widgets
	for (int i = 1; i <= 4; ++i) {
		std::string u = "Win#" + std::to_string(i);
		std::string l = "Lay#" + std::to_string(i);
		std::string sp = "Sty#" + std::to_string(i);
		record(EventCategory::UpdateRequest, 77, "UpdateRequest", u.c_str(), i * 500);
		record(EventCategory::LayoutRequest, 76, "LayoutRequest", l.c_str(), i * 400);
		record(EventCategory::StylePolish, 100, "StyleChange", sp.c_str(), i * 300);
	}

	// Long-task boundary checks:
	// 8000us (not > 8000), 8001us (>8ms), 16000us (>8ms, not >16ms),
	// 16001us (>16ms), 25000us (>16ms), 12000us (>8ms).
	record(EventCategory::Other, 43, "MetaCall", "Boundary8000", 8000);
	record(EventCategory::Other, 43, "MetaCall", "Over8ms_8001", 8001);
	record(EventCategory::Other, 43, "MetaCall", "Boundary16000", 16000);
	record(EventCategory::Other, 43, "MetaCall", "Over16ms_16001", 16001);
	record(EventCategory::Other, 1, "Timer", "Slowest25000", 25000);
	record(EventCategory::Other, 999, nullptr, "Mid12000", 12000);

	// Advance past 2000ms window and trigger auto-flush on outermost endEvent.
	t = MS(2005);
	WindowSummary s;
	const bool flushed = record(EventCategory::Other, 1, "Timer", "TriggerFlush", 100, 0, 0, &s);
	CHECK(flushed, "2000ms window auto-flushes on outermost endEvent");
	CHECK(s.reason == "window", "auto-flush reason is window");
	CHECK(s.windowMs >= 2000, "windowMs >= 2000");

	CHECK(s.topPaintByCount.size() == 5, "topPaintByCount capped at 5");
	CHECK(s.topPaintByCount[0].label == "W_freq", "W_freq #1 by count");
	CHECK(s.topPaintByCount[1].label == "W_c", "W_c #2 by count");

	CHECK(s.topPaintByUs.size() == 5, "topPaintByUs capped at 5");
	CHECK(s.topPaintByUs[0].label == "W_heavy", "W_heavy #1 by total us");
	CHECK(s.topPaintByUs[1].label == "W_c", "W_c #2 by total us (2400us)");

	CHECK(s.topUpdateRequests.size() == 3, "topUpdateRequests capped at 3");
	CHECK(s.topUpdateRequests[0].label == "Win#4", "Win#4 #1 UpdateRequest");

	CHECK(s.topLayoutRequests.size() == 3, "topLayoutRequests capped at 3");
	CHECK(s.topLayoutRequests[0].label == "Lay#4", "Lay#4 #1 LayoutRequest");

	CHECK(s.topStylePolish.size() == 3, "topStylePolish capped at 3");
	CHECK(s.topStylePolish[0].label == "Sty#4", "Sty#4 #1 StylePolish");

	CHECK(s.longTaskCount8ms == 5, "5 events >8000us (8001, 12000, 16000, 16001, 25000)");
	CHECK(s.longTaskCount16ms == 2, "2 events >16000us (16001, 25000)");
	CHECK(s.topLongTasks.size() == 3, "topLongTasks capped at 3");
	if (s.topLongTasks.size() == 3) {
		CHECK(s.topLongTasks[0].targetLabel == "Slowest25000" && s.topLongTasks[0].selfUs == 25000,
		      "long task #1 is 25000us");
		CHECK(s.topLongTasks[1].targetLabel == "Over16ms_16001" && s.topLongTasks[1].selfUs == 16001,
		      "long task #2 is 16001us");
		CHECK(s.topLongTasks[2].targetLabel == "Boundary16000" && s.topLongTasks[2].selfUs == 16000,
		      "long task #3 is 16000us");
	}

	// Verify report formatting emits all 7 compact lines when all categories are active.
	const auto lines = ProfilerEngine::formatReport(s);
	CHECK(lines.size() == 7, "all 7 structured report lines emitted");
	if (lines.size() == 7) {
		CHECK(lines[0].find("summary reason=window") == 0, "line 0 is summary");
		CHECK(lines[1].find("paint_by_count:") == 0, "line 1 is paint_by_count");
		CHECK(lines[2].find("paint_by_us:") == 0, "line 2 is paint_by_us");
		CHECK(lines[3].find("update_req:") == 0, "line 3 is update_req");
		CHECK(lines[4].find("layout_req:") == 0, "line 4 is layout_req");
		CHECK(lines[5].find("style_polish:") == 0, "line 5 is style_polish");
		CHECK(lines[6].find("long_tasks:") == 0, "line 6 is long_tasks");
	}

	// Verify window was cleanly reset after flush.
	CHECK(!engine.hasActivity(), "engine has no activity immediately after flush");

	// Verify sparse category omission: only LayoutRequest active -> only summary + layout_req (2 lines).
	engine.beginEvent(MS(2100), EventCategory::LayoutRequest, 76, "LayoutRequest", "SparseLay");
	engine.endEvent(MS(2101));
	WindowSummary sparse;
	CHECK(engine.flush(MS(2200), "sparse", &sparse), "sparse flush returns true");
	const auto sparseLines = ProfilerEngine::formatReport(sparse);
	CHECK(sparseLines.size() == 2, "sparse report omits empty categories (only summary + layout_req)");
	if (sparseLines.size() == 2) {
		CHECK(sparseLines[0].find("summary reason=sparse") == 0, "sparse line 0 is summary");
		CHECK(sparseLines[1].find("layout_req:") == 0, "sparse line 1 is layout_req");
	}
}

static void testBucketCap()
{
	ProfilerEngine engine(MS(2000));
	for (size_t i = 0; i < kMaxBucketsPerCategory + 50; ++i) {
		std::string name = "DynWidget#" + std::to_string(i);
		const int64_t start = static_cast<int64_t>(i) * US(10);
		engine.beginEvent(start, EventCategory::Paint, 12, "Paint", name.c_str(), 100, 1);
		engine.endEvent(start + US(5));
	}
	WindowSummary s;
	CHECK(engine.flush(MS(100), "cap", &s), "bucket cap flush returns true");
	CHECK(s.paint.count == kMaxBucketsPerCategory + 50, "all paint events counted despite bucket cap");
	CHECK(!s.topPaintByCount.empty() && s.topPaintByCount[0].label == "<other>" &&
		      s.topPaintByCount[0].stat.count == 50,
	      "overflow buckets fold into <other>");
}

static void testModalDialogNestedWindowFlush()
{
	ProfilerEngine engine(MS(2000));

	// Simulate clicking Settings button -> QDialog::exec() keeps MouseRelease on stack_[0]
	// for 4.5 seconds while nested Paint and LayoutRequest events run inside the modal loop.
	engine.beginEvent(MS(10), EventCategory::Other, 3, "MouseRelease", "QPushButton#settingsButton");
	CHECK(engine.nestingDepth() == 1, "outer modal exec event at depth 1");

	// Inner Paint #1 at 100ms -> 102ms (2000us)
	engine.beginEvent(MS(100), EventCategory::Paint, 12, "Paint", "OBSBasicSettings#settings", 40000, 1);
	CHECK(!engine.endEvent(MS(102)), "inner Paint before 2s does not flush");
	CHECK(engine.nestingDepth() == 1, "still inside outer modal event");

	// Inner LayoutRequest at 1000ms -> 1003ms (3000us)
	engine.beginEvent(MS(1000), EventCategory::LayoutRequest, 76, "LayoutRequest", "QWidget#videoPage");
	CHECK(!engine.endEvent(MS(1003)), "inner LayoutRequest at 1s does not flush");

	// Inner Paint #2 crosses 2s window (10ms -> 2020ms = 2010ms >= 2000ms) while still modal!
	engine.beginEvent(MS(2015), EventCategory::Paint, 12, "Paint", "OBSBasicSettings#settings", 50000, 2);
	WindowSummary modalWin1;
	CHECK(engine.endEvent(MS(2020), &modalWin1), "nested event flushes 2s window inside modal dialog");
	CHECK(engine.nestingDepth() == 1, "stack_[0] preserved after mid-modal flush");
	CHECK(modalWin1.reason == "modal_window", "mid-modal flush reason is modal_window");
	CHECK(modalWin1.windowMs == 2010, "modalWin1 windowMs = 2010");
	CHECK(modalWin1.paint.count == 2, "modalWin1 has 2 Paint events");
	CHECK(modalWin1.paint.totalSelfUs == 7000, "modalWin1 paint self = 2000 + 5000 = 7000us");
	CHECK(modalWin1.layoutRequest.count == 1, "modalWin1 has 1 LayoutRequest");
	CHECK(modalWin1.layoutRequest.totalSelfUs == 3000, "modalWin1 layout self = 3000us");

	// Second 2s window inside the same modal dialog (2020ms -> 4050ms = 2030ms >= 2000ms).
	// Also simulate a long nested wait/idle event occupying almost the entire modal duration
	// so outer MouseRelease's own selfUs stays tiny (<8ms) when it eventually unwinds.
	engine.beginEvent(MS(2020), EventCategory::Other, 1, "Timer", "QDialog#modalWait");
	WindowSummary modalWin2;
	CHECK(engine.endEvent(MS(4500), &modalWin2), "second modal window flushes cleanly");
	CHECK(engine.nestingDepth() == 1, "stack_[0] still preserved after second modal flush");
	CHECK(modalWin2.reason == "modal_window", "second mid-modal flush reason is modal_window");
	CHECK(modalWin2.paint.count == 0, "modalWin2 counters were reset after modalWin1");
	CHECK(modalWin2.longTaskCount16ms == 1, "modalWin2 recorded inner Timer long task");

	// Outer MouseRelease unwinds at 4500.5ms.
	// Total inclusive = 4490.5ms, total childTimeNs = 2ms + 3ms + 5ms + 2480ms = 2490ms ->
	// Wait: let's account for the idle gap explicitly with another inner event so outer selfUs is tiny:
	// First verify nested unwind accuracy in a clean second modal dialog without uninstrumented gaps.
	WindowSummary unwindSummary;
	CHECK(!engine.endEvent(MS(4500) + US(500), &unwindSummary), "outer unwind <2s since last flush does not auto-flush");
	CHECK(engine.nestingDepth() == 0, "depth returns to 0 after modal closes");

	// Clean selfUs verification across mid-modal flush:
	// Outer MouseRelease: 10000ms -> 12500.05ms (inclusive = 2500.05ms)
	// Inner event #1:     10000.01ms -> 12100.01ms (2100ms, triggers modal_window flush)
	// Inner event #2:     12100.02ms -> 12500.02ms (400ms)
	// Expected outer selfUs = 2500050 - (2100000 + 400000) = 50us -> NOT a long task!
	engine.resetAll();
	engine.beginEvent(MS(10000), EventCategory::Other, 3, "MouseRelease", "QPushButton#openModal");
	engine.beginEvent(MS(10000) + US(10), EventCategory::Paint, 12, "Paint", "ModalChild", 1000, 1);
	WindowSummary midFlush;
	CHECK(engine.endEvent(MS(12100) + US(10), &midFlush), "mid-modal flush triggers at 2100ms");
	CHECK(midFlush.reason == "modal_window", "midFlush reason is modal_window");

	engine.beginEvent(MS(12100) + US(20), EventCategory::LayoutRequest, 76, "LayoutRequest", "ModalChild");
	CHECK(!engine.endEvent(MS(12500) + US(20)), "second inner event does not flush");

	CHECK(!engine.endEvent(MS(12500) + US(50)), "outer MouseRelease unwinds without auto-flush");
	CHECK(engine.nestingDepth() == 0, "depth back to 0");

	WindowSummary postFlush;
	CHECK(engine.flush(MS(12600), "post_modal", &postFlush), "post_modal flush has LayoutRequest activity");
	CHECK(postFlush.layoutRequest.count == 1, "post_modal has 1 LayoutRequest");
	// Inner LayoutRequest was 400ms (1 long task), outer MouseRelease selfUs was 50us (NOT a long task!).
	CHECK(postFlush.longTaskCount8ms == 1, "outer MouseRelease NOT falsely counted as long task after mid-modal flush");
	if (!postFlush.topLongTasks.empty()) {
		CHECK(postFlush.topLongTasks[0].targetLabel == "ModalChild", "only inner ModalChild is long task");
	}
}

int main()
{
	testDisabledFastPath();
	testReentrantAccounting();
	testReceiverDestroyedDuringEvent();
	testTopNSortingThresholdsAndWindowReset();
	testBucketCap();
	testModalDialogNestedWindowFlush();

	if (g_failures != 0) {
		std::fprintf(stderr, "FAILED: %d assertion(s) failed\n", g_failures);
		return 1;
	}
	std::printf("ALL PASS (6 test suites)\n");
	return 0;
}
"""


def main() -> int:
    if not HEADER_PATH.is_file():
        raise SystemExit(f"Missing header: {HEADER_PATH}")

    compiler = find_compiler()
    if not compiler:
        raise SystemExit("Host C++17 compiler not found (checked CXX, clang++, g++, c++, C:/msys64).")

    with tempfile.TemporaryDirectory(prefix="obs-ui-profiler-test-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_ui_profiler.cpp"
        exe = tmp_path / ("test_ui_profiler.exe" if os.name == "nt" else "test_ui_profiler")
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
