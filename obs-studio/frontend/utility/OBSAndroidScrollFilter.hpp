/* SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace obs_android_scroll_filter {

/* Filters Android touch-scroll input before feeding QScroller::handleInput().
 *
 * Addresses three compounding causes of reverse-fling / dead-stop on Android
 * while preserving 1:1 slow-drag responsiveness and valid same-direction lift-off:
 *   1. Android InputConsumer touch resampling overshoot on ACTION_UP, which
 *      Qt's QGuiApplicationPrivate::processMouseEvent() splits into a trailing
 *      MouseMove + MouseButtonRelease from QEvent::TouchEnd:
 *      - Reverse displacement on TouchEnd is suppressed.
 *      - Valid same-direction forward displacement during an active swipe is preserved.
 *   2. Fingertip lift-off rollback jitter on the last 1-2 ACTION_MOVE samples,
 *      which triggers QScrollerPrivate::updateVelocity()'s unsmoothed sign-flip:
 *      - Reverse-jitter suppression is armed ONLY during active fast motion
 *        (|vel| >= kFastVelocityDipPerMs and within kFastGuardWindowMs of the
 *        last forward advance), and disarms immediately after a brief pause or
 *        during slow drags.
 *      - When suppression ends (reversal confirmed or pause unlock), any held
 *        micro-offset is absorbed into an axis coordinate offset so the next
 *        delivered delta equals the true single-frame finger displacement with
 *        zero sudden jump or phantom velocity spike.
 *   3. Cross-axis wobble & GUI-thread burst-drain timestamp distortion:
 *      - Non-scrollable axes (on 1D scroll areas / QTabBar) are pinned to press pos.
 *      - On 2D scroll areas, small perpendicular micro-jitter (< kPerpUnlockDip)
 *        on an unlatched axis is suppressed while the primary axis is latched so
 *        it cannot advance QScroller's shared lastTimestamp during pauses.
 *      - Uses Qt's JNI-receipt event timestamp (QInputEvent::timestamp()) to avoid
 *        GUI-thread queue-drain deltaTime compression (note: this is Qt's Android
 *        JNI arrival clock, not raw Android MotionEvent.getEventTime()).
 */
class TouchScrollInputFilter {
public:
	static constexpr double kDirectionLatchDip = 8.0;
	static constexpr double kReversalConfirmDip = 14.0;
	static constexpr double kFastVelocityDipPerMs = 0.35;
	static constexpr int64_t kFastGuardWindowMs = 45;
	static constexpr double kPerpUnlockDip = 4.0;

	struct AxisState {
		bool enabled = true;
		double anchorPos = 0.0;
		double lastFedPos = 0.0;
		double lastRawPos = 0.0;
		double offset = 0.0;
		double velDipPerMs = 0.0;
		int64_t lastMoveTsMs = 0;
		int64_t lastAdvanceTsMs = 0;
		int dominantDir = 0;
		bool everLatched = false;
		bool holdingReverse = false;
		bool holdingPerp = false;
	};

	struct MoveResult {
		bool deliver = false;
		double x = 0.0;
		double y = 0.0;
		int64_t tsMs = 0;
	};

	struct ReleaseResult {
		double x = 0.0;
		double y = 0.0;
		int64_t tsMs = 0;
	};

	static int64_t pickEventTimestampMs(uint64_t rawEventTsMs, int64_t fallbackClockMs)
	{
		if (rawEventTsMs > 0) {
			return static_cast<int64_t>(std::min<uint64_t>(
				rawEventTsMs, static_cast<uint64_t>(std::numeric_limits<int64_t>::max())));
		}
		return fallbackClockMs;
	}

	void reset()
	{
		active = false;
		useEventTimestamp = false;
		lastInputTsMs = 0;
		x = AxisState{};
		y = AxisState{};
	}

	void beginDrag(double pressX, double pressY, int64_t pressTsMs, bool usingEventTs, bool allowX = true,
		       bool allowY = true)
	{
		active = true;
		useEventTimestamp = usingEventTs;
		lastInputTsMs = pressTsMs;
		x = makeAxis(pressX, pressTsMs, allowX);
		y = makeAxis(pressY, pressTsMs, allowY);
	}

	int64_t resolveDragTimestamp(uint64_t rawEventTsMs, int64_t fallbackClockMs) const
	{
		const int64_t ts = useEventTimestamp ? pickEventTimestampMs(rawEventTsMs, lastInputTsMs)
						     : fallbackClockMs;
		return std::max(lastInputTsMs, ts);
	}

	MoveResult filterMove(double rawX, double rawY, uint64_t rawEventTsMs, int64_t fallbackClockMs,
			      bool fromTouchEnd)
	{
		if (!active)
			return MoveResult{true, rawX, rawY, pickEventTimestampMs(rawEventTsMs, fallbackClockMs)};

		const int64_t ts = resolveDragTimestamp(rawEventTsMs, fallbackClockMs);
		if (fromTouchEnd) {
			const bool changedX = filterTouchEndAxis(x, rawX, ts);
			const bool changedY = filterTouchEndAxis(y, rawY, ts);
			if (!changedX && !changedY)
				return MoveResult{false, x.lastFedPos, y.lastFedPos, lastInputTsMs};
			lastInputTsMs = ts;
			return MoveResult{true, x.lastFedPos, y.lastFedPos, ts};
		}

		// Snapshot latch flags symmetrically before filtering either axis.
		const bool xWasLatched = x.everLatched;
		const bool yWasLatched = y.everLatched;
		const int64_t prevDeliveredTsMs = lastInputTsMs;
		const bool changedX = filterAxis(x, rawX, ts, yWasLatched, prevDeliveredTsMs);
		const bool changedY = filterAxis(y, rawY, ts, xWasLatched, prevDeliveredTsMs);
		if (!changedX && !changedY)
			return MoveResult{false, x.lastFedPos, y.lastFedPos, lastInputTsMs};

		lastInputTsMs = ts;
		return MoveResult{true, x.lastFedPos, y.lastFedPos, ts};
	}

	ReleaseResult filterRelease(double rawX, double rawY, uint64_t rawEventTsMs, int64_t fallbackClockMs,
				    bool fromTouchEnd)
	{
		if (!active)
			return ReleaseResult{rawX, rawY, pickEventTimestampMs(rawEventTsMs, fallbackClockMs)};

		const int64_t ts = resolveDragTimestamp(rawEventTsMs, fallbackClockMs);
		if (fromTouchEnd) {
			(void)filterTouchEndAxis(x, rawX, ts);
			(void)filterTouchEndAxis(y, rawY, ts);
		} else {
			const bool xWasLatched = x.everLatched;
			const bool yWasLatched = y.everLatched;
			const int64_t prevDeliveredTsMs = lastInputTsMs;
			(void)filterAxis(x, rawX, ts, yWasLatched, prevDeliveredTsMs);
			(void)filterAxis(y, rawY, ts, xWasLatched, prevDeliveredTsMs);
		}
		const ReleaseResult out{x.lastFedPos, y.lastFedPos, ts};
		reset();
		return out;
	}

	AxisState x;
	AxisState y;
	int64_t lastInputTsMs = 0;
	bool useEventTimestamp = false;
	bool active = false;

private:
	static AxisState makeAxis(double pressPos, int64_t pressTsMs, bool enabled)
	{
		AxisState a;
		a.enabled = enabled;
		a.anchorPos = pressPos;
		a.lastFedPos = pressPos;
		a.lastRawPos = pressPos;
		a.lastMoveTsMs = pressTsMs;
		a.lastAdvanceTsMs = pressTsMs;
		return a;
	}

	static void updateAxisVelocity(AxisState &axis, double delta, int64_t ts)
	{
		const int64_t dt = ts - axis.lastMoveTsMs;
		if (dt > 0) {
			const double instVel = delta / static_cast<double>(dt);
			if (dt >= 100 || axis.velDipPerMs == 0.0 ||
			    ((axis.velDipPerMs > 0.0) != (instVel > 0.0))) {
				axis.velDipPerMs = instVel;
			} else {
				const double alpha = std::min(1.0, static_cast<double>(dt) / 32.0);
				axis.velDipPerMs = instVel * alpha + axis.velDipPerMs * (1.0 - alpha);
			}
		}
		axis.lastMoveTsMs = ts;
	}

	static bool filterTouchEndAxis(AxisState &axis, double rawPos, int64_t ts)
	{
		if (!axis.enabled || axis.dominantDir == 0 || axis.holdingReverse)
			return false;
		if ((ts - axis.lastAdvanceTsMs) >= kFastGuardWindowMs)
			return false;

		const double mappedPos = rawPos - axis.offset;
		const double delta = mappedPos - axis.lastFedPos;
		if (delta * static_cast<double>(axis.dominantDir) <= 0.0)
			return false;

		updateAxisVelocity(axis, delta, ts);
		axis.lastFedPos = mappedPos;
		axis.lastRawPos = rawPos;
		axis.lastAdvanceTsMs = ts;
		return true;
	}

	static bool filterAxis(AxisState &axis, double rawPos, int64_t ts, bool otherAxisLatched,
			       int64_t prevDeliveredTsMs)
	{
		if (!axis.enabled) {
			axis.lastRawPos = rawPos;
			return false;
		}

		// Suppress small perpendicular micro-jitter on an unlatched axis while the
		// primary axis is latched so cross-axis tremor cannot advance QScroller's
		// shared lastTimestamp during pauses or slow reversals.
		if (!axis.everLatched && otherAxisLatched) {
			const double candidate = rawPos - axis.offset;
			const double delta = candidate - axis.lastFedPos;
			if (std::abs(delta) < kPerpUnlockDip) {
				axis.holdingPerp = true;
				axis.lastRawPos = rawPos;
				return false;
			}
			if (axis.holdingPerp) {
				axis.offset = axis.lastRawPos - axis.lastFedPos;
				axis.holdingPerp = false;
			}
			axis.everLatched = true;
		} else if (axis.holdingPerp) {
			axis.offset = axis.lastRawPos - axis.lastFedPos;
			axis.holdingPerp = false;
		}

		double mappedPos = rawPos - axis.offset;
		double deltaFromFed = mappedPos - axis.lastFedPos;
		if (deltaFromFed == 0.0) {
			axis.lastRawPos = rawPos;
			axis.holdingReverse = false;
			return false;
		}

		const int moveDir = (deltaFromFed > 0.0) ? 1 : -1;

		if (axis.dominantDir == 0) {
			updateAxisVelocity(axis, deltaFromFed, ts);
			axis.lastFedPos = mappedPos;
			axis.lastRawPos = rawPos;
			axis.lastAdvanceTsMs = ts;
			const double net = mappedPos - axis.anchorPos;
			if (net >= kDirectionLatchDip) {
				axis.dominantDir = 1;
				axis.everLatched = true;
			} else if (net <= -kDirectionLatchDip) {
				axis.dominantDir = -1;
				axis.everLatched = true;
			}
			return true;
		}

		if (moveDir == axis.dominantDir) {
			axis.holdingReverse = false;
			updateAxisVelocity(axis, deltaFromFed, ts);
			axis.lastFedPos = mappedPos;
			axis.lastRawPos = rawPos;
			axis.lastAdvanceTsMs = ts;
			return true;
		}

		// Opposite direction relative to dominantDir.
		// Arm lift-off rollback suppression ONLY during active fast motion.
		const bool fastGuardActive = (std::abs(axis.velDipPerMs) >= kFastVelocityDipPerMs) &&
					     ((ts - axis.lastAdvanceTsMs) < kFastGuardWindowMs);

		if (fastGuardActive && std::abs(deltaFromFed) < kReversalConfirmDip) {
			axis.holdingReverse = true;
			axis.lastRawPos = rawPos;
			return false;
		}

		// Suppression is either inactive (slow drag / post-pause) or reversal was
		// confirmed (>= kReversalConfirmDip). Absorb any held reverse micro-gap into
		// axis.offset whenever unlocking from slow/pause OR when a cross-axis move
		// advanced QScroller's shared lastTimestamp during suppression, so the
		// delivered delta never jumps or creates a compressed-dt velocity spike.
		if (axis.holdingReverse) {
			const bool crossAxisAdvancedTs = (prevDeliveredTsMs > axis.lastAdvanceTsMs);
			axis.holdingReverse = false;
			if (!fastGuardActive || crossAxisAdvancedTs) {
				axis.offset = axis.lastRawPos - axis.lastFedPos;
				mappedPos = rawPos - axis.offset;
				deltaFromFed = mappedPos - axis.lastFedPos;
				if (deltaFromFed == 0.0) {
					axis.lastRawPos = rawPos;
					return false;
				}
			}
		}

		const int effectiveDir = (deltaFromFed > 0.0) ? 1 : -1;
		updateAxisVelocity(axis, deltaFromFed, ts);
		axis.lastFedPos = mappedPos;
		axis.lastRawPos = rawPos;
		axis.lastAdvanceTsMs = ts;
		if (fastGuardActive || std::abs(deltaFromFed) >= kDirectionLatchDip) {
			// Confirmed rapid reversal (or single-frame step >= latch threshold):
			// immediately latch the new direction.
			axis.dominantDir = effectiveDir;
			axis.everLatched = true;
			axis.anchorPos = mappedPos;
		} else {
			// Slow or post-pause reversal: release direction lock for 1:1 tracking
			// until the new direction travels >= kDirectionLatchDip.
			axis.dominantDir = 0;
			axis.anchorPos = mappedPos - deltaFromFed;
		}
		return true;
	}
};

} // namespace obs_android_scroll_filter
