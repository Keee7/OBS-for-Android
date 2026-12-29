#pragma once

#include "StatusBarWidget.hpp"

#include <obs.hpp>

#include <QPointer>
#include <QStatusBar>

class QEvent;
class QLabel;
class QShowEvent;
class QTimer;

class OBSBasicStatusBar : public QStatusBar {
	Q_OBJECT

private:
	StatusBarWidget *statusWidget = nullptr;
#ifdef __ANDROID__
	int regularMinimumHeight = 0;
#endif

	enum class StatusIconState {
		Unknown,
		Inactive,
		Excellent,
		Good,
		Mediocre,
		Bad,
		Disconnected,
	};
	enum class StreamIconState {
		Unknown,
		Inactive,
		Active,
	};
	enum class RecordIconState {
		Unknown,
		Inactive,
		Active,
		PauseActive,
		PauseInactive,
	};

	StatusIconState statusIconState = StatusIconState::Unknown;
	StatusIconState appliedStatusIconState = StatusIconState::Unknown;
	StreamIconState streamIconState = StreamIconState::Unknown;
	StreamIconState appliedStreamIconState = StreamIconState::Unknown;
	RecordIconState recordIconState = RecordIconState::Unknown;
	RecordIconState appliedRecordIconState = RecordIconState::Unknown;
	bool visualSyncPending = false;
	QString cachedMessage;
	QString cachedKbpsText = QStringLiteral("0 kbps");
	QString cachedDroppedFramesText;
	QString cachedDelayText;

	OBSWeakOutputAutoRelease streamOutput;
	std::vector<OBSSignal> streamSigs;
	OBSWeakOutputAutoRelease recordOutput;
	bool active = false;
	bool overloadedNotify = true;
	bool streamPauseIconToggle = false;
	bool disconnected = false;
	bool firstCongestionUpdate = false;

	std::vector<float> congestionArray;

	int retries = 0;
	int totalStreamSeconds = 0;
	int totalRecordSeconds = 0;

	int reconnectTimeout = 0;

	int delaySecTotal = 0;
	int delaySecStarting = 0;
	int delaySecStopping = 0;

	int startSkippedFrameCount = 0;
	int startTotalFrameCount = 0;
	int lastSkippedFrameCount = 0;

	int seconds = 0;
	uint64_t lastBytesSent = 0;
	uint64_t lastBytesSentTime = 0;

	QPixmap excellentPixmap;
	QPixmap goodPixmap;
	QPixmap mediocrePixmap;
	QPixmap badPixmap;
	QPixmap disconnectedPixmap;
	QPixmap inactivePixmap;

	QPixmap recordingActivePixmap;
	QPixmap recordingPausePixmap;
	QPixmap recordingPauseInactivePixmap;
	QPixmap recordingInactivePixmap;
	QPixmap streamingActivePixmap;
	QPixmap streamingInactivePixmap;

	float lastCongestion = 0.0f;

	QPointer<QTimer> refreshTimer;
	QPointer<QTimer> messageTimer;

	obs_output_t *GetOutput();

	void Activate();
	void Deactivate();

	void UpdateDelayMsg();
	void UpdateBandwidth();
	void UpdateStreamTime();
	void UpdateStreamTimeLabel();
	void UpdateRecordTime();
	void UpdateRecordTimeLabel();
	void UpdateDroppedFrames();

	bool ShouldUpdateVisuals() const;
	void FlushVisualUpdates();
	void SetLabelText(QLabel *label, const QString &text, bool allowGrow = true);
	void SetStatusIcon(StatusIconState state, bool force = false);
	void SetStreamIcon(StreamIconState state, bool force = false);
	void SetRecordIcon(RecordIconState state, bool force = false);
	void ApplyIcons(bool force = false);
#ifdef __ANDROID__
	void UpdateStableLabelSizes();
	void OnApplicationStateChanged(Qt::ApplicationState state);
#endif

	static void OBSOutputReconnect(void *data, calldata_t *params);
	static void OBSOutputReconnectSuccess(void *data, calldata_t *params);

public slots:
	void UpdateCPUUsage();

	void clearMessage();
	void showMessage(const QString &message, int timeout = 0);

private slots:
	void Reconnect(int seconds);
	void ReconnectSuccess();
	void UpdateStatusBar();
	void UpdateCurrentFPS();
	void UpdateIcons();

protected:
	void showEvent(QShowEvent *event) override;
#ifdef __ANDROID__
	void changeEvent(QEvent *event) override;
#endif

public:
	OBSBasicStatusBar(QWidget *parent);

#ifdef __ANDROID__
	void SetAndroidPhoneLayout(bool phone);
#endif

	void StreamDelayStarting(int sec);
	void StreamDelayStopping(int sec);
	void StreamStarted(obs_output_t *output);
	void StreamStopped();
	void RecordingStarted(obs_output_t *output);
	void RecordingStopped();
	void RecordingPaused();
	void RecordingUnpaused();

	void ReconnectClear();
};
