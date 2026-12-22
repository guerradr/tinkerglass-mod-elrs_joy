/*
 * Status-file and snapshot text formatting for the ELRS Joy mod (no SDK dependency,
 * host-testable). The output is what tg_status_parse reads (tg_status.h keys).
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef JOY_STATUS_H
#define JOY_STATUS_H

#include <stdbool.h>
#include <stddef.h>
#include "elrs_joy.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    elrs_joy_state_t state;
    const elrs_joy_stats_t *stats;
    const rc_snapshot_t *snap;
    bool link_ok;
    int req_rate_hz;
    int req_channels;
    const char *target_ip;      /* "" = discovery */
    const char *error;          /* for ELRS_JOY_ERROR, optional */
} joy_status_input_t;

/* Build the full run/<id>/status text, beginning with self_lines (from tg_status_self / "pid=..").
 * Lines: tone, value, detail, short. Writes only ASCII, bounded by cap (truncates safely). */
void joy_status_format(char *out, size_t cap, const char *self_lines, const joy_status_input_t *in);

/* Stable compact one-liners for logs: "ACTIVE 250 Hz" etc. Useful in tests/host harness. */
const char *joy_tone_name(elrs_joy_state_t state);   /* grey|green|red|amber */

#ifdef __cplusplus
}
#endif

#endif /* JOY_STATUS_H */
