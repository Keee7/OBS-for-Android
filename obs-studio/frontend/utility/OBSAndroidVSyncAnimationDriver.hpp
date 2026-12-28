/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef __ANDROID__
#include <QAnimationDriver>
#include <QJniObject>
#include <QtGlobal>

#include <atomic>

class QApplication;

// Drives Qt's QUnifiedTimer (QScroller & QAbstractAnimation) on-demand from Android's UI
// Choreographer VSync so touch scrolling and UI animations match 60-165Hz / LTPO displays
// with zero callbacks when idle or backgrounded.
class OBSAndroidVSyncAnimationDriver final : public QAnimationDriver {
	Q_OBJECT

public:
	static OBSAndroidVSyncAnimationDriver *installForApplication(QApplication *app);
	~OBSAndroidVSyncAnimationDriver() override;

	qint64 elapsed() const override;
	void notifyVsyncFromUiThread(qint64 frameTimeNanos);

private:
	explicit OBSAndroidVSyncAnimationDriver(QObject *parent = nullptr);

	bool initialize();
	void onVsyncTick();
	void onDriverStarted();
	void onDriverStopped();
	void onApplicationStateChanged(Qt::ApplicationState state);
	void flushQtStats(const char *reason);
	void callJavaMethod(const char *name);

	qint64 token = 0;
	QJniObject javaDriver;
	bool installed = false;
	bool backgroundPaused = false;
	bool hasVsyncTick = false;
	qint64 startClockNs = 0;
	qint64 lastElapsedMs = 0;
	qint64 qtSessionTicks = 0;
	qint64 qtSessionStartNs = 0;
	qint64 qtLastTickNs = 0;
	qint64 qtMinDeltaNs = 0;
	qint64 qtMaxDeltaNs = 0;
	std::atomic<bool> tickPending{false};
	std::atomic<qint64> latestFrameTimeNs{0};
	std::atomic<qint64> coalescedTicks{0};
};
#endif
