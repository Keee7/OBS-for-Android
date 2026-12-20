/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Debug-only correlation trace for dropped_load increments.
 *
 * Enabled once per encoder session by the Android property below; disabled
 * sessions never allocate this state and never read the property per frame.
 * The trace only records frames that actually increment dropped_load, caps
 * emitted lines per session, and reports the totals in a final summary line.
 */
#define MC_DROP_TRACE_PROPERTY "debug.obs.mediacodec.drop_trace"
#define MC_DROP_TRACE_LIMIT 128u

enum mc_drop_reason {
	MC_DROP_REASON_NONE = 0,
	MC_DROP_REASON_GATE_PENDING,
	MC_DROP_REASON_GATE_DEGRADED,
	MC_DROP_REASON_SUBMIT_BUSY,
	MC_DROP_REASON_BACKLOGGED_REPEAT,
};

static inline const char *mc_drop_reason_name(enum mc_drop_reason reason)
{
	switch (reason) {
	case MC_DROP_REASON_GATE_PENDING:
		return "gate_pending";
	case MC_DROP_REASON_GATE_DEGRADED:
		return "gate_degraded";
	case MC_DROP_REASON_SUBMIT_BUSY:
		return "submit_busy";
	case MC_DROP_REASON_BACKLOGGED_REPEAT:
		return "backlogged_repeat";
	default:
		return "none";
	}
}

/* Classify a gate drop after mc_shed_decide() returned true. A pending arm is
 * identified by the real soft limit from shed-policy.h; any other gate drop
 * was admitted by the degraded arm, so no policy threshold is duplicated. */
static inline enum mc_drop_reason mc_drop_gate_reason(uint64_t pending, uint64_t soft_limit)
{
	return pending >= soft_limit ? MC_DROP_REASON_GATE_PENDING : MC_DROP_REASON_GATE_DEGRADED;
}

struct mc_drop_trace {
	uint32_t emitted;
	uint32_t suppressed;
	uint32_t gate;
	uint32_t busy;
};

/* Shared snapshot for both drop paths: captured under the encoder mutex and
 * logged after unlocking. t_sample_ns is the sampling instant (gate entry for
 * path A, submit completion for path B), not the log write time; the logger
 * takes t_epoch_ms itself after unlocking. */
struct mc_drop_snapshot {
	enum mc_drop_reason reason;
	bool emit;
	bool limit_reached;
	int degraded;
	size_t queued;
	size_t queue_bytes;
	uint32_t swap_samples;
	uint32_t trace_seq;
	uint32_t traced;
	uint32_t suppressed;
	int64_t pts;
	int64_t pts_ns;
	uint64_t dropped_load;
	uint64_t pending;
	uint64_t soft_limit;
	uint64_t submitted;
	uint64_t output;
	uint64_t swap_avg_us;
	uint64_t swap_max_us;
	uint64_t t_sample_ns;
	/* Path B only; zero on gate drops. */
	uint64_t submit_us;
	uint64_t busy_ms;
};

/* Call under the encoder mutex. Returns true when this drop fits the cap;
 * *limit_reached is set once, on the first suppressed drop. */
static inline bool mc_drop_trace_record(struct mc_drop_trace *trace, enum mc_drop_reason reason,
					bool *limit_reached)
{
	if (!trace)
		return false;
	if (reason == MC_DROP_REASON_SUBMIT_BUSY)
		trace->busy++;
	else if (reason != MC_DROP_REASON_NONE)
		trace->gate++;
	if (trace->emitted < MC_DROP_TRACE_LIMIT) {
		trace->emitted++;
		return true;
	}
	trace->suppressed++;
	if (limit_reached && trace->suppressed == 1)
		*limit_reached = true;
	return false;
}
