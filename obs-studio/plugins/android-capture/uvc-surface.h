/* SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct ANativeWindow;
struct gs_texture;
struct uvc_surface_state;

enum uvc_surface_fail_reason {
	UVC_SURFACE_FAIL_NONE = 0,
	UVC_SURFACE_FAIL_READER,
	UVC_SURFACE_FAIL_CODEC_INIT,
	UVC_SURFACE_FAIL_FORMAT,
	UVC_SURFACE_FAIL_CODEC,
	UVC_SURFACE_FAIL_ACQUIRE,
	UVC_SURFACE_FAIL_IMPORT,
	UVC_SURFACE_FAIL_RENDER,
	UVC_SURFACE_FAIL_STALL,
	UVC_SURFACE_FAIL_FILTER,
	UVC_SURFACE_FAIL_DEINTERLACE,
	UVC_SURFACE_FAIL_COLOR,
	UVC_SURFACE_FAIL_RANGE,
	UVC_SURFACE_FAIL_UNBUFFERED,
};

const char *uvc_surface_fail_reason_name(enum uvc_surface_fail_reason reason);

struct uvc_surface_state *uvc_surface_state_create(void);
void uvc_surface_state_destroy(struct uvc_surface_state *st);

#ifdef __ANDROID__

/* Worker-side lifecycle. reader_begin creates an AImageReader(PRIVATE, GPU_SAMPLED_IMAGE)
 * and returns its ANativeWindow; reader_end must be called only AFTER the decoder using
 * that window has been stopped/destroyed. */
bool uvc_surface_reader_begin(struct uvc_surface_state *st, uint32_t width, uint32_t height,
			      uint64_t *session_out, struct ANativeWindow **window_out,
			      enum uvc_surface_fail_reason *reason_out);
void uvc_surface_reader_end(struct uvc_surface_state *st, uint64_t session);
void uvc_surface_session_set_format(struct uvc_surface_state *st, uint64_t session, uint32_t width,
				    uint32_t height);
void uvc_surface_session_activate(struct uvc_surface_state *st, uint64_t session);
void uvc_surface_note_submitted(struct uvc_surface_state *st, uint64_t session);

/* Failure requests are scoped to a session generation so an old render cannot fail a new
 * capture session. Both are safe to call from render/tick threads (no graphics context needed). */
void uvc_surface_request_failure(struct uvc_surface_state *st, uint64_t session,
				 enum uvc_surface_fail_reason reason);
void uvc_surface_request_failure_current(struct uvc_surface_state *st,
					 enum uvc_surface_fail_reason reason);
bool uvc_surface_take_failure(struct uvc_surface_state *st, enum uvc_surface_fail_reason *reason_out);

bool uvc_surface_is_active(struct uvc_surface_state *st);
bool uvc_surface_get_dimensions(struct uvc_surface_state *st, uint32_t *width, uint32_t *height);

/* Graphics-safe entry points (require an active graphics context). */
struct gs_texture *uvc_surface_render_frame(struct uvc_surface_state *st, uint32_t *draw_w, uint32_t *draw_h);
void uvc_surface_cleanup_graphics(struct uvc_surface_state *st);

/* Video-thread tick: drains pending images while hidden and watches for stalled output. */
void uvc_surface_tick(struct uvc_surface_state *st, uint64_t now_ns);

#endif
