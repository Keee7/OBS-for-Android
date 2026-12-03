/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidKeepAlive.hpp"

#ifdef __ANDROID__

#include <QJniEnvironment>
#include <QJniObject>
#include <utility/AndroidJniContext.hpp>

#include <mutex>
#include <cstring>

#include <obs.hpp>

/* Java 侧宿主（frontend/cmake/android/java/com/obsproject/studio/ObsForegroundService.java）
 * 全是 public static，和 ObsDisplayHost 一样只走 callStaticMethod。 */
static const char kServiceClass[] = "com/obsproject/studio/ObsForegroundService";

static QString callDescribe()
{
	const QJniObject s = QJniObject::callStaticObjectMethod(kServiceClass, "describe", "()Ljava/lang/String;");
	return s.isValid() ? s.toString() : QString();
}

/* 上一次递给 Java 的状态。前台服务只在"有没有输出在跑"这一维上开关，另加一个状态字符串
 * 只是给通知栏文案去重用的；真正的服务状态以 Java 侧 instance/计数器为准（describe 里能看到）。 */
static std::mutex g_keepAliveMutex;
static bool g_running = false;
static QString g_state;
static bool g_captureSynced = false;
static bool g_cameraActive = false;
static bool g_microphoneActive = false;
static bool g_screenOnSynced = false;
static bool g_screenOnActive = false;

struct CaptureSources {
	bool camera = false;
	bool microphone = false;
};

static bool collectCaptureSource(void *data, obs_source_t *source)
{
	auto *sources = static_cast<CaptureSources *>(data);
	if (!obs_source_active(source) || obs_source_removed(source))
		return true;
	const char *id = obs_source_get_id(source);
	if (id && strcmp(id, "android_camera_input") == 0)
		sources->camera = true;
	if (id && strcmp(id, "android_audio_input") == 0)
		sources->microphone = true;
	return !sources->camera || !sources->microphone;
}

void obsAndroidKeepAliveSetLocale(const char *locale)
{
	const QJniObject jloc = QJniObject::fromString(locale ? QString::fromUtf8(locale) : QString());
	QJniObject::callStaticMethod<void>(kServiceClass, "setAppLocale", "(Ljava/lang/String;)V",
					   jloc.object<jstring>());
}

static bool applyKeepAlive(bool running, const char *state, const CaptureSources &sources)
{
	bool needCaptureSync = false;
	{
		std::lock_guard<std::mutex> lk(g_keepAliveMutex);
		needCaptureSync = !g_captureSynced || sources.camera || sources.microphone ||
				  g_cameraActive || g_microphoneActive;
	}
	bool capture = false;
	if (needCaptureSync) {
		const QJniObject context = obsAndroidContext();
		if (context.isValid()) {
			capture = QJniObject::callStaticMethod<jboolean>(
				kServiceClass, "setCaptureSources", "(Landroid/content/Context;ZZ)Z",
				context.object<jobject>(), jboolean(sources.camera),
				jboolean(sources.microphone)) != 0;
			std::lock_guard<std::mutex> lk(g_keepAliveMutex);
			g_captureSynced = true;
			g_cameraActive = sources.camera;
			g_microphoneActive = sources.microphone;
		}
	}
	if (!running && capture)
		state = "capturing";
	running = running || capture;
	const QString what = state ? QString::fromUtf8(state) : QStringLiteral("running");
	QString jstatus;
	bool repeat = false;

	{
		std::lock_guard<std::mutex> lk(g_keepAliveMutex);
		if (!running && !g_running) {
			return true;
		}
		/* 3-5 看门狗每秒复核一次：状态没变就别再惊动 Java（重复 startForeground 会每秒重刷通知）。 */
		repeat = running && g_running && g_state == what;
	}

	if (repeat) {
		return true;
	}

	const QJniObject context = obsAndroidContext();
	if (!context.isValid()) {
		jstatus = obsAndroidKeepAliveStatus();
		blog(LOG_WARNING, "OBSAndroidKeepAlive: 无法获取 Context，当前状态: %s",
		     jstatus.toUtf8().constData());
		return false;
	}

	bool ok;
	if (running) {
		const QJniObject jwhat = QJniObject::fromString(what);
		ok = QJniObject::callStaticMethod<jboolean>(kServiceClass, "start",
							   "(Landroid/content/Context;Ljava/lang/String;)Z",
							   context.object<jobject>(), jwhat.object<jstring>()) != 0;
	} else {
		ok = QJniObject::callStaticMethod<jboolean>(kServiceClass, "stop", "(Landroid/content/Context;)Z",
							    context.object<jobject>()) != 0;
	}

	/* 成功之后才提交状态。失败时保留旧值，看门狗下一拍会重试 —— 先把 g_running 写成
	 * 目标值再调 Java 的话，失败的那次会被下一拍判成"已在跑"并直接短路，结果是一次
	 * startForeground 失败（通知权限被拒、OEM 限制）就永久没有前台服务，推流/录制
	 * 可以在后台被系统杀掉而不再有任何重试。 */
	if (ok) {
		std::lock_guard<std::mutex> lk(g_keepAliveMutex);
		g_running = running;
		g_state = what;
	}

	jstatus = obsAndroidKeepAliveStatus();
	const QString verb = running ? QStringLiteral("启动前台服务(%1)").arg(what) : QStringLiteral("停止前台服务");
	const QString line = QStringLiteral("%1%2：%3")
				     .arg(verb)
				     .arg(ok ? QStringLiteral("成功") : QStringLiteral("失败"))
				     .arg(jstatus);
	blog(ok ? LOG_INFO : LOG_WARNING, "OBSAndroidKeepAlive: %s", line.toUtf8().constData());
	return ok;
}

bool obsAndroidKeepAliveSetRunning(bool running, const char *state, bool &captureActive)
{
	CaptureSources sources;
	obs_enum_sources(collectCaptureSource, &sources);
	captureActive = sources.camera || sources.microphone;
	return applyKeepAlive(running, state, sources);
}

void obsAndroidKeepAliveShutdown()
{
	applyKeepAlive(false, "idle", {});
	obsAndroidKeepAliveSetScreenOn(false, false);
}

void obsAndroidKeepAliveSetScreenOn(bool enabled, bool outputActive, bool reapply)
{
	bool wantOn = false;
	if (enabled) {
		wantOn = outputActive;
		if (!wantOn) {
			wantOn = QJniObject::callStaticMethod<jboolean>(
					 "com/obsproject/studio/ObsProjectionHost", "projectionActive", "()Z") != 0;
		}
	}

	{
		std::lock_guard<std::mutex> lk(g_keepAliveMutex);
		if (!reapply && g_screenOnSynced && g_screenOnActive == wantOn)
			return;
	}

	const QJniObject act = obsAndroidActivity();
	if (!act.isValid())
		return;

	QJniObject::callStaticMethod<void>(kServiceClass, "setKeepScreenOn", "(Landroid/app/Activity;Z)V",
					   act.object<jobject>(), jboolean(wantOn));

	std::lock_guard<std::mutex> lk(g_keepAliveMutex);
	g_screenOnSynced = true;
	g_screenOnActive = wantOn;
}

QString obsAndroidKeepAliveStatus()
{
	const QString desc = callDescribe();
	if (!desc.isEmpty())
		return desc;
	/* describe() 调不到（类没进 APK / 静态方法没搜到）时至少把 native 侧的意图报出来，
	 * 与"服务在跑但 describe 返回空"是两回事。 */
	return QStringLiteral("Java 状态不可用（describe 返回空，native 期望状态 running=%1）").arg(g_running);
}

#endif // __ANDROID__
