/*
 * ui_view — full-screen ELRS stick and link monitor for the Goggles 3.
 *
 * On the goggles it connects to the running elrs_joyd stream socket (run/guerradr_elrs_joy/stream.sock,
 * 84-byte rc_snapshot_t records, see joy_wire.h) and draws four bars: Roll, Pitch, Throttle and
 * Yaw, with the link state. It never opens a network socket or talks to the ELRS module itself.
 *
 * Host preview (-DTG_HOST): "--demo searching|active|failsafe|offline" draws a synthetic frame
 * without a socket; TG_UI_KEYS and TG_UI_DUMP work as the toolkit's host builds expect.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef TG_HOST
#include <sys/socket.h>
#include <sys/un.h>
#endif

#include "elrs_joy.h"
#include "joy_wire.h"
#include "tg_ui.h"
#include "tg_guerradr_elrs_joy_contract.h"

#ifndef TG_HOST
#include "tg_stream.h"
#endif

typedef enum { UI_OFFLINE = 0, UI_SEARCHING, UI_ACTIVE, UI_FAILSAFE } ui_state_t;

typedef struct {
    ui_state_t state;
    bool have_snapshot;
    rc_snapshot_t snap;
    uint32_t frames_seen;      /* stream records received in this connection (for the debug line) */
} view_t;

static const char *state_label(ui_state_t s) {
    switch (s) {
    case UI_ACTIVE:   return "ACTIVE";
    case UI_FAILSAFE: return "FAILSAFE";
    case UI_SEARCHING: return "SEARCHING";
    case UI_OFFLINE:
    default:          return "OFFLINE";
    }
}

static uint32_t state_color(ui_state_t s) {
    switch (s) {
    case UI_ACTIVE:   return 0xff3ec46du;
    case UI_FAILSAFE: return 0xffe5484du;
    case UI_SEARCHING: return 0xff9fb3b5u;
    case UI_OFFLINE:
    default:          return 0xffffb020u;
    }
}

static float clamp_unit(float v) {
    if (v < -1.0f) return -1.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

static void draw_bar(tg_ui *ui, int x, int y, int w, int h, float value, bool bipolar, uint32_t color) {
    tg_ui_rect(ui, x, y, w, h, h / 2, 0xff132328u);
    tg_ui_outline(ui, x, y, w, h, h / 2, 2, 0xff294047u);
    value = clamp_unit(value);
    if (bipolar) {
        int cx = x + w / 2;
        float mag = value < 0 ? -value : value;
        if (mag > 0.004f) {
            int fill = (int)(mag * (float)(w / 2));
            if (fill < 4) fill = 4;
            if (fill > w / 2) fill = w / 2;
            int fx = value > 0 ? cx : cx - fill;
            tg_ui_rect(ui, fx, y + 6, fill, h - 12, (h - 12) / 2, color);
        }
        tg_ui_rect(ui, cx - 2, y - 8, 4, h + 16, 2, 0xff8aa0a5u);
    } else {
        float v = value < 0 ? 0.0f : value;
        if (v > 0.004f) {
            int fill = (int)(v * (float)w);
            if (fill < 4) fill = 4;
            if (fill > w) fill = w;
            tg_ui_rect(ui, x, y + 6, fill, h - 12, (h - 12) / 2, color);
        }
    }
}

static void draw_view(tg_ui *ui, const view_t *v) {
    const int W = TG_UI_W;
    const uint32_t col_text = 0xffe8f1f1u;
    const uint32_t col_muted = 0xff93a7abu;
    const uint32_t col_accent = 0xff5fd4c4u;
    const uint32_t col_panel = 0xff0b171bu;

    tg_ui_gradient(ui, 0xff071216u, 0xff0d1b20u);

    /* Header */
    tg_ui_text(ui, TG_FONT_TITLE, 96, 58, "ELRS Joy", col_text);
    tg_ui_text(ui, TG_FONT_SMALL, 98, 128, "ExpressLRS Wi-Fi joystick  |  stick monitor", col_muted);

    const char *label = state_label(v->state);
    int lw = tg_ui_text_width(ui, TG_FONT_TITLE, label);
    tg_ui_rect(ui, W - 96 - lw - 56, 56, lw + 56, 74, 37, col_panel);
    tg_ui_outline(ui, W - 96 - lw - 56, 56, lw + 56, 74, 37, 2, state_color(v->state));
    tg_ui_text(ui, TG_FONT_TITLE, W - 96 - lw - 28, 66, label, state_color(v->state));

    char dbg[128];
    if (v->have_snapshot)
        snprintf(dbg, sizeof dbg, "link %s   seq %u   records %u",
                 v->snap.link_ok ? "up" : "down", v->snap.seq, v->frames_seen);
    else
        snprintf(dbg, sizeof dbg, "%s",
                 v->state == UI_OFFLINE ? "daemon is not running" : "waiting for the daemon");
    int dw = tg_ui_text_width(ui, TG_FONT_MONO, dbg);
    tg_ui_text(ui, TG_FONT_MONO, W - 96 - dw, 160, dbg, col_muted);

    /* Four bars: CH1 roll, CH2 pitch, CH3 throttle, CH4 yaw. */
    static const char *const names[4] = { "ROLL", "PITCH", "THROTTLE", "YAW" };
    bool zeroed = v->state == UI_FAILSAFE || v->state == UI_OFFLINE || v->state == UI_SEARCHING ||
                  !v->have_snapshot || !v->snap.link_ok;
    const int x_label = 96, x_bar = 360, w_bar = 1250, h_bar = 64;
    for (int i = 0; i < 4; i++) {
        int y = 280 + i * 160;
        tg_ui_text(ui, TG_FONT_STRONG, x_label, y + 18, names[i], i == 2 ? col_accent : col_text);
        float val = zeroed ? 0.0f : v->snap.ch[i];
        bool bipolar = i != 2;
        uint32_t fill = (i == 2) ? 0xffffb020u : (i == 3 ? 0xff8f8cf6u : col_accent);
        draw_bar(ui, x_bar, y, w_bar, h_bar, val, bipolar, fill);
        char num[32];
        snprintf(num, sizeof num, "%+.2f", val);
        tg_ui_text(ui, TG_FONT_MONO, x_bar + w_bar + 36, y + 22, num, col_muted);
    }

    /* Footer */
    tg_ui_text(ui, TG_FONT_SMALL, 96, TG_UI_H - 72,
               "CH1 Roll  CH2 Pitch  CH3 Throttle  CH4 Yaw   |   BACK closes this view, the daemon keeps running",
               col_muted);
    if (v->state == UI_FAILSAFE)
        tg_ui_text(ui, TG_FONT_STRONG, 96, TG_UI_H - 114,
                   "No valid frames for more than 150 ms - sticks zeroed until the link returns", 0xffff8a8au);
    else if (v->state == UI_OFFLINE)
        tg_ui_text(ui, TG_FONT_STRONG, 96, TG_UI_H - 114,
                   "Switch ELRS Joy on to start the daemon", 0xffffc46bu);
}

#ifndef TG_HOST
static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int stream_connect(void) {
    char path[256];
    if (tg_stream_path(TG_ELRS_JOY_STREAM_ID, path, sizeof path) != 0) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        close(fd);
        return -1;
    }
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}
#endif

static int run_demo(int argc, char **argv) {
    const char *which = "active";
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--demo") && i + 1 < argc) which = argv[i + 1];

    view_t v;
    memset(&v, 0, sizeof v);
    v.snap.seq = 1234;
    v.snap.stamp_us = 4567890123ULL;
    if (!strcmp(which, "searching")) {
        v.state = UI_SEARCHING;
    } else if (!strcmp(which, "failsafe")) {
        v.state = UI_FAILSAFE;
        v.have_snapshot = true;
        v.snap.link_ok = false;
        v.snap.seq = 1235;
    } else if (!strcmp(which, "offline")) {
        v.state = UI_OFFLINE;
    } else {
        v.state = UI_ACTIVE;
        v.have_snapshot = true;
        v.snap.link_ok = true;
        v.snap.ch[0] = 0.72f;     /* roll */
        v.snap.ch[1] = -0.38f;    /* pitch */
        v.snap.ch[2] = 0.61f;     /* throttle */
        v.snap.ch[3] = -0.24f;    /* yaw */
        v.frames_seen = 1;
    }
    tg_ui *ui = tg_ui_open("elrs_joy_view");
    if (!ui) {
        fprintf(stderr, "ui_view: cannot open the UI (fonts, TG_UI_FONTS?)\n");
        return 1;
    }
    draw_view(ui, &v);
    tg_ui_present(ui);
    tg_ui_key(ui, 0);             /* host: consumes TG_UI_KEYS (empty = exit at once) */
    tg_ui_close(ui);
    return 0;
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--demo")) return run_demo(argc, argv);

#ifdef TG_HOST
    fprintf(stderr, "ui_view: host build has no stream socket; use --demo active|searching|failsafe|offline\n");
    return 2;
#else
    tg_ui *ui = tg_ui_open("elrs_joy_view");
    if (!ui) return 1;

    int fd = -1;
    uint8_t buf[JOY_WIRE_BYTES * 4];
    size_t have = 0;
    bool seen_active = false;
    int64_t next_connect = 0, next_draw = 0;
    view_t v;
    memset(&v, 0, sizeof v);
    v.state = UI_OFFLINE;

    bool running = true;
    while (running) {
        int64_t now = mono_ms();
        if (fd < 0 && now >= next_connect) {
            fd = stream_connect();
            have = 0;
            seen_active = false;
            if (fd < 0) {
                v.state = UI_OFFLINE;
                v.have_snapshot = false;
                v.frames_seen = 0;
                next_connect = now + 300;
            }
        }
        if (fd >= 0) {
            for (;;) {
                if (have == sizeof buf) {
                    memmove(buf, buf + JOY_WIRE_BYTES, sizeof buf - JOY_WIRE_BYTES);
                    have -= JOY_WIRE_BYTES;
                }
                ssize_t n = recv(fd, buf + have, sizeof buf - have, MSG_DONTWAIT);
                if (n > 0) {
                    have += (size_t)n;
                    while (have >= JOY_WIRE_BYTES) {
                        rc_snapshot_t tmp;
                        if (joy_wire_decode(buf, &tmp)) {
                            v.snap = tmp;
                            v.have_snapshot = true;
                            v.frames_seen++;
                            if (tmp.link_ok) {
                                seen_active = true;
                                v.state = UI_ACTIVE;
                            } else {
                                v.state = seen_active ? UI_FAILSAFE : UI_SEARCHING;
                            }
                        }
                        memmove(buf, buf + JOY_WIRE_BYTES, have - JOY_WIRE_BYTES);
                        have -= JOY_WIRE_BYTES;
                    }
                    continue;
                }
                if (n == 0) {
                    close(fd);
                    fd = -1;
                    v.state = UI_OFFLINE;
                    v.have_snapshot = false;
                    v.frames_seen = 0;
                    next_connect = now + 300;
                } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    close(fd);
                    fd = -1;
                    v.state = UI_OFFLINE;
                    v.have_snapshot = false;
                    v.frames_seen = 0;
                    next_connect = now + 300;
                }
                break;
            }
        }

        if (now >= next_draw) {
            draw_view(ui, &v);
            tg_ui_present(ui);
            next_draw = now + 33;
        }
        int key = tg_ui_key(ui, 16);
        if (key == TG_UI_BACK || key == TG_UI_EXIT) running = false;
    }
    if (fd >= 0) close(fd);
    tg_ui_close(ui);
    return 0;
#endif
}
