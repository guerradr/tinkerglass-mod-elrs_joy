/*
 * Status-file formatting for the ELRS Joy mod.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "joy_status.h"

#include <stdio.h>
#include <string.h>

const char *joy_tone_name(elrs_joy_state_t state) {
    switch (state) {
    case ELRS_JOY_ACTIVE:   return "green";
    case ELRS_JOY_FAILSAFE: return "red";
    case ELRS_JOY_ERROR:    return "amber";
    case ELRS_JOY_SEARCHING:
    case ELRS_JOY_STOPPED:
    default:                return "grey";
    }
}

void joy_status_format(char *out, size_t cap, const char *self_lines, const joy_status_input_t *in) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!in) return;

    const elrs_joy_stats_t zero_stats = {0};
    const elrs_joy_stats_t *st = in->stats ? in->stats : &zero_stats;

    char value[96] = "";
    char detail[96] = "";
    char shortv[24] = "ELRS Joy";

    switch (in->state) {
    case ELRS_JOY_ACTIVE: {
        int rate = (int)(st->rate_hz + 0.5);
        snprintf(value, sizeof value, "ACTIVE %d Hz", rate);
        snprintf(detail, sizeof detail, "%.15s | P99 %.1f ms | loss %.1f%%",
                 st->source[0] ? st->source : "-", st->jitter_p99_ms, st->loss_pct);
        break;
    }
    case ELRS_JOY_FAILSAFE: {
        snprintf(value, sizeof value, "FAILSAFE");
        snprintf(detail, sizeof detail, "no frames >150 ms from %.15s | P99 %.1f ms",
                 st->source[0] ? st->source : "-", st->jitter_p99_ms);
        break;
    }
    case ELRS_JOY_SEARCHING: {
        snprintf(value, sizeof value, "SEARCHING");
        if (in->target_ip && in->target_ip[0])
            snprintf(detail, sizeof detail, "target %.40s | %d Hz x %d",
                     in->target_ip, in->req_rate_hz, in->req_channels);
        else
            snprintf(detail, sizeof detail, "auto-discover | %d Hz x %d",
                     in->req_rate_hz, in->req_channels);
        break;
    }
    case ELRS_JOY_ERROR:
        snprintf(value, sizeof value, "ERROR");
        snprintf(detail, sizeof detail, "%.90s", in->error && in->error[0] ? in->error : "see logs");
        break;
    case ELRS_JOY_STOPPED:
    default:
        snprintf(value, sizeof value, "Stopped");
        snprintf(detail, sizeof detail, "switch is off");
        break;
    }

    snprintf(out, cap,
             "%s"
             "tone=%s\n"
             "value=%s\n"
             "detail=%s\n"
             "short=%s\n",
             self_lines ? self_lines : "", joy_tone_name(in->state), value, detail, shortv);
}
