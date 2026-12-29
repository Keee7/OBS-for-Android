/* SPDX-License-Identifier: GPL-2.0-or-later */
/******************************************************************************
    Copyright (C) 2026 OBS for Android Contributors

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

namespace obs_android_coalescer {

// Opt-in application-layer coalescing policies for replaceable visual work
// (inspired by Krita's KisSignalCompressor). Never intended to globally hook
// QWidget::update() or drop semantic events.
enum class Policy : uint8_t {
	// Execute synchronously on every request (clicks, keyboard, menus).
	Immediate = 0,
	// Coalesce burst requests into a single on-demand VSync frame.
	// Subscribes to VSync only while pending and unsubscribes immediately on fire.
	FrameAligned,
	// Coalesce burst requests into a single queued/deferred execution keeping
	// only the latest replaceable state.
	LatestOnly,
	// Rate-limit execution to at most once per intervalMs (immediate leading edge
	// when idle past intervalMs, plus one trailing flush if requests arrived during
	// cooldown, then stops timer completely when quiet).
	Throttled,
	// Reset a single-shot timer of intervalMs on every request and fire once
	// after the burst settles (heavy layout/config updates).
	Debounced,
};

using VsyncCallback = std::function<void(int64_t)>;
using VsyncSubscribeFn = std::function<uint64_t(VsyncCallback)>;
using VsyncUnsubscribeFn = std::function<void(uint64_t)>;

constexpr int64_t kDefaultVsyncFallbackMs = 8;

struct SchedulerBackend {
	// Monotonic clock in milliseconds (used by Policy::Throttled).
	std::function<int64_t()> nowMs;

	// Start/replace a single-shot timer firing `onFire` after `delayMs` (>= 0).
	std::function<void(int64_t delayMs, std::function<void()> onFire)> startTimer;
	std::function<void()> stopTimer;

	// Post a queued/deferred invocation on the owning event loop (Policy::LatestOnly).
	std::function<void(std::function<void()> onFire)> postQueued;

	// Subscribe/unsubscribe on-demand VSync (Policy::FrameAligned).
	// subscribeVsync returns a non-zero subscription ID, or 0 if unavailable
	// (in which case CoalescerCore falls back to startTimer(vsyncFallbackMs)).
	VsyncSubscribeFn subscribeVsync;
	VsyncUnsubscribeFn unsubscribeVsync;

	// Optional target liveness predicate (e.g., QPointer<QObject> check).
	// If set and returns false, pending work is cancelled and skipped.
	std::function<bool()> isAlive;
};

// Pure-C++17 deterministic state machine core for OBSAndroidUpdateCoalescer.
// Compiles cleanly on host without Qt/Android headers when
// OBS_UPDATE_COALESCER_LOGIC_ONLY is defined.
class CoalescerCore {
public:
	explicit CoalescerCore(Policy policy, int64_t intervalMs = 0, SchedulerBackend backend = {},
			       std::function<void()> defaultTask = nullptr,
			       int64_t vsyncFallbackMs = kDefaultVsyncFallbackMs)
		: policy_(policy),
		  intervalMs_(intervalMs < 0 ? 0 : intervalMs),
		  vsyncFallbackMs_(vsyncFallbackMs < 0 ? 0 : vsyncFallbackMs),
		  backend_(std::move(backend)),
		  defaultTask_(std::move(defaultTask)),
		  alive_(std::make_shared<bool>(true))
	{
	}

	~CoalescerCore()
	{
		cancel();
		if (alive_)
			*alive_ = false;
	}

	CoalescerCore(const CoalescerCore &) = delete;
	CoalescerCore &operator=(const CoalescerCore &) = delete;

	void setDefaultTask(std::function<void()> task) { defaultTask_ = std::move(task); }

	void setPolicy(Policy policy)
	{
		if (policy_ == policy)
			return;
		policy_ = policy;
		if (pending_ && !executing_) {
			disarmSchedule();
			schedulePending();
		}
	}

	Policy policy() const noexcept { return policy_; }

	void setIntervalMs(int64_t intervalMs) noexcept { intervalMs_ = intervalMs < 0 ? 0 : intervalMs; }

	int64_t intervalMs() const noexcept { return intervalMs_; }

	void setVsyncFallbackMs(int64_t fallbackMs) noexcept { vsyncFallbackMs_ = fallbackMs < 0 ? 0 : fallbackMs; }

	int64_t vsyncFallbackMs() const noexcept { return vsyncFallbackMs_; }

	bool isPending() const noexcept { return pending_; }

	bool isExecuting() const noexcept { return executing_; }

	bool isTimerArmed() const noexcept { return timerArmed_; }

	bool isQueuedArmed() const noexcept { return queuedArmed_; }

	bool isVsyncSubscribed() const noexcept { return vsyncSubId_ != 0; }

	bool isActive() const noexcept { return pending_ || timerArmed_ || queuedArmed_ || vsyncSubId_ != 0; }

	// Request an update using the default task.
	void request()
	{
		if (!checkTargetAlive()) {
			cancel();
			return;
		}
		hasPendingTaskOverride_ = false;
		pendingTask_ = nullptr;
		pending_ = true;
		onRequestArrived();
	}

	// Request an update with a replaceable latest-state task.
	void request(std::function<void()> latestTask)
	{
		if (!checkTargetAlive()) {
			cancel();
			return;
		}
		pendingTask_ = std::move(latestTask);
		hasPendingTaskOverride_ = true;
		pending_ = true;
		onRequestArrived();
	}

	// Cancel any pending scheduled execution and release timer/VSync subscriptions.
	void cancel()
	{
		disarmSchedule();
		pending_ = false;
		requestedDuringExecute_ = false;
		hasPendingTaskOverride_ = false;
		pendingTask_ = nullptr;
	}

	// Immediately execute if pending and release any timer/VSync subscription.
	// Returns true if a pending task was executed.
	bool flushNow()
	{
		if (!pending_) {
			disarmSchedule();
			return false;
		}
		if (executing_) {
			return false;
		}
		if (!checkTargetAlive()) {
			cancel();
			return false;
		}
		disarmSchedule();
		executeCurrent(currentNowMs());
		return true;
	}

private:
	enum class TriggerSource : uint8_t {
		Timer = 0,
		Queued,
		Vsync,
	};

	bool checkTargetAlive() const { return !backend_.isAlive || backend_.isAlive(); }

	int64_t currentNowMs() const { return backend_.nowMs ? backend_.nowMs() : 0; }

	void disarmSchedule()
	{
		++scheduleGen_;
		if (timerArmed_) {
			timerArmed_ = false;
			if (backend_.stopTimer)
				backend_.stopTimer();
		}
		queuedArmed_ = false;
		if (vsyncSubId_ != 0) {
			const uint64_t id = vsyncSubId_;
			vsyncSubId_ = 0;
			if (backend_.unsubscribeVsync)
				backend_.unsubscribeVsync(id);
		}
	}

	void onRequestArrived()
	{
		if (executing_) {
			requestedDuringExecute_ = true;
			return;
		}
		schedulePending();
	}

	void schedulePending()
	{
		switch (policy_) {
		case Policy::Immediate:
			disarmSchedule();
			executeCurrent(currentNowMs());
			break;

		case Policy::FrameAligned:
			if (vsyncSubId_ == 0 && !timerArmed_) {
				armVsyncOrFallback();
			}
			break;

		case Policy::LatestOnly:
			if (!queuedArmed_ && !timerArmed_) {
				armQueued();
			}
			break;

		case Policy::Throttled: {
			const int64_t now = currentNowMs();
			const int64_t elapsed = (hasExecutedOnce_ && now >= lastExecMs_) ? (now - lastExecMs_) : 0;
			if (!hasExecutedOnce_ || intervalMs_ <= 0 || elapsed >= intervalMs_) {
				disarmSchedule();
				executeCurrent(now);
			} else if (!timerArmed_) {
				armTimer(intervalMs_ - elapsed);
			}
			break;
		}

		case Policy::Debounced:
			// Always reset the single-shot debounce timer on each new request.
			armTimer(intervalMs_);
			break;
		}
	}

	void armTimer(int64_t delayMs)
	{
		disarmSchedule();
		const uint64_t gen = scheduleGen_;
		const int64_t clampedDelay = delayMs < 0 ? 0 : delayMs;
		std::weak_ptr<bool> guard = alive_;
		timerArmed_ = true;
		if (backend_.startTimer) {
			backend_.startTimer(clampedDelay, [this, gen, guard]() {
				if (guard.expired())
					return;
				onScheduledFire(gen, TriggerSource::Timer);
			});
		} else {
			// No timer backend configured: execute immediately as safe fallback.
			timerArmed_ = false;
			onScheduledFire(gen, TriggerSource::Timer);
		}
	}

	void armQueued()
	{
		disarmSchedule();
		const uint64_t gen = scheduleGen_;
		std::weak_ptr<bool> guard = alive_;
		if (backend_.postQueued) {
			queuedArmed_ = true;
			backend_.postQueued([this, gen, guard]() {
				if (guard.expired())
					return;
				onScheduledFire(gen, TriggerSource::Queued);
			});
		} else {
			armTimer(0);
		}
	}

	void armVsyncOrFallback()
	{
		disarmSchedule();
		const uint64_t gen = scheduleGen_;
		std::weak_ptr<bool> guard = alive_;
		if (backend_.subscribeVsync) {
			const uint64_t subId = backend_.subscribeVsync([this, gen, guard](int64_t /*frameTimeNs*/) {
				if (guard.expired())
					return;
				onScheduledFire(gen, TriggerSource::Vsync);
			});
			if (subId != 0) {
				if (guard.expired()) {
					if (backend_.unsubscribeVsync)
						backend_.unsubscribeVsync(subId);
					return;
				}
				if (scheduleGen_ == gen && pending_) {
					vsyncSubId_ = subId;
				} else if (backend_.unsubscribeVsync) {
					backend_.unsubscribeVsync(subId);
				}
				return;
			}
		}
		armTimer(vsyncFallbackMs_);
	}

	void onScheduledFire(uint64_t gen, TriggerSource source)
	{
		if (gen != scheduleGen_)
			return;

		switch (source) {
		case TriggerSource::Timer:
			timerArmed_ = false;
			break;
		case TriggerSource::Queued:
			queuedArmed_ = false;
			break;
		case TriggerSource::Vsync:
			if (vsyncSubId_ != 0) {
				const uint64_t id = vsyncSubId_;
				vsyncSubId_ = 0;
				if (backend_.unsubscribeVsync)
					backend_.unsubscribeVsync(id);
			}
			break;
		}

		if (!pending_)
			return;

		if (!checkTargetAlive()) {
			cancel();
			return;
		}

		executeCurrent(currentNowMs());
	}

	void executeCurrent(int64_t execNowMs)
	{
		std::weak_ptr<bool> guard = alive_;

		for (;;) {
			if (!pending_)
				return;
			if (!checkTargetAlive()) {
				cancel();
				return;
			}

			std::function<void()> taskToRun;
			if (hasPendingTaskOverride_) {
				taskToRun = std::move(pendingTask_);
				pendingTask_ = nullptr;
				hasPendingTaskOverride_ = false;
			} else {
				taskToRun = defaultTask_;
			}

			pending_ = false;
			requestedDuringExecute_ = false;
			hasExecutedOnce_ = true;
			lastExecMs_ = execNowMs;
			executing_ = true;

			if (taskToRun) {
				taskToRun();
			}

			if (guard.expired())
				return;

			executing_ = false;

			if (!requestedDuringExecute_ || !pending_) {
				return;
			}

			requestedDuringExecute_ = false;

			if (policy_ == Policy::Immediate) {
				execNowMs = currentNowMs();
				continue;
			}

			scheduleFollowUpAfterExecute();
			return;
		}
	}

	void scheduleFollowUpAfterExecute()
	{
		if (!pending_)
			return;
		if (!checkTargetAlive()) {
			cancel();
			return;
		}

		switch (policy_) {
		case Policy::Immediate:
			executeCurrent(currentNowMs());
			break;
		case Policy::FrameAligned:
			armVsyncOrFallback();
			break;
		case Policy::LatestOnly:
			armQueued();
			break;
		case Policy::Throttled: {
			const int64_t now = currentNowMs();
			const int64_t elapsed = (now >= lastExecMs_) ? (now - lastExecMs_) : 0;
			const int64_t remaining = (intervalMs_ > elapsed) ? (intervalMs_ - elapsed) : 0;
			armTimer(remaining);
			break;
		}
		case Policy::Debounced:
			armTimer(intervalMs_);
			break;
		}
	}

	Policy policy_ = Policy::LatestOnly;
	int64_t intervalMs_ = 0;
	int64_t vsyncFallbackMs_ = kDefaultVsyncFallbackMs;
	SchedulerBackend backend_;
	std::function<void()> defaultTask_;
	std::function<void()> pendingTask_;
	bool hasPendingTaskOverride_ = false;
	bool pending_ = false;
	bool executing_ = false;
	bool requestedDuringExecute_ = false;
	bool timerArmed_ = false;
	bool queuedArmed_ = false;
	uint64_t vsyncSubId_ = 0;
	uint64_t scheduleGen_ = 0;
	bool hasExecutedOnce_ = false;
	int64_t lastExecMs_ = 0;
	std::shared_ptr<bool> alive_;
};

} // namespace obs_android_coalescer

#ifndef OBS_UPDATE_COALESCER_LOGIC_ONLY

#include <QObject>
#include <QPointer>
#include <QTimer>

// Qt wrapper around obs_android_coalescer::CoalescerCore.
// - Binds cleanly to a parent QObject and/or explicit QPointer<QObject> target.
// - Cancels timers and VSync subscriptions automatically on destruction.
// - Skips execution safely if the target QObject has been destroyed.
// - Connects to an external on-demand VSync driver via setVsyncBackend(),
//   falling back to an 8 ms single-shot QTimer when no VSync backend is set.
class OBSAndroidUpdateCoalescer : public QObject {
	Q_OBJECT

public:
	using Policy = obs_android_coalescer::Policy;
	using VsyncCallback = obs_android_coalescer::VsyncCallback;
	using VsyncSubscribeFn = obs_android_coalescer::VsyncSubscribeFn;
	using VsyncUnsubscribeFn = obs_android_coalescer::VsyncUnsubscribeFn;

	explicit OBSAndroidUpdateCoalescer(Policy policy, int intervalMs = 0, QObject *parent = nullptr);
	OBSAndroidUpdateCoalescer(Policy policy, int intervalMs, std::function<void()> defaultTask,
				  QObject *parent = nullptr);
	~OBSAndroidUpdateCoalescer() override;

	OBSAndroidUpdateCoalescer(const OBSAndroidUpdateCoalescer &) = delete;
	OBSAndroidUpdateCoalescer &operator=(const OBSAndroidUpdateCoalescer &) = delete;

	static void setVsyncBackend(VsyncSubscribeFn subscribeFn, VsyncUnsubscribeFn unsubscribeFn);
	static void clearVsyncBackend();
	static bool hasVsyncBackend();

	void setDefaultTask(std::function<void()> task);
	void setPolicy(Policy policy);
	Policy policy() const noexcept;
	void setIntervalMs(int intervalMs);
	int intervalMs() const noexcept;

	void setTarget(QObject *target);
	QObject *target() const noexcept;

	void request();
	void request(std::function<void()> latestTask);
	void cancel();
	bool flushNow();

	bool isPending() const noexcept;
	bool isActive() const noexcept;

signals:
	void triggered();

private:
	obs_android_coalescer::SchedulerBackend makeBackend();
	void onTimerTimeout();
	std::function<void()> makeDefaultTask(std::function<void()> task);

	QTimer timer_;
	std::function<void()> timerCallback_;
	bool hasTarget_ = false;
	QPointer<QObject> target_;
	obs_android_coalescer::CoalescerCore core_;
};

#endif // OBS_UPDATE_COALESCER_LOGIC_ONLY
