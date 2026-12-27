/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct obs_android_uvc_select_trace {
	uint64_t tick_ts;
	const char *status;
	uint64_t seq;
	uint64_t head_seq;
	uint64_t frame_ts;
	uint64_t head_ts;
	int64_t delay_us;
	size_t q_before;
	size_t q_after;
	size_t skipped;
	size_t catchup;
	bool ahb;
};

struct obs_android_uvc_tex_trace {
	uint64_t tick_ts;
	uint64_t seq;
	uint64_t frame_ts;
	const char *path;
	const char *tech;
	bool ahb_in;
	bool ok;
	int fence_fd;
	uint64_t dur_us;
};

struct obs_android_uvc_encode_ctx;

uint64_t obs_android_uvc_trace_take_next_frame_seq(void);
void obs_android_uvc_trace_set_encode_ctx(const struct obs_android_uvc_encode_ctx *ctx);
void obs_android_uvc_trace_log_select(const struct obs_android_uvc_select_trace *t);
void obs_android_uvc_trace_log_tex_update(const struct obs_android_uvc_tex_trace *t);

#ifdef __cplusplus
}
#endif
