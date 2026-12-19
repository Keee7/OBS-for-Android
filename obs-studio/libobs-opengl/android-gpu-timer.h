/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define ANDROID_GPU_TIMER_SLOTS 8
#define ANDROID_GPU_TIMER_WINDOW_NS UINT64_C(5000000000)

struct android_gpu_timer {
	bool gate_initialized;
	bool enabled;
	uint32_t gate_counter;

	bool resolved;
	bool supported;
	bool generated;
	unsigned int queries[ANDROID_GPU_TIMER_SLOTS];
	bool pending[ANDROID_GPU_TIMER_SLOTS];
	bool discard[ANDROID_GPU_TIMER_SLOTS];
	bool query_active;
	int active_slot;
	const char *stage;

	uint64_t window_start_ns;
	uint64_t completed;
	uint64_t disjoint;
	uint64_t dropped;
	uint64_t sum_us;
	uint32_t min_us;
	uint32_t max_us;
};

void android_gpu_timer_frame_begin(struct android_gpu_timer *timer, void *owner, uint32_t cx, uint32_t cy);
void android_gpu_timer_stage_begin(struct android_gpu_timer *timer, const char *stage);
void android_gpu_timer_frame_end(struct android_gpu_timer *timer);
void android_gpu_timer_destroy(struct android_gpu_timer *timer);
