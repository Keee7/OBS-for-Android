/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#if defined(__ANDROID__) || defined(OBS_UI_VSYNC_LOGIC_ONLY)

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <utility>
#include <vector>

namespace obs_android_ui_vsync {

using FrameCallback = std::function<void(int64_t frameTimeNs)>;

enum class ChoreographerCommand {
	None,
	Start,
	Stop,
};

struct CommandResult {
	ChoreographerCommand command = ChoreographerCommand::None;
	uint64_t generation = 0;
};

struct SubscribeResult {
	uint64_t id = 0;
	CommandResult command;
};

struct SessionStats {
	int64_t qtTicks = 0;
	int64_t qtSessionStartNs = 0;
	int64_t qtLastTickNs = 0;
	int64_t qtMinDeltaNs = std::numeric_limits<int64_t>::max();
	int64_t qtMaxDeltaNs = 0;
	int64_t coalesced = 0;
	int64_t staleGenTicks = 0;
	int64_t dupTicks = 0;
};

struct TickOutcome {
	bool accepted = false;
	bool shouldAdvanceAnimation = false;
	int64_t sampleNs = 0;
	int64_t elapsedMs = 0;
};

// Pure-C++ state machine backing OBSAndroidVSyncAnimationDriver:
// - monotonic session generation fencing across Android UI thread and Qt GUI thread
// - duplicate / non-monotonic VSync timestamp deduplication
// - monotonic foreground resume timebase rebase
// - decoupled multi-subscriber Choreographer reference counting
struct UiVsyncController {
	struct SubscriberEntry {
		uint64_t id = 0;
		FrameCallback callback;
	};

	bool shouldRunChoreographer() const { return !backgroundPaused && (animationRunning || !subscribers.empty()); }

	bool isChoreographerRunning() const { return choreographerRunning; }

	bool isAnimationRunning() const { return animationRunning; }

	bool isBackgroundPaused() const { return backgroundPaused; }

	size_t subscriberCount() const { return subscribers.size(); }

	uint64_t currentGeneration() const { return activeGeneration.load(std::memory_order_acquire); }

	// Called on the Android UI thread from Choreographer.FrameCallback.
	// Returns true when the caller should enqueue a queued GUI-thread tick.
	bool enqueueFromUiThread(uint64_t generation, int64_t frameTimeNanos)
	{
		const uint64_t currentGen = activeGeneration.load(std::memory_order_acquire);
		if (generation == 0 || generation != currentGen) {
			staleGenTicks.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		latestFrameTimeNs.store(frameTimeNanos, std::memory_order_relaxed);
		latestGeneration.store(generation, std::memory_order_release);
		if (tickPending.exchange(true, std::memory_order_acq_rel)) {
			coalescedTicks.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		return true;
	}

	void cancelPendingTick() { tickPending.store(false, std::memory_order_release); }

	CommandResult onAnimationStarted(int64_t nowNs)
	{
		animationRunning = true;
		hasVsyncTick = false;
		resumedFromBackground = false;
		resumeBaseElapsedMs = 0;
		startClockNs = nowNs;
		lastElapsedMs = 0;
		if (!choreographerRunning) {
			coalescedTicks.store(0, std::memory_order_relaxed);
			staleGenTicks.store(0, std::memory_order_relaxed);
			dupTicks = 0;
			resetTimingStats();
		}
		return syncChoreographerState();
	}

	CommandResult onAnimationStopped()
	{
		animationRunning = false;
		hasVsyncTick = false;
		resumedFromBackground = false;
		resumeBaseElapsedMs = 0;
		return syncChoreographerState();
	}

	CommandResult onBackgroundPausedChanged(bool paused)
	{
		if (paused == backgroundPaused)
			return {};
		backgroundPaused = paused;
		if (!paused && animationRunning) {
			// Preserve monotonic elapsed() across background sleep; anchor on the first post-resume tick.
			hasVsyncTick = false;
			resumedFromBackground = true;
			resumeBaseElapsedMs = lastElapsedMs;
			startClockNs = 0;
		}
		return syncChoreographerState();
	}

	SubscribeResult subscribe(FrameCallback cb)
	{
		SubscribeResult res;
		if (!cb)
			return res;
		const uint64_t id = nextSubscriberId++;
		subscribers.push_back(SubscriberEntry{id, std::move(cb)});
		res.id = id;
		res.command = syncChoreographerState();
		return res;
	}

	CommandResult unsubscribe(uint64_t subId)
	{
		if (subId == 0)
			return {};
		const auto it = std::find_if(subscribers.begin(), subscribers.end(),
					     [subId](const SubscriberEntry &entry) { return entry.id == subId; });
		if (it == subscribers.end())
			return {};
		subscribers.erase(it);
		return syncChoreographerState();
	}

	void onShutdown()
	{
		subscribers.clear();
		animationRunning = false;
		choreographerRunning = false;
		hasVsyncTick = false;
		resumedFromBackground = false;
		resumeBaseElapsedMs = 0;
		lastProcessedFrameNs = 0;
		tickPending.store(false, std::memory_order_release);
		bumpGeneration();
	}

	int64_t elapsed(int64_t qtFallbackElapsedMs) const
	{
		if (!animationRunning)
			return 0;
		if (hasVsyncTick)
			return lastElapsedMs;
		if (resumedFromBackground)
			return resumeBaseElapsedMs;
		return qtFallbackElapsedMs;
	}

	TickOutcome processVsyncTick(int64_t nowNs, int64_t qtFallbackElapsedMs, bool closingDown)
	{
		TickOutcome out;
		tickPending.store(false, std::memory_order_release);
		if (closingDown || backgroundPaused || !choreographerRunning || !shouldRunChoreographer())
			return out;

		const uint64_t pendingGen = latestGeneration.load(std::memory_order_acquire);
		const uint64_t currentGen = activeGeneration.load(std::memory_order_acquire);
		if (pendingGen == 0 || pendingGen != currentGen) {
			staleGenTicks.fetch_add(1, std::memory_order_relaxed);
			return out;
		}

		const int64_t ftNs = latestFrameTimeNs.load(std::memory_order_relaxed);
		const int64_t sampleNs = (ftNs > 0) ? ftNs : nowNs;
		if (lastProcessedFrameNs > 0 && sampleNs <= lastProcessedFrameNs) {
			dupTicks++;
			return out;
		}
		lastProcessedFrameNs = sampleNs;

		out.accepted = true;
		out.sampleNs = sampleNs;

		if (animationRunning) {
			if (startClockNs == 0)
				startClockNs = sampleNs;
			const int64_t deltaMs = (sampleNs > startClockNs) ? ((sampleNs - startClockNs) / 1000000LL) : 0;
			const int64_t vsyncMs = resumeBaseElapsedMs + deltaMs;
			if (!hasVsyncTick) {
				if (resumedFromBackground) {
					lastElapsedMs = (vsyncMs >= resumeBaseElapsedMs) ? vsyncMs : resumeBaseElapsedMs;
				} else {
					const int64_t baseMs = (qtFallbackElapsedMs > 0) ? qtFallbackElapsedMs : 0;
					lastElapsedMs = (vsyncMs >= baseMs) ? vsyncMs : baseMs;
				}
				hasVsyncTick = true;
			} else if (vsyncMs > lastElapsedMs) {
				lastElapsedMs = vsyncMs;
			}
			out.shouldAdvanceAnimation = true;
			out.elapsedMs = lastElapsedMs;
		}

		if (qtSessionTicks == 0) {
			qtSessionStartNs = nowNs;
			qtMinDeltaNs = std::numeric_limits<int64_t>::max();
			qtMaxDeltaNs = 0;
		} else if (nowNs > qtLastTickNs) {
			const int64_t delta = nowNs - qtLastTickNs;
			if (delta < qtMinDeltaNs)
				qtMinDeltaNs = delta;
			if (delta > qtMaxDeltaNs)
				qtMaxDeltaNs = delta;
		}
		qtLastTickNs = nowNs;
		qtSessionTicks++;
		return out;
	}

	// Safely invokes active subscribers for sampleNs, tolerating subscribe/unsubscribe inside callbacks.
	size_t dispatchSubscribers(int64_t sampleNs)
	{
		if (subscribers.empty())
			return 0;
		std::vector<uint64_t> ids;
		ids.reserve(subscribers.size());
		for (const auto &entry : subscribers)
			ids.push_back(entry.id);

		size_t invoked = 0;
		for (uint64_t id : ids) {
			const auto it = std::find_if(subscribers.begin(), subscribers.end(),
						     [id](const SubscriberEntry &entry) { return entry.id == id; });
			if (it == subscribers.end())
				continue;
			FrameCallback cb = it->callback;
			if (cb) {
				cb(sampleNs);
				invoked++;
			}
		}
		return invoked;
	}

	SessionStats takeStats()
	{
		SessionStats stats;
		stats.qtTicks = qtSessionTicks;
		stats.qtSessionStartNs = qtSessionStartNs;
		stats.qtLastTickNs = qtLastTickNs;
		stats.qtMinDeltaNs = qtMinDeltaNs;
		stats.qtMaxDeltaNs = qtMaxDeltaNs;
		stats.coalesced = coalescedTicks.exchange(0, std::memory_order_relaxed);
		stats.staleGenTicks = staleGenTicks.exchange(0, std::memory_order_relaxed);
		stats.dupTicks = dupTicks;
		dupTicks = 0;
		resetTimingStats();
		return stats;
	}

private:
	uint64_t bumpGeneration() { return activeGeneration.fetch_add(1, std::memory_order_acq_rel) + 1; }

	void resetTimingStats()
	{
		qtSessionTicks = 0;
		qtSessionStartNs = 0;
		qtLastTickNs = 0;
		qtMinDeltaNs = std::numeric_limits<int64_t>::max();
		qtMaxDeltaNs = 0;
	}

	CommandResult syncChoreographerState()
	{
		const bool wantRunning = shouldRunChoreographer();
		if (wantRunning == choreographerRunning)
			return {};
		choreographerRunning = wantRunning;
		lastProcessedFrameNs = 0;
		tickPending.store(false, std::memory_order_release);
		const uint64_t gen = bumpGeneration();
		return CommandResult{wantRunning ? ChoreographerCommand::Start : ChoreographerCommand::Stop, gen};
	}

	bool animationRunning = false;
	bool backgroundPaused = false;
	bool choreographerRunning = false;
	bool hasVsyncTick = false;
	bool resumedFromBackground = false;
	int64_t startClockNs = 0;
	int64_t resumeBaseElapsedMs = 0;
	int64_t lastElapsedMs = 0;
	int64_t lastProcessedFrameNs = 0;
	int64_t dupTicks = 0;
	int64_t qtSessionTicks = 0;
	int64_t qtSessionStartNs = 0;
	int64_t qtLastTickNs = 0;
	int64_t qtMinDeltaNs = std::numeric_limits<int64_t>::max();
	int64_t qtMaxDeltaNs = 0;
	uint64_t nextSubscriberId = 1;
	std::vector<SubscriberEntry> subscribers;
	std::atomic<uint64_t> activeGeneration{0};
	std::atomic<bool> tickPending{false};
	std::atomic<int64_t> latestFrameTimeNs{0};
	std::atomic<uint64_t> latestGeneration{0};
	std::atomic<int64_t> coalescedTicks{0};
	std::atomic<int64_t> staleGenTicks{0};
};

} // namespace obs_android_ui_vsync

#endif // defined(__ANDROID__) || defined(OBS_UI_VSYNC_LOGIC_ONLY)

#if defined(__ANDROID__) && !defined(OBS_UI_VSYNC_LOGIC_ONLY)
#include <QAnimationDriver>
#include <QJniObject>
#include <QtGlobal>

class QApplication;

// Drives Qt's QUnifiedTimer (QScroller & QAbstractAnimation) and optional decoupled UI frame
// subscribers on-demand from Android's UI Choreographer VSync so touch scrolling and UI
// animations match 60-165Hz / LTPO displays with zero callbacks when idle or backgrounded.
class OBSAndroidVSyncAnimationDriver final : public QAnimationDriver {
	Q_OBJECT

public:
	using FrameCallback = obs_android_ui_vsync::FrameCallback;

	static OBSAndroidVSyncAnimationDriver *installForApplication(QApplication *app);
	static OBSAndroidVSyncAnimationDriver *activeDriver();
	~OBSAndroidVSyncAnimationDriver() override;

	qint64 elapsed() const override;
	void notifyVsyncFromUiThread(quint64 generation, qint64 frameTimeNanos);
	uint64_t subscribeFrameTick(FrameCallback cb);
	void unsubscribeFrameTick(uint64_t subId);

private:
	explicit OBSAndroidVSyncAnimationDriver(QObject *parent = nullptr);

	bool initialize();
	void onVsyncTick();
	void onDriverStarted();
	void onDriverStopped();
	void onApplicationStateChanged(Qt::ApplicationState state);
	void flushQtStats(const char *reason);
	void dispatchJavaCommand(const obs_android_ui_vsync::CommandResult &cmd);
	void callJavaClose();

	qint64 token = 0;
	QJniObject javaDriver;
	bool installed = false;
	obs_android_ui_vsync::UiVsyncController controller;
};
#endif
