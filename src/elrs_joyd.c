/*
 * elrs_joyd — the ELRS Joy daemon (Tinkerglass mod program, no preload).
 *
 *   elrs_joyd toggle   started by the menu switch in both directions: if the pid/start in
 *                      run/guerradr_elrs_joy/daemon.pid is alive it is sent SIGTERM and awaited, otherwise
 *                      this process starts listening.
 *
 * Started by the ELRS Joy switch, it reads its config, opens the UDP listener via the portable
 * core (../core/elrs_joy.c), serves run/guerradr_elrs_joy/stream.sock with 84-byte snapshot records,
 * writes run/guerradr_elrs_joy/status for Home and run/guerradr_elrs_joy/elrs_joy.log, and on SIGTERM/SIGINT/SIGHUP
 * releases the module (POST joystick_end) before exiting. The pid file is kept until the release
 * has finished so the switch-off invocation waits for it.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "elrs_joy.h"
#include "joy_config.h"
#include "joy_status.h"
#include "joy_wire.h"
#include "tg_contract.h"
#include "tg_status.h"
#include "tg_stream.h"
#include "tg_guerradr_elrs_joy_contract.h"

static volatile sig_atomic_t g_stop = 0;
static void on_stop(int sig) { (void)sig; g_stop = 1; }

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

typedef struct {
    char run_root[384];
    char run_dir[448];
    char config[448];
    char state[512];
    char status[512];
    char log[512];
} paths_t;

static int make_paths(paths_t *p) {
    const char *root = getenv("TG_RUN_ROOT");
    if (!root || !*root) root = TG_PATH_RUN;
    const char *rdir = getenv("TG_RUN_DIR");
    const char *cf = getenv("TG_CONFIG_FILE");
    snprintf(p->run_root, sizeof p->run_root, "%s", root);
    if (rdir && *rdir) snprintf(p->run_dir, sizeof p->run_dir, "%s", rdir);
    else snprintf(p->run_dir, sizeof p->run_dir, "%s/%s", root, TG_ELRS_JOY_STREAM_ID);
    if (cf && *cf) snprintf(p->config, sizeof p->config, "%s", cf);
    else snprintf(p->config, sizeof p->config, "%s/%s.conf", TG_PATH_CONFIG, TG_ELRS_JOY_STREAM_ID);
    if (snprintf(p->state, sizeof p->state, "%s/%s", p->run_dir, TG_ELRS_JOY_STATE_FILE) >= (int)sizeof p->state) return -1;
    if (snprintf(p->status, sizeof p->status, "%s/%s", p->run_dir, TG_ELRS_JOY_STATUS_FILE) >= (int)sizeof p->status) return -1;
    if (snprintf(p->log, sizeof p->log, "%s/%s", p->run_dir, TG_ELRS_JOY_LOG_FILE) >= (int)sizeof p->log) return -1;
    return 0;
}

/* ---- log file (append, mutex; the core logs from its receive thread and from stop) ---- */
typedef struct {
    char path[512];
    pthread_mutex_t mu;
} log_ctx_t;

static void joy_log(log_ctx_t *lc, const char *fmt, ...)
#ifdef __GNUC__
    __attribute__((format(printf, 2, 3)))
#endif
    ;

static void joy_log(log_ctx_t *lc, const char *fmt, ...) {
    if (!lc || !lc->path[0]) return;
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&lc->mu);
    FILE *f = fopen(lc->path, "a");
    if (f) {
        fputs(line, f);
        fputc('\n', f);
        fclose(f);
    }
    pthread_mutex_unlock(&lc->mu);
}

static void core_log_cb(void *ud, const char *line) {
    joy_log((log_ctx_t *)ud, "%s", line);
}

/* ---- state file (menu switch): pid=/start= lines from tg_status_self ---- */
static bool state_writer(const char *state_path, pid_t *pid_out) {
    char buf[256];
    if (tg_status_read(state_path, buf, sizeof buf) < 0) return false;
    tg_status s;
    tg_status_parse(buf, &s);
    if (s.pid <= 1) {
        /* tolerate a bare pid file */
        char *end = NULL;
        long v = strtol(buf, &end, 10);
        if (!end || (*end && *end != '\n' && *end != '\r')) return false;
        if (v <= 1) return false;
        s.pid = v;
        s.start = 0;
    }
    if (!tg_status_writer_alive(&s)) return false;
    if (pid_out) *pid_out = (pid_t)s.pid;
    return true;
}

static void stop_existing(const char *state_path, int wait_ms, log_ctx_t *lc) {
    pid_t pid = 0;
    if (!state_writer(state_path, &pid)) return;
    joy_log(lc, "stopping daemon pid %ld", (long)pid);
    if (kill(pid, SIGTERM) != 0 && errno != ESRCH) {
        joy_log(lc, "cannot signal pid %ld: %s", (long)pid, strerror(errno));
        return;
    }
    int64_t deadline = mono_ms() + wait_ms;
    while (mono_ms() < deadline) {
        if (!state_writer(state_path, NULL)) return;
        struct timespec ts = { 0, 50000000L };
        nanosleep(&ts, NULL);
    }
    joy_log(lc, "pid %ld still running after %d ms", (long)pid, wait_ms);
}

/* ---- status file ---- */
static char last_status_text[TG_ELRS_JOY_STATUS_MAX + 1];

/* Updater: either a live joy (joy != NULL) or an error text (joy == NULL). */
static void write_status(const paths_t *p, log_ctx_t *lc, const char *self_lines,
                         const elrs_joy_config_t *cfg, const elrs_joy_t *joy, const char *error) {
    rc_snapshot_t snap;
    elrs_joy_stats_t st;
    memset(&snap, 0, sizeof snap);
    memset(&st, 0, sizeof st);
    joy_status_input_t in;
    memset(&in, 0, sizeof in);
    if (joy) {
        elrs_joy_get_snapshot(joy, &snap);
        elrs_joy_get_stats(joy, &st);
        in.state = st.state;
        in.stats = &st;
        in.snap = &snap;
        in.link_ok = snap.link_ok;
        in.error = NULL;
    } else {
        in.state = ELRS_JOY_ERROR;
        in.error = error ? error : "not running";
    }
    if (cfg) {
        in.req_rate_hz = joy_config_rate_hz(cfg);
        in.req_channels = cfg->channels;
        in.target_ip = cfg->target_ip;
    }
    char text[TG_ELRS_JOY_STATUS_MAX + 1];
    joy_status_format(text, sizeof text, self_lines, &in);
    if (strcmp(text, last_status_text) != 0) {
        if (tg_status_store(p->status, text) == 0) {
            snprintf(last_status_text, sizeof last_status_text, "%s", text);
        } else {
            joy_log(lc, "status: cannot write %s: %s", p->status, strerror(errno));
        }
    }
}

/* ---- stream server: run/guerradr_elrs_joy/stream.sock, 84-byte records ---- */
typedef struct {
    const elrs_joy_t *joy;
    log_ctx_t *log;
} stream_ctx_t;

static int send_all(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n > 0) { off += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        return -1;     /* EAGAIN: slow client, close it; never block the stream thread */
    }
    return 0;
}

static void serve_client(int cfd, const elrs_joy_t *joy) {
    int fl = fcntl(cfd, F_GETFL, 0);
    if (fl >= 0) fcntl(cfd, F_SETFL, fl | O_NONBLOCK);

    rc_snapshot_t snap;
    memset(&snap, 0, sizeof snap);
    uint32_t last_seq = 0;
    bool last_link = false;
    bool sent = false;

    while (!g_stop) {
        struct pollfd pfd = { cfd, POLLIN, 0 };
        int pr = poll(&pfd, 1, TG_ELRS_JOY_STREAM_POLL_MS);
        if (pr > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))) break;
        if (pr > 0 && (pfd.revents & POLLIN)) {
            char junk[64];
            ssize_t r = recv(cfd, junk, sizeof junk, MSG_DONTWAIT);
            if (r == 0) break;                       /* peer closed */
            if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) break;
            /* bytes from the consumer are ignored */
        }

        elrs_joy_get_snapshot(joy, &snap);
        if (!sent || snap.seq != last_seq || snap.link_ok != last_link) {
            uint8_t frame[JOY_WIRE_BYTES];
            joy_wire_encode(frame, &snap);
            if (send_all(cfd, frame, sizeof frame) < 0) break;
            last_seq = snap.seq;
            last_link = snap.link_ok;
            sent = true;
        }
    }
}

static void *stream_main(void *arg) {
    stream_ctx_t *sc = arg;
    int lfd = tg_stream_listen(TG_ELRS_JOY_STREAM_ID);
    if (lfd < 0) {
        joy_log(sc->log, "stream: cannot listen: %s", strerror(errno));
        return NULL;
    }
    while (!g_stop) {
        int cfd = tg_stream_accept(lfd, 100);
        if (cfd < 0) continue;                        /* timeout, EINTR, or accept error: recheck g_stop */
        serve_client(cfd, sc->joy);
        close(cfd);
    }
    close(lfd);
    char sock[256];
    if (tg_stream_path(TG_ELRS_JOY_STREAM_ID, sock, sizeof sock) == 0) unlink(sock);
    return NULL;
}

int main(int argc, char **argv) {
    bool toggle = argc > 1 && strcmp(argv[1], "toggle") == 0;
    (void)argc;

    paths_t p;
    if (make_paths(&p) != 0) return 2;

    log_ctx_t lc;
    memset(&lc, 0, sizeof lc);
    snprintf(lc.path, sizeof lc.path, "%s", p.log);
    pthread_mutex_init(&lc.mu, NULL);

    if (toggle) {
        pid_t pid = 0;
        if (state_writer(p.state, &pid)) {
            stop_existing(p.state, TG_ELRS_JOY_STOP_WAIT_MS, &lc);
            return 0;
        }
        unlink(p.state);   /* stale from a crash/power cut */
    }

    signal(SIGTERM, on_stop);
    signal(SIGINT, on_stop);
    signal(SIGHUP, on_stop);
    signal(SIGPIPE, SIG_IGN);

    mkdir(p.run_dir, 0755);   /* normally exists (tgd creates run/<id>) */
    FILE *lf = fopen(p.log, "w");
    if (lf) fclose(lf);       /* fresh log per start */

    char self[64];
    if (tg_status_self(self, sizeof self) <= 0) snprintf(self, sizeof self, "pid=%ld\n", (long)getpid());
    if (tg_status_store(p.state, self) != 0) {
        joy_log(&lc, "cannot write state file %s: %s", p.state, strerror(errno));
        return 1;
    }

    elrs_joy_config_t cfg;
    joy_config_defaults(&cfg);
    char text[2048], cfg_err[160] = "";
    int rn = tg_status_read(p.config, text, sizeof text);
    if (rn == 0) {
        joy_config_from_text(&cfg, text, cfg_err, sizeof cfg_err);
        if (cfg_err[0]) joy_log(&lc, "config: %s", cfg_err);
    }
    char check_err[160] = "";
    if (elrs_joy_config_check(&cfg, check_err, sizeof check_err) != 0) {
        joy_log(&lc, "config invalid: %s", check_err);
        write_status(&p, &lc, self, &cfg, NULL, check_err);
        while (!g_stop) usleep(50000);               /* stay on so Home shows ERROR until switched off */
        unlink(p.status);
        unlink(p.state);
        return 0;
    }

    joy_log(&lc, "starting: %d Hz x %d, target %s, UDP %u, HTTP %u",
            joy_config_rate_hz(&cfg), cfg.channels, cfg.target_ip[0] ? cfg.target_ip : "auto-discover",
            (unsigned)cfg.udp_port, (unsigned)cfg.http_port);

    char core_err[256] = "";
    elrs_joy_t *joy = elrs_joy_create(&cfg, core_log_cb, &lc, core_err, sizeof core_err);
    if (!joy) {
        joy_log(&lc, "cannot start: %s", core_err);
        write_status(&p, &lc, self, &cfg, NULL, core_err);
        while (!g_stop) usleep(50000);
        unlink(p.status);
        unlink(p.state);
        return 1;
    }

    memset(last_status_text, 0, sizeof last_status_text);
    write_status(&p, &lc, self, &cfg, joy, NULL);

    stream_ctx_t sc = { joy, &lc };
    pthread_t stream_thread;
    int pr = pthread_create(&stream_thread, NULL, stream_main, &sc);
    bool stream_started = pr == 0;
    if (!stream_started) joy_log(&lc, "stream: cannot start thread: %s", strerror(pr));

    /* Status: rewrite when the state changes immediately, otherwise at most once per period. */
    int64_t next_status = mono_ms() + TG_ELRS_JOY_STATUS_PERIOD_MS;
    elrs_joy_state_t last_state = ELRS_JOY_STOPPED;
    {
        elrs_joy_stats_t st;
        elrs_joy_get_stats(joy, &st);
        last_state = st.state;
    }
    while (!g_stop) {
        struct timespec ts = { 0, 50000000L };
        nanosleep(&ts, NULL);
        elrs_joy_stats_t st;
        elrs_joy_get_stats(joy, &st);
        int64_t now = mono_ms();
        if (st.state != last_state) {
            joy_log(&lc, "state: %s", elrs_joy_state_name(st.state));
            write_status(&p, &lc, self, &cfg, joy, NULL);
            last_state = st.state;
            next_status = now + TG_ELRS_JOY_STATUS_PERIOD_MS;
        } else if (now >= next_status) {
            write_status(&p, &lc, self, &cfg, joy, NULL);
            next_status = now + TG_ELRS_JOY_STATUS_PERIOD_MS;
        }
    }

    if (stream_started) pthread_join(stream_thread, NULL);
    elrs_joy_destroy(joy);           /* releases the module: joystick_end, awaited up to 1.5 s */
    unlink(p.status);
    unlink(p.state);                 /* switch-off waits on this file, so remove it last */
    joy_log(&lc, "stopped");
    pthread_mutex_destroy(&lc.mu);
    return 0;
}
