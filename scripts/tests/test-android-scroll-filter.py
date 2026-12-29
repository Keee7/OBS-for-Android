#!/usr/bin/env python3
"""Host C++17 (-Wall -Wextra -Werror) unit tests for OBSAndroidScrollFilter.

Directly compiles against obs-studio/frontend/utility/OBSAndroidScrollFilter.hpp
(zero Qt/Android dependencies) and embeds a faithful replica of Qt 6.12.1's
QScrollerPrivate::updateVelocity() (qscroller.cpp:996-1039) and Qt's
MouseButtonRelease move-split behavior.

Verifies:
  1. Unfiltered control test: ACTION_UP resampling overshoot (-7 dip) + burst
     dt=1ms flips QScroller velocity to the opposite sign (reproduces the bug).
  2. Filtered ACTION_UP resampling overshoot (pull-down & pull-up, 1..40 dip,
     with Qt split-MouseMove + MouseButtonRelease under fromTouchEnd=true):
     zero sign flip, velocity stays strongly in intended direction.
  3. GUI-thread stall + burst drain: event timestamps (8ms cadence) vs
     compressed fallbackClockMs (1ms burst): velocity uses true event
     timestamps and matches smooth cadence.
  4. Pre-release finger-lift rollback jitter on last 1-2 ACTION_MOVE samples
     (-3, -9, -13.5 dip < 14 dip) followed by ACTION_UP: jitter suppressed,
     velocity preserved in intended direction.
  5. Deliberate mid-drag direction reversal: drag down 150 dip, then reverse UP
     past 14 dip (60 dip total): confirms reversal cleanly and flings upward.
  6. Drag-and-stop (pause >= 100ms with +/-2 dip tremor before lifting):
     releaseVelocity cleanly zeroes to 0 (no accidental fling).
  7. Catch-and-tap on running scroll (beginDrag -> filterRelease with no move):
     zero displacement, clean stop.
  8. 2D / independent axes: vertical swipe with horizontal wobble, and
     horizontal swipe (QTabBar) with vertical jitter.
  9. Fallback clock (rawEventTsMs == 0), clock-epoch consistency, and
     non-monotonic timestamp clamping (deltaTime >= 0 always).
 10. Non-TouchEnd synthesized release (fromTouchEnd=false) with small reverse
     snap (< 14 dip) still cannot flip velocity.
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
HEADER_PATH = UTILITY_DIR / "OBSAndroidScrollFilter.hpp"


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
#include "OBSAndroidScrollFilter.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

using namespace obs_android_scroll_filter;

static int g_failures = 0;

#define CHECK(cond, msg)                                                                       \
	do {                                                                                   \
		if (!(cond)) {                                                                 \
			std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
			g_failures++;                                                          \
		}                                                                              \
	} while (0)

struct Vec2 {
	double x = 0.0;
	double y = 0.0;
};

/* Faithful replica of Qt 6.12.1 QScrollerPrivate::updateVelocity()
 * (qscroller.cpp:996-1039) + InputPress/InputMove/InputRelease handling.
 *
 * Sign convention matches Qt QScroller: dragging finger down (+dy) scrolls
 * content upward (-vy), dragging finger up (-dy) scrolls content downward (+vy).
 */
struct QScrollerSim {
	static constexpr double kPpm = 5726.0;
	static constexpr double kDragVelocitySmoothingFactor = 0.8;
	static constexpr double kMinimumVelocity = 0.05;
	static constexpr double kMaximumVelocity = 0.5;
	static constexpr int64_t kStopPauseMs = 100;

	Vec2 lastPos{};
	int64_t lastTsMs = 0;
	Vec2 releaseVelocity{};
	bool active = false;

	void inputPress(double x, double y, int64_t tsMs)
	{
		lastPos = {x, y};
		lastTsMs = tsMs;
		releaseVelocity = {0.0, 0.0};
		active = true;
	}

	void updateVelocity(double dxPx, double dyPx, int64_t deltaTimeMs)
	{
		if (deltaTimeMs <= 0)
			return;

		double dpx = dxPx;
		double dpy = dyPx;
		const double dt = static_cast<double>(deltaTimeMs);
		const double manhattanSpeed = (std::abs(dxPx) + std::abs(dyPx)) / dt;
		// Mirror qscroller.cpp:1013 (2.5 mm/ms sanity cap)
		if ((manhattanSpeed / kPpm) * 1000.0 > 2.5) {
			const double scale = (2.5 * kPpm / 1000.0) / manhattanSpeed;
			dpx = dxPx * scale;
			dpy = dyPx * scale;
		}

		double newVx = -dpx / dt * 1000.0 / kPpm;
		double newVy = -dpy / dt * 1000.0 / kPpm;
		const double smoothing = kDragVelocitySmoothingFactor * std::min(dt, 50.0) / 50.0;

		auto signOf = [](double v) -> int { return (v < 0.0) ? -1 : ((v > 0.0) ? 1 : 0); };

		// Exact mirror of qscroller.cpp:1022-1036:
		// Only smooth when already moving, deltaTime < 100ms, and newV is 0 or same sign.
		// Opposite-sign newV bypasses smoothing and overwrites releaseVelocity directly!
		if ((releaseVelocity.x != 0.0 || releaseVelocity.y != 0.0) && deltaTimeMs < kStopPauseMs) {
			if (newVx == 0.0 || signOf(releaseVelocity.x) == signOf(newVx))
				newVx = newVx * smoothing + releaseVelocity.x * (1.0 - smoothing);
			if (newVy == 0.0 || signOf(releaseVelocity.y) == signOf(newVy))
				newVy = newVy * smoothing + releaseVelocity.y * (1.0 - smoothing);
		}

		releaseVelocity.x = std::clamp(newVx, -kMaximumVelocity, kMaximumVelocity);
		releaseVelocity.y = std::clamp(newVy, -kMaximumVelocity, kMaximumVelocity);
	}

	void inputMove(double x, double y, int64_t tsMs)
	{
		if (!active)
			return;
		const int64_t dt = tsMs - lastTsMs;
		updateVelocity(x - lastPos.x, y - lastPos.y, dt);
		lastPos = {x, y};
		lastTsMs = tsMs;
	}

	Vec2 inputRelease(double x, double y, int64_t tsMs)
	{
		if (!active)
			return {0.0, 0.0};
		const int64_t dt = tsMs - lastTsMs;
		if (dt > 0)
			updateVelocity(x - lastPos.x, y - lastPos.y, dt);
		lastPos = {x, y};
		lastTsMs = tsMs;
		active = false;

		Vec2 out = releaseVelocity;
		if (std::abs(out.x) < kMinimumVelocity)
			out.x = 0.0;
		if (std::abs(out.y) < kMinimumVelocity)
			out.y = 0.0;
		releaseVelocity = out;
		return out;
	}
};

// Simulates Qt's QGuiApplicationPrivate::processMouseEvent() behavior on TouchEnd:
// when ACTION_UP has a different coordinate from the last ACTION_MOVE, Qt splits it
// into a synthesized MouseMove followed immediately by MouseButtonRelease.
static Vec2 dispatchQtTouchEndUnfiltered(QScrollerSim &sim, double upX, double upY, int64_t tsMs)
{
	if (upX != sim.lastPos.x || upY != sim.lastPos.y)
		sim.inputMove(upX, upY, tsMs);
	return sim.inputRelease(upX, upY, tsMs);
}

static Vec2 dispatchQtTouchEndFiltered(QScrollerSim &sim, TouchScrollInputFilter &filter, double upX, double upY,
				       uint64_t rawEventTsMs, int64_t fallbackClockMs, bool movedOnUp)
{
	if (movedOnUp) {
		const auto mv = filter.filterMove(upX, upY, rawEventTsMs, fallbackClockMs, /*fromTouchEnd=*/true);
		if (mv.deliver)
			sim.inputMove(mv.x, mv.y, mv.tsMs);
	}
	const auto rel = filter.filterRelease(upX, upY, rawEventTsMs, fallbackClockMs, /*fromTouchEnd=*/true);
	return sim.inputRelease(rel.x, rel.y, rel.tsMs);
}

// 1. Unfiltered control test: demonstrate exact bug reproduction.
static void testUnfilteredControlReproducesBug()
{
	QScrollerSim sim;
	// Smooth downward drag (+y): finger moves 0 -> 160 dip over 80ms (20 dip per 10ms = ~0.35 m/s -> vy < 0).
	sim.inputPress(100.0, 0.0, 1000);
	for (int i = 1; i <= 8; ++i)
		sim.inputMove(100.0, i * 20.0, 1000 + i * 10);
	CHECK(sim.releaseVelocity.y < -0.25, "Control: dragging down establishes strong negative vy");

	// Android ACTION_UP resampling overshoot (-7 dip) arriving in a GUI-thread burst (dt = 1ms).
	const Vec2 vel = dispatchQtTouchEndUnfiltered(sim, 100.0, 160.0 - 7.0, 1081);
	CHECK(vel.y > 0.3, "Control: unfiltered -7 dip overshoot + 1ms burst flips vy to opposite (positive) sign");
}

// 2. Filtered ACTION_UP resampling overshoot (both pull-down and pull-up, 1..40 dip).
static void testFilteredActionUpOvershoot()
{
	const double overshoots[] = {1.0, 3.0, 7.0, 14.0, 25.0, 40.0};
	for (double ov : overshoots) {
		// Pull-down (+y -> vy < 0) with upward (-y) overshoot on ACTION_UP
		{
			QScrollerSim sim;
			TouchScrollInputFilter f;
			const int64_t t0 = 5000;
			sim.inputPress(100.0, 0.0, t0);
			f.beginDrag(100.0, 0.0, t0, true);
			for (int i = 1; i <= 10; ++i) {
				const uint64_t evTs = static_cast<uint64_t>(t0 + i * 8);
				const auto st = f.filterMove(100.0, i * 18.0, evTs, t0 + i, false);
				CHECK(st.deliver, "Pull-down: forward move delivered");
				sim.inputMove(st.x, st.y, st.tsMs);
			}
			const Vec2 vel = dispatchQtTouchEndFiltered(sim, f, 100.0, 180.0 - ov,
								    static_cast<uint64_t>(t0 + 88), t0 + 11, true);
			CHECK(vel.y < -0.25, "Pull-down: filtered ACTION_UP overshoot preserves strong negative vy");
			CHECK(!f.active, "Pull-down: filter reset after release");
		}

		// Pull-up (-y -> vy > 0) with downward (+y) overshoot on ACTION_UP
		{
			QScrollerSim sim;
			TouchScrollInputFilter f;
			const int64_t t0 = 6000;
			sim.inputPress(100.0, 400.0, t0);
			f.beginDrag(100.0, 400.0, t0, true);
			for (int i = 1; i <= 10; ++i) {
				const uint64_t evTs = static_cast<uint64_t>(t0 + i * 8);
				const auto st = f.filterMove(100.0, 400.0 - i * 18.0, evTs, t0 + i, false);
				CHECK(st.deliver, "Pull-up: forward move delivered");
				sim.inputMove(st.x, st.y, st.tsMs);
			}
			const Vec2 vel = dispatchQtTouchEndFiltered(sim, f, 100.0, 220.0 + ov,
								    static_cast<uint64_t>(t0 + 88), t0 + 11, true);
			CHECK(vel.y > 0.25, "Pull-up: filtered ACTION_UP overshoot preserves strong positive vy");
			CHECK(!f.active, "Pull-up: filter reset after release");
		}
	}
}

// 3. GUI-thread stall + burst drain: event timestamps (8ms cadence) vs compressed fallbackClockMs (1ms burst).
static void testBurstDrainUsesEventTimestamps()
{
	// Reference smooth cadence: 10 dip every 8ms (~0.218 m/s).
	QScrollerSim smoothSim;
	TouchScrollInputFilter smoothFilter;
	smoothSim.inputPress(50.0, 0.0, 10000);
	smoothFilter.beginDrag(50.0, 0.0, 10000, true);
	for (int i = 1; i <= 10; ++i) {
		const uint64_t evTs = static_cast<uint64_t>(10000 + i * 8);
		const auto st = smoothFilter.filterMove(50.0, i * 10.0, evTs, static_cast<int64_t>(evTs), false);
		smoothSim.inputMove(st.x, st.y, st.tsMs);
	}
	const Vec2 smoothVel = dispatchQtTouchEndFiltered(smoothSim, smoothFilter, 50.0, 100.0, 10088, 10088, false);

	// Stalled GUI thread draining all 10 events in 1ms bursts on fallbackClockMs,
	// while rawEventTsMs retains true 8ms hardware cadence.
	QScrollerSim burstSim;
	TouchScrollInputFilter burstFilter;
	burstSim.inputPress(50.0, 0.0, 10000);
	burstFilter.beginDrag(50.0, 0.0, 10000, true);
	for (int i = 1; i <= 10; ++i) {
		const uint64_t evTs = static_cast<uint64_t>(10000 + i * 8);
		const int64_t compressedFallback = 10050 + i; // 1ms apart
		const auto st = burstFilter.filterMove(50.0, i * 10.0, evTs, compressedFallback, false);
		CHECK(st.tsMs == static_cast<int64_t>(evTs), "Burst drain: uses true event timestamp");
		burstSim.inputMove(st.x, st.y, st.tsMs);
	}
	const Vec2 burstVel = dispatchQtTouchEndFiltered(burstSim, burstFilter, 50.0, 100.0, 10088, 10061, false);

	CHECK(std::abs(burstVel.y - smoothVel.y) < 1e-9,
	      "Burst drain: velocity with event timestamps matches smooth cadence exactly");
	CHECK(burstVel.y < -0.15 && burstVel.y > -0.35, "Burst drain: velocity is realistic (not pegged at max)");
}

// 4. Pre-release finger-lift rollback jitter on last 1-2 ACTION_MOVE samples (< 14 dip) + ACTION_UP.
static void testPreReleaseFingerLiftJitter()
{
	const double jitters[] = {3.0, 9.0, 13.5};
	for (double j : jitters) {
		QScrollerSim sim;
		TouchScrollInputFilter f;
		const int64_t t0 = 20000;
		sim.inputPress(100.0, 0.0, t0);
		f.beginDrag(100.0, 0.0, t0, true);
		for (int i = 1; i <= 8; ++i) {
			const auto st = f.filterMove(100.0, i * 20.0, static_cast<uint64_t>(t0 + i * 8), t0 + i * 8,
						     false);
			sim.inputMove(st.x, st.y, st.tsMs);
		}
		// Last 2 ACTION_MOVE samples roll back by j/2 and j (< 14 dip).
		const auto m1 = f.filterMove(100.0, 160.0 - j * 0.5, static_cast<uint64_t>(t0 + 72), t0 + 72, false);
		const auto m2 = f.filterMove(100.0, 160.0 - j, static_cast<uint64_t>(t0 + 80), t0 + 80, false);
		CHECK(!m1.deliver, "Finger-lift jitter sample 1 suppressed");
		CHECK(!m2.deliver, "Finger-lift jitter sample 2 suppressed");

		const Vec2 vel = dispatchQtTouchEndFiltered(sim, f, 100.0, 160.0 - j - 2.0,
							    static_cast<uint64_t>(t0 + 88), t0 + 88, true);
		CHECK(vel.y < -0.25, "Finger-lift jitter: velocity preserved in intended direction (no dead-stop/flip)");
	}
}

// 5. Deliberate mid-drag direction reversal: drag down 150 dip, then reverse UP past 14 dip (60 dip total).
static void testDeliberateDirectionReversal()
{
	QScrollerSim sim;
	TouchScrollInputFilter f;
	const int64_t t0 = 30000;
	sim.inputPress(100.0, 0.0, t0);
	f.beginDrag(100.0, 0.0, t0, true);

	// Drag down 150 dip (10 steps of 15 dip @ 8ms)
	for (int i = 1; i <= 10; ++i) {
		const auto st = f.filterMove(100.0, i * 15.0, static_cast<uint64_t>(t0 + i * 8), t0 + i * 8, false);
		CHECK(st.deliver, "Reversal phase 1: downward move delivered");
		sim.inputMove(st.x, st.y, st.tsMs);
	}
	CHECK(f.y.dominantDir == 1, "Reversal phase 1: dominantDir latched to +1");

	// Reverse UP 60 dip (6 steps of -10 dip @ 8ms):
	// Step 1 (-10 dip) is suppressed (< 14 dip); Step 2 (-20 dip) confirms reversal and switches dominantDir to -1!
	int deliveredUp = 0;
	for (int i = 1; i <= 6; ++i) {
		const int64_t ts = t0 + 80 + i * 8;
		const auto st = f.filterMove(100.0, 150.0 - i * 10.0, static_cast<uint64_t>(ts), ts, false);
		if (i == 1)
			CHECK(!st.deliver, "Reversal phase 2: -10 dip still below 14 dip threshold");
		else
			CHECK(st.deliver, "Reversal phase 2: >= 14 dip confirms reversal and delivers");
		if (st.deliver) {
			deliveredUp++;
			sim.inputMove(st.x, st.y, st.tsMs);
		}
	}
	CHECK(deliveredUp == 5, "Reversal phase 2: 5 upward moves delivered");
	CHECK(f.y.dominantDir == -1, "Reversal phase 2: dominantDir flipped to -1");

	const Vec2 vel = dispatchQtTouchEndFiltered(sim, f, 100.0, 90.0, static_cast<uint64_t>(t0 + 136), t0 + 136,
						    false);
	CHECK(vel.y > 0.15, "Reversal: flings cleanly in the new (upward -> positive vy) direction");
}

// 6. Drag-and-stop (pause >= 100 ms with +/-2 dip finger tremor before lifting): releaseVelocity zeroes to 0.
static void testDragAndStopZeroesVelocity()
{
	QScrollerSim sim;
	TouchScrollInputFilter f;
	const int64_t t0 = 40000;
	sim.inputPress(100.0, 0.0, t0);
	f.beginDrag(100.0, 0.0, t0, true);

	// Fast drag down 120 dip
	for (int i = 1; i <= 6; ++i) {
		const auto st = f.filterMove(100.0, i * 20.0, static_cast<uint64_t>(t0 + i * 8), t0 + i * 8, false);
		sim.inputMove(st.x, st.y, st.tsMs);
	}
	CHECK(sim.releaseVelocity.y < -0.3, "Drag-and-stop: strong velocity before pause");

	// Finger stops for 120ms with +/-2 dip opposing tremor (never advancing past 120.0).
	// Within kFastGuardWindowMs (< 45ms), opposing tremor is suppressed; after >= 45ms pause
	// the fast guard disarms and tiny tremor moves unlock smoothly via offset absorption so
	// QScroller's velocity drops cleanly below minimumVelocity.
	const double tremors[] = {118.5, 119.5, 118.0, 119.0, 118.2, 119.8};
	for (size_t i = 0; i < 6; ++i) {
		const int64_t ts = t0 + 48 + static_cast<int64_t>((i + 1) * 20);
		const auto st = f.filterMove(100.0, tremors[i], static_cast<uint64_t>(ts), ts, false);
		if (i < 2)
			CHECK(!st.deliver, "Drag-and-stop: early (<45ms) opposing tremor suppressed");
		if (st.deliver)
			sim.inputMove(st.x, st.y, st.tsMs);
	}

	// Lift at t0 + 180ms (132ms after last real move at t0 + 48ms).
	const Vec2 vel = dispatchQtTouchEndFiltered(sim, f, 100.0, 118.5, static_cast<uint64_t>(t0 + 180), t0 + 180,
						    true);
	CHECK(vel.x == 0.0 && vel.y == 0.0, "Drag-and-stop: releaseVelocity cleanly zeroes to 0 (no accidental fling)");

	// Also verify drag-and-stop when X wobbles +/-1 dip while Y holds still with opposing tremor.
	{
		QScrollerSim sim2;
		TouchScrollInputFilter f2;
		const int64_t t1 = 45000;
		sim2.inputPress(100.0, 0.0, t1);
		f2.beginDrag(100.0, 0.0, t1, true);
		for (int i = 1; i <= 6; ++i) {
			const auto st = f2.filterMove(100.0, i * 20.0, static_cast<uint64_t>(t1 + i * 8), t1 + i * 8,
						      false);
			sim2.inputMove(st.x, st.y, st.tsMs);
		}
		for (int i = 1; i <= 8; ++i) {
			const int64_t ts = t1 + 48 + i * 20;
			const double wobbleX = 100.0 + ((i % 2 == 0) ? 1.0 : -1.0);
			const auto st = f2.filterMove(wobbleX, 119.0, static_cast<uint64_t>(ts), ts, false);
			if (st.deliver)
				sim2.inputMove(st.x, st.y, st.tsMs);
		}
		const Vec2 vel2 = dispatchQtTouchEndFiltered(sim2, f2, 100.0, 118.0, static_cast<uint64_t>(t1 + 220),
							     t1 + 220, true);
		CHECK(vel2.y == 0.0, "Drag-and-stop with X wobble: Y decays below minimumVelocity (no accidental fling)");
	}
}

// 7. Catch-and-tap on running scroll (beginDrag -> filterRelease with no move): zero displacement, clean stop.
static void testCatchAndTap()
{
	QScrollerSim sim;
	TouchScrollInputFilter f;
	const int64_t t0 = 50000;
	sim.inputPress(120.0, 250.0, t0);
	f.beginDrag(120.0, 250.0, t0, true);

	const auto rel = f.filterRelease(121.5, 248.0, static_cast<uint64_t>(t0 + 30), t0 + 30, /*fromTouchEnd=*/true);
	CHECK(rel.x == 120.0 && rel.y == 250.0, "Catch-and-tap: release stays at press position (zero displacement)");
	CHECK(rel.tsMs == t0 + 30, "Catch-and-tap: release timestamp resolved");
	const Vec2 vel = sim.inputRelease(rel.x, rel.y, rel.tsMs);
	CHECK(vel.x == 0.0 && vel.y == 0.0, "Catch-and-tap: clean stop with zero velocity");
	CHECK(!f.active, "Catch-and-tap: filter reset");
}

// 8. 2D / independent axes: vertical swipe with horizontal wobble, and horizontal swipe (QTabBar) with vertical jitter.
static void testIndependentAxes2D()
{
	// Vertical swipe with horizontal wobble
	{
		QScrollerSim sim;
		TouchScrollInputFilter f;
		const int64_t t0 = 60000;
		sim.inputPress(200.0, 0.0, t0);
		f.beginDrag(200.0, 0.0, t0, true);
		for (int i = 1; i <= 8; ++i) {
			const double wobbleX = 200.0 + ((i % 2 == 0) ? 2.0 : -2.0);
			const auto st = f.filterMove(wobbleX, i * 20.0, static_cast<uint64_t>(t0 + i * 8), t0 + i * 8,
						     false);
			CHECK(st.deliver, "2D vertical: move delivered");
			sim.inputMove(st.x, st.y, st.tsMs);
		}
		CHECK(f.y.dominantDir == 1, "2D vertical: Y latched");
		CHECK(f.x.dominantDir == 0, "2D vertical: X remained unlatched under +/-2 dip wobble");
		const Vec2 vel = dispatchQtTouchEndFiltered(sim, f, 205.0, 150.0, static_cast<uint64_t>(t0 + 72),
							    t0 + 72, true);
		CHECK(vel.y < -0.25, "2D vertical: strong vertical fling preserved");
	}

	// Horizontal swipe (QTabBar) with vertical jitter
	{
		QScrollerSim sim;
		TouchScrollInputFilter f;
		const int64_t t0 = 65000;
		sim.inputPress(400.0, 30.0, t0);
		f.beginDrag(400.0, 30.0, t0, true);
		for (int i = 1; i <= 8; ++i) {
			const double jitterY = 30.0 + ((i % 2 == 0) ? 3.0 : -3.0);
			const auto st = f.filterMove(400.0 - i * 20.0, jitterY, static_cast<uint64_t>(t0 + i * 8),
						     t0 + i * 8, false);
			CHECK(st.deliver, "2D horizontal (QTabBar): move delivered");
			sim.inputMove(st.x, st.y, st.tsMs);
		}
		CHECK(f.x.dominantDir == -1, "2D horizontal: X latched to -1");
		CHECK(f.y.dominantDir == 0, "2D horizontal: Y remained unlatched under +/-3 dip jitter");
		// Rollback on X by +10 dip (< 14 dip) on last move + overshoot on TouchEnd
		const auto mJitter = f.filterMove(240.0 + 10.0, 33.0, static_cast<uint64_t>(t0 + 72), t0 + 72, false);
		CHECK(!mJitter.deliver, "2D horizontal: X rollback jitter suppressed");
		const Vec2 vel = dispatchQtTouchEndFiltered(sim, f, 240.0 + 18.0, 34.0, static_cast<uint64_t>(t0 + 80),
							    t0 + 80, true);
		CHECK(vel.x > 0.25, "2D horizontal: strong horizontal fling preserved");
	}
}

// 9. Fallback clock (rawEventTsMs == 0), clock-epoch consistency, and non-monotonic timestamp clamping.
static void testTimestampsEpochAndMonotonicity()
{
	// Fallback clock when press rawEventTsMs == 0
	{
		TouchScrollInputFilter f;
		const int64_t pressTs = TouchScrollInputFilter::pickEventTimestampMs(0, 1234);
		CHECK(pressTs == 1234, "Fallback clock: pickEventTimestampMs uses fallback when raw == 0");
		f.beginDrag(0.0, 0.0, pressTs, /*usingEventTs=*/false);

		// Even if a later move has a huge rawEventTsMs (different clock epoch!), stay on fallback clock!
		const auto s1 = f.filterMove(0.0, 20.0, /*rawEventTsMs=*/999999999ULL, /*fallback=*/1244, false);
		CHECK(s1.deliver && s1.tsMs == 1244, "Epoch consistency: stays on fallback clock throughout drag");

		// Non-monotonic fallback clock is clamped to >= lastInputTsMs
		const auto s2 = f.filterMove(0.0, 40.0, 0ULL, /*fallback=*/1200, false);
		CHECK(s2.deliver && s2.tsMs == 1244, "Monotonicity: backward fallback clock clamped to lastInputTsMs");

		const auto rel = f.filterRelease(0.0, 40.0, 0ULL, 1200, true);
		CHECK(rel.tsMs == 1244, "Monotonicity: release timestamp never regresses");
	}

	// Event timestamp epoch when press rawEventTsMs > 0
	{
		TouchScrollInputFilter f;
		const uint64_t huge = std::numeric_limits<uint64_t>::max();
		const int64_t clamped = TouchScrollInputFilter::pickEventTimestampMs(huge, 42);
		CHECK(clamped == std::numeric_limits<int64_t>::max(), "Overflow clamp: uint64 max clamped to int64 max");

		f.beginDrag(0.0, 0.0, 5000, /*usingEventTs=*/true);
		// Missing rawEventTsMs (0) mid-drag must NOT jump to fallbackClockMs (different epoch!)
		const auto s1 = f.filterMove(0.0, 20.0, /*rawEventTsMs=*/0ULL, /*fallback=*/99999, false);
		CHECK(s1.deliver && s1.tsMs == 5000, "Epoch consistency: missing rawEventTsMs keeps lastInputTsMs");

		// Backward rawEventTsMs clamped to lastInputTsMs
		const auto s2 = f.filterMove(0.0, 40.0, /*rawEventTsMs=*/5020ULL, 1, false);
		CHECK(s2.deliver && s2.tsMs == 5020, "Event timestamp advances normally");
		const auto s3 = f.filterMove(0.0, 60.0, /*rawEventTsMs=*/5010ULL, 99999, false);
		CHECK(s3.deliver && s3.tsMs == 5020, "Monotonicity: backward event timestamp clamped to lastInputTsMs");
	}
}

// 10. Non-TouchEnd synthesized release (fromTouchEnd=false) with small reverse snap (< 14 dip) still cannot flip.
static void testNonTouchEndReleaseSmallReverseSnap()
{
	QScrollerSim sim;
	TouchScrollInputFilter f;
	const int64_t t0 = 70000;
	sim.inputPress(100.0, 0.0, t0);
	f.beginDrag(100.0, 0.0, t0, true);
	for (int i = 1; i <= 8; ++i) {
		const auto st = f.filterMove(100.0, i * 20.0, static_cast<uint64_t>(t0 + i * 8), t0 + i * 8, false);
		sim.inputMove(st.x, st.y, st.tsMs);
	}
	// Release with fromTouchEnd=false and a -10 dip reverse snap (< 14 dip):
	// filterAxis suppresses the -10 dip snap so release delivers lastFedPos (160.0).
	const auto rel = f.filterRelease(100.0, 150.0, static_cast<uint64_t>(t0 + 72), t0 + 72,
					 /*fromTouchEnd=*/false);
	CHECK(rel.y == 160.0, "Non-TouchEnd release: small reverse snap (< 14 dip) suppressed");
	const Vec2 vel = sim.inputRelease(rel.x, rel.y, rel.tsMs);
	CHECK(vel.y < -0.25, "Non-TouchEnd release: velocity still preserved without flip");
}

// 11. Reviewer Counterexample 1A: pause then slow reverse drag 14 dip WITH & WITHOUT +/-1 dip X wobble
//     (both 2D allowX=true and 1D allowX=false) -> releaseVelocity must be 0.0 m/s with zero jump.
static void testPauseSlowReverseWithCrossAxisWobble()
{
	for (int mode = 0; mode < 2; ++mode) {
		const bool allowX = (mode == 0);
		for (int withWobble = 0; withWobble < 2; ++withWobble) {
			QScrollerSim sim;
			TouchScrollInputFilter f;
			const int64_t t0 = 80000 + mode * 1000 + withWobble * 500;
			sim.inputPress(100.0, 0.0, t0);
			f.beginDrag(100.0, 0.0, t0, true, allowX, true);

			// Fast downward drag 0 -> 160 dip
			for (int i = 1; i <= 8; ++i) {
				const int64_t ts = t0 + i * 8;
				const auto st = f.filterMove(100.0, i * 20.0, static_cast<uint64_t>(ts), ts, false);
				if (st.deliver)
					sim.inputMove(st.x, st.y, st.tsMs);
			}
			CHECK(sim.releaseVelocity.y < -0.3, "Counterexample 1A: fast downward drag established");

			// Brief pause (50ms >= kFastGuardWindowMs), then slow upward drag -14 dip (1 dip / 16ms)
			// with optional +/-1 dip X wobble every frame.
			double prevFedY = sim.lastPos.y;
			double maxSingleStepY = 0.0;
			int deliveredSlowMoves = 0;
			for (int i = 1; i <= 14; ++i) {
				const int64_t ts = t0 + 64 + 50 + i * 16;
				const double rawX = withWobble ? (100.0 + ((i % 2 == 0) ? 1.0 : -1.0)) : 100.0;
				const double rawY = 160.0 - static_cast<double>(i);
				const auto st = f.filterMove(rawX, rawY, static_cast<uint64_t>(ts), ts, false);
				if (st.deliver) {
					deliveredSlowMoves++;
					maxSingleStepY = std::max(maxSingleStepY, std::abs(st.y - prevFedY));
					prevFedY = st.y;
					sim.inputMove(st.x, st.y, st.tsMs);
				}
			}
			CHECK(deliveredSlowMoves == 14,
			      "Counterexample 1A: post-pause slow reverse tracks every step 1:1 (no 14-dip deadzone)");
			CHECK(maxSingleStepY <= 1.0 + 1e-9,
			      "Counterexample 1A: zero sudden jump on reverse (max single step <= 1 dip)");

			const Vec2 vel = dispatchQtTouchEndFiltered(
				sim, f, 100.0, 146.0, static_cast<uint64_t>(t0 + 64 + 50 + 14 * 16 + 8),
				t0 + 64 + 50 + 14 * 16 + 8, false);
			CHECK(vel.x == 0.0 && vel.y == 0.0,
			      "Counterexample 1A: slow reverse drag + X wobble produces 0.0 m/s (no phantom fling)");
		}
	}
}

// 12. Reviewer Counterexample 1B: fast swipe then pause 104 ms WITH +/-1 dip X wobble
//     (both 2D allowX=true and 1D allowX=false) -> releaseVelocity must be 0.0 m/s.
static void testFastSwipePause104msWithCrossAxisWobble()
{
	for (int mode = 0; mode < 2; ++mode) {
		const bool allowX = (mode == 0);
		QScrollerSim sim;
		TouchScrollInputFilter f;
		const int64_t t0 = 90000 + mode * 1000;
		sim.inputPress(100.0, 0.0, t0);
		f.beginDrag(100.0, 0.0, t0, true, allowX, true);

		for (int i = 1; i <= 8; ++i) {
			const int64_t ts = t0 + i * 8;
			const auto st = f.filterMove(100.0, i * 20.0, static_cast<uint64_t>(ts), ts, false);
			if (st.deliver)
				sim.inputMove(st.x, st.y, st.tsMs);
		}
		CHECK(sim.releaseVelocity.y < -0.35, "Counterexample 1B: strong downward velocity before pause");

		// Pause for 104ms while X wobbles +/-1 dip every ~20ms and Y stays still.
		for (int i = 1; i <= 5; ++i) {
			const int64_t ts = t0 + 64 + i * 20;
			const double rawX = 100.0 + ((i % 2 == 0) ? 1.0 : -1.0);
			const auto st = f.filterMove(rawX, 160.0, static_cast<uint64_t>(ts), ts, false);
			CHECK(!st.deliver, "Counterexample 1B: +/-1 dip perpendicular wobble suppressed during pause");
			if (st.deliver)
				sim.inputMove(st.x, st.y, st.tsMs);
		}
		const Vec2 vel = dispatchQtTouchEndFiltered(sim, f, 100.0, 160.0, static_cast<uint64_t>(t0 + 64 + 104),
							    t0 + 64 + 104, false);
		CHECK(vel.x == 0.0 && vel.y == 0.0,
		      "Counterexample 1B: 104ms pause with +/-1 dip X wobble cleanly zeroes velocity to 0.0 m/s");
	}
}

// 13. Slow drag (< 0.35 dip/ms) and post-pause micro-adjustment track 1:1 immediately in reverse (no 14-dip deadzone).
static void testSlowDragAndPostPauseMicroAdjustment()
{
	// Case A: Slow downward drag (2 dip / 16ms = 0.125 dip/ms < 0.35) then immediate 3-dip reverse.
	{
		TouchScrollInputFilter f;
		const int64_t t0 = 100000;
		f.beginDrag(100.0, 0.0, t0, true, false, true);
		for (int i = 1; i <= 10; ++i) {
			const int64_t ts = t0 + i * 16;
			const auto st = f.filterMove(100.0, i * 2.0, static_cast<uint64_t>(ts), ts, false);
			CHECK(st.deliver, "Slow drag: forward step delivered");
		}
		CHECK(f.y.dominantDir == 1, "Slow drag: dominantDir latched after 20 dip");
		// Immediately reverse by just -1, -2, -3 dip (well below 14 dip) -> must track 1:1!
		for (int i = 1; i <= 3; ++i) {
			const int64_t ts = t0 + 160 + i * 16;
			const auto st = f.filterMove(100.0, 20.0 - static_cast<double>(i), static_cast<uint64_t>(ts), ts,
						     false);
			CHECK(st.deliver, "Slow drag: immediate 1-dip reverse tracks 1:1 without deadzone");
			CHECK(std::abs(st.y - (20.0 - static_cast<double>(i))) < 1e-9,
			      "Slow drag: exact 1:1 reverse position");
		}
	}

	// Case B: Fast downward drag -> brief 20ms pause -> slow reverse starting during guard window ->
	// unlocks smoothly at 45ms with zero jump and zero fling.
	{
		QScrollerSim sim;
		TouchScrollInputFilter f;
		const int64_t t0 = 105000;
		sim.inputPress(100.0, 0.0, t0);
		f.beginDrag(100.0, 0.0, t0, true, true, true);
		for (int i = 1; i <= 6; ++i) {
			const int64_t ts = t0 + i * 8;
			const auto st = f.filterMove(100.0, i * 20.0, static_cast<uint64_t>(ts), ts, false);
			sim.inputMove(st.x, st.y, st.tsMs);
		}
		// Start reversing -1 dip every 8ms starting at +20ms after last advance.
		double prevY = sim.lastPos.y;
		double maxJump = 0.0;
		for (int i = 1; i <= 14; ++i) {
			const int64_t ts = t0 + 48 + 20 + (i - 1) * 8;
			const auto st = f.filterMove(100.0 + ((i % 2) ? 1.0 : -1.0), 120.0 - static_cast<double>(i),
						     static_cast<uint64_t>(ts), ts, false);
			if (st.deliver) {
				maxJump = std::max(maxJump, std::abs(st.y - prevY));
				prevY = st.y;
				sim.inputMove(st.x, st.y, st.tsMs);
			}
		}
		CHECK(maxJump <= 1.0 + 1e-9, "Guard-timeout unlock: zero accumulated jump (max step <= 1 dip)");
		const Vec2 vel = dispatchQtTouchEndFiltered(sim, f, 100.0, 106.0, static_cast<uint64_t>(t0 + 180),
							    t0 + 180, false);
		CHECK(vel.y == 0.0, "Guard-timeout unlock: slow reverse never triggers phantom fling");
	}
}

// 14. Same-direction ACTION_UP displacement is preserved (no lost trailing flick displacement or decay).
static void testSameDirectionTouchEndPreserved()
{
	// Both split-MouseMove and direct MouseButtonRelease must preserve +16 dip forward on TouchEnd.
	for (int split = 0; split < 2; ++split) {
		QScrollerSim sim;
		TouchScrollInputFilter f;
		const int64_t t0 = 110000 + split * 500;
		sim.inputPress(100.0, 0.0, t0);
		f.beginDrag(100.0, 0.0, t0, true, false, true);
		for (int i = 1; i <= 8; ++i) {
			const int64_t ts = t0 + i * 8;
			const auto st = f.filterMove(100.0, i * 16.0, static_cast<uint64_t>(ts), ts, false);
			sim.inputMove(st.x, st.y, st.tsMs);
		}
		const double preReleaseVel = sim.releaseVelocity.y;
		// ACTION_UP continues +16 dip in the SAME downward direction (+y) 8ms later.
		const Vec2 vel = dispatchQtTouchEndFiltered(sim, f, 100.0, 128.0 + 16.0,
							    static_cast<uint64_t>(t0 + 72), t0 + 72, split == 1);
		CHECK(std::abs(sim.lastPos.y - 144.0) < 1e-9,
		      "Same-direction TouchEnd: trailing +16 dip displacement preserved");
		CHECK(vel.y <= preReleaseVel + 0.005,
		      "Same-direction TouchEnd: velocity preserved without dy=0 release decay");
	}
}

// 15. Fast swipe + genuine 2D cross-axis movement during reversal produces zero accumulated-gap velocity spike.
static void testDiagonal2DReversalZeroVelocitySpike()
{
	QScrollerSim sim;
	TouchScrollInputFilter f;
	const int64_t t0 = 120000;
	sim.inputPress(100.0, 0.0, t0);
	f.beginDrag(100.0, 0.0, t0, true, true, true);

	// Fast diagonal drag so BOTH axes are latched
	for (int i = 1; i <= 8; ++i) {
		const int64_t ts = t0 + i * 8;
		const auto st = f.filterMove(100.0 + i * 4.0, i * 20.0, static_cast<uint64_t>(ts), ts, false);
		sim.inputMove(st.x, st.y, st.tsMs);
	}
	CHECK(f.x.everLatched && f.y.everLatched, "2D diagonal: both axes latched");

	// Rapidly reverse Y (-8 dip then -8 dip = -16 >= 14) while X keeps moving +4 dip/frame.
	const auto m1 = f.filterMove(136.0, 152.0, static_cast<uint64_t>(t0 + 72), t0 + 72, false);
	CHECK(m1.deliver && std::abs(m1.y - 160.0) < 1e-9, "2D diagonal: X delivers while Y -8 dip is held");
	sim.inputMove(m1.x, m1.y, m1.tsMs);

	const auto m2 = f.filterMove(140.0, 144.0, static_cast<uint64_t>(t0 + 80), t0 + 80, false);
	CHECK(m2.deliver, "2D diagonal: Y -16 dip confirms reversal");
	// Offset absorption must deliver ONLY the single-frame -8 dip step (160 -> 152), NOT a -16 dip spike!
	CHECK(std::abs((m2.y - m1.y) - (-8.0)) < 1e-9,
	      "2D diagonal: confirmed reversal delivers true single-frame delta (-8 dip, zero 2x spike)");
}

// 16. 1D scrollable-axis masking pins non-scrollable axis to press coordinate.
static void testScrollableAxisMasking()
{
	TouchScrollInputFilter f;
	f.beginDrag(100.0, 200.0, 1000, true, /*allowX=*/false, /*allowY=*/true);
	const auto s1 = f.filterMove(140.0, 200.0, 1008, 1008, false);
	CHECK(!s1.deliver, "1D vertical mask: pure horizontal motion produces no delivery");
	const auto s2 = f.filterMove(150.0, 220.0, 1016, 1016, false);
	CHECK(s2.deliver && s2.x == 100.0 && s2.y == 220.0,
	      "1D vertical mask: X stays pinned at pressX while Y advances");
}

int main()
{
	testUnfilteredControlReproducesBug();
	testFilteredActionUpOvershoot();
	testBurstDrainUsesEventTimestamps();
	testPreReleaseFingerLiftJitter();
	testDeliberateDirectionReversal();
	testDragAndStopZeroesVelocity();
	testCatchAndTap();
	testIndependentAxes2D();
	testTimestampsEpochAndMonotonicity();
	testNonTouchEndReleaseSmallReverseSnap();
	testPauseSlowReverseWithCrossAxisWobble();
	testFastSwipePause104msWithCrossAxisWobble();
	testSlowDragAndPostPauseMicroAdjustment();
	testSameDirectionTouchEndPreserved();
	testDiagonal2DReversalZeroVelocitySpike();
	testScrollableAxisMasking();

	if (g_failures != 0) {
		std::fprintf(stderr, "FAILED: %d assertion(s) failed\n", g_failures);
		return 1;
	}
	std::printf("ALL PASS (16 test suites)\n");
	return 0;
}
"""


def main() -> int:
    if not HEADER_PATH.is_file():
        raise SystemExit(f"Missing header: {HEADER_PATH}")

    compiler = find_compiler()
    if not compiler:
        raise SystemExit("Host C++17 compiler not found (checked CXX, clang++, g++, c++, C:/msys64).")

    with tempfile.TemporaryDirectory(prefix="obs-scroll-filter-test-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_scroll_filter.cpp"
        exe = tmp_path / ("test_scroll_filter.exe" if os.name == "nt" else "test_scroll_filter")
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
