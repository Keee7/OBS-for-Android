/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidMultiviewReuse.hpp"

#include <obs.hpp>
#include <util/platform.h>

#include <sys/system_properties.h>

#include <mutex>
#include <string.h>

namespace {

constexpr uint64_t REUSE_STATS_WINDOW_NS = UINT64_C(5000000000);
constexpr uint32_t PROPERTY_REFRESH_GATE = 63;

struct MultiviewReuseStats {
	uint64_t hit = 0;
	uint64_t fb_disabled = 0;
	uint64_t fb_not_program = 0;
	uint64_t fb_transition_active = 0;
	uint64_t fb_other = 0;
};

struct MultiviewReuseState {
	std::mutex mutex;
	uint32_t gate_countdown = 0;
	bool reuse_canvas = false;
	bool log_stats = false;
	uint64_t window_start_ns = 0;
	MultiviewReuseStats stats;
};

MultiviewReuseState &reuse_state()
{
	static MultiviewReuseState state;
	return state;
}

bool property_enabled(const char *key)
{
	char value[PROP_VALUE_MAX] = {0};
	return __system_property_get(key, value) > 0 && strcmp(value, "1") == 0;
}

void refresh_config_locked(MultiviewReuseState &state)
{
	if (state.gate_countdown > 0) {
		state.gate_countdown--;
		return;
	}
	state.gate_countdown = PROPERTY_REFRESH_GATE;
	state.reuse_canvas = property_enabled("debug.obs.multiview.reuse_canvas");
	const bool display_stats = property_enabled("debug.obs.display_stats");
	state.log_stats = state.reuse_canvas || display_stats;
}

void flush_maybe_locked(MultiviewReuseState &state, uint64_t now_ns)
{
	if (!state.window_start_ns) {
		state.window_start_ns = now_ns;
		return;
	}
	if (now_ns <= state.window_start_ns ||
	    (now_ns - state.window_start_ns) < REUSE_STATS_WINDOW_NS)
		return;

	const uint64_t elapsed_ms = (now_ns - state.window_start_ns) / UINT64_C(1000000);
	if (state.log_stats) {
		blog(LOG_INFO,
		     "Android multiview reuse (win=%llums): hit=%llu fb_disabled=%llu fb_not_program=%llu "
		     "fb_transition_active=%llu fb_other=%llu",
		     (unsigned long long)elapsed_ms, (unsigned long long)state.stats.hit,
		     (unsigned long long)state.stats.fb_disabled,
		     (unsigned long long)state.stats.fb_not_program,
		     (unsigned long long)state.stats.fb_transition_active,
		     (unsigned long long)state.stats.fb_other);
	}

	state.stats = MultiviewReuseStats{};
	state.window_start_ns = now_ns;
}

bool main_texture_equivalent(obs_source *src, obs_source *output, MultiviewReuseStats &stats)
{
	/* Only channel 0 may contribute video to the main canvas. Audio-only
	 * global sources on higher channels render nothing and are harmless. */
	for (uint32_t channel = 1; channel < MAX_CHANNELS; channel++) {
		OBSSourceAutoRelease extra = obs_get_output_source(channel);
		if (extra && (obs_source_get_output_flags(extra) & OBS_SOURCE_VIDEO)) {
			stats.fb_other++;
			return false;
		}
	}

	/* Main-canvas render callbacks (e.g. Lua scripts / output UI plugins)
	 * draw into the main texture only, never into direct source renders. */
	if (obs_get_main_render_callback_count() != 0) {
		stats.fb_other++;
		return false;
	}

	struct obs_video_info ovi;
	if (!obs_get_video_info(&ovi) || !ovi.base_width || !ovi.base_height) {
		stats.fb_other++;
		return false;
	}

	/* obs_render_main_texture() uses the canvas render-space conversion
	 * path; restrict reuse to 8-bit SDR (GS_CS_SRGB render_space). */
	if (ovi.colorspace == VIDEO_CS_2100_PQ || ovi.colorspace == VIDEO_CS_2100_HLG) {
		stats.fb_other++;
		return false;
	}
	switch (ovi.output_format) {
	case VIDEO_FORMAT_I010:
	case VIDEO_FORMAT_P010:
	case VIDEO_FORMAT_P216:
	case VIDEO_FORMAT_P416:
		stats.fb_other++;
		return false;
	default:
		break;
	}

	/* Direct scene rendering and the main texture must use the same
	 * base-dimension coordinate space for the tile matrix to match. */
	if (obs_source_get_width(src) != ovi.base_width || obs_source_get_height(src) != ovi.base_height ||
	    obs_source_get_width(output) != ovi.base_width || obs_source_get_height(output) != ovi.base_height) {
		stats.fb_other++;
		return false;
	}

	/* The transition must map its active source 1:1 with no offset. */
	uint32_t tr_cx = 0;
	uint32_t tr_cy = 0;
	obs_transition_get_size(output, &tr_cx, &tr_cy);
	if ((tr_cx && tr_cx != ovi.base_width) || (tr_cy && tr_cy != ovi.base_height)) {
		stats.fb_other++;
		return false;
	}

	if (!obs_get_main_texture()) {
		stats.fb_other++;
		return false;
	}

	return true;
}

} // namespace

bool obsAndroidMultiviewCanReuseMainCanvas(obs_source *src)
{
	MultiviewReuseState &state = reuse_state();
	std::lock_guard<std::mutex> lock(state.mutex);

	refresh_config_locked(state);
	const uint64_t now_ns = os_gettime_ns();

	if (!state.reuse_canvas) {
		state.stats.fb_disabled++;
		flush_maybe_locked(state, now_ns);
		return false;
	}

	if (!src) {
		state.stats.fb_other++;
		flush_maybe_locked(state, now_ns);
		return false;
	}

	OBSSourceAutoRelease output = obs_get_output_source(0);
	if (!output || obs_source_removed(output) ||
	    obs_source_get_type(output) != OBS_SOURCE_TYPE_TRANSITION) {
		state.stats.fb_other++;
		flush_maybe_locked(state, now_ns);
		return false;
	}

	/* Transition filters are applied to the main texture only. */
	if (obs_source_filter_count(output) != 0) {
		state.stats.fb_other++;
		flush_maybe_locked(state, now_ns);
		return false;
	}

	/* Reject any in-flight transition, fade-to-black, or second source. */
	if (obs_transition_is_active(output) || !(obs_transition_get_time(output) >= 1.0f)) {
		state.stats.fb_transition_active++;
		flush_maybe_locked(state, now_ns);
		return false;
	}

	OBSSourceAutoRelease sourceB = obs_transition_get_source(output, OBS_TRANSITION_SOURCE_B);
	if (sourceB) {
		state.stats.fb_transition_active++;
		flush_maybe_locked(state, now_ns);
		return false;
	}

	OBSSourceAutoRelease active = obs_transition_get_active_source(output);
	if (!active) {
		state.stats.fb_transition_active++;
		flush_maybe_locked(state, now_ns);
		return false;
	}

	OBSSourceAutoRelease sourceA = obs_transition_get_source(output, OBS_TRANSITION_SOURCE_A);
	if (sourceA != active) {
		state.stats.fb_other++;
		flush_maybe_locked(state, now_ns);
		return false;
	}

	/* In Normal mode programScene is null, and in Studio Mode its scene may
	 * be a private duplicate; compare against the actual live output source
	 * so only the tile matching the main canvas can reuse it. */
	if (active != src) {
		state.stats.fb_not_program++;
		flush_maybe_locked(state, now_ns);
		return false;
	}

	if (!main_texture_equivalent(src, output, state.stats)) {
		flush_maybe_locked(state, now_ns);
		return false;
	}

	state.stats.hit++;
	flush_maybe_locked(state, now_ns);
	return true;
}
