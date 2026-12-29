#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace obs_volume_meter_state {

constexpr uint64_t kIdleTimeoutNs = 500000000ULL; // 500 ms

struct RectI {
	int x = 0;
	int y = 0;
	int w = 0;
	int h = 0;

	constexpr bool isEmpty() const { return w <= 0 || h <= 0; }
	constexpr int right() const { return x + w; }
	constexpr int bottom() const { return y + h; }

	constexpr bool contains(const RectI &other) const
	{
		if (isEmpty() || other.isEmpty())
			return false;
		return other.x >= x && other.y >= y && other.right() <= right() && other.bottom() <= bottom();
	}

	constexpr bool intersects(const RectI &other) const
	{
		if (isEmpty() || other.isEmpty())
			return false;
		return x < other.right() && other.x < right() && y < other.bottom() && other.y < bottom();
	}
	constexpr int64_t area() const { return isEmpty() ? 0 : static_cast<int64_t>(w) * static_cast<int64_t>(h); }

	constexpr int64_t intersectionArea(const RectI &other) const
	{
		if (isEmpty() || other.isEmpty())
			return 0;
		const int ix1 = std::max(x, other.x);
		const int iy1 = std::max(y, other.y);
		const int ix2 = std::min(right(), other.right());
		const int iy2 = std::min(bottom(), other.bottom());
		if (ix2 <= ix1 || iy2 <= iy1)
			return 0;
		return static_cast<int64_t>(ix2 - ix1) * static_cast<int64_t>(iy2 - iy1);
	}
};

constexpr bool isOccludedByModalWindow(bool hasActiveModal, bool sameWindow, bool modalVisible,
				       const RectI &modalGeometry, const RectI &meterWindowGeometry,
				       const RectI &meterGlobalGeometry = RectI{})
{
	if (!hasActiveModal || sameWindow || !modalVisible)
		return false;
	if (modalGeometry.contains(meterWindowGeometry))
		return true;
	if (!meterGlobalGeometry.isEmpty() && modalGeometry.contains(meterGlobalGeometry))
		return true;
	const int64_t hostArea = meterWindowGeometry.area();
	return hostArea > 0 && modalGeometry.intersectionArea(meterWindowGeometry) * 100 >= hostArea * 65;
}

enum class PaintMode : uint8_t {
	FullBar,         // paintedRegion covers entire barRect -> fresh snapshot, lastSnapshot = drawSnap
	UsePending,      // partial paint covering pendingTimerRegion -> reuse pendingTimerSnapshot, lastSnapshot = drawSnap
	PartialFallback, // partial paint not covering barRect or pendingTimerRegion -> fresh snapshot, invalidate lastSnapshot
};

constexpr PaintMode selectPaintMode(bool paintedRegionEmpty, bool barRectCovered, bool hasPendingTimerSnapshot,
				    bool pendingRegionCovered)
{
	if (paintedRegionEmpty)
		return PaintMode::PartialFallback;
	if (barRectCovered)
		return PaintMode::FullBar;
	if (hasPendingTimerSnapshot && pendingRegionCovered)
		return PaintMode::UsePending;
	return PaintMode::PartialFallback;
}

enum class MeterState : uint8_t {
	Hidden = 0,        // Not visible or modal-occluded: 0 active refs, 0 silent refs.
	Active = 1,        // Active signal / clipping / forced visual update: 1 active ref, 0 silent refs.
	Decay = 2,         // No new signal, decaying toward floor / awaiting final paint: 1 active ref, 0 silent refs.
	SilentAtFloor = 3, // Visible, at floor, delta empty, audio callbacks still arriving (<500ms): 0 active, 1 silent.
	Idle = 4,          // Visible, at floor, delta empty, audio stopped (>500ms, indicator cleared): 0 active, 0 silent.
};

enum class AudioWakeMode : uint8_t {
	Disabled = 0,       // Hidden / occluded / destroyed: never post queued wake.
	Awake = 1,          // Active / Decay: updateTimer is already running.
	WakeOnSignal = 2,   // SilentAtFloor: post queued wake only when anySignal is true.
	WakeOnAnyAudio = 3, // Idle: post queued wake on any audio callback (including silence to restore indicator).
};

struct RefDelta {
	int activeDelta = 0;
	int silentDelta = 0;
};

struct TimerPoolState {
	int activeCount = 0;
	int silentCount = 0;
	bool appSuspended = false;

	void apply(RefDelta d)
	{
		activeCount = std::max(0, activeCount + d.activeDelta);
		silentCount = std::max(0, silentCount + d.silentDelta);
	}

	bool shouldRunUpdateTimer() const { return !appSuspended && activeCount > 0; }
	bool shouldRunIdleCheckTimer() const { return !appSuspended && silentCount > 0; }
};

struct MeterActivityMachine {
	MeterState state{MeterState::Hidden};
	bool visible{false};
	bool occluded{false};
	std::atomic<uint8_t> audioWakeMode{static_cast<uint8_t>(AudioWakeMode::Disabled)};
	std::atomic<bool> wakePosted{false};
	std::atomic<bool> needsRedraw{true};
	std::atomic<bool> settledAtFloor{false};
	std::atomic<uint64_t> lastUpdateTimeNs{0};

	static constexpr int activeRefFor(MeterState s)
	{
		return (s == MeterState::Active || s == MeterState::Decay) ? 1 : 0;
	}

	static constexpr int silentRefFor(MeterState s) { return (s == MeterState::SilentAtFloor) ? 1 : 0; }

	static constexpr AudioWakeMode wakeModeFor(MeterState s)
	{
		switch (s) {
		case MeterState::Active:
		case MeterState::Decay:
			return AudioWakeMode::Awake;
		case MeterState::SilentAtFloor:
			return AudioWakeMode::WakeOnSignal;
		case MeterState::Idle:
			return AudioWakeMode::WakeOnAnyAudio;
		case MeterState::Hidden:
		default:
			return AudioWakeMode::Disabled;
		}
	}

	bool needsTimerTick() const { return state == MeterState::Active || state == MeterState::Decay; }

	RefDelta transitionTo(MeterState next)
	{
		if (state == next)
			return {};
		const RefDelta delta{activeRefFor(next) - activeRefFor(state),
				     silentRefFor(next) - silentRefFor(state)};
		state = next;
		const AudioWakeMode mode = wakeModeFor(next);
		if (mode == AudioWakeMode::WakeOnSignal || mode == AudioWakeMode::WakeOnAnyAudio) {
			// Clear wakePosted BEFORE publishing sleeping wakeMode (Dekker step 1).
			wakePosted.store(false, std::memory_order_seq_cst);
		}
		audioWakeMode.store(static_cast<uint8_t>(mode), std::memory_order_seq_cst);
		return delta;
	}

	// Audio-thread lock-free entry point. Returns true iff caller must post a single
	// queued wakeFromAudioThread() to the GUI thread.
	bool onAudioLevels(uint64_t ts, bool anySignal)
	{
		lastUpdateTimeNs.store(ts, std::memory_order_seq_cst);
		if (anySignal) {
			needsRedraw.store(true, std::memory_order_seq_cst);
		}
		const auto mode = static_cast<AudioWakeMode>(audioWakeMode.load(std::memory_order_seq_cst));
		if (mode == AudioWakeMode::WakeOnAnyAudio || (mode == AudioWakeMode::WakeOnSignal && anySignal)) {
			needsRedraw.store(true, std::memory_order_release);
			return !wakePosted.exchange(true, std::memory_order_acq_rel);
		}
		if (mode == AudioWakeMode::Awake && (anySignal || !settledAtFloor.load(std::memory_order_acquire))) {
			needsRedraw.store(true, std::memory_order_release);
		}
		return false;
	}

	RefDelta onShow(bool hasNonEmptySize)
	{
		visible = true;
		occluded = false;
		needsRedraw.store(true, std::memory_order_release);
		if (!hasNonEmptySize)
			return transitionTo(MeterState::Hidden);
		return transitionTo(MeterState::Active);
	}

	RefDelta onHide()
	{
		visible = false;
		occluded = false;
		wakePosted.store(false, std::memory_order_release);
		return transitionTo(MeterState::Hidden);
	}

	RefDelta onOccluded(bool isOccluded, bool hasNonEmptySize)
	{
		if (occluded == isOccluded)
			return {};
		occluded = isOccluded;
		if (occluded) {
			wakePosted.store(false, std::memory_order_release);
			return transitionTo(MeterState::Hidden);
		}
		if (visible && hasNonEmptySize) {
			needsRedraw.store(true, std::memory_order_release);
			return transitionTo(MeterState::Active);
		}
		return {};
	}

	RefDelta onWakeFromAudio(bool hasNonEmptySize)
	{
		wakePosted.store(false, std::memory_order_release);
		if (!visible || occluded || !hasNonEmptySize)
			return {};
		needsRedraw.store(true, std::memory_order_release);
		return transitionTo(MeterState::Active);
	}

	RefDelta onVisualWake(bool hasNonEmptySize)
	{
		needsRedraw.store(true, std::memory_order_release);
		if (!visible || occluded || !hasNonEmptySize)
			return {};
		return transitionTo(MeterState::Active);
	}

	RefDelta onTickResult(bool atFloor, bool deltaEmpty, bool paintedIdle, bool clipping, bool hasPendingSnapshot,
			      uint64_t observedLastUpdateTs)
	{
		settledAtFloor.store(atFloor, std::memory_order_release);
		if (!visible || occluded)
			return transitionTo(MeterState::Hidden);

		if (!atFloor || clipping || !deltaEmpty || hasPendingSnapshot) {
			const MeterState next = (clipping || needsRedraw.load(std::memory_order_acquire))
							? MeterState::Active
							: MeterState::Decay;
			return transitionTo(next);
		}

		const MeterState sleepState = paintedIdle ? MeterState::Idle : MeterState::SilentAtFloor;
		RefDelta d = transitionTo(sleepState);

		// Dekker step 2: re-check for concurrent audio arrival after publishing sleeping wakeMode.
		const bool racedRedraw = needsRedraw.load(std::memory_order_seq_cst);
		const bool racedAudio = (sleepState == MeterState::Idle) &&
					(lastUpdateTimeNs.load(std::memory_order_seq_cst) != observedLastUpdateTs);
		if (racedRedraw || racedAudio) {
			const RefDelta back = transitionTo(MeterState::Active);
			d.activeDelta += back.activeDelta;
			d.silentDelta += back.silentDelta;
		}
		return d;
	}

	RefDelta onIdleCheckTick(uint64_t nowNs, bool hasNonEmptySize)
	{
		if (state != MeterState::SilentAtFloor)
			return {};
		if (!visible || occluded || !hasNonEmptySize)
			return transitionTo(MeterState::Hidden);

		const uint64_t lastTs = lastUpdateTimeNs.load(std::memory_order_acquire);
		if (lastTs == 0 || (nowNs > lastTs && (nowNs - lastTs) > kIdleTimeoutNs)) {
			needsRedraw.store(true, std::memory_order_release);
			return transitionTo(MeterState::Active);
		}
		return {};
	}
};

} // namespace obs_volume_meter_state

#ifndef OBS_VOLUME_METER_LOGIC_ONLY

#include <obs.hpp>

#include <QMutex>
#include <QPixmap>
#include <QRegion>
#include <QWidget>

#include <array>

#define FADER_PRECISION 4096.0

class VolumeMeterController;

class VolumeMeter : public QWidget {
	Q_OBJECT

	Q_PROPERTY(QColor backgroundNominalColor READ getBackgroundNominalColor WRITE setBackgroundNominalColor
			   DESIGNABLE true)
	Q_PROPERTY(QColor backgroundWarningColor READ getBackgroundWarningColor WRITE setBackgroundWarningColor
			   DESIGNABLE true)
	Q_PROPERTY(
		QColor backgroundErrorColor READ getBackgroundErrorColor WRITE setBackgroundErrorColor DESIGNABLE true)
	Q_PROPERTY(QColor foregroundNominalColor READ getForegroundNominalColor WRITE setForegroundNominalColor
			   DESIGNABLE true)
	Q_PROPERTY(QColor foregroundWarningColor READ getForegroundWarningColor WRITE setForegroundWarningColor
			   DESIGNABLE true)
	Q_PROPERTY(
		QColor foregroundErrorColor READ getForegroundErrorColor WRITE setForegroundErrorColor DESIGNABLE true)

	Q_PROPERTY(QColor backgroundNominalColorDisabled READ getBackgroundNominalColorDisabled WRITE
			   setBackgroundNominalColorDisabled DESIGNABLE true)
	Q_PROPERTY(QColor backgroundWarningColorDisabled READ getBackgroundWarningColorDisabled WRITE
			   setBackgroundWarningColorDisabled DESIGNABLE true)
	Q_PROPERTY(QColor backgroundErrorColorDisabled READ getBackgroundErrorColorDisabled WRITE
			   setBackgroundErrorColorDisabled DESIGNABLE true)
	Q_PROPERTY(QColor foregroundNominalColorDisabled READ getForegroundNominalColorDisabled WRITE
			   setForegroundNominalColorDisabled DESIGNABLE true)
	Q_PROPERTY(QColor foregroundWarningColorDisabled READ getForegroundWarningColorDisabled WRITE
			   setForegroundWarningColorDisabled DESIGNABLE true)
	Q_PROPERTY(QColor foregroundErrorColorDisabled READ getForegroundErrorColorDisabled WRITE
			   setForegroundErrorColorDisabled DESIGNABLE true)

	Q_PROPERTY(QColor magnitudeColor READ getMagnitudeColor WRITE setMagnitudeColor DESIGNABLE true)
	Q_PROPERTY(QColor majorTickColor READ getMajorTickColor WRITE setMajorTickColor DESIGNABLE true)
	Q_PROPERTY(QColor minorTickColor READ getMinorTickColor WRITE setMinorTickColor DESIGNABLE true)

	friend class VolumeControl;
	friend class VolumeMeterController;

private:
	OBSWeakSource weakSource;
	OBSVolMeter obsVolumeMeter;

	void onUpdateTimerTick();
	void onIdleCheckTick(uint64_t nowNs);
	void wakeForVisualChange();
	bool isOccludedByModal() const;
	void setOccluded(bool occluded);
	void refreshModalOcclusion();
	bool needsTimerTick() const;

	static void obsVolMeterChanged(void *data, const float magnitude[MAX_AUDIO_CHANNELS],
				       const float peak[MAX_AUDIO_CHANNELS], const float inputPeak[MAX_AUDIO_CHANNELS]);

	OBSSignal destroyedSignal;
	static void obsSourceDestroyed(void *data, calldata_t *);

	inline void resetLevels();
	inline void doLayout();
	inline bool detectIdle(uint64_t ts);
	inline void calculateBallistics(uint64_t ts, qreal timeSinceLastRedraw = 0.0);
	inline void calculateBallisticsForChannel(int channelNr, uint64_t ts, qreal timeSinceLastRedraw);

	inline int convertToInt(float number);
	QColor getPeakColor(float peakHold);

	void paintHTicks(QPainter &painter, int x, int y, int width);
	void paintVTicks(QPainter &painter, int x, int y, int height);

	QMutex dataMutex;

	uint64_t currentLastUpdateTime{0};
	float currentMagnitude[MAX_AUDIO_CHANNELS];
	float currentPeak[MAX_AUDIO_CHANNELS];
	float currentInputPeak[MAX_AUDIO_CHANNELS];

	int displayNrAudioChannels{0};
	float displayMagnitude[MAX_AUDIO_CHANNELS];
	float displayPeak[MAX_AUDIO_CHANNELS];
	float displayPeakHold[MAX_AUDIO_CHANNELS];
	uint64_t displayPeakHoldLastUpdateTime[MAX_AUDIO_CHANNELS];
	float displayInputPeakHold[MAX_AUDIO_CHANNELS];
	uint64_t displayInputPeakHoldLastUpdateTime[MAX_AUDIO_CHANNELS];

	void updateTickLabelTokenSize();

	QPixmap backgroundCache;
	void updateBackgroundCache(bool force = false);

	QSize tickTextTokenRect;

	QColor backgroundNominalColor;
	QColor backgroundWarningColor;
	QColor backgroundErrorColor;
	QColor foregroundNominalColor;
	QColor foregroundWarningColor;
	QColor foregroundErrorColor;

	QColor backgroundNominalColorDisabled;
	QColor backgroundWarningColorDisabled;
	QColor backgroundErrorColorDisabled;
	QColor foregroundNominalColorDisabled;
	QColor foregroundWarningColorDisabled;
	QColor foregroundErrorColorDisabled;

	QColor clipColor;
	QColor magnitudeColor;
	QColor majorTickColor;
	QColor minorTickColor;

	int meterThickness;
	qreal meterFontScaling;

	qreal minimumLevel;
	qreal warningLevel;
	qreal errorLevel;
	qreal clipLevel;
	qreal minimumInputLevel;
	qreal peakDecayRate;
	qreal magnitudeIntegrationTime;
	qreal peakHoldDuration;
	qreal inputPeakHoldDuration;

	QColor p_backgroundNominalColor;
	QColor p_backgroundWarningColor;
	QColor p_backgroundErrorColor;
	QColor p_foregroundNominalColor;
	QColor p_foregroundWarningColor;
	QColor p_foregroundErrorColor;

	struct PaintedSnapshot {
		bool valid = false;
		bool idle = true;
		bool clipping = false;
		bool vertical = false;
		bool muted = false;
		bool useDisabledColors = false;
		bool atFloor = true;
		QSize widgetSize;
		int channels = 0;
		int meterLength = 0;
		int warningPos = 0;
		int errorPos = 0;
		std::array<int, MAX_AUDIO_CHANNELS> peakPos{};
		std::array<int, MAX_AUDIO_CHANNELS> holdPos{};
		std::array<int, MAX_AUDIO_CHANNELS> magPos{};
		std::array<QRgb, MAX_AUDIO_CHANNELS> holdColor{};
		std::array<QRgb, MAX_AUDIO_CHANNELS> inputColor{};
	};

	bool advanceBallistics(uint64_t ts);
	PaintedSnapshot captureSnapshot(bool idle);
	QRegion computeDeltaRegion(const PaintedSnapshot &prev, const PaintedSnapshot &cur) const;

	uint64_t lastRedrawTime{0};
	uint64_t lastBallisticsTime{0};
	int channels{0};
	obs_volume_meter_state::MeterActivityMachine activity;
	bool lastPaintedIdle{true};
	bool clipping{false};
	bool vertical{false};
	bool hidden{false};
	bool muted{false};
	bool useDisabledColors{false};
	PaintedSnapshot lastSnapshot;
	PaintedSnapshot pendingTimerSnapshot;
	QRegion pendingTimerRegion;
	bool hasPendingTimerSnapshot{false};

public:
	explicit VolumeMeter(QWidget *parent = nullptr, obs_source_t *source = nullptr);
	~VolumeMeter();

	void setLevels(const float magnitude[MAX_AUDIO_CHANNELS], const float peak[MAX_AUDIO_CHANNELS],
		       const float inputPeak[MAX_AUDIO_CHANNELS]);
	bool needLayoutChange();

	void setVertical(bool vertical = true);
	void setUseDisabledColors(bool enable);
	void setMuted(bool mute);

	void refreshColors();
	QRect getBarRect() const;

	QColor getBackgroundNominalColor() const;
	void setBackgroundNominalColor(QColor c);
	QColor getBackgroundWarningColor() const;
	void setBackgroundWarningColor(QColor c);
	QColor getBackgroundErrorColor() const;
	void setBackgroundErrorColor(QColor c);
	QColor getForegroundNominalColor() const;
	void setForegroundNominalColor(QColor c);
	QColor getForegroundWarningColor() const;
	void setForegroundWarningColor(QColor c);
	QColor getForegroundErrorColor() const;
	void setForegroundErrorColor(QColor c);

	QColor getBackgroundNominalColorDisabled() const;
	void setBackgroundNominalColorDisabled(QColor c);
	QColor getBackgroundWarningColorDisabled() const;
	void setBackgroundWarningColorDisabled(QColor c);
	QColor getBackgroundErrorColorDisabled() const;
	void setBackgroundErrorColorDisabled(QColor c);
	QColor getForegroundNominalColorDisabled() const;
	void setForegroundNominalColorDisabled(QColor c);
	QColor getForegroundWarningColorDisabled() const;
	void setForegroundWarningColorDisabled(QColor c);
	QColor getForegroundErrorColorDisabled() const;
	void setForegroundErrorColorDisabled(QColor c);

	QColor getMagnitudeColor() const;
	void setMagnitudeColor(QColor c);
	QColor getMajorTickColor() const;
	void setMajorTickColor(QColor c);
	QColor getMinorTickColor() const;
	void setMinorTickColor(QColor c);

	qreal getWarningLevel() const;
	void setWarningLevel(qreal v);
	qreal getErrorLevel() const;
	void setErrorLevel(qreal v);

	void setPeakDecayRate(qreal v);
	void setPeakMeterType(enum obs_peak_meter_type peakMeterType);

	virtual void resizeEvent(QResizeEvent *event) override;
	virtual void showEvent(QShowEvent *event) override;
	virtual void hideEvent(QHideEvent *event) override;
	virtual void mousePressEvent(QMouseEvent *event) override;
	virtual void wheelEvent(QWheelEvent *event) override;

	QSize minimumSizeHint() const override;
	QSize sizeHint() const override;

protected:
	void paintEvent(QPaintEvent *event) override;

private slots:
	void onSourceDestroyed() { deleteLater(); }
	void wakeFromAudioThread();
};

#endif // OBS_VOLUME_METER_LOGIC_ONLY
