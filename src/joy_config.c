/*
 * Config text parsing for the ELRS Joy mod program.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "joy_config.h"

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void joy_config_defaults(elrs_joy_config_t *cfg) {
    elrs_joy_config_default(cfg);
}

int joy_config_rate_hz(const elrs_joy_config_t *cfg) {
    if (!cfg || cfg->interval_us <= 0) return 0;
    return (int)((1000000L + cfg->interval_us / 2) / cfg->interval_us);
}

static void trim(char *s) {
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = 0;
    size_t i = 0;
    while (s[i] && isspace((unsigned char)s[i])) i++;
    if (i) memmove(s, s + i, n - i + 1);
}

/* Strict decimal integer (optional +, digits only), returns false on anything else. */
static bool parse_int(const char *s, int *out) {
    if (!s || !*s) return false;
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (errno || !end || *end || v < -1000000 || v > 1000000) return false;
    *out = (int)v;
    return true;
}

int joy_config_from_text(elrs_joy_config_t *cfg, const char *text, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!cfg || !text) return 0;
    bool seen_rate = false, seen_ch = false, seen_ip = false;
    bool bad = false;

    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char line[512];
        if (len >= sizeof line) len = sizeof line - 1;
        memcpy(line, p, len);
        line[len] = 0;
        p = nl ? nl + 1 : p + strlen(p);
        trim(line);
        if (!line[0] || line[0] == '#' || line[0] == ';') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = line, *val = eq + 1;
        trim(key);
        trim(val);

        if (!strcmp(key, "rate_hz") && !seen_rate) {
            seen_rate = true;
            int hz = 0;
            if (parse_int(val, &hz) && hz >= ELRS_JOY_MIN_RATE_HZ && hz <= ELRS_JOY_MAX_RATE_HZ) {
                cfg->interval_us = (int)((1000000L + hz / 2) / hz);
            } else {
                bad = true;
                if (err && !err[0])
                    snprintf(err, cap, "rate_hz \"%.40s\" ignored - use %d to %d",
                             val, ELRS_JOY_MIN_RATE_HZ, ELRS_JOY_MAX_RATE_HZ);
            }
        } else if (!strcmp(key, "channels") && !seen_ch) {
            seen_ch = true;
            int ch = 0;
            if (parse_int(val, &ch) && ch >= 4 && ch <= 16) {
                cfg->channels = ch;
            } else {
                bad = true;
                if (err && !err[0])
                    snprintf(err, cap, "channels \"%.40s\" ignored - use 4 to 16", val);
            }
        } else if (!strcmp(key, "target_ip") && !seen_ip) {
            seen_ip = true;
            if (strlen(val) < sizeof cfg->target_ip) {
                snprintf(cfg->target_ip, sizeof cfg->target_ip, "%s", val);
            } else {
                bad = true;
                if (err && !err[0]) snprintf(err, cap, "target_ip too long - ignored");
            }
        }
        /* unknown keys are ignored (forward compatible) */
    }
    return bad ? -1 : 0;
}
