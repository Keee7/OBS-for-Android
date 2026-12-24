/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "android-vsync-presenter.h"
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

#define VSYNC_SLOT_COUNT 3
#define VSYNC_STATS_WINDOW_NS UINT64_C(5000000000)
#define VSYNC_DETACH_TIMEOUT_NS UINT64_C(500000000)
#define VSYNC_SHUTDOWN_TIMEOUT_NS UINT64_C(1000000000)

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
typedef void (*AChoreographer_frameCallback)(long frameTimeNanos, void *data);
typedef void (*AChoreographer_frameCallback64)(int64_t frameTimeNanos, void *data);
typedef AChoreographer *(*pfn_choreo_get_instance_t)(void);
typedef void (*pfn_choreo_post_cb_t)(AChoreographer *, AChoreographer_frameCallback, void *);
typedef void (*pfn_choreo_post_cb64_t)(AChoreographer *, AChoreographer_frameCallback64, void *);

struct vsync_slot {
	GLuint tex;
	GLuint fbo;
	GLuint ds_rbo;
	uint32_t width;
	uint32_t height;
	bool is_srgb;
	EGLSyncKHR produced_sync;
	EGLSyncKHR consumed_sync;
};

struct android_vsync_swap {
	struct android_vsync_presenter *presenter;
	struct android_vsync_swap *next;

	EGLSurface surface;
	bool surface_is_srgb;
	bool swap_interval_applied;
	bool surface_lost;
	bool detaching;
	bool detached_ack;
	bool deferred_free;
	bool presenting;
	uint64_t last_presented_vsync_gen;

	struct vsync_slot slots[VSYNC_SLOT_COUNT];
	int write_slot;
	int pending_slot;
	int presenting_slot;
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

	pfn_choreo_get_instance_t choreo_get_instance;
	pfn_choreo_post_cb_t choreo_post_cb;
	pfn_choreo_post_cb64_t choreo_post_cb64;
	AChoreographer *choreo;

	GLuint program;
	GLuint vao;
	GLuint sampler;
	GLint u_image;
	bool has_srgb_write_control;

	int wake_fd;
	pthread_t thread;
	bool thread_started;
	bool init_done;
	bool active;
	bool stopping;
	bool thread_exited;
	bool vsync_armed;
	uint64_t vsync_gen;

	pthread_mutex_t mutex;
	pthread_cond_t cond;
	struct android_vsync_swap *swaps;

	struct {
		uint64_t win_start_ns;
		uint64_t vsyncs;
		uint64_t presents;
		uint64_t superseded;
		uint64_t fails;
		uint64_t swap_us_sum;
		uint32_t swap_us_min;
		uint32_t swap_us_max;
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
	"in vec2 v_uv;\n"
	"out vec4 frag_color;\n"
	"void main() {\n"
	"    frag_color = texture(u_image, v_uv);\n"
	"}\n";

static bool vsync_presenter_property_enabled(void)
{
	char val[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.obs.display.vsync_presenter", val) > 0 && val[0] == '0' && val[1] == '\0')
		return false;
	return true;
}

static bool display_stats_enabled(void)
{
	char val[PROP_VALUE_MAX] = {0};
	return __system_property_get("debug.obs.display_stats", val) > 0 && strcmp(val, "1") == 0;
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

static void presenter_free_deferred_swap(struct android_vsync_presenter *p, struct android_vsync_swap *s)
{
	/* Called on presenter thread (shared EGLContext) after s->presenting is false.
	 * Per-context FBOs were already deleted on the graphics thread during timeout. */
	for (int i = 0; i < VSYNC_SLOT_COUNT; i++) {
		if (s->slots[i].produced_sync != EGL_NO_SYNC_KHR) {
			p->destroy_sync(p->display, s->slots[i].produced_sync);
			s->slots[i].produced_sync = EGL_NO_SYNC_KHR;
		}
		if (s->slots[i].consumed_sync != EGL_NO_SYNC_KHR) {
			p->destroy_sync(p->display, s->slots[i].consumed_sync);
			s->slots[i].consumed_sync = EGL_NO_SYNC_KHR;
		}
		if (s->slots[i].ds_rbo) {
			glDeleteRenderbuffers(1, &s->slots[i].ds_rbo);
			s->slots[i].ds_rbo = 0;
		}
		if (s->slots[i].tex) {
			glDeleteTextures(1, &s->slots[i].tex);
			s->slots[i].tex = 0;
		}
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
	     "Android VSync presenter stats (win=%llums): vsyncs=%llu presents=%llu superseded=%llu fail=%llu "
	     "swap_us[min=%u avg=%u max=%u]",
	     (unsigned long long)elapsed_ms, (unsigned long long)p->stats.vsyncs,
	     (unsigned long long)p->stats.presents, (unsigned long long)p->stats.superseded,
	     (unsigned long long)p->stats.fails, p->stats.swap_us_min, avg_us, p->stats.swap_us_max);
	p->stats.win_start_ns = now_ns;
	p->stats.vsyncs = 0;
	p->stats.presents = 0;
	p->stats.superseded = 0;
	p->stats.fails = 0;
	p->stats.swap_us_sum = 0;
	p->stats.swap_us_min = 0;
	p->stats.swap_us_max = 0;
}

static void presenter_release_surface_binding(struct android_vsync_presenter *p)
{
	if (p->bound_surface != p->pbuffer) {
		eglMakeCurrent(p->display, p->pbuffer, p->pbuffer, p->context);
		p->bound_surface = p->pbuffer;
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
			presenter_free_deferred_swap(p, deferred_list);
			deferred_list = next;
		}
		pthread_mutex_lock(&p->mutex);
	}
}

static void presenter_arm_vsync_locked(struct android_vsync_presenter *p);

static void presenter_handle_vsync(struct android_vsync_presenter *p)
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

	/* Present at most one snapshot per swapchain per VSync callback; newly arriving
	 * frames are deferred to the next VSync so no single window can starve others. */
	for (;;) {
		struct android_vsync_swap *target = NULL;
		int slot_idx = -1;
		EGLSurface surf = EGL_NO_SURFACE;
		GLuint tex = 0;
		bool is_srgb = false;
		bool need_swap_interval = false;
		EGLSyncKHR prod_sync = EGL_NO_SYNC_KHR;

		for (struct android_vsync_swap *s = p->swaps; s; s = s->next) {
			if (s->detaching || s->surface_lost || s->surface == EGL_NO_SURFACE)
				continue;
			if (s->pending_slot < 0 || s->last_presented_vsync_gen == gen)
				continue;
			target = s;
			target->last_presented_vsync_gen = gen;
			slot_idx = s->pending_slot;
			s->pending_slot = -1;
			s->presenting_slot = slot_idx;
			s->presenting = true;
			surf = s->surface;
			is_srgb = s->surface_is_srgb;
			need_swap_interval = !s->swap_interval_applied;
			tex = s->slots[slot_idx].tex;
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
			eglQuerySurface(p->display, surf, EGL_WIDTH, &sw);
			eglQuerySurface(p->display, surf, EGL_HEIGHT, &sh);
			if (sw > 0 && sh > 0 && tex != 0) {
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
				glDrawArrays(GL_TRIANGLES, 0, 3);
				glBindTexture(GL_TEXTURE_2D, 0);
				cons_sync = p->create_sync(p->display, EGL_SYNC_FENCE_KHR, NULL);
				if (cons_sync == EGL_NO_SYNC_KHR)
					glFinish();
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
		const uint32_t swap_us = (uint32_t)((t1 > t0 ? (t1 - t0) : 0) / 1000ULL);

		pthread_mutex_lock(&p->mutex);
		if (need_swap_interval && ok)
			target->swap_interval_applied = true;
		if (surface_lost)
			target->surface_lost = true;
		if (target->slots[slot_idx].consumed_sync != EGL_NO_SYNC_KHR)
			p->destroy_sync(p->display, target->slots[slot_idx].consumed_sync);
		target->slots[slot_idx].consumed_sync = cons_sync;
		target->presenting_slot = -1;
		target->presenting = false;
		if (target->detaching) {
			presenter_ack_detaching_locked(p);
		}

		if (ok) {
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
	}

	presenter_stats_maybe_flush(p, os_gettime_ns());

	/* If new frames arrived while we were presenting, arm the next VSync immediately. */
	for (struct android_vsync_swap *s = p->swaps; s; s = s->next) {
		if (!s->detaching && !s->surface_lost && s->pending_slot >= 0) {
			presenter_arm_vsync_locked(p);
			break;
		}
	}
	pthread_mutex_unlock(&p->mutex);
}

static void on_vsync_cb64(int64_t frame_time_ns, void *data)
{
	UNUSED_PARAMETER(frame_time_ns);
	presenter_handle_vsync((struct android_vsync_presenter *)data);
}

static void on_vsync_cb32(long frame_time_ns, void *data)
{
	UNUSED_PARAMETER(frame_time_ns);
	presenter_handle_vsync((struct android_vsync_presenter *)data);
}

static void presenter_arm_vsync_locked(struct android_vsync_presenter *p)
{
	if (p->vsync_armed || p->stopping || !p->choreo)
		return;
	p->vsync_armed = true;
	if (p->choreo_post_cb64)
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
			if (!s->detaching && !s->surface_lost && s->pending_slot >= 0) {
				presenter_arm_vsync_locked(p);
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
		blog(LOG_INFO, "Android VSync presenter: enabled (AChoreographer %s + shared EGLContext)",
		     p->choreo_post_cb64 ? "64-bit" : "32-bit");
		for (;;) {
			ALooper_pollOnce(-1, NULL, NULL, NULL);
			pthread_mutex_lock(&p->mutex);
			presenter_ack_detaching_locked(p);
			const bool stop = p->stopping;
			pthread_mutex_unlock(&p->mutex);
			if (stop)
				break;
		}
		ALooper_removeFd(looper, p->wake_fd);
	} else {
		blog(LOG_WARNING, "Android VSync presenter: init failed (choreo=%p ctx=%p pbuf=%p prog=%u); falling back to sync present",
		     (void *)p->choreo, (void *)p->context, (void *)p->pbuffer, p->program);
	}

	if (p->context != EGL_NO_CONTEXT && p->pbuffer != EGL_NO_SURFACE &&
	    eglMakeCurrent(p->display, p->pbuffer, p->pbuffer, p->context)) {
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
	pfn_choreo_get_instance_t choreo_get =
		(pfn_choreo_get_instance_t)dlsym(RTLD_DEFAULT, "AChoreographer_getInstance");
	pfn_choreo_post_cb64_t choreo_post64 =
		(pfn_choreo_post_cb64_t)dlsym(RTLD_DEFAULT, "AChoreographer_postFrameCallback64");
	pfn_choreo_post_cb_t choreo_post32 =
		(pfn_choreo_post_cb_t)dlsym(RTLD_DEFAULT, "AChoreographer_postFrameCallback");

	if (!create_sync || !destroy_sync || !wait_sync || !choreo_get || (!choreo_post64 && !choreo_post32)) {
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
	p->choreo_get_instance = choreo_get;
	p->choreo_post_cb64 = choreo_post64;
	p->choreo_post_cb = choreo_post32;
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
}

static bool ensure_slot_gl(struct vsync_slot *slot, uint32_t width, uint32_t height, bool is_srgb)
{
	if (width == 0)
		width = 1;
	if (height == 0)
		height = 1;
	if (slot->fbo && slot->tex && slot->width == width && slot->height == height && slot->is_srgb == is_srgb)
		return true;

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
	glTexStorage2D(GL_TEXTURE_2D, 1, is_srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8, (GLsizei)width, (GLsizei)height);

	glGenRenderbuffers(1, &slot->ds_rbo);
	glBindRenderbuffer(GL_RENDERBUFFER, slot->ds_rbo);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, (GLsizei)width, (GLsizei)height);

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
		     (unsigned int)status, width, height);
		destroy_slot_gl(slot);
		return false;
	}

	slot->width = width;
	slot->height = height;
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
	s->pending_slot = -1;
	s->presenting_slot = -1;

	if (!ensure_slot_gl(&s->slots[0], width, height, surface_is_srgb)) {
		bfree(s);
		return NULL;
	}

	pthread_mutex_lock(&p->mutex);
	s->next = p->swaps;
	p->swaps = s;
	pthread_mutex_unlock(&p->mutex);
	return s;
}

void android_vsync_swap_destroy(struct android_vsync_swap *s)
{
	if (!s)
		return;
	struct android_vsync_presenter *p = s->presenter;

	bool detached = true;
	pthread_mutex_lock(&p->mutex);
	s->detaching = true;
	s->pending_slot = -1;
	if (p->thread_started && !p->stopping) {
		wake_presenter(p);
		struct timespec deadline;
		clock_gettime(CLOCK_MONOTONIC, &deadline);
		deadline.tv_nsec += (long)VSYNC_DETACH_TIMEOUT_NS;
		if (deadline.tv_nsec >= 1000000000L) {
			deadline.tv_sec += deadline.tv_nsec / 1000000000L;
			deadline.tv_nsec %= 1000000000L;
		}
		while ((s->presenting || !s->detached_ack) && !p->stopping) {
			if (pthread_cond_timedwait(&p->cond, &p->mutex, &deadline) == ETIMEDOUT) {
				detached = !(s->presenting || !s->detached_ack);
				break;
			}
		}
	}

	if (!detached) {
		/* Presenter is still blocked (e.g. eglSwapBuffers stall). Delete per-context
		 * FBOs now on the graphics thread (presenter never touches FBOs) and let the
		 * presenter thread free shared textures, renderbuffers, syncs, and the struct
		 * once presenting finishes, avoiding both deadlock and UAF. */
		blog(LOG_WARNING,
		     "Android VSync presenter: swap detach timed out after %llums; deferring shared resource cleanup",
		     (unsigned long long)(VSYNC_DETACH_TIMEOUT_NS / UINT64_C(1000000)));
		for (int i = 0; i < VSYNC_SLOT_COUNT; i++) {
			if (s->slots[i].fbo) {
				glDeleteFramebuffers(1, &s->slots[i].fbo);
				s->slots[i].fbo = 0;
			}
		}
		s->deferred_free = true;
		pthread_mutex_unlock(&p->mutex);
		return;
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
		if (idx != s->presenting_slot && idx != s->pending_slot) {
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

	if (!ensure_slot_gl(&s->slots[chosen], width, height, s->surface_is_srgb))
		return 0;
	return s->slots[chosen].fbo;
}

GLuint android_vsync_swap_current_fbo(const struct android_vsync_swap *s)
{
	if (!s || s->write_slot < 0 || s->write_slot >= VSYNC_SLOT_COUNT)
		return 0;
	return s->slots[s->write_slot].fbo;
}

bool android_vsync_swap_submit(struct android_vsync_swap *s)
{
	if (!s)
		return false;
	struct android_vsync_presenter *p = s->presenter;
	const int slot_idx = s->write_slot;
	if (slot_idx < 0 || slot_idx >= VSYNC_SLOT_COUNT || !s->slots[slot_idx].tex)
		return false;

	EGLSyncKHR sync = p->create_sync(p->display, EGL_SYNC_FENCE_KHR, NULL);
	if (sync != EGL_NO_SYNC_KHR)
		glFlush();
	else
		glFinish();

	bool lost = false;
	bool need_wake = false;
	EGLSyncKHR stale_sync = EGL_NO_SYNC_KHR;

	pthread_mutex_lock(&p->mutex);
	lost = s->surface_lost;
	if (!lost) {
		if (s->pending_slot >= 0 && s->pending_slot != slot_idx) {
			stale_sync = s->slots[s->pending_slot].produced_sync;
			s->slots[s->pending_slot].produced_sync = EGL_NO_SYNC_KHR;
			p->stats.superseded++;
		}
		if (s->slots[slot_idx].produced_sync != EGL_NO_SYNC_KHR)
			p->destroy_sync(p->display, s->slots[slot_idx].produced_sync);
		s->slots[slot_idx].produced_sync = sync;
		sync = EGL_NO_SYNC_KHR;
		s->pending_slot = slot_idx;
		need_wake = !p->vsync_armed;
	}
	pthread_mutex_unlock(&p->mutex);

	if (stale_sync != EGL_NO_SYNC_KHR)
		p->destroy_sync(p->display, stale_sync);
	if (sync != EGL_NO_SYNC_KHR)
		p->destroy_sync(p->display, sync);
	if (need_wake)
		wake_presenter(p);

	return !lost;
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
