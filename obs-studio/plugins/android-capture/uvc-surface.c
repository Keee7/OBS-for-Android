/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "uvc-surface.h"

#ifdef __ANDROID__

#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaError.h>
#include <android/hardware_buffer.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <obs-module.h>
#include <graphics/graphics.h>
#include <util/platform.h>
#include <util/threading.h>

#include "../android-common/android-surface-health.h"

#define UVC_SURFACE_MAX_IMAGES 4

struct uvc_surface_state {
	pthread_mutex_t mutex;

	/* Shared worker/render state, protected by mutex. */
	AImageReader *reader;
	uint64_t session_id;
	bool active;
	uint32_t fmt_w;
	uint32_t fmt_h;
	uint32_t frame_w;
	uint32_t frame_h;
	enum uvc_surface_fail_reason fail_reason;
	uint64_t fail_session;
	bool logged_first_frame;
	struct android_surface_health health;

	/* Graphics-thread owned (video_render / graphics-safe cleanup only). */
	gs_android_external_texture_t *gl_ext;
	gs_texture_t *gl_image;
	uint32_t gl_tex_w;
	uint32_t gl_tex_h;
	uint64_t gl_session;
};

const char *uvc_surface_fail_reason_name(enum uvc_surface_fail_reason reason)
{
	switch (reason) {
	case UVC_SURFACE_FAIL_NONE:
		return "none";
	case UVC_SURFACE_FAIL_READER:
		return "reader-init";
	case UVC_SURFACE_FAIL_CODEC_INIT:
		return "codec-init";
	case UVC_SURFACE_FAIL_FORMAT:
		return "output-format";
	case UVC_SURFACE_FAIL_CODEC:
		return "codec-error";
	case UVC_SURFACE_FAIL_ACQUIRE:
		return "acquire-error";
	case UVC_SURFACE_FAIL_IMPORT:
		return "import-error";
	case UVC_SURFACE_FAIL_RENDER:
		return "render-error";
	case UVC_SURFACE_FAIL_STALL:
		return "surface-stall";
	case UVC_SURFACE_FAIL_FILTER:
		return "async-filter";
	case UVC_SURFACE_FAIL_DEINTERLACE:
		return "deinterlace";
	case UVC_SURFACE_FAIL_COLOR:
		return "color-override";
	case UVC_SURFACE_FAIL_RANGE:
		return "range-override";
	case UVC_SURFACE_FAIL_UNBUFFERED:
		return "unbuffered-off";
	default:
		return "unknown";
	}
}

struct uvc_surface_state *uvc_surface_state_create(void)
{
	struct uvc_surface_state *st = calloc(1, sizeof(*st));
	if (!st)
		return NULL;
	pthread_mutex_init_value(&st->mutex);
	if (pthread_mutex_init(&st->mutex, NULL) != 0) {
		free(st);
		return NULL;
	}
	return st;
}

/* Graphics-safe: caller must hold a graphics context and ensure no worker uses the state. */
static void cleanup_gl(struct uvc_surface_state *st)
{
	if (!st)
		return;
	if (st->gl_ext) {
		gs_android_external_texture_t *ext = st->gl_ext;
		st->gl_ext = NULL;
		st->gl_image = NULL;
		st->gl_tex_w = 0;
		st->gl_tex_h = 0;
		st->gl_session = 0;
		gs_android_external_texture_destroy(ext);
	}
	st->gl_image = NULL;
	st->gl_tex_w = 0;
	st->gl_tex_h = 0;
	st->gl_session = 0;
}

void uvc_surface_cleanup_graphics(struct uvc_surface_state *st)
{
	cleanup_gl(st);
}

void uvc_surface_state_destroy(struct uvc_surface_state *st)
{
	if (!st)
		return;
	/* The worker must already be stopped; ui teardown calls cleanup_graphics under a
	 * graphics context before this. Reap any reader defensively (never from render). */
	AImageReader *reader = NULL;
	pthread_mutex_lock(&st->mutex);
	reader = st->reader;
	st->reader = NULL;
	st->active = false;
	pthread_mutex_unlock(&st->mutex);
	if (reader)
		AImageReader_delete(reader);
	pthread_mutex_destroy(&st->mutex);
	free(st);
}

static void set_failure_locked(struct uvc_surface_state *st, uint64_t session,
			       enum uvc_surface_fail_reason reason)
{
	if (!st || session == 0 || session != st->session_id || !st->active || !st->reader)
		return;
	if (st->fail_reason == UVC_SURFACE_FAIL_NONE) {
		st->fail_reason = reason;
		st->fail_session = session;
	}
}

bool uvc_surface_reader_begin(struct uvc_surface_state *st, uint32_t width, uint32_t height,
			      uint64_t *session_out, struct ANativeWindow **window_out,
			      enum uvc_surface_fail_reason *reason_out)
{
	if (reason_out)
		*reason_out = UVC_SURFACE_FAIL_NONE;
	if (!st || !width || !height || !session_out || !window_out)
		return false;
	AImageReader *reader = NULL;
	ANativeWindow *window = NULL;
	media_status_t rst = AImageReader_newWithUsage((int32_t)width, (int32_t)height, AIMAGE_FORMAT_PRIVATE,
						       AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE,
						       UVC_SURFACE_MAX_IMAGES, &reader);
	if (rst != AMEDIA_OK || !reader) {
		blog(LOG_WARNING, "uvc-surface: AImageReader_newWithUsage(%ux%u) 失败 (%d)", width, height,
		     (int)rst);
		if (reason_out)
			*reason_out = UVC_SURFACE_FAIL_READER;
		return false;
	}
	if (AImageReader_getWindow(reader, &window) != AMEDIA_OK || !window) {
		blog(LOG_WARNING, "uvc-surface: AImageReader_getWindow 失败");
		AImageReader_delete(reader);
		if (reason_out)
			*reason_out = UVC_SURFACE_FAIL_READER;
		return false;
	}

	pthread_mutex_lock(&st->mutex);
	if (st->reader) {
		pthread_mutex_unlock(&st->mutex);
		AImageReader_delete(reader);
		if (reason_out)
			*reason_out = UVC_SURFACE_FAIL_READER;
		return false;
	}
	st->session_id++;
	if (st->session_id == 0)
		st->session_id = 1;
	st->reader = reader;
	st->active = false;
	st->fmt_w = width;
	st->fmt_h = height;
	st->frame_w = 0;
	st->frame_h = 0;
	st->fail_reason = UVC_SURFACE_FAIL_NONE;
	st->fail_session = 0;
	st->logged_first_frame = false;
	android_surface_health_reset(&st->health);
	const uint64_t session = st->session_id;
	pthread_mutex_unlock(&st->mutex);

	*session_out = session;
	*window_out = window;
	return true;
}

void uvc_surface_reader_end(struct uvc_surface_state *st, uint64_t session)
{
	if (!st || session == 0)
		return;
	AImageReader *reader = NULL;
	pthread_mutex_lock(&st->mutex);
	if (session == st->session_id && st->reader) {
		reader = st->reader;
		st->reader = NULL;
		st->active = false;
		st->fmt_w = 0;
		st->fmt_h = 0;
		st->frame_w = 0;
		st->frame_h = 0;
		st->fail_reason = UVC_SURFACE_FAIL_NONE;
		st->fail_session = 0;
		st->logged_first_frame = false;
		android_surface_health_reset(&st->health);
	}
	pthread_mutex_unlock(&st->mutex);
	if (reader)
		AImageReader_delete(reader);
}

void uvc_surface_session_set_format(struct uvc_surface_state *st, uint64_t session, uint32_t width, uint32_t height)
{
	if (!st || !width || !height)
		return;
	pthread_mutex_lock(&st->mutex);
	if (session == st->session_id && st->reader) {
		st->fmt_w = width;
		st->fmt_h = height;
	}
	pthread_mutex_unlock(&st->mutex);
}

void uvc_surface_session_activate(struct uvc_surface_state *st, uint64_t session)
{
	if (!st)
		return;
	pthread_mutex_lock(&st->mutex);
	if (session == st->session_id && st->reader) {
		st->active = true;
		android_surface_health_reset(&st->health);
	}
	pthread_mutex_unlock(&st->mutex);
}

void uvc_surface_note_submitted(struct uvc_surface_state *st, uint64_t session)
{
	if (!st)
		return;
	pthread_mutex_lock(&st->mutex);
	if (session == st->session_id && st->active && st->reader)
		android_surface_health_on_submit(&st->health, os_gettime_ns());
	pthread_mutex_unlock(&st->mutex);
}

void uvc_surface_request_failure(struct uvc_surface_state *st, uint64_t session,
				 enum uvc_surface_fail_reason reason)
{
	if (!st)
		return;
	pthread_mutex_lock(&st->mutex);
	set_failure_locked(st, session, reason);
	pthread_mutex_unlock(&st->mutex);
}

void uvc_surface_request_failure_current(struct uvc_surface_state *st, enum uvc_surface_fail_reason reason)
{
	if (!st)
		return;
	pthread_mutex_lock(&st->mutex);
	set_failure_locked(st, st->session_id, reason);
	pthread_mutex_unlock(&st->mutex);
}

bool uvc_surface_take_failure(struct uvc_surface_state *st, enum uvc_surface_fail_reason *reason_out)
{
	if (!st)
		return false;
	bool ok = false;
	pthread_mutex_lock(&st->mutex);
	if (st->fail_reason != UVC_SURFACE_FAIL_NONE) {
		if (st->fail_session == st->session_id && st->active && st->reader) {
			if (reason_out)
				*reason_out = st->fail_reason;
			ok = true;
		}
		st->fail_reason = UVC_SURFACE_FAIL_NONE;
		st->fail_session = 0;
	}
	pthread_mutex_unlock(&st->mutex);
	return ok;
}

bool uvc_surface_is_active(struct uvc_surface_state *st)
{
	if (!st)
		return false;
	bool active = false;
	pthread_mutex_lock(&st->mutex);
	active = st->active && st->reader != NULL;
	pthread_mutex_unlock(&st->mutex);
	return active;
}

bool uvc_surface_get_dimensions(struct uvc_surface_state *st, uint32_t *width, uint32_t *height)
{
	if (!st)
		return false;
	uint32_t w = 0, h = 0;
	pthread_mutex_lock(&st->mutex);
	if (st->active && st->reader) {
		w = st->frame_w ? st->frame_w : st->fmt_w;
		h = st->frame_h ? st->frame_h : st->fmt_h;
	}
	pthread_mutex_unlock(&st->mutex);
	if (!w || !h)
		return false;
	if (width)
		*width = w;
	if (height)
		*height = h;
	return true;
}

struct gs_texture *uvc_surface_render_frame(struct uvc_surface_state *st, uint32_t *draw_w, uint32_t *draw_h)
{
	if (draw_w)
		*draw_w = 0;
	if (draw_h)
		*draw_h = 0;
	if (!st)
		return NULL;

	const uint64_t now_ns = os_gettime_ns();
	AImage *img = NULL;
	int acquire_fence_fd = -1;
	uint64_t session = 0;
	uint32_t fmt_w = 0, fmt_h = 0;

	pthread_mutex_lock(&st->mutex);
	const bool active = st->active && st->reader != NULL;
	if (!active) {
		pthread_mutex_unlock(&st->mutex);
		cleanup_gl(st);
		return NULL;
	}
	if (st->fail_reason != UVC_SURFACE_FAIL_NONE) {
		/* Keep draining the reader while waiting for the worker to fall back so a
		 * full Reader queue cannot block releaseOutputBuffer(render=true).
		 * AImage_deleteAsync must stay under st->mutex so reader_end cannot delete
		 * the reader while this acquired image is still live. */
		AImage *drain_img = NULL;
		int drain_fence = -1;
		AImageReader_acquireLatestImageAsync(st->reader, &drain_img, &drain_fence);
		if (drain_img)
			AImage_deleteAsync(drain_img, drain_fence);
		else if (drain_fence >= 0)
			close(drain_fence);
		pthread_mutex_unlock(&st->mutex);
		cleanup_gl(st);
		return NULL;
	}
	session = st->session_id;
	if (st->gl_session != session) {
		pthread_mutex_unlock(&st->mutex);
		cleanup_gl(st);
		pthread_mutex_lock(&st->mutex);
		if (!(st->active && st->reader && st->session_id == session)) {
			pthread_mutex_unlock(&st->mutex);
			cleanup_gl(st);
			return NULL;
		}
		st->gl_session = session;
	}
	fmt_w = st->fmt_w;
	fmt_h = st->fmt_h;

	AImageReader *reader = st->reader;
	const media_status_t acq = AImageReader_acquireLatestImageAsync(reader, &img, &acquire_fence_fd);
	if (acq != AMEDIA_OK || !img) {
		if (img) {
			AImage_deleteAsync(img, acquire_fence_fd);
			acquire_fence_fd = -1;
		} else if (acquire_fence_fd >= 0) {
			close(acquire_fence_fd);
			acquire_fence_fd = -1;
		}
		img = NULL;
		bool failed = false;
		if (acq == AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE ||
		    acq == AMEDIA_IMGREADER_MAX_IMAGES_ACQUIRED) {
			failed = android_surface_health_on_no_buffer(&st->health, now_ns, true);
			if (failed)
				set_failure_locked(st, session, UVC_SURFACE_FAIL_STALL);
		} else {
			set_failure_locked(st, session, UVC_SURFACE_FAIL_ACQUIRE);
			failed = true;
		}
		const bool pending = st->fail_reason != UVC_SURFACE_FAIL_NONE;
		gs_texture_t *cached = st->gl_image;
		const uint32_t cached_w = st->gl_tex_w;
		const uint32_t cached_h = st->gl_tex_h;
		pthread_mutex_unlock(&st->mutex);

		if (failed || pending) {
			cleanup_gl(st);
			return NULL;
		}
		if (cached && cached_w && cached_h) {
			if (draw_w)
				*draw_w = cached_w;
			if (draw_h)
				*draw_h = cached_h;
			return cached;
		}
		return NULL;
	}
	/* Keep st->mutex held from acquire through AImage_deleteAsync so reader_end /
	 * state_destroy cannot delete the AImageReader while an acquired AImage is live.
	 * This path performs no graphics enter, worker join, or synchronous codec call,
	 * so worker callbacks that briefly take st->mutex cannot deadlock against it. */
	AHardwareBuffer *hb = NULL;
	int32_t iw = 0, ih = 0;
	AImageCropRect crop = {0};
	const bool meta_ok = AImage_getHardwareBuffer(img, &hb) == AMEDIA_OK && hb != NULL &&
			     AImage_getWidth(img, &iw) == AMEDIA_OK && AImage_getHeight(img, &ih) == AMEDIA_OK &&
			     iw > 0 && ih > 0;
	if (!meta_ok) {
		AImage_deleteAsync(img, acquire_fence_fd);
		set_failure_locked(st, session, UVC_SURFACE_FAIL_IMPORT);
		pthread_mutex_unlock(&st->mutex);
		cleanup_gl(st);
		return NULL;
	}

	if (AImage_getCropRect(img, &crop) != AMEDIA_OK || crop.right <= crop.left || crop.bottom <= crop.top ||
	    crop.left < 0 || crop.top < 0 || crop.right > iw || crop.bottom > ih) {
		crop.left = 0;
		crop.top = 0;
		crop.right = (fmt_w > 0 && (int32_t)fmt_w <= iw) ? (int32_t)fmt_w : iw;
		crop.bottom = (fmt_h > 0 && (int32_t)fmt_h <= ih) ? (int32_t)fmt_h : ih;
	}
	const uint32_t vis_w = (uint32_t)(crop.right - crop.left);
	const uint32_t vis_h = (uint32_t)(crop.bottom - crop.top);
	if (!vis_w || !vis_h) {
		AImage_deleteAsync(img, acquire_fence_fd);
		set_failure_locked(st, session, UVC_SURFACE_FAIL_IMPORT);
		pthread_mutex_unlock(&st->mutex);
		cleanup_gl(st);
		return NULL;
	}

	bool tex_ok = true;
	if (st->gl_ext && (st->gl_tex_w != vis_w || st->gl_tex_h != vis_h)) {
		gs_android_external_texture_t *replacement = gs_android_external_texture_create(vis_w, vis_h);
		if (replacement) {
			gs_android_external_texture_destroy(st->gl_ext);
			st->gl_ext = replacement;
			st->gl_image = NULL;
			st->gl_tex_w = vis_w;
			st->gl_tex_h = vis_h;
		} else {
			tex_ok = false;
		}
	}
	if (tex_ok && !st->gl_ext) {
		st->gl_ext = gs_android_external_texture_create(vis_w, vis_h);
		if (st->gl_ext) {
			st->gl_tex_w = vis_w;
			st->gl_tex_h = vis_h;
		} else {
			tex_ok = false;
		}
	}
	if (!tex_ok) {
		AImage_deleteAsync(img, acquire_fence_fd);
		set_failure_locked(st, session, UVC_SURFACE_FAIL_IMPORT);
		pthread_mutex_unlock(&st->mutex);
		cleanup_gl(st);
		return NULL;
	}
	if (!gs_android_external_texture_set_buffer(st->gl_ext, hb)) {
		AImage_deleteAsync(img, acquire_fence_fd);
		set_failure_locked(st, session, UVC_SURFACE_FAIL_IMPORT);
		pthread_mutex_unlock(&st->mutex);
		cleanup_gl(st);
		return NULL;
	}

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
	const bool had_acquire_fence = acquire_fence_fd >= 0;
	const int in_fence = acquire_fence_fd;
	acquire_fence_fd = -1;
	int release_fence_fd = -1;
	gs_texture_t *rendered =
		gs_android_external_texture_render_fenced(st->gl_ext, matrix, in_fence, &release_fence_fd);
	if (!rendered) {
		AImage_deleteAsync(img, release_fence_fd);
		set_failure_locked(st, session, UVC_SURFACE_FAIL_RENDER);
		pthread_mutex_unlock(&st->mutex);
		cleanup_gl(st);
		return NULL;
	}
	const bool had_release_fence = release_fence_fd >= 0;
	st->gl_image = rendered;

	const bool still_current = st->active && st->reader && st->session_id == session;
	const bool failure_now = st->fail_reason != UVC_SURFACE_FAIL_NONE;
	if (!still_current || failure_now) {
		AImage_deleteAsync(img, release_fence_fd);
		pthread_mutex_unlock(&st->mutex);
		cleanup_gl(st);
		return NULL;
	}
	android_surface_health_on_acquire(&st->health, os_gettime_ns(), true);
	st->frame_w = vis_w;
	st->frame_h = vis_h;
	const bool log_first = !st->logged_first_frame;
	st->logged_first_frame = true;
	AImage_deleteAsync(img, release_fence_fd);
	pthread_mutex_unlock(&st->mutex);

	if (log_first) {
		blog(LOG_INFO,
		     "uvc: event=surface first_frame session=%llu buf=%dx%d crop=%d,%d,%d,%d vis=%ux%u "
		     "fmt=%ux%u acquire_fence=%s release_fence=%s",
		     (unsigned long long)session, (int)iw, (int)ih, (int)crop.left, (int)crop.top,
		     (int)crop.right, (int)crop.bottom, vis_w, vis_h, fmt_w, fmt_h,
		     had_acquire_fence ? "yes" : "no", had_release_fence ? "yes" : "no");
	}

	if (draw_w)
		*draw_w = vis_w;
	if (draw_h)
		*draw_h = vis_h;
	return rendered;
}

void uvc_surface_tick(struct uvc_surface_state *st, uint64_t now_ns)
{
	if (!st)
		return;
	AImage *img = NULL;
	int fence = -1;
	uint64_t session = 0;
	pthread_mutex_lock(&st->mutex);
	if (st->active && st->reader) {
		session = st->session_id;
		if (android_surface_health_should_drain_hidden(&st->health, now_ns)) {
			const media_status_t acq =
				AImageReader_acquireLatestImageAsync(st->reader, &img, &fence);
			if (acq == AMEDIA_OK && img) {
				/* Delete under st->mutex so reader_end cannot delete the
				 * reader before this acquired image is released. */
				AImage_deleteAsync(img, fence);
				img = NULL;
				fence = -1;
				android_surface_health_on_acquire(&st->health, now_ns, false);
			} else {
				if (img) {
					AImage_deleteAsync(img, fence);
				} else if (fence >= 0) {
					close(fence);
				}
				img = NULL;
				fence = -1;
				if (acq != AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE &&
				    acq != AMEDIA_IMGREADER_MAX_IMAGES_ACQUIRED)
					set_failure_locked(st, session, UVC_SURFACE_FAIL_ACQUIRE);
			}
		}
	}
	pthread_mutex_unlock(&st->mutex);
}

#else

/* Non-Android builds: uvc-input.c currently targets Android only; keep linkable stubs. */
const char *uvc_surface_fail_reason_name(enum uvc_surface_fail_reason reason)
{
	(void)reason;
	return "unsupported";
}

struct uvc_surface_state *uvc_surface_state_create(void)
{
	return NULL;
}

void uvc_surface_state_destroy(struct uvc_surface_state *st)
{
	(void)st;
}

void uvc_surface_cleanup_graphics(struct uvc_surface_state *st)
{
	(void)st;
}

struct gs_texture *uvc_surface_render_frame(struct uvc_surface_state *st, uint32_t *draw_w, uint32_t *draw_h)
{
	(void)st;
	if (draw_w)
		*draw_w = 0;
	if (draw_h)
		*draw_h = 0;
	return NULL;
}

void uvc_surface_tick(struct uvc_surface_state *st, uint64_t now_ns)
{
	(void)st;
	(void)now_ns;
}

#endif
