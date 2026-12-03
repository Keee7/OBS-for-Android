/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "camera2-jni.h"

#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <obs-android.h>
#include <util/base.h>

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_TRACKED_SESSIONS 64

struct session_state_slot {
	int64_t id;
	enum camera2_session_state state;
};

static pthread_mutex_t jni_init_mx = PTHREAD_MUTEX_INITIALIZER;
static bool jni_initialized = false;
static bool jni_init_failed = false;
static bool state_cb_registered = false;
static jclass host_cls = NULL;
static jmethodID mid_list_cameras = NULL;
static jmethodID mid_get_modes = NULL;
static jmethodID mid_start = NULL;
static jmethodID mid_stop = NULL;
static jmethodID mid_get_state = NULL;
static jmethodID mid_last_error = NULL;
static jmethodID mid_set_zoom = NULL;
static jmethodID mid_surface_release = NULL;

static pthread_mutex_t state_mx = PTHREAD_MUTEX_INITIALIZER;
static struct session_state_slot state_slots[MAX_TRACKED_SESSIONS];

static void JNICALL native_on_session_state(JNIEnv *env, jclass cls, jlong session_id, jint state)
{
	(void)env;
	(void)cls;
	if (session_id <= 0)
		return;
	pthread_mutex_lock(&state_mx);
	int free_idx = -1;
	int oldest_idx = 0;
	for (int i = 0; i < MAX_TRACKED_SESSIONS; i++) {
		if (state_slots[i].id == session_id) {
			state_slots[i].state = (enum camera2_session_state)state;
			pthread_mutex_unlock(&state_mx);
			return;
		}
		if (state_slots[i].id <= 0 && free_idx < 0)
			free_idx = i;
		if (state_slots[i].id < state_slots[oldest_idx].id)
			oldest_idx = i;
	}
	const int slot = free_idx >= 0 ? free_idx : oldest_idx;
	state_slots[slot].id = session_id;
	state_slots[slot].state = (enum camera2_session_state)state;
	pthread_mutex_unlock(&state_mx);
}

static bool jni_clear_exception(JNIEnv *env)
{
	if (!env || !(*env)->ExceptionCheck(env))
		return false;
	(*env)->ExceptionDescribe(env);
	(*env)->ExceptionClear(env);
	return true;
}

static JNIEnv *attach_jni(bool *need_detach)
{
	*need_detach = false;
	JavaVM *vm = (JavaVM *)obs_android_get_java_vm();
	if (!vm)
		return NULL;

	JNIEnv *env = NULL;
	const jint st = (*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6);
	if (st == JNI_OK && env)
		return env;
	if (st != JNI_EDETACHED)
		return NULL;

	JavaVMAttachArgs args = {JNI_VERSION_1_6, "obs-camera2-jni", NULL};
	if ((*vm)->AttachCurrentThread(vm, &env, &args) != JNI_OK || !env)
		return NULL;
	*need_detach = true;
	return env;
}

static void detach_jni(bool need_detach)
{
	if (!need_detach)
		return;
	JavaVM *vm = (JavaVM *)obs_android_get_java_vm();
	if (vm)
		(*vm)->DetachCurrentThread(vm);
}

static bool ensure_jni_locked(JNIEnv *env)
{
	if (jni_initialized)
		return true;
	if (jni_init_failed)
		return false;

	jobject app_ctx = (jobject)obs_android_get_app_context();
	if (!app_ctx)
		return false;

	jclass ctx_cls = NULL;
	jobject loader = NULL;
	jclass loader_cls = NULL;
	jstring name_str = NULL;
	jclass local_cls = NULL;
	jclass surf_cls = NULL;

	ctx_cls = (*env)->GetObjectClass(env, app_ctx);
	if (!ctx_cls || jni_clear_exception(env))
		goto fail;

	jmethodID mid_get_cl = (*env)->GetMethodID(env, ctx_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
	if (!mid_get_cl || jni_clear_exception(env))
		goto fail;

	loader = (*env)->CallObjectMethod(env, app_ctx, mid_get_cl);
	if (!loader || jni_clear_exception(env))
		goto fail;

	loader_cls = (*env)->FindClass(env, "java/lang/ClassLoader");
	if (!loader_cls || jni_clear_exception(env))
		goto fail;

	jmethodID mid_load =
		(*env)->GetMethodID(env, loader_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
	if (!mid_load || jni_clear_exception(env))
		goto fail;

	name_str = (*env)->NewStringUTF(env, "com.obsproject.studio.ObsCameraHost");
	if (!name_str || jni_clear_exception(env))
		goto fail;

	local_cls = (jclass)(*env)->CallObjectMethod(env, loader, mid_load, name_str);
	if (!local_cls || jni_clear_exception(env))
		goto fail;

	mid_list_cameras = (*env)->GetStaticMethodID(env, local_cls, "listCameras",
						     "(Landroid/content/Context;)[Ljava/lang/String;");
	mid_get_modes = (*env)->GetStaticMethodID(env, local_cls, "getCameraModes",
						  "(Landroid/content/Context;Ljava/lang/String;)[I");
	mid_start = (*env)->GetStaticMethodID(
		env, local_cls, "start", "(Landroid/content/Context;Ljava/lang/String;Landroid/view/Surface;IIZZF)J");
	mid_stop = (*env)->GetStaticMethodID(env, local_cls, "stop", "(JLjava/lang/String;)V");
	mid_get_state = (*env)->GetStaticMethodID(env, local_cls, "getState", "(J)I");
	mid_last_error = (*env)->GetStaticMethodID(env, local_cls, "lastError", "(J)Ljava/lang/String;");
	mid_set_zoom = (*env)->GetStaticMethodID(env, local_cls, "setZoomRatio", "(JF)V");
	if (jni_clear_exception(env) || !mid_list_cameras || !mid_get_modes || !mid_start || !mid_stop ||
	    !mid_get_state || !mid_last_error || !mid_set_zoom)
		goto fail;

	surf_cls = (*env)->FindClass(env, "android/view/Surface");
	if (!surf_cls || jni_clear_exception(env))
		goto fail;
	mid_surface_release = (*env)->GetMethodID(env, surf_cls, "release", "()V");
	if (jni_clear_exception(env) || !mid_surface_release)
		goto fail;

	static const JNINativeMethod native_method = {
		"nativeOnSessionState", "(JI)V", (void *)native_on_session_state,
	};
	if ((*env)->RegisterNatives(env, local_cls, &native_method, 1) == JNI_OK) {
		state_cb_registered = true;
	} else {
		jni_clear_exception(env);
		state_cb_registered = false;
	}

	host_cls = (jclass)(*env)->NewGlobalRef(env, local_cls);
	if (!host_cls)
		goto fail;

	jni_initialized = true;
	blog(LOG_INFO, "android-camera: 直接 JNI 桥接 ObsCameraHost 就绪（nativeOnSessionState=%s）",
	     state_cb_registered ? "已注册" : "轮询回退");

cleanup:
	if (surf_cls)
		(*env)->DeleteLocalRef(env, surf_cls);
	if (local_cls)
		(*env)->DeleteLocalRef(env, local_cls);
	if (name_str)
		(*env)->DeleteLocalRef(env, name_str);
	if (loader_cls)
		(*env)->DeleteLocalRef(env, loader_cls);
	if (loader)
		(*env)->DeleteLocalRef(env, loader);
	if (ctx_cls)
		(*env)->DeleteLocalRef(env, ctx_cls);
	return jni_initialized;

fail:
	jni_init_failed = true;
	blog(LOG_ERROR, "android-camera: 直接 JNI 解析 ObsCameraHost 失败");
	goto cleanup;
}

static bool prepare_jni(JNIEnv **out_env, bool *need_detach, jobject *out_ctx)
{
	*out_ctx = (jobject)obs_android_get_app_context();
	if (!obs_android_get_java_vm() || !*out_ctx)
		return false;

	JNIEnv *env = attach_jni(need_detach);
	if (!env)
		return false;

	pthread_mutex_lock(&jni_init_mx);
	const bool ok = ensure_jni_locked(env);
	pthread_mutex_unlock(&jni_init_mx);
	if (!ok) {
		detach_jni(*need_detach);
		*need_detach = false;
		return false;
	}
	*out_env = env;
	return true;
}

bool camera2_jni_ready(void)
{
	JNIEnv *env = NULL;
	bool need_detach = false;
	jobject ctx = NULL;
	if (!prepare_jni(&env, &need_detach, &ctx))
		return false;
	detach_jni(need_detach);
	return true;
}

static float parse_ascii_float(const char *s, float fallback)
{
	if (!s || !*s)
		return fallback;
	bool neg = false;
	if (*s == '-') {
		neg = true;
		s++;
	} else if (*s == '+') {
		s++;
	}
	if (!isdigit((unsigned char)*s))
		return fallback;
	double val = 0.0;
	while (isdigit((unsigned char)*s)) {
		val = val * 10.0 + (*s - '0');
		s++;
	}
	if (*s == '.') {
		s++;
		double scale = 0.1;
		while (isdigit((unsigned char)*s)) {
			val += (*s - '0') * scale;
			scale *= 0.1;
			s++;
		}
	}
	return (float)(neg ? -val : val);
}

static bool parse_camera_line(const char *line, struct camera2_device_info *info)
{
	const char *fields[7];
	const char *p = line;
	for (int f = 0; f < 6; f++) {
		const char *tab = strchr(p, '\t');
		if (!tab)
			return false;
		fields[f] = p;
		p = tab + 1;
	}
	fields[6] = p;

	const size_t id_len = (size_t)(strchr(fields[0], '\t') - fields[0]);
	if (id_len == 0)
		return false;
	const size_t copy_len = id_len < CAMERA2_ID_LEN - 1 ? id_len : CAMERA2_ID_LEN - 1;
	memcpy(info->id, fields[0], copy_len);
	info->id[copy_len] = '\0';

	info->facing = (int32_t)strtol(fields[1], NULL, 10);
	info->orientation = (int32_t)strtol(fields[2], NULL, 10);
	info->focal_35mm = (int32_t)strtol(fields[3], NULL, 10);
	info->logical_multi = strtol(fields[4], NULL, 10) != 0;
	info->zoom_min = parse_ascii_float(fields[5], 1.0f);
	info->zoom_max = parse_ascii_float(fields[6], 1.0f);
	return true;
}

int camera2_jni_list_cameras(struct camera2_device_info *out, int max_cameras)
{
	if (!out || max_cameras <= 0)
		return -1;

	JNIEnv *env = NULL;
	bool need_detach = false;
	jobject ctx = NULL;
	if (!prepare_jni(&env, &need_detach, &ctx))
		return -1;

	memset(out, 0, sizeof(*out) * (size_t)max_cameras);
	int count = -1;
	jobjectArray arr = (jobjectArray)(*env)->CallStaticObjectMethod(env, host_cls, mid_list_cameras, ctx);
	if (jni_clear_exception(env) || !arr)
		goto out_detach;

	const jsize total = (*env)->GetArrayLength(env, arr);
	count = 0;
	for (jsize i = 0; i < total && count < max_cameras; i++) {
		jstring jentry = (jstring)(*env)->GetObjectArrayElement(env, arr, i);
		if (jni_clear_exception(env) || !jentry)
			continue;
		const char *utf = (*env)->GetStringUTFChars(env, jentry, NULL);
		if (utf) {
			if (parse_camera_line(utf, &out[count]))
				count++;
			(*env)->ReleaseStringUTFChars(env, jentry, utf);
		}
		(*env)->DeleteLocalRef(env, jentry);
	}
	(*env)->DeleteLocalRef(env, arr);

out_detach:
	detach_jni(need_detach);
	return count;
}

bool camera2_jni_get_modes(const char *camera_id, struct camera2_mode_table *out)
{
	if (!camera_id || !*camera_id || !out)
		return false;
	memset(out, 0, sizeof(*out));

	JNIEnv *env = NULL;
	bool need_detach = false;
	jobject ctx = NULL;
	if (!prepare_jni(&env, &need_detach, &ctx))
		return false;

	bool ok = false;
	jstring jid = (*env)->NewStringUTF(env, camera_id);
	jintArray arr = NULL;
	if (!jid || jni_clear_exception(env))
		goto out_cleanup;

	arr = (jintArray)(*env)->CallStaticObjectMethod(env, host_cls, mid_get_modes, ctx, jid);
	if (jni_clear_exception(env) || !arr)
		goto out_cleanup;

	const jsize len = (*env)->GetArrayLength(env, arr);
	if (len < 2)
		goto out_cleanup;

	jint *els = (*env)->GetIntArrayElements(env, arr, NULL);
	if (!els)
		goto out_cleanup;

	const int raw_modes = els[0];
	out->fps_is_session_key = els[1] != 0;
	if (raw_modes >= 0 && (int64_t)2 + (int64_t)raw_modes * 5 <= len) {
		out->num_modes = raw_modes < CAMERA2_MAX_MODES ? raw_modes : CAMERA2_MAX_MODES;
		for (int i = 0; i < out->num_modes; i++) {
			const int base = 2 + i * 5;
			out->modes[i].w = (int32_t)els[base + 0];
			out->modes[i].h = (int32_t)els[base + 1];
			out->modes[i].fps_lo = (int32_t)els[base + 2];
			out->modes[i].fps_hi = (int32_t)els[base + 3];
			out->modes[i].path_mask = (uint32_t)els[base + 4];
		}
		ok = true;
	}
	(*env)->ReleaseIntArrayElements(env, arr, els, JNI_ABORT);

out_cleanup:
	if (arr)
		(*env)->DeleteLocalRef(env, arr);
	if (jid)
		(*env)->DeleteLocalRef(env, jid);
	detach_jni(need_detach);
	return ok;
}

int64_t camera2_jni_start_session(const char *camera_id, void *native_window, int32_t fps_lo, int32_t fps_hi,
				  bool high_speed, bool fps_is_session_key, float zoom_ratio)
{
	if (!camera_id || !*camera_id || !native_window)
		return 0;

	JNIEnv *env = NULL;
	bool need_detach = false;
	jobject ctx = NULL;
	if (!prepare_jni(&env, &need_detach, &ctx))
		return 0;

	jobject surface = ANativeWindow_toSurface(env, (ANativeWindow *)native_window);
	if (!surface || jni_clear_exception(env)) {
		if (surface)
			(*env)->DeleteLocalRef(env, surface);
		detach_jni(need_detach);
		blog(LOG_WARNING, "android-camera: ANativeWindow_toSurface 返回空（window=%p）", native_window);
		return 0;
	}

	jstring jid = (*env)->NewStringUTF(env, camera_id);
	jlong sid = 0;
	if (jid && !jni_clear_exception(env)) {
		sid = (*env)->CallStaticLongMethod(env, host_cls, mid_start, ctx, jid, surface, (jint)fps_lo,
						   (jint)fps_hi, (jboolean)(high_speed ? JNI_TRUE : JNI_FALSE),
						   (jboolean)(fps_is_session_key ? JNI_TRUE : JNI_FALSE),
						   (jfloat)zoom_ratio);
		if (jni_clear_exception(env))
			sid = 0;
	}

	if (sid <= 0) {
		blog(LOG_WARNING, "android-camera: 相机启动被拒（id='%s' fps=%d-%d hs=%d）", camera_id,
		     (int)fps_lo, (int)fps_hi, (int)high_speed);
		(*env)->CallVoidMethod(env, surface, mid_surface_release);
		jni_clear_exception(env);
	}

	if (jid)
		(*env)->DeleteLocalRef(env, jid);
	(*env)->DeleteLocalRef(env, surface);
	detach_jni(need_detach);
	return (int64_t)sid;
}

void camera2_jni_stop_session(int64_t session_id, const char *reason)
{
	if (session_id <= 0)
		return;

	JNIEnv *env = NULL;
	bool need_detach = false;
	jobject ctx = NULL;
	if (prepare_jni(&env, &need_detach, &ctx)) {
		jstring why = (*env)->NewStringUTF(env, reason ? reason : "");
		if (why && !jni_clear_exception(env)) {
			(*env)->CallStaticVoidMethod(env, host_cls, mid_stop, (jlong)session_id, why);
			jni_clear_exception(env);
		}
		if (why)
			(*env)->DeleteLocalRef(env, why);
		detach_jni(need_detach);
	}

	pthread_mutex_lock(&state_mx);
	for (int i = 0; i < MAX_TRACKED_SESSIONS; i++) {
		if (state_slots[i].id == session_id) {
			state_slots[i].id = 0;
			state_slots[i].state = CAM_SESSION_STARTING;
			break;
		}
	}
	pthread_mutex_unlock(&state_mx);
}

enum camera2_session_state camera2_jni_get_session_state(int64_t session_id, char *err_buf, size_t err_sz)
{
	if (err_buf && err_sz > 0)
		err_buf[0] = '\0';
	if (session_id <= 0)
		return CAM_SESSION_RETRY;

	enum camera2_session_state state = CAM_SESSION_STARTING;
	bool found = false;
	if (state_cb_registered) {
		pthread_mutex_lock(&state_mx);
		for (int i = 0; i < MAX_TRACKED_SESSIONS; i++) {
			if (state_slots[i].id == session_id) {
				state = state_slots[i].state;
				found = true;
				break;
			}
		}
		pthread_mutex_unlock(&state_mx);
	}

	if (!state_cb_registered || !found) {
		JNIEnv *env = NULL;
		bool need_detach = false;
		jobject ctx = NULL;
		if (prepare_jni(&env, &need_detach, &ctx)) {
			const jint s = (*env)->CallStaticIntMethod(env, host_cls, mid_get_state, (jlong)session_id);
			if (!jni_clear_exception(env))
				state = (enum camera2_session_state)s;
			detach_jni(need_detach);
		}
	}

	if (state == CAM_SESSION_RETRY || state == CAM_SESSION_OUTPUT_FAILED) {
		JNIEnv *env = NULL;
		bool need_detach = false;
		jobject ctx = NULL;
		if (prepare_jni(&env, &need_detach, &ctx)) {
			jstring jerr = (jstring)(*env)->CallStaticObjectMethod(env, host_cls, mid_last_error,
									       (jlong)session_id);
			if (!jni_clear_exception(env) && jerr) {
				const char *utf = (*env)->GetStringUTFChars(env, jerr, NULL);
				if (utf) {
					if (err_buf && err_sz > 0) {
						snprintf(err_buf, err_sz, "%s", utf);
					}
					blog(LOG_WARNING, "android-camera: session#%lld 异步失败：%s",
					     (long long)session_id, utf);
					(*env)->ReleaseStringUTFChars(env, jerr, utf);
				}
				(*env)->DeleteLocalRef(env, jerr);
			}
			detach_jni(need_detach);
		}
	}
	return state;
}

void camera2_jni_set_zoom(int64_t session_id, float zoom_ratio)
{
	if (session_id <= 0 || zoom_ratio <= 0.0f)
		return;
	JNIEnv *env = NULL;
	bool need_detach = false;
	jobject ctx = NULL;
	if (!prepare_jni(&env, &need_detach, &ctx))
		return;
	(*env)->CallStaticVoidMethod(env, host_cls, mid_set_zoom, (jlong)session_id, (jfloat)zoom_ratio);
	jni_clear_exception(env);
	detach_jni(need_detach);
}
