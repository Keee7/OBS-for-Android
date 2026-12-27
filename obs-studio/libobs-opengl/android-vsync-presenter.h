/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <android/native_window.h>
#include <EGL/egl.h>
#include <glad/glad.h>

struct android_vsync_presenter;
struct android_vsync_swap;

struct android_vsync_presenter *android_vsync_presenter_create(EGLDisplay display, EGLConfig config,
							       EGLContext shared_context);
/* Returns true if the presenter thread exited cleanly; false if shutdown timed out and detached. */
bool android_vsync_presenter_destroy(struct android_vsync_presenter *presenter);
bool android_vsync_presenter_is_active(const struct android_vsync_presenter *presenter);
/* Requests a fresh display VSync period re-probe on the next callback (e.g. after
 * foreground resume or a dynamic preferred refresh-rate change on Android 10-12 / LTPO). */
void android_vsync_presenter_request_reprobe(struct android_vsync_presenter *presenter);

struct android_vsync_swap *android_vsync_swap_create(struct android_vsync_presenter *presenter, EGLSurface surface,
						     bool surface_is_srgb, uint32_t width, uint32_t height);
/* Graphics-thread API: detaches this swapchain from the presenter thread.
 * Returns true if the presenter has cleanly unbound and stopped referencing the
 * EGLSurface (caller should call eglDestroySurface). Returns false if detach timed
 * out and deferred cleanup took ownership of both the EGLSurface and an acquired
 * ANativeWindow reference (caller must NOT call eglDestroySurface). */
bool android_vsync_swap_destroy(struct android_vsync_swap *swap, ANativeWindow *window);

/* Graphics-thread API: returns the offscreen FBO bound as the swapchain's
 * default framebuffer for the current frame, resizing/rotating slots as needed. */
GLuint android_vsync_swap_prepare_fbo(struct android_vsync_swap *swap, uint32_t width, uint32_t height);
GLuint android_vsync_swap_current_fbo(const struct android_vsync_swap *swap);
/* Graphics-thread API: returns the dimensions of the currently active offscreen
 * FBO slot without touching the presenter-owned EGLSurface. */
bool android_vsync_swap_current_size(const struct android_vsync_swap *swap, uint32_t *width, uint32_t *height);

enum android_vsync_submit_result {
	ANDROID_VSYNC_SUBMIT_OK = 0,
	ANDROID_VSYNC_SUBMIT_SKIPPED = 1,
	ANDROID_VSYNC_SUBMIT_SURFACE_LOST = 2,
};

/* Graphics-thread API: publishes the current write slot to the VSync presenter
 * thread with a GPU fence, optional OBS content timestamp/interval for cadence
 * pacing, and wakes the presenter. Distinguishes transient slot unavailability
 * (SKIPPED; underlying EGLSurface remains valid) from surface loss
 * (SURFACE_LOST; caller should invalidate and retry the window surface). */
enum android_vsync_submit_result android_vsync_swap_submit(struct android_vsync_swap *swap, uint64_t content_ts_ns,
							   uint64_t content_interval_ns);
bool android_vsync_swap_surface_lost(struct android_vsync_swap *swap);
