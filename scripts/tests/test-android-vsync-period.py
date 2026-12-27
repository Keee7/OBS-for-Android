#!/usr/bin/env python3
"""Host simulation tests for Android adaptive VSync period tracking and pacer linkage."""
from pathlib import Path
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2] / "obs-studio"


def extract_c_block(source: str, start_marker: str, end_marker: str) -> str:
    start = source.index(start_marker)
    end = source.index(end_marker, start)
    return source[start:end]


TEST_C = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "android-vsync-period.h"

#define VSYNC_REANCHOR_GAP_NS UINT64_C(500000000)

struct android_present_pacer {
	bool anchored;
	uint64_t anchor_content_ns;
	uint64_t anchor_present_ns;
	uint64_t last_content_ns;
	uint64_t last_target_ns;
	uint64_t last_interval_ns;
};

struct vsync_callback_info {
	uint64_t frame_time_ns;
	uint64_t safe_present_ns;
	uint64_t vsync_period_ns;
	size_t timeline_idx;
	size_t timeline_len;
};

PACER_DECIDE_SOURCE

#define NS_24HZ  UINT64_C(41666667)
#define NS_30HZ  UINT64_C(33333333)
#define NS_48HZ  UINT64_C(20833333)
#define NS_60HZ  UINT64_C(16666667)
#define NS_90HZ  UINT64_C(11111111)
#define NS_120HZ UINT64_C(8333333)
#define NS_144HZ UINT64_C(6944444)
#define NS_165HZ UINT64_C(6060606)

static void assert_close(uint64_t got, uint64_t expected)
{
	if (!android_vsync_periods_close(got, expected)) {
		fprintf(stderr, "FAIL: got=%llu ns, expected=%llu ns\n",
			(unsigned long long)got, (unsigned long long)expected);
		assert(false);
	}
}

/* 1. Regression test for the reported bug:
 * Android 10 (no refresh_cb): 120 Hz switches to 60 Hz with 240 consecutive callbacks.
 * Old code remained stuck at 120 Hz for all 240 callbacks. */
static void test_120hz_to_60hz_240_callbacks_android10(void)
{
	struct android_vsync_period_tracker t = {0};
	uint64_t now = UINT64_C(1000000000);

	/* Warm up at 120 Hz. */
	uint64_t td = android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
	assert(android_vsync_period_needs_next_vsync(&t));
	for (int i = 0; i < 10; i++) {
		now += NS_120HZ;
		td = android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
	}
	assert_close(td, NS_120HZ);
	assert(!android_vsync_period_needs_next_vsync(&t));

	/* Switch to 60 Hz for 240 consecutive callbacks. */
	int converged_at = -1;
	int changed_events = 0;
	for (int i = 0; i < 240; i++) {
		now += NS_60HZ;
		bool changed = false;
		td = android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, &changed);
		if (changed)
			changed_events++;
		if (converged_at < 0 && android_vsync_periods_close(td, NS_60HZ))
			converged_at = i + 1;
		if (i >= ANDROID_VSYNC_CONFIRM_SAMPLES - 1)
			assert_close(td, NS_60HZ);
	}
	assert(converged_at == ANDROID_VSYNC_CONFIRM_SAMPLES);
	assert(changed_events == 1);
	assert(!android_vsync_period_needs_next_vsync(&t));
}

/* 2. Full LTPO dynamic refresh-rate ladder (120 -> 90 -> 60 -> 48 -> 30 -> 24 -> 120 -> 144 -> 165 Hz). */
static void test_ltpo_dynamic_ladder(void)
{
	const uint64_t ladder[] = {
		NS_120HZ, NS_90HZ, NS_60HZ, NS_48HZ, NS_30HZ, NS_24HZ, NS_120HZ, NS_144HZ, NS_165HZ, NS_60HZ,
	};
	struct android_vsync_period_tracker t = {0};
	uint64_t now = UINT64_C(500000000);
	android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);

	for (size_t s = 0; s < sizeof(ladder) / sizeof(ladder[0]); s++) {
		const uint64_t target = ladder[s];
		for (int i = 0; i < 8; i++) {
			now += target;
			const uint64_t td =
				android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
			if (i >= ANDROID_VSYNC_CONFIRM_SAMPLES - 1)
				assert_close(td, target);
		}
		assert(!android_vsync_period_needs_next_vsync(&t));
	}
}

/* 3. Android 11-12 with AChoreographer_registerRefreshRateCallback + silent LTPO step-down & recovery. */
static void test_android11_12_refresh_cb_and_ltpo_override(void)
{
	struct android_vsync_period_tracker t = {0};
	uint64_t now = UINT64_C(2000000000);

	/* OS reports 120 Hz. */
	assert(android_vsync_period_on_refresh_rate(&t, NS_120HZ));
	assert(android_vsync_period_effective(&t) == NS_120HZ);

	/* First callback starts verification; 3x 120 Hz confirms and keeps exact OS period. */
	android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
	for (int i = 0; i < 3; i++) {
		now += NS_120HZ + (i == 1 ? 50000ULL : 0ULL);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
	}
	assert(!t.probed_overrides_reported);
	assert(android_vsync_period_effective(&t) == NS_120HZ);

	/* LTPO silently drops actual Choreographer cadence to 60 Hz without firing refresh_cb. */
	for (int i = 0; i < 3; i++) {
		now += NS_60HZ;
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
	}
	assert(t.probed_overrides_reported);
	assert_close(android_vsync_period_effective(&t), NS_60HZ);

	/* LTPO silently steps down further to 30 Hz. */
	for (int i = 0; i < 3; i++) {
		now += NS_30HZ;
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
	}
	assert(t.probed_overrides_reported);
	assert_close(android_vsync_period_effective(&t), NS_30HZ);

	/* LTPO ramps back up to 120 Hz without refresh_cb: snaps back to exact OS-reported 120 Hz. */
	for (int i = 0; i < 3; i++) {
		now += NS_120HZ;
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
	}
	assert(!t.probed_overrides_reported);
	assert(android_vsync_period_effective(&t) == NS_120HZ);

	/* Explicit OS refresh_cb update to 90 Hz takes effect immediately with zero lag. */
	assert(android_vsync_period_on_refresh_rate(&t, NS_90HZ));
	assert(android_vsync_period_effective(&t) == NS_90HZ);
	assert(!android_vsync_period_needs_next_vsync(&t));
}

/* 4. First missed callback during cold-start probing (both 2x valid multiple and >50 ms stall). */
static void test_first_missed_callback_recovery(void)
{
	/* 4A: 120 Hz screen misses 1st VSync (dt = 16.67 ms, looks like valid 60 Hz!). */
	{
		struct android_vsync_period_tracker t = {0};
		uint64_t now = UINT64_C(100000000);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		assert(android_vsync_period_needs_next_vsync(&t));

		now += 2 * NS_120HZ; /* First callback missed 1 VSync! */
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		assert(android_vsync_period_needs_next_vsync(&t));

		for (int i = 0; i < 3; i++) {
			now += NS_120HZ;
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		assert(!android_vsync_period_needs_next_vsync(&t));
		assert_close(android_vsync_period_effective(&t), NS_120HZ);
	}

	/* 4B: 120 Hz screen misses 10 VSyncs on 1st callback (dt = 83.3 ms > VSYNC_MAX_PERIOD_NS). */
	{
		struct android_vsync_period_tracker t = {0};
		uint64_t now = UINT64_C(100000000);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);

		now += 10 * NS_120HZ; /* > 50 ms stall */
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		assert(android_vsync_period_needs_next_vsync(&t));

		for (int i = 0; i < 3; i++) {
			now += NS_120HZ;
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		assert(!android_vsync_period_needs_next_vsync(&t));
		assert_close(android_vsync_period_effective(&t), NS_120HZ);
	}

	/* 4C: Two consecutive missed callbacks at cold start, then normal 120 Hz. */
	{
		struct android_vsync_period_tracker t = {0};
		uint64_t now = 0; /* Also verifies frame_time_ns == 0 start safety. */
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		now += 2 * NS_120HZ;
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		now += 2 * NS_120HZ;
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		assert(android_vsync_period_needs_next_vsync(&t));
		for (int i = 0; i < 3; i++) {
			now += NS_120HZ;
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		assert(!android_vsync_period_needs_next_vsync(&t));
		assert_close(android_vsync_period_effective(&t), NS_120HZ);
	}

	/* 4D: Single missed VSync glitch mid-stream must NOT perturb steady 120 Hz. */
	{
		struct android_vsync_period_tracker t = {0};
		uint64_t now = UINT64_C(300000000);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		for (int i = 0; i < 4; i++) {
			now += NS_120HZ;
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		assert_close(android_vsync_period_effective(&t), NS_120HZ);

		now += 2 * NS_120HZ;
		bool changed = false;
		uint64_t td = android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, &changed);
		assert(!changed);
		assert_close(td, NS_120HZ);
		assert(android_vsync_period_needs_next_vsync(&t));

		for (int i = 0; i < 3; i++) {
			now += NS_120HZ;
			td = android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, &changed);
			assert(!changed);
			assert_close(td, NS_120HZ);
		}
		assert(!android_vsync_period_needs_next_vsync(&t));
	}

	/* 4E: Erratic clock must terminate probe at ANDROID_VSYNC_PROBE_MAX_STEPS (no infinite spin). */
	{
		struct android_vsync_period_tracker t = {0};
		uint64_t now = UINT64_C(100000000);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		const uint64_t erratic[] = {
			NS_120HZ, NS_60HZ, NS_30HZ, NS_90HZ, NS_120HZ, NS_48HZ,
			NS_60HZ,  NS_24HZ, NS_144HZ, NS_30HZ, NS_90HZ, NS_60HZ,
		};
		for (int i = 0; i < ANDROID_VSYNC_PROBE_MAX_STEPS; i++) {
			now += erratic[i];
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		assert(!android_vsync_period_needs_next_vsync(&t));
		now += NS_60HZ;
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		assert(!android_vsync_period_needs_next_vsync(&t));
	}
}

/* 5. Foreground/background resume (explicit request_reprobe, >= 500 ms idle gap, suspend_probe). */
static void test_foreground_background_resume(void)
{
	/* 5A: Explicit reprobe on short bg->fg switch (< 500 ms) where display switched 120 -> 60 Hz. */
	{
		struct android_vsync_period_tracker t = {0};
		uint64_t now = UINT64_C(1000000000);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		for (int i = 0; i < 3; i++) {
			now += NS_120HZ;
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		assert_close(android_vsync_period_effective(&t), NS_120HZ);

		android_vsync_period_request_reprobe(&t);
		now += UINT64_C(200000000);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		assert(android_vsync_period_needs_next_vsync(&t));
		assert_close(android_vsync_period_effective(&t), NS_120HZ);

		for (int i = 0; i < 3; i++) {
			now += NS_60HZ;
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		assert(!android_vsync_period_needs_next_vsync(&t));
		assert_close(android_vsync_period_effective(&t), NS_60HZ);
	}

	/* 5B: Idle gap >= 500 ms triggers re-probe automatically even without explicit request. */
	{
		struct android_vsync_period_tracker t = {0};
		uint64_t now = UINT64_C(1000000000);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		for (int i = 0; i < 3; i++) {
			now += NS_60HZ;
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		assert_close(android_vsync_period_effective(&t), NS_60HZ);

		now += UINT64_C(1500000000);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		assert(android_vsync_period_needs_next_vsync(&t));

		for (int i = 0; i < 3; i++) {
			now += NS_120HZ;
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		assert(!android_vsync_period_needs_next_vsync(&t));
		assert_close(android_vsync_period_effective(&t), NS_120HZ);
	}

	/* 5C: Suspending probe when all swapchains disappear re-arms reprobe on return. */
	{
		struct android_vsync_period_tracker t = {0};
		uint64_t now = UINT64_C(1000000000);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		assert(android_vsync_period_needs_next_vsync(&t));
		android_vsync_period_suspend_probe(&t);
		assert(!android_vsync_period_needs_next_vsync(&t));
		assert(t.reprobe_requested);

		now += UINT64_C(100000000);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		assert(android_vsync_period_needs_next_vsync(&t));
		for (int i = 0; i < 3; i++) {
			now += NS_90HZ;
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		assert_close(android_vsync_period_effective(&t), NS_90HZ);
	}
}

/* 6. Non-consecutive low-FPS steady state (60 fps on 120 Hz). */
static void test_non_consecutive_low_fps_and_periodic_probe(void)
{
	struct android_vsync_period_tracker t = {0};
	uint64_t now = UINT64_C(1000000000);

	android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
	for (int i = 0; i < 3; i++) {
		now += NS_120HZ;
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
	}
	assert_close(android_vsync_period_effective(&t), NS_120HZ);

	for (int i = 0; i < 90; i++) {
		now += NS_60HZ;
		const uint64_t td = android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		assert_close(td, NS_120HZ);
		assert(!android_vsync_period_needs_next_vsync(&t));
	}

	bool probe_triggered = false;
	for (int i = 0; i < 60; i++) {
		now += NS_60HZ;
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		if (android_vsync_period_needs_next_vsync(&t)) {
			probe_triggered = true;
			for (int k = 0; k < 3; k++) {
				now += NS_60HZ;
				android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
			}
			break;
		}
	}
	assert(probe_triggered);
	assert(!android_vsync_period_needs_next_vsync(&t));
	assert_close(android_vsync_period_effective(&t), NS_60HZ);

	now += NS_120HZ;
	android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
	assert(android_vsync_period_needs_next_vsync(&t));
	for (int k = 0; k < 3; k++) {
		now += NS_120HZ;
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
	}
	assert(!android_vsync_period_needs_next_vsync(&t));
	assert_close(android_vsync_period_effective(&t), NS_120HZ);
}

/* 7. API 33+ timeline path & degraded len < 2 fallback. */
static void test_api33_timeline_and_fallback(void)
{
	struct android_vsync_period_tracker t = {0};
	uint64_t now = UINT64_C(1000000000);

	assert(android_vsync_period_on_timeline(&t, now, NS_120HZ, ANDROID_VSYNC_CB_IDLE, NULL) == NS_120HZ);
	assert(!android_vsync_period_needs_next_vsync(&t));

	now += NS_60HZ;
	assert(android_vsync_period_on_timeline(&t, now, NS_60HZ, ANDROID_VSYNC_CB_CONSECUTIVE, NULL) == NS_60HZ);
	assert(!android_vsync_period_needs_next_vsync(&t));

	for (int i = 0; i < 3; i++) {
		now += NS_90HZ;
		android_vsync_period_on_timeline(&t, now, 0, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
	}
	assert_close(android_vsync_period_effective(&t), NS_90HZ);
}

/* 8. Jitter resilience & backward clock safety. */
static void test_jitter_and_clock_backward(void)
{
	struct android_vsync_period_tracker t = {0};
	uint64_t now = UINT64_C(1000000000);
	android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);

	const int64_t jitter[] = {-250000, +300000, -150000, +200000, -100000, +150000};
	for (int i = 0; i < 6; i++) {
		now += (uint64_t)((int64_t)NS_120HZ + jitter[i]);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
	}
	assert_close(android_vsync_period_effective(&t), NS_120HZ);
	assert(!android_vsync_period_needs_next_vsync(&t));

	android_vsync_period_on_legacy_cb(&t, now - 1000ULL, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
	assert(android_vsync_period_needs_next_vsync(&t));
	now = now - 1000ULL;
	for (int i = 0; i < 3; i++) {
		now += NS_60HZ;
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
	}
	assert_close(android_vsync_period_effective(&t), NS_60HZ);
}

/* 9. Slow swap / overrun isolation + bounded probe exit + post-stall recovery. */
static void test_slow_swap_overrun_isolation_and_bound(void)
{
	/* 9A: Android 11-12 reported 120 Hz; 10 consecutive slow swaps cause 16.67 ms gaps.
	 * Must NOT misclassify 120 Hz as 60 Hz or override reported_period_ns. */
	{
		struct android_vsync_period_tracker t = {0};
		uint64_t now = UINT64_C(1000000000);
		assert(android_vsync_period_on_refresh_rate(&t, NS_120HZ));
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		for (int i = 0; i < 3; i++) {
			now += NS_120HZ;
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		assert(android_vsync_period_effective(&t) == NS_120HZ);

		for (int i = 0; i < 10; i++) {
			now += NS_60HZ; /* Overrun pushed callback to 2 * 8.33 ms */
			bool changed = false;
			const uint64_t td =
				android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_OVERRUN, &changed);
			assert(!changed);
			assert(td == NS_120HZ);
			assert(!t.probed_overrides_reported);
			assert(!android_vsync_period_needs_next_vsync(&t));
		}
	}

	/* 9B: Active probe under sustained overrun MUST terminate at ANDROID_VSYNC_PROBE_MAX_STEPS
	 * (must NOT reset probe_steps=0 and spin forever), and must recover once load clears. */
	{
		struct android_vsync_period_tracker t = {0};
		uint64_t now = UINT64_C(1000000000);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		for (int i = 0; i < 3; i++) {
			now += NS_120HZ;
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		assert_close(android_vsync_period_effective(&t), NS_120HZ);

		android_vsync_period_request_reprobe(&t);
		now += NS_120HZ;
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		assert(android_vsync_period_needs_next_vsync(&t));

		int active_steps = 0;
		for (int i = 0; i < 24; i++) {
			now += NS_60HZ;
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_OVERRUN, NULL);
			if (android_vsync_period_needs_next_vsync(&t))
				active_steps++;
		}
		assert(!android_vsync_period_needs_next_vsync(&t));
		assert(active_steps == ANDROID_VSYNC_PROBE_MAX_STEPS - 1);
		assert_close(android_vsync_period_effective(&t), NS_120HZ);

		/* Once GPU stall clears and display truly switched to 60 Hz, consecutive ticks recover cleanly. */
		for (int i = 0; i < 3; i++) {
			now += NS_60HZ;
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		assert_close(android_vsync_period_effective(&t), NS_60HZ);
	}
}

/* 10. High-refresh-rate alternating edge jitter (144 Hz and 165 Hz). */
static void test_high_refresh_alternating_edge_jitter(void)
{
	/* 144 Hz (6.944 ms) alternating +-0.40 ms: 6.54 / 7.34 / 6.54 ms. */
	{
		struct android_vsync_period_tracker t = {0};
		uint64_t now = UINT64_C(1000000000);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);

		const uint64_t dts[] = {UINT64_C(6540000), UINT64_C(7340000), UINT64_C(6540000)};
		for (int i = 0; i < 3; i++) {
			now += dts[i];
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		assert(!android_vsync_period_needs_next_vsync(&t));
		assert_close(android_vsync_period_effective(&t), NS_144HZ);
	}

	/* 165 Hz (6.061 ms) alternating +-0.35 ms: 5.71 / 6.41 / 5.71 ms. */
	{
		struct android_vsync_period_tracker t = {0};
		uint64_t now = UINT64_C(1000000000);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);

		const uint64_t dts[] = {UINT64_C(5710000), UINT64_C(6410000), UINT64_C(5710000)};
		for (int i = 0; i < 3; i++) {
			now += dts[i];
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		assert(!android_vsync_period_needs_next_vsync(&t));
		assert_close(android_vsync_period_effective(&t), NS_165HZ);
	}
}

/* 11. Duplicate on_refresh_rate_cb is strictly idempotent. */
static void test_duplicate_refresh_rate_cb_idempotent(void)
{
	struct android_vsync_period_tracker t = {0};
	uint64_t now = UINT64_C(1000000000);

	assert(android_vsync_period_on_refresh_rate(&t, NS_120HZ));
	android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
	/* LTPO drops to 60 Hz -> probed override active. */
	for (int i = 0; i < 3; i++) {
		now += NS_60HZ;
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
	}
	assert(t.probed_overrides_reported);
	assert_close(android_vsync_period_effective(&t), NS_60HZ);

	/* Short bg->fg resume requests explicit reprobe, then OS resends stale 120 Hz. */
	android_vsync_period_request_reprobe(&t);
	const uint64_t prev_done = t.last_probe_done_ns;
	assert(!android_vsync_period_on_refresh_rate(&t, NS_120HZ));
	assert(t.reprobe_requested);
	assert(t.probed_overrides_reported);
	assert(t.last_probe_done_ns == prev_done);
	assert_close(android_vsync_period_effective(&t), NS_60HZ);

	/* Also verify API 33+ live_period_ns is preserved on duplicate reported period. */
	now += NS_90HZ;
	android_vsync_period_on_timeline(&t, now, NS_90HZ, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
	assert(t.live_period_ns == NS_90HZ);
	assert(!android_vsync_period_on_refresh_rate(&t, NS_120HZ));
	assert(t.live_period_ns == NS_90HZ);
	assert(android_vsync_period_effective(&t) == NS_90HZ);
}

/* 12. Authentic end-to-end linkage with real pacer_decide():
 * Independent 60 fps content producer with fixed submit_ts_ns, 2-slot queue, real need_next
 * (no bypass), real overrun classification, and strict assertions on present/overrun counts. */
struct sim_frame {
	uint64_t content_ts_ns;
	uint64_t submit_ts_ns;
};

struct sim_env {
	struct android_vsync_period_tracker tracker;
	struct android_present_pacer pacer;
	struct sim_frame queue[2];
	int pending;
	uint64_t next_produce_ns;
	uint64_t vsync_t;
	uint64_t last_pts;
	uint64_t last_present_vsync_t;
	uint64_t max_present_gap_ns;
	bool armed;
	enum android_vsync_cb_kind armed_kind;
	int total_presents;
	int total_overruns;
	int total_quiet_holds;
	int quiet_bursts;
	uint64_t quiet_burst_times[16];
	bool in_quiet_burst;
};

static void sim_produce_until(struct sim_env *env, uint64_t up_to_ns, uint64_t content_interval_ns)
{
	while (env->next_produce_ns <= up_to_ns) {
		const uint64_t td = android_vsync_period_effective(&env->tracker);
		const bool content_faster =
			android_vsync_valid_period(td) && content_interval_ns < (td * 19ULL) / 20ULL;
		const int max_q = content_faster ? 1 : 2;
		if (env->pending >= max_q) {
			env->queue[0] = env->queue[1];
			env->pending--;
		}
		env->queue[env->pending].content_ts_ns = env->next_produce_ns;
		env->queue[env->pending].submit_ts_ns = env->next_produce_ns;
		env->pending++;
		if (!env->armed) {
			env->armed = true;
			env->armed_kind = ANDROID_VSYNC_CB_IDLE;
		}
		env->next_produce_ns += content_interval_ns;
	}
}

static void sim_run_phase(struct sim_env *env, uint64_t hw_period_ns, uint64_t content_interval_ns,
			  uint64_t dispatch_ns, uint64_t swap_dur_ns, int num_callbacks,
			  int *out_presents, int *out_overruns, int *out_quiet_holds)
{
	int presents = 0, overruns = 0, quiet_holds = 0;
	for (int i = 0; i < num_callbacks; i++) {
		/* If VSync went idle, advance to the next hardware edge strictly after the next frame submit. */
		if (!env->armed) {
			sim_produce_until(env, env->next_produce_ns, content_interval_ns);
			while (env->vsync_t <= env->queue[0].submit_ts_ns)
				env->vsync_t += hw_period_ns;
		}
		/* Deliver any frames submitted before this VSync edge. */
		sim_produce_until(env, env->vsync_t, content_interval_ns);

		const enum android_vsync_cb_kind kind = env->armed_kind;
		env->armed = false;
		env->armed_kind = ANDROID_VSYNC_CB_IDLE;
		if (kind == ANDROID_VSYNC_CB_OVERRUN)
			overruns++;

		const uint64_t td = android_vsync_period_on_legacy_cb(&env->tracker, env->vsync_t, kind, NULL);
		const uint64_t lead = (td >= UINT64_C(14000000)) ? 1ULL : ((UINT64_C(20000000) + td - 1ULL) / td);
		const struct vsync_callback_info cb = {
			.frame_time_ns = env->vsync_t,
			.safe_present_ns = env->vsync_t + lead * td,
			.vsync_period_ns = td,
			.timeline_idx = 0,
			.timeline_len = 0,
		};

		const bool hold_present = android_vsync_period_consume_quiet_hold(&env->tracker);
		uint64_t end_ns = env->vsync_t + dispatch_ns;
		if (hold_present) {
			quiet_holds++;
			if (!env->in_quiet_burst) {
				env->in_quiet_burst = true;
				if (env->quiet_bursts < 16)
					env->quiet_burst_times[env->quiet_bursts] = env->vsync_t;
				env->quiet_bursts++;
			}
		} else {
			env->in_quiet_burst = false;
			if (env->pending > 0) {
				uint64_t pts = 0;
				const bool presented = pacer_decide(&env->pacer, env->queue[0].content_ts_ns,
								    content_interval_ns, env->queue[0].submit_ts_ns,
								    &cb, env->pending, true, true, &pts);
				if (presented) {
					assert(pts > env->last_pts);
					env->last_pts = pts;
					if (env->last_present_vsync_t > 0 && env->vsync_t > env->last_present_vsync_t) {
						const uint64_t gap = env->vsync_t - env->last_present_vsync_t;
						if (gap > env->max_present_gap_ns)
							env->max_present_gap_ns = gap;
					}
					env->last_present_vsync_t = env->vsync_t;
					if (env->pending == 2)
						env->queue[0] = env->queue[1];
					env->pending--;
					presents++;
					end_ns += swap_dur_ns;
				}
			}
		}

		/* Frames arriving while swap ran may be queued before presenter checks need_next. */
		sim_produce_until(env, end_ns, content_interval_ns);

		const bool need_next = (env->pending > 0) || android_vsync_period_needs_next_vsync(&env->tracker);
		if (need_next) {
			const uint64_t overrun_thresh = android_vsync_period_overrun_threshold(&env->tracker);
			const bool overrun =
				end_ns > cb.frame_time_ns && (end_ns - cb.frame_time_ns) >= overrun_thresh;
			env->armed = true;
			env->armed_kind = overrun ? ANDROID_VSYNC_CB_OVERRUN : ANDROID_VSYNC_CB_CONSECUTIVE;
			uint64_t step = 1;
			while (env->vsync_t + step * hw_period_ns <= end_ns)
				step++;
			env->vsync_t += step * hw_period_ns;
		} else {
			env->vsync_t += hw_period_ns;
		}
	}
	env->total_presents += presents;
	env->total_overruns += overruns;
	env->total_quiet_holds += quiet_holds;
	if (out_presents)
		*out_presents = presents;
	if (out_overruns)
		*out_overruns = overruns;
	if (out_quiet_holds)
		*out_quiet_holds = quiet_holds;
}

static void test_pacer_and_overrun_end_to_end(void)
{
	struct sim_env env = {0};
	env.next_produce_ns = UINT64_C(1000000000);
	env.vsync_t = UINT64_C(1000000000) + UINT64_C(2000000);

	int p0 = 0, o0 = 0, p1 = 0, o1 = 0, p2 = 0, o2 = 0, p3 = 0, o3 = 0;

	/* Phase 0: 120 Hz normal (1.5 ms swap, 60 fps content). */
	sim_run_phase(&env, NS_120HZ, NS_60HZ, UINT64_C(500000), UINT64_C(1500000), 60, &p0, &o0, NULL);
	assert(p0 >= 25);
	assert(o0 == 0);
	assert_close(android_vsync_period_effective(&env.tracker), NS_120HZ);

	/* Phase 1: 120 Hz with slow swap (9.5 ms -> total 10 ms >= 6.25 ms -> real OVERRUNs on real presents!). */
	sim_run_phase(&env, NS_120HZ, NS_60HZ, UINT64_C(500000), UINT64_C(9500000), 24, &p1, &o1, NULL);
	assert(p1 >= 15);
	assert(o1 >= 15);
	assert_close(android_vsync_period_effective(&env.tracker), NS_120HZ); /* Slow swaps did NOT corrupt! */

	/* Phase 2: Real 60 Hz display (1.5 ms swap). */
	sim_run_phase(&env, NS_60HZ, NS_60HZ, UINT64_C(500000), UINT64_C(1500000), 150, &p2, &o2, NULL);
	assert(p2 >= 100);
	assert_close(android_vsync_period_effective(&env.tracker), NS_60HZ);

	/* Phase 3: Real 120 Hz display again (1.5 ms swap). */
	sim_run_phase(&env, NS_120HZ, NS_60HZ, UINT64_C(500000), UINT64_C(1500000), 260, &p3, &o3, NULL);
	assert(p3 >= 100);
	assert_close(android_vsync_period_effective(&env.tracker), NS_120HZ);
}

/* 13. Sustained medium-load (7 ms and 9.5 ms swaps) after silent 120->60 Hz drop,
 * plus sustained 10 ms slow swap on a true 120 Hz display (must NOT misclassify). */
static void test_sustained_medium_load_and_quiet_probe(void)
{
	/* 13A: 120 Hz -> silent 60 Hz with 7.0 ms total callback time (6.5 ms swap + 0.5 ms dispatch). */
	{
		struct sim_env env = {0};
		env.next_produce_ns = UINT64_C(1000000000);
		env.vsync_t = UINT64_C(1000000000) + UINT64_C(2000000);
		sim_run_phase(&env, NS_120HZ, NS_60HZ, UINT64_C(500000), UINT64_C(1500000), 40, NULL, NULL, NULL);
		assert_close(android_vsync_period_effective(&env.tracker), NS_120HZ);

		int presents = 0, overruns = 0, quiets = 0;
		sim_run_phase(&env, NS_60HZ, NS_60HZ, UINT64_C(500000), UINT64_C(6500000), 360,
			      &presents, &overruns, &quiets);
		assert_close(android_vsync_period_effective(&env.tracker), NS_60HZ);
		assert(presents >= 300);
		assert(quiets >= 3 && quiets <= ANDROID_VSYNC_QUIET_PROBE_MAX_TICKS);

		/* After switching to 60 Hz (threshold 12.5 ms), 7 ms swaps produce ZERO further overruns! */
		int post_overruns = 0;
		sim_run_phase(&env, NS_60HZ, NS_60HZ, UINT64_C(500000), UINT64_C(6500000), 60,
			      NULL, &post_overruns, NULL);
		assert(post_overruns == 0);
	}

	/* 13B: 120 Hz -> silent 60 Hz with 9.5 ms total callback time (heavy dual-swapchain). */
	{
		struct sim_env env = {0};
		env.next_produce_ns = UINT64_C(1000000000);
		env.vsync_t = UINT64_C(1000000000) + UINT64_C(2000000);
		sim_run_phase(&env, NS_120HZ, NS_60HZ, UINT64_C(500000), UINT64_C(1500000), 40, NULL, NULL, NULL);
		assert_close(android_vsync_period_effective(&env.tracker), NS_120HZ);

		int presents = 0, quiets = 0;
		sim_run_phase(&env, NS_60HZ, NS_60HZ, UINT64_C(500000), UINT64_C(9000000), 360,
			      &presents, NULL, &quiets);
		assert_close(android_vsync_period_effective(&env.tracker), NS_60HZ);
		assert(presents >= 300);
		assert(quiets >= 3 && quiets <= ANDROID_VSYNC_QUIET_PROBE_MAX_TICKS);
	}

	/* 13C: True 120 Hz display with continuous 10 ms slow swaps for 360 callbacks (~6 s):
	 * quiet probe measures true 8.33 ms, preserves 120 Hz, and engages 10 s backoff! */
	{
		struct sim_env env = {0};
		env.next_produce_ns = UINT64_C(1000000000);
		env.vsync_t = UINT64_C(1000000000) + UINT64_C(2000000);
		sim_run_phase(&env, NS_120HZ, NS_60HZ, UINT64_C(500000), UINT64_C(1500000), 40, NULL, NULL, NULL);
		assert_close(android_vsync_period_effective(&env.tracker), NS_120HZ);

		int presents = 0, overruns = 0, quiets = 0;
		sim_run_phase(&env, NS_120HZ, NS_60HZ, UINT64_C(500000), UINT64_C(9500000), 360,
			      &presents, &overruns, &quiets);
		assert_close(android_vsync_period_effective(&env.tracker), NS_120HZ);
		assert(presents >= 200);
		assert(overruns >= 200);
		assert(quiets == 3); /* Only 1 quiet verification in 6 s thanks to 10 s backoff! */
		assert(env.tracker.overrun_backoff);
	}
}

/* 14. Strict 12-step cap under >=500 ms OVERRUN stalls, >=500 ms CONSECUTIVE stalls,
 * and repeated duplicate/backward timestamps. */
static void test_long_stalls_and_clock_faults_strictly_bounded(void)
{
	/* 14A: 24 consecutive 500 ms and 600 ms OVERRUN callbacks never bypass the 12-step cap. */
	const uint64_t stall_gaps[] = {UINT64_C(500000000), UINT64_C(600000000)};
	for (size_t g = 0; g < 2; g++) {
		struct android_vsync_period_tracker t = {0};
		uint64_t now = UINT64_C(1000000000);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		for (int i = 0; i < 3; i++) {
			now += NS_120HZ;
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		android_vsync_period_request_reprobe(&t);
		now += NS_120HZ;
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		assert(android_vsync_period_needs_next_vsync(&t));

		for (int i = 0; i < 24; i++) {
			now += stall_gaps[g];
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_OVERRUN, NULL);
		}
		assert(!android_vsync_period_needs_next_vsync(&t));
		assert(t.probe_steps == 0);
		assert_close(android_vsync_period_effective(&t), NS_120HZ);
	}

	/* 14B: 24 consecutive duplicate/decreasing timestamps never bypass the 12-step cap. */
	{
		struct android_vsync_period_tracker t = {0};
		uint64_t now = UINT64_C(1000000000);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		for (int i = 0; i < 3; i++) {
			now += NS_120HZ;
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		for (int i = 0; i < 24; i++) {
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		assert(!android_vsync_period_needs_next_vsync(&t));
		assert(t.probe_steps == 0);
	}

	/* 14C: 24 consecutive 600 ms CONSECUTIVE freezes never bypass the 12-step cap. */
	{
		struct android_vsync_period_tracker t = {0};
		uint64_t now = UINT64_C(1000000000);
		android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_IDLE, NULL);
		for (int i = 0; i < 3; i++) {
			now += NS_120HZ;
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		for (int i = 0; i < 24; i++) {
			now += UINT64_C(600000000);
			android_vsync_period_on_legacy_cb(&t, now, ANDROID_VSYNC_CB_CONSECUTIVE, NULL);
		}
		assert(!android_vsync_period_needs_next_vsync(&t));
		assert(t.probe_steps == 0);
	}
}

/* 15. Android 10 loaded cold start (no reported_period_ns):
 * 120 Hz panel starting under heavy 10 ms swap load at both 60 fps and 120 fps must NOT
 * misclassify as 60 Hz; 60 Hz loaded cold start must converge to 60 Hz; light cold start
 * must converge with ZERO quiet holds. */
static void test_android10_loaded_cold_start(void)
{
	/* 15A: 120 Hz panel, 60 fps content, 10 ms total callback duration from frame 0 (720 cbs). */
	{
		struct sim_env env = {0};
		env.next_produce_ns = UINT64_C(1000000000);
		env.vsync_t = UINT64_C(1000000000) + UINT64_C(2000000);
		int presents = 0, overruns = 0, quiets = 0;
		sim_run_phase(&env, NS_120HZ, NS_60HZ, UINT64_C(500000), UINT64_C(9500000), 720,
			      &presents, &overruns, &quiets);
		assert_close(android_vsync_period_effective(&env.tracker), NS_120HZ);
		assert(presents >= 500);
		assert(overruns >= 500);
		assert(env.max_present_gap_ns <= UINT64_C(60000000));
	}

	/* 15B: 120 Hz panel, 120 fps content, 10 ms total callback duration from frame 0 (720 cbs). */
	{
		struct sim_env env = {0};
		env.next_produce_ns = UINT64_C(1000000000);
		env.vsync_t = UINT64_C(1000000000) + UINT64_C(2000000);
		int presents = 0, overruns = 0;
		sim_run_phase(&env, NS_120HZ, NS_120HZ, UINT64_C(500000), UINT64_C(9500000), 720,
			      &presents, &overruns, NULL);
		assert_close(android_vsync_period_effective(&env.tracker), NS_120HZ);
		assert(presents >= 500);
		assert(overruns >= 500);
	}

	/* 15C: 60 Hz panel, 60 fps content, 10 ms total callback duration from frame 0 -> converges to 60 Hz,
	 * then zero further overruns because 10 ms < 12.5 ms. */
	{
		struct sim_env env = {0};
		env.next_produce_ns = UINT64_C(1000000000);
		env.vsync_t = UINT64_C(1000000000) + UINT64_C(2000000);
		sim_run_phase(&env, NS_60HZ, NS_60HZ, UINT64_C(500000), UINT64_C(9500000), 60, NULL, NULL, NULL);
		assert_close(android_vsync_period_effective(&env.tracker), NS_60HZ);

		int post_overruns = 0, post_quiets = 0;
		sim_run_phase(&env, NS_60HZ, NS_60HZ, UINT64_C(500000), UINT64_C(9500000), 120,
			      NULL, &post_overruns, &post_quiets);
		assert(post_overruns == 0);
		assert(post_quiets == 0);
	}

	/* 15D: Light cold start (120 Hz, 2 ms total) must converge with ZERO quiet holds. */
	{
		struct sim_env env = {0};
		env.next_produce_ns = UINT64_C(1000000000);
		env.vsync_t = UINT64_C(1000000000) + UINT64_C(2000000);
		int quiets = 0;
		sim_run_phase(&env, NS_120HZ, NS_60HZ, UINT64_C(500000), UINT64_C(1500000), 60, NULL, NULL, &quiets);
		assert_close(android_vsync_period_effective(&env.tracker), NS_120HZ);
		assert(quiets == 0);
	}
}

/* 16. Low-FPS (30 fps @ 120 Hz, 10 ms swap) quiet-probe backoff cannot be bypassed via IDLE path,
 * still re-checks after >= 10 s, and explicit reprobe clears backoff immediately. */
static void test_low_fps_backoff_not_bypassed_by_idle(void)
{
	struct sim_env env = {0};
	env.next_produce_ns = UINT64_C(1000000000);
	env.vsync_t = UINT64_C(1000000000) + UINT64_C(2000000);

	/* Warm up lightly at 120 Hz, then sustain 30 fps with 10 ms callbacks for ~14 seconds. */
	sim_run_phase(&env, NS_120HZ, NS_30HZ, UINT64_C(500000), UINT64_C(1500000), 40, NULL, NULL, NULL);
	assert_close(android_vsync_period_effective(&env.tracker), NS_120HZ);
	assert(env.quiet_bursts == 0);

	env.max_present_gap_ns = 0;
	const uint64_t t_start = env.vsync_t;
	sim_run_phase(&env, NS_120HZ, NS_30HZ, UINT64_C(500000), UINT64_C(9500000), 900, NULL, NULL, NULL);
	assert(env.vsync_t - t_start >= UINT64_C(13000000000));
	assert_close(android_vsync_period_effective(&env.tracker), NS_120HZ);
	assert(env.tracker.overrun_backoff);
	/* First quiet burst triggers around +2 s, second must wait >= 10 s (never every 2 s!). */
	assert(env.quiet_bursts == 2);
	const uint64_t spacing = env.quiet_burst_times[1] - env.quiet_burst_times[0];
	assert(spacing >= ANDROID_VSYNC_OVERRUN_BACKOFF_NS);
	/* Max inter-present gap at 30 fps (33.33 ms base) with 3-tick 120 Hz quiet hold stays bounded. */
	assert(env.max_present_gap_ns <= UINT64_C(70000000));

	/* Explicit foreground resume / refresh-rate change immediately clears backoff so a real
	 * switch to 60 Hz under 10 ms load converges promptly without waiting 10 s. */
	android_vsync_period_request_reprobe(&env.tracker);
	assert(!env.tracker.overrun_backoff);
	sim_run_phase(&env, NS_60HZ, NS_30HZ, UINT64_C(500000), UINT64_C(9500000), 30, NULL, NULL, NULL);
	assert_close(android_vsync_period_effective(&env.tracker), NS_60HZ);
}

int main(void)
{
	test_120hz_to_60hz_240_callbacks_android10();
	test_ltpo_dynamic_ladder();
	test_android11_12_refresh_cb_and_ltpo_override();
	test_first_missed_callback_recovery();
	test_foreground_background_resume();
	test_non_consecutive_low_fps_and_periodic_probe();
	test_api33_timeline_and_fallback();
	test_jitter_and_clock_backward();
	test_slow_swap_overrun_isolation_and_bound();
	test_high_refresh_alternating_edge_jitter();
	test_duplicate_refresh_rate_cb_idempotent();
	test_pacer_and_overrun_end_to_end();
	test_sustained_medium_load_and_quiet_probe();
	test_long_stalls_and_clock_faults_strictly_bounded();
	test_android10_loaded_cold_start();
	test_low_fps_backoff_not_bypassed_by_idle();
	printf("All 16 Android VSync adaptive period & pacer linkage suites passed.\n");
	return 0;
}
"""


def main():
    presenter_src = (ROOT / "libobs-opengl/android-vsync-presenter.c").read_text(encoding="utf8")
    pacer_src = extract_c_block(
        presenter_src,
        "static bool pacer_decide(",
        "\nstatic void wake_presenter(",
    )
    cc = shutil.which("clang") or shutil.which("gcc") or shutil.which("cc")
    if not cc:
        raise SystemExit("A C compiler (clang/gcc/cc) is required")
    with tempfile.TemporaryDirectory() as temp:
        src = Path(temp) / "test_vsync_period.c"
        exe = src.with_suffix(".exe")
        src.write_text(TEST_C.replace("PACER_DECIDE_SOURCE", pacer_src), encoding="utf8")
        subprocess.run(
            [
                cc,
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                str(ROOT / "libobs-opengl"),
                str(src),
                "-o",
                str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
