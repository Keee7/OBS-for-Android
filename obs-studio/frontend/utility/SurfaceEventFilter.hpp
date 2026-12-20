#pragma once

#include <widgets/OBSQTDisplay.hpp>

#include <QObject>
#include <QPlatformSurfaceEvent>
#ifdef __ANDROID__
#include <QWindow>
#endif

class SurfaceEventFilter : public QObject {
	Q_OBJECT

	OBSQTDisplay *display;

public:
	SurfaceEventFilter(OBSQTDisplay *src) : QObject(src), display(src) {}

protected:
	bool eventFilter(QObject *obj, QEvent *event) override
	{
		bool result = QObject::eventFilter(obj, event);
		QPlatformSurfaceEvent *surfaceEvent;

		switch (event->type()) {
#ifdef __ANDROID__
		case QEvent::Expose: {
			// On Android, SurfaceView.surfaceCreated() can deliver a new Surface
			// before Qt marks the QWindow exposed (e.g. after screen-off resume or
			// cold start). Retry display creation once the QWindow becomes exposed.
			auto *win = qobject_cast<QWindow *>(obj);
			if (win && win->isExposed() && !display->GetDisplay())
				display->CreateDisplay();
			break;
		}
#endif
		case QEvent::PlatformSurface:
			surfaceEvent = static_cast<QPlatformSurfaceEvent *>(event);

			switch (surfaceEvent->surfaceEventType()) {
			case QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed:
#ifndef __ANDROID__
				display->DestroyDisplay();
#endif
				// Android display lifetime follows its TextureView's callbacks.
				break;
			default:
				break;
			}
			break;
		default:
			break;
		}

		return result;
	}
};
