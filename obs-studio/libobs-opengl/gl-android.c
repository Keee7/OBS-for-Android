/******************************************************************************
    Android EGL + OpenGL ES 平台后端（libobs-opengl 的 gl-nix.c / gl-windows.c 对应物）

    设计要点：
    1. EGL 直接用 NDK 的 <EGL/egl.h> 并链 libEGL，不走 glad —— glad 的 egl.h 自带一份
       EGL 类型定义，和 sysroot 的冲突（C99 下重复 typedef 是错误）。只有 GLES 的函数
       指针需要 glad 加载，因为 libobs-opengl 其余文件都通过 glad 调用 GL。
    2. 窗口面是 ANativeWindow*（由 gs_init_data.window.surface 传进来）。
    3. 创建时无窗口：先建一个 1x1 pbuffer 让上下文能 current，这样 obs_reset_video()
       + 离屏渲染（里程碑 M2）不依赖任何 Java/Qt 窗口。
******************************************************************************/

#include <dlfcn.h>
#include <stdint.h>
#include <string.h>
#include <sys/system_properties.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <android/native_window.h>

#include "gl-subsystem.h"
#include "android-egl-retry.h"
#include "android-gpu-timer.h"
#include "android-vsync-presenter.h"
#include <util/platform.h>

#include <glad/glad.h>

/* GL 函数指针解析：eglGetProcAddress 覆盖所有当前 client API 的函数（含核心 GLES），
 * 个别驱动对非扩展函数返回 NULL，再退回 dlsym(RTLD_DEFAULT) —— 我们确实链了
 * libGLESv2/GLESv3，符号在进程里是可见的。
 *
 * 返回类型是 GLADapiproc（void(*)(void)）而不是更顺手的 void*：glad 2.0.8 把
 * GLADloadfunc 定义成 "GLADapiproc (*)(const char *)"，签名不符会被
 * -Wincompatible-function-pointer-types + -Werror 直接拒掉。 */
static GLADapiproc get_proc_address(const char *name)
{
	void *addr = (void *)(intptr_t)eglGetProcAddress(name);
	if (!addr)
		addr = dlsym(RTLD_DEFAULT, name);
	return (GLADapiproc)(intptr_t)addr;
}

struct gl_windowinfo {
	EGLSurface surface;
	ANativeWindow *window;
	struct android_egl_retry retry;
	struct android_gpu_timer gpu_timer;
	struct android_vsync_swap *vsync_swap;
	bool surface_is_srgb;
	int applied_swap_interval;
};

struct gl_platform {
	EGLDisplay display;
	EGLConfig config;
	EGLContext context;
	EGLSurface pbuffer;
	struct android_vsync_presenter *vsync_presenter;
	bool has_gl_colorspace;
	int last_present_status;
	uint64_t next_present_frame_time_ns;
	uint64_t next_present_interval_ns;
	enum gs_android_gpu_stage timing_stage;
	struct android_gpu_timer stage_timer;
};

static const char *const gpu_stage_names[] = {
	[GS_ANDROID_GPU_STAGE_CANVAS] = "canvas",
	[GS_ANDROID_GPU_STAGE_OES] = "oes",
	[GS_ANDROID_GPU_STAGE_UPLOAD] = "upload",
};

static enum gs_android_gpu_stage requested_gpu_stage(void)
{
	char value[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.obs.gles.gpu_stage", value) <= 0)
		return GS_ANDROID_GPU_STAGE_NONE;
	for (size_t i = 1; i < sizeof(gpu_stage_names) / sizeof(gpu_stage_names[0]); i++) {
		if (strcmp(value, gpu_stage_names[i]) == 0)
			return (enum gs_android_gpu_stage)i;
	}
	return GS_ANDROID_GPU_STAGE_NONE;
}

static const char *egl_error_str(void)
{
	switch (eglGetError()) {
	case EGL_SUCCESS:
		return "EGL_SUCCESS";
	case EGL_NOT_INITIALIZED:
		return "EGL_NOT_INITIALIZED";
	case EGL_BAD_ACCESS:
		return "EGL_BAD_ACCESS";
	case EGL_BAD_ALLOC:
		return "EGL_BAD_ALLOC";
	case EGL_BAD_ATTRIBUTE:
		return "EGL_BAD_ATTRIBUTE";
	case EGL_BAD_CONFIG:
		return "EGL_BAD_CONFIG";
	case EGL_BAD_CONTEXT:
		return "EGL_BAD_CONTEXT";
	case EGL_BAD_CURRENT_SURFACE:
		return "EGL_BAD_CURRENT_SURFACE";
	case EGL_BAD_DISPLAY:
		return "EGL_BAD_DISPLAY";
	case EGL_BAD_MATCH:
		return "EGL_BAD_MATCH";
	case EGL_BAD_NATIVE_WINDOW:
		return "EGL_BAD_NATIVE_WINDOW";
	case EGL_BAD_PARAMETER:
		return "EGL_BAD_PARAMETER";
	case EGL_BAD_SURFACE:
		return "EGL_BAD_SURFACE";
	case EGL_CONTEXT_LOST:
		return "EGL_CONTEXT_LOST";
	default:
		return "EGL_UNKNOWN_ERROR";
	}
}

/* 默认使用 eglSwapInterval(0)（非阻塞呈现，降低延迟）；可通过
 * debug.obs.display.swap_interval=1 显式恢复 VSync 阻塞（=0 仍为 0）。
 * eglSwapInterval 作用于当前绑定的 draw surface，因此在 eglMakeCurrent 成功
 * 之后按 swapchain 调用一次即可，无逐帧开销。 */
static int android_desired_swap_interval(void)
{
	char value[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.obs.display.swap_interval", value) <= 0 || value[0] == '\0')
		return 0;
	if (strcmp(value, "1") == 0)
		return 1;
	if (strcmp(value, "0") == 0)
		return 0;
	return 0;
}

static void android_apply_swap_interval_if_needed(struct gl_platform *plat, struct gs_swap_chain *swap)
{
	if (!plat || !swap || !swap->wi || swap->wi->surface == EGL_NO_SURFACE)
		return;
	if (swap->wi->applied_swap_interval != -1)
		return;
	const int desired = android_desired_swap_interval();
	if (desired < 0) {
		swap->wi->applied_swap_interval = -2; /* sentinel: checked, keep EGL default */
		return;
	}
	const EGLBoolean ok = eglSwapInterval(plat->display, desired);
	swap->wi->applied_swap_interval = desired;
	blog(LOG_INFO, "Android EGL swapInterval=%d (surface=%p, ok=%d, err=%s)", desired,
	     (void *)swap->wi->surface, (int)ok, ok ? "EGL_SUCCESS" : egl_error_str());
}

/* RGBA8 + depth24 + stencil8，和 OBS 桌面端 gs_init_data 的默认请求一致
 * （GS_ZSDEPTH_24_STENCIL8）。EGL_BUFFER_SIZE 不设 32 而靠 RGBA 各 8 隐式确定，
 * 避免部分驱动因为 alpha 位数推断不同而筛不出 config。 */
static const EGLint config_attribs[] = {
	EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
	EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
	EGL_RED_SIZE, 8,
	EGL_GREEN_SIZE, 8,
	EGL_BLUE_SIZE, 8,
	EGL_ALPHA_SIZE, 8,
	EGL_DEPTH_SIZE, 24,
	EGL_STENCIL_SIZE, 8,
	EGL_NONE,
};

static const EGLint pbuffer_attribs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};

/* Request sRGB encoding when creating the window surface: EGL_KHR_gl_colorspace
 * defines EGL_GL_COLORSPACE as an eglCreateWindowSurface attribute rather than an
 * eglChooseConfig attribute (passing it to eglChooseConfig causes drivers to reject
 * the config request with EGL_BAD_ATTRIBUTE). Probe extension availability here at
 * init time; request sRGB on the surface in gl_platform_init_swapchain(). */

/* 请求 OpenGL ES 3.1 上下文（着色器生成 #version 310 es，且 gl_init_extensions 要求
 * GLAD_GL_ES_VERSION_3_1）。少数驱动不支持 EGL_KHR_create_context 的 minor 属性时会报
 * EGL_BAD_ATTRIBUTE，此时仅用 EGL_CONTEXT_CLIENT_VERSION=3 重试以获取驱动支持的最高 3.x
 * 上下文，随后由 gl_init_extensions 统一校验 3.1 能力。 */
static bool create_context(struct gl_platform *plat)
{
	static const EGLint attribs_31[] = {
		EGL_CONTEXT_CLIENT_VERSION, 3, EGL_CONTEXT_MINOR_VERSION_KHR, 1, EGL_NONE,
	};
	static const EGLint attribs_3x[] = {
		EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE,
	};

	plat->context = eglCreateContext(plat->display, plat->config, EGL_NO_CONTEXT, attribs_31);
	if (plat->context != EGL_NO_CONTEXT)
		return true;

	blog(LOG_WARNING, "eglCreateContext(3.1) failed (%s), retrying with default ES 3.x attributes", egl_error_str());
	plat->context = eglCreateContext(plat->display, plat->config, EGL_NO_CONTEXT, attribs_3x);
	if (plat->context != EGL_NO_CONTEXT)
		return true;

	blog(LOG_ERROR, "eglCreateContext failed: %s", egl_error_str());
	return false;
}

static bool gl_init_platform_egl(struct gl_platform *plat)
{
	int major = 0, minor = 0, num_config = 0;

	if (!eglBindAPI(EGL_OPENGL_ES_API)) {
		blog(LOG_ERROR, "eglBindAPI(EGL_OPENGL_ES_API) failed: %s", egl_error_str());
		return false;
	}

	plat->display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (plat->display == EGL_NO_DISPLAY) {
		blog(LOG_ERROR, "eglGetDisplay(EGL_DEFAULT_DISPLAY) failed: %s", egl_error_str());
		return false;
	}

	if (!eglInitialize(plat->display, &major, &minor)) {
		blog(LOG_ERROR, "eglInitialize failed: %s", egl_error_str());
		plat->display = EGL_NO_DISPLAY;
		return false;
	}

	blog(LOG_INFO, "EGL %d.%d initialized", major, minor);

	/* EGL_KHR_gl_colorspace determines whether window surfaces can request sRGB
	 * encoding in gl_platform_init_swapchain(). Its absence is non-fatal: preview
	 * output appears darkened without sRGB window encoding, while offscreen paths
	 * (recording/streaming using sRGB-formatted attachments) are unaffected. */
	const char *exts = eglQueryString(plat->display, EGL_EXTENSIONS);
	plat->has_gl_colorspace = gl_android_has_egl_extension(exts, "EGL_KHR_gl_colorspace");
	blog(LOG_INFO, "EGL_KHR_gl_colorspace：%s",
	     plat->has_gl_colorspace ? "支持（窗口表面将请求 sRGB 编码）"
				     : "不支持（窗口表面将使用线性色彩空间，预览可能偏暗）");

	if (!eglChooseConfig(plat->display, config_attribs, &plat->config, 1, &num_config) || num_config < 1) {
		blog(LOG_ERROR, "eglChooseConfig found no matching config (%d): %s", num_config, egl_error_str());
		return false;
	}

	if (!create_context(plat))
		return false;

	plat->pbuffer = eglCreatePbufferSurface(plat->display, plat->config, pbuffer_attribs);
	if (plat->pbuffer == EGL_NO_SURFACE) {
		blog(LOG_ERROR, "eglCreatePbufferSurface failed: %s", egl_error_str());
		return false;
	}

	return true;
}

struct gl_platform *gl_platform_create(gs_device_t *device, uint32_t adapter)
{
	struct gl_platform *plat = bzalloc(sizeof(struct gl_platform));
	plat->timing_stage = requested_gpu_stage();

	UNUSED_PARAMETER(adapter);

	/* device->plat 要在 gl_init_extensions 之前可读，后者会写 device->copy_type */
	device->plat = plat;

	if (!gl_init_platform_egl(plat))
		goto fail;

	if (!eglMakeCurrent(plat->display, plat->pbuffer, plat->pbuffer, plat->context)) {
		blog(LOG_ERROR, "eglMakeCurrent(pbuffer) failed: %s", egl_error_str());
		goto fail;
	}

	if (!gladLoadGLES2(get_proc_address)) {
		blog(LOG_ERROR, "gladLoadGLES2 failed");
		goto fail;
	}

	if (!GLAD_GL_ES_VERSION_3_1)
		blog(LOG_WARNING, "OpenGL ES 3.1 is not available on this device; "
				  "context is %s",
		     (const char *)glGetString(GL_VERSION));

	plat->vsync_presenter = android_vsync_presenter_create(plat->display, plat->config, plat->context);

	return plat;

fail:
	device->plat = NULL;
	gl_platform_destroy(plat);
	return NULL;
}

void gl_platform_destroy(struct gl_platform *plat)
{
	if (!plat)
		return;

	bool presenter_clean = true;
	if (plat->vsync_presenter) {
		presenter_clean = android_vsync_presenter_destroy(plat->vsync_presenter);
		plat->vsync_presenter = NULL;
	}

	if (plat->display != EGL_NO_DISPLAY) {
		eglMakeCurrent(plat->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		if (presenter_clean) {
			if (plat->context != EGL_NO_CONTEXT)
				eglDestroyContext(plat->display, plat->context);
			if (plat->pbuffer != EGL_NO_SURFACE)
				eglDestroySurface(plat->display, plat->pbuffer);
			eglTerminate(plat->display);
		} else {
			/* Presenter thread timed out and was detached: keep EGLDisplay/shared context
			 * alive and pin this module in memory so gs_destroy()'s dlclose() cannot unmap
			 * code while the detached thread is still unwinding. */
			Dl_info dli = {0};
			if (dladdr((const void *)gl_platform_destroy, &dli) && dli.dli_fname)
				(void)dlopen(dli.dli_fname, RTLD_NOLOAD | RTLD_NOW);
			blog(LOG_WARNING,
			     "gl_platform_destroy: skipped eglTerminate and pinned backend module after presenter detach");
		}
	}

	bfree(plat);
}

struct gl_windowinfo *gl_windowinfo_create(const struct gs_init_data *info)
{
	struct gl_windowinfo *wi = bzalloc(sizeof(struct gl_windowinfo));

	/* 所有权：swapchain 持有 ANativeWindow 的一个引用，由 shell 侧
	 * ANativeWindow_fromSurface 交出，这里在 destroy 时释放。 */
	wi->window = (ANativeWindow *)info->window.surface;
	if (wi->window)
		ANativeWindow_acquire(wi->window);

	return wi;
}

void gl_windowinfo_destroy(struct gl_windowinfo *wi)
{
	if (!wi)
		return;

	if (wi->surface != EGL_NO_SURFACE)
		blog(LOG_WARNING, "gl_windowinfo_destroy: EGL surface still alive, "
				  "gl_platform_cleanup_swapchain should have run");

	if (wi->window)
		ANativeWindow_release(wi->window);

	bfree(wi);
}

bool gl_platform_init_swapchain(struct gs_swap_chain *swap)
{
	struct gl_platform *plat = swap->device->plat;
	EGLint colorspace = 0;

	if (!swap->wi->window) {
		blog(LOG_ERROR, "gl_platform_init_swapchain: no ANativeWindow supplied "
				"(gs_init_data.window.surface is NULL)");
		return false;
	}

	/* 窗口面的编码属性（线性/sRGB）在建面这一刻定死：它决定 SurfaceFlinger 按什么解释
	 * 这块缓冲，也决定 GL_FRAMEBUFFER_SRGB 对默认帧缓冲是否生效。驱动拒绝 sRGB 面时
	 * 退回无 attrib 的建法（线性面，预览偏暗但功能不受影响）。 */
	if (plat->has_gl_colorspace) {
		static const EGLint srgb_attribs[] = {EGL_GL_COLORSPACE_KHR, EGL_GL_COLORSPACE_SRGB_KHR, EGL_NONE};
		swap->wi->surface = eglCreateWindowSurface(plat->display, plat->config, swap->wi->window, srgb_attribs);
		if (swap->wi->surface == EGL_NO_SURFACE)
			blog(LOG_WARNING, "驱动不支持 sRGB 窗口表面（%s），已回退到线性色彩空间", egl_error_str());
	}
	if (swap->wi->surface == EGL_NO_SURFACE)
		swap->wi->surface = eglCreateWindowSurface(plat->display, plat->config, swap->wi->window, NULL);
	if (swap->wi->surface == EGL_NO_SURFACE) {
		blog(LOG_ERROR, "eglCreateWindowSurface failed: %s", egl_error_str());
		return false;
	}
	swap->wi->applied_swap_interval = -1;

	/* Query the created surface directly rather than relying on the requested
	 * attribute, and log the resolved colorspace so the log line reflects the
	 * actual surface encoding. */
	bool srgb = false;
	if (eglQuerySurface(plat->display, swap->wi->surface, EGL_GL_COLORSPACE, &colorspace)) {
		srgb = (colorspace == EGL_GL_COLORSPACE_SRGB);
		blog(LOG_INFO, "Android 窗口表面色彩空间=0x%04x（%s）", (unsigned)colorspace,
		     srgb ? "sRGB，默认帧缓冲将执行硬件编码"
			  : "线性，GL_FRAMEBUFFER_SRGB 不生效，预览可能偏暗");
	} else {
		blog(LOG_INFO, "无法查询 Android 窗口表面色彩空间: %s", egl_error_str());
	}
	swap->wi->surface_is_srgb = srgb;

	if (android_vsync_presenter_is_active(plat->vsync_presenter)) {
		uint32_t w = swap->info.cx;
		uint32_t h = swap->info.cy;
		if ((!w || !h) && swap->wi->window) {
			const int32_t nw = ANativeWindow_getWidth(swap->wi->window);
			const int32_t nh = ANativeWindow_getHeight(swap->wi->window);
			if (nw > 0 && nh > 0) {
				w = (uint32_t)nw;
				h = (uint32_t)nh;
			}
		}
		swap->wi->vsync_swap = android_vsync_swap_create(plat->vsync_presenter, swap->wi->surface, srgb, w, h);
	}

	return true;
}

static void destroy_swap_surface(struct gl_platform *plat, struct gl_windowinfo *wi)
{
	bool destroy_surface = true;
	if (wi->vsync_swap) {
		if (!eglMakeCurrent(plat->display, plat->pbuffer, plat->pbuffer, plat->context))
			blog(LOG_ERROR, "destroy_swap_surface: eglMakeCurrent(pbuffer) failed: %s", egl_error_str());
		destroy_surface = android_vsync_swap_destroy(wi->vsync_swap, wi->window);
		wi->vsync_swap = NULL;
	}
	if (wi->surface != EGL_NO_SURFACE) {
		if (destroy_surface) {
			if (!eglMakeCurrent(plat->display, plat->pbuffer, plat->pbuffer, plat->context))
				blog(LOG_ERROR, "destroy_swap_surface: fallback eglMakeCurrent(pbuffer) failed: %s",
				     egl_error_str());
			eglDestroySurface(plat->display, wi->surface);
		}
		wi->surface = EGL_NO_SURFACE;
		wi->applied_swap_interval = -1;
	}
}

void gl_platform_cleanup_swapchain(struct gs_swap_chain *swap)
{
	struct gl_platform *plat = swap->device->plat;

	destroy_swap_surface(plat, swap->wi);
	if (swap->wi->gpu_timer.generated) {
		eglMakeCurrent(plat->display, plat->pbuffer, plat->pbuffer, plat->context);
		android_gpu_timer_destroy(&swap->wi->gpu_timer);
	}
}

void gl_getclientsize(const struct gs_swap_chain *swap, uint32_t *width, uint32_t *height)
{
	struct gl_platform *plat = swap->device->plat;
	ANativeWindow *window = swap->wi->window;

	/* In VSync presenter mode, the presenter thread exclusively owns wi->surface
	 * (eglMakeCurrent / eglQuerySurface / eglSwapBuffers). Calling eglQuerySurface
	 * concurrently from the OBS graphics thread races inside Mali (SIGSEGV in
	 * egl_color_buffer_get_width). Furthermore, the graphics thread renders into
	 * vsync_swap's offscreen FBO, so viewport Y-flipping must use that FBO's size. */
	if (swap->wi->vsync_swap) {
		if (android_vsync_swap_current_size(swap->wi->vsync_swap, width, height))
			return;
		if (swap->info.cx > 0 && swap->info.cy > 0) {
			*width = swap->info.cx;
			*height = swap->info.cy;
			return;
		}
	} else if (swap->wi->surface != EGL_NO_SURFACE) {
		EGLint w = 0, h = 0;
		if (eglQuerySurface(plat->display, swap->wi->surface, EGL_WIDTH, &w) &&
		    eglQuerySurface(plat->display, swap->wi->surface, EGL_HEIGHT, &h) && w > 0 && h > 0) {
			*width = (uint32_t)w;
			*height = (uint32_t)h;
			return;
		}
	}

	if (window) {
		const int32_t nw = ANativeWindow_getWidth(window);
		const int32_t nh = ANativeWindow_getHeight(window);
		if (nw > 0 && nh > 0) {
			*width = (uint32_t)nw;
			*height = (uint32_t)nh;
			return;
		}
	}

	*width = swap->info.cx;
	*height = swap->info.cy;
}

/* ANativeWindow 尺寸变化时 EGL 自动跟上，不需要像 X11 那样 configure window。 */
void gl_update(gs_device_t *device)
{
	UNUSED_PARAMETER(device);
}

void gl_clear_context(gs_device_t *device)
{
	struct gl_platform *plat = device->plat;

	if (!eglMakeCurrent(plat->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT))
		blog(LOG_ERROR, "gl_clear_context failed: %s", egl_error_str());
}

static void invalidate_swap_surface(gs_device_t *device, const char *caller)
{
	struct gl_platform *plat = device->plat;
	struct gs_swap_chain *swap = device->cur_swap;

	blog(LOG_ERROR, "%s failed: %s —— 作废该窗口面并回退 pbuffer 限频重试", caller, egl_error_str());
	if (swap && swap->wi->surface != EGL_NO_SURFACE) {
		android_egl_retry_invalidate(&swap->wi->retry, os_gettime_ns());
		destroy_swap_surface(plat, swap->wi);
		if (!device->cur_fbo)
			glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
	}
}

void device_enter_context(gs_device_t *device)
{
	struct gl_platform *plat = device->plat;
	const bool using_swap = device->cur_swap && device->cur_swap->wi->surface != EGL_NO_SURFACE &&
				!device->cur_swap->wi->vsync_swap;
	EGLSurface surface = using_swap ? device->cur_swap->wi->surface : plat->pbuffer;

	if (!eglMakeCurrent(plat->display, surface, surface, plat->context)) {
		if (using_swap) {
			invalidate_swap_surface(device, "device_enter_context");
		} else {
			blog(LOG_ERROR, "device_enter_context failed: %s", egl_error_str());
		}
	} else if (using_swap) {
		android_apply_swap_interval_if_needed(plat, device->cur_swap);
	}
}

void device_leave_context(gs_device_t *device)
{
	struct gl_platform *plat = device->plat;

	if (!eglMakeCurrent(plat->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT))
		blog(LOG_ERROR, "device_leave_context failed: %s", egl_error_str());
}

void *device_get_device_obj(gs_device_t *device)
{
	return (void *)device->plat->context;
}

GLuint gl_android_default_fbo(const gs_device_t *device)
{
	if (device && device->cur_swap && device->cur_swap->wi && device->cur_swap->wi->vsync_swap)
		return android_vsync_swap_current_fbo(device->cur_swap->wi->vsync_swap);
	return 0;
}

void gl_android_begin_scene(gs_device_t *device)
{
	if (!device || !device->cur_swap || !device->cur_swap->wi || !device->cur_swap->wi->vsync_swap)
		return;
	const GLuint fbo = android_vsync_swap_prepare_fbo(device->cur_swap->wi->vsync_swap, device->cur_swap->info.cx,
							  device->cur_swap->info.cy);
	if (!device->cur_fbo)
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
}

void device_load_swapchain(gs_device_t *device, gs_swapchain_t *swap)
{
	if (device->cur_swap == swap)
		return;

	struct gs_swap_chain *prev = device->cur_swap;
	device->cur_swap = swap;

	const bool prev_direct = prev && prev->wi && prev->wi->surface != EGL_NO_SURFACE && !prev->wi->vsync_swap;
	const bool next_direct = swap && swap->wi && swap->wi->surface != EGL_NO_SURFACE && !swap->wi->vsync_swap;
	if (prev_direct || next_direct || eglGetCurrentContext() != device->plat->context)
		device_enter_context(device);

	if (!device->cur_fbo)
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl_android_default_fbo(device));
}

static bool retry_window_surface(void *opaque)
{
	struct gs_swap_chain *swap = opaque;
	struct gl_platform *plat = swap->device->plat;
	if (!gl_platform_init_swapchain(swap))
		return false;
	if (!swap->wi->vsync_swap) {
		if (!eglMakeCurrent(plat->display, swap->wi->surface, swap->wi->surface, plat->context)) {
			blog(LOG_WARNING, "重建窗口面后 eglMakeCurrent 失败: %s", egl_error_str());
			eglMakeCurrent(plat->display, plat->pbuffer, plat->pbuffer, plat->context);
			eglDestroySurface(plat->display, swap->wi->surface);
			swap->wi->surface = EGL_NO_SURFACE;
			swap->wi->applied_swap_interval = -1;
			return false;
		}
		android_apply_swap_interval_if_needed(plat, swap);
	}
	blog(LOG_INFO, "Android EGL 窗口面已恢复");
	return true;
}

bool device_is_present_ready(gs_device_t *device)
{
	struct gs_swap_chain *swap = device->cur_swap;
	if (!swap)
		return false;
	if (swap->wi->vsync_swap && android_vsync_swap_surface_lost(swap->wi->vsync_swap))
		invalidate_swap_surface(device, "vsync_present");
	if (swap->wi->surface == EGL_NO_SURFACE)
		android_egl_retry_run(&swap->wi->retry, os_gettime_ns(), retry_window_surface, swap);
	return swap->wi->surface != EGL_NO_SURFACE;
}

void device_present(gs_device_t *device)
{
	struct gl_platform *plat = device->plat;
	const uint64_t frame_time_ns = plat->next_present_frame_time_ns;
	const uint64_t frame_interval_ns = plat->next_present_interval_ns;
	plat->next_present_frame_time_ns = 0;
	plat->next_present_interval_ns = 0;

	if (!device_is_present_ready(device)) {
		plat->last_present_status = GS_ANDROID_PRESENT_NOT_READY;
		blog(LOG_ERROR, "device_present: no usable swapchain surface");
		return;
	}

	if (device->cur_swap->wi->vsync_swap) {
		const enum android_vsync_submit_result submit_res = android_vsync_swap_submit(
			device->cur_swap->wi->vsync_swap, frame_time_ns, frame_interval_ns);
		if (submit_res == ANDROID_VSYNC_SUBMIT_OK) {
			plat->last_present_status = GS_ANDROID_PRESENT_SUCCESS;
			android_egl_retry_succeeded(&device->cur_swap->wi->retry);
			return;
		}
		if (submit_res == ANDROID_VSYNC_SUBMIT_SKIPPED) {
			plat->last_present_status = GS_ANDROID_PRESENT_NOT_READY;
			return;
		}
		plat->last_present_status = GS_ANDROID_PRESENT_FAILED;
		invalidate_swap_surface(device, "vsync_present");
		return;
	}

	if (eglSwapBuffers(plat->display, device->cur_swap->wi->surface)) {
		plat->last_present_status = GS_ANDROID_PRESENT_SUCCESS;
		android_egl_retry_succeeded(&device->cur_swap->wi->retry);
		return;
	}

	plat->last_present_status = GS_ANDROID_PRESENT_FAILED;

	/* A failed eglSwapBuffers indicates the surface is no longer usable (typically
	 * EGL_BAD_SURFACE when a SurfaceView buffer queue is abandoned). Invalidate the
	 * surface immediately; leaving wi->surface non-null would keep
	 * device_is_present_ready() returning true and cause the render loop to spin
	 * against a dead handle without waiting for vsync.
	 *
	 * Mirror gl_platform_cleanup_swapchain(): switch back to the pbuffer before
	 * destroying the window surface, then reset wi->surface to EGL_NO_SURFACE so
	 * device_is_present_ready() returns false and cleanup will not double-destroy it.
	 * Readiness checks periodically attempt to recreate the surface while the window
	 * reference remains valid; full window teardown destroys the swapchain and stops
	 * retries. */
	invalidate_swap_surface(device, "eglSwapBuffers");
}

bool device_enum_adapters(gs_device_t *device, bool (*callback)(void *param, const char *name, uint32_t id),
			  void *param)
{
	UNUSED_PARAMETER(device);

	/* EGL 在 Android 上只暴露一个 GPU（平台实现决定），没有枚举多显卡的接口。 */
	return callback(param, "EGL Default Display", 0);
}

bool device_is_monitor_hdr(gs_device_t *device, void *monitor)
{
	UNUSED_PARAMETER(device);
	UNUSED_PARAMETER(monitor);
	return false;
}

bool device_shared_texture_available(void)
{
	return false;
}

int device_android_last_present_status(gs_device_t *device)
{
	if (!device || !device->plat)
		return GS_ANDROID_PRESENT_NONE;
	return device->plat->last_present_status;
}

void device_android_set_present_pacing(gs_device_t *device, uint64_t frame_time_ns, uint64_t frame_interval_ns)
{
	if (!device || !device->plat)
		return;
	device->plat->next_present_frame_time_ns = frame_time_ns;
	device->plat->next_present_interval_ns = frame_interval_ns;
}

void device_android_request_vsync_reprobe(gs_device_t *device)
{
	if (!device || !device->plat || !device->plat->vsync_presenter)
		return;
	android_vsync_presenter_request_reprobe(device->plat->vsync_presenter);
}

void device_android_gpu_timer_begin(gs_device_t *device)
{
	struct gs_swap_chain *swap = device ? device->cur_swap : NULL;
	/* GL_TIME_ELAPSED queries cannot nest. Each stage diagnostic excludes display queries. */
	if (!swap || !swap->wi || device->plat->timing_stage != GS_ANDROID_GPU_STAGE_NONE)
		return;
	android_gpu_timer_frame_begin(&swap->wi->gpu_timer, (void *)swap, swap->info.cx, swap->info.cy);
}

void device_android_gpu_timer_end(gs_device_t *device)
{
	struct gs_swap_chain *swap = device ? device->cur_swap : NULL;
	if (!swap || !swap->wi)
		return;
	android_gpu_timer_frame_end(&swap->wi->gpu_timer);
}

void device_android_gpu_stage_begin(gs_device_t *device, enum gs_android_gpu_stage stage)
{
	struct gl_platform *plat = device->plat;
	if (stage != GS_ANDROID_GPU_STAGE_NONE && plat->timing_stage == stage)
		android_gpu_timer_stage_begin(&plat->stage_timer, gpu_stage_names[stage]);
}

void device_android_gpu_stage_end(gs_device_t *device, enum gs_android_gpu_stage stage)
{
	struct gl_platform *plat = device->plat;
	if (stage != GS_ANDROID_GPU_STAGE_NONE && plat->timing_stage == stage)
		android_gpu_timer_frame_end(&plat->stage_timer);
}
