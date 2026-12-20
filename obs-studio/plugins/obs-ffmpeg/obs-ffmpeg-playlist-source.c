/* SPDX-License-Identifier: GPL-2.0-or-later */

#include <obs-module.h>
#include <util/darray.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h>

#include <media-playback/media-playback.h>

#ifdef __ANDROID__
#include <inttypes.h>
#include <obs-android.h>
#include <graphics/graphics.h>
#include "android-gpu-surface.h"
#endif

#include "obs-ffmpeg-playlist-logic.h"

#include <stdlib.h>
#include <string.h>

#define PL_LOG(level, fmt, ...) blog(level, "[Media Playlist '%s']: " fmt, obs_source_get_name(s->source), ##__VA_ARGS__)

#define S_PLAYLIST "playlist"
#define S_LOOP "loop"
#define S_SHUFFLE "shuffle"
#define S_BEHAVIOR "playback_behavior"
#define S_HW_DECODE "hw_decode"
#define S_CLEAR_ON_END "clear_on_media_end"

#define S_BEHAVIOR_STOP_RESTART "stop_restart"
#define S_BEHAVIOR_PAUSE_UNPAUSE "pause_unpause"
#define S_BEHAVIOR_ALWAYS_PLAY "always_play"

#define T_(text) obs_module_text(text)

enum pl_behavior {
	PL_BEHAVIOR_STOP_RESTART = 0,
	PL_BEHAVIOR_PAUSE_UNPAUSE = 1,
	PL_BEHAVIOR_ALWAYS_PLAY = 2,
};

struct ffmpeg_playlist_source {
	obs_source_t *source;
	pthread_mutex_t mutex;
	pthread_mutex_t op_mutex;

	media_playback_t *media;
	DARRAY(char *) items;
	struct ff_playlist_order order;

	enum pl_behavior behavior;
	bool loop;
	bool shuffle;
	bool hw_decode;
	bool clear_on_end;

	enum obs_media_state state;
	volatile bool advance_pending;
	volatile bool item_decoded_any;
	size_t consecutive_failures;

#ifdef __ANDROID__
	struct android_gpu_surface gpu;
	pthread_mutex_t gpu_mx;
	volatile long gpu_active;
	volatile long gpu_surface_disabled;
	volatile long gpu_fallback_pending;
	volatile bool gpu_reopening;
	volatile bool gpu_attempt_closing;
	volatile long cpu_width;
	volatile long cpu_height;
	uint64_t gpu_attempt_seq;
	uint64_t gpu_fallback_seq;
	size_t gpu_attempt_item;
	bool gpu_attempt_surface_requested;
	bool gpu_success_logged;
	bool gpu_failure_logged;
	volatile bool gpu_cpu_fallback_log_pending;
	const char *gpu_fallback_reason;
#endif
};

static const char *const media_extensions[] = {
	".mp4", ".m4v", ".mkv", ".mov", ".ts",  ".m2ts", ".flv", ".webm", ".avi",  ".wmv", ".mpg", ".mpeg",
	".mp3", ".aac", ".m4a", ".wav", ".flac", ".ogg", ".opus", ".wma", ".aiff", ".mka",
};

static bool has_media_extension(const char *name)
{
	if (!name)
		return false;
	const char *dot = strrchr(name, '.');
	if (!dot)
		return false;
	for (size_t i = 0; i < sizeof(media_extensions) / sizeof(media_extensions[0]); ++i) {
		if (astrcmpi(dot, media_extensions[i]) == 0)
			return true;
	}
	return false;
}

static int cmp_cstr(const void *a, const void *b)
{
	const char *sa = *(const char *const *)a;
	const char *sb = *(const char *const *)b;
	return strcmp(sa ? sa : "", sb ? sb : "");
}

static void clear_items(struct ffmpeg_playlist_source *s)
{
	for (size_t i = 0; i < s->items.num; ++i)
		bfree(s->items.array[i]);
	da_free(s->items);
}

#ifdef __ANDROID__
struct saf_dir_entry {
	char *name;
	char *uri;
};

struct saf_dir_collect {
	DARRAY(struct saf_dir_entry) entries;
};

static int cmp_saf_entry(const void *a, const void *b)
{
	const struct saf_dir_entry *ea = a;
	const struct saf_dir_entry *eb = b;
	return strcmp(ea->name ? ea->name : "", eb->name ? eb->name : "");
}

static void on_saf_dir_entry(const char *display_name, const char *uri, void *opaque)
{
	struct saf_dir_collect *col = opaque;
	if (!col || !display_name || !uri || !*uri)
		return;
	if (!has_media_extension(display_name))
		return;
	struct saf_dir_entry ent = {
		.name = bstrdup(display_name),
		.uri = bstrdup(uri),
	};
	da_push_back(col->entries, &ent);
}
#endif

static void add_path_or_dir(struct ffmpeg_playlist_source *s, const char *path)
{
	if (!path || !*path)
		return;

#ifdef __ANDROID__
	if (strncmp(path, "content://", 10) == 0) {
		struct saf_dir_collect col;
		da_init(col.entries);
		if (obs_android_storage_list(path, on_saf_dir_entry, &col)) {
			if (col.entries.num > 1)
				qsort(col.entries.array, col.entries.num, sizeof(struct saf_dir_entry), cmp_saf_entry);
			for (size_t i = 0; i < col.entries.num; ++i) {
				bfree(col.entries.array[i].name);
				da_push_back(s->items, &col.entries.array[i].uri);
			}
			da_free(col.entries);
			return;
		}
		da_free(col.entries);
	}
#endif

	os_dir_t *dir = os_opendir(path);
	if (!dir) {
		char *copy = bstrdup(path);
		da_push_back(s->items, &copy);
		return;
	}

	DARRAY(char *) dir_files;
	da_init(dir_files);
	struct os_dirent *ent;
	while ((ent = os_readdir(dir)) != NULL) {
		if (ent->directory || ent->d_name[0] == '.')
			continue;
		if (!has_media_extension(ent->d_name))
			continue;
		struct dstr full = {0};
		dstr_copy(&full, path);
		if (full.len > 0 && full.array[full.len - 1] != '/' && full.array[full.len - 1] != '\\')
			dstr_cat_ch(&full, '/');
		dstr_cat(&full, ent->d_name);
		da_push_back(dir_files, &full.array);
	}
	os_closedir(dir);

	if (dir_files.num > 1)
		qsort(dir_files.array, dir_files.num, sizeof(char *), cmp_cstr);
	for (size_t i = 0; i < dir_files.num; ++i)
		da_push_back(s->items, &dir_files.array[i]);
	da_free(dir_files);
}

static void set_state_locked(struct ffmpeg_playlist_source *s, enum obs_media_state state)
{
	s->state = state;
}

static void destroy_media_unlocked(media_playback_t *mp)
{
	if (mp)
		media_playback_destroy(mp);
}

#ifdef __ANDROID__
static void playlist_destroy_gpu_surface(struct ffmpeg_playlist_source *s)
{
	os_atomic_set_long(&s->gpu_active, 0);
	android_gpu_surface_destroy(&s->gpu, &s->gpu_mx);
	pthread_mutex_lock(&s->gpu_mx);
	os_atomic_set_bool(&s->gpu_attempt_closing, true);
	os_atomic_set_long(&s->gpu_fallback_pending, 0);
	os_atomic_set_bool(&s->gpu_cpu_fallback_log_pending, false);
	s->gpu_attempt_surface_requested = false;
	s->gpu.cleared = true;
	s->gpu_fallback_reason = NULL;
	os_atomic_set_long(&s->cpu_width, 0);
	os_atomic_set_long(&s->cpu_height, 0);
	pthread_mutex_unlock(&s->gpu_mx);
}

static void playlist_clear_output(struct ffmpeg_playlist_source *s)
{
	playlist_destroy_gpu_surface(s);
	obs_source_output_video(s->source, NULL);
}

static void playlist_begin_closing_gpu(struct ffmpeg_playlist_source *s)
{
	pthread_mutex_lock(&s->gpu_mx);
	os_atomic_set_bool(&s->gpu_attempt_closing, true);
	os_atomic_set_long(&s->gpu_active, 0);
	pthread_mutex_unlock(&s->gpu_mx);
}

static void playlist_finish_stop_gpu(struct ffmpeg_playlist_source *s, bool clear_frame)
{
	os_atomic_set_bool(&s->gpu_attempt_closing, true);
	os_atomic_set_long(&s->gpu_fallback_pending, 0);
	os_atomic_set_bool(&s->gpu_reopening, false);
	if (clear_frame) {
		playlist_destroy_gpu_surface(s);
	} else {
		pthread_mutex_lock(&s->gpu_mx);
		android_gpu_surface_release_window_locked(&s->gpu);
		s->gpu.width = 0;
		s->gpu.height = 0;
		s->gpu_fallback_reason = NULL;
		pthread_mutex_unlock(&s->gpu_mx);
	}
	pthread_mutex_lock(&s->gpu_mx);
	s->gpu_attempt_surface_requested = false;
	pthread_mutex_unlock(&s->gpu_mx);
}

/* Start of a new item attempt: release the old reader/window but keep a valid
 * rendered frame (if any) until the new item produces its first video frame or
 * an explicit clear. Also give the new item its own Surface try. */
static void playlist_prepare_new_item_gpu(struct ffmpeg_playlist_source *s)
{
	pthread_mutex_lock(&s->gpu_mx);
	android_gpu_surface_release_window_locked(&s->gpu);
	s->gpu.width = 0;
	s->gpu.height = 0;
	os_atomic_set_bool(&s->gpu_attempt_closing, true);
	os_atomic_set_bool(&s->gpu_cpu_fallback_log_pending, false);
	s->gpu_attempt_surface_requested = false;
	s->gpu_fallback_reason = NULL;
	os_atomic_set_long(&s->gpu_surface_disabled, 0);
	os_atomic_set_long(&s->gpu_active, 0);
	os_atomic_set_long(&s->gpu_fallback_pending, 0);
	pthread_mutex_unlock(&s->gpu_mx);
}
#else
static void playlist_clear_output(struct ffmpeg_playlist_source *s)
{
	obs_source_output_video(s->source, NULL);
}

static void playlist_begin_closing_gpu(struct ffmpeg_playlist_source *s)
{
	UNUSED_PARAMETER(s);
}

static void playlist_finish_stop_gpu(struct ffmpeg_playlist_source *s, bool clear_frame)
{
	UNUSED_PARAMETER(s);
	UNUSED_PARAMETER(clear_frame);
}
#endif

static void stop_current_media_locked(struct ffmpeg_playlist_source *s, bool clear_frame,
				      enum obs_media_state new_state)
{
	os_atomic_set_bool(&s->advance_pending, false);
	playlist_begin_closing_gpu(s);
	pthread_mutex_lock(&s->mutex);
	media_playback_t *old = s->media;
	s->media = NULL;
	set_state_locked(s, new_state);
	pthread_mutex_unlock(&s->mutex);

	/* Join the old decoder before releasing its reader/hardware buffers. */
	destroy_media_unlocked(old);
	/* Clear again after old decoder thread has fully joined so a late stop_cb cannot re-trigger tick. */
	os_atomic_set_bool(&s->advance_pending, false);
	playlist_finish_stop_gpu(s, clear_frame);
	if (clear_frame)
		obs_source_output_video(s->source, NULL);
}

static void stop_current_media(struct ffmpeg_playlist_source *s, bool clear_frame, enum obs_media_state new_state)
{
	pthread_mutex_lock(&s->op_mutex);
	stop_current_media_locked(s, clear_frame, new_state);
	pthread_mutex_unlock(&s->op_mutex);
}

static void on_video_frame(void *opaque, struct obs_source_frame *frame)
{
	struct ffmpeg_playlist_source *s = opaque;
	os_atomic_set_bool(&s->item_decoded_any, true);
#ifdef __ANDROID__
	if (frame) {
		os_atomic_set_long(&s->cpu_width, (long)frame->width);
		os_atomic_set_long(&s->cpu_height, (long)frame->height);
	}
	if (os_atomic_load_bool(&s->gpu_cpu_fallback_log_pending)) {
		bool log_fallback = false;
		size_t item = 0;
		pthread_mutex_lock(&s->gpu_mx);
		if (os_atomic_load_bool(&s->gpu_cpu_fallback_log_pending) &&
		    !os_atomic_load_bool(&s->gpu_attempt_closing)) {
			os_atomic_set_bool(&s->gpu_cpu_fallback_log_pending, false);
			log_fallback = true;
			item = s->gpu_attempt_item;
		}
		pthread_mutex_unlock(&s->gpu_mx);
		if (log_fallback)
			PL_LOG(LOG_INFO,
			       "Android playlist item %zu: decoding video on CPU/non-Surface path after Surface request",
			       item + 1);
	}
#endif
	obs_source_output_video(s->source, frame);
}

static void on_audio_frame(void *opaque, struct obs_source_audio *audio)
{
	struct ffmpeg_playlist_source *s = opaque;
	os_atomic_set_bool(&s->item_decoded_any, true);
	obs_source_output_audio(s->source, audio);
}

static void on_media_stopped(void *opaque)
{
	struct ffmpeg_playlist_source *s = opaque;
#ifdef __ANDROID__
	if (os_atomic_load_bool(&s->gpu_reopening) || os_atomic_load_bool(&s->gpu_attempt_closing))
		return;
#endif
	/* Never call media_playback_destroy() from inside the decoder thread callback. */
	os_atomic_set_bool(&s->advance_pending, true);
}

static bool is_local_media_path(const char *path)
{
	if (!path)
		return true;
	if (!strstr(path, "://"))
		return true;
	if (strncmp(path, "file://", 7) == 0 || strncmp(path, "content://", 10) == 0)
		return true;
	return false;
}

#ifdef __ANDROID__
static void *acquire_playlist_native_window(void *opaque, int width, int height, int32_t dataspace)
{
	struct ffmpeg_playlist_source *s = opaque;
	const int w = width > 0 ? width : 1920;
	const int h = height > 0 ? height : 1080;
	int status = 0;

	pthread_mutex_lock(&s->gpu_mx);
	if (!s->gpu_attempt_surface_requested || os_atomic_load_bool(&s->gpu_attempt_closing) ||
	    os_atomic_load_long(&s->gpu_surface_disabled)) {
		pthread_mutex_unlock(&s->gpu_mx);
		return NULL;
	}
	const enum android_gpu_window_result res =
		android_gpu_surface_acquire_window_locked(&s->gpu, width, height, dataspace, &status);
	ANativeWindow *win = (res == ANDROID_GPU_WINDOW_OK) ? s->gpu.window : NULL;
	const size_t item = s->gpu_attempt_item;
	pthread_mutex_unlock(&s->gpu_mx);

	if (res == ANDROID_GPU_WINDOW_READER_FAILED)
		PL_LOG(LOG_WARNING, "Android playlist item %zu: AImageReader_newWithUsage(%dx%d) failed (%d)",
		       item + 1, w, h, status);
	else if (res == ANDROID_GPU_WINDOW_GET_WINDOW_FAILED)
		PL_LOG(LOG_WARNING, "Android playlist item %zu: AImageReader_getWindow failed", item + 1);
	return win;
}

static void release_playlist_native_window(void *opaque)
{
	struct ffmpeg_playlist_source *s = opaque;

	pthread_mutex_lock(&s->gpu_mx);
	const bool log_fallback = !os_atomic_load_bool(&s->gpu_attempt_closing);
	const size_t item = s->gpu_attempt_item;
	os_atomic_set_bool(&s->gpu_cpu_fallback_log_pending, false);
	android_gpu_surface_release_window_locked(&s->gpu);
	pthread_mutex_unlock(&s->gpu_mx);

	if (log_fallback)
		PL_LOG(LOG_WARNING,
		       "Android playlist item %zu: MediaCodec Surface decoder open failed; continuing on CPU decode",
		       item + 1);
}

static void on_playlist_gpu_fail(void *opaque)
{
	struct ffmpeg_playlist_source *s = opaque;
	if (os_atomic_load_bool(&s->gpu_attempt_closing))
		return;
	pthread_mutex_lock(&s->gpu_mx);
	if (!os_atomic_load_bool(&s->gpu_attempt_closing)) {
		s->gpu_fallback_reason = "MediaCodec Surface output unusable";
		s->gpu_fallback_seq = s->gpu_attempt_seq;
		os_atomic_set_long(&s->gpu_surface_disabled, 1);
		os_atomic_set_long(&s->gpu_active, 0);
		os_atomic_set_long(&s->gpu_fallback_pending, 1);
	}
	pthread_mutex_unlock(&s->gpu_mx);
}

static void on_playlist_gpu_frame(void *opaque, uint32_t width, uint32_t height, enum video_colorspace space,
				  enum video_range_type range, enum video_trc trc, bool is_bt2020, bool high_bit_depth,
				  uint16_t max_luminance, bool preload)
{
	struct ffmpeg_playlist_source *s = opaque;
	UNUSED_PARAMETER(preload);

	if (os_atomic_load_bool(&s->gpu_attempt_closing))
		return;

	const uint64_t now_ns = os_gettime_ns();
	pthread_mutex_lock(&s->gpu_mx);
	if (!os_atomic_load_bool(&s->gpu_attempt_closing) && s->gpu_attempt_surface_requested) {
		android_gpu_surface_note_frame_locked(&s->gpu, width, height, space, range, trc, is_bt2020,
						      high_bit_depth, max_luminance, now_ns);
		os_atomic_set_bool(&s->gpu_cpu_fallback_log_pending, false);
		os_atomic_set_long(&s->gpu_active, 1);
		os_atomic_set_long(&s->cpu_width, 0);
		os_atomic_set_long(&s->cpu_height, 0);
		os_atomic_set_bool(&s->item_decoded_any, true);
	}
	pthread_mutex_unlock(&s->gpu_mx);
}

static bool playlist_gpu_needs_cpu_video(struct ffmpeg_playlist_source *s)
{
	if (android_gpu_surface_source_has_async_filter(s->source))
		return true;
	return obs_source_get_deinterlace_mode(s->source) != OBS_DEINTERLACE_MODE_DISABLE;
}
#endif

static bool playlist_open_media(struct ffmpeg_playlist_source *s, const char *path, size_t idx, bool hw,
				bool allow_surface, bool start_paused, int64_t seek_ms, bool exact_seek,
				bool reset_decoded)
{
	if (!path)
		return false;
	os_atomic_set_bool(&s->advance_pending, false);

#ifdef __ANDROID__
	bool use_surface = false;
	const char *cpu_reason = NULL;
	if (allow_surface) {
		if (!hw)
			cpu_reason = "hw_decode disabled";
		else if (os_atomic_load_long(&s->gpu_surface_disabled))
			cpu_reason = "Surface disabled after failure";
		else if (!android_gpu_surface_host_supported())
			cpu_reason = "Surface interop unsupported";
		else if (android_gpu_surface_source_has_async_filter(s->source))
			cpu_reason = "async video filter active";
		else if (obs_source_get_deinterlace_mode(s->source) != OBS_DEINTERLACE_MODE_DISABLE)
			cpu_reason = "deinterlace enabled";
		else
			use_surface = true;
	}
	pthread_mutex_lock(&s->gpu_mx);
	os_atomic_set_bool(&s->gpu_attempt_closing, false);
	s->gpu_attempt_seq++;
	s->gpu_attempt_item = idx;
	s->gpu_attempt_surface_requested = use_surface;
	s->gpu_fallback_seq = 0;
	s->gpu_success_logged = false;
	s->gpu_failure_logged = false;
	s->gpu_cpu_fallback_log_pending = use_surface;
	s->gpu_fallback_reason = NULL;
	os_atomic_set_long(&s->gpu_active, 0);
	os_atomic_set_long(&s->gpu_fallback_pending, 0);
	os_atomic_set_long(&s->cpu_width, 0);
	os_atomic_set_long(&s->cpu_height, 0);
	pthread_mutex_unlock(&s->gpu_mx);
	if (cpu_reason)
		PL_LOG(LOG_INFO, "Android playlist item %zu: CPU video path (%s)", idx + 1, cpu_reason);
#else
	UNUSED_PARAMETER(idx);
	UNUSED_PARAMETER(allow_surface);
#endif
	if (reset_decoded)
		os_atomic_set_bool(&s->item_decoded_any, false);

	struct mp_media_info info = {0};
	info.opaque = s;
	info.v_cb = on_video_frame;
	info.v_preload_cb = on_video_frame;
	info.v_seek_cb = on_video_frame;
	info.a_cb = on_audio_frame;
	info.stop_cb = on_media_stopped;
#ifdef __ANDROID__
	if (use_surface) {
		info.acquire_native_window = acquire_playlist_native_window;
		info.release_native_window = release_playlist_native_window;
		info.v_gpu_cb = on_playlist_gpu_frame;
		info.v_gpu_fail_cb = on_playlist_gpu_fail;
	}
#endif
	info.path = path;
	info.buffering = 2 * 1024 * 1024;
	info.speed = 100;
	info.force_range = VIDEO_RANGE_DEFAULT;
	info.hardware_decoding = hw;
	info.is_local_file = is_local_media_path(path);
	/* Playlist items are owned by the playlist: at natural EOF stop at the final
	 * timestamp/frame and notify once so playlist_tick can advance, wrap or end,
	 * instead of rewinding and preloading the first frame while still PLAYING. */
	info.hold_at_eof = true;
	/* Individual items never loop internally; playlist handles looping across items.
	 * Pass the complete startup state before the media thread starts: the worker's
	 * initial reset then runs with the requested active/paused/seek state already
	 * owned, instead of racing post-create play/seek/play_pause calls. A paused open
	 * queues a seek even at 0 ms so the first frame is emitted through the paused
	 * preload path at the reopened position. */
	info.initial_active = true;
	info.initial_paused = start_paused;
	info.initial_seek = start_paused || seek_ms > 0;
	info.initial_seek_exact = exact_seek;
	info.initial_seek_ms = seek_ms > 0 ? seek_ms : 0;

	media_playback_t *mp = media_playback_create(&info);
	if (!mp) {
		PL_LOG(LOG_WARNING, "Failed to open playlist item '%s'", path);
		/* Defer failure counting & advancement to playlist_tick. */
		os_atomic_set_bool(&s->advance_pending, true);
		return false;
	}

	pthread_mutex_lock(&s->mutex);
	s->media = mp;
	set_state_locked(s, start_paused ? OBS_MEDIA_STATE_PAUSED : OBS_MEDIA_STATE_PLAYING);
	pthread_mutex_unlock(&s->mutex);
	return true;
}

/* Caller must hold s->op_mutex. Signals must be emitted after unlocking it. */
static bool start_current_item_locked(struct ffmpeg_playlist_source *s, bool start_paused)
{
	os_atomic_set_bool(&s->advance_pending, false);

	playlist_begin_closing_gpu(s);

	pthread_mutex_lock(&s->mutex);
	media_playback_t *old = s->media;
	s->media = NULL;
	const size_t idx = ff_playlist_order_current(&s->order);
	char *path = (idx != SIZE_MAX && idx < s->items.num) ? bstrdup(s->items.array[idx]) : NULL;
	const bool hw = s->hw_decode;
	pthread_mutex_unlock(&s->mutex);

	/* Join old decoder first, then release its reader while preserving a valid held frame. */
	destroy_media_unlocked(old);
	os_atomic_set_bool(&s->advance_pending, false);
#ifdef __ANDROID__
	os_atomic_set_bool(&s->gpu_reopening, false);
	playlist_prepare_new_item_gpu(s);
#endif

	if (!path) {
		pthread_mutex_lock(&s->mutex);
		set_state_locked(s, OBS_MEDIA_STATE_STOPPED);
		pthread_mutex_unlock(&s->mutex);
		if (s->clear_on_end)
			playlist_clear_output(s);
		return false;
	}

	const bool ok = playlist_open_media(s, path, idx, hw, true, start_paused, 0, false, true);
	bfree(path);
	return ok;
}

#ifdef __ANDROID__
static void reopen_current_item_cpu(struct ffmpeg_playlist_source *s, const char *reason, bool permanent,
				    uint64_t expected_seq)
{
	if (!reason || !*reason)
		reason = "Surface unavailable";
	if (!expected_seq)
		return;

	pthread_mutex_lock(&s->op_mutex);
	pthread_mutex_lock(&s->mutex);
	media_playback_t *old = s->media;
	const enum obs_media_state prev_state = s->state;
	const bool should_start = prev_state == OBS_MEDIA_STATE_PLAYING || prev_state == OBS_MEDIA_STATE_PAUSED;
	if (!old || !should_start) {
		pthread_mutex_lock(&s->gpu_mx);
		if (s->gpu_attempt_seq == expected_seq)
			os_atomic_set_long(&s->gpu_fallback_pending, 0);
		pthread_mutex_unlock(&s->gpu_mx);
		pthread_mutex_unlock(&s->mutex);
		pthread_mutex_unlock(&s->op_mutex);
		return;
	}

	pthread_mutex_lock(&s->gpu_mx);
	if (s->gpu_attempt_seq != expected_seq) {
		pthread_mutex_unlock(&s->gpu_mx);
		pthread_mutex_unlock(&s->mutex);
		pthread_mutex_unlock(&s->op_mutex);
		return;
	}
	if (permanent)
		os_atomic_set_long(&s->gpu_surface_disabled, 1);
	os_atomic_set_long(&s->gpu_fallback_pending, 0);
	os_atomic_set_bool(&s->gpu_attempt_closing, true);
	os_atomic_set_long(&s->gpu_active, 0);
	/* Reopen the actually active item for this attempt, not a later order position. */
	const size_t idx = s->gpu_attempt_item;
	char *path = (idx != SIZE_MAX && idx < s->items.num) ? bstrdup(s->items.array[idx]) : NULL;
	const bool hw = s->hw_decode;
	pthread_mutex_unlock(&s->gpu_mx);

	s->media = NULL;
	pthread_mutex_unlock(&s->mutex);

	if (!path) {
		destroy_media_unlocked(old);
		os_atomic_set_bool(&s->advance_pending, false);
		playlist_destroy_gpu_surface(s);
		pthread_mutex_lock(&s->mutex);
		set_state_locked(s, OBS_MEDIA_STATE_STOPPED);
		pthread_mutex_unlock(&s->mutex);
		pthread_mutex_unlock(&s->op_mutex);
		return;
	}

	const bool was_paused = prev_state == OBS_MEDIA_STATE_PAUSED;
	const bool old_stopped = os_atomic_load_bool(&s->advance_pending);
	const int64_t pos_ms = (!old_stopped && is_local_media_path(path)) ? media_playback_get_current_time(old) : 0;

	bool keep_gpu_tex = false;
	pthread_mutex_lock(&s->gpu_mx);
	keep_gpu_tex = !s->gpu.cleared && s->gpu.image && s->gpu.tex_width > 0 && s->gpu.tex_height > 0;
	pthread_mutex_unlock(&s->gpu_mx);

	os_atomic_set_bool(&s->gpu_reopening, true);
	destroy_media_unlocked(old);
	os_atomic_set_bool(&s->gpu_reopening, false);
	os_atomic_set_bool(&s->advance_pending, false);

	if (keep_gpu_tex) {
		pthread_mutex_lock(&s->gpu_mx);
		android_gpu_surface_release_window_locked(&s->gpu);
		s->gpu.width = 0;
		s->gpu.height = 0;
		s->gpu_fallback_reason = NULL;
		pthread_mutex_unlock(&s->gpu_mx);
	} else {
		playlist_destroy_gpu_surface(s);
	}

	PL_LOG(LOG_WARNING,
	       "Android playlist item %zu: %s; reopening on CPU decode at %" PRId64 " ms (%s)", idx + 1,
	       reason, pos_ms, was_paused ? "paused" : "playing");

	/* Start a new async generation only after the old decoder has joined, so
	 * frames/caches from an earlier CPU pass can never be mistaken for the
	 * reopened CPU frame. The retained Surface 2D texture keeps covering the
	 * output until obs_source_async_frame_drawable() confirms the new CPU frame
	 * survived the active filter/deinterlace path. */
	obs_source_output_video(s->source, NULL);

	const bool ok = playlist_open_media(s, path, idx, hw, false, was_paused, pos_ms, true, false);
	bfree(path);
	if (!ok) {
		/* playlist_open_media already scheduled failure counting/advance via advance_pending. */
		os_atomic_set_bool(&s->item_decoded_any, false);
		pthread_mutex_lock(&s->mutex);
		if (!s->media)
			set_state_locked(s, OBS_MEDIA_STATE_ERROR);
		pthread_mutex_unlock(&s->mutex);
	}
	pthread_mutex_unlock(&s->op_mutex);
}
#endif

/* Caller must hold s->op_mutex. */
static bool playlist_advance_locked(struct ffmpeg_playlist_source *s, bool manual, bool *out_ended)
{
	pthread_mutex_lock(&s->mutex);
	const bool has_next = ff_playlist_order_next(&s->order, manual);
	pthread_mutex_unlock(&s->mutex);

	if (out_ended)
		*out_ended = false;
	if (has_next)
		return start_current_item_locked(s, false);

	stop_current_media_locked(s, s->clear_on_end, OBS_MEDIA_STATE_ENDED);
	if (out_ended)
		*out_ended = true;
	return false;
}

static void playlist_advance_on_eof(struct ffmpeg_playlist_source *s)
{
	pthread_mutex_lock(&s->op_mutex);
	if (!os_atomic_exchange_bool(&s->advance_pending, false)) {
		pthread_mutex_unlock(&s->op_mutex);
		return;
	}
#ifdef __ANDROID__
	if (os_atomic_load_long(&s->gpu_fallback_pending)) {
		os_atomic_set_bool(&s->advance_pending, true);
		pthread_mutex_unlock(&s->op_mutex);
		return;
	}
#endif

	const bool decoded = os_atomic_load_bool(&s->item_decoded_any);
	pthread_mutex_lock(&s->mutex);
	if (decoded)
		s->consecutive_failures = 0;
	else
		s->consecutive_failures++;
	const size_t item_count = s->items.num;
	const bool exhausted = item_count > 0 && s->consecutive_failures >= item_count;
	pthread_mutex_unlock(&s->mutex);

	bool ended = false;
	bool started = false;
	if (exhausted) {
		PL_LOG(LOG_WARNING, "All %zu playlist items failed to open; stopping playback", item_count);
		stop_current_media_locked(s, s->clear_on_end, OBS_MEDIA_STATE_ERROR);
	} else {
		started = playlist_advance_locked(s, false, &ended);
	}
	pthread_mutex_unlock(&s->op_mutex);
	if (started)
		obs_source_media_started(s->source);
	if (ended)
		obs_source_media_ended(s->source);
}

static const char *playlist_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return T_("FFmpegPlaylistSource");
}

static void playlist_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_bool(settings, S_LOOP, true);
	obs_data_set_default_bool(settings, S_SHUFFLE, false);
	obs_data_set_default_string(settings, S_BEHAVIOR, S_BEHAVIOR_STOP_RESTART);
#ifdef __ANDROID__
	obs_data_set_default_bool(settings, S_HW_DECODE, true);
#else
	obs_data_set_default_bool(settings, S_HW_DECODE, false);
#endif
	obs_data_set_default_bool(settings, S_CLEAR_ON_END, true);
}

static obs_properties_t *playlist_get_properties(void *unused)
{
	UNUSED_PARAMETER(unused);
	obs_properties_t *props = obs_properties_create();

	struct dstr filter = {0};
	dstr_copy(&filter, T_("MediaFileFilter.AllMediaFiles"));
	dstr_cat(&filter, " (*.mp4 *.m4v *.mkv *.mov *.ts *.flv *.webm *.avi *.mp3 *.aac *.m4a *.wav *.flac *.ogg *.opus);;");
	dstr_cat(&filter, T_("MediaFileFilter.AllFiles"));
	dstr_cat(&filter, " (*.*)");

	obs_properties_add_bool(props, S_LOOP, T_("Looping"));
	obs_properties_add_bool(props, S_SHUFFLE, T_("Shuffle"));

	obs_property_t *p = obs_properties_add_list(props, S_BEHAVIOR, T_("PlaybackBehavior"), OBS_COMBO_TYPE_LIST,
						    OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p, T_("PlaybackBehavior.StopRestart"), S_BEHAVIOR_STOP_RESTART);
	obs_property_list_add_string(p, T_("PlaybackBehavior.PauseUnpause"), S_BEHAVIOR_PAUSE_UNPAUSE);
	obs_property_list_add_string(p, T_("PlaybackBehavior.AlwaysPlay"), S_BEHAVIOR_ALWAYS_PLAY);

	obs_properties_add_editable_list(props, S_PLAYLIST, T_("Playlist"), OBS_EDITABLE_LIST_TYPE_FILES_AND_URLS,
					 filter.array, NULL);
	obs_properties_add_bool(props, S_HW_DECODE, T_("HardwareDecode"));
	obs_properties_add_bool(props, S_CLEAR_ON_END, T_("ClearOnMediaEnd"));

	dstr_free(&filter);
	return props;
}

static void playlist_update(void *data, obs_data_t *settings)
{
	struct ffmpeg_playlist_source *s = data;

	const bool loop = obs_data_get_bool(settings, S_LOOP);
	const bool shuffle = obs_data_get_bool(settings, S_SHUFFLE);
	const bool hw_decode = obs_data_get_bool(settings, S_HW_DECODE);
	const bool clear_on_end = obs_data_get_bool(settings, S_CLEAR_ON_END);
	const char *beh_str = obs_data_get_string(settings, S_BEHAVIOR);

	enum pl_behavior beh = PL_BEHAVIOR_STOP_RESTART;
	if (beh_str && strcmp(beh_str, S_BEHAVIOR_PAUSE_UNPAUSE) == 0)
		beh = PL_BEHAVIOR_PAUSE_UNPAUSE;
	else if (beh_str && strcmp(beh_str, S_BEHAVIOR_ALWAYS_PLAY) == 0)
		beh = PL_BEHAVIOR_ALWAYS_PLAY;

	pthread_mutex_lock(&s->op_mutex);
	stop_current_media_locked(s, false, OBS_MEDIA_STATE_STOPPED);
#ifdef __ANDROID__
	pthread_mutex_lock(&s->gpu_mx);
	os_atomic_set_long(&s->gpu_surface_disabled, 0);
	os_atomic_set_long(&s->gpu_fallback_pending, 0);
	s->gpu_fallback_reason = NULL;
	pthread_mutex_unlock(&s->gpu_mx);
#endif

	pthread_mutex_lock(&s->mutex);
	s->loop = loop;
	s->shuffle = shuffle;
	s->hw_decode = hw_decode;
	s->clear_on_end = clear_on_end;
	s->behavior = beh;
	s->consecutive_failures = 0;

	clear_items(s);
	obs_data_array_t *arr = obs_data_get_array(settings, S_PLAYLIST);
	if (arr) {
		const size_t count = obs_data_array_count(arr);
		for (size_t i = 0; i < count; ++i) {
			obs_data_t *item = obs_data_array_item(arr, i);
			if (!item)
				continue;
			const bool hidden = obs_data_get_bool(item, "hidden");
			const char *val = obs_data_get_string(item, "value");
			if (!hidden && val && *val)
				add_path_or_dir(s, val);
			obs_data_release(item);
		}
		obs_data_array_release(arr);
	}

	ff_playlist_order_reset(&s->order, s->items.num, s->loop, s->shuffle, os_gettime_ns());
	const bool has_items = s->items.num > 0;
	pthread_mutex_unlock(&s->mutex);

	bool started = false;
	if (has_items && (beh == PL_BEHAVIOR_ALWAYS_PLAY || obs_source_showing(s->source))) {
		started = start_current_item_locked(s, false);
	} else if (clear_on_end) {
		playlist_clear_output(s);
	}
	pthread_mutex_unlock(&s->op_mutex);
	if (started)
		obs_source_media_started(s->source);
}

static void *playlist_create(obs_data_t *settings, obs_source_t *source)
{
	struct ffmpeg_playlist_source *s = bzalloc(sizeof(*s));
	s->source = source;
	s->state = OBS_MEDIA_STATE_NONE;
	if (pthread_mutex_init(&s->mutex, NULL) != 0) {
		bfree(s);
		return NULL;
	}
	if (pthread_mutex_init(&s->op_mutex, NULL) != 0) {
		pthread_mutex_destroy(&s->mutex);
		bfree(s);
		return NULL;
	}
#ifdef __ANDROID__
	android_gpu_surface_init(&s->gpu);
	if (pthread_mutex_init(&s->gpu_mx, NULL) != 0) {
		pthread_mutex_destroy(&s->op_mutex);
		pthread_mutex_destroy(&s->mutex);
		bfree(s);
		return NULL;
	}
#endif
	playlist_update(s, settings);
	return s;
}

static void playlist_destroy(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	stop_current_media(s, false, OBS_MEDIA_STATE_STOPPED);
#ifdef __ANDROID__
	os_atomic_set_long(&s->gpu_active, 0);
	android_gpu_surface_destroy(&s->gpu, &s->gpu_mx);
	pthread_mutex_destroy(&s->gpu_mx);
#endif

	pthread_mutex_lock(&s->mutex);
	clear_items(s);
	ff_playlist_order_free(&s->order);
	pthread_mutex_unlock(&s->mutex);

	pthread_mutex_destroy(&s->op_mutex);
	pthread_mutex_destroy(&s->mutex);
	bfree(s);
}

static void playlist_tick(void *data, float seconds)
{
	UNUSED_PARAMETER(seconds);
	struct ffmpeg_playlist_source *s = data;
#ifdef __ANDROID__
	if (os_atomic_load_bool(&s->gpu_reopening))
		return;
	/* GPU fallback for the current attempt must win over a same-attempt EOF advance. */
	if (os_atomic_load_long(&s->gpu_fallback_pending)) {
		const char *reason = "Surface unavailable";
		uint64_t seq = 0;
		pthread_mutex_lock(&s->gpu_mx);
		if (os_atomic_load_long(&s->gpu_fallback_pending)) {
			if (s->gpu_fallback_reason)
				reason = s->gpu_fallback_reason;
			seq = s->gpu_fallback_seq;
		}
		pthread_mutex_unlock(&s->gpu_mx);
		if (seq)
			reopen_current_item_cpu(s, reason, true, seq);
		return;
	}
#endif
	if (os_atomic_load_bool(&s->advance_pending)) {
		playlist_advance_on_eof(s);
		return;
	}
#ifdef __ANDROID__
	if (os_atomic_load_long(&s->gpu_active) && playlist_gpu_needs_cpu_video(s)) {
		uint64_t seq = 0;
		pthread_mutex_lock(&s->gpu_mx);
		seq = s->gpu_attempt_seq;
		pthread_mutex_unlock(&s->gpu_mx);
		reopen_current_item_cpu(s, "Async video filter or deinterlace active", false, seq);
		return;
	}
	if (os_atomic_load_long(&s->gpu_active)) {
		const uint64_t now_ns = os_gettime_ns();
		bool drain_failed = false;
		int acq_status = 0;
		size_t item = 0;
		pthread_mutex_lock(&s->gpu_mx);
		if (android_gpu_surface_drain_hidden_locked(&s->gpu, now_ns, &acq_status) ==
		    ANDROID_GPU_DRAIN_ERROR) {
			drain_failed = true;
			item = s->gpu_attempt_item;
			s->gpu_fallback_reason = "hidden drain failed";
			s->gpu_fallback_seq = s->gpu_attempt_seq;
			os_atomic_set_long(&s->gpu_surface_disabled, 1);
			os_atomic_set_long(&s->gpu_active, 0);
			os_atomic_set_long(&s->gpu_fallback_pending, 1);
		}
		pthread_mutex_unlock(&s->gpu_mx);
		if (drain_failed) {
			PL_LOG(LOG_WARNING,
			       "Android playlist item %zu: AImageReader_acquireLatestImageAsync (hidden drain) failed (%d)",
			       item + 1, acq_status);
			return;
		}
	}
#endif
}

static void playlist_show(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	if (s->behavior == PL_BEHAVIOR_STOP_RESTART) {
		bool started = false;
		pthread_mutex_lock(&s->op_mutex);
		pthread_mutex_lock(&s->mutex);
		ff_playlist_order_reset(&s->order, s->items.num, s->loop, s->shuffle, os_gettime_ns());
		s->consecutive_failures = 0;
		const bool has_items = s->items.num > 0;
		pthread_mutex_unlock(&s->mutex);
		if (has_items)
			started = start_current_item_locked(s, false);
		pthread_mutex_unlock(&s->op_mutex);
		if (started)
			obs_source_media_started(s->source);
	} else if (s->behavior == PL_BEHAVIOR_PAUSE_UNPAUSE) {
		bool started = false;
		pthread_mutex_lock(&s->op_mutex);
		pthread_mutex_lock(&s->mutex);
		media_playback_t *mp = s->media;
		const bool has_items = s->items.num > 0;
		if (mp) {
			media_playback_play_pause(mp, false);
			set_state_locked(s, OBS_MEDIA_STATE_PLAYING);
		}
		pthread_mutex_unlock(&s->mutex);
		if (!mp && has_items)
			started = start_current_item_locked(s, false);
		pthread_mutex_unlock(&s->op_mutex);
		if (started)
			obs_source_media_started(s->source);
	}
}

static void playlist_hide(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	if (s->behavior == PL_BEHAVIOR_STOP_RESTART) {
		stop_current_media(s, s->clear_on_end, OBS_MEDIA_STATE_STOPPED);
	} else if (s->behavior == PL_BEHAVIOR_PAUSE_UNPAUSE) {
		pthread_mutex_lock(&s->mutex);
		if (s->media) {
			media_playback_play_pause(s->media, true);
			set_state_locked(s, OBS_MEDIA_STATE_PAUSED);
		}
		pthread_mutex_unlock(&s->mutex);
	}
}

static void playlist_play_pause(void *data, bool pause)
{
	struct ffmpeg_playlist_source *s = data;
	bool started = false;
	pthread_mutex_lock(&s->op_mutex);
	pthread_mutex_lock(&s->mutex);
	media_playback_t *mp = s->media;
	const bool has_items = s->items.num > 0;
	if (mp) {
		media_playback_play_pause(mp, pause);
		set_state_locked(s, pause ? OBS_MEDIA_STATE_PAUSED : OBS_MEDIA_STATE_PLAYING);
	}
	pthread_mutex_unlock(&s->mutex);

	if (!mp && !pause && has_items)
		started = start_current_item_locked(s, false);
	pthread_mutex_unlock(&s->op_mutex);
	if (started)
		obs_source_media_started(s->source);
}

static void playlist_restart(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	bool started = false;
	pthread_mutex_lock(&s->op_mutex);
	pthread_mutex_lock(&s->mutex);
	s->consecutive_failures = 0;
	ff_playlist_order_reset(&s->order, s->items.num, s->loop, s->shuffle, os_gettime_ns());
	const bool has_items = s->items.num > 0;
	pthread_mutex_unlock(&s->mutex);

	if (has_items)
		started = start_current_item_locked(s, false);
	pthread_mutex_unlock(&s->op_mutex);
	if (started)
		obs_source_media_started(s->source);
}

static void playlist_stop(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	stop_current_media(s, s->clear_on_end, OBS_MEDIA_STATE_STOPPED);
	obs_source_media_ended(s->source);
}

static void playlist_next(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	bool ended = false;
	pthread_mutex_lock(&s->op_mutex);
	pthread_mutex_lock(&s->mutex);
	s->consecutive_failures = 0;
	pthread_mutex_unlock(&s->mutex);
	const bool started = playlist_advance_locked(s, true, &ended);
	pthread_mutex_unlock(&s->op_mutex);
	if (started)
		obs_source_media_started(s->source);
	if (ended)
		obs_source_media_ended(s->source);
}

static void playlist_previous(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	bool started = false;
	pthread_mutex_lock(&s->op_mutex);
	pthread_mutex_lock(&s->mutex);
	s->consecutive_failures = 0;
	const bool ok = ff_playlist_order_prev(&s->order);
	pthread_mutex_unlock(&s->mutex);

	if (ok)
		started = start_current_item_locked(s, false);
	pthread_mutex_unlock(&s->op_mutex);
	if (started)
		obs_source_media_started(s->source);
}

static int64_t playlist_get_duration(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	int64_t dur = 0;
	pthread_mutex_lock(&s->mutex);
	if (s->media)
		dur = media_playback_get_duration(s->media) / 1000LL;
	pthread_mutex_unlock(&s->mutex);
	return dur;
}

static int64_t playlist_get_time(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	int64_t pos = 0;
	pthread_mutex_lock(&s->mutex);
	if (s->media)
		pos = media_playback_get_current_time(s->media);
	pthread_mutex_unlock(&s->mutex);
	return pos;
}

static void playlist_set_time(void *data, int64_t ms)
{
	struct ffmpeg_playlist_source *s = data;
	pthread_mutex_lock(&s->mutex);
	if (s->media)
		media_playback_seek(s->media, ms);
	pthread_mutex_unlock(&s->mutex);
}

static enum obs_media_state playlist_get_state(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	pthread_mutex_lock(&s->mutex);
	enum obs_media_state st = s->state;
	pthread_mutex_unlock(&s->mutex);
	return st;
}

#ifdef __ANDROID__
static uint32_t playlist_get_android_dim(struct ffmpeg_playlist_source *s, bool height)
{
	if (!os_atomic_load_long(&s->gpu_active)) {
		const uint32_t cpu_dim = (uint32_t)os_atomic_load_long(height ? &s->cpu_height : &s->cpu_width);
		if (cpu_dim)
			return cpu_dim;
		pthread_mutex_lock(&s->gpu_mx);
		const uint32_t held_dim = (!s->gpu.cleared && s->gpu.image)
						  ? (height ? s->gpu.tex_height : s->gpu.tex_width)
						  : 0;
		pthread_mutex_unlock(&s->gpu_mx);
		return held_dim;
	}

	pthread_mutex_lock(&s->gpu_mx);
	uint32_t d = s->gpu.cleared ? 0
				    : (height ? (s->gpu.tex_height ? s->gpu.tex_height : s->gpu.height)
					      : (s->gpu.tex_width ? s->gpu.tex_width : s->gpu.width));
	pthread_mutex_unlock(&s->gpu_mx);
	return d;
}

static uint32_t playlist_get_width(void *data)
{
	return playlist_get_android_dim(data, false);
}

static uint32_t playlist_get_height(void *data)
{
	return playlist_get_android_dim(data, true);
}

static void playlist_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct ffmpeg_playlist_source *s = data;
	const uint64_t now_ns = os_gettime_ns();
	if (!os_atomic_load_long(&s->gpu_active)) {
		const bool cpu_drawable = obs_source_async_frame_drawable(s->source);
		if (!cpu_drawable) {
			/* CPU frame is not actually drawable yet (e.g. a paused async
			 * delay filter or deinterlace waiting for a previous frame).
			 * Keep presenting the last displayed Surface 2D texture. */
			pthread_mutex_lock(&s->gpu_mx);
			gs_texture_t *held = (!s->gpu.cleared && s->gpu.image) ? s->gpu.image : NULL;
			const uint32_t held_w = s->gpu.tex_width;
			const uint32_t held_h = s->gpu.tex_height;
			const enum gs_color_space held_cs = s->gpu.color_space;
			pthread_mutex_unlock(&s->gpu_mx);
			if (held && held_w && held_h)
				android_gpu_surface_draw_texture(held, held_w, held_h, held_cs);
			return;
		}

		/* A CPU frame from the current generation is verifiably drawable:
		 * release the retained Surface 2D texture and hand off. */
		pthread_mutex_lock(&s->gpu_mx);
		gs_android_external_texture_t *stale_ext = NULL;
		if (!s->gpu.reader) {
			stale_ext = s->gpu.external;
			s->gpu.external = NULL;
			if (stale_ext || s->gpu.image) {
				s->gpu.image = NULL;
				s->gpu.tex_width = 0;
				s->gpu.tex_height = 0;
			}
		}
		pthread_mutex_unlock(&s->gpu_mx);
		if (stale_ext)
			gs_android_external_texture_destroy(stale_ext);
		obs_source_draw_async_frame(s->source);
		return;
	}

	pthread_mutex_lock(&s->mutex);
	const bool playing = s->state == OBS_MEDIA_STATE_PLAYING;
	pthread_mutex_unlock(&s->mutex);
	pthread_mutex_lock(&s->gpu_mx);
	if (s->gpu.cleared) {
		s->gpu.image = NULL;
		pthread_mutex_unlock(&s->gpu_mx);
		return;
	}
	struct android_gpu_render_result rr;
	android_gpu_surface_render_latest_locked(&s->gpu, now_ns, playing, &rr);
	if (rr.failed) {
		s->gpu_fallback_reason = rr.fail_reason ? rr.fail_reason : "surface-render-fail";
		s->gpu_fallback_seq = s->gpu_attempt_seq;
		os_atomic_set_long(&s->gpu_surface_disabled, 1);
		os_atomic_set_long(&s->gpu_active, 0);
		os_atomic_set_long(&s->gpu_fallback_pending, 1);
	}
	bool log_failure = false;
	if (rr.failed && rr.log_event != ANDROID_GPU_EVENT_NONE && !s->gpu_failure_logged) {
		s->gpu_failure_logged = true;
		log_failure = true;
	}
	bool log_success = false;
	if (rr.rendered_new_frame && rr.drawable && !s->gpu_success_logged) {
		s->gpu_success_logged = true;
		log_success = true;
	}
	gs_texture_t *tex = rr.texture;
	const uint32_t draw_w = rr.draw_w;
	const uint32_t draw_h = rr.draw_h;
	const enum gs_color_space draw_cs = rr.color_space;
	const bool can_draw = rr.drawable;
	const size_t item = s->gpu_attempt_item;
	pthread_mutex_unlock(&s->gpu_mx);

	char event_msg[256];
	if (log_failure && android_gpu_surface_describe_render_event(&rr, event_msg, sizeof(event_msg)) > 0)
		PL_LOG(LOG_WARNING, "Android playlist item %zu: %s", item + 1, event_msg);
	if (log_success)
		PL_LOG(LOG_INFO, "Android playlist item %zu: surface GPU render active (%ux%u)", item + 1,
		       draw_w, draw_h);
	if (can_draw)
		android_gpu_surface_draw_texture(tex, draw_w, draw_h, draw_cs);
}

static enum gs_color_space playlist_get_color_space(void *data, size_t count,
						    const enum gs_color_space *preferred_spaces)
{
	struct ffmpeg_playlist_source *s = data;
	pthread_mutex_lock(&s->gpu_mx);
	const enum gs_color_space src_space = s->gpu.color_space;
	pthread_mutex_unlock(&s->gpu_mx);
	return android_gpu_surface_get_color_space(src_space, count, preferred_spaces);
}
#endif

struct obs_source_info ffmpeg_playlist_source = {
	.id = "ffmpeg_playlist_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE |
			OBS_SOURCE_CONTROLLABLE_MEDIA
#ifdef __ANDROID__
			| OBS_SOURCE_CUSTOM_DRAW
#endif
			,
	.get_name = playlist_get_name,
	.create = playlist_create,
	.destroy = playlist_destroy,
	.get_defaults = playlist_get_defaults,
	.get_properties = playlist_get_properties,
	.update = playlist_update,
	.video_tick = playlist_tick,
#ifdef __ANDROID__
	.video_render = playlist_render,
	.video_get_color_space = playlist_get_color_space,
	.get_width = playlist_get_width,
	.get_height = playlist_get_height,
#endif
	.show = playlist_show,
	.hide = playlist_hide,
	.icon_type = OBS_ICON_TYPE_MEDIA,
	.media_play_pause = playlist_play_pause,
	.media_restart = playlist_restart,
	.media_stop = playlist_stop,
	.media_next = playlist_next,
	.media_previous = playlist_previous,
	.media_get_duration = playlist_get_duration,
	.media_get_time = playlist_get_time,
	.media_set_time = playlist_set_time,
	.media_get_state = playlist_get_state,
};
