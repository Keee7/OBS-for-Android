/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define ANDROID_VSYNC_MIN_PERIOD_NS UINT64_C(3000000)                /* ~333 Hz upper bound */
#define ANDROID_VSYNC_MAX_PERIOD_NS UINT64_C(50000000)               /* 20 Hz lower bound */
#define ANDROID_VSYNC_DEFAULT_PERIOD_NS UINT64_C(16666667)           /* 60 Hz fallback */
#define ANDROID_VSYNC_REPROBE_IDLE_GAP_NS UINT64_C(500000000)        /* 500 ms idle / bg-resume gap */
#define ANDROID_VSYNC_PERIODIC_REPROBE_NS UINT64_C(2000000000)       /* 2 s periodic check on legacy path */
#define ANDROID_VSYNC_OVERRUN_BACKOFF_NS UINT64_C(10000000000)       /* 10 s backoff when quiet probe confirms unchanged */
#define ANDROID_VSYNC_COLD_OVERRUN_NS UINT64_C(4000000)              /* 4 ms overrun guard before any trusted period */
#define ANDROID_VSYNC_CONFIRM_SAMPLES 3                              /* sliding window size */
#define ANDROID_VSYNC_PROBE_MAX_STEPS 12                             /* cap probe burst on erratic/overrun clocks */
#define ANDROID_VSYNC_QUIET_PROBE_MAX_TICKS 4                        /* max ticks holding swap for clean measurement */
#define ANDROID_VSYNC_OVERRUN_QUIET_TRIGGER 2                        /* overruns during active probe before quiet mode */
#define ANDROID_VSYNC_TOLERANCE_DIV 12ULL                            /* ~8.3% relative tolerance */
#define ANDROID_VSYNC_TOLERANCE_MIN_NS UINT64_C(300000)              /* 0.3 ms minimum tolerance */

/* Source/trustworthiness of the interval leading into a VSync callback. */
enum android_vsync_cb_kind {
	/* Armed from idle via wake_fd: dt includes inter-frame idle time; never sampled,
	 * does not consume active probe steps. */
	ANDROID_VSYNC_CB_IDLE = 0,
	/* Armed back-to-back from the previous VSync within the frame budget: dt measures
	 * hardware VSync spacing (barring missed callbacks); sampled and consumes probe steps. */
	ANDROID_VSYNC_CB_CONSECUTIVE = 1,
	/* Armed back-to-back after a slow present/swap overrun (>= 75% of eff_td): dt may be
	 * inflated by GPU/driver stall; never sampled, still consumes probe steps to keep
	 * probing strictly bounded under sustained load. */
	ANDROID_VSYNC_CB_OVERRUN = 2,
};

/* Adaptive display VSync period estimator for Android Choreographer callbacks.
 *
 * Handles:
 *  - API 33+ timeline deltas (live_period_ns) with fallback to legacy probing if timeline_len < 2.
 *  - API 30-32 AChoreographer_registerRefreshRateCallback (reported_period_ns), while still
 *    detecting silent LTPO / dynamic refresh-rate shifts where Choreographer cadence diverges
 *    from a stale reported period.
 *  - API 29 (Android 10) legacy callbacks with no refresh-rate callback at all.
 *  - First missed callback (both valid-multiple e.g. 2x period and out-of-range stalls > 50 ms)
 *    and high-refresh jitter by requiring a sliding 3-sample mean-consistent cluster.
 *  - Slow present/swap overrun isolation with a bounded quiet-probe escape hatch so sustained
 *    medium load (e.g. 7 ms swap after 120->60 Hz drop) still converges without misclassifying
 *    slow swaps on a true 120 Hz display.
 *  - Strict 12-step probe termination across overruns, >=500 ms stalls, and backward clocks.
 */
struct android_vsync_period_tracker {
	uint64_t reported_period_ns;
	uint64_t live_period_ns;
	uint64_t probed_period_ns;
	bool probed_overrides_reported;

	uint64_t last_frame_time_ns;
	uint64_t last_probe_done_ns;
	uint64_t last_quiet_probe_ns;
	bool has_last_frame_time;
	bool has_last_probe_done;
	bool has_last_quiet_probe;

	bool probe_active;
	bool reprobe_requested;
	bool probe_quiet;
	bool overrun_backoff;
	bool fault_capped;
	uint8_t probe_steps;
	uint8_t probe_overruns;
	uint8_t probe_quiet_ticks;

	uint64_t cand_samples[ANDROID_VSYNC_CONFIRM_SAMPLES];
	uint8_t cand_count;
};

static inline bool android_vsync_valid_period(uint64_t ns)
{
	return ns >= ANDROID_VSYNC_MIN_PERIOD_NS && ns <= ANDROID_VSYNC_MAX_PERIOD_NS;
}

static inline bool android_vsync_periods_close(uint64_t a, uint64_t b)
{
	const uint64_t lo = (a < b) ? a : b;
	const uint64_t diff = (a > b) ? (a - b) : (b - a);
	uint64_t tol = lo / ANDROID_VSYNC_TOLERANCE_DIV;
	if (tol < ANDROID_VSYNC_TOLERANCE_MIN_NS)
		tol = ANDROID_VSYNC_TOLERANCE_MIN_NS;
	return diff <= tol;
}

static inline uint64_t android_vsync_period_effective(const struct android_vsync_period_tracker *t)
{
	if (android_vsync_valid_period(t->live_period_ns))
		return t->live_period_ns;
	if (t->probed_overrides_reported && android_vsync_valid_period(t->probed_period_ns))
		return t->probed_period_ns;
	if (android_vsync_valid_period(t->reported_period_ns))
		return t->reported_period_ns;
	if (android_vsync_valid_period(t->probed_period_ns))
		return t->probed_period_ns;
	return ANDROID_VSYNC_DEFAULT_PERIOD_NS;
}

static inline bool android_vsync_period_has_trusted(const struct android_vsync_period_tracker *t)
{
	return android_vsync_valid_period(t->live_period_ns) || android_vsync_valid_period(t->reported_period_ns) ||
	       android_vsync_valid_period(t->probed_period_ns);
}

/* Frame-budget overrun threshold for classifying a back-to-back callback as OVERRUN.
 * Before any trusted period exists (Android 10 cold start), use a conservative 4 ms guard
 * so heavy first-frame swaps (e.g. 10 ms on a 120 Hz panel) cannot silently miss high-refresh
 * edges and lock in 60 Hz, while fast swaps (<= 3.5 ms) still probe with zero held frames. */
static inline uint64_t android_vsync_period_overrun_threshold(const struct android_vsync_period_tracker *t)
{
	if (android_vsync_period_has_trusted(t))
		return (android_vsync_period_effective(t) * 3ULL) / 4ULL;
	return ANDROID_VSYNC_COLD_OVERRUN_NS;
}

static inline bool android_vsync_period_quiet_allowed(const struct android_vsync_period_tracker *t,
						      uint64_t frame_time_ns)
{
	if (!android_vsync_period_has_trusted(t) || !t->overrun_backoff || !t->has_last_quiet_probe)
		return true;
	return frame_time_ns > t->last_quiet_probe_ns &&
	       (frame_time_ns - t->last_quiet_probe_ns) >= ANDROID_VSYNC_OVERRUN_BACKOFF_NS;
}

static inline bool android_vsync_period_needs_next_vsync(const struct android_vsync_period_tracker *t)
{
	return t->probe_active;
}

/* Called once per presenter_handle_vsync(): returns true when swaps should be briefly held
 * (at most ANDROID_VSYNC_QUIET_PROBE_MAX_TICKS VSyncs) so a quiet probe can sample true
 * hardware VSync spacing uncontaminated by sustained slow swaps. */
static inline bool android_vsync_period_consume_quiet_hold(struct android_vsync_period_tracker *t)
{
	if (!t->probe_active || !t->probe_quiet)
		return false;
	if (t->probe_quiet_ticks >= ANDROID_VSYNC_QUIET_PROBE_MAX_TICKS) {
		t->probe_quiet = false;
		return false;
	}
	t->probe_quiet_ticks++;
	return true;
}

static inline void android_vsync_period_reset_probe_state(struct android_vsync_period_tracker *t, bool active,
							  bool quiet)
{
	t->probe_active = active;
	t->probe_quiet = active && quiet;
	t->probe_quiet_ticks = 0;
	t->probe_overruns = 0;
	t->probe_steps = 0;
	t->cand_count = 0;
}

static inline void android_vsync_period_request_reprobe(struct android_vsync_period_tracker *t)
{
	t->reprobe_requested = true;
	t->overrun_backoff = false;
	t->fault_capped = false;
	t->cand_count = 0;
}

static inline void android_vsync_period_suspend_probe(struct android_vsync_period_tracker *t)
{
	if (t->probe_active) {
		android_vsync_period_reset_probe_state(t, false, false);
		t->reprobe_requested = true;
	}
}

static inline bool android_vsync_period_on_refresh_rate(struct android_vsync_period_tracker *t, uint64_t period_ns)
{
	if (!android_vsync_valid_period(period_ns))
		return false;
	/* Idempotent on duplicate reports: never cancel an in-flight reprobe, stale-override,
	 * or API 33+ live timeline period when the OS merely resends the same nominal rate. */
	if (period_ns == t->reported_period_ns)
		return false;
	t->reported_period_ns = period_ns;
	/* Clear stale live/override state so explicit OS refresh-rate updates take effect immediately. */
	t->live_period_ns = 0;
	t->probed_overrides_reported = false;
	t->reprobe_requested = false;
	t->overrun_backoff = false;
	t->fault_capped = false;
	android_vsync_period_reset_probe_state(t, false, false);
	if (t->has_last_frame_time) {
		t->last_probe_done_ns = t->last_frame_time_ns;
		t->has_last_probe_done = true;
	}
	return true;
}

static inline bool android_vsync_period_commit_probe(struct android_vsync_period_tracker *t, uint64_t confirmed_ns,
						     uint64_t frame_time_ns)
{
	const bool had_probed = android_vsync_valid_period(t->probed_period_ns);
	const bool prev_override = t->probed_overrides_reported;
	const bool was_quiet = t->probe_quiet;
	const uint64_t prev_eff = android_vsync_period_effective(t);
	bool significant = false;

	if (!had_probed || !android_vsync_periods_close(confirmed_ns, t->probed_period_ns)) {
		t->probed_period_ns = confirmed_ns;
		significant = true;
	} else {
		/* Same refresh-rate bucket: lightly smooth toward true hardware period without log spam. */
		t->probed_period_ns = (t->probed_period_ns * 3ULL + confirmed_ns + 2ULL) / 4ULL;
	}

	if (android_vsync_valid_period(t->reported_period_ns)) {
		/* Keep exact OS-reported period when probe agrees; override only on clear divergence
		 * (e.g. Android 11-12 LTPO changing VSync cadence without firing refreshRateCallback). */
		t->probed_overrides_reported = !android_vsync_periods_close(confirmed_ns, t->reported_period_ns);
	} else {
		t->probed_overrides_reported = false;
	}

	android_vsync_period_reset_probe_state(t, false, false);
	t->fault_capped = false;
	t->last_probe_done_ns = frame_time_ns;
	t->has_last_probe_done = true;

	const uint64_t new_eff = android_vsync_period_effective(t);
	const bool changed = (prev_override != t->probed_overrides_reported) ||
			     (!had_probed && !android_vsync_valid_period(t->reported_period_ns)) ||
			     (significant && !android_vsync_periods_close(prev_eff, new_eff));

	/* If a quiet probe confirmed the rate did NOT change (sustained GPU overload at the
	 * same refresh rate), back off quiet probing to 10 s across all trigger paths. */
	if (was_quiet) {
		t->last_quiet_probe_ns = frame_time_ns;
		t->has_last_quiet_probe = true;
	}
	t->overrun_backoff = was_quiet && !changed;
	return changed;
}

static inline void android_vsync_period_finish_probe_if_capped(struct android_vsync_period_tracker *t,
							       uint64_t frame_time_ns, bool set_overrun_backoff,
							       bool set_fault_capped)
{
	if (t->probe_active && t->probe_steps >= ANDROID_VSYNC_PROBE_MAX_STEPS) {
		const bool was_quiet = t->probe_quiet;
		android_vsync_period_reset_probe_state(t, false, false);
		t->last_probe_done_ns = frame_time_ns;
		t->has_last_probe_done = true;
		if (was_quiet) {
			t->last_quiet_probe_ns = frame_time_ns;
			t->has_last_quiet_probe = true;
		}
		if (set_overrun_backoff)
			t->overrun_backoff = true;
		if (set_fault_capped)
			t->fault_capped = true;
	}
}

static inline uint64_t android_vsync_period_on_legacy_cb(struct android_vsync_period_tracker *t, uint64_t frame_time_ns,
							 enum android_vsync_cb_kind kind, bool *out_changed)
{
	bool changed = false;
	const bool clock_backward = t->has_last_frame_time && (frame_time_ns <= t->last_frame_time_ns);
	const uint64_t dt =
		(t->has_last_frame_time && frame_time_ns > t->last_frame_time_ns)
			? (frame_time_ns - t->last_frame_time_ns)
			: 0ULL;
	/* Never treat a slow-swap OVERRUN stall as an idle resume; keep OVERRUN strictly bounded. */
	const bool idle_gap = (kind != ANDROID_VSYNC_CB_OVERRUN) && (dt >= ANDROID_VSYNC_REPROBE_IDLE_GAP_NS);

	if (!t->has_last_frame_time || t->reprobe_requested) {
		t->reprobe_requested = false;
		t->fault_capped = false;
		android_vsync_period_reset_probe_state(t, true, false);
		t->last_frame_time_ns = frame_time_ns;
		t->has_last_frame_time = true;
		if (out_changed)
			*out_changed = false;
		return android_vsync_period_effective(t);
	}

	if (clock_backward || idle_gap) {
		t->cand_count = 0;
		t->last_frame_time_ns = frame_time_ns;
		t->has_last_frame_time = true;
		if (kind == ANDROID_VSYNC_CB_IDLE && idle_gap) {
			/* Genuine idle / background-to-foreground resume: always start a fresh probe. */
			t->overrun_backoff = false;
			t->fault_capped = false;
			android_vsync_period_reset_probe_state(t, true, false);
		} else if (t->probe_active) {
			/* Repeated backward timestamps or >=500 ms stalls during an active probe:
			 * consume probe steps so abnormal clocks cannot bypass the 12-step cap. */
			t->probe_steps++;
			android_vsync_period_finish_probe_if_capped(t, frame_time_ns, true, true);
		} else if (!t->fault_capped) {
			/* Single process freeze (idle_gap) or clock glitch: start one bounded probe. */
			android_vsync_period_reset_probe_state(t, true, false);
			t->probe_steps = 1;
		}
		if (out_changed)
			*out_changed = false;
		return android_vsync_period_effective(t);
	}

	/* Forward timestamp within normal range: clear any latched abnormal-clock cap. */
	t->fault_capped = false;

	const uint64_t eff = android_vsync_period_effective(t);
	const bool has_known =
		android_vsync_valid_period(t->probed_period_ns) || android_vsync_valid_period(t->reported_period_ns);

	if (kind == ANDROID_VSYNC_CB_CONSECUTIVE) {
		if (t->probe_active)
			t->probe_steps++;

		if (!android_vsync_valid_period(dt)) {
			/* Missed multiple VSyncs (> 50 ms) or duplicate callback (< 3 ms):
			 * discard sample and keep probing up to ANDROID_VSYNC_PROBE_MAX_STEPS. */
			t->cand_count = 0;
			if (!t->probe_active && !has_known) {
				android_vsync_period_reset_probe_state(t, true, false);
				t->probe_steps = 1;
			}
			android_vsync_period_finish_probe_if_capped(t, frame_time_ns, false, false);
		} else {
			/* Maintain a sliding window of the latest 3 consecutive valid intervals and
			 * confirm when all 3 agree with their window mean. */
			if (t->cand_count < ANDROID_VSYNC_CONFIRM_SAMPLES) {
				t->cand_samples[t->cand_count++] = dt;
			} else {
				t->cand_samples[0] = t->cand_samples[1];
				t->cand_samples[1] = t->cand_samples[2];
				t->cand_samples[2] = dt;
			}

			bool confirmed_window = false;
			uint64_t mean = 0;
			if (t->cand_count == ANDROID_VSYNC_CONFIRM_SAMPLES) {
				mean = (t->cand_samples[0] + t->cand_samples[1] + t->cand_samples[2] + 1ULL) / 3ULL;
				confirmed_window =
					android_vsync_periods_close(t->cand_samples[0], mean) &&
					android_vsync_periods_close(t->cand_samples[1], mean) &&
					android_vsync_periods_close(t->cand_samples[2], mean);
			}

			if (confirmed_window) {
				changed = android_vsync_period_commit_probe(t, mean, frame_time_ns);
			} else {
				if (!t->probe_active && (!has_known || !android_vsync_periods_close(dt, eff))) {
					t->probe_active = true;
					t->probe_quiet = false;
					t->probe_quiet_ticks = 0;
					t->probe_overruns = 0;
					t->probe_steps = 1;
				}
				android_vsync_period_finish_probe_if_capped(t, frame_time_ns, false, false);
			}
		}
	} else if (kind == ANDROID_VSYNC_CB_OVERRUN) {
		/* Previous callback overran its frame budget (e.g. blocking eglSwapBuffers or
		 * multi-swapchain GPU stall): drop the contaminated interval so slow presents
		 * never masquerade as a lower refresh rate. */
		t->cand_count = 0;
		if (t->probe_active) {
			t->probe_steps++;
			if (!t->probe_quiet && t->probe_quiet_ticks < ANDROID_VSYNC_QUIET_PROBE_MAX_TICKS) {
				t->probe_overruns++;
				/* Enter quiet mode after 2 overruns within this probe burst only when
				 * quiet-probe backoff permits (prevents IDLE 2 s probes from bypassing
				 * the 10 s quiet-probe backoff under sustained low-FPS overload). */
				if (t->probe_overruns >= ANDROID_VSYNC_OVERRUN_QUIET_TRIGGER &&
				    android_vsync_period_quiet_allowed(t, frame_time_ns))
					t->probe_quiet = true;
			}
			android_vsync_period_finish_probe_if_capped(t, frame_time_ns, true, false);
		} else {
			/* Sustained OVERRUN (e.g. 7 ms swap after silent 120->60 Hz drop where
			 * 7 ms >= 6.25 ms stale threshold): after the cooldown elapses with no clean
			 * confirmation, launch a brief 3-tick quiet probe to measure the true display
			 * period without swap contamination. */
			const uint64_t cooldown = t->overrun_backoff ? ANDROID_VSYNC_OVERRUN_BACKOFF_NS
								     : ANDROID_VSYNC_PERIODIC_REPROBE_NS;
			const bool due = !t->has_last_probe_done ||
					 (frame_time_ns > t->last_probe_done_ns &&
					  (frame_time_ns - t->last_probe_done_ns) >= cooldown);
			if (due && android_vsync_period_quiet_allowed(t, frame_time_ns))
				android_vsync_period_reset_probe_state(t, true, true);
		}
	} else {
		/* ANDROID_VSYNC_CB_IDLE (armed from idle via wake_fd): dt includes inter-frame idle
		 * time and must never be sampled as a 1-VSync interval. Start a short back-to-back
		 * probe burst if periodic verification is due or if dt is strictly shorter than eff
		 * (proving the display stepped up to a faster refresh rate). */
		t->cand_count = 0;
		t->probe_steps = 0;
		t->probe_overruns = 0;
		t->probe_quiet = false;
		t->probe_quiet_ticks = 0;
		const bool periodic_due =
			!t->has_last_probe_done ||
			(frame_time_ns > t->last_probe_done_ns &&
			 (frame_time_ns - t->last_probe_done_ns) >= ANDROID_VSYNC_PERIODIC_REPROBE_NS);
		const bool faster_observed =
			android_vsync_valid_period(dt) && !android_vsync_periods_close(dt, eff) && dt < eff;
		if (periodic_due || faster_observed)
			t->probe_active = true;
	}

	t->last_frame_time_ns = frame_time_ns;
	t->has_last_frame_time = true;
	if (out_changed)
		*out_changed = changed;
	return android_vsync_period_effective(t);
}

static inline uint64_t android_vsync_period_on_timeline(struct android_vsync_period_tracker *t, uint64_t frame_time_ns,
							uint64_t timeline_period_ns, enum android_vsync_cb_kind kind,
							bool *out_changed)
{
	if (android_vsync_valid_period(timeline_period_ns)) {
		const uint64_t prev_eff = android_vsync_period_effective(t);
		t->live_period_ns = timeline_period_ns;
		t->reprobe_requested = false;
		t->overrun_backoff = false;
		t->fault_capped = false;
		android_vsync_period_reset_probe_state(t, false, false);
		t->last_frame_time_ns = frame_time_ns;
		t->has_last_frame_time = true;
		t->last_probe_done_ns = frame_time_ns;
		t->has_last_probe_done = true;
		if (out_changed)
			*out_changed = !android_vsync_periods_close(prev_eff, timeline_period_ns);
		return timeline_period_ns;
	}
	/* API 33+ callback returned < 2 timelines: clear stale live period and reuse legacy probing. */
	t->live_period_ns = 0;
	return android_vsync_period_on_legacy_cb(t, frame_time_ns, kind, out_changed);
}
