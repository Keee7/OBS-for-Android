/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "android-uvc-trace.h"
#include "obs-android.h"

#include <stdatomic.h>
#include <string.h>
#include <sys/system_properties.h>

#include <util/base.h>
#include <util/platform.h>

#define UVC_TRACE_PROP_NAME "debug.obs.uvc.frame_trace"
#define UVC_TRACE_REFRESH_NS UINT64_C(250000000)

static atomic_bool g_uvc_trace_enabled = false;
static _Atomic uint64_t g_uvc_trace_last_check_ns = 0;
static _Atomic uint32_t g_uvc_trace_calls = 0;
static _Atomic uint64_t g_uvc_trace_seq = 0;
static _Thread_local uint64_t tls_uvc_next_frame_seq = 0;
static _Thread_local const struct obs_android_uvc_encode_ctx *tls_uvc_encode_ctx = NULL;

void obs_android_uvc_trace_set_next_frame_seq(uint64_t seq)
{
	tls_uvc_next_frame_seq = seq;
}

uint64_t obs_android_uvc_trace_take_next_frame_seq(void)
{
	const uint64_t seq = tls_uvc_next_frame_seq;
	tls_uvc_next_frame_seq = 0;
	return seq;
}

void obs_android_uvc_trace_set_encode_ctx(const struct obs_android_uvc_encode_ctx *ctx)
{
	tls_uvc_encode_ctx = ctx;
}

const struct obs_android_uvc_encode_ctx *obs_android_uvc_trace_get_encode_ctx(void)
{
	return tls_uvc_encode_ctx;
}

static bool read_uvc_trace_property(void)
{
	char val[PROP_VALUE_MAX] = {0};
	return __system_property_get(UVC_TRACE_PROP_NAME, val) > 0 && strcmp(val, "1") == 0;
}

bool obs_android_uvc_trace_enabled(void)
{
	const bool cached = atomic_load_explicit(&g_uvc_trace_enabled, memory_order_relaxed);
	/* Fast path when disabled: only sample clock/property every 32 calls to keep
	 * hot-path overhead negligible while still reacting quickly to live toggles. */
	if (!cached) {
		const uint32_t n = atomic_fetch_add_explicit(&g_uvc_trace_calls, 1, memory_order_relaxed);
		if ((n & 31U) != 0U)
			return false;
	}

	const uint64_t now = os_gettime_ns();
	uint64_t prev = atomic_load_explicit(&g_uvc_trace_last_check_ns, memory_order_relaxed);
	if (now >= prev && (now - prev) < UVC_TRACE_REFRESH_NS)
		return cached;

	if (!atomic_compare_exchange_strong_explicit(&g_uvc_trace_last_check_ns, &prev, now, memory_order_relaxed,
						     memory_order_relaxed))
		return atomic_load_explicit(&g_uvc_trace_enabled, memory_order_relaxed);

	const bool next = read_uvc_trace_property();
	const bool old = atomic_exchange_explicit(&g_uvc_trace_enabled, next, memory_order_relaxed);
	if (next != old) {
		blog(LOG_INFO, "uvc-trace event=%s prop=%s", next ? "enabled" : "disabled", UVC_TRACE_PROP_NAME);
	}
	return next;
}

uint64_t obs_android_uvc_trace_next_seq(void)
{
	return (uint64_t)atomic_fetch_add_explicit(&g_uvc_trace_seq, 1, memory_order_relaxed) + 1ULL;
}

void obs_android_uvc_trace_log_capture(const struct obs_android_uvc_capture_trace *t)
{
	if (!t)
		return;
	blog(LOG_INFO,
	     "uvc-trace stage=capture seq=%llu fmt=%s raw_ns=%llu raw_dt_us=%lld has_pts=%d dev_pts=%u dpts=%u "
	     "batch=%d sm_ts=%llu sm_dt_us=%lld ahb=%d hash=%016llx realign=%u drop=%d",
	     (unsigned long long)t->seq, t->fmt ? t->fmt : "?", (unsigned long long)t->raw_ns,
	     (long long)t->raw_dt_us, t->has_pts ? 1 : 0, (unsigned)t->dev_pts, (unsigned)t->dpts,
	     t->same_batch ? 1 : 0, (unsigned long long)t->sm_ts, (long long)t->sm_dt_us, t->ahb ? 1 : 0,
	     (unsigned long long)t->luma_hash, (unsigned)t->realign_bits, t->dropped ? 1 : 0);
}

void obs_android_uvc_trace_log_select(const struct obs_android_uvc_select_trace *t)
{
	if (!t)
		return;
	blog(LOG_INFO,
	     "uvc-trace stage=select tick_ts=%llu status=%s seq=%llu head_seq=%llu frame_ts=%llu head_ts=%llu "
	     "delay_us=%lld q=%zu->%zu skip=%zu catchup=%zu ahb=%d",
	     (unsigned long long)t->tick_ts, t->status ? t->status : "?", (unsigned long long)t->seq,
	     (unsigned long long)t->head_seq, (unsigned long long)t->frame_ts, (unsigned long long)t->head_ts,
	     (long long)t->delay_us, t->q_before, t->q_after, t->skipped, t->catchup, t->ahb ? 1 : 0);
}

void obs_android_uvc_trace_log_tex_update(const struct obs_android_uvc_tex_trace *t)
{
	if (!t)
		return;
	blog(LOG_INFO,
	     "uvc-trace stage=tex_update tick_ts=%llu seq=%llu frame_ts=%llu path=%s tech=%s ahb_in=%d ok=%d "
	     "fence_fd=%d dur_us=%llu",
	     (unsigned long long)t->tick_ts, (unsigned long long)t->seq, (unsigned long long)t->frame_ts,
	     t->path ? t->path : "?", t->tech ? t->tech : "none", t->ahb_in ? 1 : 0, t->ok ? 1 : 0, t->fence_fd,
	     (unsigned long long)t->dur_us);
}

void obs_android_uvc_trace_log_encode(const struct obs_android_uvc_encode_trace *t)
{
	if (!t)
		return;
	blog(LOG_INFO,
	     "uvc-trace stage=encode_submit session=%llu codec=%s input=%s enc_pts=%lld pts_ns=%lld canvas_ts=%llu "
	     "uvc_seq=%llu uvc_frame_ts=%llu uvc_updated=%d uvc_ahb=%d q_dup=%d res=%s submit_us=%llu pending=%llu",
	     (unsigned long long)t->session_id, t->codec ? t->codec : "?", t->input ? t->input : "?",
	     (long long)t->enc_pts, (long long)t->pts_ns, (unsigned long long)t->canvas_ts,
	     (unsigned long long)t->uvc_seq, (unsigned long long)t->uvc_frame_ts, t->uvc_updated ? 1 : 0,
	     t->uvc_ahb ? 1 : 0, t->q_dup ? 1 : 0, t->result ? t->result : "?", (unsigned long long)t->submit_us,
	     (unsigned long long)t->pending);
}
