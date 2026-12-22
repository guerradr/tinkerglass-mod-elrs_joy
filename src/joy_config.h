/*
 * Config text parsing for the ELRS Joy mod program (no SDK dependency, host-testable).
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef JOY_CONFIG_H
#define JOY_CONFIG_H

#include <stddef.h>
#include "elrs_joy.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Core defaults: 250 Hz (4000 us), 16 channels, UDP 11000, HTTP 80, no fixed target. */
void joy_config_defaults(elrs_joy_config_t *cfg);

/* Apply Tinkerglass config text (key=value lines, keys "rate_hz" 10..1000, "channels" 4..16,
 * "target_ip" dotted IPv4 or empty). Unknown keys are ignored. An invalid value keeps the
 * default for that key, is reported once in err, and makes the return value -1. The first
 * occurrence of a key wins. cfg must already hold defaults or previous values. */
int joy_config_from_text(elrs_joy_config_t *cfg, const char *text, char *err, size_t cap);

/* Requested rate derived from cfg->interval_us (rounded to nearest Hz). */
int joy_config_rate_hz(const elrs_joy_config_t *cfg);

#ifdef __cplusplus
}
#endif

#endif /* JOY_CONFIG_H */
