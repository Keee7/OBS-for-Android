/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "android-gpu-timer.h"

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <sys/system_properties.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include "gl-subsystem.h"
#include <util/platform.h>

#ifndef GL_TIME_ELAPSED_EXT
#define GL_TIME_ELAPSED_EXT 0x88BF
#endif
#ifndef GL_QUERY_RESULT_EXT
#define GL_QUERY_RESULT_EXT 0x8866
#endif
#ifndef GL_QUERY_RESULT_AVAILABLE_EXT
#define GL_QUERY_RESULT_AVAILABLE_EXT 0x8867
#endif
#ifndef GL_GPU_DISJOINT_EXT
#define GL_GPU_DISJOINT_EXT 0x8FBB
#endif

typedef void (*pfn_glGenQueriesEXT)(GLsizei n, GLuint *ids);
typedef void (*pfn_glDeleteQueriesEXT)(GLsizei n, const GLuint *ids);
typedef void (*pfn_glBeginQueryEXT)(GLenum target, GLuint id);
typedef void (*pfn_glEndQueryEXT)(GLenum target);
typedef void (*pfn_glGetQueryObjectuivEXT)(GLuint id, GLenum pname, GLuint *params);
typedef void (*pfn_glGetQueryObjectui64vEXT)(GLuint id, GLenum pname, GLuint64 *params);

struct gpu_timer_procs {
	pfn_glGenQueriesEXT gen_queries;
	pfn_glDeleteQueriesEXT delete_queries;
	pfn_glBeginQueryEXT begin_query;
	pfn_glEndQueryEXT end_query;
	pfn_glGetQueryObjectuivEXT get_query_object_uiv;
	pfn_glGetQueryObjectui64vEXT get_query_object_ui64v;
};

static struct gpu_timer_procs procs;
static bool procs_resolved;
static bool procs_supported;

static bool gpu_timing_property_enabled(void)
{
	char value[PROP_VALUE_MAX] = {0};
	return __system_property_get("debug.obs.gles.gpu_timing", value) > 0 && strcmp(value, "1") == 0;
}

static void *timer_gl_proc(const char *name)
{
	void *addr = (void *)(intptr_t)eglGetProcAddress(name);
	if (!addr)
		addr = dlsym(RTLD_DEFAULT, name);
	return addr;
}

static bool resolve_procs(void)
{
	if (procs_resolved)
		return procs_supported;

	procs_resolved = true;
	memset(&procs, 0, sizeof(procs));
	procs.gen_queries = (pfn_glGenQueriesEXT)(intptr_t)timer_gl_proc("glGenQueriesEXT");
	procs.delete_queries = (pfn_glDeleteQueriesEXT)(intptr_t)timer_gl_proc("glDeleteQueriesEXT");
	procs.begin_query = (pfn_glBeginQueryEXT)(intptr_t)timer_gl_proc("glBeginQueryEXT");
	procs.end_query = (pfn_glEndQueryEXT)(intptr_t)timer_gl_proc("glEndQueryEXT");
	procs.get_query_object_uiv = (pfn_glGetQueryObjectuivEXT)(intptr_t)timer_gl_proc("glGetQueryObjectuivEXT");
	procs.get_query_object_ui64v = (pfn_glGetQueryObjectui64vEXT)(intptr_t)timer_gl_proc(
		"glGetQueryObjectui64vEXT");
	procs_supported = procs.gen_queries && procs.delete_queries && procs.begin_query && procs.end_query &&
			  procs.get_query_object_uiv && procs.get_query_object_ui64v;
	return procs_supported;
}

static bool stage_query_ok(struct android_gpu_timer *timer)
{
	if (!timer->stage)
		return true;
	const GLenum error = glGetError();
	if (error == GL_NO_ERROR)
		return true;
	while (glGetError() != GL_NO_ERROR) {
	}
	blog(LOG_WARNING, "Android GPU stage %s disabled after timer query error 0x%x", timer->stage,
	     (unsigned int)error);
	timer->supported = false;
	return false;
}

static bool resolve_timer(struct android_gpu_timer *timer)
{
	timer->resolved = true;
	if (!gl_android_has_gl_extension("GL_EXT_disjoint_timer_query") || !resolve_procs()) {
		blog(LOG_INFO, "Android GPU timer: GL_EXT_disjoint_timer_query unsupported (disabled)");
		return false;
	}

	timer->supported = true;
	procs.gen_queries(ANDROID_GPU_TIMER_SLOTS, timer->queries);
	timer->generated = true;
	if (!stage_query_ok(timer))
		return false;
	if (timer->stage) {
		for (size_t i = 0; i < ANDROID_GPU_TIMER_SLOTS; i++) {
			if (!timer->queries[i]) {
				blog(LOG_WARNING, "Android GPU stage %s disabled after incomplete query allocation",
				     timer->stage);
				timer->supported = false;
				return false;
			}
		}
	}
	blog(LOG_INFO, "Android GPU timer: GL_EXT_disjoint_timer_query enabled (slots=%d)", ANDROID_GPU_TIMER_SLOTS);
	return true;
}

static uint32_t clamp_result_us(uint64_t ns)
{
	const uint64_t us = ns / UINT64_C(1000);
	return us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
}

static void record_result(struct android_gpu_timer *timer, uint64_t ns)
{
	const uint32_t us = clamp_result_us(ns);
	if (timer->completed == 0) {
		timer->min_us = us;
		timer->max_us = us;
	} else {
		if (us < timer->min_us)
			timer->min_us = us;
		if (us > timer->max_us)
			timer->max_us = us;
	}
	timer->completed++;
	timer->sum_us += us;
}

static uint32_t pending_count(const struct android_gpu_timer *timer)
{
	uint32_t count = 0;
	for (uint32_t i = 0; i < ANDROID_GPU_TIMER_SLOTS; i++) {
		if (timer->pending[i])
			count++;
	}
	return count;
}

static void harvest_queries(struct android_gpu_timer *timer)
{
	GLint disjoint = 0;
	glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
	if (disjoint) {
		timer->disjoint++;
		for (uint32_t i = 0; i < ANDROID_GPU_TIMER_SLOTS; i++) {
			if (timer->pending[i])
				timer->discard[i] = true;
		}
	}

	for (uint32_t i = 0; i < ANDROID_GPU_TIMER_SLOTS; i++) {
		if (!timer->pending[i])
			continue;

		GLuint available = 0;
		procs.get_query_object_uiv(timer->queries[i], GL_QUERY_RESULT_AVAILABLE_EXT, &available);
		if (!available)
			continue;

		GLuint64 result = 0;
		procs.get_query_object_ui64v(timer->queries[i], GL_QUERY_RESULT_EXT, &result);
		if (!timer->discard[i] && !disjoint)
			record_result(timer, (uint64_t)result);
		timer->pending[i] = false;
		timer->discard[i] = false;
	}
}

static void maybe_log_window(struct android_gpu_timer *timer, uint64_t now_ns, void *owner, uint32_t cx, uint32_t cy)
{
	if (!timer->window_start_ns) {
		timer->window_start_ns = now_ns;
		return;
	}
	if (now_ns <= timer->window_start_ns ||
	    (now_ns - timer->window_start_ns) < ANDROID_GPU_TIMER_WINDOW_NS)
		return;

	const uint64_t elapsed_ms = (now_ns - timer->window_start_ns) / UINT64_C(1000000);
	const uint32_t avg_us = timer->completed ? (uint32_t)(timer->sum_us / timer->completed) : 0;
	char label[128];
	if (timer->stage)
		snprintf(label, sizeof(label), "stage %s (%p, win=%llums)", timer->stage, (void *)timer,
			 (unsigned long long)elapsed_ms);
	else
		snprintf(label, sizeof(label), "timer (%p, %ux%u, swap=%p, win=%llums)", (void *)timer, cx, cy, owner,
			 (unsigned long long)elapsed_ms);
	blog(LOG_INFO,
	     "Android GPU %s: "
	     "gpu_us[min=%u avg=%u max=%u] completed=%llu disjoint=%llu dropped=%llu pending=%u",
	     label, timer->min_us, avg_us, timer->max_us,
	     (unsigned long long)timer->completed, (unsigned long long)timer->disjoint,
	     (unsigned long long)timer->dropped, pending_count(timer));

	timer->window_start_ns = now_ns;
	timer->completed = 0;
	timer->disjoint = 0;
	timer->dropped = 0;
	timer->sum_us = 0;
	timer->min_us = 0;
	timer->max_us = 0;
}

static void begin_sample(struct android_gpu_timer *timer, void *owner, uint32_t cx, uint32_t cy)
{
	if (timer->query_active)
		return;
	if (!timer->resolved && !resolve_timer(timer))
		return;
	if (!timer->supported)
		return;

	const uint64_t now_ns = os_gettime_ns();
	harvest_queries(timer);
	if (!stage_query_ok(timer))
		return;
	maybe_log_window(timer, now_ns, owner, cx, cy);

	int slot = -1;
	for (uint32_t i = 0; i < ANDROID_GPU_TIMER_SLOTS; i++) {
		if (!timer->pending[i]) {
			slot = (int)i;
			break;
		}
	}
	if (slot < 0) {
		timer->dropped++;
		return;
	}

	procs.begin_query(GL_TIME_ELAPSED_EXT, timer->queries[slot]);
	if (!stage_query_ok(timer))
		return;
	timer->active_slot = slot;
	timer->query_active = true;
}

void android_gpu_timer_frame_begin(struct android_gpu_timer *timer, void *owner, uint32_t cx, uint32_t cy)
{
	if (!timer->gate_initialized || ++timer->gate_counter >= 60) {
		timer->gate_initialized = true;
		timer->enabled = gpu_timing_property_enabled();
		timer->gate_counter = 0;
	}
	if (timer->enabled)
		begin_sample(timer, owner, cx, cy);
}

void android_gpu_timer_stage_begin(struct android_gpu_timer *timer, const char *stage)
{
	timer->stage = stage;
	begin_sample(timer, NULL, 0, 0);
}

void android_gpu_timer_frame_end(struct android_gpu_timer *timer)
{
	if (!timer->query_active)
		return;
	if (procs.end_query)
		procs.end_query(GL_TIME_ELAPSED_EXT);
	if (stage_query_ok(timer) && timer->active_slot >= 0 && timer->active_slot < ANDROID_GPU_TIMER_SLOTS) {
		timer->pending[timer->active_slot] = true;
		timer->discard[timer->active_slot] = false;
	}
	timer->active_slot = -1;
	timer->query_active = false;
}

void android_gpu_timer_destroy(struct android_gpu_timer *timer)
{
	if (timer->generated && procs.delete_queries)
		procs.delete_queries(ANDROID_GPU_TIMER_SLOTS, timer->queries);
	memset(timer, 0, sizeof(*timer));
}
