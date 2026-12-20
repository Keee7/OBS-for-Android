/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Graphics-thread state for the editor preview only. A slow EGL swap on
 * this display otherwise stalls the next canvas and encoder submission. */
struct android_preview_pacing {
	uint64_t retry_ns;
	uint32_t lag_at_start;
	unsigned samples;
	unsigned slow;
	bool skip_next;
};

static inline bool android_preview_skip(struct android_preview_pacing *p, bool active, uint64_t interval,
				       uint64_t now, uint32_t lagged)
{
	if (!active || !interval || interval >= UINT64_C(1000000000) / 60) {
		*p = (struct android_preview_pacing){0};
		return false;
	}
	if (now < p->retry_ns) {
		/* If rendering still misses deadlines at half preview rate,
		 * extra canvas passes compete with the codec for GPU time.
		 * Stop accelerating the canvas until the next trial. */
		if (lagged - p->lag_at_start >= 10)
			return false;
		p->skip_next = !p->skip_next;
		return p->skip_next;
	}
	/* Retry full rate after five seconds. A single stall, or a slow
	 * preview that still fits the video clock, must not lower cadence. */
	if (p->slow >= 4 && lagged - p->lag_at_start >= 2) {
		*p = (struct android_preview_pacing){
			.retry_ns = now + UINT64_C(5000000000), .lag_at_start = lagged, .skip_next = true};
		return true;
	}
	if (!p->samples || p->samples >= 24)
		*p = (struct android_preview_pacing){.lag_at_start = lagged};
	return false;
}

static inline void android_preview_presented(struct android_preview_pacing *p, uint64_t interval, uint64_t wait)
{
	if (!p->retry_ns) {
		p->samples++;
		if (wait >= interval / 2)
			p->slow++;
	}
}
