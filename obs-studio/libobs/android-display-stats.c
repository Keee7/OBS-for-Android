/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "obs-internal.h"
#include "android-display-stats.h"

#include <stdlib.h>
#include <string.h>
#include <sys/system_properties.h>

static bool display_stats_property_enabled(void)
{
	char value[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.obs.display_stats", value) > 0 && strcmp(value, "1") == 0)
		return true;
	const char *env = getenv("OBS_ANDROID_DISPLAY_DIAGNOSTICS");
	return env && strcmp(env, "1") == 0;
}

static const uint32_t *latency_bucket_bounds(void)
{
	static const uint32_t bounds[ANDROID_LATENCY_BUCKET_COUNT] = {
		250,   500,	1000,  2000,  4000,   6000,	 8000,	  12000,
		16667, 25000,	33333, 50000, 100000, 250000, 500000, UINT32_MAX,
	};
	return bounds;
}

static uint32_t clamp_us(uint64_t ns)
{
	const uint64_t us = ns / UINT64_C(1000);
	return us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
}

static void latency_add(struct android_latency_stats *stats, uint32_t us)
{
	if (stats->count == 0) {
		stats->min_us = us;
		stats->max_us = us;
	} else {
		if (us < stats->min_us)
			stats->min_us = us;
		if (us > stats->max_us)
			stats->max_us = us;
	}
	stats->count++;
	stats->sum_us += us;

	const uint32_t *bounds = latency_bucket_bounds();
	uint32_t index = ANDROID_LATENCY_BUCKET_COUNT - 1;
	for (uint32_t i = 0; i < ANDROID_LATENCY_BUCKET_COUNT; i++) {
		if (us <= bounds[i]) {
			index = i;
			break;
		}
	}
	stats->buckets[index]++;
}

static uint32_t latency_avg(const struct android_latency_stats *stats)
{
	return stats->count ? (uint32_t)(stats->sum_us / stats->count) : 0;
}

static uint32_t latency_p95(const struct android_latency_stats *stats)
{
	if (!stats->count)
		return 0;

	const uint32_t *bounds = latency_bucket_bounds();
	const uint64_t target = (stats->count * 95 + 99) / 100;
	uint64_t cumulative = 0;
	for (uint32_t i = 0; i < ANDROID_LATENCY_BUCKET_COUNT; i++) {
		cumulative += stats->buckets[i];
		if (cumulative >= target) {
			if (bounds[i] == UINT32_MAX)
				return stats->max_us;
			return bounds[i];
		}
	}
	return stats->max_us;
}

static void latency_reset(struct android_latency_stats *stats)
{
	*stats = (struct android_latency_stats){0};
}

void android_display_stats_refresh_gate(struct obs_display *display)
{
	struct android_display_stats *stats = &display->android_stats;
	if (stats->gate_countdown > 0) {
		stats->gate_countdown--;
		return;
	}
	stats->gate_countdown = 63;

	const bool enabled = display_stats_property_enabled();
	if (enabled == stats->enabled)
		return;

	*stats = (struct android_display_stats){0};
	stats->enabled = enabled;
	stats->gate_countdown = 63;
}

void android_display_stats_add_draw_ns(struct obs_display *display, uint64_t duration_ns)
{
	struct android_display_stats *stats = &display->android_stats;
	if (!stats->enabled)
		return;
	latency_add(&stats->draw_cb_us, clamp_us(duration_ns));
}

static void stats_flush(struct obs_display *display, uint64_t now_ns, const char *reason)
{
	struct android_display_stats *stats = &display->android_stats;
	if (!stats->enabled || !stats->window_start_ns)
		return;

	const uint64_t total_events =
		stats->swap_success + stats->swap_fail + stats->surface_not_ready + stats->bg_skipped;
	if (!total_events)
		return;

	const uint64_t elapsed_ms = now_ns > stats->window_start_ns
					    ? (now_ns - stats->window_start_ns) / UINT64_C(1000000)
					    : 0;
	blog(LOG_INFO,
	     "Android display stats (%p, %ux%u, %s, win=%llums): "
	     "surface_not_ready=%llu swap_calls=%llu swap_success=%llu swap_fail=%llu bg_skip=%llu "
	     "draw_cb_us[min=%u avg=%u max=%u p95=%u] "
	     "swap_wait_us[min=%u avg=%u max=%u p95=%u] "
	     "interval_us[min=%u avg=%u max=%u]",
	     (void *)display, display->cx, display->cy, reason, (unsigned long long)elapsed_ms,
	     (unsigned long long)stats->surface_not_ready, (unsigned long long)stats->swap_calls,
	     (unsigned long long)stats->swap_success, (unsigned long long)stats->swap_fail,
	     (unsigned long long)stats->bg_skipped, stats->draw_cb_us.min_us, latency_avg(&stats->draw_cb_us),
	     stats->draw_cb_us.max_us, latency_p95(&stats->draw_cb_us), stats->swap_wait_us.min_us,
	     latency_avg(&stats->swap_wait_us), stats->swap_wait_us.max_us, latency_p95(&stats->swap_wait_us),
	     stats->interval_us.min_us, latency_avg(&stats->interval_us), stats->interval_us.max_us);

	stats->window_start_ns = now_ns;
	stats->surface_not_ready = 0;
	stats->swap_calls = 0;
	stats->swap_success = 0;
	stats->swap_fail = 0;
	stats->bg_skipped = 0;
	latency_reset(&stats->draw_cb_us);
	latency_reset(&stats->swap_wait_us);
	latency_reset(&stats->interval_us);
}

static void stats_maybe_flush(struct obs_display *display, uint64_t now_ns)
{
	struct android_display_stats *stats = &display->android_stats;
	if (!stats->enabled)
		return;
	if (!stats->window_start_ns) {
		stats->window_start_ns = now_ns;
		return;
	}
	if (now_ns > stats->window_start_ns &&
	    (now_ns - stats->window_start_ns) >= ANDROID_DISPLAY_STATS_WINDOW_NS)
		stats_flush(display, now_ns, "window");
}

void android_display_stats_note_bg_skip(struct obs_display *display, uint64_t now_ns)
{
	struct android_display_stats *stats = &display->android_stats;
	if (!stats->enabled)
		return;
	stats->bg_skipped++;
	stats->last_present_ns = 0;
	stats_maybe_flush(display, now_ns);
}

void android_display_stats_note_not_ready(struct obs_display *display, uint64_t now_ns)
{
	struct android_display_stats *stats = &display->android_stats;
	if (!stats->enabled)
		return;
	stats->surface_not_ready++;
	stats_maybe_flush(display, now_ns);
}

void android_display_stats_note_swap(struct obs_display *display, int status, uint64_t wait_ns, uint64_t now_ns)
{
	struct android_display_stats *stats = &display->android_stats;
	if (!stats->enabled)
		return;

	if (status == GS_ANDROID_PRESENT_SUCCESS || status == GS_ANDROID_PRESENT_FAILED) {
		stats->swap_calls++;
		latency_add(&stats->swap_wait_us, clamp_us(wait_ns));
	}

	if (status == GS_ANDROID_PRESENT_SUCCESS) {
		stats->swap_success++;
		if (stats->last_present_ns && now_ns > stats->last_present_ns)
			latency_add(&stats->interval_us, clamp_us(now_ns - stats->last_present_ns));
		stats->last_present_ns = now_ns;
	} else if (status == GS_ANDROID_PRESENT_FAILED) {
		stats->swap_fail++;
	} else if (status == GS_ANDROID_PRESENT_NOT_READY) {
		stats->surface_not_ready++;
	}

	stats_maybe_flush(display, now_ns);
}

void android_display_stats_flush(struct obs_display *display, uint64_t now_ns, const char *reason)
{
	stats_flush(display, now_ns, reason);
}
