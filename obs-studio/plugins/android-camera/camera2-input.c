/* SPDX-License-Identifier: GPL-2.0-or-later */
// 内置摄像头采集源（直接 JNI ↔ Java ObsCameraHost + AImageReader GPU/CPU 零拷贝管线）。
// 枚举、统一可执行模式表、常规/受限高速会话及实时变焦由插件经 camera2-jni 直接调用 Java 侧
// ObsCameraHost，libobs 仅保留权限与前后台状态总线。

/* AImageReader（自带专用回调线程）与 AImage（平面指针/行距/裁剪矩形/AHardwareBuffer）。 */
#include <media/NdkImageReader.h>
#include <media/NdkImage.h>
#include <media/NdkMediaError.h>
#include <android/data_space.h>
#include <android/hardware_buffer.h>
#include <dlfcn.h>
#include <unistd.h>

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include <pthread.h>

/* 回调上下文与 AImageReader 生命周期封装（与屏幕源共用）。 */
#include <android-locale.h>
#include <aimage-source.h>

#include <obs-module.h>
#include <graphics/graphics.h>
#include <graphics/math-defs.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h>

#include <obs-android.h>
#include "camera2-jni.h"

#define CAMERA_ID_LEN CAMERA2_ID_LEN
#define MAX_CAMERAS 16

/* CameraCharacteristics.LENS_FACING_* 标准枚举值。 */
#define CAM_FACING_FRONT 0
#define CAM_FACING_BACK 1
#define CAM_FACING_EXTERNAL 2

/* AImageReader 的缓冲数（>= 2 才能丢弃旧帧只留最新）。 */
#define MAX_IMAGES 4

/* 自动初始化/回退的默认目标分辨率与帧率（下拉框不提供“自动”长期态）。 */
#define CAP_MAX_WIDTH      1920
#define CAP_MAX_HEIGHT     1080
#define DEFAULT_TARGET_FPS 30

#define FRAME_STALL_NS (2000ULL * 1000000ULL)
#define GPU_HIDDEN_DRAIN_NS (500ULL * 1000000ULL)
#define RETRY_BACKOFF_MIN_MS 1000ULL
#define RETRY_BACKOFF_MAX_MS 5000ULL
#define CONFLICT_LEASE_RETRY_MS 30000ULL

struct camera2_info {
	char id[CAMERA_ID_LEN];
	char raw[CAMERA_ID_LEN];
	int facing;
	int orientation;
	int focal_35mm;
	bool logical_multi;
	float zoom_min;
	float zoom_max;
	uint32_t hdr_mask;
};

struct camera2_stream {
	struct android_image_source img;
	AImageReader *gpu_reader;
	ANativeWindow *gpu_window;
	bool gpu_mode;
	bool high_speed_mode;
	int64_t session_id;
	int32_t gpu_format;
	int32_t dynamic_range;

	int32_t width, height;
	int32_t fps_lo, fps_hi;
	uint32_t mode_path_mask;
	char camera_id[CAMERA_ID_LEN];
	float zoom_min, zoom_max;
	float zoom_applied;
};

struct camera2_source {
	obs_source_t *source;

	char camera_id[CAMERA_ID_LEN];
	volatile long color_space_pref;
	volatile long color_range_pref;
	volatile long gpu_passthrough_pref;
	volatile long dynamic_range_pref;
	volatile long hdr_disabled;
	volatile long high_speed_disabled;
	float zoom_ratio_pref;
	uint8_t *chroma;
	size_t chroma_capacity;

	int32_t cap_w_pref, cap_h_pref;
	int32_t fps_lo_pref, fps_hi_pref;

	int rotation;
	volatile long rotation_atomic;

	pthread_mutex_t mtx;

	/* GPU 零拷贝状态：锁序始终为 c->mtx -> c->gpu_mx；video_render / get_width / get_height
	 * 仅获取 gpu_mx，永不获取 c->mtx；obs_enter_graphics() 永不在持有 c->mtx 或 gpu_mx 时调用。 */
	pthread_mutex_t gpu_mx;
	gs_android_external_texture_t *gpu_external;
	gs_texture_t *gpu_image;
	uint32_t gpu_width;
	uint32_t gpu_height;
	uint32_t gpu_tex_width;
	uint32_t gpu_tex_height;
	enum gs_color_format gpu_tex_format;
	enum gs_android_external_color_mode gpu_color_mode;
	enum gs_color_space gpu_color_space;
	int32_t gpu_dynamic_range;
	bool gpu_hdr_logged;
	uint64_t gpu_last_render_ns;
	bool gpu_external_stale;
	volatile long gpu_active;
	volatile long gpu_received_frame;
	volatile long gpu_disabled;
	volatile long gpu_fallback_pending;
	volatile long cpu_width;
	volatile long cpu_height;

	struct camera2_stream s;

	_Atomic uint64_t frames_out;
	_Atomic uint64_t frames_dropped;

	volatile long frame_seq;
	long last_seq;
	uint64_t last_alive_ns;
	uint64_t next_retry_ns;
	uint64_t retry_ms;
	uint32_t stall_count;
	volatile long showing;
	volatile long active;
	volatile long waiting_conflict;
	long last_topology_gen;
	long open_topology_gen;
	bool last_attempt_active;
	bool last_allowed;
	bool session_configured;
	bool session_received_frame;

	pthread_mutex_t err_mtx;
	char last_error[512];
};

static volatile long g_camera_topology_gen = 0;

static void notify_camera_topology_changed(void)
{
	os_atomic_inc_long(&g_camera_topology_gen);
}

static bool source_is_active_priority(const struct camera2_source *c)
{
	return os_atomic_load_long(&c->active) != 0 || obs_source_active(c->source);
}

static void format_locale_args(char *out, size_t out_sz, const char *key, const char *const *args, size_t nargs)
{
	if (!out || out_sz == 0)
		return;
	struct dstr msg;
	obs_android_format_locale(&msg, obs_module_text(key), args, nargs);
	obs_android_copy_utf8(out, out_sz, msg.array ? msg.array : "");
	dstr_free(&msg);
}

static const char *facing_name(int facing)
{
	switch (facing) {
	case CAM_FACING_FRONT:
		return obs_module_text("Facing.Front");
	case CAM_FACING_BACK:
		return obs_module_text("Facing.Back");
	case CAM_FACING_EXTERNAL:
		return obs_module_text("Facing.External");
	default:
		return obs_module_text("Facing.Unknown");
	}
}

/* 相机 id 来自 Framework，是不受控输入：进日志/属性文本前先挡掉控制字符，
 * 否则一条日志能伪造出另一条（本项目对设备侧字符串的统一做法）。 */
static void scrub_id(char *dst, size_t dst_len, const char *src)
{
	size_t i = 0;
	for (; src && src[i] && i + 1 < dst_len; i++)
		dst[i] = (unsigned char) src[i] < 0x20 ? '?' : src[i];
	dst[i] = 0;
}

static const char *lens_kind_name(int focal_35mm)
{
	if (focal_35mm <= 18)
		return obs_module_text("Lens.UltraWide");
	if (focal_35mm <= 35)
		return obs_module_text("Lens.Wide");
	if (focal_35mm <= 65)
		return obs_module_text("Lens.Standard");
	return obs_module_text("Lens.Telephoto");
}

static float clamp_zoom_ratio(float zoom, float zmin, float zmax)
{
	if (zmin <= 0.0f || zmax <= 0.0f || zmax < zmin)
		return 1.0f;
	if (zoom < zmin)
		return zmin;
	if (zoom > zmax)
		return zmax;
	return zoom;
}

/* 通过 direct JNI 调用 ObsCameraHost 枚举设备并读取静态光学特性。返回台数，<0 表示枚举失败。 */
static int enum_cameras(struct camera2_info *out, int max)
{
	if (!out || max <= 0)
		return -1;
	const int cap = max < MAX_CAMERAS ? max : MAX_CAMERAS;
	struct camera2_device_info raw[MAX_CAMERAS];
	const int n = camera2_jni_list_cameras(raw, cap);
	if (n < 0) {
		blog(LOG_WARNING, "android-camera: 获取相机列表失败（ObsCameraHost JNI 不可用）");
		return -1;
	}
	for (int i = 0; i < n; i++) {
		struct camera2_info *c = &out[i];
		scrub_id(c->id, sizeof(c->id), raw[i].id);
		snprintf(c->raw, sizeof(c->raw), "%s", raw[i].id);
		c->facing = raw[i].facing;
		c->orientation = raw[i].orientation;
		c->focal_35mm = raw[i].focal_35mm;
		c->logical_multi = raw[i].logical_multi;
		c->zoom_min = raw[i].zoom_min;
		c->zoom_max = raw[i].zoom_max;
		c->hdr_mask = raw[i].hdr_mask;
		blog(LOG_INFO,
		     "android-camera: 相机[%d] id='%s'，%s（LENS_FACING=%d），等效=%dmm，多摄=%d，变焦=%.2fx-%.2fx，HDR=0x%x，传感器方向=%d°",
		     i, c->id, facing_name(c->facing), c->facing, c->focal_35mm, c->logical_multi ? 1 : 0,
		     c->zoom_min, c->zoom_max, (unsigned)c->hdr_mask, c->orientation);
	}
	return n;
}

static void log_camera_bus_state(const char *when)
{
	if (!obs_android_camera_ready()) {
		blog(LOG_WARNING,
		     "android-camera: %s 时相机权限宿主接口未注册（未调用 obs_android_set_camera_host），无法查询权限状态",
		     when);
		return;
	}
	blog(LOG_INFO, "android-camera: %s 时 CAMERA 权限=%s", when,
	     obs_android_camera_has_permission() ? "已授予" : "未授予");
}

/* ============================ c 腿：开设备、取帧、交回 ============================ */

static void set_error_text(struct camera2_source *c, const char *text)
{
	pthread_mutex_lock(&c->err_mtx);
	obs_android_copy_utf8(c->last_error, sizeof(c->last_error), text ? text : "");
	pthread_mutex_unlock(&c->err_mtx);
}

static void get_error_text(struct camera2_source *c, char *out, size_t out_sz)
{
	if (!out || out_sz == 0)
		return;
	pthread_mutex_lock(&c->err_mtx);
	obs_android_copy_utf8(out, out_sz, c->last_error);
	pthread_mutex_unlock(&c->err_mtx);
}

static void set_error_key(struct camera2_source *c, const char *key, const char *const *args, size_t nargs)
{
	char buf[512];
	format_locale_args(buf, sizeof(buf), key, args, nargs);
	set_error_text(c, buf);
}

static const char *dynamic_range_name(int32_t dr)
{
	switch (dr) {
	case CAM_DR_HLG10:
		return "HLG10";
	case CAM_DR_HDR10:
		return "HDR10";
	default:
		return "SDR";
	}
}

static bool camera_supports_dynamic_range(uint32_t hdr_mask, int32_t dr)
{
	if (dr == CAM_DR_HLG10)
		return (hdr_mask & CAM_HDR_HLG10) != 0;
	if (dr == CAM_DR_HDR10)
		return (hdr_mask & CAM_HDR_HDR10) != 0;
	return true;
}

static int32_t resolve_dynamic_range(const struct camera2_source *c, uint32_t hdr_mask, bool gpu_allowed,
				     int32_t pref_dr)
{
	if (!gpu_allowed || pref_dr == CAM_DR_SDR)
		return CAM_DR_SDR;
	if (c && os_atomic_load_long(&c->hdr_disabled))
		return CAM_DR_SDR;
	if (!camera_supports_dynamic_range(hdr_mask, pref_dr))
		return CAM_DR_SDR;
	return pref_dr;
}

static uint32_t compute_allowed_path_mask(bool gpu_allowed, bool allow_high_speed)
{
	uint32_t mask = CAM_PATH_CPU_YUV;
	if (gpu_allowed) {
		mask |= CAM_PATH_GPU_PRIVATE | CAM_PATH_GPU_YUV;
		if (allow_high_speed)
			mask |= CAM_PATH_HIGH_SPEED;
	}
	return mask;
}

static uint32_t pick_preferred_path(uint32_t avail_mask)
{
	if (avail_mask & CAM_PATH_GPU_PRIVATE)
		return CAM_PATH_GPU_PRIVATE;
	if (avail_mask & CAM_PATH_GPU_YUV)
		return CAM_PATH_GPU_YUV;
	if (avail_mask & CAM_PATH_HIGH_SPEED)
		return CAM_PATH_HIGH_SPEED;
	if (avail_mask & CAM_PATH_CPU_YUV)
		return CAM_PATH_CPU_YUV;
	return 0;
}

static bool read_camera_modes(const struct camera2_info *cam, struct camera2_mode_table *tbl)
{
	memset(tbl, 0, sizeof(*tbl));
	if (!cam || !cam->raw[0])
		return false;

	if (!camera2_jni_get_modes(cam->raw, tbl)) {
		blog(LOG_WARNING, "android-camera: 无法读取相机 '%s' 的统一模式表", cam->id);
		return false;
	}

	int num_sizes = 0, num_priv = 0, num_yuv = 0, num_hs = 0;
	int32_t max_w = 0, max_h = 0;
	for (int i = 0; i < tbl->num_modes; i++) {
		const struct camera2_mode *m = &tbl->modes[i];
		if (i == 0 || m->w != tbl->modes[i - 1].w || m->h != tbl->modes[i - 1].h) {
			num_sizes++;
			if ((int64_t)m->w * m->h > (int64_t)max_w * max_h) {
				max_w = m->w;
				max_h = m->h;
			}
		}
		if (m->path_mask & CAM_PATH_GPU_PRIVATE)
			num_priv++;
		if (m->path_mask & (CAM_PATH_GPU_YUV | CAM_PATH_CPU_YUV))
			num_yuv++;
		if (m->path_mask & CAM_PATH_HIGH_SPEED)
			num_hs++;
	}

	blog(LOG_INFO,
	     "android-camera: 相机 '%s' 支持 %d 种分辨率（最大 %dx%d）、%d 条可执行模式"
	     "（PRIVATE=%d，YUV=%d，高速=%d），AE_TARGET_FPS_RANGE %s会话参数",
	     cam->id, num_sizes, (int)max_w, (int)max_h, tbl->num_modes, num_priv, num_yuv, num_hs,
	     tbl->fps_is_session_key ? "支持" : "不支持");
	return true;
}

struct camera2_resolved_mode {
	int32_t width, height;
	int32_t fps_lo, fps_hi;
	uint32_t active_path;
	uint32_t avail_mask;
	uint32_t mode_mask;
	bool size_fallback;
	bool fps_fallback;
};

static bool mode_beats(const struct camera2_mode *a, uint32_t avail_a, const struct camera2_mode *b, uint32_t avail_b,
		       bool compare_size)
{
	const bool a_meets = a->fps_hi >= DEFAULT_TARGET_FPS;
	const bool b_meets = b->fps_hi >= DEFAULT_TARGET_FPS;
	if (a_meets != b_meets)
		return a_meets;

	if (compare_size) {
		const bool a_1080 = a->w == CAP_MAX_WIDTH && a->h == CAP_MAX_HEIGHT;
		const bool b_1080 = b->w == CAP_MAX_WIDTH && b->h == CAP_MAX_HEIGHT;
		if (a_1080 != b_1080)
			return a_1080;

		const bool a_cap = a->w <= CAP_MAX_WIDTH && a->h <= CAP_MAX_HEIGHT;
		const bool b_cap = b->w <= CAP_MAX_WIDTH && b->h <= CAP_MAX_HEIGHT;
		if (a_cap != b_cap)
			return a_cap;

		const int64_t area_a = (int64_t)a->w * (int64_t)a->h;
		const int64_t area_b = (int64_t)b->w * (int64_t)b->h;
		if (area_a != area_b)
			return area_a > area_b;
		if (a->w != b->w)
			return a->w > b->w;
	}

	const bool a_reg = (avail_a & (CAM_PATH_GPU_PRIVATE | CAM_PATH_GPU_YUV | CAM_PATH_CPU_YUV)) != 0;
	const bool b_reg = (avail_b & (CAM_PATH_GPU_PRIVATE | CAM_PATH_GPU_YUV | CAM_PATH_CPU_YUV)) != 0;
	const bool a_fixed = a->fps_hi > 0 && a->fps_lo == a->fps_hi;
	const bool b_fixed = b->fps_hi > 0 && b->fps_lo == b->fps_hi;

	if (a_meets) {
		/* 同满足默认目标帧率（30fps）时：优先普通会话 -> 最贴近 30fps -> 固定帧率 -> 更高下限 */
		if (a_reg != b_reg)
			return a_reg;
		if (a->fps_hi != b->fps_hi)
			return a->fps_hi < b->fps_hi;
		if (a_fixed != b_fixed)
			return a_fixed;
		if (a->fps_lo != b->fps_lo)
			return a->fps_lo > b->fps_lo;
	} else {
		/* 未达到 30fps 时：优先更高上限帧率 -> 固定帧率 -> 更高下限 -> 普通会话 */
		if (a->fps_hi != b->fps_hi)
			return a->fps_hi > b->fps_hi;
		if (a_fixed != b_fixed)
			return a_fixed;
		if (a->fps_lo != b->fps_lo)
			return a->fps_lo > b->fps_lo;
		if (a_reg != b_reg)
			return a_reg;
	}

	return pick_preferred_path(avail_a) < pick_preferred_path(avail_b);
}

static int pick_best_mode_index(const struct camera2_mode_table *tbl, uint32_t allowed_mask, int32_t filter_w,
				int32_t filter_h)
{
	int best = -1;
	uint32_t best_avail = 0;
	const bool compare_size = (filter_w <= 0 || filter_h <= 0);
	for (int i = 0; i < tbl->num_modes; i++) {
		const struct camera2_mode *m = &tbl->modes[i];
		if (filter_w > 0 && filter_h > 0 && (m->w != filter_w || m->h != filter_h))
			continue;
		const uint32_t avail = m->path_mask & allowed_mask;
		if (!avail)
			continue;
		if (best < 0 || mode_beats(m, avail, &tbl->modes[best], best_avail, compare_size)) {
			best = i;
			best_avail = avail;
		}
	}
	return best;
}

static struct camera2_resolved_mode resolve_capture_mode(const struct camera2_mode_table *tbl, uint32_t allowed_mask,
							 int32_t want_w, int32_t want_h, int32_t want_lo,
							 int32_t want_hi)
{
	struct camera2_resolved_mode out = {0};
	const int fallback_idx = pick_best_mode_index(tbl, allowed_mask, 0, 0);
	if (fallback_idx < 0)
		return out;

	const bool explicit_size = want_w > 0 && want_h > 0;
	bool has_req_size = false;
	if (explicit_size) {
		for (int i = 0; i < tbl->num_modes; i++) {
			const struct camera2_mode *m = &tbl->modes[i];
			if (m->w == want_w && m->h == want_h && (m->path_mask & allowed_mask) != 0) {
				has_req_size = true;
				break;
			}
		}
	}
	const int32_t eff_w = has_req_size ? want_w : tbl->modes[fallback_idx].w;
	const int32_t eff_h = has_req_size ? want_h : tbl->modes[fallback_idx].h;
	out.size_fallback = explicit_size && !has_req_size;

	int chosen_idx = -1;
	const bool explicit_fps = want_lo > 0 && want_hi > 0;
	if (explicit_fps) {
		for (int i = 0; i < tbl->num_modes; i++) {
			const struct camera2_mode *m = &tbl->modes[i];
			if (m->w == eff_w && m->h == eff_h && m->fps_lo == want_lo && m->fps_hi == want_hi &&
			    (m->path_mask & allowed_mask) != 0) {
				chosen_idx = i;
				break;
			}
		}
	}
	if (chosen_idx < 0) {
		out.fps_fallback = explicit_fps;
		chosen_idx = pick_best_mode_index(tbl, allowed_mask, eff_w, eff_h);
	}
	if (chosen_idx < 0)
		chosen_idx = fallback_idx;

	const struct camera2_mode *chosen = &tbl->modes[chosen_idx];
	out.width = chosen->w;
	out.height = chosen->h;
	out.fps_lo = chosen->fps_lo;
	out.fps_hi = chosen->fps_hi;
	out.avail_mask = chosen->path_mask & allowed_mask;
	out.mode_mask = chosen->path_mask;
	out.active_path = pick_preferred_path(out.avail_mask);
	return out;
}

/* 确定要打开的摄像头。设置中保存的是经过清洗的 id（属性下拉值），
 * 需与枚举列表中的 id 匹配后取对应的原始 id 打开设备，避免传入无效或不受控字符串。 */
static bool choose_camera(const char *camera_id, struct camera2_info *out, struct camera2_source *capture)
{
	struct camera2_info cams[MAX_CAMERAS];
	const int n = enum_cameras(cams, MAX_CAMERAS);
	if (n <= 0) {
		if (capture)
			set_error_key(capture, "Err.NoCameras", NULL, 0);
		return false;
	}

	if (camera_id[0]) {
		for (int i = 0; i < n; i++) {
			if (strcmp(cams[i].id, camera_id) == 0) {
				*out = cams[i];
				return true;
			}
		}
		if (capture)
			blog(LOG_WARNING, "android-camera: 配置的相机 '%s' 不在当前相机列表中，将回退到默认后置主摄", camera_id);
	}

	for (int i = 0; i < n; i++) {
		if (cams[i].facing == CAM_FACING_BACK) {
			*out = cams[i];
			return true;
		}
	}

	if (capture)
		blog(LOG_WARNING, "android-camera: 未找到后置相机，已回退到首台相机 '%s'", cams[0].id);
	*out = cams[0];
	return true;
}

static void drop_frame(struct camera2_source *c, const char *why, int32_t v1, int32_t v2)
{
	const uint64_t dropped = atomic_fetch_add(&c->frames_dropped, 1) + 1;
	if (dropped <= 5)
		blog(LOG_WARNING, "android-camera: 丢帧：%s（%d,%d）", why, (int) v1, (int) v2);
}

/* 扫一个平面（或平面里的一路色度）的 min/max/avg。px 是 pixelStride：Y 与平面式色度取 1，
 * 交织 UV 里取 2（U 在偶字节、V 在奇字节，起点差 1）。
 * 这件事只为一条判据服务：预览全黑时，"设备给的就是纯色帧"和"我们把有内容的帧转换错了"
 * 在日志里长得一模一样，只能靠字节统计分开 —— 前者 Y 的 min==max，后者 Y 有分布而画面仍黑。
 * 只在打里程碑日志的那几帧跑。 */
static void scan_plane(const uint8_t *p, int32_t row, int32_t w, int32_t h, int32_t px, uint8_t *mn, uint8_t *mx,
		       double *avg)
{
	uint8_t lo = 255, hi = 0;
	unsigned long long sum = 0;
	unsigned long long n = 0;

	for (int32_t r = 0; r < h; r++) {
		const uint8_t *q = p + (size_t) r * (size_t) row;
		for (int32_t x = 0; x < w; x++) {
			const uint8_t v = q[(size_t) x * (size_t) px];
			if (v < lo)
				lo = v;
			if (v > hi)
				hi = v;
			sum += v;
			n++;
		}
	}
	*mn = lo;
	*mx = hi;
	*avg = n ? (double) sum / (double) n : 0.0;
}

/* AImage plane lengths can stop at the last sample without including row padding. */
static bool crop_plane(int length, int row_stride, int pixel_stride, int left, int top, int width, int height,
		       size_t *offset)
{
	if (length <= 0 || row_stride <= 0 || pixel_stride <= 0 || left < 0 || top < 0 || width <= 0 || height <= 0)
		return false;

	const uint64_t column = (uint64_t)left * pixel_stride;
	const uint64_t row_end = column + (uint64_t)(width - 1) * pixel_stride + 1;
	const uint64_t last_end = ((uint64_t)top + height - 1) * row_stride + row_end;
	if (row_end > (uint64_t)row_stride || last_end > (uint64_t)length)
		return false;

	if (offset)
		*offset = (size_t)((uint64_t)top * row_stride + column);
	return true;
}

enum camera2_chroma_layout {
	CAMERA2_CHROMA_PLANAR,
	CAMERA2_CHROMA_NV12,
	CAMERA2_CHROMA_NV21,
	CAMERA2_CHROMA_STRIDED,
};

static const char *const camera2_chroma_layout_names[] = {
	[CAMERA2_CHROMA_PLANAR] = "planar",
	[CAMERA2_CHROMA_NV12] = "NV12",
	[CAMERA2_CHROMA_NV21] = "NV21",
	[CAMERA2_CHROMA_STRIDED] = "strided U/V",
};

static enum camera2_chroma_layout camera2_chroma_layout(const uint8_t *u, const uint8_t *v, size_t u_size,
							 size_t v_size, int u_row, int v_row, int u_px, int v_px)
{
	if (u_px == 1 && v_px == 1)
		return CAMERA2_CHROMA_PLANAR;
	if (u_px != 2 || v_px != 2 || u_row != v_row)
		return CAMERA2_CHROMA_STRIDED;

	/* AImage planes 1 and 2 are Cb and Cr. A shared interleaved row has
	 * overlapping views one byte apart. Pixel stride 2 alone is ambiguous. */
	const uintptr_t u_addr = (uintptr_t)u;
	const uintptr_t v_addr = (uintptr_t)v;
	if (v_addr > u_addr && v_addr - u_addr == 1 && u_size > 1)
		return CAMERA2_CHROMA_NV12;
	if (u_addr > v_addr && u_addr - v_addr == 1 && v_size > 1)
		return CAMERA2_CHROMA_NV21;
	return CAMERA2_CHROMA_STRIDED;
}

static void pack_uv(uint8_t *dst, const uint8_t *u, const uint8_t *v, int u_row, int v_row, int u_px, int v_px,
		    int width, int height)
{
	for (int row = 0; row < height; row++) {
		for (int col = 0; col < width; col++) {
			dst[2 * col] = u[col * u_px];
			dst[2 * col + 1] = v[col * v_px];
		}
		dst += 2 * width;
		if (row + 1 < height) {
			u += u_row;
			v += v_row;
		}
	}
}

static media_status_t (*get_image_dataspace)(const AImage *, int32_t *);
static pthread_once_t image_dataspace_once = PTHREAD_ONCE_INIT;

static void load_image_dataspace(void)
{
	/* AImage_getDataSpace was introduced in API 34. */
	get_image_dataspace = (media_status_t(*)(const AImage *, int32_t *))dlsym(RTLD_DEFAULT, "AImage_getDataSpace");
}

static void camera2_frame_color(int32_t dataspace, enum video_colorspace *cs, enum video_range_type *range)
{
	/* Camera2 defaults to JFIF (Rec. 601 matrix, full range) for YUV_420_888. */
	if (*cs == VIDEO_CS_DEFAULT)
		*cs = (dataspace & ADATASPACE_STANDARD_MASK) == ADATASPACE_STANDARD_BT709 ? VIDEO_CS_709 : VIDEO_CS_601;
	if (*range == VIDEO_RANGE_DEFAULT)
		*range = (dataspace & ADATASPACE_RANGE_MASK) == ADATASPACE_RANGE_LIMITED ? VIDEO_RANGE_PARTIAL
										     : VIDEO_RANGE_FULL;
}

static void push_frame(struct camera2_source *c, obs_source_t *src, AImage *image)
{
	struct obs_source_frame out = {0};
	int32_t fw = 0, fh = 0, planes = 0;
	int32_t y_row = 0, u_row = 0, v_row = 0, u_px = 0, v_px = 0;
	uint8_t *y = NULL, *u = NULL, *v = NULL;
	int y_len = 0, u_len = 0, v_len = 0;
	AImageCropRect crop = {0};

	bool meta_ok = (AImage_getWidth(image, &fw) == AMEDIA_OK) && (AImage_getHeight(image, &fh) == AMEDIA_OK) &&
		       (AImage_getNumberOfPlanes(image, &planes) == AMEDIA_OK) && (AImage_getCropRect(image, &crop) == AMEDIA_OK) &&
		       (AImage_getPlaneData(image, 0, &y, &y_len) == AMEDIA_OK) &&
		       (AImage_getPlaneRowStride(image, 0, &y_row) == AMEDIA_OK) &&
		       (AImage_getPlaneData(image, 1, &u, &u_len) == AMEDIA_OK) &&
		       (AImage_getPlaneRowStride(image, 1, &u_row) == AMEDIA_OK) &&
		       (AImage_getPlanePixelStride(image, 1, &u_px) == AMEDIA_OK) &&
		       (AImage_getPlaneData(image, 2, &v, &v_len) == AMEDIA_OK) &&
		       (AImage_getPlaneRowStride(image, 2, &v_row) == AMEDIA_OK) &&
		       (AImage_getPlanePixelStride(image, 2, &v_px) == AMEDIA_OK);
	if (!meta_ok || planes != 3 || fw <= 0 || fh <= 0 || !y || !u || !v) {
		drop_frame(c, "读 AImage 元数据失败或平面数不是 3", fw, planes);
		return;
	}

	/* 裁剪矩形夹进真实尺寸，并保证宽高为偶（YUV 4:2:0 + libobs 的 NV12 纹理都要求 2 对齐，
	 * graphics.c:2921 那句报错就是给这件事兜底的）。 */
	int32_t l = crop.left, t = crop.top;
	int32_t cw = crop.right - l, ch = crop.bottom - t;
	if (l < 0) {
		cw += l;
		l = 0;
	}
	if (t < 0) {
		ch += t;
		t = 0;
	}
	if (l + cw > fw)
		cw = fw - l;
	if (t + ch > fh)
		ch = fh - t;
	cw &= ~1;
	ch &= ~1;
	if (cw <= 0 || ch <= 0) {
		drop_frame(c, "裁剪矩形与帧尺寸不相交", crop.right, crop.bottom);
		return;
	}

	const int32_t half_cw = cw / 2, half_ch = ch / 2;
	size_t y_base, u_base, v_base;
	if (!crop_plane(y_len, y_row, 1, l, t, cw, ch, &y_base)) {
		drop_frame(c, "Y 平面按裁剪后不够读", y_row, y_len);
		return;
	}
	if (!crop_plane(u_len, u_row, u_px, l / 2, t / 2, half_cw, half_ch, &u_base) ||
	    !crop_plane(v_len, v_row, v_px, l / 2, t / 2, half_cw, half_ch, &v_base)) {
		drop_frame(c, "色度平面行距、步长或长度无效", u_px, v_px);
		return;
	}

	uint8_t *cb = u + u_base;
	uint8_t *cr = v + v_base;
	const enum camera2_chroma_layout layout =
		camera2_chroma_layout(cb, cr, (size_t)u_len - u_base, (size_t)v_len - v_base, u_row, v_row, u_px, v_px);

	out.data[0] = y + y_base;
	out.linesize[0] = (uint32_t)y_row;
	out.data[1] = cb;
	out.linesize[1] = (uint32_t)u_row;
	const bool planar = layout == CAMERA2_CHROMA_PLANAR;
	bool packed = false;
	if (planar) {
		out.format = VIDEO_FORMAT_I420;
		out.data[2] = cr;
		out.linesize[2] = (uint32_t)v_row;
	} else {
		out.format = VIDEO_FORMAT_NV12;
		/* The Cb view may end at its last Cb sample, before the final Cr byte. */
		if (layout != CAMERA2_CHROMA_NV12 ||
		    !crop_plane(u_len, u_row, 1, 2 * (l / 2), t / 2, cw, half_ch, NULL)) {
			const size_t size = (size_t)cw * half_ch;
			if (size > c->chroma_capacity) {
				c->chroma = brealloc(c->chroma, size);
				c->chroma_capacity = size;
			}
			pack_uv(c->chroma, cb, cr, u_row, v_row, u_px, v_px, half_cw, half_ch);
			out.data[1] = c->chroma;
			out.linesize[1] = (uint32_t)cw;
			packed = true;
		}
	}

	out.width = (uint32_t)cw;
	out.height = (uint32_t)ch;
	out.timestamp = os_gettime_ns();
	int32_t dataspace = ADATASPACE_UNKNOWN;
	if (get_image_dataspace && get_image_dataspace(image, &dataspace) != AMEDIA_OK)
		dataspace = ADATASPACE_UNKNOWN;
	enum video_colorspace cs = (enum video_colorspace)os_atomic_load_long(&c->color_space_pref);
	enum video_range_type range = (enum video_range_type)os_atomic_load_long(&c->color_range_pref);
	camera2_frame_color(dataspace, &cs, &range);
	out.full_range = range == VIDEO_RANGE_FULL;
	out.trc = VIDEO_TRC_SRGB;
	if (!video_format_get_parameters_for_format(cs, range, out.format, out.color_matrix,
						    out.color_range_min, out.color_range_max)) {
		drop_frame(c, "无法获取相机色彩矩阵", cs, out.format);
		return;
	}

	/* src 是回调在进入工作区时取的强引用，不是 c->source：c->source 只在源存活期间有效，
	 * 而这条线程可能活过源销毁（见 reader-ctx.h）。 */
	os_atomic_set_long(&c->cpu_width, (long)out.width);
	os_atomic_set_long(&c->cpu_height, (long)out.height);
	obs_source_output_video(src, &out);

	const uint64_t out_count = atomic_fetch_add(&c->frames_out, 1) + 1;
	os_atomic_inc_long(&c->frame_seq); // 供生命周期看门狗检测新帧
	if (out_count == 1)
		/* 收到首帧时刷新一次属性页，使界面立即反映实际生效的模式与状态；
		 * 仅在首帧触发一次，避免周期性重枚举相机。obs_source_update_properties 仅发送信号
		 * （obs-source.c:1129-1135），属性构建仍在 UI 线程执行。 */
		obs_source_update_properties(src);

	if (out_count == 1 || (out_count % 300) == 0) {
		uint8_t ymn, ymx, umn, umx, vmn, vmx;
		double yavg, uavg, vavg;
		blog(LOG_INFO,
		     "android-camera: 第 %llu 帧（输出=%ux%u，fmt=%s，行距 Y=%u/U=%u，裁剪=(%d,%d,%d,%d)，原始=%dx%d，色彩=%s/%s，dataspace=0x%08x，chroma_layout=%s，Cb/Cr row=%d/%d pixel=%d/%d）",
		     (unsigned long long)out_count, (unsigned)cw, (unsigned)ch,
		     planar ? "I420" : packed ? "NV12 (repacked)" : "NV12", out.linesize[0], out.linesize[1],
		     crop.left, crop.top, crop.right, crop.bottom, fw, fh, cs == VIDEO_CS_601 ? "Rec.601" : "Rec.709",
		     out.full_range ? "Full" : "Limited", (unsigned int)dataspace, camera2_chroma_layout_names[layout],
		     u_row, v_row, u_px, v_px);

		scan_plane(out.data[0], y_row, cw, ch, 1, &ymn, &ymx, &yavg);
		scan_plane(out.data[1], out.linesize[1], half_cw, half_ch, planar ? 1 : 2, &umn, &umx, &uavg);
		scan_plane(planar ? out.data[2] : out.data[1] + 1, planar ? v_row : (int32_t)out.linesize[1],
			   half_cw, half_ch, planar ? 1 : 2, &vmn, &vmx, &vavg);
		blog(LOG_INFO,
		     "android-camera: 第 %llu 帧像素统计：Y=[%u,%u] 均值=%.1f | U=[%u,%u] 均值=%.1f | V=[%u,%u] 均值=%.1f",
		     (unsigned long long) out_count, (unsigned) ymn, (unsigned) ymx, yavg, (unsigned) umn,
		     (unsigned) umx, uavg, (unsigned) vmn, (unsigned) vmx, vavg);
	}
}

static void camera2_on_frame(void *owner, obs_source_t *src, AImage *image)
{
	push_frame((struct camera2_source *)owner, src, image);
}

static void camera2_on_acquire_error(void *owner, media_status_t st)
{
	UNUSED_PARAMETER(owner);
	if (st != AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE)
		blog(LOG_WARNING, "android-camera: acquireLatestImage 失败 media_status=%d", (int) st);
}

/* ObsCameraHost 通过 nativeOnSessionState 异步上报会话配置和失败，
 * 采集恢复由视频线程上的 camera2_video_tick 统一驱动（包括失联超时看门狗）。 */

/* ============================ GPU 零拷贝直通判定与渲染 ============================ */

static const char *gpu_format_name(int32_t fmt)
{
	switch (fmt) {
	case AIMAGE_FORMAT_PRIVATE:
		return "PRIVATE";
	case AIMAGE_FORMAT_YUV_420_888:
		return "YUV_420_888(GPU)";
	default:
		return "UNKNOWN";
	}
}

static bool android_camera_gpu_supported(void)
{
	static pthread_mutex_t probe_mx = PTHREAD_MUTEX_INITIALIZER;
	static bool probed = false;
	static bool supported = false;

	pthread_mutex_lock(&probe_mx);
	if (!probed) {
		struct obs_video_info ovi;
		if (obs_get_video_info(&ovi)) {
			probed = true;
			obs_enter_graphics();
			gs_android_external_texture_t *probe = gs_android_external_texture_create(4, 4);
			if (probe) {
				gs_android_external_texture_destroy(probe);
				supported = true;
			}
			obs_leave_graphics();
			if (!supported)
				blog(LOG_WARNING,
				     "android-camera: 设备不支持 Android GPU External Texture 互操作，将使用 CPU 路径");
		}
	}
	const bool ok = supported;
	pthread_mutex_unlock(&probe_mx);
	return ok;
}

static void check_async_filter_cb(obs_source_t *parent, obs_source_t *filter, void *param)
{
	UNUSED_PARAMETER(parent);
	bool *found = param;
	if (*found || !obs_source_enabled(filter))
		return;
	const uint32_t flags = obs_source_get_output_flags(filter);
	if ((flags & OBS_SOURCE_ASYNC) != 0 && (flags & OBS_SOURCE_VIDEO) != 0)
		*found = true;
}

static bool has_active_async_video_filter(obs_source_t *source)
{
	if (!source)
		return false;
	bool found = false;
	obs_source_enum_filters(source, check_async_filter_cb, &found);
	return found;
}

static bool has_deinterlacing(const obs_source_t *source)
{
	return source && obs_source_get_deinterlace_mode(source) != OBS_DEINTERLACE_MODE_DISABLE;
}

static bool can_use_gpu_passthrough(const struct camera2_source *c, bool enabled, long color_space, long color_range)
{
	if (!enabled || color_space != VIDEO_CS_DEFAULT || color_range != VIDEO_RANGE_DEFAULT)
		return false;
	return !c || (!os_atomic_load_long(&c->gpu_disabled) && !has_deinterlacing(c->source) &&
		      !has_active_async_video_filter(c->source));
}

static bool should_use_gpu_passthrough(const struct camera2_source *c)
{
	return can_use_gpu_passthrough(c, os_atomic_load_long(&c->gpu_passthrough_pref) != 0,
				       os_atomic_load_long(&c->color_space_pref), os_atomic_load_long(&c->color_range_pref));
}

static bool stream_wants_gpu_passthrough(const struct camera2_source *c)
{
	if (!should_use_gpu_passthrough(c))
		return false;
	uint32_t gpu_mask = CAM_PATH_GPU_PRIVATE | CAM_PATH_GPU_YUV;
	if (!os_atomic_load_long(&c->high_speed_disabled))
		gpu_mask |= CAM_PATH_HIGH_SPEED;
	return (c->s.mode_path_mask & gpu_mask) != 0;
}

/* 根据句柄与会话状态判断采集是否处于打开状态，不额外维护独立布尔位，
 * 避免与 close_capture_locked 状态不一致（open_capture_locked 失败时会经由
 * close_capture_locked 清理，不会残留半开状态）。 */
static bool capture_is_open(const struct camera2_source *c)
{
	return c->s.img.reader || c->s.gpu_reader || c->s.session_id > 0;
}

/* 看门狗重新计时。开好一次会话就挂一次 —— 首帧本来就比后续慢（AE 起来、缓冲填满），
 * 不挂的话刚开好的那次会被下一拍当成失联，白拆一遍。 */
static void arm_watchdog(struct camera2_source *c)
{
	c->last_seq = os_atomic_load_long(&c->frame_seq);
	c->last_alive_ns = os_gettime_ns();
	c->session_configured = false;
	c->session_received_frame = false;
}

static void close_capture_locked(struct camera2_source *c, const char *why)
{
	struct camera2_stream *s = &c->s;

	if (!s->img.reader && !s->gpu_reader && s->session_id <= 0)
		return;

	os_atomic_set_long(&c->gpu_active, 0);
	os_atomic_set_long(&s->img.shutting_down, 1);

	if (s->session_id > 0) {
		camera2_jni_stop_session(s->session_id, why);
		s->session_id = 0;
		s->high_speed_mode = false;
	}
	s->mode_path_mask = 0;

	android_image_source_close(&s->img, "android-camera", 2000);

	pthread_mutex_lock(&c->gpu_mx);
	if (s->gpu_reader) {
		AImageReader_delete(s->gpu_reader);
		s->gpu_reader = NULL;
	}
	s->gpu_window = NULL;
	s->gpu_mode = false;
	s->gpu_format = 0;
	s->dynamic_range = CAM_DR_SDR;
	c->gpu_image = NULL;
	os_atomic_set_long(&c->gpu_received_frame, 0);
	c->gpu_width = 0;
	c->gpu_height = 0;
	c->gpu_color_mode = GS_ANDROID_EXT_COLOR_SRGB;
	c->gpu_color_space = GS_CS_SRGB;
	c->gpu_dynamic_range = CAM_DR_SDR;
	c->gpu_hdr_logged = false;
	c->gpu_last_render_ns = 0;
	if (c->gpu_external)
		c->gpu_external_stale = true;
	pthread_mutex_unlock(&c->gpu_mx);

	blog(LOG_INFO, "android-camera: 采集已停止（原因=%s，已输出 %llu 帧，丢弃 %llu 帧）", why,
	     (unsigned long long) atomic_load(&c->frames_out), (unsigned long long) atomic_load(&c->frames_dropped));
}

static bool open_capture_locked(struct camera2_source *c, bool allow_gpu)
{
	struct camera2_stream *s = &c->s;
	struct camera2_info cam;

	/* 兜底不变量：绝不允许在旧会话/旧 reader 仍存活时覆盖句柄，否则 Java 侧会永久 camera busy。 */
	if (capture_is_open(c))
		close_capture_locked(c, "重开前清理旧会话");

	if (!camera2_jni_ready()) {
		set_error_key(c, "Err.NoManager", NULL, 0);
		return false;
	}
	if (!choose_camera(c->camera_id, &cam, c))
		return false;
	if (!cam.raw[0]) {
		const char *args[] = {cam.id};
		set_error_key(c, "Err.EmptyId", args, 1);
		return false;
	}

	if (obs_android_camera_ready() && !obs_android_camera_has_permission()) {
		char err_copy[512];
		set_error_key(c, "Err.NoPermission", NULL, 0);
		get_error_text(c, err_copy, sizeof(err_copy));
		blog(LOG_WARNING, "android-camera: %s", err_copy);
		return false;
	}

	set_error_text(c, "");

	if (!android_image_source_is_idle(&s->img)) {
		set_error_key(c, "Err.CallbackBusy", NULL, 0);
		return false;
	}

	struct camera2_mode_table tbl;
	if (!read_camera_modes(&cam, &tbl)) {
		const char *args[] = {cam.id};
		set_error_key(c, "Err.NoCaps", args, 1);
		return false;
	}

	const bool gpu_allowed = allow_gpu && should_use_gpu_passthrough(c);
	int32_t eff_dr = resolve_dynamic_range(c, cam.hdr_mask, gpu_allowed,
					       (int32_t)os_atomic_load_long(&c->dynamic_range_pref));
	const bool allow_high_speed = gpu_allowed && (eff_dr == CAM_DR_SDR) && !os_atomic_load_long(&c->high_speed_disabled);
	uint32_t allowed_mask = (eff_dr != CAM_DR_SDR) ? CAM_PATH_GPU_PRIVATE
						       : compute_allowed_path_mask(gpu_allowed, allow_high_speed);
	struct camera2_resolved_mode plan =
		resolve_capture_mode(&tbl, allowed_mask, c->cap_w_pref, c->cap_h_pref, c->fps_lo_pref, c->fps_hi_pref);
	if (eff_dr != CAM_DR_SDR && (plan.width <= 0 || plan.height <= 0 || plan.active_path == 0)) {
		blog(LOG_WARNING,
		     "android-camera: 相机 '%s' 无可用 GPU PRIVATE 档位用于 %s，回退 SDR",
		     cam.id, dynamic_range_name(eff_dr));
		eff_dr = CAM_DR_SDR;
		allowed_mask = compute_allowed_path_mask(gpu_allowed,
							 gpu_allowed && !os_atomic_load_long(&c->high_speed_disabled));
		plan = resolve_capture_mode(&tbl, allowed_mask, c->cap_w_pref, c->cap_h_pref, c->fps_lo_pref,
					    c->fps_hi_pref);
	}
	const int32_t w = plan.width, h = plan.height;
	if (w <= 0 || h <= 0 || plan.active_path == 0) {
		const char *args[] = {cam.id};
		set_error_key(c, "Err.NoSizes", args, 1);
		return false;
	}
	if (plan.size_fallback)
		blog(LOG_WARNING, "android-camera: 相机 '%s' 在当前路径下不支持 %dx%d，已回退为 %dx%d", cam.id,
		     (int)c->cap_w_pref, (int)c->cap_h_pref, (int)w, (int)h);

	const float eff_zoom = clamp_zoom_ratio(c->zoom_ratio_pref, cam.zoom_min, cam.zoom_max);
	const bool can_zoom = cam.zoom_max > cam.zoom_min + 0.01f;

	const bool use_high_speed = plan.active_path == CAM_PATH_HIGH_SPEED;
	const bool want_gpu_reader = plan.active_path != CAM_PATH_CPU_YUV;
	const int32_t flo = plan.fps_lo, fhi = plan.fps_hi;
	const bool have_fps = fhi > 0;
	if (plan.fps_fallback)
		blog(LOG_WARNING, "android-camera: 相机 '%s' (%dx%d) 无法使用 %d-%d fps，回退为 %d-%d fps", cam.id,
		     (int)w, (int)h, (int)c->fps_lo_pref, (int)c->fps_hi_pref, (int)flo, (int)fhi);
	if (!have_fps)
		blog(LOG_WARNING, "android-camera: 相机 '%s' (%dx%d) 未提供匹配的 AE 帧率范围，将使用设备默认帧率",
		     cam.id, (int)w, (int)h);

	ANativeWindow *target_window = NULL;

	if (want_gpu_reader) {
		AImageReader *reader = NULL;
		ANativeWindow *win = NULL;
		int32_t fmt = (plan.active_path == CAM_PATH_GPU_YUV) ? AIMAGE_FORMAT_YUV_420_888
								     : AIMAGE_FORMAT_PRIVATE;
		media_status_t rst = AImageReader_newWithUsage(
			w, h, fmt, AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, MAX_IMAGES, &reader);
		if (!use_high_speed && fmt == AIMAGE_FORMAT_PRIVATE && (rst != AMEDIA_OK || !reader) &&
		    (plan.avail_mask & CAM_PATH_GPU_YUV)) {
			blog(LOG_WARNING,
			     "android-camera: GPU 直通 AImageReader(PRIVATE %dx%d) 创建失败（%d），改用 YUV_420_888(GPU)",
			     (int)w, (int)h, (int)rst);
			reader = NULL;
			fmt = AIMAGE_FORMAT_YUV_420_888;
			rst = AImageReader_newWithUsage(w, h, AIMAGE_FORMAT_YUV_420_888,
							AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, MAX_IMAGES, &reader);
		}
		if (rst == AMEDIA_OK && reader) {
			if (AImageReader_getWindow(reader, &win) != AMEDIA_OK || !win) {
				blog(LOG_WARNING, "android-camera: GPU 直通 AImageReader_getWindow 失败，%s",
				     use_high_speed ? "回退普通采集会话" : "回退 CPU 路径");
				AImageReader_delete(reader);
				reader = NULL;
				win = NULL;
			}
		} else {
			blog(LOG_WARNING, "android-camera: GPU 直通 AImageReader_newWithUsage(%s %dx%d) 失败（%d），%s",
			     gpu_format_name(fmt), (int)w, (int)h, (int)rst,
			     use_high_speed ? "回退普通采集会话" : "回退 CPU 路径");
			reader = NULL;
		}

		if (reader && win) {
			pthread_mutex_lock(&c->gpu_mx);
			s->gpu_reader = reader;
			s->gpu_window = win;
			s->gpu_mode = true;
			s->gpu_format = fmt;
			s->dynamic_range = eff_dr;
			c->gpu_width = (uint32_t)w;
			c->gpu_height = (uint32_t)h;
			c->gpu_image = NULL;
			c->gpu_dynamic_range = eff_dr;
			c->gpu_hdr_logged = false;
			if (eff_dr == CAM_DR_HLG10) {
				c->gpu_color_mode = GS_ANDROID_EXT_COLOR_HLG_16F;
				c->gpu_color_space = GS_CS_709_EXTENDED;
			} else if (eff_dr == CAM_DR_HDR10) {
				c->gpu_color_mode = GS_ANDROID_EXT_COLOR_PQ_16F;
				c->gpu_color_space = GS_CS_709_EXTENDED;
			} else {
				c->gpu_color_mode = GS_ANDROID_EXT_COLOR_SRGB;
				c->gpu_color_space = GS_CS_SRGB;
			}
			c->gpu_last_render_ns = os_gettime_ns();
			pthread_mutex_unlock(&c->gpu_mx);
			target_window = win;
		} else if (eff_dr != CAM_DR_SDR) {
			os_atomic_set_long(&c->hdr_disabled, 1);
			return open_capture_locked(c, allow_gpu);
		} else if (use_high_speed) {
			os_atomic_set_long(&c->high_speed_disabled, 1);
			return open_capture_locked(c, allow_gpu);
		} else if (!(plan.avail_mask & CAM_PATH_CPU_YUV)) {
			os_atomic_set_long(&c->gpu_disabled, 1);
			return open_capture_locked(c, false);
		} else {
			os_atomic_set_long(&c->gpu_disabled, 1);
		}
	}

	if (!target_window) {
		const enum android_image_open_err ierr = android_image_source_open(
			&s->img, w, h, AIMAGE_FORMAT_YUV_420_888, MAX_IMAGES, "android-camera");
		if (ierr != ANDROID_IMAGE_OK) {
			if (ierr == ANDROID_IMAGE_ERR_BUSY) {
				set_error_key(c, "Err.CallbackBusy", NULL, 0);
			} else if (ierr == ANDROID_IMAGE_ERR_READER) {
				char wb[16], hb[16];
				snprintf(wb, sizeof(wb), "%d", (int) w);
				snprintf(hb, sizeof(hb), "%d", (int) h);
				const char *args[] = {wb, hb};
				set_error_key(c, "Err.ImageReader", args, 2);
			} else if (ierr == ANDROID_IMAGE_ERR_CTX) {
				set_error_key(c, "Err.CallbackAlloc", NULL, 0);
			} else if (ierr == ANDROID_IMAGE_ERR_LISTENER) {
				set_error_key(c, "Err.ImageListener", NULL, 0);
			} else {
				set_error_key(c, "Err.NoWindow", NULL, 0);
			}
			goto fail;
		}
		target_window = s->img.window;
	}

	const bool active_priority = source_is_active_priority(c);
	c->last_attempt_active = active_priority;
	c->open_topology_gen = os_atomic_load_long(&g_camera_topology_gen);
	const int64_t sid = camera2_jni_start_session(cam.raw, target_window, flo, fhi, use_high_speed,
						      tbl.fps_is_session_key, can_zoom ? eff_zoom : 1.0f,
						      s->gpu_mode ? eff_dr : CAM_DR_SDR, active_priority);
	if (sid <= 0) {
		if (s->gpu_mode && eff_dr != CAM_DR_SDR) {
			blog(LOG_WARNING,
			     "android-camera: HDR 会话（%s %dx%d @ %d-%d fps）启动失败，回退 SDR",
			     dynamic_range_name(eff_dr), (int)w, (int)h, (int)flo, (int)fhi);
			os_atomic_set_long(&c->hdr_disabled, 1);
			close_capture_locked(c, "HDR会话失败回退SDR");
			return open_capture_locked(c, allow_gpu);
		}
		if (use_high_speed) {
			blog(LOG_WARNING,
			     "android-camera: 高速会话（%dx%d @ %d-%d fps）启动失败，回退普通采集会话", (int)w,
			     (int)h, (int)flo, (int)fhi);
			os_atomic_set_long(&c->high_speed_disabled, 1);
			close_capture_locked(c, "高速会话失败回退");
			return open_capture_locked(c, allow_gpu);
		}
		if (s->gpu_mode) {
			blog(LOG_WARNING,
			     "android-camera: GPU 直通会话启动失败（fmt=%s %dx%d），自动回退 CPU 路径",
			     gpu_format_name(s->gpu_format), (int)w, (int)h);
			os_atomic_set_long(&c->gpu_disabled, 1);
			close_capture_locked(c, "GPU流配置失败回退CPU");
			return open_capture_locked(c, false);
		}
		const char *args[] = {cam.id, obs_module_text("Status.UnknownError"), "-1"};
		char err_copy[512];
		set_error_key(c, "Err.OpenCamera", args, 3);
		get_error_text(c, err_copy, sizeof(err_copy));
		blog(LOG_ERROR, "android-camera: %s", err_copy);
		goto fail;
	}

	s->session_id = sid;
	s->high_speed_mode = use_high_speed;
	s->mode_path_mask = plan.mode_mask;
	s->width = w;
	s->height = h;
	s->fps_lo = have_fps ? flo : 0;
	s->fps_hi = have_fps ? fhi : 0;
	snprintf(s->camera_id, sizeof(s->camera_id), "%s", cam.raw);
	s->zoom_min = cam.zoom_min;
	s->zoom_max = cam.zoom_max;
	s->zoom_applied = eff_zoom;
	atomic_store(&c->frames_out, 0);
	atomic_store(&c->frames_dropped, 0);
	os_atomic_set_long(&c->gpu_fallback_pending, 0);
	if (s->gpu_mode) {
		/* 清空旧 CPU 异步帧，避免 GPU 首帧到达前或切换瞬间混出旧画面。 */
		os_atomic_set_long(&c->cpu_width, 0);
		os_atomic_set_long(&c->cpu_height, 0);
		obs_source_output_video(c->source, NULL);
		os_atomic_set_long(&c->gpu_active, 1);
	} else {
		os_atomic_set_long(&c->gpu_active, 0);
	}
	arm_watchdog(c); // 首帧慢是常态（AE 起来、缓冲填满），基准必须跟着这次重开走

	obs_data_t *live = obs_source_get_settings(c->source);
	if (live) {
		if (strcmp(obs_data_get_string(live, "camera_id"), cam.id) != 0)
			obs_data_set_string(live, "camera_id", cam.id);
		obs_data_release(live);
	}

	char fps_text[64];
	if (!have_fps)
		snprintf(fps_text, sizeof(fps_text), "不下发（设备默认）");
	else if (use_high_speed)
		snprintf(fps_text, sizeof(fps_text), "%d-%d（受限高速会话）", (int) flo, (int) fhi);
	else
		snprintf(fps_text, sizeof(fps_text), "%d-%d（%s）", (int) flo, (int) fhi,
			 tbl.fps_is_session_key ? "会话参数 + 重复请求" : "只重复请求");

	blog(LOG_INFO,
	     "android-camera: 源 '%s' 开始采集 —— 会话=#%lld 路径=%s 动态范围=%s 相机='%s' %s 转角=%d° 尺寸=%dx%d 帧率=%s "
	     "格式=%s 缓冲 maxImages=%d 画面旋转=%d°",
	     obs_source_get_name(c->source), (long long)sid,
	     use_high_speed ? "GPU直通(高速)" : (s->gpu_mode ? "GPU直通" : "CPU转换"),
	     dynamic_range_name(s->gpu_mode ? eff_dr : CAM_DR_SDR), cam.id,
	     facing_name(cam.facing), cam.orientation, (int) w, (int) h, fps_text,
	     s->gpu_mode ? gpu_format_name(s->gpu_format) : "YUV_420_888", MAX_IMAGES, c->rotation);

	/* 旋转项每帧读的一次落地：libobs 在渲染异步帧时按 source->async_rotation 转画面，
	 * GPU 路径则在 video_render 中按 rotation_atomic 做完全等价的矩阵变换。放最后、放在所有可能
	 * 失败的分支之后 —— 采集没起来就别改这个全局态，否则失败一次会把旧值也带歪。 */
	os_atomic_set_long(&c->rotation_atomic, c->rotation);
	obs_source_set_async_rotation(c->source, c->rotation);
	return true;

fail:
	close_capture_locked(c, "打开失败回退");
	return false;
}

/* 生命周期调用点（show / hide / activate / update / destroy / video_tick）都走这两个外壳。
 * 锁的粒度就是"一次完整的开或拆"，不在锁里跑采集回调 —— 那条线程从来不拿这把锁。
 * android_camera_gpu_supported() 内部会调用 obs_enter_graphics()，因此在拿 c->mtx 之前先探测。 */
static bool open_capture(struct camera2_source *c)
{
	bool allow_gpu = false;
	if (should_use_gpu_passthrough(c)) {
		if (android_camera_gpu_supported())
			allow_gpu = true;
		else
			os_atomic_set_long(&c->gpu_disabled, 1);
	}
	pthread_mutex_lock(&c->mtx);
	const bool ok = open_capture_locked(c, allow_gpu);
	pthread_mutex_unlock(&c->mtx);
	return ok;
}

static void reset_capture_retry(struct camera2_source *c)
{
	c->retry_ms = 0;
	c->next_retry_ns = 0;
}

static void schedule_capture_retry(struct camera2_source *c, uint64_t now)
{
	if (c->retry_ms == 0)
		c->retry_ms = RETRY_BACKOFF_MIN_MS;
	else if (c->retry_ms >= RETRY_BACKOFF_MAX_MS / 2)
		c->retry_ms = RETRY_BACKOFF_MAX_MS;
	else
		c->retry_ms *= 2;
	c->next_retry_ns = now + c->retry_ms * 1000000ULL;
}

static void close_capture(struct camera2_source *c, const char *why)
{
	pthread_mutex_lock(&c->mtx);
	close_capture_locked(c, why);
	reset_capture_retry(c);
	pthread_mutex_unlock(&c->mtx);
}

static void recover_capture(struct camera2_source *c, uint64_t now, bool output_failed, const char *why)
{
	pthread_mutex_lock(&c->mtx);
	if (output_failed && c->s.gpu_mode && c->s.dynamic_range != CAM_DR_SDR) {
		blog(LOG_WARNING, "android-camera: %s 输出失败，自动回退 SDR",
		     dynamic_range_name(c->s.dynamic_range));
		os_atomic_set_long(&c->hdr_disabled, 1);
	} else if (output_failed && c->s.high_speed_mode) {
		os_atomic_set_long(&c->high_speed_disabled, 1);
	} else if (output_failed && c->s.gpu_mode) {
		os_atomic_set_long(&c->gpu_disabled, 1);
	}
	close_capture_locked(c, why);
	schedule_capture_retry(c, now);
	pthread_mutex_unlock(&c->mtx);
}

static uint32_t camera2_get_dim(struct camera2_source *c, bool height)
{
	uint32_t raw_w = 0, raw_h = 0;

	if (os_atomic_load_long(&c->gpu_active)) {
		pthread_mutex_lock(&c->gpu_mx);
		raw_w = c->gpu_tex_width ? c->gpu_tex_width : c->gpu_width;
		raw_h = c->gpu_tex_height ? c->gpu_tex_height : c->gpu_height;
		pthread_mutex_unlock(&c->gpu_mx);
	} else {
		raw_w = (uint32_t)os_atomic_load_long(&c->cpu_width);
		raw_h = (uint32_t)os_atomic_load_long(&c->cpu_height);
	}

	const long rot = os_atomic_load_long(&c->rotation_atomic);
	if ((rot % 180) != 0)
		return height ? raw_w : raw_h;
	return height ? raw_h : raw_w;
}

static uint32_t camera2_get_width(void *data)
{
	return camera2_get_dim(data, false);
}

static uint32_t camera2_get_height(void *data)
{
	return camera2_get_dim(data, true);
}

static void draw_camera_gpu_texture(gs_texture_t *tex, uint32_t width, uint32_t height,
				    enum gs_color_space source_space, long rot)
{
	if (!tex || !width || !height)
		return;
	const enum gs_color_space current_space = gs_get_color_space();
	const char *tech_name = "Draw";
	float multiplier = 1.0f;
	bool linear_srgb = false;

	switch (source_space) {
	case GS_CS_SRGB:
		linear_srgb = (current_space != GS_CS_SRGB);
		if (current_space == GS_CS_709_SCRGB) {
			tech_name = "DrawMultiply";
			multiplier = obs_get_video_sdr_white_level() / 80.0f;
		}
		break;
	case GS_CS_SRGB_16F:
		if (current_space == GS_CS_SRGB) {
			linear_srgb = true;
		} else if (current_space == GS_CS_709_SCRGB) {
			tech_name = "DrawMultiply";
			multiplier = obs_get_video_sdr_white_level() / 80.0f;
		}
		break;
	case GS_CS_709_EXTENDED:
		switch (current_space) {
		case GS_CS_SRGB:
		case GS_CS_SRGB_16F:
			tech_name = "DrawTonemap";
			linear_srgb = true;
			break;
		case GS_CS_709_SCRGB:
			tech_name = "DrawMultiply";
			multiplier = obs_get_video_sdr_white_level() / 80.0f;
			break;
		case GS_CS_709_EXTENDED:
			break;
		}
		break;
	case GS_CS_709_SCRGB:
		switch (current_space) {
		case GS_CS_SRGB:
		case GS_CS_SRGB_16F:
			tech_name = "DrawMultiplyTonemap";
			multiplier = 80.0f / obs_get_video_sdr_white_level();
			linear_srgb = true;
			break;
		case GS_CS_709_EXTENDED:
			tech_name = "DrawMultiply";
			multiplier = 80.0f / obs_get_video_sdr_white_level();
			break;
		case GS_CS_709_SCRGB:
			break;
		}
		break;
	}

	const bool prev_linear = gs_set_linear_srgb(linear_srgb);
	if (rot) {
		float tx = 0.0f, ty = 0.0f;
		switch (rot) {
		case 90:
			ty = (float)width;
			break;
		case 270:
			tx = (float)height;
			break;
		case 180:
			tx = (float)width;
			ty = (float)height;
			break;
		}
		gs_matrix_push();
		gs_matrix_translate3f(tx, ty, 0.0f);
		gs_matrix_rotaa4f(0.0f, 0.0f, -1.0f, RAD((float)rot));
	}
	gs_effect_t *draw = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *mult_param = gs_effect_get_param_by_name(draw, "multiplier");
	if (mult_param)
		gs_effect_set_float(mult_param, multiplier);
	while (gs_effect_loop(draw, tech_name))
		obs_source_draw(tex, 0, 0, width, height, false);
	if (rot)
		gs_matrix_pop();
	gs_set_linear_srgb(prev_linear);
}

static enum gs_color_space camera2_get_color_space(void *data, size_t count,
						   const enum gs_color_space *preferred_spaces)
{
	struct camera2_source *c = data;
	enum gs_color_space src_space = GS_CS_SRGB;
	if (os_atomic_load_long(&c->gpu_active)) {
		pthread_mutex_lock(&c->gpu_mx);
		src_space = c->gpu_color_space;
		pthread_mutex_unlock(&c->gpu_mx);
	}
	enum gs_color_space space = src_space;
	for (size_t i = 0; i < count; ++i) {
		space = preferred_spaces[i];
		if (space == src_space)
			break;
	}
	return space;
}

static void camera2_video_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct camera2_source *c = data;

	if (!os_atomic_load_long(&c->gpu_active)) {
		gs_android_external_texture_t *stale_ext = NULL;
		pthread_mutex_lock(&c->gpu_mx);
		if (c->gpu_external && (c->gpu_external_stale || !c->s.gpu_reader)) {
			stale_ext = c->gpu_external;
			c->gpu_external = NULL;
			c->gpu_image = NULL;
			c->gpu_tex_width = 0;
			c->gpu_tex_height = 0;
			c->gpu_tex_format = GS_UNKNOWN;
			c->gpu_external_stale = false;
		}
		pthread_mutex_unlock(&c->gpu_mx);
		if (stale_ext)
			gs_android_external_texture_destroy(stale_ext);

		obs_source_draw_async_frame(c->source);
		return;
	}

	const uint64_t now_ns = os_gettime_ns();
	bool gpu_failed = false;
	bool hdr_failed = false;
	bool first_frame = false;
	bool log_milestone = false;
	uint64_t milestone_num = 0;
	int32_t log_iw = 0, log_ih = 0, log_fmt = 0, log_dr = CAM_DR_SDR;
	uint32_t log_vw = 0, log_vh = 0;
	AImageCropRect log_crop = {0};
	bool log_had_acq_fence = false;
	bool log_had_rel_fence = false;

	pthread_mutex_lock(&c->gpu_mx);
	c->gpu_last_render_ns = now_ns;

	if (c->gpu_external_stale && c->gpu_external) {
		gs_android_external_texture_destroy(c->gpu_external);
		c->gpu_external = NULL;
		c->gpu_image = NULL;
		c->gpu_tex_width = 0;
		c->gpu_tex_height = 0;
		c->gpu_tex_format = GS_UNKNOWN;
		c->gpu_external_stale = false;
	}

	AImageReader *reader = c->s.gpu_reader;
	AImage *new_img = NULL;
	int acquire_fence_fd = -1;
	if (reader) {
		const media_status_t acq = AImageReader_acquireLatestImageAsync(reader, &new_img, &acquire_fence_fd);
		if (acq != AMEDIA_OK || !new_img) {
			if (acquire_fence_fd >= 0) {
				close(acquire_fence_fd);
				acquire_fence_fd = -1;
			}
			new_img = NULL;
			if (acq != AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE) {
				blog(LOG_WARNING,
				     "android-camera: GPU 直通 acquireLatestImageAsync 失败（%d），回退 CPU 路径",
				     (int)acq);
				gpu_failed = true;
			}
		}
	}

	if (new_img) {
		AHardwareBuffer *hb = NULL;
		int32_t iw = 0, ih = 0;
		AImageCropRect crop = {0};
		bool meta_ok = AImage_getHardwareBuffer(new_img, &hb) == AMEDIA_OK && hb != NULL &&
			       AImage_getWidth(new_img, &iw) == AMEDIA_OK &&
			       AImage_getHeight(new_img, &ih) == AMEDIA_OK && iw > 0 && ih > 0;
		if (meta_ok) {
			if (AImage_getCropRect(new_img, &crop) != AMEDIA_OK || crop.right <= crop.left ||
			    crop.bottom <= crop.top || crop.left < 0 || crop.top < 0 || crop.right > iw ||
			    crop.bottom > ih) {
				crop.left = 0;
				crop.top = 0;
				crop.right = iw;
				crop.bottom = ih;
			}
			const uint32_t vis_w = (uint32_t)(crop.right - crop.left);
			const uint32_t vis_h = (uint32_t)(crop.bottom - crop.top);
			const enum gs_color_format desired_format =
				(c->gpu_color_mode == GS_ANDROID_EXT_COLOR_SRGB) ? GS_RGBA : GS_RGBA16F;

			if (c->gpu_external && (c->gpu_tex_width != vis_w || c->gpu_tex_height != vis_h ||
						c->gpu_tex_format != desired_format)) {
				gs_android_external_texture_t *replacement =
					gs_android_external_texture_create_ex(vis_w, vis_h, desired_format);
				if (replacement) {
					gs_android_external_texture_destroy(c->gpu_external);
					c->gpu_external = replacement;
					c->gpu_image = NULL;
					c->gpu_tex_width = vis_w;
					c->gpu_tex_height = vis_h;
					c->gpu_tex_format = desired_format;
				} else if (desired_format == GS_RGBA16F) {
					blog(LOG_WARNING,
					     "android-camera: GPU 直通创建 16F HDR 外部纹理(%ux%u)失败，回退 SDR",
					     vis_w, vis_h);
					hdr_failed = true;
				} else {
					blog(LOG_WARNING,
					     "android-camera: GPU 直通调整外部纹理尺寸(%ux%u)失败，回退 CPU 路径",
					     vis_w, vis_h);
					gpu_failed = true;
				}
			}

			if (!gpu_failed && !hdr_failed && !c->gpu_external) {
				c->gpu_external = gs_android_external_texture_create_ex(vis_w, vis_h, desired_format);
				c->gpu_tex_width = c->gpu_external ? vis_w : 0;
				c->gpu_tex_height = c->gpu_external ? vis_h : 0;
				c->gpu_tex_format = c->gpu_external ? desired_format : GS_UNKNOWN;
				if (!c->gpu_external) {
					if (desired_format == GS_RGBA16F) {
						blog(LOG_WARNING,
						     "android-camera: GPU 直通创建 16F HDR 外部纹理(%ux%u)失败，回退 SDR",
						     vis_w, vis_h);
						hdr_failed = true;
					} else {
						blog(LOG_WARNING,
						     "android-camera: GPU 直通创建外部纹理(%ux%u)失败，回退 CPU 路径",
						     vis_w, vis_h);
						gpu_failed = true;
					}
				}
			}

			if (!gpu_failed && !hdr_failed && c->gpu_external && desired_format == GS_RGBA16F) {
				const float sdr_white = obs_get_video_sdr_white_level();
				const float hdr_peak = obs_get_video_hdr_nominal_peak_level();
				float hlg_peak = hdr_peak > 1000.0f ? 1000.0f : hdr_peak;
				if (hlg_peak < 1.0f)
					hlg_peak = 1000.0f;
				const float max_nits =
					(c->gpu_color_mode == GS_ANDROID_EXT_COLOR_HLG_16F) ? hlg_peak : 10000.0f;
				const float max_over_sdr =
					(sdr_white > 0.0f) ? (max_nits / sdr_white) : (max_nits / 300.0f);
				const float hlg_exp = 0.2f + (0.42f * log10f(hlg_peak / 1000.0f));
				gs_android_external_texture_set_color_params(
					c->gpu_external, c->gpu_color_mode, max_over_sdr, hlg_exp, 0.0f, hdr_peak);
				if (!c->gpu_hdr_logged) {
					c->gpu_hdr_logged = true;
					AHardwareBuffer_Desc desc = {0};
					AHardwareBuffer_describe(hb, &desc);
					int32_t ds = ADATASPACE_UNKNOWN;
					media_status_t ds_st = AMEDIA_ERROR_UNSUPPORTED;
					if (get_image_dataspace)
						ds_st = get_image_dataspace(new_img, &ds);
					blog(LOG_INFO,
					     "android-camera: 10-bit HDR GPU 管线已激活：dr=%s mode=%d %ux%u buf_fmt=%u img_ds=0x%x(st=%d) sdr_white=%.0f hdr_peak=%.0f",
					     dynamic_range_name(c->gpu_dynamic_range), (int)c->gpu_color_mode, vis_w,
					     vis_h, desc.format, (unsigned int)ds, (int)ds_st, sdr_white, hdr_peak);
				}
			}

			if (!gpu_failed && !hdr_failed && c->gpu_external) {
				const float u0 = (float)crop.left / (float)iw;
				const float du = (float)vis_w / (float)iw;
				const float v0 = (float)crop.top / (float)ih;
				const float dv = (float)vis_h / (float)ih;
				const float matrix[16] = {
					du,   0.0f, 0.0f, 0.0f,
					0.0f, -dv,  0.0f, 0.0f,
					0.0f, 0.0f, 1.0f, 0.0f,
					u0,   v0 + dv, 0.0f, 1.0f,
				};
				const int in_fence = acquire_fence_fd;
				acquire_fence_fd = -1;
				int release_fence_fd = -1;
				gs_texture_t *rendered = gs_android_external_texture_render_buffer_fenced(
					c->gpu_external, hb, matrix, in_fence, &release_fence_fd);
				if (rendered) {
					c->gpu_image = rendered;
					os_atomic_set_long(&c->gpu_received_frame, 1);
					const uint64_t out_count = atomic_fetch_add(&c->frames_out, 1) + 1;
					os_atomic_inc_long(&c->frame_seq);
					if (out_count == 1)
						first_frame = true;
					if (out_count == 1 || (out_count % 300) == 0) {
						log_milestone = true;
						milestone_num = out_count;
						log_iw = iw;
						log_ih = ih;
						log_vw = vis_w;
						log_vh = vis_h;
						log_crop = crop;
						log_fmt = c->s.gpu_format;
						log_dr = c->gpu_dynamic_range;
						log_had_acq_fence = in_fence >= 0;
						log_had_rel_fence = release_fence_fd >= 0;
					}
				} else if (desired_format == GS_RGBA16F) {
					blog(LOG_WARNING,
					     "android-camera: HDR GPU 直通 OES->2D 渲染失败（buf=%dx%d vis=%ux%u had_fence=%s），回退 SDR",
					     iw, ih, vis_w, vis_h, in_fence >= 0 ? "yes" : "no");
					hdr_failed = true;
				} else {
					blog(LOG_WARNING,
					     "android-camera: GPU 直通 OES->2D 渲染失败（buf=%dx%d vis=%ux%u had_fence=%s），回退 CPU 路径",
					     iw, ih, vis_w, vis_h, in_fence >= 0 ? "yes" : "no");
					gpu_failed = true;
				}
				AImage_deleteAsync(new_img, release_fence_fd);
				new_img = NULL;
			} else if (!gpu_failed && !hdr_failed) {
				blog(LOG_WARNING,
				     "android-camera: GPU 直通导入 AHardwareBuffer 失败（buf=%dx%d vis=%ux%u），回退 CPU 路径",
				     iw, ih, vis_w, vis_h);
				gpu_failed = true;
			}
		} else {
			blog(LOG_WARNING,
			     "android-camera: GPU 直通读取 AImage/AHardwareBuffer 失败（iw=%d ih=%d hb=%p），回退 CPU 路径",
			     iw, ih, (void *)hb);
			gpu_failed = true;
		}

		if (new_img) {
			AImage_deleteAsync(new_img, acquire_fence_fd);
			acquire_fence_fd = -1;
		}
	}

	if (hdr_failed) {
		os_atomic_set_long(&c->hdr_disabled, 1);
		os_atomic_set_long(&c->gpu_active, 0);
		os_atomic_set_long(&c->gpu_fallback_pending, 1);
	} else if (gpu_failed) {
		os_atomic_set_long(&c->gpu_disabled, 1);
		os_atomic_set_long(&c->gpu_active, 0);
		os_atomic_set_long(&c->gpu_fallback_pending, 1);
	}

	gs_texture_t *tex = c->gpu_image;
	const uint32_t draw_w = c->gpu_tex_width;
	const uint32_t draw_h = c->gpu_tex_height;
	const enum gs_color_space draw_cs = c->gpu_color_space;
	pthread_mutex_unlock(&c->gpu_mx);

	if (first_frame)
		obs_source_update_properties(c->source);

	const long rot = os_atomic_load_long(&c->rotation_atomic);
	if (log_milestone) {
		blog(LOG_INFO,
		     "android-camera: 第 %llu 帧（GPU直通/%s，输出=%ux%u，原始=%dx%d，裁剪=(%d,%d,%d,%d)，格式=%s，acquire_fence=%s，release_fence=%s，画面旋转=%ld°）",
		     (unsigned long long)milestone_num, dynamic_range_name(log_dr), draw_w ? draw_w : log_vw,
		     draw_h ? draw_h : log_vh, log_iw, log_ih, log_crop.left, log_crop.top, log_crop.right,
		     log_crop.bottom, gpu_format_name(log_fmt), log_had_acq_fence ? "yes" : "no",
		     log_had_rel_fence ? "yes" : "no", rot);
	}

	if (tex && draw_w && draw_h)
		draw_camera_gpu_texture(tex, draw_w, draw_h, draw_cs, rot);
}

/* ---------------------------- 生命周期 ---------------------------- */
/* 生命周期约束：
 *   1) 是否允许占用相机由 libobs 相机总线的 capture_allowed 统一决定
 *      （前端 OBSAndroidPermissions.cpp 根据 Qt applicationStateChanged 更新），
 *      本文件不重复维护前后台状态。应用退到后台时必须释放相机，避免返回前台后出现
 *      ACAMERA_ERROR_CAMERA_IN_USE。
 *   2) 本函数与 show/hide/activate/deactivate 运行在同一个视频线程（obs-video.c），
 *      在此处执行开/关会话不会引入新的锁序或与 update() 竞争；相机框架回调线程
 *      不得直接操作源状态。
 *   3) 仅在源处于 showing 状态时尝试重开：obs-video.c 会向所有源分发 tick，
 *      必须显式检查 showing，避免未显示在任何视图中的源在后台占用相机；
 *      同时用 active 区分主输出（Program）与预览（Studio Mode Preview）优先级。 */
static void camera2_video_tick(void *data, float seconds)
{
	struct camera2_source *c = data;
	const uint64_t now = os_gettime_ns();
	const bool allowed = obs_android_camera_capture_allowed();

	UNUSED_PARAMETER(seconds);

	/* 1) 交还：HOME / 切应用 / 锁屏。没开着的时候 close_capture 自己空转，所以不必先判 open。 */
	if (!allowed) {
		if (c->last_allowed) {
			c->last_allowed = false;
			camera2_jni_reset_conflicts();
		}
		if (capture_is_open(c)) {
			close_capture(c, "面已离开");
			set_error_key(c, "Err.Backgrounded", NULL, 0);
			notify_camera_topology_changed();
		}
		os_atomic_set_long(&c->waiting_conflict, 0);
		return;
	}
	if (!c->last_allowed) {
		c->last_allowed = true;
		os_atomic_set_long(&c->waiting_conflict, 0);
		reset_capture_retry(c);
	}

	/* 只有观察到新帧才清除退避。启动请求排队和提交重复请求都不代表已有画面。 */
	const long seq = os_atomic_load_long(&c->frame_seq);
	if (capture_is_open(c) && seq != c->last_seq) {
		c->last_seq = seq;
		c->last_alive_ns = now;
		c->session_received_frame = true;
		c->stall_count = 0;
		reset_capture_retry(c);
	}

	if (capture_is_open(c)) {
		char err_buf[256];
		const enum camera2_session_state state =
			camera2_jni_get_session_state(c->s.session_id, err_buf, sizeof(err_buf));
		if (state == CAM_SESSION_CONFLICT_WAIT || state == CAM_SESSION_LEASE_WAIT) {
			pthread_mutex_lock(&c->mtx);
			const long attempt_gen = c->open_topology_gen;
			const bool attempt_active = c->last_attempt_active;
			pthread_mutex_unlock(&c->mtx);
			const long cur_gen = os_atomic_load_long(&g_camera_topology_gen);
			const bool upgraded = !attempt_active && source_is_active_priority(c);
			const bool topo_changed = cur_gen != attempt_gen;

			close_capture(c, state == CAM_SESSION_LEASE_WAIT ? "等待临时租约到期" : "等待冲突解除");
			c->last_topology_gen = cur_gen;
			if (err_buf[0])
				set_error_text(c, err_buf);

			if (upgraded || topo_changed) {
				os_atomic_set_long(&c->waiting_conflict, 0);
				reset_capture_retry(c);
				/* Fall through to reopen immediately on this tick with updated role/topology. */
			} else if (state == CAM_SESSION_LEASE_WAIT) {
				os_atomic_set_long(&c->waiting_conflict, 0);
				c->retry_ms = CONFLICT_LEASE_RETRY_MS;
				c->next_retry_ns = now + CONFLICT_LEASE_RETRY_MS * 1000000ULL;
				return;
			} else {
				os_atomic_set_long(&c->waiting_conflict, 1);
				return;
			}
		} else if (state == CAM_SESSION_RETRY || state == CAM_SESSION_OUTPUT_FAILED) {
			recover_capture(c, now, state == CAM_SESSION_OUTPUT_FAILED, "Java 会话异步失败");
			if (err_buf[0])
				set_error_text(c, err_buf);
			return;
		} else if (state == CAM_SESSION_QUEUED) {
			/* 排队等待另一路内部会话让出/完成转场期间，不计入 2s 配置超时。 */
			c->last_alive_ns = now;
		} else if (state == CAM_SESSION_CAPTURING && !c->session_configured) {
			c->session_configured = true;
			/* 等待设备关闭或会话配置的时间不计入首帧超时。 */
			c->last_alive_ns = now;
		}
	}
	if (capture_is_open(c)) {
		if (os_atomic_load_long(&c->gpu_fallback_pending)) {
			os_atomic_set_long(&c->gpu_fallback_pending, 0);
			close_capture(c, "GPU直通回退CPU");
		} else if (os_atomic_load_long(&c->gpu_active) && has_deinterlacing(c->source)) {
			blog(LOG_INFO, "android-camera: 源 '%s' 已启用去隔行，自动切换为 CPU 转换路径",
			     obs_source_get_name(c->source));
			close_capture(c, "去隔行回退CPU");
		} else if (os_atomic_load_long(&c->gpu_active) && has_active_async_video_filter(c->source)) {
			blog(LOG_INFO, "android-camera: 源 '%s' 检测到异步视频滤镜，自动切换为 CPU 转换路径",
			     obs_source_get_name(c->source));
			close_capture(c, "异步滤镜回退CPU");
		} else if (!os_atomic_load_long(&c->gpu_active) && stream_wants_gpu_passthrough(c)) {
			blog(LOG_INFO, "android-camera: 源 '%s' 已满足 GPU 直通条件，自动切回 GPU 直通路径",
			     obs_source_get_name(c->source));
			close_capture(c, "恢复GPU直通");
		} else if (os_atomic_load_long(&c->gpu_active)) {
			bool drain_failed = false;
			pthread_mutex_lock(&c->gpu_mx);
			if (c->s.gpu_reader && c->gpu_last_render_ns > 0 && now > c->gpu_last_render_ns &&
			    now - c->gpu_last_render_ns > GPU_HIDDEN_DRAIN_NS) {
				AImage *img = NULL;
				int acq_fence = -1;
				const media_status_t acq =
					AImageReader_acquireLatestImageAsync(c->s.gpu_reader, &img, &acq_fence);
				if (acq == AMEDIA_OK && img) {
					AImage_deleteAsync(img, acq_fence);
					os_atomic_inc_long(&c->frame_seq);
				} else {
					if (acq_fence >= 0)
						close(acq_fence);
					if (acq != AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE) {
						blog(LOG_WARNING,
						     "android-camera: GPU 直通后台排空失败（%d），回退 CPU 路径",
						     (int)acq);
						drain_failed = true;
					}
				}
			}
			pthread_mutex_unlock(&c->gpu_mx);
			if (drain_failed) {
				os_atomic_set_long(&c->gpu_disabled, 1);
				os_atomic_set_long(&c->gpu_active, 0);
				close_capture(c, "GPU排空失败回退CPU");
			}
		}
	}

	/* 配置阶段超时先重试原路径；重复请求已提交但无首帧才视为输出失败。 */
	if (capture_is_open(c) && now > c->last_alive_ns && now - c->last_alive_ns > FRAME_STALL_NS) {
		const bool first_frame_timeout = c->session_configured && !c->session_received_frame;
		const unsigned silent_ms = (unsigned)((now - c->last_alive_ns) / 1000000ULL);
		if (c->stall_count < 3) {
			blog(LOG_WARNING, "android-camera: 源 '%s' %u ms 无新帧（%s），等待后重试",
			     obs_source_get_name(c->source), silent_ms,
			     first_frame_timeout ? "首帧超时" : "配置超时或断流");
		} else if (c->stall_count == 3) {
			blog(LOG_WARNING, "android-camera: 源 '%s' 持续无新帧，后续将抑制重复告警",
			     obs_source_get_name(c->source));
		}
		c->stall_count++;
		recover_capture(c, now, first_frame_timeout, first_frame_timeout ? "首帧超时" : "配置超时或失联");
		char ms_buf[16];
		snprintf(ms_buf, sizeof(ms_buf), "%u", silent_ms);
		const char *args[] = {ms_buf};
		set_error_key(c, "Err.Stalled", args, 1);
		return;
	}

	const long topo_gen = os_atomic_load_long(&g_camera_topology_gen);
	if (topo_gen != c->last_topology_gen) {
		c->last_topology_gen = topo_gen;
		if (!capture_is_open(c) && os_atomic_load_long(&c->showing)) {
			os_atomic_set_long(&c->waiting_conflict, 0);
			reset_capture_retry(c);
		}
	}

	if (allowed && !capture_is_open(c) && os_atomic_load_long(&c->showing) &&
	    !os_atomic_load_long(&c->waiting_conflict) && now >= c->next_retry_ns && !open_capture(c)) {
		char err_copy[512];
		get_error_text(c, err_copy, sizeof(err_copy));
		schedule_capture_retry(c, now);
		blog(LOG_INFO, "android-camera: 源 '%s' 启动采集失败（%s），%llu ms 后重试",
		     obs_source_get_name(c->source), err_copy[0] ? err_copy : "无详细错误",
		     (unsigned long long)c->retry_ms);
	}
}

/* ------------------------------- 源接口 ------------------------------- */

static const char *camera2_getname(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("AndroidCamera");
}

static void camera2_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "camera_id", "");
	obs_data_set_default_bool(settings, "gpu_passthrough", true);
	obs_data_set_default_int(settings, "dynamic_range", CAM_DR_SDR);
	obs_data_set_default_int(settings, "colorspace", VIDEO_CS_DEFAULT);
	obs_data_set_default_int(settings, "color_range", VIDEO_RANGE_DEFAULT);
	/* d 腿：这两把都是**串**而不是拆成四个 int —— 属性下拉是一把 key 对一个控件，而串本身人眼可读
	 * （"1920x1080" / "30-30"）；若目标机不支持，将在选档时就近匹配并回写实际支持值。 */
	obs_data_set_default_string(settings, "cap_size", "1920x1080");
	obs_data_set_default_string(settings, "fps", "30-30");
	obs_data_set_default_int(settings, "rotation", 0);
	obs_data_set_default_double(settings, "zoom_ratio", 1.0);
}

static void camera2_load_settings(struct camera2_source *data, obs_data_t *settings)
{
	scrub_id(data->camera_id, sizeof(data->camera_id), obs_data_get_string(settings, "camera_id"));

	os_atomic_set_long(&data->gpu_passthrough_pref, obs_data_get_bool(settings, "gpu_passthrough") ? 1 : 0);

	const long long dr = obs_data_get_int(settings, "dynamic_range");
	os_atomic_set_long(&data->dynamic_range_pref,
			   (dr == CAM_DR_HLG10 || dr == CAM_DR_HDR10) ? (long)dr : CAM_DR_SDR);

	const long long cs = obs_data_get_int(settings, "colorspace");
	os_atomic_set_long(&data->color_space_pref, cs == VIDEO_CS_601 || cs == VIDEO_CS_709 ? (long)cs : VIDEO_CS_DEFAULT);
	const long long range = obs_data_get_int(settings, "color_range");
	os_atomic_set_long(&data->color_range_pref,
			   range == VIDEO_RANGE_PARTIAL || range == VIDEO_RANGE_FULL ? (long)range : VIDEO_RANGE_DEFAULT);

	/* 分辨率/帧率两档同样是被手改过的磁盘输入：解析不出来（空串 = 自动、写了"auto"、只写了一个数）
	 * 一律归 0/0 = 自动档，而不是报错。至于"这一档这台相机到底有没有"，那是 resolve_* 拿着设备表
	 * 去校验的事 —— 走到这里都还没定这次要开哪台。 */
	int cw = 0, ch = 0;
	if (sscanf(obs_data_get_string(settings, "cap_size"), "%dx%d", &cw, &ch) != 2 || cw <= 0 || ch <= 0)
		cw = ch = 0;
	data->cap_w_pref = cw;
	data->cap_h_pref = ch;

	int flo = 0, fhi = 0;
	if (sscanf(obs_data_get_string(settings, "fps"), "%d-%d", &flo, &fhi) != 2 || flo <= 0 || fhi <= 0 || flo > fhi)
		flo = fhi = 0;
	data->fps_lo_pref = flo;
	data->fps_hi_pref = fhi;

	/* 旋转同样是可手改的磁盘输入：只认 0/90/180/270 四个值，别的（负角、非 90 倍数）归 0。
	 * libobs 的 rotate_async_video 只实现了这四档的平移补偿，喂别的角度会得到错位画面。 */
	const long long rot = obs_data_get_int(settings, "rotation");
	data->rotation = (rot == 90 || rot == 180 || rot == 270) ? (int) rot : 0;
	os_atomic_set_long(&data->rotation_atomic, data->rotation);

	const double zr = obs_data_get_double(settings, "zoom_ratio");
	data->zoom_ratio_pref = (zr > 0.05 && zr < 100.0) ? (float)zr : 1.0f;
}

static void *camera2_create(obs_data_t *settings, obs_source_t *source)
{
	pthread_once(&image_dataspace_once, load_image_dataspace);
	struct camera2_source *data = bzalloc(sizeof(*data));
	data->source = source;
	data->gpu_tex_format = GS_UNKNOWN;
	data->gpu_color_mode = GS_ANDROID_EXT_COLOR_SRGB;
	data->gpu_color_space = GS_CS_SRGB;
	data->last_allowed = obs_android_camera_capture_allowed();
	/* 不用 PTHREAD_MUTEX_INITIALIZER 赋初值：那是 windows 的 pthread 移植层
	 * 过不了初始化器（threading.h 就是为这件事提供 init_value 的）。 */
	pthread_mutex_init_value(&data->mtx);
	if (pthread_mutex_init(&data->mtx, NULL) != 0)
		blog(LOG_ERROR, "android-camera: 初始化互斥锁失败，采集状态同步将受影响");
	pthread_mutex_init_value(&data->gpu_mx);
	if (pthread_mutex_init(&data->gpu_mx, NULL) != 0)
		blog(LOG_ERROR, "android-camera: 初始化 GPU 互斥锁失败");
	pthread_mutex_init_value(&data->err_mtx);
	if (pthread_mutex_init(&data->err_mtx, NULL) != 0)
		blog(LOG_ERROR, "android-camera: 初始化错误状态互斥锁失败");
	camera2_load_settings(data, settings);

	android_image_source_init(&data->s.img, source, data, camera2_on_frame, camera2_on_acquire_error);

	/* 建源就数一遍：b 腿的全部产品行为就是"数得出、报得清"，属性页也拿这份清单。 */
	struct camera2_info cams[MAX_CAMERAS];
	const int n = enum_cameras(cams, MAX_CAMERAS);
	blog(LOG_INFO, "android-camera: 源 '%s' 已创建，检测到 %d 台相机", obs_source_get_name(source), n);

	log_camera_bus_state("建源");
	return data;
}

static void camera2_destroy(void *data)
{
	struct camera2_source *c = data;
	if (!c)
		return;
	/* 先把采集拆干净（Java 会话 → reader），再释放 GPU 外部纹理（必须在 graphics 上下文中）。
	 * hide 正常走完时这里是空转（close_capture 见什么都没建就直接返回）。 */
	const bool was_showing = os_atomic_load_long(&c->showing) != 0;
	const bool was_open = capture_is_open(c);
	os_atomic_set_long(&c->showing, 0);
	close_capture(c, "destroy");
	if (was_open || was_showing)
		notify_camera_topology_changed();

	obs_enter_graphics();
	pthread_mutex_lock(&c->gpu_mx);
	gs_android_external_texture_t *ext = c->gpu_external;
	c->gpu_external = NULL;
	c->gpu_image = NULL;
	c->gpu_tex_width = 0;
	c->gpu_tex_height = 0;
	c->gpu_tex_format = GS_UNKNOWN;
	c->gpu_external_stale = false;
	pthread_mutex_unlock(&c->gpu_mx);
	if (ext)
		gs_android_external_texture_destroy(ext);
	obs_leave_graphics();

	if (!android_image_source_destroy(&c->s.img)) {
		/* reader 回调线程仍持有 owner=c，因此不能释放 data 与互斥锁；
		 * 此处有意泄漏回调上下文，避免源销毁后发生 use-after-free。 */
		blog(LOG_ERROR, "android-camera: 源 '%s' 的回调线程仍在场 —— 这次不释放 data/锁（故意泄漏）",
		     obs_source_get_name(c->source));
		return;
	}
	pthread_mutex_destroy(&c->err_mtx);
	pthread_mutex_destroy(&c->gpu_mx);
	pthread_mutex_destroy(&c->mtx);
	bfree(c->chroma);
	bfree(c);
}

static void camera2_show(void *data)
{
	struct camera2_source *c = data;
	os_atomic_set_long(&c->showing, 1);
	os_atomic_set_long(&c->waiting_conflict, 0);
	c->last_topology_gen = os_atomic_load_long(&g_camera_topology_gen);
	const bool active_priority = source_is_active_priority(c);
	blog(LOG_INFO, "android-camera: 源 '%s' 已显示（active=%d），目标相机='%s'",
	     obs_source_get_name(c->source), active_priority ? 1 : 0,
	     c->camera_id[0] ? c->camera_id : "(默认后置主摄)");
	log_camera_bus_state("show");

	if (!obs_android_camera_capture_allowed()) {
		set_error_key(c, "Err.Backgrounded", NULL, 0);
		return;
	}

	if (capture_is_open(c))
		return;

	reset_capture_retry(c);
	if (!open_capture(c)) {
		char err_copy[512];
		get_error_text(c, err_copy, sizeof(err_copy));
		schedule_capture_retry(c, os_gettime_ns());
		blog(LOG_ERROR, "android-camera: 源 '%s' 显示后启动采集失败：%s", obs_source_get_name(c->source),
		     err_copy[0] ? err_copy : "(未知原因)");
	}
}

static void camera2_hide(void *data)
{
	struct camera2_source *c = data;
	const bool was_showing = os_atomic_load_long(&c->showing) != 0;
	os_atomic_set_long(&c->showing, 0);
	os_atomic_set_long(&c->waiting_conflict, 0);
	blog(LOG_INFO, "android-camera: 源 '%s' 已隐藏", obs_source_get_name(c->source));
	const bool was_open = capture_is_open(c);
	close_capture(c, "hide");
	if (was_open || was_showing)
		notify_camera_topology_changed();
}

static void camera2_activate(void *data)
{
	struct camera2_source *c = data;
	os_atomic_set_long(&c->active, 1);
	blog(LOG_INFO, "android-camera: 源 '%s' 已激活（主输出），目标相机='%s'",
	     obs_source_get_name(c->source), c->camera_id[0] ? c->camera_id : "(默认后置主摄)");

	pthread_mutex_lock(&c->mtx);
	const int64_t sid = c->s.session_id;
	const bool is_open = capture_is_open(c);
	const bool prev_active_attempt = c->last_attempt_active;
	pthread_mutex_unlock(&c->mtx);

	if (sid > 0) {
		const enum camera2_session_state st = camera2_jni_get_session_state(sid, NULL, 0);
		if (st == CAM_SESSION_STARTING || st == CAM_SESSION_QUEUED || st == CAM_SESSION_CAPTURING) {
			camera2_jni_set_active(sid, true);
			return;
		}
		/* 旧预览会话已处于终态（尚未被 video_tick 消费），立即拆除并以 active=true 重开。 */
		close_capture(c, "升级主输出重开");
	}

	if ((!is_open || sid > 0) && os_atomic_load_long(&c->showing) && obs_android_camera_capture_allowed()) {
		const uint64_t now = os_gettime_ns();
		const bool was_waiting_conflict = os_atomic_load_long(&c->waiting_conflict) != 0;
		if (sid > 0 || was_waiting_conflict || !prev_active_attempt || now >= c->next_retry_ns) {
			os_atomic_set_long(&c->waiting_conflict, 0);
			reset_capture_retry(c);
			if (!open_capture(c)) {
				char err_copy[512];
				get_error_text(c, err_copy, sizeof(err_copy));
				schedule_capture_retry(c, now);
				blog(LOG_ERROR, "android-camera: 源 '%s' 激活后启动采集失败：%s",
				     obs_source_get_name(c->source), err_copy[0] ? err_copy : "(未知原因)");
			}
		}
	}
}

static void camera2_deactivate(void *data)
{
	struct camera2_source *c = data;
	os_atomic_set_long(&c->active, 0);
	blog(LOG_INFO, "android-camera: 源 '%s' 已退出主输出（showing=%ld）",
	     obs_source_get_name(c->source), os_atomic_load_long(&c->showing));

	notify_camera_topology_changed();
	const long cur_gen = os_atomic_load_long(&g_camera_topology_gen);

	pthread_mutex_lock(&c->mtx);
	const int64_t sid = c->s.session_id;
	if (sid > 0) {
		c->open_topology_gen = cur_gen;
		c->last_attempt_active = false;
	}
	pthread_mutex_unlock(&c->mtx);

	if (sid > 0)
		camera2_jni_set_active(sid, false);
}

static void apply_live_zoom(struct camera2_source *c)
{
	pthread_mutex_lock(&c->mtx);
	struct camera2_stream *s = &c->s;
	const bool can_zoom = s->zoom_max > s->zoom_min + 0.01f;
	if (can_zoom) {
		const float z = clamp_zoom_ratio(c->zoom_ratio_pref, s->zoom_min, s->zoom_max);
		if (fabsf(z - s->zoom_applied) > 0.001f && s->session_id > 0) {
			camera2_jni_set_zoom(s->session_id, z);
			s->zoom_applied = z;
			blog(LOG_INFO, "android-camera: 源 '%s' 会话#%lld 实时变焦 -> %.2fx",
			     obs_source_get_name(c->source), (long long)s->session_id, z);
		}
	}
	pthread_mutex_unlock(&c->mtx);
}

static void camera2_update(void *data, obs_data_t *settings)
{
	struct camera2_source *c = data;
	char old_id[CAMERA_ID_LEN];
	const int32_t old_w = c->cap_w_pref, old_h = c->cap_h_pref;
	const int32_t old_flo = c->fps_lo_pref, old_fhi = c->fps_hi_pref;
	const int old_rotation = c->rotation;
	const float old_zoom = c->zoom_ratio_pref;
	const long old_dr = os_atomic_load_long(&c->dynamic_range_pref);
	const bool was_gpu = os_atomic_load_long(&c->gpu_active) != 0;

	memcpy(old_id, c->camera_id, sizeof(old_id));
	camera2_load_settings(c, settings);

	/* 旋转不重建会话：CPU 路径由 libobs 每帧读 source->async_rotation，
	 * GPU 路径由 video_render 每帧读 rotation_atomic，改这里当场生效。 */
	if (old_rotation != c->rotation)
		obs_source_set_async_rotation(c->source, c->rotation);

	const bool id_changed = strcmp(old_id, c->camera_id) != 0;
	const bool size_changed = old_w != c->cap_w_pref || old_h != c->cap_h_pref;
	const bool fps_changed = old_flo != c->fps_lo_pref || old_fhi != c->fps_hi_pref;
	const bool zoom_changed = fabsf(old_zoom - c->zoom_ratio_pref) > 0.001f;
	const long new_dr = os_atomic_load_long(&c->dynamic_range_pref);
	const bool dr_changed = old_dr != new_dr;

	if (id_changed || size_changed)
		os_atomic_set_long(&c->gpu_disabled, 0);
	if (id_changed || size_changed || fps_changed)
		os_atomic_set_long(&c->high_speed_disabled, 0);
	if (id_changed || size_changed || fps_changed || dr_changed)
		os_atomic_set_long(&c->hdr_disabled, 0);

	const bool is_open = capture_is_open(c);
	const bool want_gpu = is_open ? stream_wants_gpu_passthrough(c) : should_use_gpu_passthrough(c);
	const bool mode_changed = is_open && (want_gpu != was_gpu);

	if (!id_changed && !size_changed && !fps_changed && !mode_changed && !dr_changed) {
		if (zoom_changed && capture_is_open(c))
			apply_live_zoom(c);
		return; // 旋转、变焦以及 CPU 路径下的色彩偏好调整不重建会话
	}

	/* 换相机要换那台独占设备，换尺寸要重配流（reader 和 session 都是按尺寸建的），换帧率虽然在
	 * 重复请求里就能改、但**会话参数**只有重开会话才谈得上，切换 GPU 直通/CPU 路径或 HDR 动态范围
	 * 也需要重配会话 —— 并成一条"拆了重开"，日志里那句变了什么写全，别只报相机名。 */
	blog(LOG_INFO,
	     "android-camera: 采集配置已变更：相机 '%s'->'%s'，分辨率 %dx%d->%dx%d，帧率 %d-%d->%d-%d，"
	     "GPU直通 %s->%s，动态范围 %s->%s（0/空 = 自动）",
	     old_id, c->camera_id, (int) old_w, (int) old_h, (int) c->cap_w_pref,
	     (int) c->cap_h_pref, (int) old_flo, (int) old_fhi, (int) c->fps_lo_pref, (int) c->fps_hi_pref,
	     was_gpu ? "开" : "关", want_gpu ? "开" : "关",
	     dynamic_range_name((int32_t)old_dr), dynamic_range_name((int32_t)new_dr));

	/* 换相机 = 换独占设备，只能拆了重开；正在显示且允许采集才要重开，没 show 或在后台时留着不动，
	 * 让 show / 前台恢复路径去开（否则会出现隐形占用或在后台短暂重开）。 */
	if (os_atomic_load_long(&c->showing)) {
		os_atomic_set_long(&c->waiting_conflict, 0);
		close_capture(c, "update");
		if (id_changed)
			notify_camera_topology_changed();
		if (!obs_android_camera_capture_allowed()) {
			set_error_key(c, "Err.Backgrounded", NULL, 0);
		} else if (!open_capture(c)) {
			char err_copy[512];
			get_error_text(c, err_copy, sizeof(err_copy));
			blog(LOG_ERROR, "android-camera: 源 '%s' 更新配置后重启采集失败：%s",
			     obs_source_get_name(c->source), err_copy[0] ? err_copy : "(未知原因)");
		}
	}
}

/* 属性页上的【申请相机权限】。用 add_button2 而不是 add_button —— 后者在
 * obs-properties.h:217 已标 OBS_DEPRECATED。priv 传的是 data，而属性页可能在建源之前打开
 * （那时 data 为 NULL），所以这里要判空。
 * 总线契约里 request_permission "不得阻塞等用户点框"，所以本函数返回时权限还没定；
 * 返回 false（不刷属性页）是故意的 —— 立刻刷新只会再显示一次"未授予"，反而像是按钮没反应。 */
static bool on_request_permission(obs_properties_t *props, obs_property_t *property, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);
	struct camera2_source *c = data;

	const int r = obs_android_camera_request_permission();
	const char *what = r == 0 ? obs_module_text("Perm.AlreadyGranted")
				  : r == 1 ? obs_module_text("Perm.Requested")
					   : obs_module_text("Perm.Failed");
	blog(LOG_INFO, "android-camera: 属性页点【申请相机权限】，总线返回 %d —— %s", r, what);
	if (c) {
		const char *args[] = {what};
		set_error_key(c, "Err.PermPrefix", args, 1);
	}
	return false;
}

/* OBS selects and saves the first item if the stored value is missing from a list. */
static void keep_camera_mode_selection(obs_property_t *list, const char *value)
{
	const size_t count = obs_property_list_item_count(list);
	for (size_t i = 0; i < count; i++) {
		if (strcmp(obs_property_list_item_string(list, i), value) == 0)
			return;
	}

	char label[96];
	const char *args[] = {*value ? value : obs_module_text("Mode.Preferred")};
	format_locale_args(label, sizeof(label), "Mode.Unavailable", args, 1);
	const size_t item = obs_property_list_add_string(list, label, value);
	obs_property_list_item_disable(list, item, true);
}

static void populate_camera_cap_props(obs_properties_t *props, struct camera2_source *c, obs_data_t *settings,
				      const char *camera_id, int32_t want_w, int32_t want_h,
				      int32_t want_lo, int32_t want_hi, bool gpu_enabled, long color_space,
				      long color_range, int32_t want_dr)
{
	obs_property_t *sizes = obs_properties_get(props, "cap_size");
	obs_property_t *fpsl = obs_properties_get(props, "fps");
	obs_property_t *zoom = obs_properties_get(props, "zoom_ratio");
	obs_property_t *dr_prop = obs_properties_get(props, "dynamic_range");
	if (!sizes || !fpsl)
		return;

	obs_property_list_clear(sizes);
	obs_property_list_clear(fpsl);

	struct camera2_mode_table tbl;
	struct camera2_info sel;
	memset(&sel, 0, sizeof(sel));
	bool have_sel = false;
	bool have_modes = false;
	if (choose_camera(camera_id, &sel, NULL)) {
		have_sel = true;
		have_modes = read_camera_modes(&sel, &tbl);
		if (settings && strcmp(obs_data_get_string(settings, "camera_id"), sel.id) != 0)
			obs_data_set_string(settings, "camera_id", sel.id);
	}
	const bool gpu_allowed = can_use_gpu_passthrough(c, gpu_enabled, color_space, color_range);
	const int32_t eff_dr = resolve_dynamic_range(NULL, have_sel ? sel.hdr_mask : 0u, gpu_allowed, want_dr);
	bool high_speed_failed = c && os_atomic_load_long(&c->high_speed_disabled) != 0;
	if (have_sel && c && pthread_mutex_trylock(&c->mtx) == 0) {
		high_speed_failed = (strcmp(c->s.camera_id, sel.raw) == 0) && high_speed_failed;
		pthread_mutex_unlock(&c->mtx);
	}
	const uint32_t ui_mask = (eff_dr != CAM_DR_SDR)
					 ? CAM_PATH_GPU_PRIVATE
					 : compute_allowed_path_mask(gpu_allowed, gpu_allowed && !high_speed_failed);
	const struct camera2_resolved_mode plan =
		have_modes ? resolve_capture_mode(&tbl, ui_mask, want_w, want_h, want_lo, want_hi)
			   : (struct camera2_resolved_mode){0};

	if (dr_prop) {
		const bool has_hdr = have_sel && sel.hdr_mask != 0;
		obs_property_list_clear(dr_prop);
		obs_property_list_add_int(dr_prop, obs_module_text("DynamicRange.SDR"), CAM_DR_SDR);
		if (have_sel && (sel.hdr_mask & CAM_HDR_HLG10)) {
			const size_t idx =
				obs_property_list_add_int(dr_prop, obs_module_text("DynamicRange.HLG10"), CAM_DR_HLG10);
			if (!gpu_allowed)
				obs_property_list_item_disable(dr_prop, idx, true);
		}
		if (have_sel && (sel.hdr_mask & CAM_HDR_HDR10)) {
			const size_t idx =
				obs_property_list_add_int(dr_prop, obs_module_text("DynamicRange.HDR10"), CAM_DR_HDR10);
			if (!gpu_allowed)
				obs_property_list_item_disable(dr_prop, idx, true);
		}
		obs_property_set_visible(dr_prop, has_hdr);
	}

	if (zoom) {
		const bool can_zoom = have_sel && sel.zoom_max > sel.zoom_min + 0.01f;
		if (can_zoom)
			obs_property_float_set_limits(zoom, (double)sel.zoom_min, (double)sel.zoom_max, 0.05);
		obs_property_set_visible(zoom, can_zoom);
	}

	int listed_sizes = 0;
	if (have_modes && tbl.num_modes > 0) {
		for (int i = 0; i < tbl.num_modes;) {
			const int32_t w = tbl.modes[i].w;
			const int32_t h = tbl.modes[i].h;
			int32_t min_lo = 0, max_hi = 0;
			bool any = false;
			int j = i;
			for (; j < tbl.num_modes && tbl.modes[j].w == w && tbl.modes[j].h == h; j++) {
				if ((tbl.modes[j].path_mask & ui_mask) == 0)
					continue;
				any = true;
				if (tbl.modes[j].fps_hi > 0) {
					if (min_lo == 0 || tbl.modes[j].fps_lo < min_lo)
						min_lo = tbl.modes[j].fps_lo;
					if (tbl.modes[j].fps_hi > max_hi)
						max_hi = tbl.modes[j].fps_hi;
				}
			}
			i = j;
			if (!any)
				continue;

			char label[128];
			char val[32];
			snprintf(val, sizeof(val), "%dx%d", (int)w, (int)h);
			if (max_hi > 0) {
				char fps_summary[32];
				if (min_lo == max_hi)
					snprintf(fps_summary, sizeof(fps_summary), "%d", (int)max_hi);
				else
					snprintf(fps_summary, sizeof(fps_summary), "%d–%d", (int)min_lo, (int)max_hi);
				const char *args[] = {val, fps_summary};
				format_locale_args(label, sizeof(label), "Resolution.ItemFormatFps", args, 2);
			} else {
				char mp[16];
				snprintf(mp, sizeof(mp), "%.1f", (double)w * (double)h / 1000000.0);
				const char *args[] = {val, mp};
				format_locale_args(label, sizeof(label), "Resolution.ItemFormat", args, 2);
			}
			obs_property_list_add_string(sizes, label, val);
			listed_sizes++;
		}
	}
	if (listed_sizes == 0)
		obs_property_list_add_string(sizes, obs_module_text("Resolution.NoneAvailable"), "");

	int listed_fps = 0;
	if (have_modes && plan.width > 0 && plan.height > 0) {
		for (int i = 0; i < tbl.num_modes; i++) {
			const struct camera2_mode *m = &tbl.modes[i];
			if (m->w != plan.width || m->h != plan.height || m->fps_hi <= 0 ||
			    (m->path_mask & ui_mask) == 0)
				continue;
			char label[128];
			char disp[32];
			char val[24];
			snprintf(val, sizeof(val), "%d-%d", (int)m->fps_lo, (int)m->fps_hi);
			if (m->fps_lo == m->fps_hi)
				snprintf(disp, sizeof(disp), "%d", (int)m->fps_hi);
			else
				snprintf(disp, sizeof(disp), "%d–%d", (int)m->fps_lo, (int)m->fps_hi);
			const char *args[] = {disp};
			format_locale_args(label, sizeof(label),
					   (m->fps_lo == m->fps_hi) ? "FrameRate.Fixed" : "FrameRate.Range", args, 1);
			obs_property_list_add_string(fpsl, label, val);
			listed_fps++;
		}
	}
	if (listed_fps == 0)
		obs_property_list_add_string(fpsl, obs_module_text("FrameRate.DeviceDefault"), "");

	if (settings) {
		keep_camera_mode_selection(sizes, obs_data_get_string(settings, "cap_size"));
		keep_camera_mode_selection(fpsl, obs_data_get_string(settings, "fps"));
	}
}

static bool on_camera_prop_modified(void *priv, obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	struct camera2_source *c = priv;

	char cam_id[CAMERA_ID_LEN];
	scrub_id(cam_id, sizeof(cam_id), obs_data_get_string(settings, "camera_id"));
	int cw = 0, ch = 0;
	if (sscanf(obs_data_get_string(settings, "cap_size"), "%dx%d", &cw, &ch) != 2 || cw <= 0 || ch <= 0)
		cw = ch = 0;
	int flo = 0, fhi = 0;
	if (sscanf(obs_data_get_string(settings, "fps"), "%d-%d", &flo, &fhi) != 2 || flo <= 0 || fhi <= 0 || flo > fhi)
		flo = fhi = 0;
	const bool gpu_enabled = obs_data_get_bool(settings, "gpu_passthrough");

	populate_camera_cap_props(props, c, settings, cam_id, cw, ch, flo, fhi, gpu_enabled,
				  obs_data_get_int(settings, "colorspace"), obs_data_get_int(settings, "color_range"),
				  (int32_t)obs_data_get_int(settings, "dynamic_range"));
	return true;
}

static obs_properties_t *camera2_properties(void *data)
{
	obs_properties_t *props = obs_properties_create();
	struct camera2_source *c = data;
	struct camera2_info cams[MAX_CAMERAS];

	if (!obs_android_camera_ready()) {
		obs_properties_add_text(props, "bus_state", obs_module_text("BusNotReady"), OBS_TEXT_INFO);
	} else if (!obs_android_camera_has_permission()) {
		obs_properties_add_text(props, "perm_state", obs_module_text("PermissionMissing"), OBS_TEXT_INFO);
		obs_properties_add_button2(props, "request_perm", obs_module_text("RequestPermission"),
					   on_request_permission, c);
	}

	const int n = enum_cameras(cams, MAX_CAMERAS);

	obs_property_t *list = obs_properties_add_list(props, "camera_id", obs_module_text("Camera"),
						       OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	if (n < 0) {
		obs_property_list_add_string(list, obs_module_text("Camera.EnumFailed"), "");
	} else if (n == 0) {
		obs_property_list_add_string(list, obs_module_text("Camera.NoneAvailable"), "");
	} else {
		for (int i = 0; i < n; i++) {
			char text[CAMERA_ID_LEN + 160];
			if (cams[i].focal_35mm > 0) {
				char mm[16];
				snprintf(mm, sizeof(mm), "%d", cams[i].focal_35mm);
				const char *args[] = {facing_name(cams[i].facing), cams[i].id,
						      lens_kind_name(cams[i].focal_35mm), mm};
				const bool multi = cams[i].logical_multi && cams[i].zoom_min < 0.99f;
				format_locale_args(text, sizeof(text),
						   multi ? "Camera.ItemFormatLensMulti" : "Camera.ItemFormatLens",
						   args, 4);
			} else {
				const char *args[] = {facing_name(cams[i].facing), cams[i].id};
				format_locale_args(text, sizeof(text), "Camera.ItemFormat", args, 2);
			}
			obs_property_list_add_string(list, text, cams[i].id);
		}
	}
	obs_property_set_long_description(list, obs_module_text("Camera.Description"));
	obs_property_set_modified_callback2(list, on_camera_prop_modified, c);

	/* 画面旋转：SENSOR_ORIENTATION 仅表示传感器安装角度，实际方向还取决于显示旋转与
	 * 前置镜像，且本插件不查询 Display.getRotation，因此不自动推断旋转，而是提供显式
	 * 旋转属性（默认不旋转）。相机下拉项中展示传感器角度供参考。 */
	obs_property_t *rot = obs_properties_add_list(props, "rotation", obs_module_text("Rotation"), OBS_COMBO_TYPE_LIST,
						      OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(rot, obs_module_text("Rotation.None"), 0);
	obs_property_list_add_int(rot, obs_module_text("Rotation.90"), 90);
	obs_property_list_add_int(rot, obs_module_text("Rotation.180"), 180);
	obs_property_list_add_int(rot, obs_module_text("Rotation.270"), 270);

	obs_property_t *sizes = obs_properties_add_list(props, "cap_size", obs_module_text("Resolution"),
							OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_set_long_description(sizes, obs_module_text("Resolution.Description"));
	obs_property_set_modified_callback2(sizes, on_camera_prop_modified, c);

	obs_property_t *fpsl = obs_properties_add_list(props, "fps", obs_module_text("FrameRate"), OBS_COMBO_TYPE_LIST,
						       OBS_COMBO_FORMAT_STRING);
	obs_property_set_long_description(fpsl, obs_module_text("FrameRate.Description"));

	obs_property_t *gpu = obs_properties_add_bool(props, "gpu_passthrough", obs_module_text("GpuPassthrough"));
	obs_property_set_long_description(gpu, obs_module_text("GpuPassthrough.Description"));
	obs_property_set_modified_callback2(gpu, on_camera_prop_modified, c);

	obs_property_t *dr_prop = obs_properties_add_list(props, "dynamic_range", obs_module_text("DynamicRange"),
							  OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_set_long_description(dr_prop, obs_module_text("DynamicRange.Description"));
	obs_property_set_modified_callback2(dr_prop, on_camera_prop_modified, c);

	obs_property_t *zoom = obs_properties_add_float_slider(props, "zoom_ratio", obs_module_text("ZoomRatio"), 1.0,
							       1.0, 0.05);
	obs_property_set_long_description(zoom, obs_module_text("ZoomRatio.Description"));

	obs_data_t *live = c ? obs_source_get_settings(c->source) : NULL;
	populate_camera_cap_props(props, c, live, c ? c->camera_id : "",
				  c ? c->cap_w_pref : CAP_MAX_WIDTH, c ? c->cap_h_pref : CAP_MAX_HEIGHT,
				  c ? c->fps_lo_pref : DEFAULT_TARGET_FPS, c ? c->fps_hi_pref : DEFAULT_TARGET_FPS,
				  c ? (os_atomic_load_long(&c->gpu_passthrough_pref) != 0) : true,
				  c ? os_atomic_load_long(&c->color_space_pref) : VIDEO_CS_DEFAULT,
				  c ? os_atomic_load_long(&c->color_range_pref) : VIDEO_RANGE_DEFAULT,
				  c ? (int32_t)os_atomic_load_long(&c->dynamic_range_pref) : CAM_DR_SDR);
	if (live)
		obs_data_release(live);

	obs_property_t *cs = obs_properties_add_list(props, "colorspace", obs_module_text("ColorSpace"),
						     OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(cs, obs_module_text("ColorSpace.Auto"), VIDEO_CS_DEFAULT);
	obs_property_list_add_int(cs, obs_module_text("ColorSpace.601"), VIDEO_CS_601);
	obs_property_list_add_int(cs, obs_module_text("ColorSpace.709"), VIDEO_CS_709);
	obs_property_set_long_description(cs, obs_module_text("ColorSpace.Description"));
	obs_property_set_modified_callback2(cs, on_camera_prop_modified, c);

	obs_property_t *range = obs_properties_add_list(props, "color_range", obs_module_text("ColorRange"),
						       OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(range, obs_module_text("ColorRange.CameraDefault"), VIDEO_RANGE_DEFAULT);
	obs_property_list_add_int(range, obs_module_text("ColorRange.Partial"), VIDEO_RANGE_PARTIAL);
	obs_property_list_add_int(range, obs_module_text("ColorRange.Full"), VIDEO_RANGE_FULL);
	obs_property_set_modified_callback2(range, on_camera_prop_modified, c);

	if (c) {
		struct dstr state;
		char asked_fps[128];
		char err_copy[512];
		bool is_capturing = false;
		int32_t snap_w = 0, snap_h = 0, snap_flo = 0, snap_fhi = 0, snap_dr = CAM_DR_SDR;

		pthread_mutex_lock(&c->mtx);
		is_capturing = (c->s.img.reader || c->s.gpu_reader) && c->s.session_id > 0;
		snap_w = c->s.width;
		snap_h = c->s.height;
		snap_flo = c->s.fps_lo;
		snap_fhi = c->s.fps_hi;
		snap_dr = c->s.gpu_mode ? c->s.dynamic_range : CAM_DR_SDR;
		pthread_mutex_unlock(&c->mtx);

		get_error_text(c, err_copy, sizeof(err_copy));
		const uint64_t snap_out = atomic_load(&c->frames_out);
		const uint64_t snap_dropped = atomic_load(&c->frames_dropped);

		const char *mode_text = os_atomic_load_long(&c->gpu_active) ? obs_module_text("Mode.Gpu")
									    : obs_module_text("Mode.Cpu");
		const char *dr_suffix = (snap_dr != CAM_DR_SDR) ? dynamic_range_name(snap_dr) : NULL;
		if (snap_fhi > 0) {
			if (dr_suffix)
				snprintf(asked_fps, sizeof(asked_fps), "%d-%dfps · %s · %s", (int)snap_flo,
					 (int)snap_fhi, mode_text, dr_suffix);
			else
				snprintf(asked_fps, sizeof(asked_fps), "%d-%dfps · %s", (int)snap_flo, (int)snap_fhi,
					 mode_text);
		} else {
			if (dr_suffix)
				snprintf(asked_fps, sizeof(asked_fps), "%s · %s · %s",
					 obs_module_text("State.DefaultFps"), mode_text, dr_suffix);
			else
				snprintf(asked_fps, sizeof(asked_fps), "%s · %s", obs_module_text("State.DefaultFps"),
					 mode_text);
		}
		if (is_capturing) {
			char wb[16], hb[16], fob[24], fdb[24];
			snprintf(wb, sizeof(wb), "%d", (int) snap_w);
			snprintf(hb, sizeof(hb), "%d", (int) snap_h);
			snprintf(fob, sizeof(fob), "%llu", (unsigned long long) snap_out);
			snprintf(fdb, sizeof(fdb), "%llu", (unsigned long long) snap_dropped);
			const char *args[] = {wb, hb, asked_fps, fob, fdb};
			obs_android_format_locale(&state, obs_module_text("State.Capturing"), args, 5);
		} else if (err_copy[0]) {
			const char *args[] = {err_copy};
			obs_android_format_locale(&state, obs_module_text("State.Error"), args, 1);
		} else {
			char fob[24], fdb[24];
			snprintf(fob, sizeof(fob), "%llu", (unsigned long long) snap_out);
			snprintf(fdb, sizeof(fdb), "%llu", (unsigned long long) snap_dropped);
			const char *args[] = {fob, fdb};
			obs_android_format_locale(&state, obs_module_text("State.Idle"), args, 2);
		}
		obs_properties_add_text(props, "cap_state", state.array ? state.array : "", OBS_TEXT_INFO);
		dstr_free(&state);
	}

	return props;
}

struct obs_source_info camera2_input_info = {
	.id = "android_camera_input",
	.type = OBS_SOURCE_TYPE_INPUT,
	/* 混合架构：默认走 GPU 零拷贝直通（OBS_SOURCE_CUSTOM_DRAW + video_render）；
	 * 手动色彩覆写、启用异步视频滤镜或设备不支持时无缝回退 CPU 异步帧路径（OBS_SOURCE_ASYNC_VIDEO）。 */
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_DO_NOT_DUPLICATE,
	.get_name = camera2_getname,
	.create = camera2_create,
	.destroy = camera2_destroy,
	.show = camera2_show,
	.hide = camera2_hide,
	.activate = camera2_activate,
	.deactivate = camera2_deactivate,
	/* f 腿的驱动：交还/重开/失联重建/GPU回退全在这一拍里（见 camera2_video_tick 上面那三条规矩）。 */
	.video_tick = camera2_video_tick,
	.video_render = camera2_video_render,
	.video_get_color_space = camera2_get_color_space,
	.get_width = camera2_get_width,
	.get_height = camera2_get_height,
	.update = camera2_update,
	.get_defaults = camera2_get_defaults,
	.get_properties = camera2_properties,
	.icon_type = OBS_ICON_TYPE_CAMERA,
};

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("android-camera", "en-US")

bool obs_module_load(void)
{
	obs_register_source(&camera2_input_info);

	/* obs_register_source 返回 void，需主动查询 flags 以确认注册是否被 libobs 接受。 */
	const uint32_t flags = obs_get_source_output_flags("android_camera_input");
	if (!flags) {
		blog(LOG_ERROR, "android-camera: 注册源类型 'android_camera_input' 失败，请查看 libobs 错误日志");
		return false;
	}

	blog(LOG_INFO, "android-camera: 已注册源类型 'android_camera_input'（flags=0x%x）", (unsigned) flags);

	/* 模块加载时尝试数一遍并打日志（若 AppContext 尚未注册则优雅跳过，建源时会再次枚举）。 */
	if (camera2_jni_ready()) {
		struct camera2_info cams[MAX_CAMERAS];
		const int n = enum_cameras(cams, MAX_CAMERAS);
		blog(LOG_INFO, "android-camera: 模块加载时检测到 %d 台相机", n);
	}
	log_camera_bus_state("模块加载");

	return true;
}
