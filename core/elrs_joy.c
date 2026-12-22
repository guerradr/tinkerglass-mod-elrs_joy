/*
 * elrs_joy — portable ELRS Wi-Fi joystick core (see elrs_joy.h).
 *
 * Threads:
 *   rx      owns the UDP socket, the reference protocol engine (wifi_proto) and the snapshot.
 *           Polls at most 10 ms, drains frames, applies their results, ticks protocol/watchdog.
 *   worker  takes POST requests queued by the protocol (joystick_begin / joystick_end restart
 *           pairs, R14 releases) and reports results through the reference activation queue.
 *
 * The reference engine (wifi_proto.[ch]) is unmodified; its MIT license is in vendor/elrs_ref/.
 * SPDX-License-Identifier: MIT
 */
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "elrs_joy.h"
#include "elrs_joy_internal.h"
#include "vendor/elrs_ref/wifi_proto.h"
#include "vendor/elrs_ref/wifi_net.h"

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>
#include <stdatomic.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET net_sock_t;
#define NET_SOCK_INVALID INVALID_SOCKET
#define NET_SOCK_ERRNO() WSAGetLastError()
#define NET_SOCK_WOULDBLOCK(e) ((e) == WSAEWOULDBLOCK)
#define NET_SOCK_INTR(e) ((e) == WSAEINTR)
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
typedef int net_sock_t;
#define NET_SOCK_INVALID (-1)
#define NET_SOCK_ERRNO() errno
#define NET_SOCK_WOULDBLOCK(e) ((e) == EAGAIN || (e) == EWOULDBLOCK)
#define NET_SOCK_INTR(e) ((e) == EINTR)
#endif

#define ELRS_RX_POLL_MS        10
#define ELRS_DRAIN_MAX         256
#define ELRS_RELEASE_POST_MS   2000
#define ELRS_ARR_RING          2048   /* >= 2 s at the supported maximum of 1000 Hz */
#define ELRS_ABORT_GRACE_MS    600

/* All fields atomically accessed, so the lock-free snapshot is well-defined C11, not a
 * data-race seqlock. ver is odd while the writer is updating the fields. */
typedef struct {
    _Atomic uint32_t ver;
    _Atomic float    ch[16];
    _Atomic uint64_t stamp_us;
    _Atomic uint32_t seq;
    _Atomic bool     link_ok;
} snap_store_t;

struct elrs_joy {
    elrs_joy_config_t cfg;
    wifi_proto_t      proto;
    wifi_actq_t       q;
    pthread_mutex_t   qmu;
    pthread_cond_t    qcv;
    pthread_t         worker;
    pthread_t         rx;
    bool              worker_started;
    bool              rx_started;
    bool              stopped;           /* main-thread state only */

    net_sock_t        sock;
    _Atomic bool     stopping;
    _Atomic bool     worker_quit;
    _Atomic bool     abort_activations;  /* abort in-flight joystick_begin on stop */
    _Atomic bool     abort_http;         /* abort all POSTs, including releases (deadline/destroy) */

    elrs_joy_log_fn   log;
    void             *log_ud;

    pthread_mutex_t   stats_mu;
    elrs_joy_jitter_t jitter;
    int64_t           arrivals[ELRS_ARR_RING];
    int               arr_pos;
    int               arr_n;
    int64_t           first_arrival_us;
    int64_t           prev_frame_us;
    bool              have_prev_frame;
    uint64_t          frames_total;
    uint64_t          missed_total;
    uint64_t          proto_malformed;
    uint64_t          proto_beacons;
    wifi_state_t      proto_state;
    char              detail[80];
    char              source[16];

    _Atomic int64_t   last_frame_us;
    int64_t           rx_arrival_us;     /* rx thread only: arrival of the datagram being parsed */
    snap_store_t      snap;
    uint32_t          next_seq;          /* rx thread (and stop after join) only */

    _Atomic int      last_sock_err;     /* rate-limit repeated recv errors */
};

/* ================================================================ small helpers */
static void ctx_log(elrs_joy_t *c, const char *fmt, ...)
#ifdef __GNUC__
    __attribute__((format(printf, 2, 3)))
#endif
    ;

static void ctx_log(elrs_joy_t *c, const char *fmt, ...) {
    if (!c->log) return;
    char line[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    c->log(c->log_ud, line);
}

static void sleep_ms(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
#endif
}

static int64_t now_us(void) {
    return wifi_net_now_us();
}

const char *elrs_joy_state_name(elrs_joy_state_t s) {
    switch (s) {
    case ELRS_JOY_STOPPED:   return "stopped";
    case ELRS_JOY_SEARCHING: return "searching";
    case ELRS_JOY_ACTIVE:    return "active";
    case ELRS_JOY_FAILSAFE:  return "failsafe";
    case ELRS_JOY_ERROR:     return "error";
    }
    return "?";
}

/* ================================================================ pure helpers */
void elrs_joy_normalize_channels(const uint16_t raw[16], int n, float ch[16]) {
    for (int i = 0; i < 16; i++) ch[i] = 0.0f;
    if (!raw || n <= 0) return;
    if (n > 16) n = 16;
    for (int i = 0; i < n; i++) {
        if (i == 2) {
            int v = raw[i] > 32767 ? 32767 : (int)raw[i];
            ch[2] = (float)v / 32767.0f;
        } else {
            ch[i] = (float)wifi_raw_to_stick((int)raw[i]) / 1024.0f;
        }
    }
}

void elrs_joy_jitter_reset(elrs_joy_jitter_t *j) {
    if (!j) return;
    memset(j, 0, sizeof *j);
}

void elrs_joy_jitter_add_us(elrs_joy_jitter_t *j, int64_t gap_us) {
    if (!j || gap_us <= 0) return;
    j->gap_us[j->pos] = gap_us;
    j->pos = (j->pos + 1) % ELRS_JOY_JITTER_SAMPLES;
    if (j->count < ELRS_JOY_JITTER_SAMPLES) j->count++;
}

static int cmp_i64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

double elrs_joy_jitter_percentile_ms(const elrs_joy_jitter_t *j, double pct) {
    if (!j || j->count <= 0) return 0.0;
    if (pct <= 0.0) return 0.0;
    if (pct > 100.0) pct = 100.0;
    int64_t v[ELRS_JOY_JITTER_SAMPLES];
    int n = j->count;
    memcpy(v, j->gap_us, sizeof(int64_t) * (size_t)n);
    qsort(v, (size_t)n, sizeof v[0], cmp_i64);
    /* nearest rank: ceil(pct/100 * n) - 1 */
    int idx = (int)((pct * n + 99.999999) / 100.0) - 1;
    if (idx < 0) idx = 0;
    if (idx >= n) idx = n - 1;
    return (double)v[idx] / 1000.0;
}

double elrs_joy_jitter_max_ms(const elrs_joy_jitter_t *j) {
    if (!j || j->count <= 0) return 0.0;
    int64_t m = 0;
    for (int i = 0; i < j->count; i++) if (j->gap_us[i] > m) m = j->gap_us[i];
    return (double)m / 1000.0;
}

bool elrs_joy_link_ok_at(uint64_t last_frame_us, uint64_t now_us_v) {
    if (last_frame_us == 0) return false;
    if (now_us_v < last_frame_us) return false;
    return now_us_v - last_frame_us <= ELRS_JOY_FAILSAFE_US;
}

uint64_t elrs_joy_missed_for_gap(int64_t gap_us, int interval_us) {
    if (gap_us <= 0 || interval_us <= 0) return 0;
    if ((double)gap_us <= 1.5 * (double)interval_us) return 0;
    int64_t n = (gap_us + interval_us / 2) / interval_us - 1;
    return n > 0 ? (uint64_t)n : 0;
}

double elrs_joy_rate_loss_pct(uint64_t received, double expected) {
    if (!(expected > 0.0) || (double)received >= expected) return 0.0;
    double missing = expected - (double)received;
    double pct = 100.0 * missing / expected;
    return pct > 100.0 ? 100.0 : pct;
}

void elrs_joy_config_default(elrs_joy_config_t *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof *cfg);
    cfg->interval_us = ELRS_JOY_DEFAULT_INTERVAL_US;
    cfg->channels = ELRS_JOY_DEFAULT_CHANNELS;
    cfg->udp_port = ELRS_JOY_UDP_PORT;
    cfg->http_port = ELRS_JOY_HTTP_PORT;
}

int elrs_joy_config_check(const elrs_joy_config_t *cfg, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!cfg) { if (err) snprintf(err, cap, "null config"); return -1; }
    if (cfg->interval_us < WIFI_INTERVAL_MIN || cfg->interval_us > WIFI_INTERVAL_MAX) {
        if (err) snprintf(err, cap, "interval_us %d is not supported - use %d to %d",
                          cfg->interval_us, WIFI_INTERVAL_MIN, WIFI_INTERVAL_MAX);
        return -1;
    }
    if (cfg->channels < WIFI_MIN_CH || cfg->channels > WIFI_MAX_CH) {
        if (err) snprintf(err, cap, "channels %d is not supported - use %d to %d",
                          cfg->channels, WIFI_MIN_CH, WIFI_MAX_CH);
        return -1;
    }
    if (cfg->udp_port == 0 || cfg->http_port == 0) {
        if (err) snprintf(err, cap, "udp_port and http_port must be 1..65535");
        return -1;
    }
    if (cfg->target_ip[0] != '\0') {
        uint32_t ip;
        if (wifi_parse_ip(cfg->target_ip, &ip) != 1) {
            if (err) snprintf(err, cap, "target_ip \"%.40s\" is not a dotted IPv4 address",
                              cfg->target_ip);
            return -1;
        }
    }
    if (!memchr(cfg->target_ip, '\0', sizeof cfg->target_ip)) {
        if (err) snprintf(err, cap, "target_ip is not terminated");
        return -1;
    }
    return 0;
}

/* ================================================================ snapshot (lock-free) */
static void snap_publish(elrs_joy_t *c, const float ch[16], uint64_t stamp_us, uint32_t seq,
                         bool link_ok) {
    snap_store_t *s = &c->snap;
    uint32_t v = atomic_load_explicit(&s->ver, memory_order_relaxed);
    atomic_store_explicit(&s->ver, v + 1, memory_order_relaxed);   /* odd: updating */
    atomic_thread_fence(memory_order_release);
    for (int i = 0; i < 16; i++)
        atomic_store_explicit(&s->ch[i], ch[i], memory_order_relaxed);
    atomic_store_explicit(&s->stamp_us, stamp_us, memory_order_relaxed);
    atomic_store_explicit(&s->seq, seq, memory_order_relaxed);
    atomic_store_explicit(&s->link_ok, link_ok, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&s->ver, v + 2, memory_order_release);   /* even: stable */
}

static void snap_read(const elrs_joy_t *c, rc_snapshot_t *out) {
    const snap_store_t *s = &c->snap;
    for (;;) {
        uint32_t v1 = atomic_load_explicit(&s->ver, memory_order_acquire);
        if (v1 & 1u) continue;
        float ch[16];
        for (int i = 0; i < 16; i++)
            ch[i] = atomic_load_explicit(&s->ch[i], memory_order_relaxed);
        rc_snapshot_t tmp;
        memcpy(tmp.ch, ch, sizeof ch);
        tmp.stamp_us = atomic_load_explicit(&s->stamp_us, memory_order_relaxed);
        tmp.seq = atomic_load_explicit(&s->seq, memory_order_relaxed);
        tmp.link_ok = atomic_load_explicit(&s->link_ok, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        uint32_t v2 = atomic_load_explicit(&s->ver, memory_order_acquire);
        if (v1 == v2) { *out = tmp; return; }
    }
}

bool elrs_joy_get_snapshot(const elrs_joy_t *ctx, rc_snapshot_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!ctx) return false;
    snap_read(ctx, out);
    int64_t lf = atomic_load_explicit(&ctx->last_frame_us, memory_order_acquire);
    uint64_t now = lf > 0 ? (uint64_t)now_us() : 0;
    /* The receive thread publishes failures within one 10 ms poll; applying the same rule here
     * means a stalled thread or a slow consumer never sees a stale link as OK. */
    if (out->link_ok && !elrs_joy_link_ok_at((uint64_t)lf, now)) {
        memset(out->ch, 0, sizeof out->ch);
        out->link_ok = false;
    }
    return true;
}

/* ================================================================ protocol hooks (rx thread) */
static void h_log(void *ud, const char *msg) {
    elrs_joy_t *c = ud;
    if (c->log) c->log(c->log_ud, msg);
}

static void h_state(void *ud, wifi_state_t s, const char *detail) {
    elrs_joy_t *c = ud;
    pthread_mutex_lock(&c->stats_mu);
    c->proto_state = s;
    snprintf(c->detail, sizeof c->detail, "%s", detail ? detail : "");
    pthread_mutex_unlock(&c->stats_mu);
}

static void h_stats(void *ud, double hz, double jitter_ms, int frames) {
    (void)ud; (void)hz; (void)jitter_ms; (void)frames;
    /* Rate and percentiles are computed from our own arrival rings; the reference's mean
     * jitter is intentionally not mixed into the P50/P99 stats. */
}

static void h_frame(void *ud, uint32_t src, const uint16_t *raw, int n) {
    elrs_joy_t *c = ud;
    int64_t arr = c->rx_arrival_us;
    if (arr <= 0) arr = now_us();

    float ch[16];
    uint16_t copy[16] = {0};
    int cnt = n < 16 ? n : 16;
    for (int i = 0; i < cnt; i++) copy[i] = raw[i];
    elrs_joy_normalize_channels(copy, cnt, ch);

    atomic_store_explicit(&c->last_frame_us, arr, memory_order_release);
    uint32_t seq = ++c->next_seq;
    snap_publish(c, ch, (uint64_t)arr, seq, true);

    char ip[16];
    wifi_ip_str(src, ip);

    pthread_mutex_lock(&c->stats_mu);
    if (c->have_prev_frame) {
        int64_t gap = arr - c->prev_frame_us;
        if (gap > 0) {
            elrs_joy_jitter_add_us(&c->jitter, gap);
            c->missed_total += elrs_joy_missed_for_gap(gap, c->cfg.interval_us);
        }
    }
    c->have_prev_frame = true;
    c->prev_frame_us = arr;
    if (c->arr_n == 0) c->first_arrival_us = arr;
    c->arrivals[c->arr_pos] = arr;
    c->arr_pos = (c->arr_pos + 1) % ELRS_ARR_RING;
    if (c->arr_n < ELRS_ARR_RING) c->arr_n++;
    c->frames_total++;
    snprintf(c->source, sizeof c->source, "%s", ip);
    pthread_mutex_unlock(&c->stats_mu);
}

static int h_activate(void *ud, const wifi_act_t *a) {
    elrs_joy_t *c = ud;
    if (a->release) {
        pthread_mutex_lock(&c->qmu);
        int r = wifi_actq_push_release(&c->q, a->ip, c->cfg.http_port);
        if (r == WIFI_ACT_QUEUED) pthread_cond_signal(&c->qcv);
        pthread_mutex_unlock(&c->qmu);
        return r;
    }
    char body[64];
    if (wifi_build_body(body, sizeof body, "joystick_begin", a->interval_us, a->channels) < 0)
        return WIFI_ACT_FAILED;
    pthread_mutex_lock(&c->qmu);
    int r = wifi_actq_push(&c->q, a->ip, c->cfg.http_port, body, a->restart);
    if (r == WIFI_ACT_QUEUED) pthread_cond_signal(&c->qcv);
    pthread_mutex_unlock(&c->qmu);
    return r;
}

static void harvest_proto(elrs_joy_t *c) {
    /* Copy protocol counters under our mutex so readers never touch the live engine. */
    uint64_t mal = c->proto.malformed, bc = c->proto.beacons;
    pthread_mutex_lock(&c->stats_mu);
    c->proto_malformed = mal;
    c->proto_beacons = bc;
    pthread_mutex_unlock(&c->stats_mu);
}

/* ================================================================ HTTP worker */
typedef struct { elrs_joy_t *c; bool release; } abort_ctx_t;

static bool post_aborted(void *ud) {
    abort_ctx_t *a = ud;
    if (atomic_load_explicit(&a->c->abort_http, memory_order_acquire)) return true;
    if (!a->release && atomic_load_explicit(&a->c->abort_activations, memory_order_acquire))
        return true;
    return false;
}

static void *worker_main(void *arg) {
    elrs_joy_t *c = arg;
    for (;;) {
        wifi_actreq_t rq;
        pthread_mutex_lock(&c->qmu);
        while (!wifi_actq_take(&c->q, &rq)) {
            if (atomic_load_explicit(&c->worker_quit, memory_order_acquire)) {
                pthread_mutex_unlock(&c->qmu);
                return NULL;
            }
            pthread_cond_wait(&c->qcv, &c->qmu);
        }
        pthread_mutex_unlock(&c->qmu);

        wifi_actres_t rs;
        memset(&rs, 0, sizeof rs);
        abort_ctx_t ac = { c, rq.release };
        if (post_aborted(&ac)) {
            /* Do not even connect: the stop deadline passed or the context is being destroyed. */
            rs.ip = rq.ip;
            rs.session = rq.session;
            rs.release = rq.release;
            rs.restart = rq.end_first && !rq.release;
            snprintf(rs.err, sizeof rs.err, "%s", "aborted before send");
        } else {
            wifi_net_post(&rq, &rs, rq.release ? ELRS_RELEASE_POST_MS : WIFI_POST_TIMEOUT_MS,
                          post_aborted, &ac);
        }
        pthread_mutex_lock(&c->qmu);
        wifi_actq_put(&c->q, &rs);
        pthread_cond_broadcast(&c->qcv);
        pthread_mutex_unlock(&c->qmu);
    }
}

/* Take queued results and hand them to the reference engine. Called on the rx thread and,
 * after it has been joined, on the caller's thread during stop. */
static void collect_results(elrs_joy_t *c) {
    for (;;) {
        wifi_actres_t res[WIFI_ACTQ];
        int n = 0;
        pthread_mutex_lock(&c->qmu);
        while (n < WIFI_ACTQ && wifi_actq_get(&c->q, &res[n])) n++;
        pthread_mutex_unlock(&c->qmu);
        if (n == 0) return;

        int64_t now = now_us();
        for (int i = 0; i < n; i++) {
            const wifi_actres_t *r = &res[i];
            if (r->release) {
                /* R14: joystick_end alone; the reference logs Released/Releasing failed. */
                wifi_proto_release_done(&c->proto, r->ip, r->ok, r->status, r->err);
                continue;
            }
            char ip[16];
            wifi_ip_str(r->ip, ip);
            bool ok = r->ok;
            if (r->restart) {
                bool end_ok = r->end_status >= 200 && r->end_status <= 299;
                if (!end_ok) {
                    if (r->end_status > 0)
                        ctx_log(c, "Stream end POST failed for %s: HTTP %d", ip, r->end_status);
                    else
                        ctx_log(c, "Stream end POST failed for %s: %s", ip,
                                r->end_err[0] ? r->end_err : "failed");
                }
                ok = ok && end_ok;
            }
            if (r->status > 0)
                ctx_log(c, "Activation POST -> %s: %d%s%s", ip, r->status,
                        r->reason[0] ? " " : "", r->reason);
            else
                ctx_log(c, "Activation failed for %s: %s", ip,
                        r->err[0] ? r->err : "failed");
            wifi_proto_activation_done(&c->proto, r->ip, ok, now);
        }
    }
}

/* ================================================================ rx loop */
static void log_recv_error(elrs_joy_t *c, int err) {
    int prev = atomic_load_explicit(&c->last_sock_err, memory_order_relaxed);
    if (prev == err) return;
    atomic_store_explicit(&c->last_sock_err, err, memory_order_relaxed);
    char why[64];
    wifi_net_err_text(err, why, sizeof why);
    ctx_log(c, "UDP receive error: %s", why[0] ? why : "unknown");
}

static void drain(elrs_joy_t *c, int64_t now) {
    for (int i = 0; i < ELRS_DRAIN_MAX; i++) {
        uint8_t buf[512];
        struct sockaddr_in sa;
        socklen_t slen = sizeof sa;
        memset(&sa, 0, sizeof sa);
        int n = (int)recvfrom(c->sock, (char *)buf, (int)sizeof buf, 0,
                              (struct sockaddr *)&sa, &slen);
        if (n < 0) {
            int err = NET_SOCK_ERRNO();
            if (NET_SOCK_WOULDBLOCK(err)) break;
            if (NET_SOCK_INTR(err)) continue;
            log_recv_error(c, err);
            break;
        }
        if (sa.sin_family != AF_INET) continue;
        int64_t arr = now_us();
        if (arr < c->rx_arrival_us) arr = c->rx_arrival_us;   /* keep arrival monotonic */
        c->rx_arrival_us = arr;
        wifi_proto_packet(&c->proto, buf, (size_t)n, sa.sin_addr.s_addr, now, arr);
    }
}

static void watchdog(elrs_joy_t *c, int64_t now) {
    rc_snapshot_t cur;
    snap_read(c, &cur);
    if (!cur.link_ok) return;
    int64_t lf = atomic_load_explicit(&c->last_frame_us, memory_order_acquire);
    if (!elrs_joy_link_ok_at((uint64_t)lf, (uint64_t)now)) {
        float zero[16] = {0};
        uint32_t seq = ++c->next_seq;
        snap_publish(c, zero, (uint64_t)now, seq, false);
    }
}

static void wait_socket(elrs_joy_t *c, int timeout_ms) {
#ifdef _WIN32
    WSAPOLLFD pfd;
    pfd.fd = c->sock;
    pfd.events = POLLRDNORM;
    pfd.revents = 0;
    WSAPoll(&pfd, 1, timeout_ms);
#else
    struct pollfd pfd;
    pfd.fd = c->sock;
    pfd.events = POLLIN;
    pfd.revents = 0;
    poll(&pfd, 1, timeout_ms);
#endif
}

static void *rx_main(void *arg) {
    elrs_joy_t *c = arg;
    while (!atomic_load_explicit(&c->stopping, memory_order_acquire)) {
        int64_t now = now_us();
        drain(c, now);
        collect_results(c);
        /* Frames inside drain get arrival stamps from a later clock read than `now`; tick and
         * watchdog must use a fresh timestamp or the watchdog sees now < last_frame. */
        int64_t tick_now = now_us();
        wifi_proto_tick(&c->proto, tick_now);
        wifi_proto_poll_stats(&c->proto, tick_now);
        harvest_proto(c);
        watchdog(c, tick_now);
        wait_socket(c, ELRS_RX_POLL_MS);
    }
    return NULL;
}

/* ================================================================ socket setup */
static net_sock_t open_udp(uint16_t port, char *err, size_t cap) {
    net_sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == NET_SOCK_INVALID) {
        char why[64];
        wifi_net_err_text(NET_SOCK_ERRNO(), why, sizeof why);
        snprintf(err, cap, "cannot create UDP socket: %s", why[0] ? why : "unknown error");
        return NET_SOCK_INVALID;
    }
    int rcvbuf = 256 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, sizeof rcvbuf);

#ifdef _WIN32
    u_long one = 1;
    if (ioctlsocket(s, FIONBIO, &one) != 0) {
        char why[64];
        wifi_net_err_text(NET_SOCK_ERRNO(), why, sizeof why);
        closesocket(s);
        snprintf(err, cap, "cannot make UDP socket non-blocking: %s", why[0] ? why : "unknown");
        return NET_SOCK_INVALID;
    }
#else
    int fl = fcntl(s, F_GETFL, 0);
    if (fl < 0 || fcntl(s, F_SETFL, fl | O_NONBLOCK) < 0 || fcntl(s, F_SETFD, FD_CLOEXEC) < 0) {
        char why[64];
        wifi_net_err_text(errno, why, sizeof why);
        close(s);
        snprintf(err, cap, "cannot make UDP socket non-blocking: %s", why[0] ? why : "unknown");
        return NET_SOCK_INVALID;
    }
#endif

    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0) {
        int e = NET_SOCK_ERRNO();
        char why[64];
        wifi_net_err_text(e, why, sizeof why);
        snprintf(err, cap, "cannot listen on UDP port %u: %s", (unsigned)port,
                 why[0] ? why : "unknown error");
#ifdef _WIN32
        closesocket(s);
#else
        close(s);
#endif
        return NET_SOCK_INVALID;
    }
    return s;
}

static void close_udp(net_sock_t s) {
    if (s == NET_SOCK_INVALID) return;
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

/* ================================================================ create / stop / destroy */
static void snap_init(snap_store_t *s) {
    atomic_init(&s->ver, 0);
    for (int i = 0; i < 16; i++) atomic_init(&s->ch[i], 0.0f);
    atomic_init(&s->stamp_us, 0);
    atomic_init(&s->seq, 0);
    atomic_init(&s->link_ok, false);
}

static void free_ctx(elrs_joy_t *c) {
    if (!c) return;
    close_udp(c->sock);
    pthread_cond_destroy(&c->qcv);
    pthread_mutex_destroy(&c->qmu);
    pthread_mutex_destroy(&c->stats_mu);
    free(c);
}

elrs_joy_t *elrs_joy_create(const elrs_joy_config_t *cfg, elrs_joy_log_fn log, void *log_ud,
                            char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (elrs_joy_config_check(cfg, err, cap) != 0) return NULL;

    elrs_joy_t *c = calloc(1, sizeof *c);
    if (!c) { if (err) snprintf(err, cap, "out of memory"); return NULL; }
    c->cfg = *cfg;
    c->cfg.target_ip[sizeof c->cfg.target_ip - 1] = '\0';
    c->log = log;
    c->log_ud = log_ud;
    c->sock = NET_SOCK_INVALID;
    c->proto_state = WIFI_ST_STOPPED;
    snprintf(c->detail, sizeof c->detail, "stopped");

    if (wifi_net_init() != 0) {
        if (err) snprintf(err, cap, "network init failed");
        free(c);
        return NULL;
    }
    pthread_mutex_init(&c->qmu, NULL);
    pthread_cond_init(&c->qcv, NULL);
    pthread_mutex_init(&c->stats_mu, NULL);
    elrs_joy_jitter_reset(&c->jitter);
    atomic_init(&c->stopping, false);
    atomic_init(&c->worker_quit, false);
    atomic_init(&c->abort_activations, false);
    atomic_init(&c->abort_http, false);
    atomic_init(&c->last_frame_us, 0);
    atomic_init(&c->last_sock_err, 0);
    snap_init(&c->snap);

    c->sock = open_udp(c->cfg.udp_port, err, cap);
    if (c->sock == NET_SOCK_INVALID) { free_ctx(c); return NULL; }

    wifi_hooks_t h;
    memset(&h, 0, sizeof h);
    h.ud = c;
    h.log = h_log;
    h.state = h_state;
    h.frame = h_frame;
    h.stats = h_stats;
    h.activate = h_activate;
    wifi_proto_init(&c->proto, &h);
    wifi_proto_set_request(&c->proto, c->cfg.interval_us, c->cfg.channels, now_us());

    if (pthread_create(&c->worker, NULL, worker_main, c) != 0) {
        if (err) snprintf(err, cap, "cannot start HTTP worker thread");
        free_ctx(c);
        return NULL;
    }
    c->worker_started = true;

    /* The worker is live now, so an explicit target can queue its joystick_begin. */
    if (c->cfg.target_ip[0] != '\0') {
        wifi_proto_set_target(&c->proto, c->cfg.target_ip, now_us());
    } else {
        wifi_proto_set_state(&c->proto, WIFI_ST_SEARCHING, "waiting for module");
    }

    if (pthread_create(&c->rx, NULL, rx_main, c) != 0) {
        if (err) snprintf(err, cap, "cannot start receive thread");
        atomic_store(&c->worker_quit, true);
        atomic_store(&c->abort_activations, true);
        atomic_store(&c->abort_http, true);
        pthread_mutex_lock(&c->qmu);
        pthread_cond_broadcast(&c->qcv);
        pthread_mutex_unlock(&c->qmu);
        pthread_join(c->worker, NULL);
        c->worker_started = false;
        free_ctx(c);
        return NULL;
    }
    c->rx_started = true;
    return c;
}

bool elrs_joy_get_stats(const elrs_joy_t *ctx, elrs_joy_stats_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!ctx) return false;
    elrs_joy_t *c = (elrs_joy_t *)ctx;   /* lock only; no logical mutation */

    elrs_joy_jitter_t jit;
    int64_t arrivals[ELRS_ARR_RING];
    int arr_n, arr_pos;
    uint64_t frames, missed;
    int64_t first, now;
    wifi_state_t ps;
    char detail[80], source[16];

    pthread_mutex_lock(&c->stats_mu);
    jit = c->jitter;
    arr_n = c->arr_n;
    arr_pos = c->arr_pos;
    memcpy(arrivals, c->arrivals, sizeof arrivals);
    frames = c->frames_total;
    missed = c->missed_total;
    first = c->first_arrival_us;
    ps = c->proto_state;
    memcpy(detail, c->detail, sizeof detail);
    memcpy(source, c->source, sizeof source);
    uint64_t malformed = c->proto_malformed, beacons = c->proto_beacons;
    pthread_mutex_unlock(&c->stats_mu);

    rc_snapshot_t snap;
    snap_read(c, &snap);
    uint64_t lf = 0;
    if (snap.link_ok) {
        lf = (uint64_t)atomic_load_explicit(&c->last_frame_us, memory_order_acquire);
        /* Read the clock AFTER the frame timestamp, never before: a frame that arrived just now
         * must not look like it is from the future (which link_ok_at correctly treats as bad). */
        now = (int64_t)(lf > 0 ? (uint64_t)now_us() : 0);
        if (lf == 0 || !elrs_joy_link_ok_at(lf, (uint64_t)now)) snap.link_ok = false;
    }
    now = now_us();   /* fresh again for the rate window after the snap read */

    /* Rate over the last second (or the whole run when shorter), and the rolling loss =
     * expected frames at the requested interval minus frames that actually arrived. Delayed
     * bursts that keep the average rate do not count as loss; real silence does. */
    double rate = 0.0, loss_pct = 0.0;
    if (arr_n > 0 && first > 0 && now > first) {
        int64_t window_start = now - 1000000;
        int count = 0;
        for (int i = 0; i < arr_n; i++) {
            int idx = (arr_pos - 1 - i + ELRS_ARR_RING * 2) % ELRS_ARR_RING;
            if (idx < 0) idx += ELRS_ARR_RING;
            int64_t t = arrivals[idx];
            if (t > now) continue;
            if (t >= window_start) count++;
        }
        int64_t span = now - first;
        if (span > 1000000) span = 1000000;
        if (span >= 250000) {   /* at least 0.25 s of evidence */
            rate = (double)count * 1000000.0 / (double)span;
            double expected = (double)span / (double)c->cfg.interval_us;
            loss_pct = elrs_joy_rate_loss_pct((uint64_t)count, expected);
        }
    }

    elrs_joy_state_t st;
    if (ps == WIFI_ST_STOPPED) st = ELRS_JOY_STOPPED;
    else if (ps == WIFI_ST_ERROR) st = ELRS_JOY_ERROR;
    else if (ps == WIFI_ST_STREAMING) st = snap.link_ok ? ELRS_JOY_ACTIVE : ELRS_JOY_FAILSAFE;
    else st = ELRS_JOY_SEARCHING;

    out->state = st;
    out->rate_hz = rate;
    out->jitter_p50_ms = elrs_joy_jitter_percentile_ms(&jit, 50.0);
    out->jitter_p99_ms = elrs_joy_jitter_percentile_ms(&jit, 99.0);
    out->jitter_max_ms = elrs_joy_jitter_max_ms(&jit);
    out->loss_pct = loss_pct;
    out->interval_ms = (double)c->cfg.interval_us / 1000.0;
    out->channels = c->cfg.channels;
    out->frames = frames;
    out->missed = missed;
    out->malformed = malformed;
    out->beacons = beacons;
    memcpy(out->source, source, sizeof source);
    memcpy(out->detail, detail, sizeof detail);
    return true;
}

void elrs_joy_stop(elrs_joy_t *c) {
    if (!c || c->stopped) return;

    if (c->rx_started) {
        atomic_store_explicit(&c->stopping, true, memory_order_release);
        pthread_join(c->rx, NULL);
        c->rx_started = false;
    }
    /* No more frames will be parsed; the socket is no longer needed for releases. */
    close_udp(c->sock);
    c->sock = NET_SOCK_INVALID;

    int64_t now = now_us();
    atomic_store(&c->abort_activations, true);

    /* Reference stop order: new session (drops pending joystick_begin), queue releases,
     * reset. Releases survive the new session (WIFI_ACTQ_ANY). */
    pthread_mutex_lock(&c->qmu);
    wifi_actq_new_session(&c->q);          /* frees queued session requests */
    pthread_mutex_unlock(&c->qmu);
    wifi_proto_release(&c->proto, now);
    wifi_proto_reset(&c->proto);

    int64_t deadline = now + (int64_t)WIFI_RELEASE_WAIT_US;
    bool cut = false;
    for (;;) {
        collect_results(c);
        pthread_mutex_lock(&c->qmu);
        int rel = wifi_actq_releases(&c->q);
        pthread_mutex_unlock(&c->qmu);
        if (rel == 0) break;
        if (now_us() >= deadline) {
            cut = true;
            atomic_store(&c->abort_http, true);   /* nothing left in flight may hold us */
            break;
        }
        sleep_ms(5);
    }
    if (cut) {
        now = now_us();
        int64_t grace = now + (int64_t)ELRS_ABORT_GRACE_MS * 1000;
        while (now_us() < grace) {
            collect_results(c);
            pthread_mutex_lock(&c->qmu);
            int rel = wifi_actq_releases(&c->q);
            pthread_mutex_unlock(&c->qmu);
            if (rel == 0) break;
            sleep_ms(5);
        }
    }

    /* Publish a final stopped snapshot; zeroed channels and link down. */
    float zero[16] = {0};
    uint32_t seq = ++c->next_seq;
    atomic_store(&c->last_frame_us, 0);
    snap_publish(c, zero, (uint64_t)now_us(), seq, false);

    pthread_mutex_lock(&c->stats_mu);
    c->proto_state = WIFI_ST_STOPPED;
    c->detail[0] = 0;
    snprintf(c->detail, sizeof c->detail, "stopped");
    c->source[0] = 0;
    pthread_mutex_unlock(&c->stats_mu);
    c->stopped = true;
}

void elrs_joy_destroy(elrs_joy_t *c) {
    if (!c) return;
    if (!c->stopped) elrs_joy_stop(c);

    atomic_store(&c->worker_quit, true);
    atomic_store(&c->abort_activations, true);
    atomic_store(&c->abort_http, true);
    pthread_mutex_lock(&c->qmu);
    pthread_cond_broadcast(&c->qcv);
    pthread_mutex_unlock(&c->qmu);
    if (c->worker_started) {
        pthread_join(c->worker, NULL);
        c->worker_started = false;
    }
    free_ctx(c);
}

