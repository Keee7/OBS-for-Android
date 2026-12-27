/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#include "obs-internal.h"
#ifdef __ANDROID__
#include "android-uvc-trace.h"
#include "android-video.h"
#include "obs-android.h"
#else
#define android_release_frame_fences(f) ((void)(f))
#endif

void handle_encoder_group_reconfigure_request(obs_encoder_t *encoder);

#define NBSP "\xC2\xA0"
static const char *gpu_encode_frame_name = "gpu_encode_frame";
static void *gpu_encode_thread(void *data)
{
	struct obs_core_video_mix *video = data;
	uint64_t interval = video_output_get_frame_time(video->video);
	DARRAY(obs_encoder_t *) encoders;
	int wait_frames = NUM_ENCODE_TEXTURE_FRAMES_TO_WAIT;

	da_init(encoders);

	os_set_thread_name("obs gpu encode thread");
	const char *gpu_encode_thread_name = profile_store_name(
		obs_get_profiler_name_store(), "obs_gpu_encode_thread(%g" NBSP "ms)", interval / 1000000.);
	profile_register_root(gpu_encode_thread_name, interval);

	while (os_sem_wait(video->gpu_encode_semaphore) == 0) {
		struct obs_tex_frame tf;
		uint64_t timestamp;
		uint64_t lock_key;
		uint64_t next_key;
		size_t lock_count = 0;
		uint64_t fer_ts = 0;

		if (os_atomic_load_bool(&video->gpu_encode_stop))
			break;

		if (wait_frames) {
			wait_frames--;
			continue;
		}

		profile_start(gpu_encode_thread_name);

		os_event_reset(video->gpu_encode_inactive);

		/* -------------- */

		pthread_mutex_lock(&video->gpu_encoder_mutex);

		deque_pop_front(&video->gpu_encoder_queue, &tf, sizeof(tf));
#ifdef __ANDROID__
		/* A consumer fence proves that this texture was actually read.
		 * Count distinct queue entries, never repeated timestamps. Leave
		 * the normal one-frame pipeline delay and short bursts alone. */
		const bool backlogged_repeat = tf.android_consumed_sync && !tf.android_produced_sync &&
					       video->gpu_encoder_queue.size >= 3 * sizeof(tf);
#endif
		timestamp = tf.timestamp;
		lock_key = tf.lock_key;
		next_key = tf.lock_key;

		video_output_inc_texture_frames(video->video);
#ifdef __ANDROID__
		/* On Android, SDR Surface encoders run on an encoder-only RGB mix
		 * while Stats / StatusBar / AutoConfig query obs_get_video() (mix[0]).
		 * Mirror texture-frame totals onto the main video output so encoding
		 * lag stats stay visible and monotonic across start/stop. */
		if (video->encoder_only_mix) {
			video_t *main_video = obs_get_video();
			if (main_video && main_video != video->video)
				video_output_inc_texture_frames(main_video);
		}
#endif

		for (size_t i = 0; i < video->gpu_encoders.num; i++) {
			obs_encoder_t *encoder = obs_encoder_get_ref(video->gpu_encoders.array[i]);
			if (encoder)
				da_push_back(encoders, &encoder);
		}

		pthread_mutex_unlock(&video->gpu_encoder_mutex);

		/* -------------- */

#ifdef __ANDROID__
		bool android_dropped_overload = false;
#endif
		for (size_t i = 0; i < encoders.num; i++) {
			struct encoder_packet pkt = {0};
			bool received = false;
			bool success = false;
			uint32_t skip = 0;

			obs_encoder_t *encoder = encoders.array[i];
			if (os_atomic_load_bool(&encoder->gpu_error_queued))
				continue;
			obs_weak_encoder_t **paired = encoder->paired_encoders.array;
			size_t num_paired = encoder->paired_encoders.num;

			pkt.timebase_num = encoder->timebase_num * encoder->frame_rate_divisor;
			pkt.timebase_den = encoder->timebase_den;
			pkt.encoder = encoder;

			if (encoder->encoder_group && !encoder->start_ts) {
				struct obs_encoder_group *group = encoder->encoder_group;
				bool ready = false;
				pthread_mutex_lock(&group->mutex);
				ready = group->start_timestamp == timestamp;
				pthread_mutex_unlock(&group->mutex);
				if (!ready)
					continue;
			}

			if (!encoder->first_received && num_paired) {
				bool wait_for_audio = false;

				for (size_t idx = 0; !wait_for_audio && idx < num_paired; idx++) {
					obs_encoder_t *enc = obs_weak_encoder_get_encoder(paired[idx]);
					if (!enc)
						continue;

					if (!enc->first_received || enc->first_raw_ts > timestamp) {
						wait_for_audio = true;
					}

					obs_encoder_release(enc);
				}

				if (wait_for_audio)
					continue;
			}

			if (video_pause_check(&encoder->pause, timestamp)) {
#ifdef __ANDROID__
				if (tf.android_pre_divided_count > 0)
					tf.android_pre_divided_count--;
				pthread_mutex_lock(&video->gpu_encoder_mutex);
				video->android_div_active = false;
				pthread_mutex_unlock(&video->gpu_encoder_mutex);
#endif
				continue;
			}

			// an explicit counter is used instead of remainder calculation
			// to allow multiple encoders started at the same time to start on
			// the same frame
#ifdef __ANDROID__
			const bool android_was_pre_divided =
				(tf.android_pre_divided_count > 0 && encoders.num == 1 &&
				 encoder->frame_rate_divisor > 1);
			if (android_was_pre_divided) {
				tf.android_pre_divided_count--;
				skip = 0;
				encoder->frame_rate_divisor_counter = 1 % encoder->frame_rate_divisor;
			} else
#endif
			{
				skip = encoder->frame_rate_divisor_counter++;
				if (encoder->frame_rate_divisor_counter == encoder->frame_rate_divisor)
					encoder->frame_rate_divisor_counter = 0;
			}
			if (skip)
				continue;

			handle_encoder_group_reconfigure_request(encoder);

			if (encoder->reconfigure_requested) {
				encoder->reconfigure_requested = false;
				encoder->info.update(encoder->context.data, encoder->context.settings);
			}

			if (!encoder->start_ts)
				encoder->start_ts = timestamp;
#ifdef __ANDROID__
			if (!android_was_pre_divided && tf.count == 1)
				android_anchor_early_divisor(video, encoder, &tf, encoders.num);
#endif

			if (++lock_count == encoders.num)
				next_key = 0;
			else
				next_key++;

			/* Get the frame encode request timestamp. This
			 * needs to be read just before the encode request.
			 */
			fer_ts = os_gettime_ns();

			profile_start(gpu_encode_frame_name);
			if (encoder->info.encode_texture2) {
				struct encoder_texture tex = {0};

				tex.handle = tf.handle;
#ifdef __ANDROID__
				tex.tex[0] = tf.android_canvas_tex ? tf.android_canvas_tex : tf.tex;
#else
				tex.tex[0] = tf.tex;
#endif
				tex.tex[1] = tf.tex_uv;
				tex.tex[2] = NULL;
#ifdef __ANDROID__
				/* A repeated frame still owns the previous reader's fence. */
				const bool use_fenced = encoders.num == 1 &&
							(tf.android_produced_sync || tf.android_consumed_sync);
				tex.android_backlogged_repeat = backlogged_repeat && use_fenced &&
								encoder->frame_rate_divisor == 1 &&
								!encoder->encoder_group && encoder->first_received;
				struct obs_android_uvc_encode_ctx uvc_enc_ctx;
				const bool uvc_trace = obs_android_uvc_trace_enabled();
				if (uvc_trace) {
					uvc_enc_ctx.canvas_ts = timestamp;
					uvc_enc_ctx.uvc_seq = tf.android_uvc_seq;
					uvc_enc_ctx.uvc_frame_ts = tf.android_uvc_frame_ts;
					uvc_enc_ctx.uvc_updated = tf.android_uvc_updated;
					uvc_enc_ctx.uvc_ahb = tf.android_uvc_ahb;
					uvc_enc_ctx.q_dup = tf.android_uvc_q_dup;
					obs_android_uvc_trace_set_encode_ctx(&uvc_enc_ctx);
				}
				if (use_fenced)
					gs_android_encoder_surface_set_submit_fences(&tf.android_produced_sync,
										     &tf.android_consumed_sync);
#endif
				success = encoder->info.encode_texture2(encoder->context.data, &tex, encoder->cur_pts,
									lock_key, &next_key, &pkt, &received);
#ifdef __ANDROID__
				if (uvc_trace)
					obs_android_uvc_trace_set_encode_ctx(NULL);
				if (use_fenced)
					gs_android_encoder_surface_set_submit_fences(NULL, NULL);
				if (tex.android_dropped_overload)
					android_dropped_overload = true;
#endif
			} else {
				success = encoder->info.encode_texture(encoder->context.data, tf.handle,
								       encoder->cur_pts, lock_key, &next_key, &pkt,
								       &received);
			}
			profile_end(gpu_encode_frame_name);

			/* Generate and enqueue the frame timing metrics, namely
			 * the CTS (composition time), FER (frame encode request), FERC
			 * (frame encode request complete) and current PTS. PTS is used to
			 * associate the frame timing data with the encode packet. */
			if (tf.timestamp) {
				struct encoder_packet_time *ept = encoder_packet_time_push(encoder);
				// Get the frame encode request complete timestamp
				if (success) {
					ept->ferc = os_gettime_ns();
				} else {
					// Encode had error, set ferc to 0
					ept->ferc = 0;
				}

				ept->pts = encoder->cur_pts;
				ept->cts = tf.timestamp;
				ept->fer = fer_ts;
			}

			if (success || !(encoder->info.caps &
					 (OBS_ENCODER_CAP_PASS_TEXTURE_RGB | OBS_ENCODER_CAP_PASS_TEXTURE_RGB16F)))
				send_off_encoder_packet(encoder, success, received, &pkt);
			else
				obs_encoder_gpu_error(encoder);

			lock_key = next_key;

			encoder->cur_pts += encoder->timebase_num * encoder->frame_rate_divisor;
		}

		/* -------------- */

		pthread_mutex_lock(&video->gpu_encoder_mutex);

		tf.lock_key = next_key;

		if (--tf.count) {
			tf.timestamp += interval;
#ifdef __ANDROID__
			tf.android_uvc_q_dup = true;
#endif
			deque_push_front(&video->gpu_encoder_queue, &tf, sizeof(tf));

			video_output_inc_texture_skipped_frames(video->video);
#ifdef __ANDROID__
			if (video->encoder_only_mix) {
				video_t *main_video = obs_get_video();
				if (main_video && main_video != video->video)
					video_output_inc_texture_skipped_frames(main_video);
			}
#endif
		} else {
#ifdef __ANDROID__
			/* Count fresh frames dropped by MediaCodec overload/busy at most once
			 * per popped frame, without double-counting across encoders or repeats. */
			if (android_dropped_overload && !backlogged_repeat) {
				video_output_inc_texture_skipped_frames(video->video);
				if (video->encoder_only_mix) {
					video_t *main_video = obs_get_video();
					if (main_video && main_video != video->video)
						video_output_inc_texture_skipped_frames(main_video);
				}
			}
			android_release_canvas_ref(&tf);
#endif
			deque_push_back(&video->gpu_encoder_avail_queue, &tf, sizeof(tf));
		}

		pthread_mutex_unlock(&video->gpu_encoder_mutex);

		/* -------------- */

		os_event_signal(video->gpu_encode_inactive);

		for (size_t i = 0; i < encoders.num; i++)
			obs_encoder_release(encoders.array[i]);

		da_resize(encoders, 0);

		profile_end(gpu_encode_thread_name);
		profile_reenable_thread();
	}

	da_free(encoders);
	return NULL;
}

bool init_gpu_encoding(struct obs_core_video_mix *video)
{
	const struct video_output_info *info = video_output_get_info(video->video);

	video->gpu_encode_stop = false;

	deque_reserve(&video->gpu_encoder_avail_queue, NUM_ENCODE_TEXTURES);
	size_t slots = NUM_ENCODE_TEXTURES;
#ifdef __ANDROID__
	memset(&video->android_rgb_stats, 0, sizeof(video->android_rgb_stats));
	android_reset_early_divisor(video);
	if (android_dynamic_rgb_pool(video)) {
		slots = ANDROID_RGB_INITIAL_SLOTS;
		video->android_rgb_slots = slots;
	}
	size_t mix_idx = 0;
	for (size_t m = 0; m < obs->video.mixes.num; m++) {
		if (obs->video.mixes.array[m] == video) {
			mix_idx = m;
			break;
		}
	}
	android_mix_log_gpu_encode_start(video, mix_idx, slots);
#endif
	for (size_t i = 0; i < slots; i++) {
		gs_texture_t *tex = NULL;
		gs_texture_t *tex_uv = NULL;

		if (video->using_rgb_tex) {
			const enum gs_color_format format = video->render_texture
								    ? gs_texture_get_color_format(video->render_texture)
								    : GS_BGRA;
			tex = gs_texture_create(info->width, info->height, format, 1, NULL,
						GS_RENDER_TARGET);
		} else if (info->format == VIDEO_FORMAT_P010) {
			gs_texture_create_p010(&tex, &tex_uv, info->width, info->height,
					       GS_RENDER_TARGET | GS_SHARED_KM_TEX);
		} else {
			gs_texture_create_nv12(&tex, &tex_uv, info->width, info->height,
					       GS_RENDER_TARGET | GS_SHARED_KM_TEX);
		}
		if (!tex) {
			return false;
		}

#ifdef _WIN32
		uint32_t handle = gs_texture_get_shared_handle(tex);
#else
		uint32_t handle = (uint32_t)-1;
#endif

		struct obs_tex_frame frame = {.tex = tex, .tex_uv = tex_uv, .handle = handle};

		deque_push_back(&video->gpu_encoder_avail_queue, &frame, sizeof(frame));
	}

	if (os_sem_init(&video->gpu_encode_semaphore, 0) != 0)
		return false;
	if (os_event_init(&video->gpu_encode_inactive, OS_EVENT_TYPE_MANUAL) != 0)
		return false;
	if (pthread_create(&video->gpu_encode_thread, NULL, gpu_encode_thread, video) != 0)
		return false;

	os_event_signal(video->gpu_encode_inactive);

	video->gpu_encode_thread_initialized = true;
	return true;
}

void stop_gpu_encoding_thread(struct obs_core_video_mix *video)
{
	if (video->gpu_encode_thread_initialized) {
		os_atomic_set_bool(&video->gpu_encode_stop, true);
		os_sem_post(video->gpu_encode_semaphore);
		pthread_join(video->gpu_encode_thread, NULL);
		video->gpu_encode_thread_initialized = false;
	}
}

void free_gpu_encoding(struct obs_core_video_mix *video)
{
#ifdef __ANDROID__
	android_reset_early_divisor(video);
	if (video->android_rgb_slots) {
		blog(LOG_INFO, "Android RGB: %ux%u encoder pool used %zu/%d slots", video->ovi.output_width,
		     video->ovi.output_height, video->android_rgb_slots, NUM_ENCODE_TEXTURES);
		blog(LOG_INFO,
		     "Android RGB stats (%ux%u): high_water=%zu grows=%llu dup=%llu borrow=%llu zcopy=%llu ring_exh=%llu exchange=%llu copy=%llu scaled=%llu early_div_skip=%llu",
		     video->ovi.output_width, video->ovi.output_height, video->android_rgb_stats.pool_high_water,
		     (unsigned long long)video->android_rgb_stats.pool_grows,
		     (unsigned long long)video->android_rgb_stats.queue_duplicates,
		     (unsigned long long)video->android_rgb_stats.canvas_borrows,
		     (unsigned long long)video->android_rgb_stats.canvas_zero_copies,
		     (unsigned long long)video->android_rgb_stats.canvas_ring_exhausted,
		     (unsigned long long)video->android_rgb_stats.target_exchanges,
		     (unsigned long long)video->android_rgb_stats.texture_copies,
		     (unsigned long long)video->android_rgb_stats.scaled_renders,
		     (unsigned long long)video->android_rgb_stats.divisor_skips_early);
		video->android_rgb_slots = 0;
	}
#endif
	if (video->gpu_encode_semaphore) {
		os_sem_destroy(video->gpu_encode_semaphore);
		video->gpu_encode_semaphore = NULL;
	}
	if (video->gpu_encode_inactive) {
		os_event_destroy(video->gpu_encode_inactive);
		video->gpu_encode_inactive = NULL;
	}

#define free_deque(x)                                                            \
	do {                                                                     \
		while (x.size) {                                                 \
			struct obs_tex_frame frame;                              \
			deque_pop_front(&x, &frame, sizeof(frame));              \
			android_release_frame_fences(&frame);                    \
			gs_texture_destroy(frame.tex);                           \
			gs_texture_destroy(frame.tex_uv);                        \
		}                                                                \
		deque_free(&x);                                                  \
	} while (false)

	free_deque(video->gpu_encoder_queue);
	free_deque(video->gpu_encoder_avail_queue);
#undef free_deque
}
