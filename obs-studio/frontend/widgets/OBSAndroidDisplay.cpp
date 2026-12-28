/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidDisplay.hpp"

#ifdef __ANDROID__

#include <QApplication>
#include <QCoreApplication>
#include <QEvent>
#include <QGuiApplication>
#include <QJniEnvironment>
#include <QMouseEvent>
#include <QObject>
#include <QPoint>
#include <QPointer>
#include <QScreen>
#include <QStringList>
#include <QTimer>
#include <QWidget>
#include <QWindow>
#include <utility/AndroidJniContext.hpp>
#include <QtGlobal>

#include <android/log.h>
#include <android/native_window_jni.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <memory>
#include <mutex>
#include <unordered_map>

#include <obs.hpp>

namespace {
constexpr char displayHostClass[] = "com/obsproject/studio/ObsDisplayHost";
constexpr char presentationHostClass[] = "com/obsproject/studio/ObsPresentationHost";

struct DisplayTarget {
	QPointer<QObject> context;
	OBSAndroidDisplay *display;
};

std::mutex targetsMutex;
std::unordered_map<qint64, DisplayTarget> targets;
qint64 nextId = 0;

struct ViewOrderRequest {
	QPointer<QWidget> mainWindow;
	QPointer<QWidget> floatingWindow;
	std::function<void()> onDeferred;
};

std::mutex viewOrderMutex;
std::unordered_map<qint64, ViewOrderRequest> viewOrderRequests;
qint64 nextViewOrderRequestId = 0;

template<typename Fn>
void dispatchToQtMainThread(jlong id, Fn &&fn)
{
	std::lock_guard lock(targetsMutex);
	if (targets.find(id) == targets.end())
		return;
	QCoreApplication *app = QCoreApplication::instance();
	if (!app || QCoreApplication::closingDown())
		return;

	// Post to QCoreApplication (lifetime-stable on the Qt main thread) rather than a
	// per-window QObject pointer, so destroying the widget concurrently on the Qt thread
	// can never race with invokeMethod(). Re-lookup by id on the Qt main thread.
	QMetaObject::invokeMethod(
		app,
		[id, fn = std::forward<Fn>(fn)]() mutable {
			OBSAndroidDisplay *display;
			{
				std::lock_guard innerLock(targetsMutex);
				const auto target = targets.find(id);
				if (target == targets.end())
					return;
				display = target->second.display;
			}
			fn(display);
		},
		Qt::QueuedConnection);
}

void nativeSurfaceChanged(JNIEnv *, jclass, jlong id, jobject surface, jint generation)
{
	// Keep the Java Surface alive across the JNI -> Qt main thread handoff.
	// The Android UI thread must never wait for the Qt or OBS render thread.
	dispatchToQtMainThread(id, [surface = QJniObject(surface), generation](OBSAndroidDisplay *display) {
		display->surfaceChanged(surface, generation);
	});
}

void nativePresentationSurfaceChanged(JNIEnv *, jclass, jlong id, jobject surface, jint width, jint height,
				      jint generation)
{
	dispatchToQtMainThread(id, [surface = QJniObject(surface), width, height, generation](OBSAndroidDisplay *display) {
		display->surfaceChanged(surface, generation, QSize(width, height));
	});
}

void nativePresentationDismissed(JNIEnv *, jclass, jlong id)
{
	dispatchToQtMainThread(id, [](OBSAndroidDisplay *display) { display->dismissed(); });
}

jstring nativeGetSystemProperty(JNIEnv *env, jclass, jstring keyObj)
{
	if (!env || !keyObj)
		return nullptr;
	const char *key = env->GetStringUTFChars(keyObj, nullptr);
	if (!key)
		return nullptr;
	char value[PROP_VALUE_MAX] = {0};
	const int len = __system_property_get(key, value);
	env->ReleaseStringUTFChars(keyObj, key);
	if (len <= 0)
		return nullptr;
	return env->NewStringUTF(value);
}

void nativeViewOrderResult(JNIEnv *, jclass, jlong requestId, jboolean above)
{
	ViewOrderRequest req;
	{
		std::lock_guard lock(viewOrderMutex);
		const auto it = viewOrderRequests.find(requestId);
		if (it == viewOrderRequests.end())
			return;
		req = std::move(it->second);
		viewOrderRequests.erase(it);
	}
	if (above != JNI_TRUE)
		return;
	QCoreApplication *app = QCoreApplication::instance();
	if (!app || QCoreApplication::closingDown())
		return;
	QMetaObject::invokeMethod(
		app,
		[mainWindow = req.mainWindow, floatingWindow = req.floatingWindow,
		 onDeferred = std::move(req.onDeferred)]() {
			if (!mainWindow || !floatingWindow || !mainWindow->isVisible() || !floatingWindow->isVisible())
				return;
			if (QApplication::activeModalWidget() || QApplication::activePopupWidget() ||
			    QApplication::mouseButtons() != Qt::NoButton) {
				if (onDeferred)
					onDeferred();
				return;
			}
			floatingWindow->raise();
		},
		Qt::QueuedConnection);
}

bool registerSurfaceCallback()
{
	static const bool registered = [] {
		QJniEnvironment env;
		return env.registerNativeMethods(displayHostClass, {
			{ "nativeSurfaceChanged", "(JLandroid/view/Surface;I)V",
			  reinterpret_cast<void *>(nativeSurfaceChanged) },
			{ "nativeGetSystemProperty", "(Ljava/lang/String;)Ljava/lang/String;",
			  reinterpret_cast<void *>(nativeGetSystemProperty) },
			{ "nativeViewOrderResult", "(JZ)V",
			  reinterpret_cast<void *>(nativeViewOrderResult) },
		});
	}();
	return registered;
}

bool registerPresentationCallbacks()
{
	static const bool registered = [] {
		QJniEnvironment env;
		return env.registerNativeMethods(presentationHostClass, {
			{ "nativeSurfaceChanged", "(JLandroid/view/Surface;III)V",
			  reinterpret_cast<void *>(nativePresentationSurfaceChanged) },
			{ "nativeDisplayDismissed", "(J)V",
			  reinterpret_cast<void *>(nativePresentationDismissed) },
		});
	}();
	return registered;
}
} // namespace

QList<ObsAndroidExternalDisplay> obsAndroidExternalDisplays()
{
	QList<ObsAndroidExternalDisplay> result;
	const QJniObject act = obsAndroidActivity();
	if (!act.isValid())
		return result;

	const QJniObject arrObj = QJniObject::callStaticObjectMethod(
		presentationHostClass, "listExternalDisplays",
		"(Landroid/content/Context;)[Ljava/lang/String;", act.object<jobject>());
	if (!arrObj.isValid())
		return result;

	QJniEnvironment env;
	auto *arr = arrObj.object<jobjectArray>();
	if (!arr)
		return result;

	const jsize len = env->GetArrayLength(arr);
	for (jsize i = 0; i < len; ++i) {
		jobject elem = env->GetObjectArrayElement(arr, i);
		if (!elem)
			continue;
		const QString entry = QJniObject(elem).toString();
		env->DeleteLocalRef(elem);

		const QStringList parts = entry.split(QLatin1Char('|'));
		if (parts.size() < 4)
			continue;
		bool okId = false, okW = false, okH = false;
		const int displayId = parts[0].toInt(&okId);
		const int w = parts[2].toInt(&okW);
		const int h = parts[3].toInt(&okH);
		if (!okId || !okW || !okH || w <= 0 || h <= 0)
			continue;
		result.push_back(ObsAndroidExternalDisplay{displayId, parts[1], w, h});
	}
	return result;
}

OBSAndroidDisplay::OBSAndroidDisplay(QObject *context, std::function<void()> changed)
	: changed(std::move(changed))
{
	std::lock_guard lock(targetsMutex);
	id = ++nextId;
	targets.emplace(id, DisplayTarget{context, this});
}

OBSAndroidDisplay::~OBSAndroidDisplay()
{
	{
		std::lock_guard lock(targetsMutex);
		targets.erase(id);
	}
	if (host.isValid())
		host.callMethod<void>("close");
}

bool OBSAndroidDisplay::attach(QWindow *window, OBSAndroidDisplayRole role)
{
	if (!window || !registerSurfaceCallback())
		return false;

	// Qt 6.11's Android QPA exposes its QtWindow ViewGroup as the WId.
	const auto view = reinterpret_cast<jobject>(window->winId());
	if (!view)
		return false;

	if (host.isValid()) {
		QJniEnvironment env;
		if (!externalMode && parent.isValid() && env->IsSameObject(parent.object(), view))
			return true;
		host.callMethod<void>("close");
		host = QJniObject();
		surface = QJniObject();
	}

	externalMode = false;
	parent = QJniObject(view);
	host = QJniObject(displayHostClass, "(Landroid/view/ViewGroup;JI)V", parent.object(), jlong(id),
			  jint(static_cast<int>(role)));
	return host.isValid();
}

bool OBSAndroidDisplay::attachExternalDisplay(int displayId, std::function<void()> onDismissed)
{
	if (host.isValid())
		return true;

	const QJniObject act = obsAndroidActivity();
	if (!act.isValid() || displayId < 0 || !registerPresentationCallbacks())
		return false;

	externalMode = true;
	dismissedCallback = std::move(onDismissed);
	host = QJniObject(presentationHostClass, "(Landroid/content/Context;IJ)V", act.object<jobject>(),
			  jint(displayId), jlong(id));
	return host.isValid();
}

void *OBSAndroidDisplay::acquireWindow() const
{
	if (!surface.isValid())
		return nullptr;

	QJniEnvironment env;
	return ANativeWindow_fromSurface(env.jniEnv(), surface.object());
}

void OBSAndroidDisplay::setResizeLock(bool locked)
{
	if (externalMode || !host.isValid())
		return;
	host.callMethod<void>("setResizeLock", "(Z)V", jboolean(locked));
	QJniEnvironment env;
	env.checkAndClearExceptions();
}

void OBSAndroidDisplay::surfaceChanged(const QJniObject &nextSurface, int generation, QSize size)
{
	surface = nextSurface;
	if (externalMode && !size.isEmpty())
		externalSize = size;
	// DisplayCreated can close the owning widget. Keep the callback and the
	// Java host alive independently of the native display during notification.
	const auto onChanged = changed;
	const auto javaHost = host;
	onChanged();
	// The old EGL swapchain has now been destroyed. Java can release the
	// SurfaceTexture and its producer without abandoning a live buffer queue.
	javaHost.callMethod<void>("releaseRetired", jint(generation));
}

void OBSAndroidDisplay::dismissed()
{
	const auto onDismissed = dismissedCallback;
	if (onDismissed)
		onDismissed();
}

void obsAndroidAttachRawTouchTracker(const QWidget *w)
{
	if (!w)
		return;
	if (QWindow *wh = w->windowHandle(); wh && wh->handle()) {
		QJniObject::callStaticMethod<void>(displayHostClass, "attachRawTouchTracker", "(Landroid/view/View;)V",
						   reinterpret_cast<jobject>(wh->winId()));
	}
}

QPoint obsAndroidTrueGlobalPos(const QWidget *w, const QMouseEvent *event)
{
	if (w) {
		if (QWindow *wh = w->windowHandle(); wh && wh->handle()) {
			jobject view = reinterpret_cast<jobject>(wh->winId());
			const jfloat rx = QJniObject::callStaticMethod<jfloat>(displayHostClass, "getLastRawX",
									       "(Landroid/view/View;)F", view);
			const jfloat ry = QJniObject::callStaticMethod<jfloat>(displayHostClass, "getLastRawY",
									       "(Landroid/view/View;)F", view);
			if (!std::isnan(rx) && !std::isnan(ry)) {
				const qreal dpr = std::max(w->devicePixelRatioF(), 1.0);
				return QPoint(static_cast<int>(std::lround(rx / dpr)),
					      static_cast<int>(std::lround(ry / dpr)));
			}
		}
	}
	return event->globalPosition().toPoint();
}

void obsAndroidEnsureFloatingAboveMain(QWidget *mainWindow, QWidget *floatingWindow,
				       std::function<void()> onDeferred)
{
	if (!mainWindow || !floatingWindow || mainWindow == floatingWindow || !floatingWindow->isVisible())
		return;
	if (!registerSurfaceCallback())
		return;
	QWindow *wm = mainWindow->windowHandle();
	QWindow *wf = floatingWindow->windowHandle();
	if (!wm || !wm->handle() || !wf || !wf->handle())
		return;

	qint64 reqId = 0;
	{
		std::lock_guard lock(viewOrderMutex);
		reqId = ++nextViewOrderRequestId;
		viewOrderRequests.emplace(reqId, ViewOrderRequest{mainWindow, floatingWindow, std::move(onDeferred)});
	}
	QJniObject::callStaticMethod<void>(displayHostClass, "checkViewStackedAboveAsync",
					   "(Landroid/view/View;Landroid/view/View;J)V",
					   reinterpret_cast<jobject>(wm->winId()),
					   reinterpret_cast<jobject>(wf->winId()), jlong(reqId));
	QJniEnvironment env;
	if (env.checkAndClearExceptions()) {
		std::lock_guard lock(viewOrderMutex);
		viewOrderRequests.erase(reqId);
	}
}

namespace {
class AndroidFloatingZOrderGuard : public QObject {
public:
	AndroidFloatingZOrderGuard(QObject *owner, std::function<void()> reconcileFn)
		: QObject(owner),
		  reconcile(std::move(reconcileFn))
	{
		timer.setSingleShot(true);
		timer.setInterval(0);
		connect(&timer, &QTimer::timeout, this, [this] { flush(); });
		if (qApp)
			qApp->installEventFilter(this);
	}

	~AndroidFloatingZOrderGuard() override
	{
		if (qApp)
			qApp->removeEventFilter(this);
	}

	void request()
	{
		dirty = true;
		if (!timer.isActive())
			timer.start();
	}

protected:
	bool eventFilter(QObject *, QEvent *event) override
	{
		if (!dirty)
			return false;
		switch (event->type()) {
		case QEvent::MouseButtonRelease:
		case QEvent::TouchEnd:
		case QEvent::TouchCancel:
		case QEvent::UngrabMouse:
		case QEvent::Hide:
		case QEvent::Close:
			if (!timer.isActive())
				timer.start();
			break;
		default:
			break;
		}
		return false;
	}

private:
	void flush()
	{
		if (!dirty)
			return;
		if (QApplication::activeModalWidget() || QApplication::activePopupWidget() ||
		    QApplication::mouseButtons() != Qt::NoButton) {
			return;
		}
		dirty = false;
		if (reconcile)
			reconcile();
	}

	QTimer timer;
	std::function<void()> reconcile;
	bool dirty = false;
};
} // namespace

std::function<void()> obsAndroidCreateFloatingZOrderSync(QObject *owner, std::function<void()> reconcile)
{
	QPointer<AndroidFloatingZOrderGuard> guard(new AndroidFloatingZOrderGuard(owner, std::move(reconcile)));
	return [guard]() {
		if (guard)
			guard->request();
	};
}

QList<int> obsAndroidSupportedRefreshRates()
{
	QList<int> rates;
	const QJniObject activity = obsAndroidActivity();
	if (!activity.isValid())
		return rates;

	const QJniObject arrObj = QJniObject::callStaticObjectMethod(displayHostClass, "getSupportedRefreshRates",
								     "(Landroid/app/Activity;)[I", activity.object());
	QJniEnvironment env;
	if (env.checkAndClearExceptions() || !arrObj.isValid())
		return rates;

	auto arr = arrObj.object<jintArray>();
	if (!arr)
		return rates;

	const jsize len = env->GetArrayLength(arr);
	if (len <= 0)
		return rates;

	rates.reserve(len);
	jint *elems = env->GetIntArrayElements(arr, nullptr);
	if (elems) {
		for (jsize i = 0; i < len; ++i) {
			if (elems[i] > 0)
				rates.append(static_cast<int>(elems[i]));
		}
		env->ReleaseIntArrayElements(arr, elems, JNI_ABORT);
	}
	return rates;
}

void obsAndroidSetPreferredRefreshRate(int targetHz)
{
	const QJniObject activity = obsAndroidActivity();
	if (!activity.isValid())
		return;

	QJniObject::callStaticMethod<void>(displayHostClass, "setPreferredRefreshRate", "(Landroid/app/Activity;I)V",
					   activity.object(), static_cast<jint>(targetHz));
	QJniEnvironment env;
	env.checkAndClearExceptions();

	obs_display_request_android_vsync_reprobe(nullptr);
	QTimer::singleShot(300, qApp, [] { obs_display_request_android_vsync_reprobe(nullptr); });
}

void obsAndroidAttachRefreshRateReprobe(QObject *owner)
{
	if (!owner || !qGuiApp)
		return;

	auto bound = std::make_shared<QList<QPointer<QScreen>>>();
	auto bindScreen = [owner, bound](QScreen *screen) {
		if (!screen)
			return;
		bound->removeIf([](const QPointer<QScreen> &p) { return p.isNull(); });
		for (const QPointer<QScreen> &existing : *bound) {
			if (existing == screen)
				return;
		}
		bound->append(screen);
		QObject::connect(screen, &QScreen::refreshRateChanged, owner,
				 [](qreal) { obs_display_request_android_vsync_reprobe(nullptr); });
	};

	for (QScreen *screen : QGuiApplication::screens())
		bindScreen(screen);

	QObject::connect(qGuiApp, &QGuiApplication::screenAdded, owner, [bindScreen](QScreen *screen) {
		bindScreen(screen);
		obs_display_request_android_vsync_reprobe(nullptr);
	});
	QObject::connect(qGuiApp, &QGuiApplication::primaryScreenChanged, owner, [bindScreen](QScreen *screen) {
		bindScreen(screen);
		obs_display_request_android_vsync_reprobe(nullptr);
	});
}

void obsAndroidDisplayLog(const char *fmt, ...)
{
	static const bool enabled = qEnvironmentVariableIntValue("OBS_ANDROID_DISPLAY_DIAGNOSTICS") == 1;
	if (!enabled)
		return;

	char buffer[1024];
	va_list args;
	va_start(args, fmt);
	vsnprintf(buffer, sizeof(buffer), fmt, args);
	va_end(args);

	__android_log_print(ANDROID_LOG_INFO, "OBS-display", "%s", buffer);
	blog(LOG_INFO, "OBS-display: %s", buffer);
}

#endif
