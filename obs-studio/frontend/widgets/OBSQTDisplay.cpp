#include "OBSQTDisplay.hpp"

#include <utility/display-helpers.hpp>
#include <utility/SurfaceEventFilter.hpp>

#if !defined(_WIN32) && !defined(__APPLE__)
#include <obs-nix-platform.h>
#endif

#include <QWindow>
#ifdef ENABLE_WAYLAND
#include <QApplication>
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#endif

#ifdef __ANDROID__
#include "OBSAndroidDisplay.hpp"
#include <android/native_window.h>
#endif

#include "moc_OBSQTDisplay.cpp"

static inline long long color_to_int(const QColor &color)
{
	auto shift = [&](unsigned val, int shift) {
		return ((val & 0xff) << shift);
	};

	return shift(color.red(), 0) | shift(color.green(), 8) | shift(color.blue(), 16) | shift(color.alpha(), 24);
}

static inline QColor rgba_to_color(uint32_t rgba)
{
	return QColor::fromRgb(rgba & 0xFF, (rgba >> 8) & 0xFF, (rgba >> 16) & 0xFF, (rgba >> 24) & 0xFF);
}

#ifndef __ANDROID__
static bool QTToGSWindow(QWindow *window, gs_window &gswindow)
{
	bool success = true;

#ifdef _WIN32
	gswindow.hwnd = (HWND)window->winId();
#elif __APPLE__
	gswindow.view = (id)window->winId();
#else
	switch (obs_get_nix_platform()) {
	case OBS_NIX_PLATFORM_X11_EGL:
		gswindow.id = window->winId();
		gswindow.display = obs_get_nix_platform_display();
		break;
#ifdef ENABLE_WAYLAND
	case OBS_NIX_PLATFORM_WAYLAND: {
		gswindow.display = (void *)window->winId();
		success = gswindow.display != nullptr;
		break;
	}
#endif
	default:
		success = false;
		break;
	}
#endif
	return success;
}
#endif // !__ANDROID__ (QTToGSWindow)

OBSQTDisplay::OBSQTDisplay(QWidget *parent, Qt::WindowFlags flags) : QWidget(parent, flags)
{
	setAttribute(Qt::WA_PaintOnScreen);
	setAttribute(Qt::WA_StaticContents);
	setAttribute(Qt::WA_NoSystemBackground);
	setAttribute(Qt::WA_OpaquePaintEvent);
	setAttribute(Qt::WA_DontCreateNativeAncestors);
	setAttribute(Qt::WA_NativeWindow);

	auto windowVisible = [this](bool visible) {
#ifdef __ANDROID__
		if (androidExternalDisplayId >= 0)
			return;
#endif
		if (!visible) {
#ifdef __ANDROID__
			if (display && obs_display_enabled(display)) {
				obs_display_set_enabled(display, false);
				androidPausedByWindowHide = true;
			}
#elif !defined(_WIN32) && !defined(__APPLE__)
			releaseDisplay();
#endif
			return;
		}

		if (!display) {
			CreateDisplay();
		} else {
#ifdef __ANDROID__
			if (androidPausedByWindowHide) {
				obs_display_set_enabled(display, true);
				androidPausedByWindowHide = false;
			}
#endif
			QSize size = GetPixelSize(this);
			obs_display_resize(display, size.width(), size.height());
		}
	};

	auto screenChanged = [this](QScreen *) {
#ifdef __ANDROID__
		if (androidExternalDisplayId >= 0)
			return;
#endif
		CreateDisplay();

		if (display) {
			QSize size = GetPixelSize(this);
			obs_display_resize(display, size.width(), size.height());
		}
	};

	connect(windowHandle(), &QWindow::visibleChanged, this, windowVisible);
	connect(windowHandle(), &QWindow::screenChanged, this, screenChanged);

	windowHandle()->installEventFilter(new SurfaceEventFilter(this));
#ifdef __ANDROID__
	RefreshAndroidAncestorFilters();
#endif
}

OBSQTDisplay::~OBSQTDisplay()
{
	DestroyDisplay();
}

void OBSQTDisplay::DestroyDisplay()
{
	destroying = true;
	releaseDisplay();
}

void OBSQTDisplay::releaseDisplay()
{
	display = nullptr;
#ifdef __ANDROID__
	androidResizeLocked = false;
	androidDisplay.reset();
#endif
}

QColor OBSQTDisplay::GetDisplayBackgroundColor() const
{
	return rgba_to_color(backgroundColor);
}

void OBSQTDisplay::SetDisplayBackgroundColor(const QColor &color)
{
	uint32_t newBackgroundColor = (uint32_t)color_to_int(color);

	if (newBackgroundColor != backgroundColor) {
		backgroundColor = newBackgroundColor;
		UpdateDisplayBackgroundColor();
	}
}

void OBSQTDisplay::UpdateDisplayBackgroundColor()
{
	obs_display_set_background_color(display, backgroundColor);
}

#ifdef __ANDROID__
void OBSQTDisplay::SetAndroidExternalDisplay(int displayId, QSize fallbackSize, std::function<void()> onDismissed)
{
	if (androidExternalDisplayId == displayId && androidDisplay)
		return;
	releaseDisplay();
	androidExternalDisplayId = displayId;
	androidExternalFallbackSize = fallbackSize;
	androidExternalDismissed = std::move(onDismissed);
	if (displayId >= 0)
		CreateDisplay();
}

void OBSQTDisplay::SetAndroidResizeLocked(bool locked)
{
	if (androidExternalDisplayId >= 0 || androidResizeLocked == locked)
		return;
	androidResizeLocked = locked;
	if (androidDisplay)
		androidDisplay->setResizeLock(locked);
	if (!locked && !destroying && isVisible() && display) {
		const QSize size = GetPixelSize(this);
		if (!size.isEmpty())
			obs_display_resize(display, size.width(), size.height());
	}
}
#endif

void OBSQTDisplay::CreateDisplay()
{
	if (display) {
		return;
	}

	QWindow *window = windowHandle();
#ifdef __ANDROID__
	if (destroying || androidDeferDisplayCreate) {
		return;
	}
	// On Android, OBS renders into ObsDisplayHost's own SurfaceView/TextureView
	// Surface rather than Qt's QWindow backing surface. After screen-off/resume
	// or upgrade cold start, Qt 6.12 can leave a child native QWindow's
	// isExposed() false even after SurfaceView.surfaceCreated() has delivered a
	// valid ANativeWindow. Gate on widget visibility + live Surface instead.
	if (androidExternalDisplayId < 0 && (!window || !isVisible())) {
		return;
	}
#else
	if (destroying || !window || !window->isExposed()) {
		return;
	}
#endif

#ifdef __ANDROID__
	if (!androidDisplay) {
		androidDisplay = std::make_unique<OBSAndroidDisplay>(this, [this] {
			display = nullptr;
			CreateDisplay();
		});
	}
	if (androidExternalDisplayId >= 0) {
		if (!androidDisplay->attachExternalDisplay(androidExternalDisplayId, androidExternalDismissed))
			return;
	} else {
		// Role selects the Android host backend: main-window previews use a behind-window
		// SurfaceView, floating windows use a mediaOverlay SurfaceView, and dialog-embedded
		// previews always use TextureView so they compose above every SurfaceView layer.
		const OBSAndroidDisplayRole role =
			isWindow() ? OBSAndroidDisplayRole::FloatingWindow
				   : (this->window() && this->window()->inherits("QMainWindow")
					      ? OBSAndroidDisplayRole::MainEmbedded
					      : OBSAndroidDisplayRole::DialogEmbedded);
		if (!androidDisplay->attach(window, role))
			return;
	}

	auto *nativeWindow = static_cast<ANativeWindow *>(androidDisplay->acquireWindow());
	if (!nativeWindow)
		return; // TextureView signals availability asynchronously.

	QSize size = androidExternalDisplayId >= 0 ? androidDisplay->surfaceSize() : GetPixelSize(this);
	if (size.isEmpty() && androidExternalDisplayId >= 0)
		size = androidExternalFallbackSize;
	if (size.isEmpty()) {
		ANativeWindow_release(nativeWindow);
		return;
	}

	gs_init_data info = {};
	info.cx = size.width();
	info.cy = size.height();
	info.format = GS_BGRA;
	info.zsformat = GS_ZS_NONE;
	info.window.surface = nativeWindow;
	display = obs_display_create(&info, backgroundColor);
	androidPausedByWindowHide = false;
	ANativeWindow_release(nativeWindow);
	if (!display)
		return;

	obsAndroidDisplayLog("Display created: %s %dx%d%s", qUtf8Printable(objectName()), size.width(), size.height(),
			     androidExternalDisplayId >= 0 ? " (external presentation)" : "");
#else
	QSize size = GetPixelSize(this);

	gs_init_data info = {};
	info.cx = size.width();
	info.cy = size.height();
	info.format = GS_BGRA;
	info.zsformat = GS_ZS_NONE;

	if (!QTToGSWindow(window, info.window)) {
		return;
	}

	display = obs_display_create(&info, backgroundColor);
#endif

	emit DisplayCreated(this);
}

void OBSQTDisplay::paintEvent(QPaintEvent *event)
{
	CreateDisplay();

	QWidget::paintEvent(event);
}

void OBSQTDisplay::moveEvent(QMoveEvent *event)
{
	QWidget::moveEvent(event);

#ifdef __ANDROID__
	SyncAndroidWindowGeometry();
#endif
	OnMove();
}

bool OBSQTDisplay::nativeEvent(const QByteArray &, void *message, qintptr *)
{
#ifdef _WIN32
	const MSG &msg = *static_cast<MSG *>(message);
	switch (msg.message) {
	case WM_DISPLAYCHANGE:
		OnDisplayChange();
	}
#else
	UNUSED_PARAMETER(message);
#endif

	return false;
}

void OBSQTDisplay::resizeEvent(QResizeEvent *event)
{
	QWidget::resizeEvent(event);

#ifdef __ANDROID__
	if (androidExternalDisplayId >= 0)
		return;
	SyncAndroidWindowGeometry();
#endif
	CreateDisplay();

	if (isVisible() && display) {
		QSize size = GetPixelSize(this);
		obs_display_resize(display, size.width(), size.height());
	}

	emit DisplayResized();
}

#ifdef __ANDROID__
void OBSQTDisplay::showEvent(QShowEvent *event)
{
	QWidget::showEvent(event);
	RefreshAndroidAncestorFilters();
	SyncAndroidWindowGeometry();
}

void OBSQTDisplay::changeEvent(QEvent *event)
{
	QWidget::changeEvent(event);
	if (event->type() == QEvent::ParentChange) {
		RefreshAndroidAncestorFilters();
		SyncAndroidWindowGeometry();
	} else if (event->type() == QEvent::DevicePixelRatioChange && androidExternalDisplayId < 0) {
		SyncAndroidWindowGeometry();
		if (isVisible() && display) {
			const QSize size = GetPixelSize(this);
			if (!size.isEmpty())
				obs_display_resize(display, size.width(), size.height());
		}
	}
}

bool OBSQTDisplay::eventFilter(QObject *watched, QEvent *event)
{
	const QEvent::Type type = event->type();
	if (type == QEvent::Move || type == QEvent::Resize || type == QEvent::LayoutRequest)
		SyncAndroidWindowGeometry();
	return QWidget::eventFilter(watched, event);
}

void OBSQTDisplay::RefreshAndroidAncestorFilters()
{
	for (QWidget *ancestor : androidWatchedAncestors) {
		if (ancestor)
			ancestor->removeEventFilter(this);
	}
	androidWatchedAncestors.clear();

	QWidget *top = window();
	for (QWidget *p = parentWidget(); p && p != top; p = p->parentWidget()) {
		p->installEventFilter(this);
		androidWatchedAncestors.append(p);
	}
}

void OBSQTDisplay::SyncAndroidWindowGeometry()
{
	if (destroying || !isVisible() || androidSyncingGeometry)
		return;
	QWindow *wh = windowHandle();
	QWidget *top = window();
	if (!wh || !top || top == this || !top->windowHandle())
		return;
	const QRect target(mapTo(top, QPoint(0, 0)), size());
	if (target.isEmpty())
		return;
	if (wh->geometry() != target) {
		androidSyncingGeometry = true;
		wh->setGeometry(target);
		androidSyncingGeometry = false;
	}
}
#endif

QPaintEngine *OBSQTDisplay::paintEngine() const
{
	return nullptr;
}

void OBSQTDisplay::OnMove()
{
	if (display) {
		obs_display_update_color_space(display);
	}
}

void OBSQTDisplay::OnDisplayChange()
{
	if (display) {
		obs_display_update_color_space(display);
	}
}
