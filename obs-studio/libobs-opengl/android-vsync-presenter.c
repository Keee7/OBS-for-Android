/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "android-vsync-presenter.h"
#include "android-vsync-period.h"
#include "gl-subsystem.h"

#include <android/looper.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <EGL/eglext.h>
#include <util/bmem.h>
#include <util/platform.h>

#define VSYNC_SLOT_COUNT 4
#define VSYNC_PENDING_CAP 2
#define VSYNC_STATS_WINDOW_NS UINT64_C(5000000000)
#define VSYNC_DETACH_TIMEOUT_NS UINT64_C(500000000)
#define VSYNC_SHUTDOWN_TIMEOUT_NS UINT64_C(1000000000)
#define VSYNC_REANCHOR_GAP_NS UINT64_C(500000000) /* 500 ms idle gap */
#define VSYNC_MIN_DEADLINE_MARGIN_NS UINT64_C(5000000)
#define VSYNC_MAX_DEADLINE_MARGIN_NS UINT64_C(12000000)
#define VSYNC_SWAP_MARGIN_EXTRA_NS UINT64_C(2000000)

#ifndef EGL_NO_SYNC_KHR
#define EGL_NO_SYNC_KHR ((EGLSyncKHR)0)
#endif
#ifndef EGL_SYNC_FENCE_KHR
#define EGL_SYNC_FENCE_KHR 0x30F9
#endif
#ifndef EGL_SYNC_FLUSH_COMMANDS_BIT_KHR
#define EGL_SYNC_FLUSH_COMMANDS_BIT_KHR 0x0001
#endif
#ifndef EGL_FOREVER_KHR
#define EGL_FOREVER_KHR 0xFFFFFFFFFFFFFFFFULL
#endif
#ifndef GL_FRAMEBUFFER_SRGB_EXT
#define GL_FRAMEBUFFER_SRGB_EXT 0x8DB9
#endif

typedef struct AChoreographer AChoreographer;
typedef struct AChoreographerFrameCallbackData AChoreographerFrameCallbackData;
typedef void (*AChoreographer_frameCallback)(long frameTimeNanos, void *data);
typedef void (*AChoreographer_frameCallback64)(int64_t frameTimeNanos, void *data);
typedef void (*AChoreographer_vsyncCallback)(const AChoreographerFrameCallbackData *callbackData, void *data);
typedef void (*AChoreographer_refreshRateCallback)(int64_t vsyncPeriodNanos, void *data);
typedef AChoreographer *(*pfn_choreo_get_instance_t)(void);
typedef void (*pfn_choreo_post_cb_t)(AChoreographer *, AChoreographer_frameCallback, void *);
typedef void (*pfn_choreo_post_cb64_t)(AChoreographer *, AChoreographer_frameCallback64, void *);
typedef void (*pfn_choreo_post_vsync_cb_t)(AChoreographer *, AChoreographer_vsyncCallback, void *);
typedef void (*pfn_choreo_reg_refresh_cb_t)(AChoreographer *, AChoreographer_refreshRateCallback, void *);
typedef void (*pfn_choreo_unreg_refresh_cb_t)(AChoreographer *, AChoreographer_refreshRateCallback, void *);
typedef int64_t (*pfn_choreo_data_frame_time_t)(const AChoreographerFrameCallbackData *);
typedef size_t (*pfn_choreo_data_timelines_len_t)(const AChoreographerFrameCallbackData *);
typedef size_t (*pfn_choreo_data_pref_timeline_t)(const AChoreographerFrameCallbackData *);
typedef int64_t (*pfn_choreo_data_exp_present_t)(const AChoreographerFrameCallbackData *, size_t);
typedef int64_t (*pfn_choreo_data_deadline_t)(const AChoreographerFrameCallbackData *, size_t);

struct vsync_slot {
	GLuint tex;
	GLuint fbo;
	GLuint ds_rbo;
	uint32_t width;
	uint32_t height;
	uint32_t alloc_width;
	uint32_t alloc_height;
	uint32_t oversize_frames;
	bool is_srgb;
	EGLSyncKHR produced_sync;
	EGLSyncKHR consumed_sync;
	uint64_t content_ts_ns;
	uint64_t content_interval_ns;
	uint64_t submit_ts_ns;
};

struct android_present_pacer {
	bool anchored;
	uint64_t anchor_content_ns;
	uint64_t anchor_present_ns;
	uint64_t last_content_ns;
	uint64_t last_target_ns;
	uint64_t last_interval_ns;
};

struct vsync_callback_info {
	uint64_t frame_time_ns;
	uint64_t safe_present_ns;
	uint64_t vsync_period_ns;
	size_t timeline_idx;
	size_t timeline_len;
};

struct android_vsync_swap {
	struct android_vsync_presenter *presenter;
	struct android_vsync_swap *next;

	EGLSurface surface;
	ANativeWindow *deferred_window;
	bool surface_is_srgb;
	bool swap_interval_applied;
	bool surface_lost;
	bool detaching;
	bool detached_ack;
	bool deferred_free;
	bool deferred_destroy_surface;
	bool presenting;
	uint64_t last_presented_vsync_gen;

	struct vsync_slot slots[VSYNC_SLOT_COUNT];
	int write_slot;
	int pending_queue[VSYNC_PENDING_CAP];
	int pending_count;
	int presenting_slot;
	struct android_present_pacer pacer;
};

struct android_vsync_presenter {
	EGLDisplay display;
	EGLConfig config;
	EGLContext shared_context;
	EGLContext context;
	EGLSurface pbuffer;
	EGLSurface bound_surface;

	PFNEGLCREATESYNCKHRPROC create_sync;
	PFNEGLDESTROYSYNCKHRPROC destroy_sync;
	PFNEGLWAITSYNCKHRPROC wait_sync;
	PFNEGLCLIENTWAITSYNCKHRPROC client_wait_sync;
	PFNEGLPRESENTATIONTIMEANDROIDPROC presentation_time;

	pfn_choreo_get_instance_t choreo_get_instance;
	pfn_choreo_post_cb_t choreo_post_cb;
	pfn_choreo_post_cb64_t choreo_post_cb64;
	pfn_choreo_post_vsync_cb_t choreo_post_vsync_cb;
	pfn_choreo_reg_refresh_cb_t choreo_reg_refresh_cb;
	pfn_choreo_unreg_refresh_cb_t choreo_unreg_refresh_cb;
	pfn_choreo_data_frame_time_t choreo_data_frame_time;
	pfn_choreo_data_timelines_len_t choreo_data_timelines_len;
	pfn_choreo_data_pref_timeline_t choreo_data_pref_timeline;
	pfn_choreo_data_exp_present_t choreo_data_exp_present;
	pfn_choreo_data_deadline_t choreo_data_deadline;
	AChoreographer *choreo;
	bool refresh_cb_registered;
	bool pacing_enabled;

	GLuint program;
	GLuint vao;
	GLuint sampler;
	GLint u_image;
	GLint u_uv_scale;
	GLint u_uv_max;
	bool has_srgb_write_control;

	int wake_fd;
	pthread_t thread;
	bool thread_started;
	bool init_done;
	bool active;
	bool stopping;
	bool thread_exited;
	bool vsync_armed;
	enum android_vsync_cb_kind vsync_armed_kind;
	uint64_t vsync_gen;

	/* Display VSync timing & swap duration tracking (protected by mutex). */
	struct android_vsync_period_tracker period;
	uint64_t swap_ema_ns;

	pthread_mutex_t mutex;
	pthread_cond_t cond;
	struct android_vsync_swap *swaps;

	struct {
		uint64_t win_start_ns;
		uint64_t vsyncs;
		uint64_t presents;
		uint64_t deferred;
		uint64_t superseded;
		uint64_t fails;
		uint64_t swap_us_sum;
		uint32_t swap_us_min;
		uint32_t swap_us_max;
		uint32_t last_td_us;
		uint32_t last_tl_idx;
		uint32_t last_tl_len;
		uint32_t gate_counter;
		bool enabled;
	} stats;
};

static const char *const blit_vs_src =
	"#version 300 es\n"
	"out vec2 v_uv;\n"
	"void main() {\n"
	"    vec2 pos = vec2((gl_VertexID == 1) ? 3.0 : -1.0, (gl_VertexID == 2) ? 3.0 : -1.0);\n"
	"    v_uv = pos * 0.5 + 0.5;\n"
	"    gl_Position = vec4(pos, 0.0, 1.0);\n"
	"}\n";

static const char *const blit_fs_src =
	"#version 300 es\n"
	"precision mediump float;\n"
	"uniform sampler2D u_image;\n"
	"uniform vec2 u_uv_scale;\n"
	"uniform vec2 u_uv_max;\n"
	"in vec2 v_uv;\n"
	"out vec4 frag_color;\n"
	"void main() {\n"
	"    vec2 uv = min(v_uv * u_uv_scale, u_uv_max);\n"
	"    frag_color = texture(u_image, uv);\n"
	"}\n";

static bool vsync_presenter_property_enabled(void)
{
	char val[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.obs.display.vsync_presenter", val) > 0 && val[0] == '0' && val[1] == '\0')
		return false;
	return true;
}

static bool vsync_pacing_property_enabled(void)
{
	char val[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.obs.display.vsync_pacing", val) > 0 && val[0] == '0' && val[1] == '\0')
		return false;
	return true;
}

static bool display_stats_enabled(void)
{
	char val[PROP_VALUE_MAX] = {0};
	return __system_property_get("debug.obs.display_stats", val) > 0 && strcmp(val, "1") == 0;
}

static uint64_t presenter_effective_vsync_period_locked(const struct android_vsync_presenter *p)
{
	return android_vsync_period_effective(&p->period);
}

static bool swap_slot_in_pending_locked(const struct android_vsync_swap *s, int slot_idx)
{
	for (int i = 0; i < s->pending_count; i++) {
		if (s->pending_queue[i] == slot_idx)
			return true;
	}
	return false;
}

/* Universal cadence pacer: aligns content frames (video_time / interval_ns) onto the
 * display's live VSync scanout grid across arbitrary refresh rates (60/90/120/144/165Hz,
 * LTPO dynamic switching) and content rates (24/25/30/50/59.94/60/120fps).
 * Returns true to present now (writing *out_pts_ns for eglPresentationTimeANDROID),
 * or false to defer this swapchain to the next VSync callback. */
static bool pacer_decide(struct android_present_pacer *pacer, uint64_t content_ts_ns, uint64_t content_interval_ns,
			 uint64_t submit_ts_ns, const struct vsync_callback_info *cb, int pending_count,
			 bool pacing_enabled, bool has_pts, uint64_t *out_pts_ns)
{
	*out_pts_ns = 0;
	if (!pacing_enabled)
		return true;

	const uint64_t td = android_vsync_valid_period(cb->vsync_period_ns) ? cb->vsync_period_ns
									    : ANDROID_VSYNC_DEFAULT_PERIOD_NS;
	const uint64_t safe_present = cb->safe_present_ns;

	/* Fast path: unpaced caller or content rate >= display refresh rate (e.g. 60fps@60Hz,
	 * 120fps@60Hz/120Hz). Still attach eglPresentationTimeANDROID to prevent SurfaceFlinger
	 * from bouncing between tight and relaxed latch deadlines. */
	if (content_ts_ns == 0 || content_interval_ns == 0 || content_interval_ns <= td + td / 16ULL) {
		pacer->anchored = false;
		uint64_t target = safe_present;
		if (pacer->last_target_ns > 0 && target <= pacer->last_target_ns) {
			const uint64_t steps = (pacer->last_target_ns - target) / td + 1ULL;
			target += steps * td;
		}
		if (target > safe_present + td / 2ULL)
			return false;
		pacer->last_content_ns = content_ts_ns;
		pacer->last_target_ns = target;
		pacer->last_interval_ns = content_interval_ns;
		if (has_pts && target > td / 4ULL)
			*out_pts_ns = target - td / 4ULL;
		return true;
	}

	/* Cold start, idle gap, clock reset, or OBS output FPS change -> anchor. */
	if (!pacer->anchored || content_ts_ns <= pacer->last_content_ns ||
	    (content_ts_ns - pacer->last_content_ns) > VSYNC_REANCHOR_GAP_NS ||
	    content_interval_ns != pacer->last_interval_ns) {
		const uint64_t wait_ns = (cb->frame_time_ns > submit_ts_ns) ? (cb->frame_time_ns - submit_ts_ns) : 0ULL;
		uint64_t cushion = 0;
		/* If the first frame arrived right before VSync and content_interval >= 1.75 * td
		 * (e.g. 60fps on 120/144Hz, 30fps on 60/90/120Hz), add 1 display VSync of initial
		 * arrival-jitter headroom so the very next frame won't miss its VSync. */
		if (wait_ns < td / 2ULL && content_interval_ns >= (td * 7ULL) / 4ULL && pending_count < 2)
			cushion = td;
		pacer->anchored = true;
		pacer->anchor_content_ns = content_ts_ns;
		pacer->anchor_present_ns = safe_present + cushion;
		pacer->last_content_ns = content_ts_ns;
		pacer->last_interval_ns = content_interval_ns;
		if (cushion > 0)
			return false;
		pacer->last_target_ns = safe_present;
		if (has_pts && safe_present > td / 4ULL)
			*out_pts_ns = safe_present - td / 4ULL;
		return true;
	}

	const uint64_t desired = pacer->anchor_present_ns + (content_ts_ns - pacer->anchor_content_ns);

	/* Quantize desired onto the display VSync grid rooted at safe_present:
	 * k = round((desired - safe_present) / td). */
	int64_t k = 0;
	if (desired >= safe_present) {
		const uint64_t diff = desired - safe_present;
		k = (int64_t)((diff + td / 2ULL) / td);
	} else {
		const uint64_t diff = safe_present - desired;
		k = -(int64_t)((diff + td / 2ULL) / td);
	}

	uint64_t target = (k >= 0) ? (safe_present + (uint64_t)k * td) : (safe_present - (uint64_t)(-k) * td);

	if (k > 0) {
		/* Target scanout is still >= 1 display VSync ahead. Defer until the VSync feeding
		 * target, unless a newer frame is already queued behind this one or desired jumped
		 * unreasonably far ahead (e.g. after a stall), in which case pull anchor back. */
		const uint64_t max_ahead = (content_interval_ns * 2ULL > td * 4ULL) ? (content_interval_ns * 2ULL)
										    : (td * 4ULL);
		if (pending_count >= 2 || (target - safe_present) > max_ahead) {
			const uint64_t pull = target - safe_present;
			pacer->anchor_present_ns =
				(pacer->anchor_present_ns > pull) ? (pacer->anchor_present_ns - pull) : safe_present;
			target = safe_present;
			k = 0;
		} else {
			return false;
		}
	}

	if (k < 0) {
		/* Frame arrived late for its scheduled VSync. Shift anchor forward by the exact
		 * integer-VSync slip so future frames stay phase-locked with arrival headroom
		 * instead of oscillating back and forth (3-1-3-1 judder). */
		const uint64_t slip = safe_present - target;
		pacer->anchor_present_ns += slip;
		target = safe_present;
	}

	/* Never schedule two distinct frames on the exact same display VSync. */
	if (pacer->last_target_ns > 0 && target <= pacer->last_target_ns)
		return false;

	pacer->last_content_ns = content_ts_ns;
	pacer->last_target_ns = target;
	pacer->last_interval_ns = content_interval_ns;
	if (has_pts && target > td / 4ULL)
		*out_pts_ns = target - td / 4ULL;
	return true;
}

static void wake_presenter(struct android_vsync_presenter *p)
{
	if (p->wake_fd < 0)
		return;
	const uint64_t one = 1;
	ssize_t r;
	do {
		r = write(p->wake_fd, &one, sizeof(one));
	} while (r < 0 && errno == EINTR);
}

static GLuint compile_shader(GLenum type, const char *src)
{
	GLuint sh = glCreateShader(type);
	if (!sh)
		return 0;
	glShaderSource(sh, 1, &src, NULL);
	glCompileShader(sh);
	GLint ok = GL_FALSE;
	glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
	if (ok != GL_TRUE) {
		char log_buf[256] = {0};
		glGetShaderInfoLog(sh, (GLsizei)sizeof(log_buf), NULL, log_buf);
		blog(LOG_ERROR, "Android VSync presenter: shader compile failed: %s", log_buf);
		glDeleteShader(sh);
		return 0;
	}
	return sh;
}

static GLuint create_blit_program(void)
{
	GLuint vs = compile_shader(GL_VERTEX_SHADER, blit_vs_src);
	GLuint fs = compile_shader(GL_FRAGMENT_SHADER, blit_fs_src);
	if (!vs || !fs) {
		if (vs)
			glDeleteShader(vs);
		if (fs)
			glDeleteShader(fs);
		return 0;
	}
	GLuint prog = glCreateProgram();
	if (prog) {
		glAttachShader(prog, vs);
		glAttachShader(prog, fs);
		glLinkProgram(prog);
		GLint ok = GL_FALSE;
		glGetProgramiv(prog, GL_LINK_STATUS, &ok);
		if (ok != GL_TRUE) {
			char log_buf[256] = {0};
			glGetProgramInfoLog(prog, (GLsizei)sizeof(log_buf), NULL, log_buf);
			blog(LOG_ERROR, "Android VSync presenter: program link failed: %s", log_buf);
			glDeleteProgram(prog);
			prog = 0;
		}
	}
	glDeleteShader(vs);
	glDeleteShader(fs);
	return prog;
}

static bool presenter_wait_sync(struct android_vsync_presenter *p, EGLSyncKHR *sync_io, uint64_t cpu_timeout_ns)
{
	if (!sync_io || *sync_io == EGL_NO_SYNC_KHR)
		return true;
	EGLSyncKHR sync = *sync_io;
	if (p->wait_sync && p->wait_sync(p->display, sync, 0) == EGL_TRUE) {
		p->destroy_sync(p->display, sync);
		*sync_io = EGL_NO_SYNC_KHR;
		return true;
	}
	if (p->client_wait_sync) {
		const EGLint status =
			p->client_wait_sync(p->display, sync, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR, cpu_timeout_ns);
		if (status == EGL_CONDITION_SATISFIED_KHR) {
			p->destroy_sync(p->display, sync);
			*sync_io = EGL_NO_SYNC_KHR;
			return true;
		}
		if (status == EGL_TIMEOUT_EXPIRED_KHR) {
			/* Keep sync intact so caller retains the barrier for future checks. */
			return false;
		}
		/* EGL_FALSE: sync object is invalid/errored; destroy it to avoid leaking. */
		p->destroy_sync(p->display, sync);
		*sync_io = EGL_NO_SYNC_KHR;
		return false;
	}
	/* GPU wait failed and no client_wait_sync is available: retain sync. */
	return false;
}

static void presenter_free_deferred_swap(struct android_vsync_presenter *p, struct android_vsync_swap *s,
					 bool has_gl_context)
{
	/* Called on presenter thread after s->presenting is false and s->surface is no
	 * longer bound. Per-context FBOs were already deleted on the graphics thread
	 * during detach timeout. */
	for (int i = 0; i < VSYNC_SLOT_COUNT; i++) {
		if (s->slots[i].produced_sync != EGL_NO_SYNC_KHR) {
			p->destroy_sync(p->display, s->slots[i].produced_sync);
			s->slots[i].produced_sync = EGL_NO_SYNC_KHR;
		}
		if (s->slots[i].consumed_sync != EGL_NO_SYNC_KHR) {
			p->destroy_sync(p->display, s->slots[i].consumed_sync);
			s->slots[i].consumed_sync = EGL_NO_SYNC_KHR;
		}
		if (has_gl_context) {
			if (s->slots[i].ds_rbo) {
				glDeleteRenderbuffers(1, &s->slots[i].ds_rbo);
				s->slots[i].ds_rbo = 0;
			}
			if (s->slots[i].tex) {
				glDeleteTextures(1, &s->slots[i].tex);
				s->slots[i].tex = 0;
			}
		}
	}
	if (s->deferred_destroy_surface && s->surface != EGL_NO_SURFACE) {
		eglDestroySurface(p->display, s->surface);
		s->surface = EGL_NO_SURFACE;
	}
	if (s->deferred_window) {
		ANativeWindow_release(s->deferred_window);
		s->deferred_window = NULL;
	}
	bfree(s);
}

static void presenter_stats_maybe_flush(struct android_vsync_presenter *p, uint64_t now_ns)
{
	if (++p->stats.gate_counter >= 60) {
		p->stats.gate_counter = 0;
		const bool en = display_stats_enabled();
		if (en != p->stats.enabled) {
			memset(&p->stats, 0, sizeof(p->stats));
			p->stats.enabled = en;
		}
	}
	if (!p->stats.enabled)
		return;
	if (!p->stats.win_start_ns) {
		p->stats.win_start_ns = now_ns;
		return;
	}
	if (now_ns <= p->stats.win_start_ns || (now_ns - p->stats.win_start_ns) < VSYNC_STATS_WINDOW_NS)
		return;
	const uint64_t elapsed_ms = (now_ns - p->stats.win_start_ns) / UINT64_C(1000000);
	const uint32_t avg_us = p->stats.presents ? (uint32_t)(p->stats.swap_us_sum / p->stats.presents) : 0;
	blog(LOG_INFO,
	     "Android VSync presenter stats (win=%llums): vsyncs=%llu presents=%llu deferred=%llu superseded=%llu "
	     "fail=%llu swap_us[min=%u avg=%u max=%u] td_us=%u tl=%u/%u pts=%d",
	     (unsigned long long)elapsed_ms, (unsigned long long)p->stats.vsyncs,
	     (unsigned long long)p->stats.presents, (unsigned long long)p->stats.deferred,
	     (unsigned long long)p->stats.superseded, (unsigned long long)p->stats.fails, p->stats.swap_us_min, avg_us,
	     p->stats.swap_us_max, p->stats.last_td_us, p->stats.last_tl_idx, p->stats.last_tl_len,
	     p->presentation_time ? 1 : 0);
	p->stats.win_start_ns = now_ns;
	p->stats.vsyncs = 0;
	p->stats.presents = 0;
	p->stats.deferred = 0;
	p->stats.superseded = 0;
	p->stats.fails = 0;
	p->stats.swap_us_sum = 0;
	p->stats.swap_us_min = 0;
	p->stats.swap_us_max = 0;
}

static void presenter_release_surface_binding(struct android_vsync_presenter *p)
{
	if (p->bound_surface != p->pbuffer) {
		if (eglMakeCurrent(p->display, p->pbuffer, p->pbuffer, p->context)) {
			p->bound_surface = p->pbuffer;
		} else {
			eglMakeCurrent(p->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
			p->bound_surface = EGL_NO_SURFACE;
		}
	}
}

static void presenter_ack_detaching_locked(struct android_vsync_presenter *p)
{
	/* Never hold p->mutex across eglMakeCurrent / GL cleanup so callers waiting in
	 * pthread_cond_timedwait() are guaranteed to wake within their deadline. */
	for (;;) {
		bool need_release_binding = false;
		struct android_vsync_swap *deferred_list = NULL;
		bool any_acked = false;

		struct android_vsync_swap **pp = &p->swaps;
		while (*pp) {
			struct android_vsync_swap *s = *pp;
			if (s->detaching && !s->presenting) {
				if (p->bound_surface == s->surface) {
					need_release_binding = true;
					break;
				}
				if (s->deferred_free) {
					*pp = s->next;
					s->next = deferred_list;
					deferred_list = s;
					continue;
				}
				if (!s->detached_ack) {
					s->detached_ack = true;
					any_acked = true;
				}
			}
			pp = &s->next;
		}

		if (any_acked)
			pthread_cond_broadcast(&p->cond);

		if (!need_release_binding && !deferred_list)
			break;

		pthread_mutex_unlock(&p->mutex);
		if (need_release_binding)
			presenter_release_surface_binding(p);
		while (deferred_list) {
			struct android_vsync_swap *next = deferred_list->next;
			presenter_free_deferred_swap(p, deferred_list, p->bound_surface != EGL_NO_SURFACE);
			deferred_list = next;
		}
		pthread_mutex_lock(&p->mutex);
	}
}

static void presenter_arm_vsync_locked(struct android_vsync_presenter *p, enum android_vsync_cb_kind kind);

static void presenter_handle_vsync(struct android_vsync_presenter *p, const struct vsync_callback_info *cb)
{
	pthread_mutex_lock(&p->mutex);
	p->vsync_armed = false;
	presenter_ack_detaching_locked(p);
	if (p->stopping) {
		pthread_mutex_unlock(&p->mutex);
		return;
	}
	const uint64_t gen = ++p->vsync_gen;
	p->stats.vsyncs++;
	p->stats.last_td_us = (uint32_t)(cb->vsync_period_ns / 1000ULL);
	p->stats.last_tl_idx = (uint32_t)cb->timeline_idx;
	p->stats.last_tl_len = (uint32_t)cb->timeline_len;
	const bool hold_present = android_vsync_period_consume_quiet_hold(&p->period);

	/* Present at most one snapshot per swapchain per VSync callback; newly arriving
	 * frames or deferred swapchains wait for the next VSync so no single window can
	 * starve others. Skip swapping briefly during a bounded quiet probe so sustained
	 * slow swaps cannot indefinitely mask a real refresh-rate change. */
	for (; !hold_present;) {
		struct android_vsync_swap *target = NULL;
		int slot_idx = -1;
		EGLSurface surf = EGL_NO_SURFACE;
		GLuint tex = 0;
		uint32_t slot_w = 0;
		uint32_t slot_h = 0;
		uint32_t slot_alloc_w = 0;
		uint32_t slot_alloc_h = 0;
		bool is_srgb = false;
		bool need_swap_interval = false;
		EGLSyncKHR prod_sync = EGL_NO_SYNC_KHR;
		uint64_t pts_ns = 0;

		for (struct android_vsync_swap *s = p->swaps; s; s = s->next) {
			if (s->detaching || s->surface_lost || s->surface == EGL_NO_SURFACE)
				continue;
			if (s->pending_count <= 0 || s->last_presented_vsync_gen == gen)
				continue;

			const int head_idx = s->pending_queue[0];
			const struct vsync_slot *head_slot = &s->slots[head_idx];
			if (!pacer_decide(&s->pacer, head_slot->content_ts_ns, head_slot->content_interval_ns,
					  head_slot->submit_ts_ns, cb, s->pending_count, p->pacing_enabled,
					  p->presentation_time != NULL, &pts_ns)) {
				s->last_presented_vsync_gen = gen;
				p->stats.deferred++;
				continue;
			}

			target = s;
			target->last_presented_vsync_gen = gen;
			slot_idx = head_idx;
			for (int i = 1; i < s->pending_count; i++)
				s->pending_queue[i - 1] = s->pending_queue[i];
			s->pending_count--;
			s->presenting_slot = slot_idx;
			s->presenting = true;
			surf = s->surface;
			is_srgb = s->surface_is_srgb;
			need_swap_interval = !s->swap_interval_applied;
			tex = s->slots[slot_idx].tex;
			slot_w = s->slots[slot_idx].width;
			slot_h = s->slots[slot_idx].height;
			slot_alloc_w = s->slots[slot_idx].alloc_width;
			slot_alloc_h = s->slots[slot_idx].alloc_height;
			prod_sync = s->slots[slot_idx].produced_sync;
			s->slots[slot_idx].produced_sync = EGL_NO_SYNC_KHR;
			break;
		}
		if (!target)
			break;
		pthread_mutex_unlock(&p->mutex);

		bool ok = true;
		bool surface_lost = false;
		EGLSyncKHR cons_sync = EGL_NO_SYNC_KHR;
		const uint64_t t0 = os_gettime_ns();

		if (p->bound_surface != surf) {
			if (!eglMakeCurrent(p->display, surf, surf, p->context)) {
				p->bound_surface = EGL_NO_SURFACE;
				ok = false;
				surface_lost = true;
			} else {
				p->bound_surface = surf;
			}
		}

		if (ok) {
			if (need_swap_interval)
				eglSwapInterval(p->display, 0);

			if (!presenter_wait_sync(p, &prod_sync, 16000000ULL)) {
				ok = false;
				/* If prod_sync timed out, retain it as consumed_sync on this slot so
				 * the producer will not overwrite the texture before GPU work finishes. */
				cons_sync = prod_sync;
				prod_sync = EGL_NO_SYNC_KHR;
			}
		}

		if (ok) {
			EGLint sw = 0, sh = 0;
			if (!eglQuerySurface(p->display, surf, EGL_WIDTH, &sw) ||
			    !eglQuerySurface(p->display, surf, EGL_HEIGHT, &sh)) {
				ok = false;
				surface_lost = true;
			} else if (sw > 0 && sh > 0 && tex != 0) {
				glBindFramebuffer(GL_FRAMEBUFFER, 0);
				glViewport(0, 0, sw, sh);
				glDisable(GL_BLEND);
				glDisable(GL_DEPTH_TEST);
				glDisable(GL_STENCIL_TEST);
				glDisable(GL_SCISSOR_TEST);
				glDisable(GL_CULL_FACE);
				glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
				if (p->has_srgb_write_control) {
					if (is_srgb)
						glEnable(GL_FRAMEBUFFER_SRGB_EXT);
					else
						glDisable(GL_FRAMEBUFFER_SRGB_EXT);
				}
				glUseProgram(p->program);
				glBindVertexArray(p->vao);
				glActiveTexture(GL_TEXTURE0);
				glBindTexture(GL_TEXTURE_2D, tex);
				glBindSampler(0, p->sampler);
				glUniform1i(p->u_image, 0);
				const float uv_scale_x =
					(slot_alloc_w > 0 && slot_w > 0) ? (float)slot_w / (float)slot_alloc_w : 1.0f;
				const float uv_scale_y =
					(slot_alloc_h > 0 && slot_h > 0) ? (float)slot_h / (float)slot_alloc_h : 1.0f;
				const float uv_max_x = (slot_alloc_w > 0 && slot_w > 0)
							       ? (((float)slot_w - 0.5f) / (float)slot_alloc_w)
							       : 1.0f;
				const float uv_max_y = (slot_alloc_h > 0 && slot_h > 0)
							       ? (((float)slot_h - 0.5f) / (float)slot_alloc_h)
							       : 1.0f;
				if (p->u_uv_scale >= 0)
					glUniform2f(p->u_uv_scale, uv_scale_x, uv_scale_y);
				if (p->u_uv_max >= 0)
					glUniform2f(p->u_uv_max, uv_max_x > 0.0f ? uv_max_x : 0.0f,
						    uv_max_y > 0.0f ? uv_max_y : 0.0f);
				glDrawArrays(GL_TRIANGLES, 0, 3);
				glBindTexture(GL_TEXTURE_2D, 0);
				cons_sync = p->create_sync(p->display, EGL_SYNC_FENCE_KHR, NULL);
				if (cons_sync == EGL_NO_SYNC_KHR)
					glFinish();
				if (p->presentation_time && pts_ns > 0)
					p->presentation_time(p->display, surf, (EGLnsecsANDROID)pts_ns);
				if (!eglSwapBuffers(p->display, surf)) {
					ok = false;
					surface_lost = true;
				}
			}
		}

		if (prod_sync != EGL_NO_SYNC_KHR)
			p->destroy_sync(p->display, prod_sync);

		if (surface_lost) {
			presenter_release_surface_binding(p);
		}

		const uint64_t t1 = os_gettime_ns();
		const uint64_t swap_ns = (t1 > t0) ? (t1 - t0) : 0ULL;
		const uint32_t swap_us = (uint32_t)(swap_ns / 1000ULL);

		EGLSyncKHR old_cons_sync = EGL_NO_SYNC_KHR;
		pthread_mutex_lock(&p->mutex);
		if (need_swap_interval && ok)
			target->swap_interval_applied = true;
		if (surface_lost)
			target->surface_lost = true;
		old_cons_sync = target->slots[slot_idx].consumed_sync;
		target->slots[slot_idx].consumed_sync = cons_sync;
		target->presenting_slot = -1;
		target->presenting = false;
		if (target->detaching) {
			presenter_ack_detaching_locked(p);
		}

		if (ok) {
			if (p->swap_ema_ns == 0)
				p->swap_ema_ns = swap_ns;
			else
				p->swap_ema_ns = (p->swap_ema_ns * 7ULL + swap_ns) / 8ULL;

			if (p->stats.presents == 0) {
				p->stats.swap_us_min = swap_us;
				p->stats.swap_us_max = swap_us;
			} else {
				if (swap_us < p->stats.swap_us_min)
					p->stats.swap_us_min = swap_us;
				if (swap_us > p->stats.swap_us_max)
					p->stats.swap_us_max = swap_us;
			}
			p->stats.presents++;
			p->stats.swap_us_sum += swap_us;
		} else {
			p->stats.fails++;
		}
		if (old_cons_sync != EGL_NO_SYNC_KHR) {
			pthread_mutex_unlock(&p->mutex);
			p->destroy_sync(p->display, old_cons_sync);
			pthread_mutex_lock(&p->mutex);
		}
	}

	const uint64_t end_ns = os_gettime_ns();
	presenter_stats_maybe_flush(p, end_ns);

	/* If any swapchain still has pending or deferred frames (or a legacy period probe
	 * burst is active while at least one live swapchain exists), arm the next VSync
	 * back-to-back. Mark callbacks armed past 75% of the current VSync period as
	 * OVERRUN so slow swaps / GPU stalls cannot masquerade as a lower refresh rate. */
	bool has_live_swap = false;
	bool need_next = false;
	for (struct android_vsync_swap *s = p->swaps; s; s = s->next) {
		if (!s->detaching && !s->surface_lost && s->surface != EGL_NO_SURFACE) {
			has_live_swap = true;
			if (s->pending_count > 0) {
				need_next = true;
				break;
			}
		}
	}
	if (!need_next) {
		if (has_live_swap && android_vsync_period_needs_next_vsync(&p->period))
			need_next = true;
		else if (!has_live_swap)
			android_vsync_period_suspend_probe(&p->period);
	}
	if (need_next) {
		const uint64_t overrun_thresh = android_vsync_period_overrun_threshold(&p->period);
		const bool overrun = end_ns > cb->frame_time_ns && (end_ns - cb->frame_time_ns) >= overrun_thresh;
		presenter_arm_vsync_locked(p, overrun ? ANDROID_VSYNC_CB_OVERRUN : ANDROID_VSYNC_CB_CONSECUTIVE);
	}
	pthread_mutex_unlock(&p->mutex);
}

static uint64_t presenter_deadline_margin_locked(const struct android_vsync_presenter *p)
{
	uint64_t margin = (p->swap_ema_ns ? p->swap_ema_ns : UINT64_C(2500000)) + VSYNC_SWAP_MARGIN_EXTRA_NS;
	if (margin < VSYNC_MIN_DEADLINE_MARGIN_NS)
		margin = VSYNC_MIN_DEADLINE_MARGIN_NS;
	if (margin > VSYNC_MAX_DEADLINE_MARGIN_NS)
		margin = VSYNC_MAX_DEADLINE_MARGIN_NS;
	return margin;
}

static void on_vsync_data_cb(const AChoreographerFrameCallbackData *cb_data, void *user)
{
	struct android_vsync_presenter *p = (struct android_vsync_presenter *)user;
	const uint64_t now_ns = os_gettime_ns();
	const int64_t ft_raw = p->choreo_data_frame_time(cb_data);
	const uint64_t frame_time_ns = ft_raw > 0 ? (uint64_t)ft_raw : now_ns;
	const size_t len = p->choreo_data_timelines_len(cb_data);
	const size_t pref = p->choreo_data_pref_timeline(cb_data);

	uint64_t timeline_period_ns = 0;
	if (len >= 2) {
		const int64_t e0 = p->choreo_data_exp_present(cb_data, 0);
		const int64_t e1 = p->choreo_data_exp_present(cb_data, 1);
		if (e0 > 0 && e1 > e0)
			timeline_period_ns = (uint64_t)(e1 - e0);
	}

	pthread_mutex_lock(&p->mutex);
	const enum android_vsync_cb_kind cb_kind = p->vsync_armed_kind;
	p->vsync_armed_kind = ANDROID_VSYNC_CB_IDLE;
	const uint64_t margin = presenter_deadline_margin_locked(p);
	const uint64_t td =
		android_vsync_period_on_timeline(&p->period, frame_time_ns, timeline_period_ns, cb_kind, NULL);
	pthread_mutex_unlock(&p->mutex);

	size_t chosen = (len > 0 && pref < len) ? pref : 0;
	uint64_t safe_present_ns = 0;
	if (len > 0) {
		chosen = len - 1;
		const size_t start = (pref < len) ? pref : 0;
		for (size_t i = start; i < len; i++) {
			const int64_t ddl = p->choreo_data_deadline(cb_data, i);
			const int64_t exp = p->choreo_data_exp_present(cb_data, i);
			if (exp > 0 && ddl > 0 && (uint64_t)ddl >= now_ns + margin) {
				chosen = i;
				safe_present_ns = (uint64_t)exp;
				break;
			}
		}
		if (safe_present_ns == 0) {
			const int64_t exp = p->choreo_data_exp_present(cb_data, chosen);
			if (exp > 0)
				safe_present_ns = (uint64_t)exp;
		}
	}
	if (safe_present_ns == 0) {
		const uint64_t lead_vsyncs =
			(td >= UINT64_C(14000000)) ? 1ULL : ((UINT64_C(20000000) + td - 1ULL) / td);
		safe_present_ns = frame_time_ns + lead_vsyncs * td;
	}

	const struct vsync_callback_info info = {
		.frame_time_ns = frame_time_ns,
		.safe_present_ns = safe_present_ns,
		.vsync_period_ns = td,
		.timeline_idx = chosen,
		.timeline_len = len,
	};
	presenter_handle_vsync(p, &info);
}

static void handle_legacy_vsync(struct android_vsync_presenter *p, uint64_t frame_time_ns)
{
	bool period_changed = false;
	bool overrides_reported = false;
	pthread_mutex_lock(&p->mutex);
	const enum android_vsync_cb_kind cb_kind = p->vsync_armed_kind;
	p->vsync_armed_kind = ANDROID_VSYNC_CB_IDLE;
	const uint64_t td = android_vsync_period_on_legacy_cb(&p->period, frame_time_ns, cb_kind, &period_changed);
	overrides_reported = p->period.probed_overrides_reported;
	pthread_mutex_unlock(&p->mutex);

	if (period_changed) {
		blog(LOG_INFO, "Android VSync presenter: probed display refresh period updated to %lluus (%.2f Hz)%s",
		     (unsigned long long)(td / 1000ULL), 1000000000.0 / (double)td,
		     overrides_reported ? " [overriding stale refresh_cb]" : "");
	}

	const uint64_t lead_vsyncs = (td >= UINT64_C(14000000)) ? 1ULL : ((UINT64_C(20000000) + td - 1ULL) / td);
	const struct vsync_callback_info info = {
		.frame_time_ns = frame_time_ns,
		.safe_present_ns = frame_time_ns + lead_vsyncs * td,
		.vsync_period_ns = td,
		.timeline_idx = 0,
		.timeline_len = 0,
	};
	presenter_handle_vsync(p, &info);
}

static void on_vsync_cb64(int64_t frame_time_ns, void *data)
{
	const uint64_t ft = frame_time_ns > 0 ? (uint64_t)frame_time_ns : os_gettime_ns();
	handle_legacy_vsync((struct android_vsync_presenter *)data, ft);
}

static void on_vsync_cb32(long frame_time_ns, void *data)
{
	const uint64_t ft = frame_time_ns > 0 ? (uint64_t)frame_time_ns : os_gettime_ns();
	handle_legacy_vsync((struct android_vsync_presenter *)data, ft);
}

static void on_refresh_rate_cb(int64_t vsync_period_ns, void *data)
{
	struct android_vsync_presenter *p = (struct android_vsync_presenter *)data;
	if (!p || vsync_period_ns <= 0)
		return;
	const uint64_t td = (uint64_t)vsync_period_ns;
	if (!android_vsync_valid_period(td))
		return;
	pthread_mutex_lock(&p->mutex);
	const bool changed = android_vsync_period_on_refresh_rate(&p->period, td);
	pthread_mutex_unlock(&p->mutex);
	if (changed) {
		blog(LOG_INFO, "Android VSync presenter: display refresh period updated to %lluus (%.2f Hz)",
		     (unsigned long long)(td / 1000ULL), 1000000000.0 / (double)td);
	}
}

static void presenter_arm_vsync_locked(struct android_vsync_presenter *p, enum android_vsync_cb_kind kind)
{
	if (p->vsync_armed || p->stopping || !p->choreo)
		return;
	p->vsync_armed = true;
	p->vsync_armed_kind = kind;
	if (p->choreo_post_vsync_cb)
		p->choreo_post_vsync_cb(p->choreo, on_vsync_data_cb, p);
	else if (p->choreo_post_cb64)
		p->choreo_post_cb64(p->choreo, on_vsync_cb64, p);
	else if (p->choreo_post_cb)
		p->choreo_post_cb(p->choreo, on_vsync_cb32, p);
}

static int on_wake_fd(int fd, int events, void *data)
{
	UNUSED_PARAMETER(events);
	struct android_vsync_presenter *p = data;
	uint64_t v = 0;
	while (read(fd, &v, sizeof(v)) > 0) {
	}

	pthread_mutex_lock(&p->mutex);
	presenter_ack_detaching_locked(p);
	if (!p->stopping) {
		for (struct android_vsync_swap *s = p->swaps; s; s = s->next) {
			if (!s->detaching && !s->surface_lost && s->pending_count > 0) {
				presenter_arm_vsync_locked(p, ANDROID_VSYNC_CB_IDLE);
				break;
			}
		}
	}
	pthread_mutex_unlock(&p->mutex);
	return 1;
}

static void *presenter_thread_main(void *arg)
{
	struct android_vsync_presenter *p = arg;
	os_set_thread_name("obs: android vsync presenter");

	ALooper *looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
	p->choreo = p->choreo_get_instance ? p->choreo_get_instance() : NULL;

	static const EGLint ctx_attribs_31[] = {
		EGL_CONTEXT_CLIENT_VERSION, 3, EGL_CONTEXT_MINOR_VERSION_KHR, 1, EGL_NONE,
	};
	static const EGLint ctx_attribs_3x[] = {
		EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE,
	};
	static const EGLint pbuf_attribs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};

	bool ok = false;
	if (looper && p->choreo && p->wake_fd >= 0) {
		p->context = eglCreateContext(p->display, p->config, p->shared_context, ctx_attribs_31);
		if (p->context == EGL_NO_CONTEXT)
			p->context = eglCreateContext(p->display, p->config, p->shared_context, ctx_attribs_3x);
		if (p->context != EGL_NO_CONTEXT)
			p->pbuffer = eglCreatePbufferSurface(p->display, p->config, pbuf_attribs);
		if (p->context != EGL_NO_CONTEXT && p->pbuffer != EGL_NO_SURFACE &&
		    eglMakeCurrent(p->display, p->pbuffer, p->pbuffer, p->context)) {
			p->bound_surface = p->pbuffer;
			p->has_srgb_write_control = gl_android_has_gl_extension("GL_EXT_sRGB_write_control");
			p->program = create_blit_program();
			if (p->program) {
				p->u_image = glGetUniformLocation(p->program, "u_image");
				p->u_uv_scale = glGetUniformLocation(p->program, "u_uv_scale");
				p->u_uv_max = glGetUniformLocation(p->program, "u_uv_max");
				glGenVertexArrays(1, &p->vao);
				glGenSamplers(1, &p->sampler);
				glSamplerParameteri(p->sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
				glSamplerParameteri(p->sampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
				glSamplerParameteri(p->sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
				glSamplerParameteri(p->sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
				ok = (p->vao != 0 && p->sampler != 0);
			}
		}
	}

	if (ok) {
		if (ALooper_addFd(looper, p->wake_fd, ALOOPER_POLL_CALLBACK, ALOOPER_EVENT_INPUT, on_wake_fd, p) != 1) {
			blog(LOG_ERROR, "Android VSync presenter: ALooper_addFd failed; falling back to sync present");
			ok = false;
		}
	}

	pthread_mutex_lock(&p->mutex);
	p->active = ok;
	p->init_done = true;
	pthread_cond_broadcast(&p->cond);
	pthread_mutex_unlock(&p->mutex);

	if (ok) {
		if (p->choreo_reg_refresh_cb) {
			p->choreo_reg_refresh_cb(p->choreo, on_refresh_rate_cb, p);
			p->refresh_cb_registered = true;
		}
		blog(LOG_INFO,
		     "Android VSync presenter: enabled (AChoreographer %s, refresh_cb=%d, pts=%d, pacing=%d)",
		     p->choreo_post_vsync_cb ? "vsync-timeline" : (p->choreo_post_cb64 ? "64-bit" : "32-bit"),
		     p->refresh_cb_registered ? 1 : 0, p->presentation_time ? 1 : 0, p->pacing_enabled ? 1 : 0);
		for (;;) {
			ALooper_pollOnce(-1, NULL, NULL, NULL);
			pthread_mutex_lock(&p->mutex);
			presenter_ack_detaching_locked(p);
			const bool stop = p->stopping;
			pthread_mutex_unlock(&p->mutex);
			if (stop)
				break;
		}
		if (p->refresh_cb_registered && p->choreo_unreg_refresh_cb) {
			p->choreo_unreg_refresh_cb(p->choreo, on_refresh_rate_cb, p);
			p->refresh_cb_registered = false;
		}
		ALooper_removeFd(looper, p->wake_fd);
	} else {
		blog(LOG_WARNING, "Android VSync presenter: init failed (choreo=%p ctx=%p pbuf=%p prog=%u); falling back to sync present",
		     (void *)p->choreo, (void *)p->context, (void *)p->pbuffer, p->program);
	}

	if (p->context != EGL_NO_CONTEXT && p->pbuffer != EGL_NO_SURFACE &&
	    eglMakeCurrent(p->display, p->pbuffer, p->pbuffer, p->context)) {
		p->bound_surface = p->pbuffer;
		pthread_mutex_lock(&p->mutex);
		presenter_ack_detaching_locked(p);
		pthread_mutex_unlock(&p->mutex);
		if (p->sampler)
			glDeleteSamplers(1, &p->sampler);
		if (p->vao)
			glDeleteVertexArrays(1, &p->vao);
		if (p->program)
			glDeleteProgram(p->program);
		glFlush();
	}
	eglMakeCurrent(p->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	p->bound_surface = EGL_NO_SURFACE;

	/* Drain any remaining deferred_free swaps even if pbuffer makeCurrent failed,
	 * ensuring deferred EGLSurfaces and ANativeWindow references are released
	 * before tearing down EGL context/display. */
	struct android_vsync_swap *remaining_deferred = NULL;
	pthread_mutex_lock(&p->mutex);
	struct android_vsync_swap **pp = &p->swaps;
	while (*pp) {
		struct android_vsync_swap *s = *pp;
		if (s->deferred_free) {
			*pp = s->next;
			s->next = remaining_deferred;
			remaining_deferred = s;
			continue;
		}
		pp = &s->next;
	}
	pthread_mutex_unlock(&p->mutex);
	while (remaining_deferred) {
		struct android_vsync_swap *next = remaining_deferred->next;
		presenter_free_deferred_swap(p, remaining_deferred, false);
		remaining_deferred = next;
	}
	if (p->context != EGL_NO_CONTEXT) {
		eglDestroyContext(p->display, p->context);
		p->context = EGL_NO_CONTEXT;
	}
	if (p->pbuffer != EGL_NO_SURFACE) {
		eglDestroySurface(p->display, p->pbuffer);
		p->pbuffer = EGL_NO_SURFACE;
	}
	eglReleaseThread();

	pthread_mutex_lock(&p->mutex);
	p->thread_exited = true;
	pthread_cond_broadcast(&p->cond);
	pthread_mutex_unlock(&p->mutex);
	return NULL;
}

struct android_vsync_presenter *android_vsync_presenter_create(EGLDisplay display, EGLConfig config,
							       EGLContext shared_context)
{
	if (!vsync_presenter_property_enabled()) {
		blog(LOG_INFO, "Android VSync presenter: disabled via debug.obs.display.vsync_presenter=0");
		return NULL;
	}
	if (display == EGL_NO_DISPLAY || shared_context == EGL_NO_CONTEXT)
		return NULL;

	const char *egl_exts = eglQueryString(display, EGL_EXTENSIONS);
	if (!gl_android_has_egl_extension(egl_exts, "EGL_KHR_fence_sync") ||
	    !gl_android_has_egl_extension(egl_exts, "EGL_KHR_wait_sync")) {
		blog(LOG_INFO, "Android VSync presenter: EGL_KHR_fence_sync/wait_sync unavailable; using sync present");
		return NULL;
	}

	PFNEGLCREATESYNCKHRPROC create_sync = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
	PFNEGLDESTROYSYNCKHRPROC destroy_sync = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
	PFNEGLWAITSYNCKHRPROC wait_sync = (PFNEGLWAITSYNCKHRPROC)eglGetProcAddress("eglWaitSyncKHR");
	PFNEGLCLIENTWAITSYNCKHRPROC client_wait_sync =
		(PFNEGLCLIENTWAITSYNCKHRPROC)eglGetProcAddress("eglClientWaitSyncKHR");
	PFNEGLPRESENTATIONTIMEANDROIDPROC presentation_time = NULL;
	if (gl_android_has_egl_extension(egl_exts, "EGL_ANDROID_presentation_time"))
		presentation_time =
			(PFNEGLPRESENTATIONTIMEANDROIDPROC)eglGetProcAddress("eglPresentationTimeANDROID");
	pfn_choreo_get_instance_t choreo_get =
		(pfn_choreo_get_instance_t)dlsym(RTLD_DEFAULT, "AChoreographer_getInstance");
	pfn_choreo_post_cb64_t choreo_post64 =
		(pfn_choreo_post_cb64_t)dlsym(RTLD_DEFAULT, "AChoreographer_postFrameCallback64");
	pfn_choreo_post_cb_t choreo_post32 =
		(pfn_choreo_post_cb_t)dlsym(RTLD_DEFAULT, "AChoreographer_postFrameCallback");
	pfn_choreo_post_vsync_cb_t choreo_post_vsync =
		(pfn_choreo_post_vsync_cb_t)dlsym(RTLD_DEFAULT, "AChoreographer_postVsyncCallback");
	pfn_choreo_reg_refresh_cb_t choreo_reg_refresh =
		(pfn_choreo_reg_refresh_cb_t)dlsym(RTLD_DEFAULT, "AChoreographer_registerRefreshRateCallback");
	pfn_choreo_unreg_refresh_cb_t choreo_unreg_refresh =
		(pfn_choreo_unreg_refresh_cb_t)dlsym(RTLD_DEFAULT, "AChoreographer_unregisterRefreshRateCallback");
	pfn_choreo_data_frame_time_t choreo_data_ft = (pfn_choreo_data_frame_time_t)dlsym(
		RTLD_DEFAULT, "AChoreographerFrameCallbackData_getFrameTimeNanos");
	pfn_choreo_data_timelines_len_t choreo_data_len = (pfn_choreo_data_timelines_len_t)dlsym(
		RTLD_DEFAULT, "AChoreographerFrameCallbackData_getFrameTimelinesLength");
	pfn_choreo_data_pref_timeline_t choreo_data_pref = (pfn_choreo_data_pref_timeline_t)dlsym(
		RTLD_DEFAULT, "AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex");
	pfn_choreo_data_exp_present_t choreo_data_exp = (pfn_choreo_data_exp_present_t)dlsym(
		RTLD_DEFAULT, "AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos");
	pfn_choreo_data_deadline_t choreo_data_ddl = (pfn_choreo_data_deadline_t)dlsym(
		RTLD_DEFAULT, "AChoreographerFrameCallbackData_getFrameTimelineDeadlineNanos");

	const bool has_vsync_timeline =
		choreo_post_vsync && choreo_data_ft && choreo_data_len && choreo_data_pref && choreo_data_exp &&
		choreo_data_ddl;

	if (!create_sync || !destroy_sync || !wait_sync || !choreo_get ||
	    (!has_vsync_timeline && !choreo_post64 && !choreo_post32)) {
		blog(LOG_INFO, "Android VSync presenter: required EGL/AChoreographer symbols missing; using sync present");
		return NULL;
	}

	struct android_vsync_presenter *p = bzalloc(sizeof(*p));
	p->display = display;
	p->config = config;
	p->shared_context = shared_context;
	p->create_sync = create_sync;
	p->destroy_sync = destroy_sync;
	p->wait_sync = wait_sync;
	p->client_wait_sync = client_wait_sync;
	p->presentation_time = presentation_time;
	p->choreo_get_instance = choreo_get;
	p->choreo_post_cb64 = choreo_post64;
	p->choreo_post_cb = choreo_post32;
	if (has_vsync_timeline) {
		p->choreo_post_vsync_cb = choreo_post_vsync;
		p->choreo_data_frame_time = choreo_data_ft;
		p->choreo_data_timelines_len = choreo_data_len;
		p->choreo_data_pref_timeline = choreo_data_pref;
		p->choreo_data_exp_present = choreo_data_exp;
		p->choreo_data_deadline = choreo_data_ddl;
	}
	if (choreo_reg_refresh && choreo_unreg_refresh) {
		p->choreo_reg_refresh_cb = choreo_reg_refresh;
		p->choreo_unreg_refresh_cb = choreo_unreg_refresh;
	}
	p->pacing_enabled = vsync_pacing_property_enabled();
	p->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	pthread_mutex_init(&p->mutex, NULL);
	pthread_condattr_t cond_attr;
	pthread_condattr_init(&cond_attr);
	pthread_condattr_setclock(&cond_attr, CLOCK_MONOTONIC);
	pthread_cond_init(&p->cond, &cond_attr);
	pthread_condattr_destroy(&cond_attr);

	if (p->wake_fd < 0 || pthread_create(&p->thread, NULL, presenter_thread_main, p) != 0) {
		android_vsync_presenter_destroy(p);
		return NULL;
	}
	p->thread_started = true;

	pthread_mutex_lock(&p->mutex);
	while (!p->init_done)
		pthread_cond_wait(&p->cond, &p->mutex);
	const bool ok = p->active;
	pthread_mutex_unlock(&p->mutex);

	if (!ok) {
		android_vsync_presenter_destroy(p);
		return NULL;
	}
	return p;
}

bool android_vsync_presenter_destroy(struct android_vsync_presenter *p)
{
	if (!p)
		return true;
	if (p->thread_started) {
		bool exited = false;
		pthread_mutex_lock(&p->mutex);
		p->stopping = true;
		wake_presenter(p);
		struct timespec deadline;
		clock_gettime(CLOCK_MONOTONIC, &deadline);
		deadline.tv_nsec += (long)VSYNC_SHUTDOWN_TIMEOUT_NS;
		if (deadline.tv_nsec >= 1000000000L) {
			deadline.tv_sec += deadline.tv_nsec / 1000000000L;
			deadline.tv_nsec %= 1000000000L;
		}
		while (!p->thread_exited) {
			if (pthread_cond_timedwait(&p->cond, &p->mutex, &deadline) == ETIMEDOUT)
				break;
		}
		exited = p->thread_exited;
		pthread_mutex_unlock(&p->mutex);
		p->thread_started = false;
		if (!exited) {
			/* Presenter thread is wedged (e.g. blocked in eglSwapBuffers). Detach and
			 * intentionally leak p rather than deadlocking graphics shutdown or UAF.
			 * Caller must also keep EGLDisplay and libobs-opengl pinned. */
			blog(LOG_ERROR,
			     "Android VSync presenter: shutdown timed out after %llums; detaching presenter thread",
			     (unsigned long long)(VSYNC_SHUTDOWN_TIMEOUT_NS / UINT64_C(1000000)));
			pthread_detach(p->thread);
			return false;
		}
		pthread_join(p->thread, NULL);
	}
	if (p->wake_fd >= 0) {
		close(p->wake_fd);
		p->wake_fd = -1;
	}
	pthread_cond_destroy(&p->cond);
	pthread_mutex_destroy(&p->mutex);
	bfree(p);
	return true;
}

bool android_vsync_presenter_is_active(const struct android_vsync_presenter *p)
{
	return p && p->active;
}

void android_vsync_presenter_request_reprobe(struct android_vsync_presenter *p)
{
	if (!p || !p->active)
		return;
	pthread_mutex_lock(&p->mutex);
	android_vsync_period_request_reprobe(&p->period);
	pthread_mutex_unlock(&p->mutex);
}

static void destroy_slot_gl(struct vsync_slot *slot)
{
	if (slot->fbo) {
		glDeleteFramebuffers(1, &slot->fbo);
		slot->fbo = 0;
	}
	if (slot->ds_rbo) {
		glDeleteRenderbuffers(1, &slot->ds_rbo);
		slot->ds_rbo = 0;
	}
	if (slot->tex) {
		glDeleteTextures(1, &slot->tex);
		slot->tex = 0;
	}
	slot->width = 0;
	slot->height = 0;
	slot->alloc_width = 0;
	slot->alloc_height = 0;
	slot->oversize_frames = 0;
}

static uint32_t align_resize_bucket(uint32_t dim)
{
	/* Align growing resize allocations to 256px buckets to avoid rebuilding
	 * FBOs/textures on every 1px drag step while capping transient slack. */
	const uint32_t kStep = 256;
	return (dim + kStep - 1u) & ~(kStep - 1u);
}

static bool ensure_slot_gl(struct vsync_slot *slot, uint32_t width, uint32_t height, bool is_srgb)
{
	if (width == 0)
		width = 1;
	if (height == 0)
		height = 1;

	const uint32_t kCompactSlack = 256;
	const uint32_t kCompactFrames = 60;

	if (slot->fbo && slot->tex && slot->is_srgb == is_srgb && width <= slot->alloc_width &&
	    height <= slot->alloc_height) {
		slot->width = width;
		slot->height = height;
		const bool oversized = (slot->alloc_width > width + kCompactSlack) ||
				       (slot->alloc_height > height + kCompactSlack);
		if (!oversized) {
			slot->oversize_frames = 0;
			return true;
		}
		if (++slot->oversize_frames < kCompactFrames)
			return true;
		/* Steady-state shrink after interactive resize settles: compact back to exact size. */
	}

	const bool is_growth_resize =
		(slot->alloc_width > 0 && slot->alloc_height > 0 && slot->is_srgb == is_srgb &&
		 (width > slot->alloc_width || height > slot->alloc_height));
	const uint32_t alloc_w = is_growth_resize ? align_resize_bucket(width) : width;
	const uint32_t alloc_h = is_growth_resize ? align_resize_bucket(height) : height;

	destroy_slot_gl(slot);

	GLint prev_tex = 0, prev_fbo = 0, prev_rbo = 0;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
	glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prev_fbo);
	glGetIntegerv(GL_RENDERBUFFER_BINDING, &prev_rbo);

	glGenTextures(1, &slot->tex);
	glBindTexture(GL_TEXTURE_2D, slot->tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexStorage2D(GL_TEXTURE_2D, 1, is_srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8, (GLsizei)alloc_w, (GLsizei)alloc_h);

	glGenRenderbuffers(1, &slot->ds_rbo);
	glBindRenderbuffer(GL_RENDERBUFFER, slot->ds_rbo);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, (GLsizei)alloc_w, (GLsizei)alloc_h);

	glGenFramebuffers(1, &slot->fbo);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, slot->fbo);
	glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, slot->tex, 0);
	glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, slot->ds_rbo);
	const GLenum status = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);

	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)prev_fbo);
	glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)prev_rbo);
	glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);

	if (status != GL_FRAMEBUFFER_COMPLETE) {
		blog(LOG_ERROR, "Android VSync presenter: offscreen FBO incomplete (0x%x, %ux%u)",
		     (unsigned int)status, alloc_w, alloc_h);
		destroy_slot_gl(slot);
		return false;
	}

	slot->width = width;
	slot->height = height;
	slot->alloc_width = alloc_w;
	slot->alloc_height = alloc_h;
	slot->oversize_frames = 0;
	slot->is_srgb = is_srgb;
	return true;
}

struct android_vsync_swap *android_vsync_swap_create(struct android_vsync_presenter *p, EGLSurface surface,
						     bool surface_is_srgb, uint32_t width, uint32_t height)
{
	if (!p || !p->active || surface == EGL_NO_SURFACE)
		return NULL;

	struct android_vsync_swap *s = bzalloc(sizeof(*s));
	s->presenter = p;
	s->surface = surface;
	s->surface_is_srgb = surface_is_srgb;
	s->write_slot = 0;
	s->pending_count = 0;
	s->presenting_slot = -1;

	if (!ensure_slot_gl(&s->slots[0], width, height, surface_is_srgb)) {
		bfree(s);
		return NULL;
	}

	pthread_mutex_lock(&p->mutex);
	s->next = p->swaps;
	p->swaps = s;
	android_vsync_period_request_reprobe(&p->period);
	pthread_mutex_unlock(&p->mutex);
	return s;
}

bool android_vsync_swap_destroy(struct android_vsync_swap *s, ANativeWindow *window)
{
	if (!s)
		return true;
	struct android_vsync_presenter *p = s->presenter;

	bool detached = true;
	pthread_mutex_lock(&p->mutex);
	s->detaching = true;
	s->pending_count = 0;
	if (p->thread_started && !p->thread_exited) {
		wake_presenter(p);
		struct timespec deadline;
		clock_gettime(CLOCK_MONOTONIC, &deadline);
		deadline.tv_nsec += (long)VSYNC_DETACH_TIMEOUT_NS;
		if (deadline.tv_nsec >= 1000000000L) {
			deadline.tv_sec += deadline.tv_nsec / 1000000000L;
			deadline.tv_nsec %= 1000000000L;
		}
		while ((s->presenting || !s->detached_ack) && !p->thread_exited) {
			if (pthread_cond_timedwait(&p->cond, &p->mutex, &deadline) == ETIMEDOUT)
				break;
		}
		detached = (!s->presenting && s->detached_ack) || p->thread_exited;
	}

	if (!detached) {
		/* Presenter is still blocked (e.g. eglSwapBuffers stall). Delete per-context
		 * FBOs now on the graphics thread (presenter never touches FBOs) and transfer
		 * ownership of shared GL objects, the EGLSurface, an acquired ANativeWindow
		 * reference, and this struct to the presenter thread so it cleans them up
		 * only after presenting finishes and unbinds the surface. */
		blog(LOG_WARNING,
		     "Android VSync presenter: swap detach timed out after %llums; deferring surface and resource cleanup",
		     (unsigned long long)(VSYNC_DETACH_TIMEOUT_NS / UINT64_C(1000000)));
		for (int i = 0; i < VSYNC_SLOT_COUNT; i++) {
			if (s->slots[i].fbo) {
				glDeleteFramebuffers(1, &s->slots[i].fbo);
				s->slots[i].fbo = 0;
			}
		}
		if (window) {
			ANativeWindow_acquire(window);
			s->deferred_window = window;
		}
		s->deferred_destroy_surface = true;
		s->deferred_free = true;
		pthread_mutex_unlock(&p->mutex);
		return false;
	}

	struct android_vsync_swap **pp = &p->swaps;
	while (*pp) {
		if (*pp == s) {
			*pp = s->next;
			break;
		}
		pp = &(*pp)->next;
	}
	pthread_mutex_unlock(&p->mutex);

	for (int i = 0; i < VSYNC_SLOT_COUNT; i++) {
		if (s->slots[i].produced_sync != EGL_NO_SYNC_KHR) {
			p->destroy_sync(p->display, s->slots[i].produced_sync);
			s->slots[i].produced_sync = EGL_NO_SYNC_KHR;
		}
		if (s->slots[i].consumed_sync != EGL_NO_SYNC_KHR) {
			p->destroy_sync(p->display, s->slots[i].consumed_sync);
			s->slots[i].consumed_sync = EGL_NO_SYNC_KHR;
		}
		destroy_slot_gl(&s->slots[i]);
	}
	bfree(s);
	return true;
}

GLuint android_vsync_swap_prepare_fbo(struct android_vsync_swap *s, uint32_t width, uint32_t height)
{
	if (!s)
		return 0;
	struct android_vsync_presenter *p = s->presenter;

	int chosen = -1;
	int candidates[VSYNC_SLOT_COUNT];
	EGLSyncKHR cand_syncs[VSYNC_SLOT_COUNT];
	int cand_count = 0;

	pthread_mutex_lock(&p->mutex);
	const int start = (s->write_slot >= 0 && s->write_slot < VSYNC_SLOT_COUNT) ? s->write_slot : 0;
	for (int i = 0; i < VSYNC_SLOT_COUNT; i++) {
		const int idx = (start + i) % VSYNC_SLOT_COUNT;
		if (idx != s->presenting_slot && !swap_slot_in_pending_locked(s, idx)) {
			candidates[cand_count] = idx;
			cand_syncs[cand_count] = s->slots[idx].consumed_sync;
			s->slots[idx].consumed_sync = EGL_NO_SYNC_KHR;
			cand_count++;
		}
	}
	pthread_mutex_unlock(&p->mutex);

	for (int i = 0; i < cand_count; i++) {
		/* Non-blocking CPU fallback (0ns) on the graphics thread: if GPU wait_sync
		 * fails and the fence has not signaled yet, retain it and try another slot. */
		if (presenter_wait_sync(p, &cand_syncs[i], 0)) {
			chosen = candidates[i];
			break;
		}
	}

	/* Restore any unconsumed or timed-out fences back onto their slots so the
	 * barrier is never lost on subsequent frames. */
	bool any_restore = false;
	for (int j = 0; j < cand_count; j++) {
		if (cand_syncs[j] != EGL_NO_SYNC_KHR) {
			any_restore = true;
			break;
		}
	}
	if (any_restore) {
		pthread_mutex_lock(&p->mutex);
		for (int j = 0; j < cand_count; j++) {
			if (cand_syncs[j] != EGL_NO_SYNC_KHR) {
				const int ridx = candidates[j];
				if (s->slots[ridx].consumed_sync == EGL_NO_SYNC_KHR)
					s->slots[ridx].consumed_sync = cand_syncs[j];
				else
					p->destroy_sync(p->display, cand_syncs[j]);
			}
		}
		pthread_mutex_unlock(&p->mutex);
	}

	if (chosen < 0) {
		pthread_mutex_lock(&p->mutex);
		s->write_slot = -1;
		pthread_mutex_unlock(&p->mutex);
		return 0;
	}

	pthread_mutex_lock(&p->mutex);
	s->write_slot = chosen;
	pthread_mutex_unlock(&p->mutex);

	if (!ensure_slot_gl(&s->slots[chosen], width, height, s->surface_is_srgb)) {
		pthread_mutex_lock(&p->mutex);
		s->write_slot = -1;
		pthread_mutex_unlock(&p->mutex);
		return 0;
	}
	return s->slots[chosen].fbo;
}

GLuint android_vsync_swap_current_fbo(const struct android_vsync_swap *s)
{
	if (!s || s->write_slot < 0 || s->write_slot >= VSYNC_SLOT_COUNT)
		return 0;
	return s->slots[s->write_slot].fbo;
}

bool android_vsync_swap_current_size(const struct android_vsync_swap *s, uint32_t *width, uint32_t *height)
{
	if (!s || s->write_slot < 0 || s->write_slot >= VSYNC_SLOT_COUNT)
		return false;
	const struct vsync_slot *slot = &s->slots[s->write_slot];
	if (!slot->width || !slot->height)
		return false;
	if (width)
		*width = slot->width;
	if (height)
		*height = slot->height;
	return true;
}

enum android_vsync_submit_result android_vsync_swap_submit(struct android_vsync_swap *s, uint64_t content_ts_ns,
							   uint64_t content_interval_ns)
{
	if (!s)
		return ANDROID_VSYNC_SUBMIT_SKIPPED;
	struct android_vsync_presenter *p = s->presenter;
	if (android_vsync_swap_surface_lost(s))
		return ANDROID_VSYNC_SUBMIT_SURFACE_LOST;
	const int slot_idx = s->write_slot;
	if (slot_idx < 0 || slot_idx >= VSYNC_SLOT_COUNT || !s->slots[slot_idx].tex)
		return ANDROID_VSYNC_SUBMIT_SKIPPED;

	EGLSyncKHR sync = p->create_sync(p->display, EGL_SYNC_FENCE_KHR, NULL);
	if (sync != EGL_NO_SYNC_KHR)
		glFlush();
	else
		glFinish();

	const uint64_t submit_ts_ns = os_gettime_ns();
	bool lost = false;
	bool need_wake = false;
	EGLSyncKHR stale_syncs[VSYNC_PENDING_CAP + 1];
	int stale_count = 0;

	pthread_mutex_lock(&p->mutex);
	lost = s->surface_lost;
	if (!lost) {
		const uint64_t td = presenter_effective_vsync_period_locked(p);
		const bool content_faster_than_display =
			content_interval_ns > 0 && android_vsync_valid_period(td) &&
			content_interval_ns < (td * 19ULL) / 20ULL;
		const int max_q = (p->pacing_enabled && !content_faster_than_display) ? VSYNC_PENDING_CAP : 1;

		int existing_pos = -1;
		for (int i = 0; i < s->pending_count; i++) {
			if (s->pending_queue[i] == slot_idx) {
				existing_pos = i;
				break;
			}
		}

		if (existing_pos >= 0) {
			if (s->slots[slot_idx].produced_sync != EGL_NO_SYNC_KHR)
				stale_syncs[stale_count++] = s->slots[slot_idx].produced_sync;
			s->slots[slot_idx].produced_sync = sync;
			sync = EGL_NO_SYNC_KHR;
			s->slots[slot_idx].content_ts_ns = content_ts_ns;
			s->slots[slot_idx].content_interval_ns = content_interval_ns;
			s->slots[slot_idx].submit_ts_ns = submit_ts_ns;
		} else {
			while (s->pending_count >= max_q) {
				const int dropped_slot = s->pending_queue[0];
				if (s->slots[dropped_slot].produced_sync != EGL_NO_SYNC_KHR) {
					stale_syncs[stale_count++] = s->slots[dropped_slot].produced_sync;
					s->slots[dropped_slot].produced_sync = EGL_NO_SYNC_KHR;
				}
				for (int i = 1; i < s->pending_count; i++)
					s->pending_queue[i - 1] = s->pending_queue[i];
				s->pending_count--;
				p->stats.superseded++;
			}
			if (s->slots[slot_idx].produced_sync != EGL_NO_SYNC_KHR)
				stale_syncs[stale_count++] = s->slots[slot_idx].produced_sync;
			s->slots[slot_idx].produced_sync = sync;
			sync = EGL_NO_SYNC_KHR;
			s->slots[slot_idx].content_ts_ns = content_ts_ns;
			s->slots[slot_idx].content_interval_ns = content_interval_ns;
			s->slots[slot_idx].submit_ts_ns = submit_ts_ns;
			s->pending_queue[s->pending_count++] = slot_idx;
		}
		need_wake = !p->vsync_armed;
	}
	pthread_mutex_unlock(&p->mutex);

	for (int i = 0; i < stale_count; i++)
		p->destroy_sync(p->display, stale_syncs[i]);
	if (sync != EGL_NO_SYNC_KHR)
		p->destroy_sync(p->display, sync);
	if (need_wake)
		wake_presenter(p);

	return lost ? ANDROID_VSYNC_SUBMIT_SURFACE_LOST : ANDROID_VSYNC_SUBMIT_OK;
}

bool android_vsync_swap_surface_lost(struct android_vsync_swap *s)
{
	if (!s)
		return false;
	struct android_vsync_presenter *p = s->presenter;
	pthread_mutex_lock(&p->mutex);
	const bool lost = s->surface_lost;
	pthread_mutex_unlock(&p->mutex);
	return lost;
}
