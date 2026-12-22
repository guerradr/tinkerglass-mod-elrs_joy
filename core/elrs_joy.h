/*
 * elrs_joy — portable core for ExpressLRS Wi-Fi joystick input.
 *
 * Reads the WiFi joystick stream of an ExpressLRS TX module (UDP 11000, activated by
 * POST /udpcontrol "action=joystick_begin&interval=<us>&channels=<n>") and publishes a
 * normalized, lock-free rc_snapshot_t. No UI or Tinkerglass dependencies.
 *
 * The ELRS/Crossfire protocol engine and HTTP POST client are vendored unmodified from
 * juricabi/ELRS-Crossfire-WiFi-Joystick-Linux (MIT), see vendor/elrs_ref/. This module owns
 * the socket loop, activation worker, normalization, stats, failsafe watchdog and snapshot.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef ELRS_JOY_H
#define ELRS_JOY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ELRS_JOY_UDP_PORT         11000u
#define ELRS_JOY_HTTP_PORT        80u
#define ELRS_JOY_FAILSAFE_US      150000u   /* silence after which link_ok goes false */
#define ELRS_JOY_DEFAULT_RATE_HZ  250
#define ELRS_JOY_DEFAULT_INTERVAL_US 4000   /* 250 Hz */
#define ELRS_JOY_DEFAULT_CHANNELS 16
#define ELRS_JOY_MAX_CHANNELS     16
#define ELRS_JOY_MIN_RATE_HZ      10
#define ELRS_JOY_MAX_RATE_HZ      1000
#define ELRS_JOY_JITTER_SAMPLES   512

/* The stable data contract consumed by the UI, the mod stream and (later) StickTime. */
typedef struct {
    float    ch[16];      /* CH1 roll, CH2 pitch, CH3 throttle 0..1, CH4 yaw, CH5..16: -1..+1 */
    uint64_t stamp_us;    /* CLOCK_MONOTONIC receive timestamp of the last applied frame */
    uint32_t seq;         /* publication sequence: one per applied frame + failsafe transitions */
    bool     link_ok;     /* false after FAILSAFE_US of silence or disconnect */
} rc_snapshot_t;

typedef enum {
    ELRS_JOY_STOPPED = 0,
    ELRS_JOY_SEARCHING,   /* listening, no module locked yet (or lock lost) */
    ELRS_JOY_ACTIVE,      /* frames arriving, link_ok true */
    ELRS_JOY_FAILSAFE,    /* was streaming, > FAILSAFE_US without valid frames */
    ELRS_JOY_ERROR
} elrs_joy_state_t;

typedef struct {
    char     target_ip[64];   /* dotted IPv4, "" = find the module by its UDP beacon */
    int      interval_us;     /* requested frame interval: 1000..100000 (default 4000 = 250 Hz) */
    int      channels;        /* requested channels: 4..16 (default 16) */
    uint16_t udp_port;        /* local UDP port to bind (default 11000) */
    uint16_t http_port;       /* module HTTP control port (default 80) */
} elrs_joy_config_t;

/* Rolling statistics, separate from the fixed rc_snapshot_t contract. */
typedef struct {
    elrs_joy_state_t state;
    double   rate_hz;         /* applied frames in the last 1 s */
    double   jitter_p50_ms;   /* nearest-rank over the last JITTER_SAMPLES inter-arrival gaps */
    double   jitter_p99_ms;
    double   jitter_max_ms;
    double   loss_pct;        /* rolling rate deficit: missing frames vs the requested interval */
    double   interval_ms;     /* requested interval */
    int      channels;        /* requested channels */
    uint64_t frames;          /* valid frames applied since create */
    uint64_t missed;          /* estimated missed frames since create */
    uint64_t malformed;       /* protocol frames rejected by the parser */
    uint64_t beacons;         /* module beacons seen */
    char     source[16];      /* locked module IP, "" when none yet */
    char     detail[80];      /* protocol state detail from the reference engine */
} elrs_joy_stats_t;

/* Log callback. Called from the receive thread while running, and from the caller during
 * elrs_joy_stop() after the receive thread has been joined; not concurrently. */
typedef void (*elrs_joy_log_fn)(void *ud, const char *line);

typedef struct elrs_joy elrs_joy_t;

/* Fill a default config: discovery, 250 Hz, 16 channels, UDP 11000, HTTP 80. */
void elrs_joy_config_default(elrs_joy_config_t *cfg);

/* Check a config. Returns 0 when valid; -1 and a message in err when not. */
int elrs_joy_config_check(const elrs_joy_config_t *cfg, char *err, size_t cap);

/* Start listening and return the context, or NULL with err set (invalid config, UDP port in
 * use, thread/socket failure). The module is released by elrs_joy_stop()/elrs_joy_destroy(). */
elrs_joy_t *elrs_joy_create(const elrs_joy_config_t *cfg, elrs_joy_log_fn log, void *log_ud,
                            char *err, size_t cap);

/* Stop listening and release the module (POST action=joystick_end per the reference R14 rules).
 * Waits at most WIFI_RELEASE_WAIT_US for the release answers. Idempotent. The snapshot becomes
 * STOPPED with zeroed channels, link_ok false. */
void elrs_joy_stop(elrs_joy_t *ctx);

/* elrs_joy_stop() if not yet stopped, then end the worker and free. NULL is fine. */
void elrs_joy_destroy(elrs_joy_t *ctx);

/* Copy the latest snapshot without blocking the writer (atomic seqlock). Applies the 150 ms
 * failsafe at read time: if the last frame is older than FAILSAFE_US the returned snapshot has
 * link_ok false and zeroed channels. Returns false only when ctx or out is NULL. */
bool elrs_joy_get_snapshot(const elrs_joy_t *ctx, rc_snapshot_t *out);

/* Copy the latest rolling stats. Returns false for NULL. */
bool elrs_joy_get_stats(const elrs_joy_t *ctx, elrs_joy_stats_t *out);

const char *elrs_joy_state_name(elrs_joy_state_t state);   /* "stopped", "searching", ... */

/* Pure helper: convert raw module channels (0..32767) to the normalized contract.
 * CH1/2/4 and CH5..16 use the reference raw->stick mapping (-1..+1); CH3 throttle is raw/32767
 * clamped to 0..1. Channels >= n and ch[16] beyond n are set to 0. */
void elrs_joy_normalize_channels(const uint16_t raw[16], int n, float ch[16]);

#ifdef __cplusplus
}
#endif

#endif /* ELRS_JOY_H */
