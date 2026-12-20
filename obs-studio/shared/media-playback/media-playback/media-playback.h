/*
 * Copyright (c) 2023 Lain Bailey <lain@obsproject.com>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#pragma once

#include <obs.h>

struct media_playback;
typedef struct media_playback media_playback_t;

typedef void (*mp_video_cb)(void *opaque, struct obs_source_frame *frame);
typedef void (*mp_audio_cb)(void *opaque, struct obs_source_audio *audio);
typedef void (*mp_stop_cb)(void *opaque);
#ifdef __ANDROID__
typedef void *(*mp_android_window_cb)(void *opaque, int width, int height, int32_t dataspace);
typedef void (*mp_android_release_window_cb)(void *opaque);
typedef void (*mp_android_gpu_video_cb)(void *opaque, uint32_t width, uint32_t height,
					enum video_colorspace space, enum video_range_type range,
					enum video_trc trc, bool is_bt2020, bool high_bit_depth,
					uint16_t max_luminance, bool preload);
typedef void (*mp_android_gpu_error_cb)(void *opaque);
#endif

struct mp_media_info {
	void *opaque;

	mp_video_cb v_cb;
	mp_video_cb v_preload_cb;
	mp_video_cb v_seek_cb;
	mp_audio_cb a_cb;
	mp_stop_cb stop_cb;
#ifdef __ANDROID__
	mp_android_window_cb acquire_native_window;
	mp_android_release_window_cb release_native_window;
	mp_android_gpu_video_cb v_gpu_cb;
	mp_android_gpu_error_cb v_gpu_fail_cb;
#endif

	const char *path;
	const char *format;
	char *ffmpeg_options;
	int buffering;
	int speed;
	enum video_range_type force_range;
	bool is_linear_alpha;
	bool hardware_decoding;
	bool is_local_file;
	bool reconnecting;
	bool request_preload;
	bool full_decode;
	/* Playlist item mode (threaded, non-cached playback only): on natural
	 * non-looping EOF, park the media at its final timestamp/frame and notify
	 * stop_cb once without resetting, rewinding, preloading the first frame,
	 * or emitting audio. The caller owns advancing/ending and destroys the
	 * media to restart it. Default false preserves the existing
	 * rewind-and-preload EOF behaviour for ffmpeg_source, cached/full_decode
	 * and looping playback. */
	bool hold_at_eof;
	/* Optional startup state for threaded (non-cached) playback, applied before
	 * the media worker thread starts so an initial seek/pause request cannot
	 * race the worker's startup reset. When initial_active is set, the caller
	 * must not also call media_playback_play()/seek()/play_pause() for the
	 * initial state. */
	bool initial_active;
	bool initial_paused;
	bool initial_seek;
	/* Decode forward from the demux keyframe and discard frames earlier than
	 * initial_seek_ms on the worker thread (used for paused/resumed reopen). */
	bool initial_seek_exact;
	int64_t initial_seek_ms;
};

extern media_playback_t *media_playback_create(const struct mp_media_info *info);
extern void media_playback_destroy(media_playback_t *mp);

extern void media_playback_play(media_playback_t *mp, bool looping, bool reconnecting);
extern void media_playback_play_pause(media_playback_t *mp, bool pause);
extern void media_playback_stop(media_playback_t *mp);
extern void media_playback_set_looping(media_playback_t *mp, bool looping);
extern void media_playback_set_is_linear_alpha(media_playback_t *mp, bool is_linear_alpha);
extern void media_playback_preload_frame(media_playback_t *mp);
extern int64_t media_playback_get_current_time(media_playback_t *mp);
extern void media_playback_seek(media_playback_t *mp, int64_t pos);
extern int64_t media_playback_get_frames(media_playback_t *mp);
extern int64_t media_playback_get_duration(media_playback_t *mp);
extern bool media_playback_has_video(media_playback_t *mp);
extern bool media_playback_has_audio(media_playback_t *mp);
