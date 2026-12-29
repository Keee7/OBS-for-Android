#include "OBSBasicStatusBar.hpp"
#include "ui_StatusBarWidget.h"

#include <widgets/OBSBasic.hpp>

#include <QApplication>
#include <QEvent>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QShowEvent>
#include <QWindow>

#include <algorithm>

#include "moc_OBSBasicStatusBar.cpp"

namespace {
#ifdef __ANDROID__
int ComputeLabelWidth(const QLabel *label, const QString &sampleText)
{
	const QFontMetrics fm(label->font());
	const QMargins cm = label->contentsMargins();
	const int extra = cm.left() + cm.right() + 2 * label->margin() + 2 * label->frameWidth() + 4;
	return fm.horizontalAdvance(sampleText) + extra;
}

int ComputeLabelHeight(const QLabel *label)
{
	const QFontMetrics fm(label->font());
	const QMargins cm = label->contentsMargins();
	const int extra = cm.top() + cm.bottom() + 2 * label->margin() + 2 * label->frameWidth();
	return std::max(fm.height() + extra, label->sizeHint().height());
}

void ApplyFixedLabelSize(QLabel *label, const QString &sampleText)
{
	label->ensurePolished();
	const int w = std::max(ComputeLabelWidth(label, sampleText), ComputeLabelWidth(label, label->text()));
	const int h = ComputeLabelHeight(label);
	if (label->minimumWidth() != w || label->maximumWidth() != w || label->minimumHeight() != h ||
	    label->maximumHeight() != h) {
		label->setFixedSize(w, h);
	}
}

void ApplyFixedIconSize(QLabel *label)
{
	label->ensurePolished();
	const QMargins cm = label->contentsMargins();
	const int hExtra = cm.left() + cm.right() + 2 * label->margin() + 2 * label->frameWidth();
	const int vExtra = cm.top() + cm.bottom() + 2 * label->margin() + 2 * label->frameWidth();
	const int w = 16 + hExtra;
	const int h = 16 + vExtra;
	if (label->minimumWidth() != w || label->maximumWidth() != w || label->minimumHeight() != h ||
	    label->maximumHeight() != h) {
		label->setFixedSize(w, h);
	}
}
#endif
} // namespace

static constexpr int bitrateUpdateSeconds = 2;
static constexpr int congestionUpdateSeconds = 4;
static constexpr float excellentThreshold = 0.0f;
static constexpr float goodThreshold = 0.3333f;
static constexpr float mediocreThreshold = 0.6667f;
static constexpr float badThreshold = 1.0f;

OBSBasicStatusBar::OBSBasicStatusBar(QWidget *parent)
	: QStatusBar(parent),
	  excellentPixmap(QIcon(":/res/images/network-excellent.svg").pixmap(QSize(16, 16))),
	  goodPixmap(QIcon(":/res/images/network-good.svg").pixmap(QSize(16, 16))),
	  mediocrePixmap(QIcon(":/res/images/network-mediocre.svg").pixmap(QSize(16, 16))),
	  badPixmap(QIcon(":/res/images/network-bad.svg").pixmap(QSize(16, 16))),
	  recordingActivePixmap(QIcon(":/res/images/recording-active.svg").pixmap(QSize(16, 16))),
	  recordingPausePixmap(QIcon(":/res/images/recording-pause.svg").pixmap(QSize(16, 16))),
	  streamingActivePixmap(QIcon(":/res/images/streaming-active.svg").pixmap(QSize(16, 16)))
{
	congestionArray.reserve(congestionUpdateSeconds);

	statusWidget = new StatusBarWidget(this);
	cachedDroppedFramesText = QTStr("DroppedFrames").arg("0", "0.0");
	statusWidget->ui->delayInfo->setText("");
	statusWidget->ui->droppedFrames->setText(cachedDroppedFramesText);
	statusWidget->ui->streamTime->setDisabled(true);
	statusWidget->ui->recordTime->setDisabled(true);
	statusWidget->ui->delayFrame->hide();
	statusWidget->ui->issuesFrame->hide();
	statusWidget->ui->kbps->hide();

	addPermanentWidget(statusWidget, 1);
	setMinimumHeight(statusWidget->height());
#ifdef __ANDROID__
	regularMinimumHeight = statusWidget->minimumHeight();
#endif

	UpdateIcons();
	connect(App(), &OBSApp::StyleChanged, this, &OBSBasicStatusBar::UpdateIcons);
	connect(qApp, &QGuiApplication::focusWindowChanged, this, [this](QWindow *) {
		if (visualSyncPending && ShouldUpdateVisuals()) {
			FlushVisualUpdates();
		}
	});
#ifdef __ANDROID__
	connect(qApp, &QGuiApplication::applicationStateChanged, this, &OBSBasicStatusBar::OnApplicationStateChanged);
	UpdateStableLabelSizes();
#endif

	messageTimer = new QTimer(this);
	messageTimer->setSingleShot(true);
	connect(messageTimer, &QTimer::timeout, this, &OBSBasicStatusBar::clearMessage);

	clearMessage();
}

void OBSBasicStatusBar::showEvent(QShowEvent *event)
{
	QStatusBar::showEvent(event);
	if (visualSyncPending && ShouldUpdateVisuals()) {
		FlushVisualUpdates();
	}
}

#ifdef __ANDROID__
void OBSBasicStatusBar::changeEvent(QEvent *event)
{
	QStatusBar::changeEvent(event);
	if (statusWidget && (event->type() == QEvent::StyleChange || event->type() == QEvent::FontChange)) {
		UpdateStableLabelSizes();
	}
}

void OBSBasicStatusBar::OnApplicationStateChanged(Qt::ApplicationState state)
{
	if (state == Qt::ApplicationActive && visualSyncPending && ShouldUpdateVisuals()) {
		FlushVisualUpdates();
	}
}

void OBSBasicStatusBar::UpdateStableLabelSizes()
{
	if (!statusWidget) {
		return;
	}

	ApplyFixedLabelSize(statusWidget->ui->cpuUsage, QStringLiteral("CPU: 100.0%"));
	ApplyFixedLabelSize(statusWidget->ui->fpsCurrent, QStringLiteral("120.00 / 120.00 FPS"));
	ApplyFixedLabelSize(statusWidget->ui->kbps, QStringLiteral("99999 kbps"));
	ApplyFixedLabelSize(statusWidget->ui->streamTime, QStringLiteral("00:00:00"));
	ApplyFixedLabelSize(statusWidget->ui->recordTime, QStringLiteral("00:00:00"));
	ApplyFixedLabelSize(statusWidget->ui->droppedFrames,
			    QTStr("DroppedFrames").arg(QStringLiteral("9999"), QStringLiteral("100.0")));
	ApplyFixedLabelSize(statusWidget->ui->delayInfo,
			    cachedDelayText.isEmpty() ? QStringLiteral("00") : cachedDelayText);

	ApplyFixedIconSize(statusWidget->ui->statusIcon);
	ApplyFixedIconSize(statusWidget->ui->streamIcon);
	ApplyFixedIconSize(statusWidget->ui->recordIcon);
}

void OBSBasicStatusBar::SetAndroidPhoneLayout(bool phone)
{
	const int minimum = phone ? 0 : regularMinimumHeight;
	statusWidget->setMinimumHeight(minimum);
	setMinimumHeight(minimum);
	setStyleSheet(phone ? QStringLiteral("OBSBasicStatusBar { margin-top: 0px; }"
					    "StatusBarWidget > QFrame { padding: 0px 4px; }")
			    : QString());
	setSizeGripEnabled(!phone);
	UpdateStableLabelSizes();
}
#endif

bool OBSBasicStatusBar::ShouldUpdateVisuals() const
{
	if (!isVisible()) {
		return false;
	}

#ifdef __ANDROID__
	const Qt::ApplicationState appState = QGuiApplication::applicationState();
	if (appState == Qt::ApplicationSuspended || appState == Qt::ApplicationHidden) {
		return false;
	}
#endif

	if (QWidget *modal = QApplication::activeModalWidget()) {
		QWidget *hostWindow = window();
		QWidget *modalWin = modal->window();
		if (hostWindow && modalWin && modalWin != hostWindow && modalWin->isVisible()) {
			const QRect modalGeom = modalWin->geometry();
			const QRect hostGeom = hostWindow->geometry();
			const QRect barGlobalGeom(mapToGlobal(QPoint(0, 0)), size());
			if (modalGeom.contains(hostGeom) || modalGeom.contains(barGlobalGeom)) {
				return false;
			}
			const QRect inter = modalGeom.intersected(hostGeom);
			const int64_t hostArea = static_cast<int64_t>(hostGeom.width()) * hostGeom.height();
			const int64_t interArea =
				inter.isEmpty() ? 0 : static_cast<int64_t>(inter.width()) * inter.height();
			if (hostArea > 0 && interArea * 100 >= hostArea * 65) {
				return false;
			}
		}
	}

	return true;
}

void OBSBasicStatusBar::SetLabelText(QLabel *label, const QString &text, bool allowGrow)
{
	if (label->text() == text) {
		return;
	}

#ifdef __ANDROID__
	if (allowGrow) {
		const int neededW = ComputeLabelWidth(label, text);
		const bool fixedHeight = (label->minimumHeight() == label->maximumHeight() && label->height() > 0);
		const bool fixedWidth = (label->minimumWidth() == label->maximumWidth());
		if (!fixedWidth || !fixedHeight || neededW > label->width()) {
			const int targetW = std::max(neededW, label->width());
			const int targetH = fixedHeight ? label->height() : ComputeLabelHeight(label);
			label->setFixedSize(targetW, targetH);
		}
	}
	label->setText(text);
#else
	Q_UNUSED(allowGrow);
	label->setText(text);
#endif
}

void OBSBasicStatusBar::SetStatusIcon(StatusIconState state, bool force)
{
	statusIconState = state;
	if (!ShouldUpdateVisuals() && !force) {
		visualSyncPending = true;
		return;
	}

	if (!force && appliedStatusIconState == state) {
		return;
	}

	switch (state) {
	case StatusIconState::Excellent:
		statusWidget->ui->statusIcon->setPixmap(excellentPixmap);
		break;
	case StatusIconState::Good:
		statusWidget->ui->statusIcon->setPixmap(goodPixmap);
		break;
	case StatusIconState::Mediocre:
		statusWidget->ui->statusIcon->setPixmap(mediocrePixmap);
		break;
	case StatusIconState::Bad:
		statusWidget->ui->statusIcon->setPixmap(badPixmap);
		break;
	case StatusIconState::Disconnected:
		statusWidget->ui->statusIcon->setPixmap(disconnectedPixmap);
		break;
	case StatusIconState::Inactive:
	case StatusIconState::Unknown:
	default:
		statusWidget->ui->statusIcon->setPixmap(inactivePixmap);
		break;
	}
	appliedStatusIconState = state;
}

void OBSBasicStatusBar::SetStreamIcon(StreamIconState state, bool force)
{
	streamIconState = state;
	if (!ShouldUpdateVisuals() && !force) {
		visualSyncPending = true;
		return;
	}

	if (!force && appliedStreamIconState == state) {
		return;
	}

	switch (state) {
	case StreamIconState::Active:
		statusWidget->ui->streamIcon->setPixmap(streamingActivePixmap);
		break;
	case StreamIconState::Inactive:
	case StreamIconState::Unknown:
	default:
		statusWidget->ui->streamIcon->setPixmap(streamingInactivePixmap);
		break;
	}
	appliedStreamIconState = state;
}

void OBSBasicStatusBar::SetRecordIcon(RecordIconState state, bool force)
{
	recordIconState = state;
	if (!ShouldUpdateVisuals() && !force) {
		visualSyncPending = true;
		return;
	}

	if (!force && appliedRecordIconState == state) {
		return;
	}

	switch (state) {
	case RecordIconState::Active:
		statusWidget->ui->recordIcon->setPixmap(recordingActivePixmap);
		break;
	case RecordIconState::PauseActive:
		statusWidget->ui->recordIcon->setPixmap(recordingPausePixmap);
		break;
	case RecordIconState::PauseInactive:
		statusWidget->ui->recordIcon->setPixmap(recordingPauseInactivePixmap);
		break;
	case RecordIconState::Inactive:
	case RecordIconState::Unknown:
	default:
		statusWidget->ui->recordIcon->setPixmap(recordingInactivePixmap);
		break;
	}
	appliedRecordIconState = state;
}

void OBSBasicStatusBar::ApplyIcons(bool force)
{
	if (statusIconState != StatusIconState::Unknown) {
		SetStatusIcon(statusIconState, force);
	}
	if (streamIconState != StreamIconState::Unknown) {
		SetStreamIcon(streamIconState, force);
	}
	if (recordIconState != RecordIconState::Unknown) {
		SetRecordIcon(recordIconState, force);
	}
}

void OBSBasicStatusBar::FlushVisualUpdates()
{
	visualSyncPending = false;

	SetLabelText(statusWidget->ui->message, cachedMessage, false);
	ApplyIcons();
	UpdateCPUUsage();

	if (streamOutput) {
		UpdateStreamTimeLabel();
		if (!statusWidget->ui->streamTime->isEnabled()) {
			statusWidget->ui->streamTime->setDisabled(false);
		}
		SetLabelText(statusWidget->ui->kbps, cachedKbpsText);
		if (!statusWidget->ui->kbps->isVisible()) {
			statusWidget->ui->kbps->show();
		}
		SetLabelText(statusWidget->ui->droppedFrames, cachedDroppedFramesText);
		if (!statusWidget->ui->issuesFrame->isVisible()) {
			statusWidget->ui->issuesFrame->show();
		}
		if (delaySecTotal) {
			if (!statusWidget->ui->delayFrame->isVisible()) {
				statusWidget->ui->delayFrame->show();
			}
			SetLabelText(statusWidget->ui->delayInfo, cachedDelayText);
		}
	}

	if (recordOutput) {
		UpdateRecordTimeLabel();
		if (!statusWidget->ui->recordTime->isEnabled()) {
			statusWidget->ui->recordTime->setDisabled(false);
		}
	}
}

void OBSBasicStatusBar::Activate()
{
	if (!active) {
		refreshTimer = new QTimer(this);
		connect(refreshTimer, &QTimer::timeout, this, &OBSBasicStatusBar::UpdateStatusBar);

		int skipped = video_output_get_skipped_frames(obs_get_video());
		int total = video_output_get_total_frames(obs_get_video());

		totalStreamSeconds = 0;
		totalRecordSeconds = 0;
		lastSkippedFrameCount = 0;
		startSkippedFrameCount = skipped;
		startTotalFrameCount = total;

		refreshTimer->start(1000);
		active = true;

		if (streamOutput) {
			SetStatusIcon(StatusIconState::Inactive);
		}
	}

	if (streamOutput) {
		SetStreamIcon(StreamIconState::Active);
		statusWidget->ui->streamTime->setDisabled(false);
		statusWidget->ui->issuesFrame->show();
		statusWidget->ui->kbps->show();
		firstCongestionUpdate = true;
	}

	if (recordOutput) {
		SetRecordIcon(RecordIconState::Active);
		statusWidget->ui->recordTime->setDisabled(false);
	}
}

void OBSBasicStatusBar::Deactivate()
{
	OBSBasic *main = qobject_cast<OBSBasic *>(parent());
	if (!main) {
		return;
	}

	if (!streamOutput) {
		SetLabelText(statusWidget->ui->streamTime, QStringLiteral("00:00:00"));
		statusWidget->ui->streamTime->setDisabled(true);
		SetStreamIcon(StreamIconState::Inactive);
		SetStatusIcon(StatusIconState::Inactive);
		statusWidget->ui->delayFrame->hide();
		statusWidget->ui->issuesFrame->hide();
		statusWidget->ui->kbps->hide();
		totalStreamSeconds = 0;
		congestionArray.clear();
		disconnected = false;
		firstCongestionUpdate = false;
	}

	if (!recordOutput) {
		SetLabelText(statusWidget->ui->recordTime, QStringLiteral("00:00:00"));
#ifdef __ANDROID__
		ApplyFixedLabelSize(statusWidget->ui->recordTime, QStringLiteral("00:00:00"));
#endif
		statusWidget->ui->recordTime->setDisabled(true);
		SetRecordIcon(RecordIconState::Inactive);
		totalRecordSeconds = 0;
	}

	if (main->outputHandler && !main->outputHandler->Active()) {
		delete refreshTimer;

		cachedDelayText.clear();
		cachedDroppedFramesText = QTStr("DroppedFrames").arg("0", "0.0");
		cachedKbpsText = QStringLiteral("0 kbps");
		SetLabelText(statusWidget->ui->delayInfo, cachedDelayText);
		SetLabelText(statusWidget->ui->droppedFrames, cachedDroppedFramesText);
		SetLabelText(statusWidget->ui->kbps, cachedKbpsText);

		delaySecTotal = 0;
		delaySecStarting = 0;
		delaySecStopping = 0;
		reconnectTimeout = 0;
		active = false;
		overloadedNotify = true;

		SetStatusIcon(StatusIconState::Inactive);
	}
}

void OBSBasicStatusBar::UpdateDelayMsg()
{
	QString msg;

	if (delaySecTotal) {
		if (delaySecStarting && !delaySecStopping) {
			msg = QTStr("Basic.StatusBar.DelayStartingIn");
			msg = msg.arg(QString::number(delaySecStarting));

		} else if (!delaySecStarting && delaySecStopping) {
			msg = QTStr("Basic.StatusBar.DelayStoppingIn");
			msg = msg.arg(QString::number(delaySecStopping));

		} else if (delaySecStarting && delaySecStopping) {
			msg = QTStr("Basic.StatusBar.DelayStartingStoppingIn");
			msg = msg.arg(QString::number(delaySecStopping), QString::number(delaySecStarting));
		} else {
			msg = QTStr("Basic.StatusBar.Delay");
			msg = msg.arg(QString::number(delaySecTotal));
		}

		cachedDelayText = msg;

		if (!ShouldUpdateVisuals()) {
			visualSyncPending = true;
			return;
		}

		if (!statusWidget->ui->delayFrame->isVisible()) {
			statusWidget->ui->delayFrame->show();
		}

		SetLabelText(statusWidget->ui->delayInfo, msg);
	}
}

void OBSBasicStatusBar::UpdateBandwidth()
{
	if (!streamOutput) {
		return;
	}

	if (++seconds < bitrateUpdateSeconds) {
		return;
	}

	OBSOutput output = OBSGetStrongRef(streamOutput);
	if (!output) {
		return;
	}

	uint64_t bytesSent = obs_output_get_total_bytes(output);
	uint64_t bytesSentTime = os_gettime_ns();

	if (bytesSent < lastBytesSent) {
		bytesSent = 0;
	}
	if (bytesSent == 0) {
		lastBytesSent = 0;
	}

	uint64_t bitsBetween = (bytesSent - lastBytesSent) * 8;

	double timePassed = double(bytesSentTime - lastBytesSentTime) / 1000000000.0;

	double kbitsPerSec = double(bitsBetween) / timePassed / 1000.0;

	lastBytesSent = bytesSent;
	lastBytesSentTime = bytesSentTime;
	seconds = 0;

	cachedKbpsText = QString::number(kbitsPerSec, 'f', 0) + QStringLiteral(" kbps");

	if (!ShouldUpdateVisuals()) {
		visualSyncPending = true;
		return;
	}

	SetLabelText(statusWidget->ui->kbps, cachedKbpsText);
#ifndef __ANDROID__
	const int w = statusWidget->ui->kbps->width();
	if (w > statusWidget->ui->kbps->minimumWidth())
		statusWidget->ui->kbps->setMinimumWidth(w);
#endif

	if (!statusWidget->ui->kbps->isVisible()) {
		statusWidget->ui->kbps->show();
	}
}

void OBSBasicStatusBar::UpdateCPUUsage()
{
	if (!ShouldUpdateVisuals()) {
		visualSyncPending = true;
		return;
	}

	OBSBasic *main = qobject_cast<OBSBasic *>(parent());
	if (!main) {
		return;
	}

	QString text;
	text += QStringLiteral("CPU: ") + QString::number(main->GetCPUUsage(), 'f', 1) + QStringLiteral("%");

	SetLabelText(statusWidget->ui->cpuUsage, text);
#ifndef __ANDROID__
	const int w = statusWidget->ui->cpuUsage->width();
	if (w > statusWidget->ui->cpuUsage->minimumWidth())
		statusWidget->ui->cpuUsage->setMinimumWidth(w);
#endif

	UpdateCurrentFPS();
}

void OBSBasicStatusBar::UpdateCurrentFPS()
{
	struct obs_video_info ovi;
	obs_get_video_info(&ovi);
	float targetFPS = (float)ovi.fps_num / (float)ovi.fps_den;

	QString text = QString::asprintf("%.2f / %.2f FPS", obs_get_active_fps(), targetFPS);

	SetLabelText(statusWidget->ui->fpsCurrent, text);
#ifndef __ANDROID__
	const int w = statusWidget->ui->fpsCurrent->width();
	if (w > statusWidget->ui->fpsCurrent->minimumWidth())
		statusWidget->ui->fpsCurrent->setMinimumWidth(w);
#endif
}

void OBSBasicStatusBar::UpdateStreamTimeLabel()
{
	int seconds = totalStreamSeconds % 60;
	int totalMinutes = totalStreamSeconds / 60;
	int minutes = totalMinutes % 60;
	int hours = totalMinutes / 60;

	QString text = QString::asprintf("%02d:%02d:%02d", hours, minutes, seconds);
	SetLabelText(statusWidget->ui->streamTime, text);
}

void OBSBasicStatusBar::UpdateStreamTime()
{
	totalStreamSeconds++;

	if (reconnectTimeout > 0) {
		QString msg = QTStr("Basic.StatusBar.Reconnecting")
				      .arg(QString::number(retries), QString::number(reconnectTimeout));
		showMessage(msg);
		disconnected = true;
		statusIconState = StatusIconState::Disconnected;
		congestionArray.clear();
		reconnectTimeout--;

	} else if (retries > 0) {
		QString msg = QTStr("Basic.StatusBar.AttemptingReconnect");
		showMessage(msg.arg(QString::number(retries)));
	}

	if (delaySecStopping > 0 || delaySecStarting > 0) {
		if (delaySecStopping > 0) {
			--delaySecStopping;
		}
		if (delaySecStarting > 0) {
			--delaySecStarting;
		}
		UpdateDelayMsg();
	}

	if (!ShouldUpdateVisuals()) {
		visualSyncPending = true;
		return;
	}

	UpdateStreamTimeLabel();
	if (streamOutput && !statusWidget->ui->streamTime->isEnabled()) {
		statusWidget->ui->streamTime->setDisabled(false);
	}
	ApplyIcons();
}

extern volatile bool recording_paused;

void OBSBasicStatusBar::UpdateRecordTime()
{
	bool paused = os_atomic_load_bool(&recording_paused);

	if (!paused) {
		totalRecordSeconds++;
	} else {
		recordIconState = streamPauseIconToggle ? RecordIconState::PauseInactive : RecordIconState::PauseActive;
		streamPauseIconToggle = !streamPauseIconToggle;
	}

	if (!ShouldUpdateVisuals()) {
		visualSyncPending = true;
		return;
	}

	if (!paused) {
		if (recordOutput && !statusWidget->ui->recordTime->isEnabled()) {
			statusWidget->ui->recordTime->setDisabled(false);
		}
	} else {
		ApplyIcons();
	}

	UpdateRecordTimeLabel();
}

void OBSBasicStatusBar::UpdateRecordTimeLabel()
{
	int seconds = totalRecordSeconds % 60;
	int totalMinutes = totalRecordSeconds / 60;
	int minutes = totalMinutes % 60;
	int hours = totalMinutes / 60;

	QString text = QString::asprintf("%02d:%02d:%02d", hours, minutes, seconds);
	if (os_atomic_load_bool(&recording_paused)) {
		text += QStringLiteral(" (PAUSED)");
	}

	if (!ShouldUpdateVisuals()) {
		visualSyncPending = true;
		return;
	}

	SetLabelText(statusWidget->ui->recordTime, text);
}

void OBSBasicStatusBar::UpdateDroppedFrames()
{
	if (!streamOutput) {
		return;
	}

	OBSOutput output = OBSGetStrongRef(streamOutput);
	if (!output) {
		return;
	}

	int totalDropped = obs_output_get_frames_dropped(output);
	int totalFrames = obs_output_get_total_frames(output);
	double percent = (double)totalDropped / (double)totalFrames * 100.0;

	if (!totalFrames) {
		return;
	}

	QString text = QTStr("DroppedFrames");
	text = text.arg(QString::number(totalDropped), QString::number(percent, 'f', 1));
	cachedDroppedFramesText = text;

	const bool canUpdateVisuals = ShouldUpdateVisuals();
	if (canUpdateVisuals) {
		SetLabelText(statusWidget->ui->droppedFrames, cachedDroppedFramesText);

		if (!statusWidget->ui->issuesFrame->isVisible()) {
			statusWidget->ui->issuesFrame->show();
		}
	} else {
		visualSyncPending = true;
	}

	/* ----------------------------------- *
	 * calculate congestion color          */

	float congestion = obs_output_get_congestion(output);
	float avgCongestion = (congestion + lastCongestion) * 0.5f;
	if (avgCongestion < congestion) {
		avgCongestion = congestion;
	}
	if (avgCongestion > 1.0f) {
		avgCongestion = 1.0f;
	}

	lastCongestion = congestion;

	if (disconnected) {
		return;
	}

	bool update = firstCongestionUpdate;
	float congestionOverTime = avgCongestion;

	if (congestionArray.size() >= congestionUpdateSeconds) {
		congestionOverTime = accumulate(congestionArray.begin(), congestionArray.end(), 0.0f) /
				     (float)congestionArray.size();
		congestionArray.clear();
		update = true;
	} else {
		congestionArray.emplace_back(avgCongestion);
	}

	if (update) {
		if (congestionOverTime <= excellentThreshold + EPSILON) {
			SetStatusIcon(StatusIconState::Excellent);
		} else if (congestionOverTime <= goodThreshold) {
			SetStatusIcon(StatusIconState::Good);
		} else if (congestionOverTime <= mediocreThreshold) {
			SetStatusIcon(StatusIconState::Mediocre);
		} else if (congestionOverTime <= badThreshold) {
			SetStatusIcon(StatusIconState::Bad);
		}

		firstCongestionUpdate = false;
	}
}

void OBSBasicStatusBar::OBSOutputReconnect(void *data, calldata_t *params)
{
	OBSBasicStatusBar *statusBar = static_cast<OBSBasicStatusBar *>(data);

	int seconds = (int)calldata_int(params, "timeout_sec");
	QMetaObject::invokeMethod(statusBar, &OBSBasicStatusBar::Reconnect, seconds);
}

void OBSBasicStatusBar::OBSOutputReconnectSuccess(void *data, calldata_t *)
{
	OBSBasicStatusBar *statusBar = static_cast<OBSBasicStatusBar *>(data);

	QMetaObject::invokeMethod(statusBar, &OBSBasicStatusBar::ReconnectSuccess);
}

void OBSBasicStatusBar::Reconnect(int seconds)
{
	OBSBasic *main = qobject_cast<OBSBasic *>(parent());

	if (!retries) {
		main->SysTrayNotify(QTStr("Basic.SystemTray.Message.Reconnecting"), QSystemTrayIcon::Warning);
	}

	reconnectTimeout = seconds;

	if (streamOutput) {
		OBSOutput output = OBSGetStrongRef(streamOutput);
		if (!output) {
			return;
		}

		delaySecTotal = obs_output_get_active_delay(output);
		UpdateDelayMsg();

		retries++;
	}
}

void OBSBasicStatusBar::ReconnectClear()
{
	retries = 0;
	reconnectTimeout = 0;
	seconds = -1;
	lastBytesSent = 0;
	lastBytesSentTime = os_gettime_ns();
	delaySecTotal = 0;
	UpdateDelayMsg();
}

void OBSBasicStatusBar::ReconnectSuccess()
{
	OBSBasic *main = qobject_cast<OBSBasic *>(parent());

	QString msg = QTStr("Basic.StatusBar.ReconnectSuccessful");
	showMessage(msg, 4000);
	main->SysTrayNotify(msg, QSystemTrayIcon::Information);
	ReconnectClear();

	if (streamOutput) {
		OBSOutput output = OBSGetStrongRef(streamOutput);
		if (!output) {
			return;
		}

		delaySecTotal = obs_output_get_active_delay(output);
		UpdateDelayMsg();
		disconnected = false;
		firstCongestionUpdate = true;
	}
}

void OBSBasicStatusBar::UpdateStatusBar()
{
	OBSBasic *main = qobject_cast<OBSBasic *>(parent());

	UpdateBandwidth();

	if (streamOutput) {
		UpdateStreamTime();
	}

	if (recordOutput) {
		UpdateRecordTime();
	}

	UpdateDroppedFrames();

	int skipped = video_output_get_skipped_frames(obs_get_video());
	int total = video_output_get_total_frames(obs_get_video());

	skipped -= startSkippedFrameCount;
	total -= startTotalFrameCount;

	int diff = skipped - lastSkippedFrameCount;
	double percentage = double(skipped) / double(total) * 100.0;

	if (diff > 10 && percentage >= 0.1f) {
		showMessage(QTStr("HighResourceUsage"), 4000);
		if (!main->isVisible() && overloadedNotify) {
			main->SysTrayNotify(QTStr("HighResourceUsage"), QSystemTrayIcon::Warning);
			overloadedNotify = false;
		}
	}

	lastSkippedFrameCount = skipped;
}

void OBSBasicStatusBar::StreamDelayStarting(int sec)
{
	OBSBasic *main = qobject_cast<OBSBasic *>(parent());
	if (!main || !main->outputHandler) {
		return;
	}

	OBSOutputAutoRelease output = obs_frontend_get_streaming_output();
	streamOutput = OBSGetWeakRef(output);

	delaySecTotal = delaySecStarting = sec;
	UpdateDelayMsg();
	Activate();
}

void OBSBasicStatusBar::StreamDelayStopping(int sec)
{
	delaySecTotal = delaySecStopping = sec;
	UpdateDelayMsg();
}

void OBSBasicStatusBar::StreamStarted(obs_output_t *output)
{
	streamOutput = OBSGetWeakRef(output);

	streamSigs.emplace_back(obs_output_get_signal_handler(output), "reconnect", OBSOutputReconnect, this);
	streamSigs.emplace_back(obs_output_get_signal_handler(output), "reconnect_success", OBSOutputReconnectSuccess,
				this);

	retries = 0;
	lastBytesSent = 0;
	lastBytesSentTime = os_gettime_ns();
	Activate();
}

void OBSBasicStatusBar::StreamStopped()
{
	if (streamOutput) {
		streamSigs.clear();

		ReconnectClear();
		streamOutput = nullptr;
		clearMessage();
		Deactivate();
	}
}

void OBSBasicStatusBar::RecordingStarted(obs_output_t *output)
{
	recordOutput = OBSGetWeakRef(output);
	Activate();
}

void OBSBasicStatusBar::RecordingStopped()
{
	recordOutput = nullptr;
	Deactivate();
}

void OBSBasicStatusBar::RecordingPaused()
{
	if (recordOutput) {
		SetRecordIcon(RecordIconState::PauseActive);
		streamPauseIconToggle = true;
	}

	UpdateRecordTimeLabel();
}

void OBSBasicStatusBar::RecordingUnpaused()
{
	if (recordOutput) {
		SetRecordIcon(RecordIconState::Active);
	}

	UpdateRecordTimeLabel();
#ifdef __ANDROID__
	if (ShouldUpdateVisuals()) {
		ApplyFixedLabelSize(statusWidget->ui->recordTime, QStringLiteral("00:00:00"));
	}
#endif
}

static QPixmap GetPixmap(const QString &filename)
{
	QString path = obs_frontend_is_theme_dark() ? "theme:Dark/" : ":/res/images/";
	return QIcon(path + filename).pixmap(QSize(16, 16));
}

void OBSBasicStatusBar::UpdateIcons()
{
	disconnectedPixmap = GetPixmap("network-disconnected.svg");
	inactivePixmap = GetPixmap("network-inactive.svg");

	streamingInactivePixmap = GetPixmap("streaming-inactive.svg");

	recordingInactivePixmap = GetPixmap("recording-inactive.svg");
	recordingPauseInactivePixmap = GetPixmap("recording-pause-inactive.svg");

	bool streaming = obs_frontend_streaming_active();

	if (!streaming) {
		SetStreamIcon(StreamIconState::Inactive, true);
		SetStatusIcon(StatusIconState::Inactive, true);
	} else {
		if (disconnected) {
			SetStatusIcon(StatusIconState::Disconnected, true);
		}
	}

	bool recording = obs_frontend_recording_active();

	if (!recording) {
		SetRecordIcon(RecordIconState::Inactive, true);
	} else if (recordIconState == RecordIconState::PauseInactive) {
		SetRecordIcon(RecordIconState::PauseInactive, true);
	}

#ifdef __ANDROID__
	UpdateStableLabelSizes();
#endif
}

void OBSBasicStatusBar::showMessage(const QString &message, int timeout)
{
	messageTimer->stop();
	cachedMessage = message;

	if (ShouldUpdateVisuals()) {
		SetLabelText(statusWidget->ui->message, cachedMessage, false);
	} else {
		visualSyncPending = true;
	}

	if (timeout) {
		messageTimer->start(timeout);
	}
}

void OBSBasicStatusBar::clearMessage()
{
	cachedMessage.clear();
	if (ShouldUpdateVisuals()) {
		SetLabelText(statusWidget->ui->message, cachedMessage, false);
	} else {
		visualSyncPending = true;
	}
}
