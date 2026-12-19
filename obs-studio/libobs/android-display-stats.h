/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define ANDROID_DISPLAY_STATS_WINDOW_NS UINT64_C(5000000000)
#define ANDROID_LATENCY_BUCKET_COUNT 16

struct android_latency_stats {
	uint64_t count;
	uint64_t sum_us;
	uint32_t min_us;
	uint32_t max_us;
	uint32_t buckets[ANDROID_LATENCY_BUCKET_COUNT];
};

struct android_display_stats {
	bool enabled;
	uint32_t gate_countdown;
	uint64_t window_start_ns;
	uint64_t last_present_ns;
	uint64_t surface_not_ready;
	uint64_t swap_calls;
	uint64_t swap_success;
	uint64_t swap_fail;
	uint64_t bg_skipped;
	struct android_latency_stats draw_cb_us;
	struct android_latency_stats swap_wait_us;
	struct android_latency_stats interval_us;
};

struct obs_display;

void android_display_stats_refresh_gate(struct obs_display *display);
void android_display_stats_add_draw_ns(struct obs_display *display, uint64_t duration_ns);
void android_display_stats_note_bg_skip(struct obs_display *display, uint64_t now_ns);
void android_display_stats_note_not_ready(struct obs_display *display, uint64_t now_ns);
void android_display_stats_note_swap(struct obs_display *display, int status, uint64_t wait_ns, uint64_t now_ns);
void android_display_stats_flush(struct obs_display *display, uint64_t now_ns, const char *reason);
