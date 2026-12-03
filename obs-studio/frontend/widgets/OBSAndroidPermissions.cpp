/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidPermissions.hpp"

#ifdef __ANDROID__

#include <QJniEnvironment>
#include <QJniObject>
#include <utility/AndroidJniContext.hpp>
#include <utility/AndroidJniTextureTransform.hpp>

/* "接面"那一格要 ANativeWindow_toSurface：它属于 libandroid，而**只有前端 link 了它**
 * （build.ninja 里 frontend/libobs_*.so 那行有 -landroid -lmediandk，插件按 android-camera 的取舍
 * 一律不 link android）—— 所以这道转换只能落在本文件，插件把 ANativeWindow* 当不透明 void* 递过来。
 * minSdk 29 ≥ 26，这个符号不需要运行时判档。 */
#include <android/native_window.h>
#include <android/native_window_jni.h>

/* 第三条腿要的东西：<QGuiApplication> 给 applicationState / applicationStateChanged
 * （Qt 6 把它们从 QCoreApplication 搬到了 QGuiApplication），<QObject> 给 QObject::connect
 * （两处坑写在下面那次 connect 的注释里），<atomic> 给那个跨线程布尔。 */
#include <QGuiApplication>
#include <QObject>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string.h>
#include <unordered_set>

#include <obs.hpp>

/* Java 侧宿主（frontend/cmake/android/java/com/obsproject/studio/ObsPermissionHost.java） */
static const char kPermissionClass[] = "com/obsproject/studio/ObsPermissionHost";

static QString callDescribe(const QJniObject &ctx)
{
	const QJniObject s = QJniObject::callStaticObjectMethod(kPermissionClass, "describe",
								"(Landroid/content/Context;)Ljava/lang/String;",
								ctx.object<jobject>());
	return s.isValid() ? s.toString() : QStringLiteral("无法调用 describe（目标类可能未打入 APK）");
}

bool obsAndroidPermissionsRequestStartup(QString *detail)
{
	const QJniObject act = obsAndroidActivity();
	if (!act.isValid()) {
		const QString line = QStringLiteral("无法发起权限申请：获取 QtNative.activity() 失败");
		if (detail)
			*detail = line;
		blog(LOG_WARNING, "OBSAndroidPermissions[Android]: %s", line.toUtf8().constData());
		return false;
	}

	const jboolean posted = QJniObject::callStaticMethod<jboolean>(kPermissionClass, "requestStartup",
								       "(Landroid/app/Activity;)Z",
								       act.object<jobject>()) != 0;
	/* describe 里的"待申请/动作"才是这次到底弹了框还是本来就全有的判据；posted 只表示没拿到 Activity。 */
	const QString line = QStringLiteral("requestStartup=%1 %2")
				     .arg(posted ? QStringLiteral("true") : QStringLiteral("false"))
				     .arg(callDescribe(act));
	if (detail)
		*detail = line;
	blog(posted ? LOG_INFO : LOG_WARNING, "OBSAndroidPermissions[Android]: %s", line.toUtf8().constData());
	return posted;
}

QString obsAndroidPermissionsStatus()
{
	return callDescribe(obsAndroidActivity());
}

/* 相机权限总线（libobs ↔ ObsPermissionHost） */

/* 为什么这一格必须由前端来填：插件 .so 只链 libobs、没有 JavaVM，而 CAMERA 授予态只有 Java 的
 * Context 问得到（Camera2 NDK 里没有 checkSelfPermission）。总线本体在 libobs/obs-android.h，
 * 前端在这里把两条腿接上。
 *
 * 两条腿都把 Activity 当 Context 传：checkSelfPermission 是 Context 的方法，用 Activity 调合法；
 * 而 requestCamera 里的 requestPermissions/runOnUiThread 只能在 Activity 上有，所以不能退到
 * appContext()。拿不到 Activity 时两处都按失败走（Java 侧 ctx/act 判空 → false / -1），
 * 不会抛 JNI 异常 —— 这也是这张表可以是文件级 const、退出时不忙着注销的原因。 */
static bool cameraHasPermission(void *param)
{
	(void)param;
	const QJniObject act = obsAndroidActivity();
	return QJniObject::callStaticMethod<jboolean>(kPermissionClass, "hasCameraPermission",
						      "(Landroid/content/Context;)Z",
						      act.object<jobject>()) != 0;
}

static int cameraRequestPermission(void *param)
{
	(void)param;
	const QJniObject act = obsAndroidActivity();
	return (int)QJniObject::callStaticMethod<jint>(kPermissionClass, "requestCamera",
						       "(Landroid/app/Activity;)I",
						       act.object<jobject>());
}

/* 前后台 → "此刻该不该占着相机" */

/* 为什么这一格也要前端来填（跟权限那两条不是一个理由）：Camera2 的 Activity 生命周期只有
 * Java/Qt 那侧看得见 —— 插件是纯 C、没有 Activity 回调，而 Android 的政策是"你的窗口停了
 * 就该把相机放下"，不放的代价是下次进应用直接 ACAMERA_ERROR_CAMERA_IN_USE。
 *
 * 为什么**缓存**而不是一问就去读 applicationState()：这条腿是在**视频线程**上被 camera2_video_tick
 * 读的，而 QGuiApplication::applicationState() 属于平台插件的 GUI 线程状态。
 * 所以只在 UI 线程收到 applicationStateChanged 时写一次这个原子量，别的线程只读。 */
static std::atomic<bool> g_captureAllowed{true};

static bool cameraCaptureAllowed(void *param)
{
	(void)param;
	return g_captureAllowed.load();
}

/* 交还的判据是"面停了" = Hidden/Suspended（Android 的 onStop），**不含 Inactive**（onPause 那一格）。
 * 只按"Active 才算持有"会漏掉一种情况：Qt 可能连发 state=4 → 2 后停在 2，而应用仍在前台，
 * 这时相机被交还、g_captureAllowed 再没翻回 true，用户看到的是一个不报错的黑源。
 * 换成现在的判据后：HOME → 2 然后 0（交还照旧发生）；对话框/下拉栏/重启意图抢焦点 → 停在 2
 * （画面不断）；回前台 → 4（重开）。
 *
 * 单独提成一个函数、不写两遍：下面冷启动起头那一处也用它，判据只有一份。 */
static bool stateAllowsCapture(Qt::ApplicationState state)
{
	return (state == Qt::ApplicationActive || state == Qt::ApplicationInactive);
}

static void onAndroidApplicationChanged(Qt::ApplicationState state)
{
	const bool allowed = stateAllowsCapture(state);
	const bool was = g_captureAllowed.exchange(allowed);
	if (state == Qt::ApplicationActive)
		obs_android_audio_notify_route_change();
	blog(LOG_INFO, "OBSAndroidPermissions[Android]: 应用状态 state=%d，允许采集 %d → %d", (int)state, (int)was,
	     (int)allowed);
}

static const char kCameraHighSpeedClass[] = "com/obsproject/studio/ObsCameraHighSpeedHost";

static int64_t cameraStartHighSpeed(void *param, const char *camera_id, void *native_window, int32_t fps_lo,
				    int32_t fps_hi)
{
	(void)param;
	if (!camera_id || !*camera_id || !native_window)
		return 0;
	const QJniObject ctx = obsAndroidContext();
	if (!ctx.isValid()) {
		blog(LOG_WARNING, "OBSAndroidPermissions: 启动高速相机失败：QtNative.getContext() 返回空");
		return 0;
	}

	QJniEnvironment env;
	ANativeWindow *window = static_cast<ANativeWindow *>(native_window);
	jobject surface = ANativeWindow_toSurface(env.jniEnv(), window);
	if (!surface) {
		blog(LOG_WARNING, "OBSAndroidPermissions: 高速相机 ANativeWindow_toSurface 返回空（window=%p）",
		     native_window);
		return 0;
	}

	const QJniObject jid = QJniObject::fromString(QString::fromUtf8(camera_id));
	const jlong session_id = QJniObject::callStaticMethod<jlong>(
		kCameraHighSpeedClass, "start",
		"(Landroid/content/Context;Ljava/lang/String;Landroid/view/Surface;II)J", ctx.object<jobject>(),
		jid.object<jstring>(), surface, (jint)fps_lo, (jint)fps_hi);

	if (session_id <= 0) {
		blog(LOG_WARNING, "OBSAndroidPermissions: 高速相机启动被拒（id='%s' fps=%d-%d）", camera_id,
		     (int)fps_lo, (int)fps_hi);
		QJniObject(surface).callMethod<void>("release", "()V");
	}

	if (env->GetObjectRefType(surface) == JNILocalRefType)
		env->DeleteLocalRef(surface);
	return (int64_t)session_id;
}

static std::mutex highSpeedFailureMutex;
static std::unordered_set<int64_t> failedHighSpeedSessions;
static bool highSpeedFailureCallbackRegistered;

static void JNICALL onHighSpeedSessionFailed(JNIEnv *, jclass, jlong sessionId)
{
	std::lock_guard lock(highSpeedFailureMutex);
	failedHighSpeedSessions.insert(sessionId);
}

static bool registerHighSpeedFailureCallback()
{
	QJniEnvironment env;
	jclass cls = env.findClass(kCameraHighSpeedClass);
	static const JNINativeMethod method = {
		"nativeOnSessionFailed", "(J)V", reinterpret_cast<void *>(onHighSpeedSessionFailed),
	};
	if (!cls || env->RegisterNatives(cls, &method, 1) != JNI_OK) {
		env.checkAndClearExceptions();
		return false;
	}
	return true;
}

static void cameraStopHighSpeed(void *param, int64_t session_id, const char *reason)
{
	(void)param;
	if (session_id <= 0)
		return;
	const QJniObject why = QJniObject::fromString(QString::fromUtf8(reason ? reason : ""));
	QJniObject::callStaticMethod<void>(kCameraHighSpeedClass, "stop", "(JLjava/lang/String;)V",
					   (jlong)session_id, why.object<jstring>());
	std::lock_guard lock(highSpeedFailureMutex);
	failedHighSpeedSessions.erase(session_id);
}

static bool cameraHighSpeedFailed(void *param, int64_t session_id)
{
	(void)param;
	if (session_id <= 0)
		return true;
	bool failed;
	if (highSpeedFailureCallbackRegistered) {
		std::lock_guard lock(highSpeedFailureMutex);
		failed = failedHighSpeedSessions.find(session_id) != failedHighSpeedSessions.end();
	} else {
		failed = QJniObject::callStaticMethod<jboolean>(kCameraHighSpeedClass, "isFailed", "(J)Z",
							     (jlong)session_id) != 0;
	}
	if (failed) {
		const QJniObject err = QJniObject::callStaticObjectMethod(
			kCameraHighSpeedClass, "lastError", "(J)Ljava/lang/String;", (jlong)session_id);
		blog(LOG_WARNING, "OBSAndroidPermissions: 高速相机 session#%lld 异步失败：%s",
		     (long long)session_id, err.isValid() ? err.toString().toUtf8().constData() : "(无详情)");
	}
	return failed;
}

static void cameraSetHighSpeedZoom(void *param, int64_t session_id, float zoom_ratio)
{
	(void)param;
	if (session_id <= 0 || zoom_ratio <= 0.0f)
		return;
	QJniObject::callStaticMethod<void>(kCameraHighSpeedClass, "setZoomRatio", "(JF)V", (jlong)session_id,
					   (jfloat)zoom_ratio);
}

static int cameraGetHighSpeedConfigs(void *param, const char *camera_id, int32_t *out_quads, int max_configs)
{
	(void)param;
	if (!camera_id || !*camera_id || !out_quads || max_configs <= 0)
		return 0;
	const QJniObject ctx = obsAndroidContext();
	if (!ctx.isValid())
		return 0;

	const QJniObject jid = QJniObject::fromString(QString::fromUtf8(camera_id));
	const QJniObject arr = QJniObject::callStaticObjectMethod(
		kCameraHighSpeedClass, "getHighSpeedConfigs", "(Landroid/content/Context;Ljava/lang/String;)[I",
		ctx.object<jobject>(), jid.object<jstring>());
	if (!arr.isValid())
		return 0;

	QJniEnvironment env;
	const jintArray ja = arr.object<jintArray>();
	const jsize n = env->GetArrayLength(ja);
	const int count = (int)(n / 4) < max_configs ? (int)(n / 4) : max_configs;
	if (count <= 0)
		return 0;

	jint *els = env->GetIntArrayElements(ja, nullptr);
	if (!els)
		return 0;
	for (int i = 0; i < count * 4; i++)
		out_quads[i] = (int32_t)els[i];
	env->ReleaseIntArrayElements(ja, els, JNI_ABORT);
	return count;
}

static const struct obs_android_camera_host kCameraHost = {
	nullptr,
	cameraHasPermission,
	cameraRequestPermission,
	/* 第三条腿：位置对应 struct 里的 capture_allowed（照字段顺序写，与上面两条同一个形状）。
	 * 少了这一格就是 NULL，而 obs_android_camera_capture_allowed() 对 NULL 是 fail-open
	 * （返回 true）—— 忘了接的后果不是编不过，是"退后台不交还设备"，
	 * 而那要到真机上才看得见。 */
	cameraCaptureAllowed,
	cameraStartHighSpeed,
	cameraStopHighSpeed,
	cameraHighSpeedFailed,
	cameraSetHighSpeedZoom,
	cameraGetHighSpeedConfigs,
};

void obsAndroidPermissionsRegisterCameraBus()
{
	/* 头里那句"注册是幂等的"靠这个 bool 兜住：总线本身是覆盖写，重复注册没事，
	 * 但下面那次 connect 会**累加** —— 连接归 sender（App，活到进程结束）所有，
	 * 没有 context 对象替我们解绑，所以只允许接一次。 */
	static bool s_bus_registered = false;
	if (s_bus_registered)
		return;
	s_bus_registered = true;

	if (!obs_android_get_java_vm() || !obs_android_get_app_context()) {
		QJniEnvironment env;
		if (env.isValid()) {
			if (!obs_android_get_java_vm()) {
				JavaVM *vm = nullptr;
				if (env->GetJavaVM(&vm) == JNI_OK)
					obs_android_set_java_vm(vm);
			}
			if (!obs_android_get_app_context()) {
				const QJniObject ctx = obsAndroidContext();
				if (ctx.isValid()) {
					QJniObject app = ctx.callObjectMethod("getApplicationContext",
									      "()Landroid/content/Context;");
					jobject target = app.isValid() ? app.object<jobject>() : ctx.object<jobject>();
					if (target)
						obs_android_set_app_context(env->NewGlobalRef(target));
				}
			}
		}
	}

	/* 先按"现在这一刻"的态起头，再挂信号：注册发生在建窗口之后（OBSBasic 构造里），
	 * 那时可能还没 Active，
	 * 用同一个判据之后 Inactive 也算可持有，
	 * 万一将来又在建窗口之前注册，这一句也让第一拍就是对的。 */
	g_captureAllowed.store(stateAllowsCapture(QGuiApplication::applicationState()));
	/* 两个坑：
	 *  ① Qt 6 没有全局 connect()（不加限定名只在 QObject 派生类的成员函数里捡得到，
	 *     本文件这个是自由函数）⇒ 写 QObject::connect，与 dialogs/OBSAbout.cpp:71 同形。
	 *  ② 三连参那个"无 context"重载在这一版里根本不存在：前端这个 TU 的 DEFINES 里有
	 *     QT_ENABLE_STRICT_MODE_UP_TO=0xFF0000（build-fe-x86_64-plugins/build.ninja），
	 *     而 strict mode ≥ 6.7.0 就把 QT_NO_CONTEXTLESS_CONNECT 定义出来
	 *     （QtCore/qtconfigmacros.h:211-215），于是 qobject.h:275-283 那整个重载被 #ifndef 掉
	 *     —— 报的是 "no matching function for call to 'connect'"。⇒ 必须显式给 context。
	 * context 给 qGuiApp 本身：App 活到进程结束，这条连接就跟着它活到进程结束，
	 * 与上面那个 bool 记的"只注册一次"是同一笔账。形状抄 frontend/OBSApp.cpp:1681-1682。
	 * 用 qGuiApp 而不是 qApp：qApp 每装一个模块重定义一次（QtCore/QtGui/QtWidgets 各一份），
	 * 静态类型取决于本次编译最后展开了哪个头；qGuiApp 只在 qguiapplication.h:34 定义，就是 QGuiApplication*。 */
	QObject::connect(qGuiApp, &QGuiApplication::applicationStateChanged, qGuiApp,
			 &onAndroidApplicationChanged);

	highSpeedFailureCallbackRegistered = registerHighSpeedFailureCallback();
	obs_android_set_camera_host(&kCameraHost);
	blog(LOG_INFO, "OBSAndroidPermissions[Android]: 相机权限和采集状态回调已注册，初始允许采集=%d",
	     (int)g_captureAllowed.load());
}

/* 屏幕采集同意总线（libobs ↔ ObsProjectionHost） */

/* Java 侧宿主（frontend/cmake/android/java/com/obsproject/studio/ObsProjectionHost.java）。
 * 与权限那个类分开的理由写在那文件的头注释里：MediaProjection 没有可查状态，必须真收得到
 * onActivityResult，而 ObsPermissionHost 整套设计的前提恰恰是"不接回调"。 */
static const char kProjectionClass[] = "com/obsproject/studio/ObsProjectionHost";
static const char kProjectionAudioClass[] = "com/obsproject/studio/ObsProjectionAudio";

/* 这里要的是通用 Context 而不是 Activity：起代理 Activity 用的是 startActivity（Context 就有），
 * 不是 requestPermissions（那个才只能在 Activity 上调）。拿不到时传个无效 jobject 下去，
 * Java 侧 ctx 判空 → -1，与相机那两条腿同一个失败形状。 */

/* Java 侧那本账（意图位/令牌/面/最后一次动作与错误）只有它自己能说清，native 侧每一处失败都顺手
 * 带上它 —— 屏幕这条路失败原因全在 Java 里，不带这句就只能靠 logcat 拼。 */
static QString screenDescribe()
{
	const QJniObject s = QJniObject::callStaticObjectMethod(kProjectionClass, "describe",
								 "()Ljava/lang/String;");
	return s.isValid() ? s.toString() : QStringLiteral("describe 调不到（类没进 APK？）");
}

static bool screenHasConsent(void *param)
{
	(void)param;
	return QJniObject::callStaticMethod<jboolean>(kProjectionClass, "hasProjection", "()Z") != 0;
}

static int screenRequestConsent(void *param)
{
	(void)param;
	const QJniObject ctx = obsAndroidContext();
	return (int)QJniObject::callStaticMethod<jint>(kProjectionClass, "requestConsent",
						       "(Landroid/content/Context;)I",
						       ctx.object<jobject>());
}

/* 把令牌接成一块投影面（量的、接的、收的三条腿） */

/* 采集尺寸这一格只做一件事：把 Java 那边 Display.getMode() 的量取结果搬到 native 的 uint32_t 里。
 * 为什么非要绕这一圈而不在前端问 QScreen：QScreen 给的是**逻辑**像素（这台 wm density 覆盖成 240
 * 时 dpr=1.5 ⇒ 1067x667），而 VirtualDisplay 要的是设备物理像素（1280x720），拿错那一档不报错、
 * 只是画面与屏幕不成比例 —— 这类错只能从源头掐掉：源头就是 Java。
 * obsAndroidContext() 拿不到时返回 false（与 request_consent 那格同一个失败形状：问不到就说问不到）。
 *
 * 一次往返拿四个数：源每秒要问一次尺寸，好发现旋转/分辨率变了。原先那三格
 * captureWidth/Height/Dpi 每次问要跑三遍完整量取，日志也跟着三遍。 */
static bool screenDisplaySize(void *param, uint32_t *width, uint32_t *height, uint32_t *dpi)
{
	(void)param;
	const QJniObject ctx = obsAndroidContext();
	if (!ctx.isValid()) {
		blog(LOG_WARNING, "OBSAndroidPermissions: 无法获取屏幕尺寸：QtNative.getContext() 返回空");
		return false;
	}

	const QJniObject arr = QJniObject::callStaticObjectMethod(kProjectionClass, "captureSize",
							   "(Landroid/content/Context;)[I", ctx.object<jobject>());
	if (!arr.isValid()) {
		blog(LOG_WARNING, "OBSAndroidPermissions: 无法获取屏幕尺寸：captureSize 返回空，Java=%s",
		     screenDescribe().toUtf8().constData());
		return false;
	}

	QJniEnvironment env;
	const jintArray ja = arr.object<jintArray>();
	const jsize n = env->GetArrayLength(ja);
	jint *els = (n >= 4) ? (jint *)env->GetIntArrayElements(ja, nullptr) : nullptr;
	if (!els) {
		blog(LOG_WARNING, "OBSAndroidPermissions: 读取屏幕尺寸失败（数组长度=%d，Java=%s）", (int)n,
		     screenDescribe().toUtf8().constData());
		return false;
	}
	const jint w = els[0];
	const jint h = els[1];
	const jint d = els[2];
	env->ReleaseIntArrayElements(ja, els, JNI_ABORT); // 只读，JNI_ABORT = 不把改动写回去

	if (w <= 0 || h <= 0) {
		blog(LOG_WARNING, "OBSAndroidPermissions: 无效的屏幕尺寸 %dx%d（Java=%s）", (int)w, (int)h,
		     screenDescribe().toUtf8().constData());
		return false;
	}

	*width = (uint32_t)w;
	*height = (uint32_t)h;
	if (dpi)
		*dpi = (d > 0) ? (uint32_t)d : 0;
	return true;
}

static bool screenStartDisplay(void *param, void *native_window)
{
	(void)param;
	if (!native_window) {
		blog(LOG_WARNING, "OBSAndroidPermissions: 启动屏幕采集失败：ANativeWindow 为空");
		return false;
	}
	const QJniObject ctx = obsAndroidContext();
	if (!ctx.isValid()) {
		blog(LOG_WARNING, "OBSAndroidPermissions: 启动屏幕采集失败：QtNative.getContext() 返回空");
		return false;
	}

	/* QJniEnvironment 在 Qt 6.9 里**不是模板**、也没有 object()：它是普通类，取 JNIEnv 用
	 * jniEnv() 或 operator->（qjnienvironment.h:17-25）。我按 QtAndroidExtras 时代的旧形状
	 * 写了 `QJniEnvironment<>` 加 `.object()`，编译当场被否 —— 又是"凭记忆写 API 形状"那一笔
	 * （仪器账第 29 条的老根），这回是开着头文件改的。 */
	QJniEnvironment env;
	ANativeWindow *window = static_cast<ANativeWindow *>(native_window);
	jobject surface = ANativeWindow_toSurface(env.jniEnv(), window);
	if (!surface) {
		blog(LOG_WARNING, "OBSAndroidPermissions: ANativeWindow_toSurface 返回空（window=%p）",
		     native_window);
		return false;
	}

	/* 尺寸**取自这块窗口本身**，不再绕回 display_size：AImageReader 是照 display_size 建的，
	 * 窗口几何就是它的尺寸 —— 以传进来的这个对象为唯一真相，两侧就不可能对不上（对不上也只能
	 * 在这一句里暴露出来，而那正是我们想看的）。 */
	const jint w = ANativeWindow_getWidth(window);
	const jint h = ANativeWindow_getHeight(window);
	uint32_t dw = 0, dh = 0, ddpi = 0;
	const jint dpi = screenDisplaySize(nullptr, &dw, &dh, &ddpi) ? (jint)ddpi : 0;

	const jboolean ok = QJniObject::callStaticMethod<jboolean>(
		kProjectionClass, "startCapture", "(Landroid/content/Context;Landroid/view/Surface;III)Z",
		ctx.object<jobject>(), surface, w, h, dpi);

	/* NDK 头只说了"这个 Surface 会自己持有 ANativeWindow 的引用"，**没说这个 jobject 本身是
	 * local 还是 global**（原文见 native_window_jni.h:47-56）。这一格决定要不要还、以及怎么还，
	 * 猜错两半都有代价：把 global 当 local 删是 ART 直接 abort，该删不删是每次 activate 漏一个
	 * 全局引用。所以不猜 —— 拿 GetObjectRefType 现问，并把答案打进日志（1=local 2=global
	 * 3=weak global）：这一轮先看真机给什么，之后再按它收拾。 */
	const jint ref_type = env->GetObjectRefType(surface);
	blog(ok ? LOG_INFO : LOG_WARNING,
	     "OBSAndroidPermissions: 绑定屏幕采集表面 %dx%d@%ddpi，result=%d，SurfaceRefType=%d，Java=%s",
	     (int)w, (int)h, (int)dpi, (int)ok, (int)ref_type, screenDescribe().toUtf8().constData());

	if (ref_type == JNILocalRefType)
		env->DeleteLocalRef(surface);
	return ok != 0;
}

static void screenStopDisplay(void *param)
{
	(void)param;
	const QJniObject why = QJniObject::fromString(QStringLiteral("采集源停用，停止屏幕采集输出"));
	QJniObject::callStaticMethod<void>(kProjectionClass, "stopCapture", "(Ljava/lang/String;)V",
					   why.object<jstring>());
}

/* 把令牌也交回去（第六格） */

/* 与上面那格的分别写进 obs-android.h 的结构体注释了，这里只记落地：Java 侧 stopProjection 自己
 * 就按"先收面、再 stop 令牌、再落意图位、再重算前台类型"那一步不落顺序做完，所以这一格不需要
 * 先调 stop_display —— 调两次只是把同一本账翻两遍。它返回 false 表示"手里本来就没有令牌"，
 * 那不是失败，所以这里不 blog 警告，只在真交出去的那一发记一行。 */
static void screenReleaseConsent(void *param)
{
	(void)param;
	const QJniObject why = QJniObject::fromString(QStringLiteral("最后一个屏幕采集源已销毁"));
	const jboolean did = QJniObject::callStaticMethod<jboolean>(kProjectionClass, "stopProjection",
							    "(Ljava/lang/String;)Z", why.object<jstring>());
	if (did)
		blog(LOG_INFO, "OBSAndroidPermissions: 已释放 MediaProjection 授权，Java=%s",
		     screenDescribe().toUtf8().constData());
}

/* 系统内录（Java AudioRecord 读线程直接通过 nativeOnPcm 回调推入） */

/* 锁序：g_screenAudioLifecycleMutex → g_screenAudioMutex（PCM 回调仅短持 g_screenAudioMutex）。 */
static std::mutex g_screenAudioLifecycleMutex;
static std::mutex g_screenAudioMutex;
static obs_android_screen_audio_cb g_screenAudioCb = nullptr;
static void *g_screenAudioParam = nullptr;
static jlong g_screenAudioSessionSeq = 0;
static jlong g_screenAudioSessionId = 0;
static std::atomic<bool> g_screenAudioNativeRegistered{false};

static void JNICALL onNativeScreenAudioPcm(JNIEnv *env, jclass, jlong sessionId, jshortArray pcmArr, jint frames,
					   jint sampleRate, jint channels)
{
	if (!env || !pcmArr || sessionId <= 0 || frames <= 0 || sampleRate <= 0 || (channels != 1 && channels != 2))
		return;
	const jsize arrLen = env->GetArrayLength(pcmArr);
	if ((int64_t)frames * (int64_t)channels > (int64_t)arrLen)
		return;
	jshort *els = env->GetShortArrayElements(pcmArr, nullptr);
	if (!els)
		return;
	{
		std::lock_guard<std::mutex> lock(g_screenAudioMutex);
		if (g_screenAudioCb && sessionId == g_screenAudioSessionId) {
			g_screenAudioCb(reinterpret_cast<const int16_t *>(els), (uint32_t)frames,
					  (uint32_t)sampleRate, (uint32_t)channels, g_screenAudioParam);
		}
	}
	env->ReleaseShortArrayElements(pcmArr, els, JNI_ABORT);
}

static bool registerProjectionAudioNatives()
{
	if (g_screenAudioNativeRegistered.load(std::memory_order_acquire))
		return true;
	std::lock_guard<std::mutex> lock(g_screenAudioMutex);
	if (g_screenAudioNativeRegistered.load(std::memory_order_relaxed))
		return true;
	QJniEnvironment env;
	if (!env.isValid())
		return false;
	jclass cls = env.findClass(kProjectionAudioClass);
	if (!cls) {
		env.checkAndClearExceptions();
		return false;
	}
	static const JNINativeMethod methods[] = {
		{"nativeOnPcm", "(J[SIII)V", reinterpret_cast<void *>(onNativeScreenAudioPcm)},
	};
	if (env->RegisterNatives(cls, methods, 1) < 0) {
		env.checkAndClearExceptions();
		return false;
	}
	g_screenAudioNativeRegistered.store(true, std::memory_order_release);
	return true;
}

static bool screenStartAudio(void *param, obs_android_screen_audio_cb cb, void *cb_param, uint32_t *sample_rate,
			     uint32_t *channels)
{
	(void)param;
	std::lock_guard<std::mutex> lifecycleLock(g_screenAudioLifecycleMutex);
	if (!cb || !registerProjectionAudioNatives()) {
		blog(LOG_WARNING, "OBSAndroidPermissions: 系统内录注册 native 回调失败");
		return false;
	}
	jlong sessionId = 0;
	{
		std::lock_guard<std::mutex> lock(g_screenAudioMutex);
		sessionId = ++g_screenAudioSessionSeq;
		g_screenAudioSessionId = sessionId;
		g_screenAudioCb = cb;
		g_screenAudioParam = cb_param;
	}

	const QJniObject arr = QJniObject::callStaticObjectMethod(kProjectionAudioClass, "start", "(J)[I", sessionId);
	if (!arr.isValid()) {
		{
			std::lock_guard<std::mutex> lock(g_screenAudioMutex);
			if (g_screenAudioSessionId == sessionId) {
				g_screenAudioSessionId = 0;
				g_screenAudioCb = nullptr;
				g_screenAudioParam = nullptr;
			}
		}
		blog(LOG_WARNING, "OBSAndroidPermissions: 启动系统音频内录失败（start 返回空），Java=%s",
		     screenDescribe().toUtf8().constData());
		return false;
	}

	QJniEnvironment env;
	const jintArray ja = arr.object<jintArray>();
	const jsize n = env->GetArrayLength(ja);
	jint *els = (n >= 2) ? env->GetIntArrayElements(ja, nullptr) : nullptr;
	if (!els) {
		env.checkAndClearExceptions();
		{
			std::lock_guard<std::mutex> lock(g_screenAudioMutex);
			if (g_screenAudioSessionId == sessionId) {
				g_screenAudioSessionId = 0;
				g_screenAudioCb = nullptr;
				g_screenAudioParam = nullptr;
			}
		}
		QJniObject::callStaticMethod<void>(kProjectionAudioClass, "stop", "()V");
		blog(LOG_WARNING, "OBSAndroidPermissions: 读取系统音频格式失败（数组长度=%d），Java=%s", (int)n,
		     screenDescribe().toUtf8().constData());
		return false;
	}
	const jint rate = els[0];
	const jint ch = els[1];
	env->ReleaseIntArrayElements(ja, els, JNI_ABORT); // 只读，不把改动写回去

	if (rate <= 0 || ch <= 0) {
		{
			std::lock_guard<std::mutex> lock(g_screenAudioMutex);
			if (g_screenAudioSessionId == sessionId) {
				g_screenAudioSessionId = 0;
				g_screenAudioCb = nullptr;
				g_screenAudioParam = nullptr;
			}
		}
		QJniObject::callStaticMethod<void>(kProjectionAudioClass, "stop", "()V");
		blog(LOG_WARNING, "OBSAndroidPermissions: 无效的系统音频格式 %dHz×%d，Java=%s", (int)rate,
		     (int)ch, screenDescribe().toUtf8().constData());
		return false;
	}

	if (sample_rate)
		*sample_rate = (uint32_t)rate;
	if (channels)
		*channels = (uint32_t)ch;
	blog(LOG_INFO, "OBSAndroidPermissions[Android]: 系统音频采集已启动，采样率=%dHz，声道=%d",
	     (int)rate, (int)ch);
	return true;
}

static void screenStopAudio(void *param)
{
	(void)param;
	std::lock_guard<std::mutex> lifecycleLock(g_screenAudioLifecycleMutex);
	bool had = false;
	{
		std::lock_guard<std::mutex> lock(g_screenAudioMutex);
		had = (g_screenAudioCb != nullptr);
		g_screenAudioSessionId = 0;
		g_screenAudioCb = nullptr;
		g_screenAudioParam = nullptr;
	}
	QJniObject::callStaticMethod<void>(kProjectionAudioClass, "stop", "()V");
	if (had)
		blog(LOG_INFO, "OBSAndroidPermissions[Android]: 系统音频采集已停止，Android 状态=%s",
		     screenDescribe().toUtf8().constData());
}

static void screenCaptureError(void *, char *out, size_t size)
{
	const QJniObject error = QJniObject::callStaticObjectMethod(kProjectionClass, "captureError",
								"()Ljava/lang/String;");
	const QByteArray bytes = error.toString().toUtf8();
	if (size)
		snprintf(out, size, "%s", bytes.constData());
}

static void screenSetFrameRate(void *, uint32_t fps)
{
	QJniObject::callStaticMethod<void>(kProjectionClass, "setCaptureFrameRate", "(I)V", jint(fps));
}

static bool screenSetShowTouches(void *, bool enable)
{
	const QJniObject ctx = obsAndroidContext();
	if (!ctx.isValid())
		return false;
	return QJniObject::callStaticMethod<jboolean>(kProjectionClass, "setTouchCursorEnabled",
						      "(Landroid/content/Context;Z)Z", ctx.object<jobject>(),
						      jboolean(enable ? 1 : 0)) != 0;
}

static bool screenCanControlTouches(void *)
{
	const QJniObject ctx = obsAndroidContext();
	if (!ctx.isValid())
		return false;
	return QJniObject::callStaticMethod<jboolean>(kProjectionClass, "canControlTouchCursor",
						      "(Landroid/content/Context;)Z", ctx.object<jobject>()) != 0;
}

static int screenGetShowTouches(void *)
{
	const QJniObject ctx = obsAndroidContext();
	if (!ctx.isValid())
		return -1;
	return int(QJniObject::callStaticMethod<jint>(kProjectionClass, "getTouchCursorState",
						      "(Landroid/content/Context;)I", ctx.object<jobject>()));
}

static bool screenOpenDevSettings(void *)
{
	const QJniObject ctx = obsAndroidContext();
	if (!ctx.isValid())
		return false;
	return QJniObject::callStaticMethod<jboolean>(kProjectionClass, "openDeveloperOptions",
						      "(Landroid/content/Context;)Z", ctx.object<jobject>()) != 0;
}

static float screenGetRefreshRate(void *)
{
	const QJniObject ctx = obsAndroidContext();
	if (!ctx.isValid())
		return 0.0f;
	return float(QJniObject::callStaticMethod<jfloat>(kProjectionClass, "getDisplayRefreshRate",
							  "(Landroid/content/Context;)F", ctx.object<jobject>()));
}

static constexpr auto kScreenGpuClass = "com/obsproject/studio/ObsScreenGpuHost";
struct ScreenGpuHandle {
	QJniObject object;
	AndroidJniTextureTransform transform;
};
static void *screenGpuCreate(uint32_t texture, uint32_t width, uint32_t height, uint32_t dpi)
{
 const QJniObject context = obsAndroidContext();
 if (!context.isValid()) return nullptr;
 auto object = QJniObject::callStaticObjectMethod(kScreenGpuClass, "create",
  "(Landroid/content/Context;IIII)Lcom/obsproject/studio/ObsScreenGpuHost;",
  context.object<jobject>(), jint(texture), jint(width), jint(height), jint(dpi));
 if (!object.isValid()) return nullptr;
 return new ScreenGpuHandle{object};
}
static int screenGpuUpdate(void *ptr, float matrix[16])
{
	auto *h = static_cast<ScreenGpuHandle *>(ptr);
	return h->transform.update(h->object, matrix);
}
static void screenGpuDestroy(void *ptr)
{
 auto *h = static_cast<ScreenGpuHandle *>(ptr);
 h->object.callMethod<void>("close");
 delete h;
}
static const struct obs_android_screen_gpu_host kScreenGpuHost = {screenGpuCreate, screenGpuUpdate, screenGpuDestroy};

static void screenAudioProbeCb(const int16_t *, uint32_t, uint32_t, uint32_t, void *) {}

static const struct obs_android_screen_host kScreenHost = {
	nullptr,
	screenHasConsent,
	screenRequestConsent,
	screenReleaseConsent,
	screenDisplaySize,
	screenStartDisplay,
	screenStopDisplay,
	screenStartAudio,
	screenStopAudio,
	screenCaptureError,
	screenSetFrameRate,
	screenSetShowTouches,
	screenCanControlTouches,
	screenGetShowTouches,
	screenOpenDevSettings,
	screenGetRefreshRate,
};

void obsAndroidPermissionsRegisterScreenBus()
{
	static bool s_bus_registered = false;
	if (s_bus_registered)
		return;
	s_bus_registered = true;

	registerProjectionAudioNatives();
	obs_android_set_screen_host(&kScreenHost);
	obs_android_set_screen_gpu_host(&kScreenGpuHost);

	/* 启动自检：ready / has_consent / display_size / start_audio / stop_audio */
	uint32_t dw = 0, dh = 0, ddpi = 0;
	const bool sized = obs_android_screen_display_size(&dw, &dh, &ddpi);
	uint32_t arate = 0, ach = 0;
	const bool audio_up = obs_android_screen_start_audio(screenAudioProbeCb, nullptr, &arate, &ach);
	obs_android_screen_stop_audio();
	const QJniObject s = QJniObject::callStaticObjectMethod(kProjectionClass, "describe",
								"()Ljava/lang/String;");
	const QString line = QStringLiteral(
				     "屏幕采集回调已注册，ready=%1，投影已授权=%2，显示尺寸=%3 %4x%5@%6dpi，"
				     "无授权时系统音频启动结果=%7 %8Hz/%9声道。Android 状态=%10")
				     .arg(obs_android_screen_ready() ? 1 : 0)
				     .arg(obs_android_screen_has_consent() ? 1 : 0)
				     .arg(sized ? QStringLiteral("读取成功") : QStringLiteral("读取失败"))
				     .arg(dw)
				     .arg(dh)
				     .arg(ddpi)
				     .arg(audio_up ? QStringLiteral("已启动") : QStringLiteral("未启动"))
				     .arg(arate)
				     .arg(ach)
				     .arg(s.isValid() ? s.toString()
						      : QStringLiteral("无法读取屏幕采集状态"));
	blog(LOG_INFO, "OBSAndroidPermissions[Android]: %s", line.toUtf8().constData());
}

#endif // __ANDROID__
