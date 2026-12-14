/* SPDX-License-Identifier: GPL-2.0-or-later */
// 阶段 2 第 1 项：AAudio 采集源（内置麦克风 / 有线耳机麦克风 / USB 声卡）。
//
// A4（阶段 2 第 4 项）在它上面加了"选哪台输入设备"：设备 id 只能由 Java 的
// AudioDeviceInfo.getId() 给出（AAudio 自己枚举不了），所以清单走 libobs 的
// obs_android_audio_* 总线，本插件只做"拿 id → setDeviceId → 回读实到 id"。
//
// 此源负责 AAudio 输入。采集卡自带 USB 音频由 UVC 插件处理。
//
// 为什么这里不需要任何"音频输出后端"：libobs 的主音频链是 media-io/audio-io.c 里
// 自建的软件回调混合线程（audio_output_open 只 pthread_create + 建 mixer，不开设备），
// 所以 obs_reset_audio() 在 Android 上直接可用；AAudio 只在往扬声器监听时才需要，
// 那是阶段 5 的事。

#include <aaudio/AAudio.h>

#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <obs-module.h>
#include <obs-android.h>
#include <util/platform.h>
#include <util/threading.h>
#include <util/util_uint64.h>

/* Resolve API 36 MMAP entry points dynamically for builds targeting API 29. */
typedef int32_t (*fn_aaudio_set_mmap_policy)(int32_t);
typedef int32_t (*fn_aaudio_platform_mmap_policy)(int32_t device, int32_t direction);
typedef bool (*fn_aaudio_stream_is_mmap_used)(AAudioStream *);

static struct {
	fn_aaudio_set_mmap_policy set;
	fn_aaudio_platform_mmap_policy platform;
	fn_aaudio_stream_is_mmap_used used;
} g_mmap;

static void mmapResolveOnce(void)
{
	/* RTLD_NOW：一次把符号解析干净。libaaudio 本来就在进程的依赖图里，这里拿到的
	 * 是同一个库的句柄，只是用来按名字问"有没有这几个 API 36 的入口"。 */
	void *h = dlopen("libaaudio.so", RTLD_NOW | RTLD_LOCAL);
	if (!h) {
		blog(LOG_WARNING, "aaudio: 无法加载 libaaudio.so，MMAP 状态查询不可用");
		return;
	}

	g_mmap.set = (fn_aaudio_set_mmap_policy)dlsym(h, "AAudio_setMMapPolicy");
	g_mmap.platform = (fn_aaudio_platform_mmap_policy)dlsym(h, "AAudio_getPlatformMMapPolicy");
	g_mmap.used = (fn_aaudio_stream_is_mmap_used)dlsym(h, "AAudioStream_isMMapUsed");

	blog(LOG_INFO, "aaudio: MMAP 接口解析完成 (API 36+)：set=%p，platform=%p，isUsed=%p%s",
	     (void *)g_mmap.set, (void *)g_mmap.platform, (void *)g_mmap.used,
	     (g_mmap.set || g_mmap.used) ? "" : "（当前系统未提供相关符号，MMAP 控制不可用）");
}

static inline void mmapResolve(void)
{
	static pthread_once_t once = PTHREAD_ONCE_INIT;
	pthread_once(&once, mmapResolveOnce);
}

/* 实际影响 AAudio 流的用户请求参数：与运行时实际参数分离，避免回退时覆写配置，
 * 也用于在 aaudio_update() 中做差异比对，避免无关属性变更导致音频流中断重开。 */
struct aaudio_config {
	int32_t device_id;
	int32_t sample_rate;
	int32_t channels;
	aaudio_input_preset_t preset;
	int32_t sharing_mode;
	int32_t perf_mode;
	int32_t mmap_policy; /* AAUDIO_UNSPECIFIED 表示"不碰这个开关" */
};

enum aaudio_status {
	AAUDIO_STATUS_STOPPED = 0,
	AAUDIO_STATUS_NO_BUS,
	AAUDIO_STATUS_NO_PERMISSION,
	AAUDIO_STATUS_WAIT_DEVICE,
	AAUDIO_STATUS_STARTING,
	AAUDIO_STATUS_CAPTURING,
	AAUDIO_STATUS_OPEN_FAILED,
	AAUDIO_STATUS_UNSUPPORTED_FORMAT,
};

struct aaudio_ui_snapshot {
	enum aaudio_status status;
	int32_t rate;
	int32_t nch;
	enum audio_format obf;
	int32_t saved_device_id;
	int32_t resolved_device_id;
	int32_t saved_device_type;
	int32_t saved_sample_rate;
	char saved_product[OBS_ANDROID_AUDIO_PRODUCT_LEN];
	char saved_label[OBS_ANDROID_AUDIO_LABEL_LEN];
};

struct aaudio_source {
	obs_source_t *source;

	AAudioStream *stream;
	pthread_mutex_t lifecycle_mtx;
	pthread_mutex_t state_mtx; /* 保护 ui 快照与 cfg.device_id 同步，锁序永远为 lifecycle_mtx -> state_mtx */
	pthread_t thread;
	bool thread_started;
	bool activated;
	atomic_bool stopping;
	atomic_bool destroying;
	atomic_bool advanced_expanded;
	atomic_bool output_allowed;
	os_event_t *wake_event;

	/* 用户请求配置（不被开流格式回退覆写；USB 唯一身份换号时受 state_mtx 保护同步 device_id） */
	struct aaudio_config cfg;
	/* 设备身份持久化信息：用于防 ID 复用错选、离线展示真实名称及唯一产品名找回。 */
	char product[OBS_ANDROID_AUDIO_PRODUCT_LEN];
	int32_t saved_device_type;

	/* 仅由属性面板读取的线程安全快照 */
	struct aaudio_ui_snapshot ui;

	uint32_t last_pushes;
	uint32_t stream_pushes_base;
	uint64_t dropped_fast;
	uint64_t clock_start_ns;        /* 本次流的实时基准；重开时清零 */
	uint64_t frames_pushed;         /* 已推送的音频时长（帧数） */
	_Atomic uint64_t raw_cb_frames; /* 丢弃门控前累计的原始回调帧数，供空转检测使用 */
	uint64_t last_raw_cb_frames;
	uint32_t fast_rate_strikes;
	uint64_t last_rate_check_ns;
	uint64_t last_push_ns;

	/* 本次真正要用的设备（总线确认过的那台），-1 = 不知道；active_device_id > 0 表示严格指定设备 */
	int32_t resolved_type;
	_Atomic int32_t active_device_id;

	/* open 之后从 AAudio 读回来的实际参数 —— 共享模式下系统可能改这三个值 */
	int32_t rate;
	int32_t nch;
	enum audio_format obf;
	enum speaker_layout layout;

	_Atomic uint32_t pushes;
	_Atomic uint64_t frames_total;
	_Atomic int32_t last_peak;
	_Atomic int32_t last_cb_frames;
	uint32_t last_logged_pushes;
};

static aaudio_input_preset_t parse_preset(const char *s)
{
	if (!s)
		return AAUDIO_INPUT_PRESET_GENERIC;
	if (strcmp(s, "camcorder") == 0)
		return AAUDIO_INPUT_PRESET_CAMCORDER;
	if (strcmp(s, "voice_recognition") == 0)
		return AAUDIO_INPUT_PRESET_VOICE_RECOGNITION;
	if (strcmp(s, "voice_communication") == 0)
		return AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION;
	if (strcmp(s, "unprocessed") == 0)
		return AAUDIO_INPUT_PRESET_UNPROCESSED;
	return AAUDIO_INPUT_PRESET_GENERIC;
}

static const char *preset_name(aaudio_input_preset_t p)
{
	switch (p) {
	case AAUDIO_INPUT_PRESET_CAMCORDER:
		return "camcorder";
	case AAUDIO_INPUT_PRESET_VOICE_RECOGNITION:
		return "voice_recognition";
	case AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION:
		return "voice_communication";
	case AAUDIO_INPUT_PRESET_UNPROCESSED:
		return "unprocessed";
	default:
		return "generic";
	}
}

/* 快照缓冲的条目上限：与 ObsAudioHost.MAX_ENTRIES、壳侧 obs_audio_host.cpp 的数组同为 16。
 * 三处不一致时以"截断 + 如实报数"为准，不会越界。 */
#define AUDIO_DEV_MAX 16

/* --- A4：三组设置项字符串 ↔ AAudio 枚举 ---------------------------------------
 * NDK 常量值：SHARING_MODE_EXCLUSIVE=0 / SHARED=1；PERFORMANCE_MODE_NONE=10 /
 * POWER_SAVING=11 / LOW_LATENCY=12；POLICY_NEVER=1 / AUTO=2 / ALWAYS=3。
 * 常量都能用，只有 AAudio_setMMapPolicy() 那组函数不行，所以上面才改成 dlsym。
 *
 * AAUDIO_PERFORMANCE_MODE_POWER_SAVING 不支持输入流，UI 已移除该选项，
 * 旧场景配置中的 "power_saving" 在此处静默映射为 NONE 保持兼容。 */
static int32_t parse_sharing_mode(const char *s)
{
	if (s && strcmp(s, "exclusive") == 0)
		return AAUDIO_SHARING_MODE_EXCLUSIVE;
	return AAUDIO_SHARING_MODE_SHARED;
}

static const char *sharing_mode_text(int32_t m)
{
	return (m == AAUDIO_SHARING_MODE_EXCLUSIVE) ? "exclusive" : "shared";
}

static int32_t parse_perf_mode(const char *s)
{
	if (s && strcmp(s, "low_latency") == 0)
		return AAUDIO_PERFORMANCE_MODE_LOW_LATENCY;
	return AAUDIO_PERFORMANCE_MODE_NONE;
}

static const char *perf_mode_text(int32_t m)
{
	switch (m) {
	case AAUDIO_PERFORMANCE_MODE_LOW_LATENCY:
		return "low_latency";
	case AAUDIO_PERFORMANCE_MODE_POWER_SAVING:
		return "power_saving";
	default:
		return "none";
	}
}

static int32_t parse_mmap_policy(const char *s)
{
	if (s && strcmp(s, "never") == 0)
		return AAUDIO_POLICY_NEVER;
	if (s && strcmp(s, "auto") == 0)
		return AAUDIO_POLICY_AUTO;
	if (s && strcmp(s, "always") == 0)
		return AAUDIO_POLICY_ALWAYS;
	return AAUDIO_UNSPECIFIED;
}

static const char *mmap_policy_text(int32_t p)
{
	switch (p) {
	case AAUDIO_POLICY_NEVER:
		return "never";
	case AAUDIO_POLICY_AUTO:
		return "auto";
	case AAUDIO_POLICY_ALWAYS:
		return "always";
	default:
		return "unspecified";
	}
}

#define AAUDIO_RESELECT_PREFIX "select:"

static void aaudio_parse_config(obs_data_t *settings, struct aaudio_config *cfg, bool *out_force_reselect)
{
	/* device_id 在 settings 里是**字符串**（十进制），不是整数。前端拿它走的是
	 * LoadListValues → obs_property_list_item_string（只读 OBS_COMBO_FORMAT_STRING），
	 * 而"音频设备"这个属性名在仓里所有兄弟插件（linux-pulseaudio / linux-alsa /
	 * mac-capture）都是 STRING 格式；OBSBasic::ResetAudioDevice 也用
	 * obs_data_set_string 往这个键写。
	 * 若当前离线设备与在线设备发生 ID 冲突，冲突在线项会使用 "select:<id>" 区分，
	 * 解析时剥离前缀并标记 force_reselect 表示用户主动改选了该占号设备。 */
	const char *dev = obs_data_get_string(settings, "device_id");
	bool force_reselect = false;
	if (dev && strncmp(dev, AAUDIO_RESELECT_PREFIX, sizeof(AAUDIO_RESELECT_PREFIX) - 1) == 0) {
		force_reselect = true;
		dev += sizeof(AAUDIO_RESELECT_PREFIX) - 1;
	}
	if (out_force_reselect)
		*out_force_reselect = force_reselect;
	cfg->device_id = (int32_t)strtol(dev ? dev : "0", NULL, 10);
	cfg->sample_rate = (int32_t)obs_data_get_int(settings, "sample_rate");
	cfg->channels = (int32_t)obs_data_get_int(settings, "channels");
	cfg->preset = parse_preset(obs_data_get_string(settings, "input_preset"));
	cfg->sharing_mode = parse_sharing_mode(obs_data_get_string(settings, "sharing_mode"));
	cfg->perf_mode = parse_perf_mode(obs_data_get_string(settings, "performance_mode"));
	cfg->mmap_policy = parse_mmap_policy(obs_data_get_string(settings, "mmap_policy"));

	if (cfg->channels < 1 || cfg->channels > 2) {
		blog(LOG_WARNING, "aaudio: 请求的声道数 %d 不在 1~2 范围内，已回退为 2 声道", (int)cfg->channels);
		cfg->channels = 2;
	}
	if (cfg->sample_rate < 8000 || cfg->sample_rate > 192000)
		cfg->sample_rate = 0; /* 0 = AAUDIO_UNSPECIFIED，交给系统 */
}

static bool aaudio_config_equal(const struct aaudio_config *a, const struct aaudio_config *b)
{
	return a->device_id == b->device_id && a->sample_rate == b->sample_rate && a->channels == b->channels &&
	       a->preset == b->preset && a->sharing_mode == b->sharing_mode && a->perf_mode == b->perf_mode &&
	       a->mmap_policy == b->mmap_policy;
}

static void aaudio_notify_properties(struct aaudio_source *data)
{
	if (!data || !data->source || atomic_load_explicit(&data->destroying, memory_order_relaxed))
		return;
	obs_source_update_properties(data->source);
}

/* 仅更新 UI 快照并返回是否发生变化，绝不在主线程同步回调（如 aaudio_update）中直接触发
 * obs_source_update_properties()，以免 ReloadProperties() 同步销毁正在执行回调的 WidgetInfo。 */
static bool aaudio_set_status(struct aaudio_source *data, enum aaudio_status status, int32_t rate, int32_t nch,
			      enum audio_format obf)
{
	bool changed = false;
	pthread_mutex_lock(&data->state_mtx);
	if (data->ui.status != status || data->ui.rate != rate || data->ui.nch != nch || data->ui.obf != obf) {
		data->ui.status = status;
		data->ui.rate = rate;
		data->ui.nch = nch;
		data->ui.obf = obf;
		changed = true;
	}
	pthread_mutex_unlock(&data->state_mtx);
	return changed;
}

static void aaudio_update_saved_ui_config(struct aaudio_source *data, const struct aaudio_config *cfg,
					  int32_t resolved_device_id, int32_t device_type, const char *product,
					  const char *label)
{
	pthread_mutex_lock(&data->state_mtx);
	if (data->ui.saved_device_id != cfg->device_id && (!label || !label[0]))
		data->ui.saved_label[0] = '\0';
	if (data->ui.saved_device_id != cfg->device_id && (!product || !product[0]))
		data->ui.saved_product[0] = '\0';
	data->ui.saved_device_id = cfg->device_id;
	data->ui.resolved_device_id = resolved_device_id;
	data->ui.saved_device_type = device_type;
	data->ui.saved_sample_rate = cfg->sample_rate;
	if (product && product[0])
		snprintf(data->ui.saved_product, sizeof(data->ui.saved_product), "%s", product);
	else if (cfg->device_id <= 0)
		data->ui.saved_product[0] = '\0';
	if (label && label[0])
		snprintf(data->ui.saved_label, sizeof(data->ui.saved_label), "%s", label);
	else if (cfg->device_id <= 0)
		data->ui.saved_label[0] = '\0';
	pthread_mutex_unlock(&data->state_mtx);
}

static void aaudio_stream_close(struct aaudio_source *data)
{
	atomic_store_explicit(&data->output_allowed, false, memory_order_release);
	if (!data->stream)
		return;

	aaudio_result_t res = AAudioStream_close(data->stream);
	if (res != AAUDIO_OK)
		blog(LOG_WARNING, "aaudio: AAudioStream_close 返回 %d (%s)", (int)res,
		     AAudio_convertResultToText(res));
	data->stream = NULL;
	atomic_store_explicit(&data->active_device_id, AAUDIO_UNSPECIFIED, memory_order_release);
}

static const char *aaudio_mmap_used_text(AAudioStream *stream)
{
	if (!g_mmap.used)
		return "查询接口缺失(需 API 36)";
	return g_mmap.used(stream) ? "是" : "否";
}

static bool aaudio_map_format(aaudio_format_t fmt, enum audio_format *out_obf)
{
	switch (fmt) {
	case AAUDIO_FORMAT_PCM_FLOAT:
		*out_obf = AUDIO_FORMAT_FLOAT;
		return true;
	case AAUDIO_FORMAT_PCM_I16:
		*out_obf = AUDIO_FORMAT_16BIT;
		return true;
	default:
		return false;
	}
}

static bool aaudio_map_layout(int32_t nch, enum speaker_layout *out_layout)
{
	if (nch == 1) {
		*out_layout = SPEAKERS_MONO;
		return true;
	}
	if (nch == 2) {
		*out_layout = SPEAKERS_STEREO;
		return true;
	}
	return false;
}

/* 将确认后的设备身份绑定到对应 identity_id 持久化到 settings。
 * 仅当内容变化时写回；sync_device_id 为真时同时更新 "device_id"（用于 USB 换号重连或
 * "select:<id>" 归一化）。 */
static bool aaudio_persist_device_identity(struct aaudio_source *data, int32_t identity_id, bool sync_device_id,
					   const char *product, int32_t type, const char *label)
{
	if (!data || !data->source || atomic_load_explicit(&data->destroying, memory_order_relaxed))
		return false;
	obs_data_t *s = obs_source_get_settings(data->source);
	if (!s)
		return false;

	bool changed = false;
	if (sync_device_id && identity_id > 0) {
		char id_str[16];
		snprintf(id_str, sizeof(id_str), "%d", (int)identity_id);
		const char *cur_id = obs_data_get_string(s, "device_id");
		if (!cur_id || strcmp(cur_id, id_str) != 0) {
			obs_data_set_string(s, "device_id", id_str);
			changed = true;
		}
	}

	const int32_t cur_identity_id = (int32_t)obs_data_get_int(s, "device_identity_id");
	if (!obs_data_has_user_value(s, "device_identity_id") || cur_identity_id != identity_id) {
		obs_data_set_int(s, "device_identity_id", identity_id);
		changed = true;
	}

	const char *want_prod = product ? product : "";
	const char *cur_prod = obs_data_get_string(s, "device_product");
	if (!cur_prod || strcmp(cur_prod, want_prod) != 0) {
		obs_data_set_string(s, "device_product", want_prod);
		changed = true;
	}

	const int32_t cur_type = (int32_t)obs_data_get_int(s, "device_type");
	if (!obs_data_has_user_value(s, "device_type") || cur_type != type) {
		obs_data_set_int(s, "device_type", type);
		changed = true;
	}

	const char *want_label = label ? label : "";
	const char *cur_label = obs_data_get_string(s, "device_label");
	if (!cur_label || strcmp(cur_label, want_label) != 0) {
		obs_data_set_string(s, "device_label", want_label);
		changed = true;
	}

	obs_data_release(s);
	return changed;
}

static bool aaudio_load_identity_from_settings(obs_data_t *settings, int32_t target_device_id, bool allow_legacy,
					       char *out_product, size_t prod_size, int32_t *out_type, char *out_label,
					       size_t label_size)
{
	out_product[0] = '\0';
	out_label[0] = '\0';
	*out_type = -1;

	if (target_device_id <= 0 || !settings)
		return false;

	const bool has_bound_id = obs_data_has_user_value(settings, "device_identity_id");
	if (has_bound_id) {
		const int32_t bound_id = (int32_t)obs_data_get_int(settings, "device_identity_id");
		if (bound_id != target_device_id)
			return false;
	} else if (!allow_legacy) {
		return false;
	}

	const char *saved_prod = obs_data_get_string(settings, "device_product");
	const char *saved_label = obs_data_get_string(settings, "device_label");
	const int32_t saved_type = (int32_t)obs_data_get_int(settings, "device_type");
	const bool has_type = obs_data_has_user_value(settings, "device_type") && saved_type >= 0;

	if ((!saved_prod || !saved_prod[0]) && (!saved_label || !saved_label[0]) && !has_type)
		return false;

	if (saved_prod && saved_prod[0])
		snprintf(out_product, prod_size, "%s", saved_prod);
	if (has_type)
		*out_type = saved_type;
	if (saved_label && saved_label[0])
		snprintf(out_label, label_size, "%s", saved_label);
	else if (saved_prod && saved_prod[0])
		snprintf(out_label, label_size, "%s", saved_prod);
	return true;
}

static bool aaudio_identity_conflicts_fields(int32_t saved_type, const char *saved_product,
					     const struct obs_android_audio_device *dev)
{
	if (saved_type >= 0 && dev->type != saved_type)
		return true;
	if (saved_product && saved_product[0] && dev->product[0] && strcmp(dev->product, saved_product) != 0)
		return true;
	return false;
}

static bool aaudio_device_identity_conflicts(const struct aaudio_source *data,
					     const struct obs_android_audio_device *dev)
{
	return aaudio_identity_conflicts_fields(data->saved_device_type, data->product, dev);
}

/* 把 settings 里的 device_id 拿到总线清单上对一遍，决定到底要不要向 AAudio 指名设备。
 * 返回 false 表示用户明确指定了某台设备，但当前在线列表中不存在该设备 —— 此时停止采集并等待
 * 恢复，而不是未经预期静默切回手机内置麦克风。 */
static bool aaudio_resolve_device(struct aaudio_source *data, int32_t *out_id, bool *out_ui_changed)
{
	*out_id = AAUDIO_UNSPECIFIED;
	data->resolved_type = -1;

	pthread_mutex_lock(&data->state_mtx);
	const int32_t req_id = data->cfg.device_id;
	pthread_mutex_unlock(&data->state_mtx);

	if (req_id <= 0) {
		blog(LOG_INFO, "aaudio: 音频输入设备使用系统默认设备");
		return true;
	}

	struct obs_android_audio_device devs[AUDIO_DEV_MAX];
	int n = obs_android_audio_enum_devices(devs, AUDIO_DEV_MAX);

	if (n < 0) {
		blog(LOG_WARNING,
		     "aaudio: 音频宿主接口不可用（未注册或设备枚举失败），无法校验设备 id=%d，将直接交由 AAudio 选择",
		     (int)req_id);
		*out_id = req_id;
		return true;
	}

	for (int i = 0; i < n; i++) {
		if (devs[i].id != req_id)
			continue;

		if (aaudio_device_identity_conflicts(data, &devs[i])) {
			blog(LOG_WARNING,
			     "aaudio: 设备 id=%d 已被其他设备占用（期望 type=%d product='%s'，实际 type=%d product='%s'），"
			     "跳过该 ID 并尝试按设备身份重新匹配",
			     (int)devs[i].id, (int)data->saved_device_type, data->product, (int)devs[i].type,
			     devs[i].product);
			break;
		}

		*out_id = devs[i].id;
		data->resolved_type = devs[i].type;
		data->saved_device_type = devs[i].type;
		const char *display_label = devs[i].label[0] ? devs[i].label : devs[i].product;
		snprintf(data->product, sizeof(data->product), "%s", devs[i].product);
		aaudio_update_saved_ui_config(data, &data->cfg, devs[i].id, data->saved_device_type, data->product,
					      display_label);
		aaudio_persist_device_identity(data, devs[i].id, false, data->product, data->saved_device_type,
					       display_label);
		blog(LOG_INFO, "aaudio: 已通过总线确认设备 id=%d type=%d（%s），当前清单共 %d 台", (int)devs[i].id,
		     (int)devs[i].type, display_label, n);
		if (!devs[i].is_source)
			blog(LOG_WARNING, "aaudio: 所选设备在清单中标记为 is_source=false，可能无法打开采集流");
		return true;
	}

	/* USB 设备复位/重插后 id 可能换号，仅当 (type, product) 在当前在线输入设备中唯一匹配时
	 * 找回同一台，并同步更新保存的 device_id 与 UI 快照，避免面板仍显示旧 ID（已断开/错设备）。 */
	if (data->product[0]) {
		int match_idx = -1;
		int match_count = 0;
		for (int i = 0; i < n; i++) {
			if (!devs[i].is_source || devs[i].id <= 0)
				continue;
			if (data->saved_device_type >= 0 && devs[i].type != data->saved_device_type)
				continue;
			if (strcmp(devs[i].product, data->product) != 0)
				continue;
			match_idx = i;
			match_count++;
		}
		if (match_count == 1 && match_idx >= 0) {
			const int32_t new_id = devs[match_idx].id;
			*out_id = new_id;
			data->resolved_type = devs[match_idx].type;
			const char *display_label =
				devs[match_idx].label[0] ? devs[match_idx].label : devs[match_idx].product;
			pthread_mutex_lock(&data->state_mtx);
			const bool id_changed = (data->cfg.device_id != new_id || data->ui.resolved_device_id != new_id);
			data->cfg.device_id = new_id;
			data->ui.saved_device_id = new_id;
			data->ui.resolved_device_id = new_id;
			data->ui.saved_device_type = data->saved_device_type;
			snprintf(data->ui.saved_product, sizeof(data->ui.saved_product), "%s", data->product);
			if (display_label && display_label[0])
				snprintf(data->ui.saved_label, sizeof(data->ui.saved_label), "%s", display_label);
			pthread_mutex_unlock(&data->state_mtx);
			aaudio_persist_device_identity(data, new_id, true, data->product, data->saved_device_type,
						       display_label);
			if (id_changed && out_ui_changed)
				*out_ui_changed = true;
			blog(LOG_INFO, "aaudio: 设备 id 变更（%d -> %d），已按唯一设备身份同步更新（%s）",
			     (int)req_id, (int)new_id, devs[match_idx].product);
			return true;
		}
		if (match_count > 1) {
			blog(LOG_WARNING,
			     "aaudio: 检测到 %d 台同名同类型设备（%s），无法唯一确认目标设备，等待用户重新选择",
			     match_count, data->product);
		}
	}

	pthread_mutex_lock(&data->state_mtx);
	if (data->ui.resolved_device_id != 0) {
		data->ui.resolved_device_id = 0;
		if (out_ui_changed)
			*out_ui_changed = true;
	}
	pthread_mutex_unlock(&data->state_mtx);

	blog(LOG_WARNING, "aaudio: 指定的设备 id=%d 当前不在线（列表共 %d 台），等待设备重新连接而不回退内置麦克风",
	     (int)req_id, n);
	return false;
}

static aaudio_data_callback_result_t aaudio_data_cb(AAudioStream *stream, void *user, void *audio, int32_t frames);

static bool aaudio_stream_open(struct aaudio_source *data, bool *out_notify)
{
	int32_t want_id = AAUDIO_UNSPECIFIED;
	if (!aaudio_resolve_device(data, &want_id, out_notify)) {
		if (aaudio_set_status(data, AAUDIO_STATUS_WAIT_DEVICE, 0, 0, AUDIO_FORMAT_UNKNOWN) && out_notify)
			*out_notify = true;
		return false;
	}

	AAudioStreamBuilder *builder = NULL;
	aaudio_result_t res = AAudio_createStreamBuilder(&builder);
	if (res != AAUDIO_OK || !builder) {
		blog(LOG_ERROR, "aaudio: AAudio_createStreamBuilder 返回 %d (%s)", (int)res,
		     AAudio_convertResultToText(res));
		if (aaudio_set_status(data, AAUDIO_STATUS_OPEN_FAILED, 0, 0, AUDIO_FORMAT_UNKNOWN) && out_notify)
			*out_notify = true;
		return false;
	}

	AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_INPUT);
	AAudioStreamBuilder_setSharingMode(builder, data->cfg.sharing_mode);
	AAudioStreamBuilder_setPerformanceMode(builder, data->cfg.perf_mode);
	/* 格式/采样率/声道数在下面按尝试逐次设置：实测（小米平板 25053RP5CC / Android 16）
	 * USB 采集卡的输入 profile 只声明 PCM_16_BIT 与 PCM_24_BIT_PACKED。AAudio 在未指定
	 * 格式时缺省就是 FLOAT，AudioPolicyManager 会据此挑 24bit profile 并打开失败，
	 * 最终 getInputForAttr 返回 -38(ENOSYS)、AAudio 包成 -895(INVALID_STATE)——
	 * 连"系统默认麦"也一样。所以必须先问 16bit。 */
	AAudioStreamBuilder_setInputPreset(builder, data->cfg.preset);
	/* 必须在 open 之前挂回调。 */
	AAudioStreamBuilder_setDataCallback(builder, aaudio_data_cb, data);

	if (want_id != AAUDIO_UNSPECIFIED)
		AAudioStreamBuilder_setDeviceId(builder, want_id);

	/* MMAP 是进程级开关（头文件原话 "This will only affect the current process"），
	 * 所以只在真要试的那一次打开，开完流马上还原成 UNSPECIFIED（= 默认值），
	 * 免得串到同进程的其它流上去。 */
	mmapResolve();
	bool mmap_armed = false;
	if (data->cfg.mmap_policy != AAUDIO_UNSPECIFIED) {
		if (g_mmap.set) {
			aaudio_result_t mres = g_mmap.set(data->cfg.mmap_policy);
			mmap_armed = (mres == AAUDIO_OK);
			blog(LOG_INFO, "aaudio: AAudio_setMMapPolicy(%s) 返回 %d（%s）",
			     mmap_policy_text(data->cfg.mmap_policy), (int)mres, AAudio_convertResultToText(mres));
		} else {
			blog(LOG_WARNING,
			     "aaudio: 请求的 mmap_policy=%s 不受当前系统支持（需要 Android API 36+），将使用系统默认路径",
			     mmap_policy_text(data->cfg.mmap_policy));
		}
	}

	/* 依次试：16bit（用户参数）→ 16bit（系统默认）→ float32（用户参数）→ float32（系统默认）。
	 * 每次尝试完整执行 open + 设备校验 + 格式/声道校验 + requestStart，任一步失败即关闭并继续下一组；
	 * 若用户选了 EXCLUSIVE 但声卡不支持，再降级到 SHARED 重试一次。 */
	const struct {
		aaudio_format_t fmt;
		int32_t rate;
		int32_t ch;
	} attempts[] = {
		{AAUDIO_FORMAT_PCM_I16, data->cfg.sample_rate, data->cfg.channels},
		{AAUDIO_FORMAT_PCM_I16, AAUDIO_UNSPECIFIED, 0},
		{AAUDIO_FORMAT_PCM_FLOAT, data->cfg.sample_rate, data->cfg.channels},
		{AAUDIO_FORMAT_PCM_FLOAT, AAUDIO_UNSPECIFIED, 0},
	};
	const int attempt_count = (int)(sizeof(attempts) / sizeof(attempts[0]));
	const int32_t sharing_modes[2] = {data->cfg.sharing_mode, AAUDIO_SHARING_MODE_SHARED};
	const int sharing_count = (data->cfg.sharing_mode == AAUDIO_SHARING_MODE_EXCLUSIVE) ? 2 : 1;
	bool saw_unsupported_format = false;
	bool saw_device_mismatch = false;
	aaudio_format_t actual_fmt = AAUDIO_FORMAT_INVALID;

	for (int sm = 0; sm < sharing_count && !data->stream; sm++) {
		AAudioStreamBuilder_setSharingMode(builder, sharing_modes[sm]);
		if (sm > 0)
			blog(LOG_WARNING, "aaudio: EXCLUSIVE 独占模式打开失败，自动回退 SHARED 共享模式重试");
		for (int i = 0; i < attempt_count; i++) {
			AAudioStreamBuilder_setFormat(builder, attempts[i].fmt);
			AAudioStreamBuilder_setSampleRate(builder, attempts[i].rate);
			AAudioStreamBuilder_setChannelCount(builder, attempts[i].ch);

			AAudioStream *candidate = NULL;
			res = AAudioStreamBuilder_openStream(builder, &candidate);
			if (res != AAUDIO_OK || !candidate) {
				blog(LOG_WARNING, "aaudio: 第 %d 次尝试失败 %d (%s)：sharing=%s format=%s rate=%d ch=%d",
				     sm * attempt_count + i + 1, (int)res, AAudio_convertResultToText(res),
				     sharing_mode_text(sharing_modes[sm]),
				     attempts[i].fmt == AAUDIO_FORMAT_PCM_I16 ? "s16" : "float32",
				     (int)attempts[i].rate, (int)attempts[i].ch);
				continue;
			}

			/* 用户明确指定设备时，必须在 requestStart 前验证实际打开的设备 ID，
			 * 防止 Android HAL 静默回退到内置麦克风并推送错误音频。 */
			int32_t got_dev_id = AAudioStream_getDeviceId(candidate);
			if (want_id != AAUDIO_UNSPECIFIED && got_dev_id != want_id) {
				saw_device_mismatch = true;
				blog(LOG_WARNING,
				     "aaudio: 第 %d 次尝试实际打开的设备 id=%d 与指定设备 id=%d 不符，拒绝采集并关闭流",
				     sm * attempt_count + i + 1, (int)got_dev_id, (int)want_id);
				AAudioStream_close(candidate);
				continue;
			}

			int32_t got_rate = AAudioStream_getSampleRate(candidate);
			int32_t got_nch = AAudioStream_getChannelCount(candidate);
			aaudio_format_t got_fmt = AAudioStream_getFormat(candidate);
			enum audio_format obf = AUDIO_FORMAT_UNKNOWN;
			enum speaker_layout layout = SPEAKERS_UNKNOWN;

			if (got_rate <= 0 || !aaudio_map_format(got_fmt, &obf) || !aaudio_map_layout(got_nch, &layout)) {
				saw_unsupported_format = true;
				blog(LOG_WARNING,
				     "aaudio: 第 %d 次尝试返回不支持的音频参数（rate=%d ch=%d fmt=%d），继续尝试下一组合",
				     sm * attempt_count + i + 1, (int)got_rate, (int)got_nch, (int)got_fmt);
				AAudioStream_close(candidate);
				continue;
			}

			/* 先就绪回调所需的运行时参数并放行输出，再 requestStart，避免首批回调读到旧值。 */
			data->rate = got_rate;
			data->nch = got_nch;
			data->obf = obf;
			data->layout = layout;
			atomic_store_explicit(&data->active_device_id, want_id, memory_order_release);
			data->stream_pushes_base = atomic_load_explicit(&data->pushes, memory_order_relaxed);
			atomic_store_explicit(&data->output_allowed, true, memory_order_release);

			res = AAudioStream_requestStart(candidate);
			if (res != AAUDIO_OK) {
				atomic_store_explicit(&data->output_allowed, false, memory_order_release);
				atomic_store_explicit(&data->active_device_id, AAUDIO_UNSPECIFIED,
						      memory_order_release);
				blog(LOG_WARNING, "aaudio: 第 %d 次尝试 requestStart 返回 %d (%s)，继续尝试下一组合",
				     sm * attempt_count + i + 1, (int)res, AAudio_convertResultToText(res));
				AAudioStream_close(candidate);
				continue;
			}

			data->stream = candidate;
			actual_fmt = got_fmt;
			if (i > 0 || sm > 0)
				blog(LOG_INFO,
				     "aaudio: 第 %d 次尝试打开并启动成功（sharing=%s format=%s rate=%d ch=%d）",
				     sm * attempt_count + i + 1, sharing_mode_text(sharing_modes[sm]),
				     attempts[i].fmt == AAUDIO_FORMAT_PCM_I16 ? "s16" : "float32",
				     (int)attempts[i].rate, (int)attempts[i].ch);
			break;
		}
	}
	AAudioStreamBuilder_delete(builder);

	if (mmap_armed) {
		aaudio_result_t rres = g_mmap.set(AAUDIO_UNSPECIFIED);
		if (rres != AAUDIO_OK)
			blog(LOG_WARNING, "aaudio: 恢复默认 MMAP 策略失败 %d（%s），后续新建流仍可能沿用 %s",
			     (int)rres, AAudio_convertResultToText(rres), mmap_policy_text(data->cfg.mmap_policy));
	}

	if (!data->stream) {
		enum aaudio_status fail_status = AAUDIO_STATUS_OPEN_FAILED;
		if (saw_device_mismatch)
			fail_status = AAUDIO_STATUS_WAIT_DEVICE;
		else if (saw_unsupported_format)
			fail_status = AAUDIO_STATUS_UNSUPPORTED_FORMAT;

		blog(LOG_ERROR,
		     "aaudio: 打开输入流失败 %d (%s)：rate=%d，ch=%d，preset=%s，sharing=%s，perf=%s，mmap=%s，"
		     "目标设备=%d（配置值=%d，device_mismatch=%d）",
		     (int)res, AAudio_convertResultToText(res), (int)data->cfg.sample_rate, (int)data->cfg.channels,
		     preset_name(data->cfg.preset), sharing_mode_text(data->cfg.sharing_mode),
		     perf_mode_text(data->cfg.perf_mode), mmap_policy_text(data->cfg.mmap_policy), (int)want_id,
		     (int)data->cfg.device_id, saw_device_mismatch ? 1 : 0);
		if (aaudio_set_status(data, fail_status, 0, 0, AUDIO_FORMAT_UNKNOWN) && out_notify)
			*out_notify = true;
		return false;
	}

	/* 平台按设备类型给出的 MMAP 支持度，问一次记进日志 */
	if (g_mmap.platform && data->resolved_type >= 0) {
		int32_t pv = g_mmap.platform(data->resolved_type, AAUDIO_DIRECTION_INPUT);
		char note[96] = "";
		if (pv < 0)
			snprintf(note, sizeof(note), "，错误=%s", AAudio_convertResultToText(pv));
		blog(LOG_INFO, "aaudio: AAudio_getPlatformMMapPolicy(type=%d, INPUT) = %d%s (1=never, 2=auto, 3=always)",
		     (int)data->resolved_type, (int)pv, note);
	}

	int32_t burst = AAudioStream_getFramesPerBurst(data->stream);
	int32_t got_id = AAudioStream_getDeviceId(data->stream);
	int32_t got_sharing = AAudioStream_getSharingMode(data->stream);
	int32_t got_perf = AAudioStream_getPerformanceMode(data->stream);

	blog(LOG_INFO, "aaudio: requestStart 后 state=%d（2=STARTING 3=STARTED）",
	     (int)AAudioStream_getState(data->stream));
	blog(LOG_INFO,
	     "aaudio: 输入流已打开（请求：rate=%d，ch=%d，preset=%s，sharing=%s，perf=%s，mmap=%s，device=%d；"
	     "实际：rate=%d，ch=%d，format=%s，sharing=%s，perf=%d，device_id=%d，xrun=%d，mmap=%s，burst=%d，buf=%d/%d）",
	     (int)data->cfg.sample_rate, (int)data->cfg.channels, preset_name(data->cfg.preset),
	     sharing_mode_text(data->cfg.sharing_mode), perf_mode_text(data->cfg.perf_mode),
	     mmap_policy_text(data->cfg.mmap_policy), (int)want_id, (int)data->rate, (int)data->nch,
	     (actual_fmt == AAUDIO_FORMAT_PCM_FLOAT) ? "float32" : "s16", sharing_mode_text(got_sharing), (int)got_perf,
	     (int)got_id, (int)AAudioStream_getXRunCount(data->stream), aaudio_mmap_used_text(data->stream), (int)burst,
	     (int)AAudioStream_getBufferSizeInFrames(data->stream),
	     (int)AAudioStream_getBufferCapacityInFrames(data->stream));

	/* requestStart() 是异步操作：先显示"启动中"，收到首批有效回调后再升级为"正在采集"。 */
	if (aaudio_set_status(data, AAUDIO_STATUS_STARTING, data->rate, data->nch, data->obf) && out_notify)
		*out_notify = true;
	return true;
}

/* 回调模式：AAudio 按硬件节奏交付，天然等于实时。read() 在部分 HAL 上
 * 会立刻返回整块数据，所以采集不以 read 为准。 */
static aaudio_data_callback_result_t aaudio_data_cb(AAudioStream *stream, void *user, void *audio, int32_t frames)
{
	struct aaudio_source *data = user;
	if (!frames || !audio || !data->rate)
		return AAUDIO_CALLBACK_RESULT_CONTINUE;
	if (!atomic_load_explicit(&data->output_allowed, memory_order_acquire))
		return AAUDIO_CALLBACK_RESULT_CONTINUE;

	/* 实时回调内原子核对流设备 ID：若底层 HAL 静默改道，连 1 帧都不推送并立刻唤醒监护线程。 */
	const int32_t expected_dev = atomic_load_explicit(&data->active_device_id, memory_order_acquire);
	if (expected_dev > 0 && stream && AAudioStream_getDeviceId(stream) != expected_dev) {
		atomic_store_explicit(&data->output_allowed, false, memory_order_release);
		os_event_signal(data->wake_event);
		return AAUDIO_CALLBACK_RESULT_CONTINUE;
	}

	/* 在超速丢弃门控之前累加原始回调帧数，确保监护线程能基于真实输入速率检测 HAL 空转。 */
	atomic_fetch_add_explicit(&data->raw_cb_frames, (uint64_t)frames, memory_order_relaxed);

	/* 令牌桶门控：USB 采集卡被复位后，HAL 会以远超实时的速度重复灌同一段数据
	 * （实测 160 倍）。按"已推音频时长 - 墙钟时长"限制超前量，允许 200 ms 的
	 * 突发，长期严格锁在实时；超出的块丢掉，不把时间线冲垮。 */
	const uint64_t now = os_gettime_ns();
	const uint64_t dur_ns = util_mul_div64((uint64_t)frames, 1000000000ULL, (uint64_t)data->rate);
	if (!data->clock_start_ns) {
		data->clock_start_ns = now;
		data->frames_pushed = 0;
	}
	const uint64_t pushed_ns = util_mul_div64(data->frames_pushed, 1000000000ULL, (uint64_t)data->rate);
	const int64_t ahead_ns = (int64_t)pushed_ns - (int64_t)(now - data->clock_start_ns);
	if (ahead_ns > 200000000LL) {
		data->dropped_fast++;
		return AAUDIO_CALLBACK_RESULT_CONTINUE;
	}

	struct obs_source_audio out = {0};
	out.data[0] = audio;
	out.frames = (uint32_t)frames;
	out.format = data->obf;
	out.speakers = data->layout;
	out.samples_per_sec = (uint32_t)data->rate;
	/* 回调给的是刚采到的最后一段：块尾视为"现在"，块首据此回推。 */
	out.timestamp = now - dur_ns;

	const uint32_t prior_pushes = atomic_load_explicit(&data->pushes, memory_order_relaxed);
	/* 实时回调内不做 blog() 或 AAudioStream_getState()：仅采样峰值写入原子变量，
	 * 由非实时监护线程定期输出诊断日志。 */
	if (data->obf == AUDIO_FORMAT_16BIT && data->nch > 0 && (prior_pushes < 5 || prior_pushes % 2000 == 0)) {
		const int16_t *pcm = audio;
		int peak = 0;
		const int samples = frames * (int)data->nch;
		for (int i = 0; i < samples; i++) {
			int v = pcm[i];
			if (v < 0)
				v = -v;
			if (v > peak)
				peak = v;
		}
		atomic_store_explicit(&data->last_peak, peak, memory_order_relaxed);
	}

	obs_source_output_audio(data->source, &out);

	atomic_fetch_add_explicit(&data->pushes, 1, memory_order_relaxed);
	data->frames_pushed += (uint64_t)frames;
	atomic_fetch_add_explicit(&data->frames_total, (uint64_t)frames, memory_order_relaxed);
	atomic_store_explicit(&data->last_cb_frames, frames, memory_order_relaxed);
	return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

/* 监护线程：只判断"还在不在出数据"。USB 采集卡被复位/重插后，AAudio 流会变成
 * 孤儿（回调空转、state 停在中转态、OBS 侧再也收不到新帧），必须自己重开。 */
static void *aaudio_watch_thread(void *param)
{
	struct aaudio_source *data = param;
	unsigned wait_ms = 0;
	unsigned retry_ms = 1000;
	uint64_t route_revision = obs_android_audio_route_revision();
	while (!atomic_load(&data->stopping)) {
		if (wait_ms)
			os_event_timedwait(data->wake_event, wait_ms);
		if (atomic_load(&data->stopping))
			break;

		bool need_notify = false;
		const uint64_t revision = obs_android_audio_route_revision();
		const bool route_changed = (revision != route_revision);
		if (route_changed) {
			route_revision = revision;
			retry_ms = 1000;
			/* 音频路由变化时标记刷新属性面板，并与本轮状态变更合并单次通知。 */
			need_notify = true;
		}

		if (!data->stream) {
			if (obs_android_audio_ready() && !obs_android_audio_has_permission()) {
				/* Permission changes do not always produce a route event. */
				if (aaudio_set_status(data, AAUDIO_STATUS_NO_PERMISSION, 0, 0, AUDIO_FORMAT_UNKNOWN))
					need_notify = true;
				if (need_notify)
					aaudio_notify_properties(data);
				wait_ms = 2000;
				continue;
			}
			if (!aaudio_stream_open(data, &need_notify)) {
				if (need_notify)
					aaudio_notify_properties(data);
				wait_ms = retry_ms;
				if (retry_ms < 8000)
					retry_ms *= 2;
				continue;
			}
			if (need_notify)
				aaudio_notify_properties(data);
			data->last_push_ns = os_gettime_ns();
			data->last_rate_check_ns = data->last_push_ns;
			data->last_raw_cb_frames = atomic_load_explicit(&data->raw_cb_frames, memory_order_relaxed);
			data->fast_rate_strikes = 0;
			retry_ms = 1000;
			wait_ms = 250;
			continue;
		}

		/* 运行期严格路由守护：明确指定设备时，持续校验流设备 ID 与路由变化，
		 * 避免目标设备断开后 HAL 静默改道到内置麦克风继续推送音频；若回调因短暂改道
		 * 关闭了输出而 HAL 随后切回原设备，则重新校验通过后立即恢复输出，避免等待超时。 */
		bool route_lost = false;
		const int32_t active_dev_id = atomic_load_explicit(&data->active_device_id, memory_order_acquire);
		const bool output_gated = !atomic_load_explicit(&data->output_allowed, memory_order_acquire);
		if (active_dev_id > 0) {
			const int32_t live_dev_id = AAudioStream_getDeviceId(data->stream);
			if (live_dev_id != active_dev_id) {
				blog(LOG_WARNING,
				     "aaudio: 运行中流设备变更为 id=%d（预期 id=%d），停止推送音频并重建流",
				     (int)live_dev_id, (int)active_dev_id);
				route_lost = true;
			} else if (route_changed || output_gated) {
				int32_t check_id = AAUDIO_UNSPECIFIED;
				if (!aaudio_resolve_device(data, &check_id, &need_notify) ||
				    check_id != active_dev_id) {
					blog(LOG_WARNING,
					     "aaudio: 音频路由变更后目标设备已离线或换号（原 id=%d，当前解析=%d），"
					     "停止采集以防回退其他麦克风",
					     (int)active_dev_id, (int)check_id);
					route_lost = true;
				} else if (output_gated) {
					data->clock_start_ns = 0;
					data->last_push_ns = os_gettime_ns();
					atomic_store_explicit(&data->output_allowed, true, memory_order_release);
					blog(LOG_INFO, "aaudio: 短暂路由波动后设备 id=%d 校验正常，已恢复音频输出",
					     (int)active_dev_id);
				}
			}
		} else if (output_gated) {
			data->clock_start_ns = 0;
			data->last_push_ns = os_gettime_ns();
			atomic_store_explicit(&data->output_allowed, true, memory_order_release);
		}

		if (route_lost) {
			atomic_store_explicit(&data->output_allowed, false, memory_order_release);
			AAudioStream_requestStop(data->stream);
			aaudio_stream_close(data);
			data->last_push_ns = 0;
			data->clock_start_ns = 0;
			data->fast_rate_strikes = 0;
			if (aaudio_set_status(data, AAUDIO_STATUS_WAIT_DEVICE, 0, 0, AUDIO_FORMAT_UNKNOWN))
				need_notify = true;
			if (need_notify)
				aaudio_notify_properties(data);
			wait_ms = 250;
			continue;
		}

		const uint64_t now = os_gettime_ns();
		const uint32_t pushes = atomic_load_explicit(&data->pushes, memory_order_relaxed);
		if (pushes != data->last_pushes) {
			data->last_pushes = pushes;
			data->last_push_ns = now;
		}
		if (pushes != data->stream_pushes_base) {
			if (aaudio_set_status(data, AAUDIO_STATUS_CAPTURING, data->rate, data->nch, data->obf))
				need_notify = true;
		}

		const aaudio_stream_state_t st = AAudioStream_getState(data->stream);
		if (pushes > 0 && (data->last_logged_pushes == 0 || pushes - data->last_logged_pushes >= 500)) {
			const uint64_t total_frames = atomic_load_explicit(&data->frames_total, memory_order_relaxed);
			const int32_t peak = atomic_load_explicit(&data->last_peak, memory_order_relaxed);
			const int32_t cb_frames = atomic_load_explicit(&data->last_cb_frames, memory_order_relaxed);
			blog(LOG_INFO, "aaudio: 回调诊断 pushes=%u peak=%d state=%d frames=%d 累计=%llu 帧(%.2fs)",
			     pushes, peak, (int)st, (int)cb_frames, (unsigned long long)total_frames,
			     data->rate > 0 ? (double)total_frames / (double)data->rate : 0.0);
			data->last_logged_pushes = pushes;
		}
		const bool stalled = now - data->last_push_ns > 1200000000ULL;

		/* 空转判定：按丢弃前累计的原始回调帧数换算音频时长，与墙钟比对。
		 * 连续 2 个检测周期（约 1 秒）输入速度超过实时 3 倍，才判定为 HAL 空转；
		 * 既不受令牌桶丢弃影响，也不会误杀 48kHz/64帧 等低延迟小块设备。 */
		bool spinning = false;
		const uint64_t elapsed = now - data->last_rate_check_ns;
		if (elapsed >= 500000000ULL) {
			const uint64_t raw_frames = atomic_load_explicit(&data->raw_cb_frames, memory_order_relaxed);
			const uint64_t delta_frames = raw_frames - data->last_raw_cb_frames;
			data->last_raw_cb_frames = raw_frames;
			data->last_rate_check_ns = now;

			const uint64_t audio_ns =
				data->rate > 0 ? util_mul_div64(delta_frames, 1000000000ULL, (uint64_t)data->rate) : 0;
			if (audio_ns > elapsed * 3ULL) {
				data->fast_rate_strikes++;
			} else {
				data->fast_rate_strikes = 0;
			}
			spinning = (data->fast_rate_strikes >= 2);
		}

		if (st == AAUDIO_STREAM_STATE_DISCONNECTED || st == AAUDIO_STREAM_STATE_CLOSED || stalled || spinning) {
			blog(LOG_WARNING, "aaudio: 输入流中断（state=%d，stalled=%d，spinning=%d，%.1f 秒无新数据）→ 重开",
			     (int)st, stalled ? 1 : 0, spinning ? 1 : 0,
			     data->last_push_ns ? (double)(now - data->last_push_ns) / 1000000000.0 : 0.0);
			atomic_store_explicit(&data->output_allowed, false, memory_order_release);
			AAudioStream_requestStop(data->stream);
			aaudio_stream_close(data);
			data->last_push_ns = 0;
			data->clock_start_ns = 0;
			data->fast_rate_strikes = 0;
			wait_ms = 550;
		}

		if (need_notify)
			aaudio_notify_properties(data);
	}
	return NULL;
}

static void aaudio_route_changed(void *param)
{
	struct aaudio_source *data = param;
	/* 若当前正在采集明确指定的输入设备，立即检查输入设备快照：
	 * 仅当目标输入设备已离线或身份冲突时才第一时间切断音频输出，
	 * 避免普通音频输出设备（扬声器/蓝牙播放）变更造成无谓断音。 */
	const int32_t active_dev_id = atomic_load_explicit(&data->active_device_id, memory_order_acquire);
	if (active_dev_id > 0) {
		struct obs_android_audio_device devs[AUDIO_DEV_MAX];
		int n = obs_android_audio_enum_devices(devs, AUDIO_DEV_MAX);
		if (n >= 0) {
			int32_t saved_type = -1;
			char saved_prod[OBS_ANDROID_AUDIO_PRODUCT_LEN] = "";
			pthread_mutex_lock(&data->state_mtx);
			saved_type = data->ui.saved_device_type;
			snprintf(saved_prod, sizeof(saved_prod), "%s", data->ui.saved_product);
			pthread_mutex_unlock(&data->state_mtx);

			bool still_present = false;
			for (int i = 0; i < n; i++) {
				if (devs[i].id == active_dev_id && devs[i].is_source &&
				    !aaudio_identity_conflicts_fields(saved_type, saved_prod, &devs[i])) {
					still_present = true;
					break;
				}
			}
			if (!still_present)
				atomic_store_explicit(&data->output_allowed, false, memory_order_release);
		}
	}
	os_event_signal(data->wake_event);
}

static void aaudio_capture_stop_locked(struct aaudio_source *data)
{
	if (data->thread_started) {
		atomic_store(&data->stopping, true);
		os_event_signal(data->wake_event);
		pthread_join(data->thread, NULL);
		obs_android_audio_remove_route_callback(aaudio_route_changed, data);
		data->thread_started = false;
	}

	aaudio_stream_close(data);
	/* close has returned; no callback can observe these resets. */
	data->clock_start_ns = 0;
	data->last_push_ns = 0;
	data->last_pushes = atomic_load_explicit(&data->pushes, memory_order_relaxed);
	data->last_raw_cb_frames = atomic_load_explicit(&data->raw_cb_frames, memory_order_relaxed);
	data->fast_rate_strikes = 0;
	data->last_rate_check_ns = 0;
	aaudio_set_status(data, AAUDIO_STATUS_STOPPED, 0, 0, AUDIO_FORMAT_UNKNOWN);
	/* Callback-owned counters are now stable. */
	blog(LOG_INFO, "aaudio: 采集已停止（共回调 %llu 次 / %llu 帧）",
	     (unsigned long long)atomic_load_explicit(&data->pushes, memory_order_relaxed),
	     (unsigned long long)atomic_load_explicit(&data->frames_total, memory_order_relaxed));
}

static bool aaudio_capture_start_locked(struct aaudio_source *data)
{
	if (data->thread_started)
		return true;

	os_event_reset(data->wake_event);
	atomic_store(&data->stopping, false);
	obs_android_audio_add_route_callback(aaudio_route_changed, data);
	if (pthread_create(&data->thread, NULL, aaudio_watch_thread, data) != 0) {
		blog(LOG_ERROR, "aaudio: 创建监护线程失败");
		obs_android_audio_remove_route_callback(aaudio_route_changed, data);
		return false;
	}

	data->thread_started = true;
	return true;
}

static const char *aaudio_getname(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("AAudioInput");
}

static void *aaudio_create(obs_data_t *settings, obs_source_t *source)
{
	struct aaudio_source *data = bzalloc(sizeof(*data));
	data->source = source;
	atomic_init(&data->raw_cb_frames, 0);
	atomic_init(&data->pushes, 0);
	atomic_init(&data->frames_total, 0);
	atomic_init(&data->last_peak, 0);
	atomic_init(&data->last_cb_frames, 0);
	atomic_init(&data->stopping, false);
	atomic_init(&data->destroying, false);
	atomic_init(&data->advanced_expanded, false);
	atomic_init(&data->output_allowed, false);
	atomic_init(&data->active_device_id, AAUDIO_UNSPECIFIED);

	if (os_event_init(&data->wake_event, OS_EVENT_TYPE_AUTO) != 0) {
		blog(LOG_ERROR, "aaudio: os_event_init 失败");
		bfree(data);
		return NULL;
	}
	pthread_mutex_init_value(&data->lifecycle_mtx);
	if (pthread_mutex_init(&data->lifecycle_mtx, NULL) != 0) {
		blog(LOG_ERROR, "aaudio: 初始化生命周期互斥锁失败");
		os_event_destroy(data->wake_event);
		bfree(data);
		return NULL;
	}
	pthread_mutex_init_value(&data->state_mtx);
	if (pthread_mutex_init(&data->state_mtx, NULL) != 0) {
		blog(LOG_ERROR, "aaudio: 初始化状态互斥锁失败");
		pthread_mutex_destroy(&data->lifecycle_mtx);
		os_event_destroy(data->wake_event);
		bfree(data);
		return NULL;
	}

	aaudio_parse_config(settings, &data->cfg, NULL);
	data->saved_device_type = -1;
	char saved_label[OBS_ANDROID_AUDIO_LABEL_LEN] = "";
	if (aaudio_load_identity_from_settings(settings, data->cfg.device_id, true, data->product,
					       sizeof(data->product), &data->saved_device_type, saved_label,
					       sizeof(saved_label))) {
		/* 兼容旧场景配置：首次加载无 device_identity_id 的有效身份时原地补齐绑定，
		 * 确保后续属性窗口取消修改或撤销时可完整恢复旧设备身份。 */
		if (settings && !obs_data_has_user_value(settings, "device_identity_id"))
			obs_data_set_int(settings, "device_identity_id", data->cfg.device_id);
		aaudio_update_saved_ui_config(data, &data->cfg, 0, data->saved_device_type, data->product, saved_label);
	} else {
		aaudio_update_saved_ui_config(data, &data->cfg, 0, -1, NULL, NULL);
	}
	return data;
}

static void aaudio_destroy(void *ptr)
{
	struct aaudio_source *data = ptr;
	if (!data)
		return;

	atomic_store_explicit(&data->destroying, true, memory_order_relaxed);
	pthread_mutex_lock(&data->lifecycle_mtx);
	data->activated = false;
	aaudio_capture_stop_locked(data);
	pthread_mutex_unlock(&data->lifecycle_mtx);
	pthread_mutex_destroy(&data->state_mtx);
	pthread_mutex_destroy(&data->lifecycle_mtx);
	os_event_destroy(data->wake_event);
	bfree(data);
}

static void aaudio_activate(void *ptr)
{
	struct aaudio_source *data = ptr;
	pthread_mutex_lock(&data->lifecycle_mtx);
	data->activated = true;
	aaudio_capture_start_locked(data);
	pthread_mutex_unlock(&data->lifecycle_mtx);
}

static void aaudio_deactivate(void *ptr)
{
	struct aaudio_source *data = ptr;
	pthread_mutex_lock(&data->lifecycle_mtx);
	data->activated = false;
	aaudio_capture_stop_locked(data);
	pthread_mutex_unlock(&data->lifecycle_mtx);
}

static void aaudio_update(void *ptr, obs_data_t *settings)
{
	struct aaudio_source *data = ptr;
	struct aaudio_config next_cfg;
	bool force_reselect = false;
	aaudio_parse_config(settings, &next_cfg, &force_reselect);

	char incoming_prod[OBS_ANDROID_AUDIO_PRODUCT_LEN] = "";
	char incoming_label[OBS_ANDROID_AUDIO_LABEL_LEN] = "";
	int32_t incoming_type = -1;
	const bool has_bound_identity =
		!force_reselect &&
		aaudio_load_identity_from_settings(settings, next_cfg.device_id, false, incoming_prod,
						   sizeof(incoming_prod), &incoming_type, incoming_label,
						   sizeof(incoming_label));

	pthread_mutex_lock(&data->lifecycle_mtx);
	pthread_mutex_lock(&data->state_mtx);
	const bool cfg_equal = aaudio_config_equal(&data->cfg, &next_cfg);
	const bool identity_restored = has_bound_identity && (incoming_type != data->ui.saved_device_type ||
							      strcmp(incoming_prod, data->ui.saved_product) != 0);
	const bool same_cfg = !force_reselect && cfg_equal && !identity_restored;
	pthread_mutex_unlock(&data->state_mtx);
	if (same_cfg) {
		pthread_mutex_unlock(&data->lifecycle_mtx);
		return;
	}

	if (data->thread_started)
		aaudio_capture_stop_locked(data);

	char restored_label[OBS_ANDROID_AUDIO_LABEL_LEN] = "";
	if (force_reselect || data->cfg.device_id != next_cfg.device_id || identity_restored) {
		/* 取消修改/撤销恢复旧配置时，settings 中带有与目标 device_id 绑定的有效身份信息，
		 * 此时完整恢复；仅当用户主动改选了另一台设备（或 "select:<id>" 改选占号设备）时清除旧身份。 */
		if (has_bound_identity) {
			snprintf(data->product, sizeof(data->product), "%s", incoming_prod);
			data->saved_device_type = incoming_type;
			snprintf(restored_label, sizeof(restored_label), "%s", incoming_label);
			blog(LOG_INFO, "aaudio: 已从配置恢复设备 id=%d 的身份信息（type=%d，product='%s'）",
			     (int)next_cfg.device_id, (int)data->saved_device_type, data->product);
		} else {
			data->product[0] = '\0';
			data->saved_device_type = -1;
			if (force_reselect)
				aaudio_persist_device_identity(data, next_cfg.device_id, true, "", -1, "");
		}
	}
	pthread_mutex_lock(&data->state_mtx);
	data->cfg = next_cfg;
	pthread_mutex_unlock(&data->state_mtx);
	aaudio_update_saved_ui_config(data, &next_cfg, 0, data->saved_device_type, data->product,
				      restored_label[0] ? restored_label : NULL);

	if (data->activated)
		aaudio_capture_start_locked(data);
	pthread_mutex_unlock(&data->lifecycle_mtx);
}

static void aaudio_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "device_id", "0");
	obs_data_set_default_int(settings, "sample_rate", 48000);
	obs_data_set_default_int(settings, "channels", 2);
	obs_data_set_default_string(settings, "input_preset", "generic");
	/* 默认沿用实测验证过的稳定组合：共享 + NONE + 不碰 MMAP 开关。 */
	obs_data_set_default_string(settings, "sharing_mode", "shared");
	obs_data_set_default_string(settings, "performance_mode", "none");
	obs_data_set_default_string(settings, "mmap_policy", "unspecified");
}

static const char *const k_advanced_props[] = {
	"sample_rate",
	"channels",
	"sharing_mode",
	"performance_mode",
};

static void aaudio_apply_advanced_visibility(obs_properties_t *props, bool expanded)
{
	for (size_t i = 0; i < sizeof(k_advanced_props) / sizeof(k_advanced_props[0]); i++) {
		obs_property_t *p = obs_properties_get(props, k_advanced_props[i]);
		if (p)
			obs_property_set_visible(p, expanded);
	}
	obs_property_t *mmap_prop = obs_properties_get(props, "mmap_policy");
	if (mmap_prop)
		obs_property_set_visible(mmap_prop, expanded && g_mmap.set != NULL);
}

static bool on_toggle_advanced(obs_properties_t *props, obs_property_t *property, void *ptr)
{
	struct aaudio_source *data = ptr;
	bool next_expanded = false;
	if (data) {
		next_expanded = !atomic_load_explicit(&data->advanced_expanded, memory_order_relaxed);
		atomic_store_explicit(&data->advanced_expanded, next_expanded, memory_order_relaxed);
	} else {
		obs_property_t *probe = obs_properties_get(props, k_advanced_props[0]);
		next_expanded = probe ? !obs_property_visible(probe) : false;
	}

	obs_property_set_description(property, obs_module_text(next_expanded ? "Advanced.Collapse" : "Advanced.Expand"));
	aaudio_apply_advanced_visibility(props, next_expanded);
	return true;
}

static void aaudio_format_status_text(const struct aaudio_ui_snapshot *snap, char *buf, size_t buf_size)
{
	const char *ch_text = (snap->nch == 1) ? obs_module_text("Status.Mono") : obs_module_text("Status.Stereo");
	const char *fmt_text = (snap->obf == AUDIO_FORMAT_FLOAT) ? "float32" : "16-bit";

	switch (snap->status) {
	case AAUDIO_STATUS_CAPTURING:
		snprintf(buf, buf_size, "● %s · %d Hz · %s · %s", obs_module_text("Status.Capturing"), (int)snap->rate,
			 ch_text, fmt_text);
		break;
	case AAUDIO_STATUS_STARTING:
		if (snap->rate > 0)
			snprintf(buf, buf_size, "%s · %d Hz · %s · %s", obs_module_text("Status.Starting"),
				 (int)snap->rate, ch_text, fmt_text);
		else
			snprintf(buf, buf_size, "%s", obs_module_text("Status.Starting"));
		break;
	case AAUDIO_STATUS_WAIT_DEVICE:
		if (snap->saved_label[0])
			snprintf(buf, buf_size, "%s (%s)", obs_module_text("Status.WaitingDevice"), snap->saved_label);
		else
			snprintf(buf, buf_size, "%s", obs_module_text("Status.WaitingDevice"));
		break;
	case AAUDIO_STATUS_NO_PERMISSION:
		snprintf(buf, buf_size, "%s", obs_module_text("Status.NoPermission"));
		break;
	case AAUDIO_STATUS_NO_BUS:
		snprintf(buf, buf_size, "%s", obs_module_text("Status.NoBus"));
		break;
	case AAUDIO_STATUS_UNSUPPORTED_FORMAT:
		snprintf(buf, buf_size, "%s", obs_module_text("Status.UnsupportedFormat"));
		break;
	case AAUDIO_STATUS_OPEN_FAILED:
		snprintf(buf, buf_size, "%s", obs_module_text("Status.OpenFailed"));
		break;
	case AAUDIO_STATUS_STOPPED:
	default:
		snprintf(buf, buf_size, "%s", obs_module_text("Status.Stopped"));
		break;
	}
}

static obs_properties_t *aaudio_properties(void *ptr)
{
	struct aaudio_source *data = ptr;
	obs_properties_t *props = obs_properties_create();

	struct aaudio_ui_snapshot snap = {0};
	snap.saved_sample_rate = 48000;
	bool expanded = false;
	if (data) {
		pthread_mutex_lock(&data->state_mtx);
		snap = data->ui;
		pthread_mutex_unlock(&data->state_mtx);
		expanded = atomic_load_explicit(&data->advanced_expanded, memory_order_relaxed);
	}

	obs_property_t *dev_list = obs_properties_add_list(props, "device_id", obs_module_text("Device"),
							   OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);

	struct obs_android_audio_device devs[AUDIO_DEV_MAX];
	int n = obs_android_audio_enum_devices(devs, AUDIO_DEV_MAX);
	bool saved_id_in_list = (snap.saved_device_id <= 0);

	/* id 以十进制字符串进下拉框（OBS_COMBO_FORMAT_STRING）。 */
	if (!obs_android_audio_ready()) {
		obs_property_list_add_string(dev_list, obs_module_text("Device.DefaultNoBus"), "0");
	} else if (n < 0) {
		obs_property_list_add_string(dev_list, obs_module_text("Device.DefaultParseFailed"), "0");
	} else {
		obs_property_list_add_string(
			dev_list,
			(n == 0) ? obs_module_text("Device.DefaultNoDevices") : obs_module_text("Device.DefaultAuto"),
			"0");

		int hidden = 0;
		for (int i = 0; i < n; i++) {
			/* id<=0 挡在下拉框外：0 是"交给系统选"的哨兵值，is_source=false 的采不了集。 */
			if (devs[i].id <= 0 || !devs[i].is_source) {
				hidden++;
				continue;
			}
			char id_str[32];
			if (devs[i].id == snap.saved_device_id) {
				if (aaudio_identity_conflicts_fields(snap.saved_device_type, snap.saved_product,
								     &devs[i])) {
					/* 旧 ID 已被另一台在线设备占用：给占号在线设备加 "select:" 前缀，
					 * 使原 ID 值保留给下方的离线占位项（高亮显示原设备已断开），
					 * 同时用户仍可直接点击此项改选占号设备。 */
					snprintf(id_str, sizeof(id_str), AAUDIO_RESELECT_PREFIX "%d", (int)devs[i].id);
				} else {
					saved_id_in_list = true;
					snprintf(id_str, sizeof(id_str), "%d", (int)devs[i].id);
				}
			} else {
				snprintf(id_str, sizeof(id_str), "%d", (int)devs[i].id);
			}
			obs_property_list_add_string(dev_list, devs[i].label, id_str);
		}
		if (hidden)
			blog(LOG_INFO, "aaudio: 音频宿主枚举到 %d 台设备，已过滤 %d 台无效或非输入设备", n, hidden);
		if (!obs_android_audio_has_permission())
			blog(LOG_WARNING, "aaudio: 缺少 RECORD_AUDIO 权限，可能无法读取设备名称或获取完整设备列表");
	}

	/* 保留已保存但当前断开的设备选项（置灰），避免打开属性页时被静默覆盖为系统默认。 */
	if (snap.saved_device_id > 0 && !saved_id_in_list) {
		char id_str[16];
		char text[OBS_ANDROID_AUDIO_LABEL_LEN + 64];
		snprintf(id_str, sizeof(id_str), "%d", (int)snap.saved_device_id);
		if (snap.saved_label[0])
			snprintf(text, sizeof(text), "%s%s", snap.saved_label,
				 obs_module_text("Device.DisconnectedSuffix"));
		else
			snprintf(text, sizeof(text), "%s #%d%s", obs_module_text("Device.SavedDevice"),
				 (int)snap.saved_device_id, obs_module_text("Device.DisconnectedSuffix"));
		const size_t idx = obs_property_list_add_string(dev_list, text, id_str);
		obs_property_list_item_disable(dev_list, idx, true);
	}
	obs_property_set_long_description(dev_list, obs_module_text("Device.Description"));

	obs_property_t *p = obs_properties_add_list(props, "input_preset", obs_module_text("InputPreset"),
						    OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p, obs_module_text("InputPreset.Generic"), "generic");
	obs_property_list_add_string(p, obs_module_text("InputPreset.Camcorder"), "camcorder");
	obs_property_list_add_string(p, obs_module_text("InputPreset.VoiceRecognition"), "voice_recognition");
	obs_property_list_add_string(p, obs_module_text("InputPreset.VoiceCommunication"), "voice_communication");
	obs_property_list_add_string(p, obs_module_text("InputPreset.Unprocessed"), "unprocessed");
	obs_property_set_long_description(p, obs_module_text("InputPreset.Description"));

	if (data) {
		char status_text[256];
		aaudio_format_status_text(&snap, status_text, sizeof(status_text));
		obs_property_t *st_prop =
			obs_properties_add_text(props, "aaudio_status", obs_module_text("Status.Label"), OBS_TEXT_INFO);
		obs_property_set_long_description(st_prop, status_text);
		enum obs_text_info_type info_type = OBS_TEXT_INFO_NORMAL;
		if (snap.status == AAUDIO_STATUS_WAIT_DEVICE)
			info_type = OBS_TEXT_INFO_WARNING;
		else if (snap.status == AAUDIO_STATUS_NO_PERMISSION || snap.status == AAUDIO_STATUS_NO_BUS ||
			 snap.status == AAUDIO_STATUS_OPEN_FAILED || snap.status == AAUDIO_STATUS_UNSUPPORTED_FORMAT)
			info_type = OBS_TEXT_INFO_ERROR;
		obs_property_text_set_info_type(st_prop, info_type);
	}

	obs_property_t *adv_btn = obs_properties_add_button2(
		props, "toggle_advanced", obs_module_text(expanded ? "Advanced.Collapse" : "Advanced.Expand"),
		on_toggle_advanced, data);
	obs_property_set_long_description(adv_btn, obs_module_text("Advanced.Description"));

	/* 高级设置区（默认折叠） */
	obs_property_t *rate_prop = obs_properties_add_list(props, "sample_rate", obs_module_text("SampleRate"),
							    OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(rate_prop, obs_module_text("SampleRate.Auto"), 0);
	obs_property_list_add_int(rate_prop, "44100 Hz", 44100);
	obs_property_list_add_int(rate_prop, "48000 Hz", 48000);
	obs_property_list_add_int(rate_prop, "96000 Hz", 96000);
	if (snap.saved_sample_rate > 0 && snap.saved_sample_rate != 44100 && snap.saved_sample_rate != 48000 &&
	    snap.saved_sample_rate != 96000) {
		char custom_rate[32];
		snprintf(custom_rate, sizeof(custom_rate), "%d Hz", (int)snap.saved_sample_rate);
		obs_property_list_add_int(rate_prop, custom_rate, snap.saved_sample_rate);
	}
	obs_property_set_long_description(rate_prop, obs_module_text("SampleRate.Description"));

	obs_property_t *ch_prop = obs_properties_add_list(props, "channels", obs_module_text("Channels"),
							  OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(ch_prop, obs_module_text("Channels.Mono"), 1);
	obs_property_list_add_int(ch_prop, obs_module_text("Channels.Stereo"), 2);
	obs_property_set_long_description(ch_prop, obs_module_text("Channels.Description"));

	p = obs_properties_add_list(props, "sharing_mode", obs_module_text("SharingMode"), OBS_COMBO_TYPE_LIST,
				    OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p, obs_module_text("SharingMode.Shared"), "shared");
	obs_property_list_add_string(p, obs_module_text("SharingMode.Exclusive"), "exclusive");
	obs_property_set_long_description(p, obs_module_text("SharingMode.Description"));

	p = obs_properties_add_list(props, "performance_mode", obs_module_text("PerformanceMode"), OBS_COMBO_TYPE_LIST,
				    OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p, obs_module_text("PerformanceMode.None"), "none");
	obs_property_list_add_string(p, obs_module_text("PerformanceMode.LowLatency"), "low_latency");
	obs_property_set_long_description(p, obs_module_text("PerformanceMode.Description"));

	mmapResolve();
	p = obs_properties_add_list(props, "mmap_policy", obs_module_text("MmapPolicy"), OBS_COMBO_TYPE_LIST,
				    OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p, obs_module_text("MmapPolicy.Unspecified"), "unspecified");
	obs_property_list_add_string(p, obs_module_text("MmapPolicy.Never"), "never");
	obs_property_list_add_string(p, obs_module_text("MmapPolicy.Auto"), "auto");
	obs_property_list_add_string(p, obs_module_text("MmapPolicy.Always"), "always");
	obs_property_set_long_description(p, obs_module_text("MmapPolicy.Description"));

	aaudio_apply_advanced_visibility(props, expanded);
	return props;
}

struct obs_source_info aaudio_input_info = {
	.id = "android_audio_input",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE,
	.get_name = aaudio_getname,
	.create = aaudio_create,
	.destroy = aaudio_destroy,
	.activate = aaudio_activate,
	.deactivate = aaudio_deactivate,
	.update = aaudio_update,
	.get_defaults = aaudio_get_defaults,
	.get_properties = aaudio_properties,
	.icon_type = OBS_ICON_TYPE_AUDIO_INPUT,
};

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("android-audio", "en-US")

bool obs_module_load(void)
{
	/* obs_register_source 返回 void，注册被拒只在 blog 里说一声，得自己回读确认 */
	obs_register_source(&aaudio_input_info);

	if (!obs_get_source_output_flags("android_audio_input")) {
		blog(LOG_ERROR, "android-audio: 注册源类型 'android_audio_input' 失败，请查看 libobs 错误日志");
		return false;
	}

	blog(LOG_INFO, "android-audio: 已注册源类型 'android_audio_input'（AAudio 采集）");
	return true;
}
