/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "obs-defs.h"
#include "util/c99defs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Android MediaCodecInfo.CodecProfileLevel values. */
static inline int obs_android_hevc_main10_profile(bool pq)
{
	return pq ? 4096 : 2;
}

/* Android 无 root 的 USB / 音频设备通路。
 *
 * 约束：插件是纯 C 的 .so，只链 libobs，拿不到 Qt 也没有 JavaVM；而 USB 设备只能
 * 由 Java 侧 UsbManager 打开（openDevice → getFileDescriptor）才有 fd，音频输入清单
 * 只能由 Java 侧 AudioManager 读到（且 Android 10 起读输入设备属性要 RECORD_AUDIO）。
 * 所以中间需要一条总线：App 启动时把一组回调注册进 libobs，插件通过 libobs 调用它们。
 *
 * 为什么放在 libobs 而不是让插件自己反向找宿主：libobs 是插件唯一的公共依赖，
 * 由 libobs 转接在链接期就能解析，不依赖运行期符号查找。
 *
 * 线程约定：get_devices 可能在 libobs 的视频线程（源的 update/activate）或
 * UI 线程（obs_get_source_properties）上被调，实现方必须自己保证线程安全，并且
 * **不得阻塞等用户点授权弹窗** —— 那是异步的，见 obs_android_usb_request_permission()。
 */

#define OBS_ANDROID_USB_NAME_LEN 64
#define OBS_ANDROID_USB_LABEL_LEN 160

/** 一个 USB 设备的快照。字段全是值类型，为的是让回调把数据拷进调用者的缓冲，
 *  不用操心跨语言的对象生命周期。 */
struct obs_android_usb_device {
	/** UsbDevice.getDeviceName()，形如 /dev/bus/usb/001/002，也是 open 的键 */
	char name[OBS_ANDROID_USB_NAME_LEN];
	/** 给人看的名字，形如 "1d6b:0103 USB Camera（未授权）" */
	char label[OBS_ANDROID_USB_LABEL_LEN];
	/** UsbManager.hasPermission() */
	bool has_permission;
	/** 设备本身或任一接口为 USB_CLASS_VIDEO (0x0E)，用于 UVC 自动选设备时过滤非视频外设 */
	bool is_video;
};

enum obs_android_usb_presence {
	OBS_ANDROID_USB_UNKNOWN,
	OBS_ANDROID_USB_PRESENT,
	OBS_ANDROID_USB_ABSENT,
};

/** App（壳）注册进来的回调表。任何一项都可以是 NULL，libobs 的包装函数会按"失败"处理。 */
struct obs_android_usb_host {
	void *param;

	/** 填 out[0..max-1]，返回实际设备数（>=0），拿不到时返回 -1。 */
	int (*get_devices)(void *param, struct obs_android_usb_device *out, int max);

	/** 0=已经有权限，1=已弹出系统授权框（结果异步，之后重新 get_devices 看变化），-1=失败。 */
	int (*request_permission)(void *param, const char *name);

	/** UsbDeviceConnection.getFileDescriptor() 的结果；失败返回 -1（含用户拒授权）。 */
	int (*open_fd)(void *param, const char *name);

	/** 关掉 open_fd 拿到的连接。libusb 侧不需要它，但 fd 泄漏在 Android 上会占住设备。 */
	void (*close_fd)(void *param, int fd);
	enum obs_android_usb_presence (*get_presence)(void *param, const char *name);
};

/** App 启动时调用；传 NULL 可注销（壳在 obs_shutdown 之后、退出前调）。 */
EXPORT void obs_android_set_usb_host(const struct obs_android_usb_host *host);

/** 总线是否已注册 —— 冒烟用它区分"没有设备"和"根本没接线"。 */
EXPORT bool obs_android_usb_ready(void);

/** 包装函数：总线没注册时一律返回失败值，调用方不必每次判空。 */
EXPORT int obs_android_usb_enum_devices(struct obs_android_usb_device *out, int max);
EXPORT int obs_android_usb_request_permission(const char *name);
EXPORT int obs_android_usb_open(const char *name);
EXPORT void obs_android_usb_close(int fd);
EXPORT enum obs_android_usb_presence obs_android_usb_device_presence(const char *name);

/* A USB change signals each registered auto-reset event.
 * Remove the event before destroying it. Consumers still verify the snapshot. */
struct os_event_data;
EXPORT void obs_android_usb_add_change_event(struct os_event_data *event);
EXPORT void obs_android_usb_remove_change_event(struct os_event_data *event);

enum obs_android_usb_change {
	OBS_ANDROID_USB_TOPOLOGY_CHANGED,
	OBS_ANDROID_USB_PERMISSION_CHANGED,
	OBS_ANDROID_USB_LEASE_RETURNED,
	OBS_ANDROID_USB_CHANGE_COUNT,
};

struct obs_android_usb_revisions {
	uint64_t value[OBS_ANDROID_USB_CHANGE_COUNT];
};

EXPORT void obs_android_usb_notify_change(enum obs_android_usb_change change);
EXPORT struct obs_android_usb_revisions obs_android_usb_get_revisions(void);

/* ------------------------------------------------------------------------- */
/* Android 音频输入设备总线（与 USB 总线同构，但少两条腿）                  */
/* ------------------------------------------------------------------------- */

/* 为什么音频也要一条总线：AAudio 是纯 C 的 API，能"用哪台设备"只有一个 int deviceId，
 * 而**这个 id 只能从 Java 的 AudioDeviceInfo.getId() 拿**（AAudio 自己不枚举设备）。
 * 插件想要"下拉框里列出内置麦克风/耳机麦/USB 声卡"，就必须有人替它问 Framework。
 *
 * 与 USB 总线的两处差别，所以没有照抄回调表：
 *   1) 音频没有 fd —— AAudio 自己会 openDevice，桥只负责"给 id"；
 *   2) 音频没有按设备授权 —— RECORD_AUDIO 是一次性运行时权限，所以这里问的是
 *      "这个权限有没有"（Android 10 起没它就读不到输入设备的属性），
 *      而不是 USB 那种"对某台设备 requestPermission"。 */

#define OBS_ANDROID_AUDIO_PRODUCT_LEN 64
#define OBS_ANDROID_AUDIO_LABEL_LEN 160

/** 一台音频输入设备的快照。id 就是 AAudioStreamBuilder_setDeviceId() 要的 int。 */
struct obs_android_audio_device {
	/** AudioDeviceInfo.getId()，直接喂 AAudioStreamBuilder_setDeviceId()。
	 *  注意 0 在本工程里是"交给系统选"的哨兵值（AAudio 的 AAUDIO_UNSPECIFIED 也是 0），
	 *  而 Framework 并没有规定端口号不能是 0 —— 所以插件把 id<=0 的条目挡在下拉框外，
	 *  见 plugins/android-audio/aaudio-input.c 的 aaudio_properties。 */
	int32_t id;
	/** AudioDeviceInfo.getType()。AAudio.h 里 AAudio_DeviceType 的注释自述"values are
	 *  copied from JAVA SDK device types"，所以同一个数字两边通用。 */
	int32_t type;
	/** AudioDeviceInfo.isSource()：这台能不能采集（getDevices 已按 INPUTS 过滤，
	 *  留着是因为全双工设备会同时出现在两侧）。 */
	bool is_source;
	/** AudioDeviceInfo.isSink()：这台能不能作为音频监听输出。 */
	bool is_sink;
	/** AudioDeviceInfo.getProductName()：设备自己上报的字符串，宿主侧已滤掉分隔符 */
	char product[OBS_ANDROID_AUDIO_PRODUCT_LEN];
	/** 给人看的一行（类型名 + 产品名 + id），属性页直接当条目文本用 */
	char label[OBS_ANDROID_AUDIO_LABEL_LEN];
};

/** App（壳）注册进来的音频宿主回调表。任何一项都可以是 NULL，包装函数按"失败"处理。 */
struct obs_android_audio_host {
	void *param;

	/** 填 out[0..max-1]，返回实际设备数（>=0，0 是合法值），拿不到时返回 -1。 */
	int (*get_devices)(void *param, struct obs_android_audio_device *out, int max);

	/** RECORD_AUDIO 是否已授予。没授予时 get_devices 往往仍能返回条目但属性是空的，
	 *  所以这条要单独问，插件才能把"没权限"和"没设备"说成两句话。 */
	bool (*has_capture_permission)(void *param);

	/** 枚举音频输出设备（AudioManager.GET_DEVICES_OUTPUTS），用于音频监听选择目标设备。 */
	int (*get_output_devices)(void *param, struct obs_android_audio_device *out, int max);
	/** 匹配 USB 设备路径对应的音频输入 ID，无法确认时返回 -1。 */
	int (*find_usb_input)(void *param, const char *usb_device);
	/** 返回音频设备/路由变更版本号，未提供时返回 0。 */
	uint64_t (*get_route_revision)(void *param);
};

/** App 启动时调用；传 NULL 可注销。 */
EXPORT void obs_android_set_audio_host(const struct obs_android_audio_host *host);

/** 总线是否已注册 —— 冒烟用它区分"没有输入设备"和"根本没接线"。 */
EXPORT bool obs_android_audio_ready(void);

EXPORT int obs_android_audio_enum_devices(struct obs_android_audio_device *out, int max);
EXPORT int obs_android_audio_enum_output_devices(struct obs_android_audio_device *out, int max);
EXPORT int obs_android_audio_find_usb_input(const char *usb_device);
/** 总线未注册时也返回 false："问不到"不等于"有权限"，调用方先判 obs_android_audio_ready()。 */
EXPORT bool obs_android_audio_has_permission(void);

typedef void (*obs_android_audio_route_cb)(void *param);
EXPORT void obs_android_audio_notify_route_change(void);
EXPORT uint64_t obs_android_audio_route_revision(void);
EXPORT void obs_android_audio_add_route_callback(obs_android_audio_route_cb cb, void *param);
EXPORT void obs_android_audio_remove_route_callback(obs_android_audio_route_cb cb, void *param);

/* ------------------------------------------------------------------------- */
/* 内置摄像头（Camera2 NDK）的权限总线                                    */
/* ------------------------------------------------------------------------- */

/* 相机总线过两格：**权限**（CAMERA 授予态）与**此刻该不该持有设备**（前后台）。除此之外
 * 这一条仍然比另外两条窄得多 —— Camera2 NDK 自己就能枚举设备
 * （ACameraManager_getCameraIdList）、读静态特性（LENS_FACING）、开设备、取帧
 * （AImageReader + ACameraCaptureSession），全都不需要 Java；
 * 唯独这两格只长在 Java 那一侧：checkSelfPermission 要 Context，Activity 生命周期
 * 只有 Qt 的 applicationStateChanged 看得到，而插件是纯 C、只链 libobs、拿不到 JavaVM。
 *
 * 没有它也能编能跑，但报不出人话：没授予时 getCameraIdList 给空清单，
 * 与"这台机器真没相机"是同一种表现（见音频总线里同样的两句之分）。
 *
 * 线程约定与音频总线相同：可能在视频线程（源 activate）或 UI 线程（属性页）上被调，
 * 实现方自己保证线程安全，且 request_permission **不得阻塞等用户点框**。 */
struct obs_android_camera_host {
	void *param;

	/** CAMERA 运行时权限是否已授予。 */
	bool (*has_capture_permission)(void *param);

	/** 0=本来就有，1=已发起申请（结果异步，之后再问一次 has_capture_permission），
	 *  -1=失败，含"已被系统永久拒绝、再问也不会弹框"。 */
	int (*request_permission)(void *param);

	/** 此刻该不该**持有**相机设备 —— 与权限正交：权限是"能不能开"，这一格是"现在该不该占着"。
	 * 落地要它是因为 Android 的 Activity 停到后台时窗口会没（`onStopped`），而 Camera2 不会
	 * 替我们把设备交还：退后台不松手，下次进应用就是 `CAMERA_IN_USE`（开不起来，
	 * 且这条错误在别的机型上还可能表现为"预览停在最后一帧"）。
	 *
	 * **未注册/未填这一格时返回 true**（fail-open），与上面 has_capture_permission 的
	 * fail-closed 刻意相反：权限问不到时"当作没有"只是报不出人话，而这一格问不到时
	 * "当作不能采集"会直接把相机判死 —— 两者后果不对称，所以默认值也不同。 */
	bool (*capture_allowed)(void *param);

	/** 异步启动 Camera2 Constrained High-Speed 会话（60/120/240 fps 等，仅 Java Camera2 API 提供）。
	 *  native_window 是插件 AImageReader(PRIVATE + GPU_SAMPLED_IMAGE) 的 ANativeWindow*，
	 *  由前端转为 Surface 后交给 Java 侧异步建高速会话并下发 repeating burst。
	 *  返回 >0 的独立会话 ID（不阻塞调用线程、不影响其他源会话），0 表示参数无效或立即失败。 */
	int64_t (*start_high_speed)(void *param, const char *camera_id, void *native_window, int32_t fps_lo,
				    int32_t fps_hi);

	/** 停止并释放指定 session_id 的高速会话与相机设备（必须在删除对应 AImageReader 之前调用）。 */
	void (*stop_high_speed)(void *param, int64_t session_id, const char *reason);

	/** 非阻塞查询指定高速会话是否已异步失败（如 openCamera/configureFailed/onError）。 */
	bool (*high_speed_failed)(void *param, int64_t session_id);

	/** 热更新指定高速会话的变焦倍率（CONTROL_ZOOM_RATIO，不断流）。 */
	void (*set_high_speed_zoom)(void *param, int64_t session_id, float zoom_ratio);

	/** 查询指定相机支持的高速录像配置（每条 4 个 int32：w, h, fps_lo, fps_hi），返回条数。 */
	int (*get_high_speed_configs)(void *param, const char *camera_id, int32_t *out_quads, int max_configs);
};

/** App 启动时调用；传 NULL 可注销。 */
EXPORT void obs_android_set_camera_host(const struct obs_android_camera_host *host);

/** 总线是否已注册 —— 冒烟用它区分"没有相机"和"根本没接线"。 */
EXPORT bool obs_android_camera_ready(void);

/** 总线未注册时也返回 false："问不到"不等于"有权限"，调用方先判 obs_android_camera_ready()。 */
EXPORT bool obs_android_camera_has_permission(void);
EXPORT int obs_android_camera_request_permission(void);

/** 总线未注册、或没填 capture_allowed 时返回 true —— 见结构体里那段"后果不对称"的说明。 */
EXPORT bool obs_android_camera_capture_allowed(void);

/** 高速相机桥接是否可用，以及按会话 ID 隔离的异步起停与状态查询包装。 */
EXPORT bool obs_android_camera_high_speed_ready(void);
EXPORT int64_t obs_android_camera_start_high_speed(const char *camera_id, void *native_window, int32_t fps_lo,
						   int32_t fps_hi);
EXPORT void obs_android_camera_stop_high_speed(int64_t session_id, const char *reason);
EXPORT bool obs_android_camera_high_speed_failed(int64_t session_id);
EXPORT void obs_android_camera_set_high_speed_zoom(int64_t session_id, float zoom_ratio);
EXPORT int obs_android_camera_get_high_speed_configs(const char *camera_id, int32_t *out_quads, int max_configs);

/* ------------------------------------------------------------------------- */
/* 屏幕采集（MediaProjection）总线：问、要、还、量、接、收          */
/* ------------------------------------------------------------------------- */

/* 这一条比其余三条都窄 —— 它没有 fd、没有设备清单，但有**一块目标面**。
 *
 * 为什么窄到这个地步：屏幕采集的整个机制与 USB/音频/相机都不同 ——
 *   1) 它**不是一种可查询的状态**。运行时权限有 checkSelfPermission，投影没有：
 *      MediaProjection 是一次性的 token，只通过 Activity 的 onActivityResult 交付一次，
 *      之后系统里没有任何 API 能问"用户刚才同意过没有"。所以这一格只能由壳记账，
 *      而"记账"这件事决定了必须有真收得到回调的 Java 组件（见 ObsProjectionHost.java 头注释），
 *      不能照抄 ObsPermissionHost 那套"只弹框、结果靠现读"。
 *   2) 它**不需要 fd**。USB 总线要 open_fd 是因为 libusb 只认 fd。投影这边方向相反：
 *      过界的是"目标面"而不是"令牌" —— b 腿在 native 建 AImageReader，把它的 ANativeWindow
 *      以 void* 递过总线，由**前端**用 ANativeWindow_toSurface()（NDK 头标 __INTRODUCED_IN(26)，
 *      已核对）换成 Surface jobject 交给 Java，Java 拿令牌去 createVirtualDisplay。
 *      为什么转换必须在前端做而不是插件里：只有前端 link 了 `android`（os-android.cmake:49），
 *      插件一律 link `mediandk` 而不 link `android`（见 android-camera/CMakeLists.txt 那段
 *      同样的取舍）—— 让插件去调 ANativeWindow_* 就等于给它开一条别的插件都没有的依赖。
 *      代价是总线这一格只能传 void*，两侧靠"这是 ANativeWindow*"的口头约定对接。
 *      令牌本身不出 Java 层，所以总线不传它。
 *   3) 它**没有设备可枚举**。屏幕就一块。
 *
 * 线程约定同前三条：可能在视频线程（源 activate）或 UI 线程（属性页）上被调，实现方自己
 * 保证线程安全，request_consent **不得阻塞等用户点同意框**。
 * start_display/stop_display 同一约定：它们由源的 activate/deactivate 调，落在图形线程上，
 * 实现方不得在那儿等任何 UI 结果。 */
/** 系统内录 PCM 回调（在 Java 采集读线程上触发，stop_audio 返回前保证不再调用）。 */
typedef void (*obs_android_screen_audio_cb)(const int16_t *pcm, uint32_t frames, uint32_t sample_rate,
					    uint32_t channels, void *param);

struct obs_android_screen_host {
	void *param;

	/** 手上有没有可用的投影令牌 —— 采集源用它决定"能开"还是"先去同意"。
	 *  未注册/未填时返回 false（fail-closed）：与相机那格 has_capture_permission 同理，
	 *  "问不到"就说"没有"，最坏结果只是报不出人话，不会让用户以为在采而实际没采。 */
	bool (*has_consent)(void *param);

	/** 0=本来就有，1=已发起（结果异步，调用方之后再来问一次 has_consent），
	 *  -1=失败（含拿不到 Activity 这类结构性失败）。 */
	int (*request_consent)(void *param);

	/** 主动把令牌交还给系统（= 我们这一侧的"停止共享"），**顺带收面**。
	 *  为什么它必须是独立的一格、不能由 stop_display 代做：面与令牌的寿命本来就不同 ——
	 *  切场景/临时停用只该场面（令牌留着，切回来立刻能采，不必再问用户一次），
	 *  而**最后一颗采集源被删掉、或应用退出**时必须连令牌一起交回去，
	 *  否则进程还活着的时候系统一直以为在被录（常驻"停止共享"通知 + 前台服务白占
	 *  mediaProjection 那一档，形成自相矛盾态）。
	 *  必须幂等：交还两次不该报错。 */
	void (*release_consent)(void *param);

	/** 采多大。必须回**设备物理像素**，不是 Qt 的逻辑像素（这台 wm density=240 时
	 *  dpr=1.5，逻辑 1067x667 vs 物理 1280x720 —— 拿错那一档就是画面不成比例）。
	 *  dpi 可以为 0，Java 侧会自己兜一个 160。
	 *  返回 false 表示问不到（含尺寸算出 0），调用方据此判"开不起来"而不是硬建一个 0x0 的面。 */
	bool (*display_size)(void *param, uint32_t *width, uint32_t *height, uint32_t *dpi);

	/** 把投影面接到这块 ANativeWindow（实为 AImageReader 的 acquireLatestSurface/getSuperWindow
	 *  拿到的那个指针，当不透明 void* 用）上。
	 *  返回 false = 没接上，具体原因留在 Java 侧 lastError 里，由属性页那句状态说给人听。
	 *  这一格不回填尺寸：尺寸是上面 display_size 那一格的事，插件先问、照它建 reader、再传面。 */
	bool (*start_display)(void *param, void *native_window);

	/** 收面。**必须幂等**：源的 deactivate 可能被调两次（关闭时与切场景时），
	 *  而"没在采的时候收面"不能报错也不崩。没有返回值就是因为没有可报的失败。 */
	void (*stop_display)(void *param);

	/* ---- 系统内录（AudioPlaybackCapture）：Java 读线程直推 PCM 给 native 回调 ---- */

	/** 建 AudioRecord 与那条读线程，并通过 cb 回传 PCM 块。
	 *  成功时回填**实到**的采样率与声道数（AudioRecord 可以拒绝我们要求的格式而给自己换一个，
	 *  出参必须是它实际那一份）。手里没令牌或 cb 为空时返回 false。 */
	bool (*start_audio)(void *param, obs_android_screen_audio_cb cb, void *cb_param, uint32_t *sample_rate,
			    uint32_t *channels);

	/** 停读线程并释放 AudioRecord。**必须幂等**，且返回时那条线程必须已经退出
	 *  （保证 cb 不再被调用）。 */
	void (*stop_audio)(void *param);

	/** Copy a capture failure to caller-owned UTF-8 storage (never a JNI pointer). */
	void (*capture_error)(void *param, char *out, size_t size);

	/** Hint target frame rate (0 = auto/uncapped) on the active capture Surface (API 30+). */
	void (*set_frame_rate)(void *param, uint32_t fps);

	/** Toggle Android system touch indicator ("show_touches"). Requires WRITE_SECURE_SETTINGS. */
	bool (*set_show_touches)(void *param, bool enable);
	/** Whether the app currently holds WRITE_SECURE_SETTINGS to toggle show_touches automatically. */
	bool (*can_control_touches)(void *param);
	/** Read current system show_touches state: 1=on, 0=off, -1=unknown. */
	int (*get_show_touches)(void *param);
	/** Open Android Developer Options (or Settings fallback) so the user can toggle Show taps manually. */
	bool (*open_dev_settings)(void *param);
	/** Query default display refresh rate in Hz (0 if unavailable). */
	float (*get_refresh_rate)(void *param);
};

/** App 启动时调用；传 NULL 可注销。 */
EXPORT void obs_android_set_screen_host(const struct obs_android_screen_host *host);

/** 总线是否已注册 —— 冒烟用它区分"用户没同意"和"根本没接线"。 */
EXPORT bool obs_android_screen_ready(void);

/** 总线未注册时也返回 false —— "问不到"不等于"有令牌"。 */
EXPORT bool obs_android_screen_has_consent(void);
EXPORT int obs_android_screen_request_consent(void);

/** 没接线时是空转 —— 那种情况下本来就没有令牌可交还，没有可报的失败。 */
EXPORT void obs_android_screen_release_consent(void);

/* 下面三格全 fail-closed（stop 那格没有成功与否可言）：未注册/未填时
 * display_size/start_display 返回 false，源据此走"开不起来"那条分支，
 * 绝不拿一个没问到的尺寸去建 reader。 */
EXPORT bool obs_android_screen_display_size(uint32_t *width, uint32_t *height, uint32_t *dpi);
EXPORT bool obs_android_screen_start_display(void *native_window);
EXPORT void obs_android_screen_stop_display(void);
EXPORT void obs_android_screen_capture_error(char *out, size_t size);
EXPORT void obs_android_screen_set_frame_rate(uint32_t fps);
EXPORT bool obs_android_screen_set_show_touches(bool enable);
EXPORT bool obs_android_screen_can_control_touches(void);
EXPORT int obs_android_screen_get_show_touches(void);
EXPORT bool obs_android_screen_open_dev_settings(void);
EXPORT float obs_android_screen_get_refresh_rate(void);

/* 同样 fail-closed：没接线或 cb 为空时 start 返回 false，stop 空转。 */
EXPORT bool obs_android_screen_start_audio(obs_android_screen_audio_cb cb, void *cb_param, uint32_t *sample_rate,
					   uint32_t *channels);
EXPORT void obs_android_screen_stop_audio(void);

/* Browser host: opaque per-source handles. create/update/destroy are called on the
 * OBS graphics thread; UI work is queued by the host and never waited for. */
struct obs_android_browser_host {
	void *(*create)(uint32_t texture, uint32_t width, uint32_t height, const char *url, const char *css,
			bool transparent, bool reroute_audio, bool desktop_mode, bool fit_width);
	/* Reader mode, selected by create(texture = 0): instead of binding a
	 * SurfaceTexture, the host hands over the compositor's own buffers. Returns
	 * the AHardwareBuffer* of the newest frame, valid until the next call, or NULL
	 * when nothing new arrived. Called on the graphics thread, GL context current;
	 * the caller samples it through an EGLImage, so no pixel is ever copied on the
	 * CPU. */
	void *(*take_buffer)(void *handle);
	int (*update)(void *handle, float transform[16]);
	void (*reload)(void *handle);
	void (*go_back)(void *handle);
	void (*set_visible)(void *handle, bool visible);
	/* action: 0 down, 1 up, 2 move, 3 cancel */
	void (*touch)(void *handle, int x, int y, int action);
	/* action: 0 begin, 1 move, 2 end, 3 cancel (2-finger pinch/pan) */
	void (*touch_multi)(void *handle, int action, int x0, int y0, int x1, int y1);
	void (*right_click)(void *handle, int x, int y);
	void (*wheel)(void *handle, int x, int y, int dx, int dy);
	void (*destroy)(void *handle);
	/* Drain up to max_frames of interleaved int16 PCM from this browser instance.
	 * Returns frames written (0 when silent/empty). Out params receive format. */
	uint32_t (*read_audio)(void *handle, int16_t *out, uint32_t max_frames, uint32_t *sample_rate,
			       uint32_t *channels);
};
EXPORT void obs_android_set_browser_host(const struct obs_android_browser_host *host);
EXPORT void *obs_android_browser_create(uint32_t texture, uint32_t width, uint32_t height, const char *url,
					const char *css, bool transparent, bool reroute_audio, bool desktop_mode,
					bool fit_width);
/* PCM is interleaved stereo and belongs to the host until the callback returns.
 * Only enqueue or copy it in the callback. Destroying the host waits for in-flight callbacks. */
typedef void (*obs_android_browser_audio_cb)(void *param, const int16_t *pcm, uint32_t frames, uint32_t rate);
typedef void *(*obs_android_browser_create_with_audio_fn)(uint32_t texture, uint32_t width, uint32_t height,
							 const char *url, const char *css, bool transparent,
							 bool desktop_mode, bool fit_width,
							 obs_android_browser_audio_cb cb, void *param);
EXPORT void obs_android_set_browser_audio_factory(obs_android_browser_create_with_audio_fn create);
EXPORT void *obs_android_browser_create_with_audio(uint32_t texture, uint32_t width, uint32_t height, const char *url,
						   const char *css, bool transparent, bool desktop_mode,
						   bool fit_width, obs_android_browser_audio_cb cb, void *param);
/* Reader mode only; see the host struct. */
EXPORT void *obs_android_browser_take_buffer(void *handle);
/* -1: failed; 0: no new frame; 1: matrix updated. */
EXPORT int obs_android_browser_update(void *handle, float transform[16]);
EXPORT void obs_android_browser_reload(void *handle);
EXPORT void obs_android_browser_go_back(void *handle);
EXPORT void obs_android_browser_set_visible(void *handle, bool visible);
EXPORT void obs_android_browser_touch(void *handle, int x, int y, int action);
EXPORT void obs_android_browser_touch_multi(void *handle, int action, int x0, int y0, int x1, int y1);
EXPORT void obs_android_browser_right_click(void *handle, int x, int y);
EXPORT void obs_android_browser_wheel(void *handle, int x, int y, int dx, int dy);
EXPORT void obs_android_browser_destroy(void *handle);
EXPORT uint32_t obs_android_browser_read_audio(void *handle, int16_t *out, uint32_t max_frames,
					       uint32_t *sample_rate, uint32_t *channels);

/* File descriptors returned by this host transfer to libobs (fclose owns them). */
EXPORT void obs_android_set_storage_open(int (*open_document)(const char *, const char *));
EXPORT int obs_android_storage_open(const char *uri, const char *mode);
typedef void (*obs_android_storage_entry_cb)(const char *display_name, const char *uri, void *opaque);
EXPORT void obs_android_set_storage_list(bool (*list_dir)(const char *, obs_android_storage_entry_cb, void *));
EXPORT bool obs_android_storage_list(const char *uri, obs_android_storage_entry_cb cb, void *opaque);
/* create returns true with a NULL URI for ordinary filesystem directories.
 * Otherwise the caller owns the URI (bfree) and must publish or discard it. */
EXPORT void obs_android_set_replay_storage(bool (*create)(const char *, const char *, char **),
					   bool (*finish)(const char *, bool));
EXPORT bool obs_android_create_replay_document(const char *directory, const char *name, char **uri);
EXPORT bool obs_android_finish_replay_document(const char *uri, bool publish);
/* Android process VM & Application Context, set by the frontend before loading modules. */
EXPORT void obs_android_set_java_vm(void *vm);
EXPORT void *obs_android_get_java_vm(void);
EXPORT void obs_android_set_app_context(void *app_context);
EXPORT void *obs_android_get_app_context(void);

/* GPU screen host: all calls run with the OBS graphics context current. */
struct obs_android_screen_gpu_host {
	void *(*create)(uint32_t texture, uint32_t width, uint32_t height, uint32_t dpi);
	int (*update)(void *handle, float transform[16]);
	void (*destroy)(void *handle);
};
EXPORT void obs_android_set_screen_gpu_host(const struct obs_android_screen_gpu_host *host);
EXPORT void *obs_android_screen_gpu_create(uint32_t texture, uint32_t width, uint32_t height, uint32_t dpi);
EXPORT int obs_android_screen_gpu_update(void *handle, float transform[16]);
EXPORT void obs_android_screen_gpu_destroy(void *handle);

/* Android NDI® discovery host (WifiManager.MulticastLock + NsdManager _ndi._tcp.). */
#define OBS_ANDROID_NDI_NAME_LEN 160
#define OBS_ANDROID_NDI_ADDR_LEN 96

struct obs_android_ndi_peer {
	char name[OBS_ANDROID_NDI_NAME_LEN];
	char address[OBS_ANDROID_NDI_ADDR_LEN];
};

struct obs_android_ndi_host {
	void *param;
	bool (*acquire_discovery)(void *param);
	void (*release_discovery)(void *param);
	int (*get_peers)(void *param, struct obs_android_ndi_peer *out, int max);
	bool (*get_native_lib_dir)(void *param, char *out, size_t size);
};

EXPORT void obs_android_set_ndi_host(const struct obs_android_ndi_host *host);
EXPORT bool obs_android_ndi_ready(void);
EXPORT bool obs_android_ndi_acquire_discovery(void);
EXPORT void obs_android_ndi_release_discovery(void);
EXPORT int obs_android_ndi_enum_peers(struct obs_android_ndi_peer *out, int max);
EXPORT bool obs_android_ndi_native_lib_dir(char *out, size_t size);
#ifdef __cplusplus
}
#endif
