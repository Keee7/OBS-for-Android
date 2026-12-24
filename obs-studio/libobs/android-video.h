/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <sys/system_properties.h>
#include "obs-internal.h"
#include "util/platform.h"

#define ANDROID_MIX_STATS_WINDOW_NS UINT64_C(5000000000)

static inline bool android_p2a_enabled(void)
{
	char val[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.obs.gles.p2a_canvas_ring", val) > 0 && val[0] == '0' && val[1] == '\0')
		return false;
	return true;
}

static inline bool android_p2b_enabled(void)
{
	char val[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.obs.gles.p2b_idle_skip", val) > 0 && val[0] == '0' && val[1] == '\0')
		return false;
	return true;
}

/* Called with mixes_mutex held. Returns true when output_frames() and
 * render_displays() can share a single gs_enter_context() on the graphics
 * thread without holding graphics->mutex across raw CPU video delivery. */
static inline bool android_can_batch_display_context(bool any_display_active)
{
	if (!any_display_active || !obs->data.valid || !obs->video.mixes.num)
		return false;
	char val[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.obs.gles.batch_display_ctx", val) > 0 && val[0] == '0' && val[1] == '\0')
		return false;
	for (size_t i = 0, num = obs->video.mixes.num; i < num; i++) {
		const struct obs_core_video_mix *mix = obs->video.mixes.array[i];
		if (mix && mix->raw_was_active)
			return false;
	}
	return true;
}

static inline const char *android_mix_fmt_name(const struct obs_core_video_mix *mix)
{
	if (mix->using_rgb_tex)
		return "rgb";
	if (mix->using_nv12_tex)
		return "nv12";
	if (mix->using_p010_tex)
		return "p010";
	return "other";
}

static inline void android_mix_log_gpu_encode_start(const struct obs_core_video_mix *mix, size_t mix_idx, size_t slots)
{
	blog(LOG_INFO,
	     "Android mix[%zu] GPU encode init: %ux%u (base %ux%u) fmt=%s cs=%d enc_only=%d slots=%zu encoders=%zu",
	     mix_idx, mix->ovi.output_width, mix->ovi.output_height, mix->ovi.base_width, mix->ovi.base_height,
	     android_mix_fmt_name(mix), (int)mix->render_space, mix->encoder_only_mix ? 1 : 0, slots,
	     mix->gpu_encoders.num);
}

static inline void android_mix_stats_maybe_flush(struct obs_core_video_mix *mix, size_t mix_idx, bool raw_active,
						 bool gpu_active)
{
	const uint64_t now_ns = os_gettime_ns();
	if (!mix->android_rgb_stats.win_start_ns) {
		mix->android_rgb_stats.win_start_ns = now_ns;
		return;
	}
	if (now_ns <= mix->android_rgb_stats.win_start_ns ||
	    (now_ns - mix->android_rgb_stats.win_start_ns) < ANDROID_MIX_STATS_WINDOW_NS)
		return;

	const uint64_t elapsed_ms = (now_ns - mix->android_rgb_stats.win_start_ns) / UINT64_C(1000000);
	blog(LOG_INFO,
	     "Android mix[%zu] stats (%ux%u, fmt=%s, enc_only=%d, raw=%d, gpu=%d, win=%llums): "
	     "renders=%llu reuses=%llu borrows=%llu zcopy=%llu ring_exh=%llu scaled=%llu exch=%llu copy=%llu enq=%llu dup=%llu early_div=%llu idle_skip=%llu "
	     "pool[slots=%zu hw=%zu grows=%llu ring=%zu]",
	     mix_idx, mix->ovi.output_width, mix->ovi.output_height, android_mix_fmt_name(mix),
	     mix->encoder_only_mix ? 1 : 0, raw_active ? 1 : 0, gpu_active ? 1 : 0, (unsigned long long)elapsed_ms,
	     (unsigned long long)mix->android_rgb_stats.win_canvas_renders,
	     (unsigned long long)mix->android_rgb_stats.win_canvas_reuses,
	     (unsigned long long)mix->android_rgb_stats.win_canvas_borrows,
	     (unsigned long long)mix->android_rgb_stats.win_canvas_zero_copies,
	     (unsigned long long)mix->android_rgb_stats.win_canvas_ring_exhausted,
	     (unsigned long long)mix->android_rgb_stats.win_scaled_renders,
	     (unsigned long long)mix->android_rgb_stats.win_target_exchanges,
	     (unsigned long long)mix->android_rgb_stats.win_texture_copies,
	     (unsigned long long)mix->android_rgb_stats.win_gpu_enqueues,
	     (unsigned long long)mix->android_rgb_stats.win_queue_duplicates,
	     (unsigned long long)mix->android_rgb_stats.win_divisor_skips_early,
	     (unsigned long long)mix->android_rgb_stats.win_idle_skips, mix->android_rgb_slots,
	     mix->android_rgb_stats.pool_high_water, (unsigned long long)mix->android_rgb_stats.pool_grows,
	     mix->android_canvas_ring_count);

	mix->android_rgb_stats.win_start_ns = now_ns;
	mix->android_rgb_stats.win_canvas_renders = 0;
	mix->android_rgb_stats.win_canvas_reuses = 0;
	mix->android_rgb_stats.win_canvas_borrows = 0;
	mix->android_rgb_stats.win_canvas_zero_copies = 0;
	mix->android_rgb_stats.win_canvas_ring_exhausted = 0;
	mix->android_rgb_stats.win_scaled_renders = 0;
	mix->android_rgb_stats.win_target_exchanges = 0;
	mix->android_rgb_stats.win_texture_copies = 0;
	mix->android_rgb_stats.win_gpu_enqueues = 0;
	mix->android_rgb_stats.win_queue_duplicates = 0;
	mix->android_rgb_stats.win_divisor_skips_early = 0;
	mix->android_rgb_stats.win_idle_skips = 0;
}

/* Leave headroom for the startup delay and the frame being submitted. Grow
 * under backpressure instead of reducing the normal queue limit. */
#define ANDROID_RGB_INITIAL_SLOTS (NUM_ENCODE_TEXTURE_FRAMES_TO_WAIT + 3)

static inline bool android_rgb_mix(const struct obs_core_video_mix *mix)
{
	return mix->encoder_only_mix && mix->using_rgb_tex && mix->render_space == GS_CS_SRGB;
}

/* Any RGB-rendered mix (including 10-bit P010 RGBA16F) uses a dynamic pool.
 * Only SDR encoder-only RGB mixes qualify for the canvas ring optimizations
 * above (android_rgb_mix). */
static inline bool android_dynamic_rgb_pool(const struct obs_core_video_mix *mix)
{
	return mix->using_rgb_tex;
}

/* Called with the graphics context and gpu_encoder_mutex held. Never grow
 * a pool that has already been torn down by stop_gpu_encode(). */
static inline void android_grow_rgb_pool(struct obs_core_video_mix *mix)
{
	if (!mix->gpu_encoders.num || !mix->android_rgb_slots || mix->android_rgb_slots >= NUM_ENCODE_TEXTURES)
		return;

	const struct video_output_info *info = video_output_get_info(mix->video);
	const enum gs_color_format format =
		mix->render_texture ? gs_texture_get_color_format(mix->render_texture) : GS_BGRA;
	struct obs_tex_frame frame = {.handle = (uint32_t)-1};
	frame.tex = gs_texture_create(info->width, info->height, format, 1, NULL, GS_RENDER_TARGET);
	if (!frame.tex) {
		/* Keep the existing slots and use the normal duplicate-frame path. */
		mix->android_rgb_slots = 0;
		blog(LOG_WARNING, "Android RGB: cannot expand %ux%u encoder pool", info->width, info->height);
		return;
	}
	deque_push_back(&mix->gpu_encoder_avail_queue, &frame, sizeof(frame));
	mix->android_rgb_slots++;
	mix->android_rgb_stats.pool_grows++;
}

static inline void android_record_rgb_pool_water(struct obs_core_video_mix *mix)
{
	if (!mix->android_rgb_slots)
		return;
	const size_t avail = mix->gpu_encoder_avail_queue.size / sizeof(struct obs_tex_frame);
	const size_t in_use = mix->android_rgb_slots > avail ? (mix->android_rgb_slots - avail) : 0;
	if (in_use > mix->android_rgb_stats.pool_high_water)
		mix->android_rgb_stats.pool_high_water = in_use;
}

/* Only exchange owned, identically formatted targets. The encoder queue
 * keeps the scaled image until the consumer fence protects its next use.
 * The canvas itself must never be put into the queue. */
static inline bool android_exchange_scaled_target(struct obs_core_video_mix *mix, struct obs_tex_frame *frame)
{
	if (!android_rgb_mix(mix) || mix->rgb_encode_texture != mix->output_texture)
		return false;

	gs_texture_t *scaled = mix->output_texture;
	mix->output_texture = frame->tex;
	frame->tex = scaled;
	mix->android_rgb_stats.target_exchanges++;
	mix->android_rgb_stats.win_target_exchanges++;
	return true;
}

/* A borrowed image lives only for this render pass. Do not publish it as
 * the mix's own render_texture or suppress per-mix callback invocations. */
static inline bool android_can_borrow_canvas(const struct obs_core_video_mix *mix)
{
	if (!android_rgb_mix(mix))
		return false;

	pthread_mutex_lock(&obs->data.draw_callbacks_mutex);
	const bool idle = !obs->data.draw_callbacks.num && !obs->data.rendered_callbacks.num;
	pthread_mutex_unlock(&obs->data.draw_callbacks_mutex);
	return idle;
}

/* Called with mixes_mutex held. Keep the graphics context current from
 * drawing the main canvas through queuing its RGB consumer. Never extend
 * the graphics lock across raw delivery, inactive views or other mixes. */
static inline bool android_can_batch_canvas_output(void)
{
	if (obs->video.mixes.num != 2)
		return false;
	const struct obs_core_video_mix *canvas = obs->video.mixes.array[0];
	const struct obs_core_video_mix *consumer = obs->video.mixes.array[1];
	return canvas && consumer && canvas->view && canvas->view == consumer->view &&
	       !canvas->encoder_only_mix && !canvas->gpu_was_active && !canvas->raw_was_active &&
	       consumer->gpu_was_active && !consumer->raw_was_active && android_rgb_mix(consumer) &&
	       canvas->render_space == consumer->render_space && canvas->ovi.base_width == consumer->ovi.base_width &&
	       canvas->ovi.base_height == consumer->ovi.base_height;
}

/* RGBA mixes normally go straight to Surface. Only allocate readback
 * buffers if a raw consumer actually starts, on the graphics thread. */
static inline bool android_prepare_rgb_readback(struct obs_core_video_mix *mix)
{
	if (!mix->using_rgb_tex || mix->copy_surfaces[NUM_TEXTURES - 1][0])
		return true;

	/* Allocate in order before staging the first frame. A partial allocation
	 * is never staged, so the next download cannot pop a stale timestamp. */
	const struct video_output_info *info = video_output_get_info(mix->video);
	const enum gs_color_format fmt = mix->render_texture ? gs_texture_get_color_format(mix->render_texture)
							     : GS_BGRA;
	for (size_t i = 0; i < NUM_TEXTURES; i++) {
		if (mix->copy_surfaces[i][0])
			continue;
		mix->copy_surfaces[i][0] = gs_stagesurface_create(info->width, info->height, fmt);
		if (!mix->copy_surfaces[i][0]) {
			deque_free(&mix->vframe_info_buffer);
			return false;
		}
	}
	blog(LOG_INFO, "Android RGB: deferred PBO readback prepared (%ux%u, fmt=%d)", info->width, info->height,
	     (int)fmt);
	return true;
}

static inline void android_reset_early_divisor(struct obs_core_video_mix *mix)
{
	mix->android_div_frame_seq = 0;
	mix->android_cur_frame_seq = 0;
	mix->android_div_anchor_seq = 0;
	mix->android_div_divisor = 0;
	mix->android_div_active = false;
	mix->android_cur_pre_divided = false;
}

static inline void android_release_canvas_ref(struct obs_tex_frame *frame)
{
	struct obs_core_video_mix *owner = frame->android_canvas_mix;
	if (!owner)
		return;
	const int slot = frame->android_canvas_slot;
	const uint32_t gen = frame->android_canvas_gen;
	frame->android_canvas_mix = NULL;
	frame->android_canvas_tex = NULL;
	frame->android_canvas_slot = -1;
	frame->android_canvas_gen = 0;

	if (!owner->android_canvas_mutex_init || slot < 0 || slot >= ANDROID_CANVAS_RING_CAP)
		return;

	pthread_mutex_lock(&owner->android_canvas_mutex);
	if (owner->android_canvas_gen == gen && (size_t)slot < owner->android_canvas_ring_count) {
		if (frame->android_consumed_sync) {
			/* Transfer consumer fence to the canvas slot so the graphics thread
			 * waits on it before overwriting this texture. */
			if (owner->android_canvas_ring[slot].consumed_sync) {
				/* Should not happen; keep newer fence and leave older for cleanup?
				 * We cannot call GL on the encoder thread without entering context,
				 * so only replace if NULL, otherwise leave on frame for graphics cleanup. */
			} else {
				owner->android_canvas_ring[slot].consumed_sync = frame->android_consumed_sync;
				frame->android_consumed_sync = NULL;
			}
		}
		owner->android_canvas_ring[slot].in_encoder_use = false;
	}
	pthread_mutex_unlock(&owner->android_canvas_mutex);
}

static inline void android_release_frame_fences(struct obs_tex_frame *frame)
{
	android_release_canvas_ref(frame);
	if (frame->android_consumed_sync) {
		gs_android_fence_wait_and_destroy(frame->android_consumed_sync);
		frame->android_consumed_sync = NULL;
	}
	if (frame->android_produced_sync) {
		gs_android_fence_destroy(frame->android_produced_sync);
		frame->android_produced_sync = NULL;
	}
}

/* Called on the graphics thread with obs->video.mixes_mutex and graphics context held,
 * right before render_main_texture(mix). Always restores the dedicated base render
 * texture first so every early-exit path is guaranteed never to overwrite an in-use
 * ring slot, then selects a writable canvas ring slot when a unique eligible same-size
 * SDR RGB encoder-only mix will borrow this canvas. A single-encoder candidate keeps
 * priority even if multi-encoder candidates also exist; with no single-encoder
 * candidate, a single multi-encoder candidate is accepted. The chosen borrower is
 * recorded for this frame (and cleared on every prepare) so mixes sharing the same
 * view and size but differing in scale type or range cannot steal each other's claim. */
static inline void android_prepare_canvas_ring_slot(struct obs_core_video_mix *mix)
{
	gs_texture_t *const prev_tex = mix->render_texture;
	mix->android_cur_canvas_slot = -1;
	mix->android_canvas_frame_borrower = NULL;
	if (mix->android_base_render_texture)
		mix->render_texture = mix->android_base_render_texture;

	if (!android_p2a_enabled() || !mix->android_canvas_mutex_init || mix->encoder_only_mix ||
	    mix->render_space != GS_CS_SRGB || mix->raw_was_active || mix->gpu_was_active ||
	    !mix->android_base_render_texture)
		return;

	pthread_mutex_lock(&obs->data.draw_callbacks_mutex);
	const bool callbacks_idle = !obs->data.draw_callbacks.num && !obs->data.rendered_callbacks.num;
	pthread_mutex_unlock(&obs->data.draw_callbacks_mutex);
	if (!callbacks_idle)
		return;

	size_t single_borrowers = 0;
	size_t multi_borrowers = 0;
	struct obs_core_video_mix *single_borrower = NULL;
	struct obs_core_video_mix *multi_borrower = NULL;
	for (size_t i = 0, num = obs->video.mixes.num; i < num; i++) {
		struct obs_core_video_mix *other = obs->video.mixes.array[i];
		if (!other || other == mix || !other->view)
			continue;
		if (!android_rgb_mix(other) || !other->gpu_was_active || other->raw_was_active)
			continue;
		if (other->view != mix->view || other->render_space != GS_CS_SRGB)
			continue;
		if (other->ovi.base_width != mix->ovi.base_width || other->ovi.base_height != mix->ovi.base_height)
			continue;
		if (other->ovi.output_width != mix->ovi.base_width || other->ovi.output_height != mix->ovi.base_height)
			continue;
		pthread_mutex_lock(&other->gpu_encoder_mutex);
		const size_t enc_num = other->gpu_encoders.num;
		pthread_mutex_unlock(&other->gpu_encoder_mutex);
		if (enc_num == 1) {
			single_borrowers++;
			single_borrower = other;
		} else if (enc_num > 1) {
			multi_borrowers++;
			multi_borrower = other;
		}
	}
	struct obs_core_video_mix *borrower = NULL;
	if (single_borrowers == 1)
		borrower = single_borrower;
	else if (!single_borrowers && multi_borrowers == 1)
		borrower = multi_borrower;
	if (!borrower)
		return;

	const enum gs_color_format fmt = gs_texture_get_color_format(mix->android_base_render_texture);
	if (fmt != GS_BGRA && fmt != GS_RGBA)
		return;

	pthread_mutex_lock(&mix->android_canvas_mutex);

	int chosen = -1;
	void *wait_sync = NULL;
	for (size_t n = 0; n < mix->android_canvas_ring_count; n++) {
		const size_t idx = (mix->android_canvas_ring_cursor + n) % mix->android_canvas_ring_count;
		if (!mix->android_canvas_ring[idx].in_encoder_use &&
		    mix->android_canvas_ring[idx].tex != prev_tex) {
			chosen = (int)idx;
			wait_sync = mix->android_canvas_ring[idx].consumed_sync;
			mix->android_canvas_ring[idx].consumed_sync = NULL;
			break;
		}
	}

	if (chosen < 0 && mix->android_canvas_ring_count < ANDROID_CANVAS_RING_CAP) {
		const size_t new_idx = mix->android_canvas_ring_count;
		pthread_mutex_unlock(&mix->android_canvas_mutex);
		gs_texture_t *new_tex = gs_texture_create(mix->ovi.base_width, mix->ovi.base_height, fmt, 1, NULL,
							  GS_RENDER_TARGET);
		pthread_mutex_lock(&mix->android_canvas_mutex);
		if (new_tex && mix->android_canvas_ring_count == new_idx) {
			mix->android_canvas_ring[new_idx].tex = new_tex;
			mix->android_canvas_ring[new_idx].consumed_sync = NULL;
			mix->android_canvas_ring[new_idx].in_encoder_use = false;
			mix->android_canvas_ring_count++;
			chosen = (int)new_idx;
		} else if (new_tex) {
			gs_texture_destroy(new_tex);
		}
	}

	if (chosen < 0) {
		for (size_t n = 0; n < mix->android_canvas_ring_count; n++) {
			const size_t idx = (mix->android_canvas_ring_cursor + n) % mix->android_canvas_ring_count;
			if (!mix->android_canvas_ring[idx].in_encoder_use) {
				chosen = (int)idx;
				wait_sync = mix->android_canvas_ring[idx].consumed_sync;
				mix->android_canvas_ring[idx].consumed_sync = NULL;
				break;
			}
		}
	}

	if (chosen >= 0) {
		mix->android_canvas_ring_cursor = ((size_t)chosen + 1) % mix->android_canvas_ring_count;
		mix->render_texture = mix->android_canvas_ring[chosen].tex;
		mix->android_cur_canvas_slot = chosen;
		mix->android_canvas_frame_borrower = borrower;
	} else {
		/* All zero-copy ring slots are in use by the encoder. Fall back to the
		 * dedicated base render texture (never handed to the async encoder),
		 * so mix[1] safely uses gs_copy_texture without overwriting any in-use slot. */
		mix->render_texture = mix->android_base_render_texture;
		mix->android_cur_canvas_slot = -1;
		mix->android_rgb_stats.canvas_ring_exhausted++;
		mix->android_rgb_stats.win_canvas_ring_exhausted++;
	}
	pthread_mutex_unlock(&mix->android_canvas_mutex);

	if (wait_sync)
		gs_android_fence_wait_and_destroy(wait_sync);
}

/* Called on the graphics thread inside queue_frame() with mix->gpu_encoder_mutex held.
 * Claims the borrowed canvas ring slot for zero-copy async encoding.
 *
 * The queued obs_tex_frame owns the borrow: it records the owner, slot and generation,
 * and the encoder worker calls android_release_canvas_ref() only after processing all
 * encoders and letting tf.count reach zero. Until then the slot stays in_encoder_use,
 * so the producer cannot overwrite it. With one encoder the lockless consumer fence is
 * transferred to the ring slot on release and waited by the producer. With multiple
 * independent encoders each submission uses the existing legacy path, re-entering the
 * main graphics context and queueing glWaitSync(consumed) while holding the graphics
 * lock; subsequent producer commands in that same context therefore stay ordered
 * behind every consumer fence before the slot is reused. */
static inline bool android_claim_canvas_slot(struct obs_core_video_mix *mix, struct obs_tex_frame *frame)
{
	struct obs_core_video_mix *owner = mix->android_borrowed_mix;
	const int slot = mix->android_borrowed_slot;
	if (!owner || slot < 0 || !owner->android_canvas_mutex_init || !mix->gpu_encoders.num ||
	    !android_rgb_mix(mix) || owner->android_canvas_frame_borrower != mix ||
	    mix->rgb_encode_texture != owner->render_texture)
		return false;

	bool claimed = false;
	pthread_mutex_lock(&owner->android_canvas_mutex);
	if (owner->android_cur_canvas_slot == slot && (size_t)slot < owner->android_canvas_ring_count &&
	    owner->android_canvas_ring[slot].tex == mix->rgb_encode_texture &&
	    !owner->android_canvas_ring[slot].in_encoder_use) {
		owner->android_canvas_ring[slot].in_encoder_use = true;
		owner->android_cur_canvas_slot = -1;
		owner->android_canvas_frame_borrower = NULL;
		frame->android_canvas_mix = owner;
		frame->android_canvas_tex = owner->android_canvas_ring[slot].tex;
		frame->android_canvas_slot = slot;
		frame->android_canvas_gen = owner->android_canvas_gen;
		claimed = true;
	}
	pthread_mutex_unlock(&owner->android_canvas_mutex);

	if (claimed) {
		mix->android_borrowed_mix = NULL;
		mix->android_borrowed_slot = -1;
		mix->android_rgb_stats.canvas_zero_copies++;
		mix->android_rgb_stats.win_canvas_zero_copies++;
	}
	return claimed;
}

/* P2b: Returns true if any active, unpaused display exists. */
static inline bool android_has_active_display(void)
{
	bool active = false;
	pthread_mutex_lock(&obs->data.displays_mutex);
	for (struct obs_display *d = obs->data.first_display; d != NULL; d = d->next) {
		if (!d->enabled)
			continue;
		pthread_mutex_lock(&d->draw_info_mutex);
		const bool paused = d->android_bg_paused;
		pthread_mutex_unlock(&d->draw_info_mutex);
		if (!paused) {
			active = true;
			break;
		}
	}
	pthread_mutex_unlock(&obs->data.displays_mutex);
	return active;
}

/* P2b: Returns true if mix has any active consumer (outputs, displays, callbacks,
 * or another mix that needs rendering and could reuse this canvas).
 * Called with obs->video.mixes_mutex held. */
static inline bool android_mix_has_consumers(const struct obs_core_video_mix *mix, size_t mix_idx,
					     bool any_display_active, bool any_callbacks_active)
{
	if (!android_p2b_enabled())
		return true;
	if (mix->raw_was_active || mix->gpu_was_active)
		return true;
	if (any_callbacks_active)
		return true;
	if (!mix->encoder_only_mix && any_display_active)
		return true;

	for (size_t j = mix_idx + 1, num = obs->video.mixes.num; j < num; j++) {
		const struct obs_core_video_mix *other = obs->video.mixes.array[j];
		if (!other || !other->view)
			continue;
		if (!other->raw_was_active && !other->gpu_was_active)
			continue;
		if (other->view == mix->view && other->render_space == mix->render_space &&
		    other->ovi.base_width == mix->ovi.base_width && other->ovi.base_height == mix->ovi.base_height)
			return true;
	}
	return false;
}

/* Skip GPU scaling and queue submission for frames that a single steady-state
 * divided GPU encoder would discard after waking up. Preserves group startup,
 * audio pairing, pause/resume, duplicate frames, and multi-encoder mixes by
 * falling back to the standard path whenever any of those conditions apply. */
static inline bool android_should_skip_divided_frame(struct obs_core_video_mix *mix, bool raw_active, bool gpu_active)
{
	mix->android_cur_pre_divided = false;

	if (!gpu_active || !android_rgb_mix(mix) || mix->vframe_info_buffer_gpu.size < sizeof(struct obs_vframe_info))
		return false;

	struct obs_vframe_info vfi;
	deque_peek_front(&mix->vframe_info_buffer_gpu, &vfi, sizeof(vfi));
	const uint64_t seq = mix->android_div_frame_seq;
	mix->android_cur_frame_seq = seq;
	mix->android_div_frame_seq += (vfi.count > 0) ? (uint64_t)vfi.count : 1ULL;

	if (raw_active || vfi.count != 1) {
		pthread_mutex_lock(&mix->gpu_encoder_mutex);
		mix->android_div_active = false;
		pthread_mutex_unlock(&mix->gpu_encoder_mutex);
		return false;
	}

	bool skip = false;
	bool pre_divided = false;

	pthread_mutex_lock(&mix->gpu_encoder_mutex);
	if (mix->android_div_active) {
		if (mix->gpu_encoders.num != 1) {
			mix->android_div_active = false;
		} else {
			struct obs_encoder *enc = mix->gpu_encoders.array[0];
			bool paused = false;
			pthread_mutex_lock(&enc->pause.mutex);
			paused = (enc->pause.ts_start != 0 || enc->pause.ts_end != 0);
			pthread_mutex_unlock(&enc->pause.mutex);

			if (!enc->start_ts || paused || enc->frame_rate_divisor <= 1 ||
			    enc->frame_rate_divisor != mix->android_div_divisor ||
			    seq < mix->android_div_anchor_seq) {
				mix->android_div_active = false;
			} else if (((seq - mix->android_div_anchor_seq) % enc->frame_rate_divisor) != 0) {
				skip = true;
			} else {
				pre_divided = true;
			}
		}
	}
	pthread_mutex_unlock(&mix->gpu_encoder_mutex);

	if (skip) {
		deque_pop_front(&mix->vframe_info_buffer_gpu, &vfi, sizeof(vfi));
		mix->android_rgb_stats.divisor_skips_early++;
		mix->android_rgb_stats.win_divisor_skips_early++;
		return true;
	}

	mix->android_cur_pre_divided = pre_divided;
	return false;
}

static inline void android_anchor_early_divisor(struct obs_core_video_mix *mix, struct obs_encoder *encoder,
						const struct obs_tex_frame *tf, size_t num_encoders)
{
	if (!android_rgb_mix(mix) || num_encoders != 1 || encoder->frame_rate_divisor <= 1 || !encoder->start_ts ||
	    tf->android_pre_divided_count > 0)
		return;

	bool paused = false;
	pthread_mutex_lock(&encoder->pause.mutex);
	paused = (encoder->pause.ts_start != 0 || encoder->pause.ts_end != 0);
	pthread_mutex_unlock(&encoder->pause.mutex);
	if (paused)
		return;

	pthread_mutex_lock(&mix->gpu_encoder_mutex);
	if (!mix->android_div_active && mix->gpu_encoders.num == 1 && mix->gpu_encoders.array[0] == encoder) {
		mix->android_div_anchor_seq = tf->android_frame_seq;
		mix->android_div_divisor = encoder->frame_rate_divisor;
		mix->android_div_active = true;
	}
	pthread_mutex_unlock(&mix->gpu_encoder_mutex);
}
