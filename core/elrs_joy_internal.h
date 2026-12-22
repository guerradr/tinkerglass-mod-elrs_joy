/*
 * Internal helpers shared by elrs_joy.c and its unit tests.
 * SPDX-License-Identifier: MIT
 */
#ifndef ELRS_JOY_INTERNAL_H
#define ELRS_JOY_INTERNAL_H

#include <stdbool.h>
#include <stdint.h>

#include "elrs_joy.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Inter-arrival gap ring used for nearest-rank percentiles. */
typedef struct {
    int64_t gap_us[ELRS_JOY_JITTER_SAMPLES];
    int     pos;
    int     count;
} elrs_joy_jitter_t;

void elrs_joy_jitter_reset(elrs_joy_jitter_t *j);
void elrs_joy_jitter_add_us(elrs_joy_jitter_t *j, int64_t gap_us);  /* gap <= 0 ignored */
/* Nearest-rank percentile (pct in (0,100]): sorted index ceil(pct/100 * n) - 1. 0 for empty. */
double elrs_joy_jitter_percentile_ms(const elrs_joy_jitter_t *j, double pct);
double elrs_joy_jitter_max_ms(const elrs_joy_jitter_t *j);

/* The failsafe predicate used by both the watchdog thread and the snapshot reader.
 * A frame at exactly FAILSAFE_US old is still on time; older is failsafe. */
bool elrs_joy_link_ok_at(uint64_t last_frame_us, uint64_t now_us);

/* Estimated missed frames for one inter-arrival gap against the requested interval:
 * 0 unless gap > 1.5 * interval_us; then nearest whole frames beyond the one expected. */
uint64_t elrs_joy_missed_for_gap(int64_t gap_us, int interval_us);

/* Rolling "loss": the share of expected frames that did not arrive over a window.
 * 0 when expected <= 0 or received >= expected; capped at 100. Delayed bursts that still
 * arrive at the requested average rate count as 0, unlike the per-gap missed estimate. */
double elrs_joy_rate_loss_pct(uint64_t received, double expected);

#ifdef __cplusplus
}
#endif

#endif /* ELRS_JOY_INTERNAL_H */
