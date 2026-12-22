/*
 * Host unit tests for the mod's SDK-independent logic: config parsing, status text, wire record.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "elrs_joy.h"
#include "joy_config.h"
#include "joy_status.h"
#include "joy_wire.h"

static int t_fail, t_count;
#define CHECK(cond) do { t_count++; if (!(cond)) { t_fail++; \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_NEAR(a, b, eps) do { double _a = (a), _b = (b); t_count++; \
    if (_a - _b > (eps) || _b - _a > (eps)) { t_fail++; \
    fprintf(stderr, "%s:%d: %s == %g, expected %g (+-%g)\n", __FILE__, __LINE__, #a, _a, _b, (double)(eps)); } } while (0)

static void test_config(void) {
    elrs_joy_config_t c;
    char err[160];
    joy_config_defaults(&c);
    CHECK(c.interval_us == 4000);
    CHECK(c.channels == 16);
    CHECK(c.udp_port == 11000 && c.http_port == 80);
    CHECK(c.target_ip[0] == 0);
    CHECK(joy_config_rate_hz(&c) == 250);

    /* Realistic Tinkerglass config file */
    err[0] = 0;
    int r = joy_config_from_text(&c,
        "rate_hz=500\n"
        "channels=8\n"
        "target_ip=192.168.4.2\n"
        "unknown_key=whatever\n", err, sizeof err);
    CHECK(r == 0 && err[0] == 0);
    CHECK(c.interval_us == 2000);
    CHECK(c.channels == 8);
    CHECK(!strcmp(c.target_ip, "192.168.4.2"));
    CHECK(joy_config_rate_hz(&c) == 500);
    CHECK(elrs_joy_config_check(&c, err, sizeof err) == 0);

    /* Whitespace, CRLF, comments, blank lines */
    joy_config_defaults(&c);
    r = joy_config_from_text(&c, "  rate_hz = 333 \r\n# comment\n\n channels = 4 \r\n target_ip = 10.0.0.7 \r\n", err, sizeof err);
    CHECK(r == 0);
    CHECK(c.interval_us == 3003);
    CHECK(c.channels == 4);
    CHECK(!strcmp(c.target_ip, "10.0.0.7"));
    CHECK(joy_config_rate_hz(&c) == 333);
    CHECK(elrs_joy_config_check(&c, err, sizeof err) == 0);

    /* Invalid values: keep the default for that key and report once; first key wins */
    joy_config_defaults(&c);
    err[0] = 0;
    r = joy_config_from_text(&c, "rate_hz=5\nchannels=99\ntarget_ip=10.0.0.7\ntarget_ip=10.0.0.8\n", err, sizeof err);
    CHECK(r == -1);
    CHECK(strstr(err, "rate_hz") != NULL);
    CHECK(c.interval_us == 4000);
    CHECK(c.channels == 16);
    CHECK(!strcmp(c.target_ip, "10.0.0.7"));   /* first wins, second ignored */

    joy_config_defaults(&c);
    r = joy_config_from_text(&c, "rate_hz=2501\n", err, sizeof err);
    CHECK(r == -1 && c.interval_us == 4000);
    r = joy_config_from_text(&c, "channels=3\n", err, sizeof err);
    CHECK(r == -1 && c.channels == 16);

    /* Invalid IP passes text parsing but is caught by the core config check */
    joy_config_defaults(&c);
    r = joy_config_from_text(&c, "target_ip=not.an.ip\n", err, sizeof err);
    CHECK(r == 0);
    CHECK(elrs_joy_config_check(&c, err, sizeof err) == -1);

    /* Empty target is discovery */
    joy_config_defaults(&c);
    r = joy_config_from_text(&c, "target_ip=\n", err, sizeof err);
    CHECK(r == 0 && c.target_ip[0] == 0);
}

static void test_status(void) {
    const char *self = "pid=42\nstart=99\n";
    elrs_joy_stats_t st;
    memset(&st, 0, sizeof st);
    rc_snapshot_t snap;
    memset(&snap, 0, sizeof snap);
    char out[768];

    st.state = ELRS_JOY_ACTIVE;
    st.rate_hz = 250.2;
    st.jitter_p99_ms = 1.24;
    st.loss_pct = 0.0;
    snprintf(st.source, sizeof st.source, "192.168.4.2");
    joy_status_input_t in;
    memset(&in, 0, sizeof in);
    in.state = ELRS_JOY_ACTIVE;
    in.stats = &st;
    in.snap = &snap;
    in.link_ok = true;
    in.req_rate_hz = 250;
    in.req_channels = 16;
    in.target_ip = "";
    joy_status_format(out, sizeof out, self, &in);
    CHECK(!strcmp(out,
        "pid=42\nstart=99\n"
        "tone=green\n"
        "value=ACTIVE 250 Hz\n"
        "detail=192.168.4.2 | P99 1.2 ms | loss 0.0%\n"
        "short=ELRS Joy\n"));

    in.state = ELRS_JOY_SEARCHING;
    joy_status_format(out, sizeof out, self, &in);
    CHECK(strstr(out, "tone=grey\n") != NULL);
    CHECK(strstr(out, "value=SEARCHING\n") != NULL);
    CHECK(strstr(out, "detail=auto-discover | 250 Hz x 16\n") != NULL);

    in.target_ip = "10.0.0.9";
    joy_status_format(out, sizeof out, self, &in);
    CHECK(strstr(out, "detail=target 10.0.0.9 | 250 Hz x 16\n") != NULL);

    in.state = ELRS_JOY_FAILSAFE;
    in.link_ok = false;
    joy_status_format(out, sizeof out, self, &in);
    CHECK(strstr(out, "tone=red\n") != NULL);
    CHECK(strstr(out, "value=FAILSAFE\n") != NULL);
    CHECK(strstr(out, "detail=no frames >150 ms from 192.168.4.2 | P99 1.2 ms\n") != NULL);

    in.state = ELRS_JOY_ERROR;
    in.error = "UDP port 11000 in use";
    joy_status_format(out, sizeof out, self, &in);
    CHECK(strstr(out, "tone=amber\n") != NULL);
    CHECK(strstr(out, "value=ERROR\n") != NULL);
    CHECK(strstr(out, "detail=UDP port 11000 in use\n") != NULL);

    in.state = ELRS_JOY_STOPPED;
    joy_status_format(out, sizeof out, self, &in);
    CHECK(strstr(out, "tone=grey\n") != NULL);
    CHECK(strstr(out, "value=Stopped\n") != NULL);

    /* Truncation never overruns and stays terminated */
    char tiny[24];
    memset(tiny, 'x', sizeof tiny);
    in.state = ELRS_JOY_ACTIVE;
    joy_status_format(tiny, sizeof tiny, self, &in);
    CHECK(strlen(tiny) == sizeof tiny - 1);

    CHECK(!strcmp(joy_tone_name(ELRS_JOY_ACTIVE), "green"));
    CHECK(!strcmp(joy_tone_name(ELRS_JOY_FAILSAFE), "red"));
    CHECK(!strcmp(joy_tone_name(ELRS_JOY_SEARCHING), "grey"));
}

static void test_wire(void) {
    CHECK(JOY_WIRE_BYTES == 84);
    rc_snapshot_t in, out;
    memset(&in, 0, sizeof in);
    in.link_ok = true;
    in.seq = 0x01020304u;
    in.stamp_us = 0x1122334455667788ULL;
    for (int i = 0; i < 16; i++) in.ch[i] = (float)(i - 8) / 8.0f;
    in.ch[2] = 0.61f;   /* throttle 0..1 */

    uint8_t b[JOY_WIRE_BYTES];
    joy_wire_encode(b, &in);
    CHECK(b[0] == 'E' && b[1] == 'L' && b[2] == 'R' && b[3] == 'J');
    CHECK(b[4] == JOY_WIRE_VERSION);
    CHECK(b[5] == JOY_WIRE_FLAG_LINK);
    CHECK(b[6] == 0 && b[7] == 0);
    CHECK(b[8] == 0x04 && b[9] == 0x03 && b[10] == 0x02 && b[11] == 0x01);
    CHECK(b[12] == 0x88 && b[13] == 0x77 && b[14] == 0x66 && b[15] == 0x55);
    CHECK(b[16] == 0x44 && b[17] == 0x33 && b[18] == 0x22 && b[19] == 0x11);
    CHECK(joy_wire_decode(b, &out));
    CHECK(out.link_ok == in.link_ok);
    CHECK(out.seq == in.seq);
    CHECK(out.stamp_us == in.stamp_us);
    for (int i = 0; i < 16; i++) CHECK(out.ch[i] == in.ch[i]);

    in.link_ok = false;
    joy_wire_encode(b, &in);
    CHECK(b[5] == 0);
    CHECK(joy_wire_decode(b, &out) && out.link_ok == false);

    /* Corruption rejected */
    joy_wire_encode(b, &in);
    uint8_t bad[JOY_WIRE_BYTES];
    memcpy(bad, b, sizeof bad); bad[0] = 'X';
    CHECK(!joy_wire_decode(bad, &out));
    memcpy(bad, b, sizeof bad); bad[4] = 2;
    CHECK(!joy_wire_decode(bad, &out));
    CHECK(!joy_wire_decode(NULL, &out));
    CHECK(!joy_wire_decode(b, NULL));
}

int main(void) {
    test_config();
    test_status();
    test_wire();
    printf("test_mod_logic: %d checks, %d failed\n", t_count, t_fail);
    return t_fail ? 1 : 0;
}
