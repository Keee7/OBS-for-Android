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

#include "OBSAndroidUpdateCoalescer.hpp"

#ifndef OBS_UPDATE_COALESCER_LOGIC_ONLY

#include <QMetaObject>

#include <chrono>
#include <climits>
#include <mutex>

#include "moc_OBSAndroidUpdateCoalescer.cpp"

namespace {

struct VsyncBackendRegistry {
	std::mutex mutex;
	obs_android_coalescer::VsyncSubscribeFn subscribe;
	obs_android_coalescer::VsyncUnsubscribeFn unsubscribe;
};

VsyncBackendRegistry &vsyncRegistry()
{
	static VsyncBackendRegistry registry;
	return registry;
}

int64_t monotonicNowMs()
{
	using namespace std::chrono;
	return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

} // namespace

void OBSAndroidUpdateCoalescer::setVsyncBackend(VsyncSubscribeFn subscribeFn, VsyncUnsubscribeFn unsubscribeFn)
{
	auto &reg = vsyncRegistry();
	std::lock_guard<std::mutex> lock(reg.mutex);
	reg.subscribe = std::move(subscribeFn);
	reg.unsubscribe = std::move(unsubscribeFn);
}

void OBSAndroidUpdateCoalescer::clearVsyncBackend()
{
	auto &reg = vsyncRegistry();
	std::lock_guard<std::mutex> lock(reg.mutex);
	reg.subscribe = nullptr;
	reg.unsubscribe = nullptr;
}

bool OBSAndroidUpdateCoalescer::hasVsyncBackend()
{
	auto &reg = vsyncRegistry();
	std::lock_guard<std::mutex> lock(reg.mutex);
	return static_cast<bool>(reg.subscribe);
}

OBSAndroidUpdateCoalescer::OBSAndroidUpdateCoalescer(Policy policy, int intervalMs, QObject *parent)
	: OBSAndroidUpdateCoalescer(policy, intervalMs, nullptr, parent)
{
}

OBSAndroidUpdateCoalescer::OBSAndroidUpdateCoalescer(Policy policy, int intervalMs, std::function<void()> defaultTask,
						     QObject *parent)
	: QObject(parent),
	  timer_(this),
	  hasTarget_(parent != nullptr),
	  target_(parent),
	  core_(policy, intervalMs, makeBackend(), makeDefaultTask(std::move(defaultTask)))
{
	timer_.setSingleShot(true);
	QObject::connect(&timer_, &QTimer::timeout, this, &OBSAndroidUpdateCoalescer::onTimerTimeout);
}

OBSAndroidUpdateCoalescer::~OBSAndroidUpdateCoalescer()
{
	core_.cancel();
	timerCallback_ = nullptr;
}

obs_android_coalescer::SchedulerBackend OBSAndroidUpdateCoalescer::makeBackend()
{
	obs_android_coalescer::SchedulerBackend backend;

	backend.nowMs = []() -> int64_t { return monotonicNowMs(); };

	backend.startTimer = [this](int64_t delayMs, std::function<void()> onFire) {
		timerCallback_ = std::move(onFire);
		const int clampedMs = delayMs <= 0 ? 0 : (delayMs > INT_MAX ? INT_MAX : static_cast<int>(delayMs));
		timer_.start(clampedMs);
	};

	backend.stopTimer = [this]() {
		timer_.stop();
		timerCallback_ = nullptr;
	};

	backend.postQueued = [this](std::function<void()> onFire) {
		QPointer<OBSAndroidUpdateCoalescer> self(this);
		QMetaObject::invokeMethod(
			this,
			[self, cb = std::move(onFire)]() mutable {
				if (!self)
					return;
				if (cb)
					cb();
			},
			Qt::QueuedConnection);
	};

	backend.subscribeVsync = [this](VsyncCallback onVsync) -> uint64_t {
		VsyncSubscribeFn subscribeFn;
		{
			auto &reg = vsyncRegistry();
			std::lock_guard<std::mutex> lock(reg.mutex);
			subscribeFn = reg.subscribe;
		}
		if (!subscribeFn)
			return 0;

		QPointer<OBSAndroidUpdateCoalescer> self(this);
		return subscribeFn([self, cb = std::move(onVsync)](int64_t frameTimeNs) {
			if (!self)
				return;
			if (cb)
				cb(frameTimeNs);
		});
	};

	backend.unsubscribeVsync = [](uint64_t id) {
		if (id == 0)
			return;
		VsyncUnsubscribeFn unsubscribeFn;
		{
			auto &reg = vsyncRegistry();
			std::lock_guard<std::mutex> lock(reg.mutex);
			unsubscribeFn = reg.unsubscribe;
		}
		if (unsubscribeFn)
			unsubscribeFn(id);
	};

	backend.isAlive = [this]() -> bool { return !hasTarget_ || !target_.isNull(); };

	return backend;
}

std::function<void()> OBSAndroidUpdateCoalescer::makeDefaultTask(std::function<void()> task)
{
	if (task)
		return task;
	return [this]() { emit triggered(); };
}

void OBSAndroidUpdateCoalescer::onTimerTimeout()
{
	auto cb = std::move(timerCallback_);
	timerCallback_ = nullptr;
	if (cb)
		cb();
}

void OBSAndroidUpdateCoalescer::setDefaultTask(std::function<void()> task)
{
	core_.setDefaultTask(makeDefaultTask(std::move(task)));
}

void OBSAndroidUpdateCoalescer::setPolicy(Policy policy)
{
	core_.setPolicy(policy);
}

OBSAndroidUpdateCoalescer::Policy OBSAndroidUpdateCoalescer::policy() const noexcept
{
	return core_.policy();
}

void OBSAndroidUpdateCoalescer::setIntervalMs(int intervalMs)
{
	core_.setIntervalMs(intervalMs);
}

int OBSAndroidUpdateCoalescer::intervalMs() const noexcept
{
	const int64_t ms = core_.intervalMs();
	return ms > INT_MAX ? INT_MAX : static_cast<int>(ms);
}

void OBSAndroidUpdateCoalescer::setTarget(QObject *target)
{
	hasTarget_ = (target != nullptr);
	target_ = target;
}

QObject *OBSAndroidUpdateCoalescer::target() const noexcept
{
	return target_.data();
}

void OBSAndroidUpdateCoalescer::request()
{
	core_.request();
}

void OBSAndroidUpdateCoalescer::request(std::function<void()> latestTask)
{
	core_.request(std::move(latestTask));
}

void OBSAndroidUpdateCoalescer::cancel()
{
	core_.cancel();
}

bool OBSAndroidUpdateCoalescer::flushNow()
{
	return core_.flushNow();
}

bool OBSAndroidUpdateCoalescer::isPending() const noexcept
{
	return core_.isPending();
}

bool OBSAndroidUpdateCoalescer::isActive() const noexcept
{
	return core_.isActive();
}

#endif // OBS_UPDATE_COALESCER_LOGIC_ONLY
