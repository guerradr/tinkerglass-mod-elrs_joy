/*
 * Minimal fake ELRS TX module for ON-DEVICE loopback testing (Android/bionic, also POSIX).
 *
 *   fake_elrs_ondevice [mode_file]
 *
 * Listens on TCP 127.0.0.1:80 for POST /udpcontrol (action=joystick_begin&interval=&channels=,
 * action=joystick_end) and, while active, streams 16/8-channel frames to UDP 127.0.0.1:11000 at
 * the requested interval with slow sine sweeps on CH1..CH4. If mode_file exists and starts with
 * 's' (or 'x'), it stops sending frames (failsafe drill) until the file is removed or changed.
 * Test harness only; not part of the mod. SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_active = 0;
static volatile sig_atomic_t g_interval_us = 4000;
static volatile sig_atomic_t g_channels = 16;
static char g_mode_file[256];

static void on_signal(int s) { (void)s; g_stop = 1; }

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static bool silent_mode(void) {
    if (!g_mode_file[0]) return false;
    int fd = open(g_mode_file, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char c = 0;
    ssize_t n = read(fd, &c, 1);
    close(fd);
    return n == 1 && (c == 's' || c == 'S' || c == 'x' || c == 'X');
}

static int param_int(const char *body, const char *key, int def) {
    const char *p = strstr(body, key);
    if (!p) return def;
    p += strlen(key);
    char *end = NULL;
    long v = strtol(p, &end, 10);
    return end == p || v < 0 ? def : (int)v;
}

static void serve_http(int cfd) {
    char buf[4096];
    size_t used = 0;
    buf[0] = 0;
    for (;;) {
        ssize_t n = recv(cfd, buf + used, sizeof buf - 1 - used, 0);
        if (n <= 0) break;
        used += (size_t)n;
        buf[used] = 0;
        char *end = strstr(buf, "\r\n\r\n");
        if (!end) { if (used == sizeof buf - 1) break; continue; }
        char *body = end + 4;
        int clen = param_int(end, "Content-Length:", (int)(used - (size_t)(body - buf)));
        if ((size_t)(body - buf) + (size_t)(clen > 0 ? clen : 0) <= used) break;
    }
    char *body = strstr(buf, "\r\n\r\n");
    if (body) body += 4; else body = buf;
    if (strstr(body, "action=joystick_begin")) {
        g_channels = param_int(body, "channels=", 8);
        g_interval_us = param_int(body, "interval=", 10000);
        if (g_channels < 4) g_channels = 4;
        if (g_channels > 16) g_channels = 16;
        if (g_interval_us < 1000) g_interval_us = 1000;
        g_active = 1;
        dprintf(2, "fake: joystick_begin interval=%d channels=%d\n", (int)g_interval_us, (int)g_channels);
    } else if (strstr(body, "action=joystick_end")) {
        g_active = 0;
        dprintf(2, "fake: joystick_end\n");
    }
    const char *resp = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
    (void)!send(cfd, resp, strlen(resp), MSG_NOSIGNAL);
    close(cfd);
}

static uint16_t clamp_raw(double v) {
    if (v < 0) v = 0;
    if (v > 32767) v = 32767;
    return (uint16_t)(v + 0.5);
}

static void *stream_thread(void *arg) {
    (void)arg;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return NULL;
    struct sockaddr_in to;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.sin_port = htons(11000);

    int64_t start = mono_us();
    int64_t next = start;
    while (!g_stop) {
        if (!g_active) {
            struct timespec ts = { 0, 2000000L };
            nanosleep(&ts, NULL);
            next = mono_us();
            continue;
        }
        int64_t now = mono_us();
        if (now < next) {
            struct timespec ts = { 0, (long)(next - now) * 1000L };
            nanosleep(&ts, NULL);
            continue;
        }
        int iv = g_interval_us > 500 ? g_interval_us : 1000;
        next += iv;
        if (now - next > 100000) next = now + iv;   /* fell behind: resync */
        if (silent_mode()) continue;

        double t = (double)(now - start) / 1e6;
        int ch = g_channels;
        uint8_t f[2 + 32];
        f[0] = 1;
        f[1] = (uint8_t)ch;
        for (int i = 0; i < ch; i++) {
            double raw = 16393.0;
            if (i == 0) raw = 16393.0 + 12000.0 * sin(t * 0.9);
            else if (i == 1) raw = 16393.0 + 12000.0 * sin(t * 0.63 + 1.0);
            else if (i == 2) raw = 16393.0 + 9000.0 * sin(t * 0.31);
            else if (i == 3) raw = 16393.0 + 10000.0 * sin(t * 0.47 + 2.0);
            else raw = 19.0;
            uint16_t v = clamp_raw(raw);
            f[2 + 2 * i] = (uint8_t)(v & 0xff);
            f[3 + 2 * i] = (uint8_t)(v >> 8);
        }
        sendto(fd, f, (size_t)(2 + 2 * ch), 0, (struct sockaddr *)&to, sizeof to);
    }
    close(fd);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc > 1) snprintf(g_mode_file, sizeof g_mode_file, "%s", argv[1]);
    else snprintf(g_mode_file, sizeof g_mode_file, "/data/local/tmp/elrs_fake_mode");

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(80);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) != 0 || listen(ls, 4) != 0) {
        perror("bind/listen 127.0.0.1:80");
        return 1;
    }
    pthread_t th;
    pthread_create(&th, NULL, stream_thread, NULL);
    dprintf(2, "fake_elrs_ondevice: TCP 127.0.0.1:80, UDP -> 127.0.0.1:11000, mode file %s\n", g_mode_file);
    while (!g_stop) {
        struct pollfd p = { ls, POLLIN, 0 };
        int r = poll(&p, 1, 100);
        if (r > 0 && (p.revents & POLLIN)) {
            int c = accept(ls, NULL, NULL);
            if (c >= 0) serve_http(c);
        }
    }
    close(ls);
    pthread_join(th, NULL);
    dprintf(2, "fake_elrs_ondevice: stopped\n");
    return 0;
}
