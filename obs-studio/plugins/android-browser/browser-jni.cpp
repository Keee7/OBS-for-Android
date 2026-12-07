/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "browser-jni.h"
#include "../android-common/plugin-jni.hpp"

#include <android/native_window_jni.h>
#include <obs-module.h>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>

using android_jni::Env;
using android_jni::GlobalClass;

struct browser_host {
	jobject object = nullptr;
	jlong audio_sink = 0;
	~browser_host();
};

namespace {
struct AudioSink {
	browser_audio_cb callback;
	void *param;
};

// Tokens let native teardown disconnect the OBS source even if JNI is unavailable.
std::mutex sinks_mutex;
std::unordered_map<jlong, AudioSink> audio_sinks;
jlong next_audio_sink = 0;
std::mutex registration_mutex;
bool audio_registered = false;

jlong add_audio_sink(browser_audio_cb audio, void *param)
{
	std::lock_guard lock(sinks_mutex);
	const auto token = ++next_audio_sink;
	audio_sinks.emplace(token, AudioSink{audio, param});
	return token;
}

void JNICALL on_pcm(JNIEnv *env, jclass, jlong sink, jshortArray samples, jint frames, jint rate)
{
	constexpr jsize max_frames = 1024;
	if (!sink || !samples || frames <= 0 || frames > max_frames || rate < 8000 || rate > 192000 ||
	    env->GetArrayLength(samples) < frames * 2) {
		return;
	}

	jshort pcm[max_frames * 2];
	env->GetShortArrayRegion(samples, 0, frames * 2, pcm);
	if (env->ExceptionCheck()) {
		env->ExceptionClear();
		return;
	}
	std::lock_guard lock(sinks_mutex);
	if (const auto it = audio_sinks.find(sink); it != audio_sinks.end()) {
		it->second.callback(it->second.param, pcm, frames, rate);
	}
}

jmethodID method(const Env &env, jclass cls, const char *name, const char *sig, bool instance = true)
{
	if (!cls) {
		return nullptr;
	}
	const auto id = instance ? env->GetMethodID(cls, name, sig) : env->GetStaticMethodID(cls, name, sig);
	return env.failed() ? nullptr : id;
}

struct Methods {
	GlobalClass cls;
	jmethodID create, close, failed, reload, back, visible, touch, multi, right, wheel;
	jmethodID enable_pcm, release_surface = nullptr;

	explicit Methods(const Env &env)
		: cls(env, "com.obsproject.studio.ObsBrowserHost"),
		  create(method(env, cls.value, "create",
				"(Landroid/content/Context;Landroid/view/Surface;IILjava/lang/String;Ljava/lang/String;"
				"ZZJ)Lcom/obsproject/studio/ObsBrowserHost;",
				false)),
		  close(method(env, cls.value, "close", "()V")),
		  failed(method(env, cls.value, "hasFailed", "()Z")),
		  reload(method(env, cls.value, "reload", "()V")),
		  back(method(env, cls.value, "goBack", "()V")),
		  visible(method(env, cls.value, "setVisible", "(Z)V")),
		  touch(method(env, cls.value, "touch", "(III)V")),
		  multi(method(env, cls.value, "touchMulti", "(IIIII)V")),
		  right(method(env, cls.value, "rightClick", "(II)V")),
		  wheel(method(env, cls.value, "wheel", "(IIII)V")),
		  enable_pcm(method(env, cls.value, "setNativePcmEnabled", "(Z)V", false))
	{
		const auto surface_class = env->FindClass("android/view/Surface");
		if (!env.failed()) {
			release_surface = method(env, surface_class, "release", "()V");
		}
	}
};

const Methods &methods(const Env &env)
{
	static const Methods host(env);
	return host;
}

bool register_audio(const Env &env, const Methods &jni)
{
	std::lock_guard lock(registration_mutex);
	if (audio_registered) {
		return true;
	}
	if (!jni.enable_pcm) {
		return false;
	}
	const JNINativeMethod pcm = {"nativeOnPcm", "(J[SII)V", reinterpret_cast<void *>(on_pcm)};
	const jint result = env->RegisterNatives(jni.cls.value, &pcm, 1);
	if (env.failed() || result != JNI_OK) {
		return false;
	}
	env->CallStaticVoidMethod(jni.cls.value, jni.enable_pcm, jboolean(true));
	if (env.failed()) {
		env->UnregisterNatives(jni.cls.value);
		env.failed();
		return false;
	}
	audio_registered = true;
	return true;
}

jstring java_string(const Env &env, const char *utf8)
{
	// NewStringUTF expects modified UTF-8. User URLs and CSS use ordinary UTF-8.
	const auto len = static_cast<jsize>(std::strlen(utf8));
	const auto bytes = env->NewByteArray(len);
	const auto cls = env->FindClass("java/lang/String");
	if (env.failed() || !bytes || !cls) {
		return nullptr;
	}
	const auto ctor = method(env, cls, "<init>", "([BLjava/lang/String;)V");
	if (!ctor) {
		return nullptr;
	}
	if (len) {
		env->SetByteArrayRegion(bytes, 0, len, reinterpret_cast<const jbyte *>(utf8));
	}
	const auto charset = env->NewStringUTF("UTF-8");
	if (env.failed() || !charset) {
		return nullptr;
	}
	const auto result = static_cast<jstring>(env->NewObject(cls, ctor, bytes, charset));
	return env.failed() ? nullptr : result;
}

template<typename... Args> void call(browser_host *host, jmethodID Methods::*method_id, Args... args)
{
	Env env;
	if (!env) {
		return;
	}
	if (const auto id = methods(env).*method_id) {
		env->CallVoidMethod(host->object, id, args...);
	}
	env.failed();
}
} // namespace

browser_host::~browser_host()
{
	if (audio_sink) {
		std::lock_guard lock(sinks_mutex);
		audio_sinks.erase(audio_sink);
	}
}

void browser_jni_shutdown(void)
{
	std::lock_guard registration_lock(registration_mutex);
	if (!audio_registered) {
		return;
	}
	audio_registered = false;
	{
		std::lock_guard lock(sinks_mutex);
		audio_sinks.clear();
	}

	Env env;
	if (env.get()) {
		const auto &jni = methods(env);
		// Stop Java from entering the native function and wait for in-flight PCM.
		env->CallStaticVoidMethod(jni.cls.value, jni.enable_pcm, jboolean(false));
		if (!env.failed()) {
			const jint result = env->UnregisterNatives(jni.cls.value);
			if (!env.failed() && result == JNI_OK) {
				return;
			}
		}
	}
	blog(LOG_WARNING, "android-browser: could not unregister PCM from Java");
}

browser_host *browser_host_create(ANativeWindow *window, int width, int height, const char *url, const char *css,
				  bool desktop_mode, bool fit_width, browser_audio_cb audio, void *param)
{
	Env env(Env::Attachment::Thread);
	if (!env || !env.context()) {
		return nullptr;
	}
	const auto &jni = methods(env);
	if (!jni.create || !jni.close || !jni.failed || !jni.release_surface || (audio && !register_audio(env, jni))) {
		return nullptr;
	}
	const auto jurl = java_string(env, url);
	const auto jcss = java_string(env, css);
	if (!jurl || !jcss) {
		return nullptr;
	}
	auto host = std::make_unique<browser_host>();
	if (audio) {
		host->audio_sink = add_audio_sink(audio, param);
	}

	const auto surface = ANativeWindow_toSurface(env.get(), window);
	if (env.failed() || !surface) {
		return nullptr;
	}
	const auto object = env->CallStaticObjectMethod(jni.cls.value, jni.create, env.context(), surface, jint(width),
							jint(height), jurl, jcss, jboolean(desktop_mode),
							jboolean(fit_width), host->audio_sink);
	if (env.failed() || !object) {
		env->CallVoidMethod(surface, jni.release_surface);
		env.failed();
		return nullptr;
	}
	// Java owns the Surface once its host has been created.
	host->object = env->NewGlobalRef(object);
	if (env.failed() || !host->object) {
		env->CallVoidMethod(object, jni.close);
		env.failed();
		return nullptr;
	}
	return host.release();
}

void browser_host_destroy(browser_host *host)
{
	const auto object = host->object;
	delete host;

	Env env;
	// Closing and deleting the global reference do not require a local frame.
	if (!env.get()) {
		blog(LOG_WARNING, "android-browser: no JNI environment for WebView cleanup");
		return;
	}
	env->CallVoidMethod(object, methods(env).close);
	env.failed();
	env->DeleteGlobalRef(object);
}

bool browser_host_failed(browser_host *host)
{
	Env env(Env::Attachment::Thread);
	if (!env) {
		return true;
	}
	const auto failed = env->CallBooleanMethod(host->object, methods(env).failed);
	return env.failed() || failed;
}

void browser_host_reload(browser_host *host)
{
	call(host, &Methods::reload);
}

void browser_host_go_back(browser_host *host)
{
	call(host, &Methods::back);
}

void browser_host_set_visible(browser_host *host, bool visible)
{
	call(host, &Methods::visible, jboolean(visible));
}

void browser_host_touch(browser_host *host, int x, int y, int action)
{
	call(host, &Methods::touch, jint(x), jint(y), jint(action));
}

void browser_host_touch_multi(browser_host *host, int action, int x0, int y0, int x1, int y1)
{
	call(host, &Methods::multi, jint(action), jint(x0), jint(y0), jint(x1), jint(y1));
}

void browser_host_right_click(browser_host *host, int x, int y)
{
	call(host, &Methods::right, jint(x), jint(y));
}

void browser_host_wheel(browser_host *host, int x, int y, int dx, int dy)
{
	call(host, &Methods::wheel, jint(x), jint(y), jint(dx), jint(dy));
}
