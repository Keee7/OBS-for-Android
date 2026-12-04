/* SPDX-License-Identifier: GPL-2.0-or-later */
/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#include "obs-internal.h"
#include "obsconfig.h"

#include "obs-android.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/utsname.h>
#include <sys/system_properties.h>
#include <sys/sysinfo.h>
#include <inttypes.h>

/* Android 上没有 FHS 目录：APK 里的 assets 由 Java 层解包到应用私有目录后，
 * 必须在 obs_startup() 之前把该目录通过 OBS_ROOT_PATH 环境变量交给 libobs
 * （JNI 桥里 setenv() 即可）。约定布局：
 *
 *   $OBS_ROOT_PATH/lib/<abi>/            插件 .so（同时也是系统 linker 搜索路径）
 *   $OBS_ROOT_PATH/share/obs/obs-plugins/%module%/   插件资源
 *   $OBS_ROOT_PATH/share/libobs/         libobs 自带资源（effect、region.ini …）
 */

#define ROOT_PATH_ENV "OBS_ROOT_PATH"

const char *get_module_extension(void)
{
	return ".so";
}

static struct dstr root_path = {0};

static const char *get_root_path(void)
{
	if (root_path.len == 0) {
		const char *env = getenv(ROOT_PATH_ENV);
		if (env && env[0])
			dstr_copy(&root_path, env);
	}
	return root_path.len ? root_path.array : NULL;
}

char *find_libobs_data_file(const char *file)
{
	struct dstr output;
	dstr_init(&output);

	const char *root = get_root_path();
	if (root) {
		struct dstr path = {0};
		dstr_printf(&path, "%s/share/libobs/", root);

		bool found = check_path(file, path.array, &output);
		dstr_free(&path);

		if (found)
			return output.array;
	}

	if (check_path(file, OBS_DATA_PATH "/libobs/", &output))
		return output.array;

	dstr_free(&output);
	return NULL;
}

static void log_processor_cores(void)
{
	blog(LOG_INFO, "Physical Cores: %d, Logical Cores: %d", os_get_physical_cores(), os_get_logical_cores());
}

static void log_memory_info(void)
{
	struct sysinfo info;
	if (sysinfo(&info) < 0)
		return;

	blog(LOG_INFO, "Physical Memory: %" PRIu64 "MB Total, %" PRIu64 "MB Free",
	     (uint64_t)info.totalram * info.mem_unit / 1024 / 1024,
	     ((uint64_t)info.freeram + (uint64_t)info.bufferram) * info.mem_unit / 1024 / 1024);
}

static inline void log_property(const char *key, const char *label)
{
	char value[PROP_VALUE_MAX] = {0};
	if (__system_property_get(key, value) > 0 && value[0])
		blog(LOG_INFO, "%s: %s", label, value);
}

static void log_android_version(void)
{
	log_property("ro.build.version.release", "Android Version");
	log_property("ro.build.version.sdk", "Android SDK");
	log_property("ro.product.manufacturer", "Device Manufacturer");
	log_property("ro.product.model", "Device Model");
}

static void log_abi_info(void)
{
	/* 运行时的 ro.product.cpu.abi 可被模拟器改写，
	 * 因此 ABI 只能取编译期宏。 */
#if defined(__aarch64__)
	const char *abi = "arm64-v8a";
#elif defined(__arm__)
	const char *abi = "armeabi-v7a";
#elif defined(__x86_64__)
	const char *abi = "x86_64";
#elif defined(__i386__)
	const char *abi = "x86";
#else
	const char *abi = "unknown";
#endif
	blog(LOG_INFO, "Native ABI: %s", abi);
}

static void log_kernel_version(void)
{
	struct utsname info;
	if (uname(&info) < 0)
		return;

	blog(LOG_INFO, "Kernel Version: %s %s", info.sysname, info.release);
}

void log_system_info(void)
{
	log_android_version();
	log_abi_info();
	log_processor_cores();
	log_memory_info();
	log_kernel_version();
}

/* Android 没有桌面级的全局热键基础设施：快捷键只能在前台由 Java 层派发。
 * 这里提供空实现，让 obs_hotkey 的通用逻辑（保存/加载/上报）继续可用。 */
bool obs_hotkeys_platform_init(struct obs_core_hotkeys *hotkeys)
{
	UNUSED_PARAMETER(hotkeys);
	return true;
}

void obs_hotkeys_platform_free(struct obs_core_hotkeys *hotkeys)
{
	UNUSED_PARAMETER(hotkeys);
}

bool obs_hotkeys_platform_is_pressed(obs_hotkeys_platform_t *context, obs_key_t key)
{
	UNUSED_PARAMETER(context);
	UNUSED_PARAMETER(key);
	return false;
}

void obs_key_to_str(obs_key_t key, struct dstr *dstr)
{
	if (key == OBS_KEY_NONE)
		return;

	dstr_copy(dstr, obs_key_to_name(key));
}

obs_key_t obs_key_from_virtual_key(int sym)
{
	UNUSED_PARAMETER(sym);
	return OBS_KEY_NONE;
}

int obs_key_to_virtual_key(obs_key_t key)
{
	UNUSED_PARAMETER(key);
	return 0;
}

static inline void add_combo_key(obs_key_t key, struct dstr *str)
{
	struct dstr key_str = {0};

	obs_key_to_str(key, &key_str);

	if (!dstr_is_empty(&key_str)) {
		if (!dstr_is_empty(str)) {
			dstr_cat(str, " + ");
		}
		dstr_cat_dstr(str, &key_str);
	}

	dstr_free(&key_str);
}

void obs_key_combination_to_str(obs_key_combination_t combination, struct dstr *str)
{
	if ((combination.modifiers & INTERACT_CONTROL_KEY) != 0) {
		add_combo_key(OBS_KEY_CONTROL, str);
	}
	if ((combination.modifiers & INTERACT_COMMAND_KEY) != 0) {
		add_combo_key(OBS_KEY_META, str);
	}
	if ((combination.modifiers & INTERACT_ALT_KEY) != 0) {
		add_combo_key(OBS_KEY_ALT, str);
	}
	if ((combination.modifiers & INTERACT_SHIFT_KEY) != 0) {
		add_combo_key(OBS_KEY_SHIFT, str);
	}
	if (combination.key != OBS_KEY_NONE) {
		add_combo_key(combination.key, str);
	}
}

/* ------------------------------------------------------------------------- */
/* Android 无 root 的 USB 总线（见 obs-android.h 的说明）                      */
/* ------------------------------------------------------------------------- */

/* 注册只发生在 App 启动（obs_startup 之前/之后立刻）和退出时，读发生在视频线程与 UI
 * 线程。这里就是一个对齐指针的写/读，C 里等价于 relaxed store/load；真要插拔设备时
 * 变化的是 Java 侧的快照，不是这个指针，所以不加锁是安全的，加 os_mutex 反而要在
 * 每条包装函数的错误路径上解锁、更容易出错。 */
static const struct obs_android_usb_host *usb_host;
static pthread_mutex_t usb_events_mutex = PTHREAD_MUTEX_INITIALIZER;
static DARRAY(os_event_t *) usb_change_events;
static struct obs_android_usb_revisions usb_revisions;

void obs_android_usb_add_change_event(os_event_t *event)
{
	pthread_mutex_lock(&usb_events_mutex);
	if (da_find(usb_change_events, &event, 0) == DARRAY_INVALID)
		da_push_back(usb_change_events, &event);
	pthread_mutex_unlock(&usb_events_mutex);
}

void obs_android_usb_remove_change_event(os_event_t *event)
{
	pthread_mutex_lock(&usb_events_mutex);
	const size_t idx = da_find(usb_change_events, &event, 0);
	if (idx != DARRAY_INVALID)
		da_erase(usb_change_events, idx);
	if (!usb_change_events.num)
		da_free(usb_change_events);
	pthread_mutex_unlock(&usb_events_mutex);
}

void obs_android_usb_notify_change(enum obs_android_usb_change change)
{
	if ((unsigned)change >= OBS_ANDROID_USB_CHANGE_COUNT)
		return;
	pthread_mutex_lock(&usb_events_mutex);
	usb_revisions.value[change]++;
	for (size_t i = 0; i < usb_change_events.num; i++)
		os_event_signal(usb_change_events.array[i]);
	pthread_mutex_unlock(&usb_events_mutex);
}

struct obs_android_usb_revisions obs_android_usb_get_revisions(void)
{
	pthread_mutex_lock(&usb_events_mutex);
	const struct obs_android_usb_revisions revisions = usb_revisions;
	pthread_mutex_unlock(&usb_events_mutex);
	return revisions;
}

void obs_android_set_usb_host(const struct obs_android_usb_host *host)
{
	usb_host = host;
	blog(LOG_INFO, "obs-android: USB 宿主接口%s（回调%s）", host ? "已注册" : "已注销",
	     host ? "已就绪" : "未就绪");
}

bool obs_android_usb_ready(void)
{
	return usb_host != NULL;
}

enum obs_android_usb_presence obs_android_usb_device_presence(const char *name)
{
	const struct obs_android_usb_host *h = usb_host;
	if (!h || !h->get_presence || !name || !*name)
		return OBS_ANDROID_USB_UNKNOWN;
	return h->get_presence(h->param, name);
}

int obs_android_usb_enum_devices(struct obs_android_usb_device *out, int max)
{
	const struct obs_android_usb_host *h = usb_host;

	if (!h || !h->get_devices)
		return -1;
	if (!out || max <= 0)
		return -1;

	int n = h->get_devices(h->param, out, max);
	if (n < 0)
		return -1;
	if (n > max)
		n = max;

	/* 越界的名字/标签会被 Java 侧截断成非 NUL 结尾，这里兜一道底，免得调用方
	 * 拿着一个没有结尾的数组去 strlen。 */
	for (int i = 0; i < n; i++) {
		out[i].name[OBS_ANDROID_USB_NAME_LEN - 1] = 0;
		out[i].label[OBS_ANDROID_USB_LABEL_LEN - 1] = 0;
	}
	return n;
}

int obs_android_usb_request_permission(const char *name)
{
	const struct obs_android_usb_host *h = usb_host;

	if (!h || !h->request_permission || !name)
		return -1;
	return h->request_permission(h->param, name);
}

int obs_android_usb_open(const char *name)
{
	const struct obs_android_usb_host *h = usb_host;

	if (!h || !h->open_fd || !name)
		return -1;
	return h->open_fd(h->param, name);
}

void obs_android_usb_close(int fd)
{
	const struct obs_android_usb_host *h = usb_host;

	if (!h || !h->close_fd || fd < 0)
		return;
	h->close_fd(h->param, fd);
}

/* ------------------------------------------------------------------------- */
/* Android 音频输入设备总线（见 obs-android.h 的说明）                     */
/* ------------------------------------------------------------------------- */

/* 指针的读写与 USB 总线同一套取舍：注册只发生在 App 启动/退出，读发生在视频线程与
 * UI 线程，等价于 relaxed store/load；真正会变的"设备清单"在 Java 侧，不在这个指针里。 */
static const struct obs_android_audio_host *audio_host;

struct audio_route_callback_entry {
	obs_android_audio_route_cb cb;
	void *param;
};

static pthread_mutex_t audio_route_mtx = PTHREAD_MUTEX_INITIALIZER;
static DARRAY(struct audio_route_callback_entry) audio_route_callbacks = {0};
static volatile long audio_route_notify_seq = 0;

void obs_android_set_audio_host(const struct obs_android_audio_host *host)
{
	audio_host = host;
	blog(LOG_INFO, "obs-android: 音频宿主接口%s", host ? "已注册" : "已注销");
}

bool obs_android_audio_ready(void)
{
	return audio_host != NULL;
}

static int enum_audio_devices_with(int (*fn)(void *, struct obs_android_audio_device *, int), void *param,
				   struct obs_android_audio_device *out, int max)
{
	if (!fn || !out || max <= 0)
		return -1;

	int n = fn(param, out, max);
	if (n < 0)
		return -1;
	if (n > max)
		n = max;

	/* 字符串字段一律兜一道 NUL：宿主是 Java，截断行为不由 libobs 决定 */
	for (int i = 0; i < n; i++) {
		out[i].product[OBS_ANDROID_AUDIO_PRODUCT_LEN - 1] = 0;
		out[i].label[OBS_ANDROID_AUDIO_LABEL_LEN - 1] = 0;
	}
	return n;
}

int obs_android_audio_enum_devices(struct obs_android_audio_device *out, int max)
{
	const struct obs_android_audio_host *h = audio_host;
	return h ? enum_audio_devices_with(h->get_devices, h->param, out, max) : -1;
}

int obs_android_audio_enum_output_devices(struct obs_android_audio_device *out, int max)
{
	const struct obs_android_audio_host *h = audio_host;
	return h ? enum_audio_devices_with(h->get_output_devices, h->param, out, max) : -1;
}

int obs_android_audio_find_usb_input(const char *usb_device)
{
	const struct obs_android_audio_host *h = audio_host;
	return h && h->find_usb_input && usb_device && *usb_device ? h->find_usb_input(h->param, usb_device) : -1;
}

bool obs_android_audio_has_permission(void)
{
	const struct obs_android_audio_host *h = audio_host;

	if (!h || !h->has_capture_permission)
		return false;
	return h->has_capture_permission(h->param);
}

void obs_android_audio_notify_route_change(void)
{
	os_atomic_inc_long(&audio_route_notify_seq);
	pthread_mutex_lock(&audio_route_mtx);
	for (size_t i = 0; i < audio_route_callbacks.num; i++) {
		struct audio_route_callback_entry entry = audio_route_callbacks.array[i];
		if (entry.cb)
			entry.cb(entry.param);
	}
	pthread_mutex_unlock(&audio_route_mtx);
}

uint64_t obs_android_audio_route_revision(void)
{
	const uint64_t local_seq = (uint64_t)(unsigned long)os_atomic_load_long(&audio_route_notify_seq);
	const struct obs_android_audio_host *h = audio_host;
	const uint64_t host_seq = (h && h->get_route_revision) ? h->get_route_revision(h->param) : 0ULL;
	return local_seq + host_seq;
}

void obs_android_audio_add_route_callback(obs_android_audio_route_cb cb, void *param)
{
	if (!cb)
		return;
	pthread_mutex_lock(&audio_route_mtx);
	for (size_t i = 0; i < audio_route_callbacks.num; i++) {
		if (audio_route_callbacks.array[i].cb == cb && audio_route_callbacks.array[i].param == param) {
			pthread_mutex_unlock(&audio_route_mtx);
			return;
		}
	}
	struct audio_route_callback_entry *entry = da_push_back_new(audio_route_callbacks);
	entry->cb = cb;
	entry->param = param;
	pthread_mutex_unlock(&audio_route_mtx);
}

void obs_android_audio_remove_route_callback(obs_android_audio_route_cb cb, void *param)
{
	if (!cb)
		return;
	pthread_mutex_lock(&audio_route_mtx);
	for (size_t i = audio_route_callbacks.num; i > 0; i--) {
		size_t idx = i - 1;
		if (audio_route_callbacks.array[idx].cb == cb && audio_route_callbacks.array[idx].param == param)
			da_erase(audio_route_callbacks, idx);
	}
	pthread_mutex_unlock(&audio_route_mtx);
}

/* ------------------------------------------------------------------------- */
/* 内置摄像头的权限总线（见 obs-android.h 的说明）                          */
/* ------------------------------------------------------------------------- */

/* 指针读写与上面两条总线同一套取舍：注册只发生在 App 启动/退出，读发生在视频线程与 UI 线程，
 * 等价于 relaxed store/load。 */
static const struct obs_android_camera_host *camera_host;

void obs_android_set_camera_host(const struct obs_android_camera_host *host)
{
	camera_host = host;
	blog(LOG_INFO, "obs-android: 相机宿主接口%s", host ? "已注册" : "已注销");
}

bool obs_android_camera_ready(void)
{
	return camera_host != NULL;
}

bool obs_android_camera_has_permission(void)
{
	const struct obs_android_camera_host *h = camera_host;

	if (!h || !h->has_capture_permission)
		return false;
	return h->has_capture_permission(h->param);
}

int obs_android_camera_request_permission(void)
{
	const struct obs_android_camera_host *h = camera_host;

	if (!h || !h->request_permission)
		return -1;
	return h->request_permission(h->param);
}

/* 与上面两格的 fail-closed 相反：这里"问不到"返回 true。这一格的语义是"现在该不该松手"，
 * 默认值选"该采集"才不会把相机判死 —— 忘记接线（或不在 Android 上）时的最坏结果只是
 * 退后台不交还设备，而不是根本开不起来。 */
bool obs_android_camera_capture_allowed(void)
{
	const struct obs_android_camera_host *h = camera_host;

	if (!h || !h->capture_allowed)
		return true;
	return h->capture_allowed(h->param);
}

bool obs_android_camera_high_speed_ready(void)
{
	const struct obs_android_camera_host *h = camera_host;
	return h && h->start_high_speed && h->stop_high_speed;
}

int64_t obs_android_camera_start_high_speed(const char *camera_id, void *native_window, int32_t fps_lo, int32_t fps_hi)
{
	const struct obs_android_camera_host *h = camera_host;

	if (!h || !h->start_high_speed || !camera_id || !*camera_id || !native_window)
		return 0;
	return h->start_high_speed(h->param, camera_id, native_window, fps_lo, fps_hi);
}

void obs_android_camera_stop_high_speed(int64_t session_id, const char *reason)
{
	const struct obs_android_camera_host *h = camera_host;

	if (!h || !h->stop_high_speed || session_id <= 0)
		return;
	h->stop_high_speed(h->param, session_id, reason ? reason : "");
}

bool obs_android_camera_high_speed_failed(int64_t session_id)
{
	const struct obs_android_camera_host *h = camera_host;

	if (session_id <= 0)
		return true;
	if (!h || !h->high_speed_failed)
		return false;
	return h->high_speed_failed(h->param, session_id);
}

void obs_android_camera_set_high_speed_zoom(int64_t session_id, float zoom_ratio)
{
	const struct obs_android_camera_host *h = camera_host;

	if (!h || !h->set_high_speed_zoom || session_id <= 0 || zoom_ratio <= 0.0f)
		return;
	h->set_high_speed_zoom(h->param, session_id, zoom_ratio);
}

int obs_android_camera_get_high_speed_configs(const char *camera_id, int32_t *out_quads, int max_configs)
{
	const struct obs_android_camera_host *h = camera_host;

	if (!h || !h->get_high_speed_configs || !camera_id || !*camera_id || !out_quads || max_configs <= 0)
		return 0;
	int n = h->get_high_speed_configs(h->param, camera_id, out_quads, max_configs);
	if (n < 0)
		return 0;
	if (n > max_configs)
		n = max_configs;
	return n;
}

/* ------------------------------------------------------------------------- */
/* 屏幕采集同意状态总线（见 obs-android.h 的说明）                        */
/* ------------------------------------------------------------------------- */

/* 指针读写与前三条总线同一套取舍：注册只发生在 App 启动/退出，读发生在视频线程与 UI 线程，
 * 等价于 relaxed store/load。真正会变的是 Java 侧那个静态令牌字段，不在这个指针里。 */
static const struct obs_android_screen_host *screen_host;

void obs_android_set_screen_host(const struct obs_android_screen_host *host)
{
	screen_host = host;
	blog(LOG_INFO, "obs-android: 屏幕采集宿主接口%s", host ? "已注册" : "已注销");
}

bool obs_android_screen_ready(void)
{
	return screen_host != NULL;
}

/* fail-closed：总线没接线时答"没有令牌"。与相机那格 has_capture_permission 同向 ——
 * 这一格的后果是"要不要提示用户去同意"，答错的代价只是报不出人话，而不是把采集判死。
 * （与 capture_allowed 那一格的 fail-open 刻意相反，理由写在 obs-android.h 相机段里。） */
bool obs_android_screen_has_consent(void)
{
	const struct obs_android_screen_host *h = screen_host;

	if (!h || !h->has_consent)
		return false;
	return h->has_consent(h->param);
}

int obs_android_screen_request_consent(void)
{
	const struct obs_android_screen_host *h = screen_host;

	if (!h || !h->request_consent)
		return -1;
	return h->request_consent(h->param);
}

/* 没接线/没填这一格时静默返回：那种情况下手里本来就没有令牌，"交还"这个动作没有对象，
 * 也就没有可报的失败。收尾路径（源销毁、退出）跑在总线注销之后是正常次序。 */
void obs_android_screen_release_consent(void)
{
	const struct obs_android_screen_host *h = screen_host;

	if (!h || !h->release_consent)
		return;
	h->release_consent(h->param);
}

/* 未注册/未填一律返回 false 并把三个出参清 0 —— 这一格的失败后果是"照一个没问到的尺寸去建
 * AImageReader"，那会建出一块与屏幕不成比例的面，画面拉伸却没有任何报错。清 0 之后即便调用方
 * 忘了判返回值，也只会看到"尺寸不成立"这条更早、更响的失败。 */
bool obs_android_screen_display_size(uint32_t *width, uint32_t *height, uint32_t *dpi)
{
	const struct obs_android_screen_host *h = screen_host;

	if (width)
		*width = 0;
	if (height)
		*height = 0;
	if (dpi)
		*dpi = 0;

	if (!h || !h->display_size)
		return false;
	return h->display_size(h->param, width, height, dpi);
}

bool obs_android_screen_start_display(void *native_window)
{
	const struct obs_android_screen_host *h = screen_host;

	if (!h || !h->start_display)
		return false;
	return h->start_display(h->param, native_window);
}

/* 没有返回值：收面这件事只有"做了"和"本来就没在做"两种状态，都不需要告诉调用方。
 * 总线没接线时也直接返回 —— 注销总线（退出时）晚于源的 deactivate 是正常次序，
 * 反过来时这一格就是那条"收尾跑在注销之后"的实际路径。 */
void obs_android_screen_stop_display(void)
{
	const struct obs_android_screen_host *h = screen_host;

	if (!h || !h->stop_display)
		return;
	h->stop_display(h->param);
}

void obs_android_screen_capture_error(char *out, size_t size)
{
	if (!out || !size)
		return;
	out[0] = 0;
	const struct obs_android_screen_host *h = screen_host;
	if (h && h->capture_error)
		h->capture_error(h->param, out, size);
	out[size - 1] = 0;
}

void obs_android_screen_set_frame_rate(uint32_t fps)
{
	const struct obs_android_screen_host *h = screen_host;
	if (h && h->set_frame_rate)
		h->set_frame_rate(h->param, fps);
}

bool obs_android_screen_set_show_touches(bool enable)
{
	const struct obs_android_screen_host *h = screen_host;
	if (!h || !h->set_show_touches)
		return false;
	return h->set_show_touches(h->param, enable);
}

bool obs_android_screen_can_control_touches(void)
{
	const struct obs_android_screen_host *h = screen_host;
	if (!h || !h->can_control_touches)
		return false;
	return h->can_control_touches(h->param);
}

int obs_android_screen_get_show_touches(void)
{
	const struct obs_android_screen_host *h = screen_host;
	if (!h || !h->get_show_touches)
		return -1;
	return h->get_show_touches(h->param);
}

bool obs_android_screen_open_dev_settings(void)
{
	const struct obs_android_screen_host *h = screen_host;
	if (!h || !h->open_dev_settings)
		return false;
	return h->open_dev_settings(h->param);
}

float obs_android_screen_get_refresh_rate(void)
{
	const struct obs_android_screen_host *h = screen_host;
	if (!h || !h->get_refresh_rate)
		return 0.0f;
	return h->get_refresh_rate(h->param);
}

/* ---- 系统内录两格（Java 直推 PCM 给回调）。全部 fail-closed，理由写在 obs-android.h 那一段里。 ---- */

bool obs_android_screen_start_audio(obs_android_screen_audio_cb cb, void *cb_param, uint32_t *sample_rate,
				    uint32_t *channels)
{
	const struct obs_android_screen_host *h = screen_host;

	/* 与 display_size 同一规矩：先把出参清 0 再问。这两个数一旦报进 obs_source_audio 就是
	 * "变速/变调"级别的错，宁可让调用方看到 0 而判"起不来"。 */
	if (sample_rate)
		*sample_rate = 0;
	if (channels)
		*channels = 0;

	if (!cb || !h || !h->start_audio)
		return false;
	return h->start_audio(h->param, cb, cb_param, sample_rate, channels);
}

void obs_android_screen_stop_audio(void)
{
	const struct obs_android_screen_host *h = screen_host;

	if (!h || !h->stop_audio)
		return;
	h->stop_audio(h->param);
}

/* Browser host is registered before sources are loaded and unregistered after
 * all sources have been destroyed. The host table has static lifetime. */
static int (*storage_open)(const char *, const char *);
void obs_android_set_storage_open(int (*open_document)(const char *, const char *)) { storage_open = open_document; }
int obs_android_storage_open(const char *uri, const char *mode) { return storage_open ? storage_open(uri, mode) : -1; }

static bool (*storage_list)(const char *, obs_android_storage_entry_cb, void *);
void obs_android_set_storage_list(bool (*list_dir)(const char *, obs_android_storage_entry_cb, void *))
{
	storage_list = list_dir;
}
bool obs_android_storage_list(const char *uri, obs_android_storage_entry_cb cb, void *opaque)
{
	return storage_list ? storage_list(uri, cb, opaque) : false;
}

static bool (*replay_storage_create)(const char *, const char *, char **);
static bool (*replay_storage_finish)(const char *, bool);

void obs_android_set_replay_storage(bool (*create)(const char *, const char *, char **),
				    bool (*finish)(const char *, bool))
{
	replay_storage_create = create;
	replay_storage_finish = finish;
}

bool obs_android_create_replay_document(const char *directory, const char *name, char **uri)
{
	*uri = NULL;
	return replay_storage_create && replay_storage_create(directory, name, uri);
}

bool obs_android_finish_replay_document(const char *uri, bool publish)
{
	return replay_storage_finish && replay_storage_finish(uri, publish);
}

static const struct obs_android_browser_host *browser_host;
static obs_android_browser_create_with_audio_fn browser_audio_factory;
void obs_android_set_browser_host(const struct obs_android_browser_host *host) { browser_host = host; }
void *obs_android_browser_create(uint32_t texture, uint32_t width, uint32_t height, const char *url, const char *css,
				 bool transparent, bool reroute_audio, bool desktop_mode, bool fit_width)
{
 const struct obs_android_browser_host *h = browser_host;
 return h && h->create ? h->create(texture, width, height, url, css, transparent, reroute_audio, desktop_mode,
				   fit_width)
		       : NULL;
}
void obs_android_set_browser_audio_factory(obs_android_browser_create_with_audio_fn create)
{
	browser_audio_factory = create;
}

void *obs_android_browser_create_with_audio(uint32_t texture, uint32_t width, uint32_t height, const char *url,
					    const char *css, bool transparent, bool desktop_mode, bool fit_width,
					    obs_android_browser_audio_cb cb, void *param)
{
	if (cb && browser_audio_factory)
		return browser_audio_factory(texture, width, height, url, css, transparent, desktop_mode, fit_width,
					     cb, param);
	return obs_android_browser_create(texture, width, height, url, css, transparent, false, desktop_mode, fit_width);
}
int obs_android_browser_update(void *handle, float transform[16])
{
 const struct obs_android_browser_host *h = browser_host;
 return h && h->update && handle && transform ? h->update(handle, transform) : -1;
}
void *obs_android_browser_take_buffer(void *handle)
{
 const struct obs_android_browser_host *h = browser_host;
 return h && h->take_buffer && handle ? h->take_buffer(handle) : NULL;
}
void obs_android_browser_reload(void *handle)
{
 const struct obs_android_browser_host *h = browser_host;
 if (h && h->reload && handle) h->reload(handle);
}
void obs_android_browser_go_back(void *handle)
{
 const struct obs_android_browser_host *h = browser_host;
 if (h && h->go_back && handle) h->go_back(handle);
}
void obs_android_browser_destroy(void *handle)
{
 const struct obs_android_browser_host *h = browser_host;
 if (h && h->destroy && handle) h->destroy(handle);
}

void obs_android_browser_set_visible(void *handle, bool visible)
{
 const struct obs_android_browser_host *h = browser_host;
 if (h && h->set_visible && handle) h->set_visible(handle, visible);
}

void obs_android_browser_touch(void *handle, int x, int y, int action)
{
 const struct obs_android_browser_host *h = browser_host;
 if (h && h->touch && handle) h->touch(handle, x, y, action);
}
void obs_android_browser_touch_multi(void *handle, int action, int x0, int y0, int x1, int y1)
{
 const struct obs_android_browser_host *h = browser_host;
 if (h && h->touch_multi && handle) h->touch_multi(handle, action, x0, y0, x1, y1);
}
void obs_android_browser_right_click(void *handle, int x, int y)
{
 const struct obs_android_browser_host *h = browser_host;
 if (h && h->right_click && handle) h->right_click(handle, x, y);
}
void obs_android_browser_wheel(void *handle, int x, int y, int dx, int dy)
{
 const struct obs_android_browser_host *h = browser_host;
 if (h && h->wheel && handle) h->wheel(handle, x, y, dx, dy);
}
uint32_t obs_android_browser_read_audio(void *handle, int16_t *out, uint32_t max_frames, uint32_t *sample_rate,
					uint32_t *channels)
{
 if (sample_rate)
	 *sample_rate = 0;
 if (channels)
	 *channels = 0;
 const struct obs_android_browser_host *h = browser_host;
 if (!h || !h->read_audio || !handle || !out || max_frames == 0)
	 return 0;
 return h->read_audio(handle, out, max_frames, sample_rate, channels);
}

static const struct obs_android_screen_gpu_host *screen_gpu_host;
static void *android_java_vm;
static void *android_app_context;
void obs_android_set_java_vm(void *vm) { android_java_vm = vm; }
void *obs_android_get_java_vm(void) { return android_java_vm; }
void obs_android_set_app_context(void *app_context) { android_app_context = app_context; }
void *obs_android_get_app_context(void) { return android_app_context; }

void obs_android_set_screen_gpu_host(const struct obs_android_screen_gpu_host *host) { screen_gpu_host = host; }
void *obs_android_screen_gpu_create(uint32_t texture, uint32_t width, uint32_t height, uint32_t dpi)
{
 const struct obs_android_screen_gpu_host *h = screen_gpu_host;
 return h && h->create ? h->create(texture, width, height, dpi) : NULL;
}
int obs_android_screen_gpu_update(void *handle, float transform[16])
{
 const struct obs_android_screen_gpu_host *h = screen_gpu_host;
 return h && h->update ? h->update(handle, transform) : -1;
}
void obs_android_screen_gpu_destroy(void *handle)
{
 const struct obs_android_screen_gpu_host *h = screen_gpu_host;
 if (h && h->destroy) h->destroy(handle);
}

static const struct obs_android_ndi_host *ndi_host;
void obs_android_set_ndi_host(const struct obs_android_ndi_host *host)
{
	ndi_host = host;
}
bool obs_android_ndi_ready(void)
{
	return ndi_host != NULL;
}
bool obs_android_ndi_acquire_discovery(void)
{
	const struct obs_android_ndi_host *h = ndi_host;
	return h && h->acquire_discovery ? h->acquire_discovery(h->param) : false;
}
void obs_android_ndi_release_discovery(void)
{
	const struct obs_android_ndi_host *h = ndi_host;
	if (h && h->release_discovery)
		h->release_discovery(h->param);
}
int obs_android_ndi_enum_peers(struct obs_android_ndi_peer *out, int max)
{
	const struct obs_android_ndi_host *h = ndi_host;
	if (!h || !h->get_peers || !out || max <= 0)
		return 0;
	return h->get_peers(h->param, out, max);
}
bool obs_android_ndi_native_lib_dir(char *out, size_t size)
{
	if (!out || !size)
		return false;
	out[0] = '\0';
	const struct obs_android_ndi_host *h = ndi_host;
	if (!h || !h->get_native_lib_dir)
		return false;
	const bool ok = h->get_native_lib_dir(h->param, out, size);
	out[size - 1] = '\0';
	return ok && out[0] != '\0';
}
