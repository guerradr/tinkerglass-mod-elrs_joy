/*
 * Reference consumer for the ELRS Joy stream socket (host test only, POSIX AF_UNIX).
 * Usage: stream_client <socket-path> [records]
 * Prints one line per 84-byte record decoded with joy_wire.h; exits non-zero on timeout/bad data.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "joy_wire.h"

static volatile sig_atomic_t timed_out = 0;
static void on_alarm(int sig) { (void)sig; timed_out = 1; }

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: stream_client <socket-path> [records]\n");
        return 2;
    }
    int want = argc > 2 ? atoi(argv[2]) : 1;
    if (want < 1) want = 1;

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); return 1; }
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    if (strlen(argv[1]) >= sizeof a.sun_path) { fprintf(stderr, "path too long\n"); return 1; }
    snprintf(a.sun_path, sizeof a.sun_path, "%s", argv[1]);
    signal(SIGALRM, on_alarm);
    alarm(6);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        perror("connect");
        return 1;
    }
    for (int i = 0; i < want; i++) {
        uint8_t rec[JOY_WIRE_BYTES];
        size_t got = 0;
        while (got < sizeof rec) {
            ssize_t n = read(fd, rec + got, sizeof rec - got);
            if (n > 0) { got += (size_t)n; continue; }
            if (n < 0 && errno == EINTR && !timed_out) continue;
            fprintf(stderr, "record %d: %s after %zu bytes\n", i,
                    n == 0 ? "EOF" : timed_out ? "timeout" : "read error", got);
            return 1;
        }
        rc_snapshot_t s;
        if (!joy_wire_decode(rec, &s)) {
            fprintf(stderr, "record %d: bad magic/version\n", i);
            return 1;
        }
        printf("rec=%d seq=%u link=%d stamp_us=%llu ch=[%s", i, s.seq, s.link_ok ? 1 : 0,
               (unsigned long long)s.stamp_us, "");
        for (int k = 0; k < 16; k++) printf("%s%.3f", k ? " " : "", s.ch[k]);
        printf("]\n");
        fflush(stdout);
    }
    close(fd);
    return 0;
}
