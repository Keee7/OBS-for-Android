/* SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#ifdef __ANDROID__

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <android/native_window.h>
#include <obs.h>
#include <graphics/graphics.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>

#include "../android-common/android-surface-health.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Shared Android MediaCodec Surface reader / fenced import / health state.
 *
 * All *_locked helpers expect the caller to hold the mutex guarding the
 * surface pointer passed alongside it. Callbacks that run on the media worker
 * thread must only take that mutex briefly and must never touch GL or join
 * another thread while holding it. Decoder teardown/join must happen without
 * holding the mutex so worker callbacks can complete.
 */

enum android_gpu_window_result {
	ANDROID_GPU_WINDOW_OK = 0,
	ANDROID_GPU_WINDOW_READER_FAILED,
	ANDROID_GPU_WINDOW_GET_WINDOW_FAILED,
};

enum android_gpu_render_log_event {
	ANDROID_GPU_EVENT_NONE = 0,
	ANDROID_GPU_EVENT_STALL,
	ANDROID_GPU_EVENT_ACQUIRE_ERROR,
	ANDROID_GPU_EVENT_TEX_RESIZE_FAIL,
	ANDROID_GPU_EVENT_TEX_CREATE_FAIL,
	ANDROID_GPU_EVENT_TEX_RENDER_FAIL,
	ANDROID_GPU_EVENT_IMPORT_FAIL,
	ANDROID_GPU_EVENT_AIMAGE_QUERY_FAIL,
};

enum android_gpu_drain_result {
	ANDROID_GPU_DRAIN_NONE = 0,
	ANDROID_GPU_DRAIN_OK,
	ANDROID_GPU_DRAIN_NO_BUFFER,
	ANDROID_GPU_DRAIN_ERROR,
};

struct android_gpu_surface_counts {
	uint64_t submits;
	uint64_t acq_ok;
	uint64_t acq_no_buf;
	uint64_t acq_err;
	uint64_t import_ok;
	uint64_t import_fail;
	uint64_t tex_recreates;
	uint64_t render_ok;
	uint64_t render_fail;
	int32_t last_buf_w;
	int32_t last_buf_h;
	AImageCropRect last_crop;
};

struct android_gpu_surface {
	AImageReader *reader;
	ANativeWindow *window;
	gs_android_external_texture_t *external;
	gs_texture_t *image;
	uint32_t width;
	uint32_t height;
	uint32_t tex_width;
	uint32_t tex_height;
	enum gs_color_format tex_format;
	enum gs_color_space color_space;
	enum gs_android_external_color_mode color_mode;
	int32_t requested_dataspace;
	uint16_t max_luminance;
	bool full_range;
	bool color_logged;
	bool cleared;
	struct android_surface_health health;
	struct android_gpu_surface_counts counts;
};

struct android_gpu_render_result {
	bool failed;
	const char *fail_reason;
	bool rendered_new_frame;
	bool drawable;
	gs_texture_t *texture;
	uint32_t draw_w;
	uint32_t draw_h;
	enum gs_color_space color_space;
	enum android_gpu_render_log_event log_event;
	int acq_status;
	int32_t iw;
	int32_t ih;
	uint32_t vis_w;
	uint32_t vis_h;
	AImageCropRect crop;
	bool had_fence;
	void *hardware_buffer;
	uint32_t stall_misses;
	uint64_t submitted_seq;
	uint64_t acquired_seq;
	bool has_acquired_frame;
};

typedef void (*android_gpu_async_emit_cb)(void *opaque, const struct obs_source_frame *frame);

bool android_gpu_surface_host_supported(void);
bool android_gpu_surface_source_has_async_filter(obs_source_t *source);

void android_gpu_surface_init(struct android_gpu_surface *g);

/*
 * Fully releases the reader/window and GL texture. Must only be called after
 * the media worker thread has joined (or when no worker is active).
 */
void android_gpu_surface_destroy(struct android_gpu_surface *g, pthread_mutex_t *mx);

void android_gpu_surface_reset_counts_locked(struct android_gpu_surface *g);

/* Reader/window lifecycle; safe to call from the media worker thread. */
enum android_gpu_window_result android_gpu_surface_acquire_window_locked(struct android_gpu_surface *g, int width,
									  int height, int32_t dataspace,
									  int *api_status);
void android_gpu_surface_release_window_locked(struct android_gpu_surface *g);

/* Frame submission from the media worker callback; no GL / waiting. */
void android_gpu_surface_note_frame_locked(struct android_gpu_surface *g, uint32_t width, uint32_t height,
					   enum video_colorspace space, enum video_range_type range,
					   enum video_trc trc, bool is_bt2020, bool high_bit_depth,
					   uint16_t max_luminance, uint64_t now_ns);

/* Must be called with a graphics context current and mx held. */
void android_gpu_surface_render_latest_locked(struct android_gpu_surface *g, uint64_t now_ns, bool playing,
					      struct android_gpu_render_result *out);

/* Hidden-preview drain; must be called with mx held. */
enum android_gpu_drain_result android_gpu_surface_drain_hidden_locked(struct android_gpu_surface *g,
								      uint64_t now_ns, int *out_status);

/* Formats the same diagnostic text used by the media source render path. */
size_t android_gpu_surface_describe_render_event(const struct android_gpu_render_result *r, char *buf,
						 size_t buflen);

/* CPU readback used only for async-filter fallback frame preservation. */
bool android_gpu_surface_stage_and_emit(struct android_gpu_surface *g, pthread_mutex_t *mx, void *opaque,
					android_gpu_async_emit_cb cb);

/* Resolves the preferred render color space for a GPU Surface source. */
enum gs_color_space android_gpu_surface_get_color_space(enum gs_color_space source_space, size_t count,
							const enum gs_color_space *preferred_spaces);

/* Draws a rendered 2D texture; caller must have a graphics context current. */
void android_gpu_surface_draw_texture(gs_texture_t *tex, uint32_t width, uint32_t height,
				      enum gs_color_space source_space);

#ifdef __cplusplus
}
#endif

#endif /* __ANDROID__ */
