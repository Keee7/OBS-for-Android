/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef __ANDROID__
#include <QJniObject>
#include <QList>
#include <QSize>
#include <QString>
#include <QtGlobal>

#include <functional>

class QMouseEvent;
class QObject;
class QPoint;
class QWidget;
class QWindow;

struct ObsAndroidExternalDisplay {
	int displayId = -1;
	QString name;
	int width = 0;
	int height = 0;
};

QList<ObsAndroidExternalDisplay> obsAndroidExternalDisplays();

enum class OBSAndroidDisplayRole : int {
	MainEmbedded = 0,
	FloatingWindow = 1,
	DialogEmbedded = 2,
};

// Hosts one OBS display inside the native view of its Qt widget, or on an external Presentation display.
class OBSAndroidDisplay {
public:
	OBSAndroidDisplay(QObject *context, std::function<void()> changed);
	~OBSAndroidDisplay();

	bool attach(QWindow *window, OBSAndroidDisplayRole role);
	bool attachExternalDisplay(int displayId, std::function<void()> onDismissed);
	void *acquireWindow() const;
	void setResizeLock(bool locked);
	QSize surfaceSize() const { return externalSize; }
	bool isExternalDisplay() const { return externalMode; }
	void surfaceChanged(const QJniObject &surface, int generation, QSize size = {});
	void dismissed();

private:
	qint64 id;
	std::function<void()> changed;
	std::function<void()> dismissedCallback;
	QJniObject host;
	QJniObject parent;
	QJniObject surface;
	QSize externalSize;
	bool externalMode = false;
};

void obsAndroidAttachRawTouchTracker(const QWidget *w);
QPoint obsAndroidTrueGlobalPos(const QWidget *w, const QMouseEvent *event);
void obsAndroidEnsureFloatingAboveMain(QWidget *mainWindow, QWidget *floatingWindow,
				       std::function<void()> onDeferred = {});
std::function<void()> obsAndroidCreateFloatingZOrderSync(QObject *owner, std::function<void()> reconcile);
QList<int> obsAndroidSupportedRefreshRates();
void obsAndroidSetPreferredRefreshRate(int targetHz);
void obsAndroidAttachRefreshRateReprobe(QObject *owner);
void obsAndroidDisplayLog(const char *fmt, ...);
#endif
