#!/bin/sh
# Host integration test for the actual mod daemon (elrs_joyd.c + core) against the fake ELRS
# module, on MSYS2 or Linux. Uses the default UDP 11000 and module HTTP port 80 on 127.0.0.2.
# Verifies: config file, status file ACTIVE/500 Hz/8 ch, stream records via joy_wire, toggle-off
# releasing the module with joystick_end and removing the state/status files.
#
# Requires: a built host elrs_joyd (set DAEMON), stream_client, Python with core/tests/fake_elrs.py,
# and a Tinkerglass SDK include tree (SDK). Run from anywhere.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$ROOT"
DAEMON=${DAEMON:-build/host-dev/elrs_joyd.exe}
CLIENT=${CLIENT:-build/host-dev/stream_client.exe}
PY=${PYTHON:-python}
RUNROOT=${RUNROOT:-$ROOT/build/host-dev/run}
FAKE_LOG=${FAKE_LOG:-build/host-dev/fake.log}
mkdir -p "$RUNROOT/guerradr_elrs_joy" "$RUNROOT/config"
CFG="$RUNROOT/config/guerradr_elrs_joy.conf"
printf 'rate_hz=500\nchannels=8\ntarget_ip=127.0.0.2\n' > "$CFG"

# Build the stream client if needed (same toolchain as the host daemon).
if [ ! -x "$CLIENT" ]; then
    "${CC:-gcc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror -I mod/core -I mod/src -o "$CLIENT" mod/test/stream_client.c
fi

export TG_RUN_ROOT="$RUNROOT"
export TG_RUN_DIR="$RUNROOT/guerradr_elrs_joy"
export TG_CONFIG_FILE="$CFG"
rm -f "$RUNROOT/guerradr_elrs_joy/daemon.pid" "$RUNROOT/guerradr_elrs_joy/status" "$RUNROOT/guerradr_elrs_joy/stream.sock"

# Fake module: program mode prints requests and stream state.
"$PY" core/tests/fake_elrs.py --ip 127.0.0.2 --http-port 80 --kind elrs \
    --stream-port 11000 --beacon-to 127.0.0.1:11000 --duration 20 --sweep > "$FAKE_LOG" 2>&1 &
FAKE=$!
i=0
while [ $i -lt 50 ] && ! grep -q '^fake elrs module on' "$FAKE_LOG" 2>/dev/null; do
    sleep 0.1
    i=$((i + 1))
done
# The line is printed after ThreadingHTTPServer is constructed; a short settle avoids a rare
# first-POST connection-refused race on loaded Windows hosts.
sleep 0.2
if ! grep -q '^fake elrs module on' "$FAKE_LOG" 2>/dev/null; then
    echo "FAIL: fake module did not start" >&2
    cat "$FAKE_LOG" >&2 || true
    kill "$FAKE" 2>/dev/null || true
    exit 1
fi

"$DAEMON" > build/host-dev/daemon.out 2>&1 &
DPID=$!
STATUS="$RUNROOT/guerradr_elrs_joy/status"
STATE="$RUNROOT/guerradr_elrs_joy/daemon.pid"
ok=0
i=0
while [ $i -lt 60 ]; do
    if [ -f "$STATUS" ] && grep -q '^value=ACTIVE 500 Hz' "$STATUS"; then ok=1; break; fi
    sleep 0.1
    i=$((i + 1))
done
echo "--- status file ---"
cat "$STATUS" 2>/dev/null || true
if [ "$ok" != 1 ]; then
    echo "FAIL: status did not become ACTIVE 500 Hz" >&2
    cat build/host-dev/daemon.out >&2 || true
    cat "$FAKE_LOG" >&2 || true
    kill "$DPID" 2>/dev/null || true
    kill "$FAKE" 2>/dev/null || true
    exit 1
fi
grep -q '^tone=green' "$STATUS" || { echo "FAIL: tone not green" >&2; exit 1; }
grep -q '^detail=127.0.0.2 | P99 ' "$STATUS" || { echo "FAIL: detail missing source/jitter" >&2; exit 1; }
grep -q '^pid=' "$STATUS" || { echo "FAIL: status missing pid" >&2; exit 1; }

echo "--- stream records ---"
# The stream record contains the normalized sticks; with --sweep ch0..3 change over time.
"$CLIENT" "$RUNROOT/guerradr_elrs_joy/stream.sock" 4 > build/host-dev/stream.out
cat build/host-dev/stream.out
[ "$(wc -l < build/host-dev/stream.out)" -eq 4 ] || { echo "FAIL: expected 4 stream records" >&2; exit 1; }
grep -q 'rec=0 seq=' build/host-dev/stream.out || { echo "FAIL: no record 0" >&2; exit 1; }
# Frames are applied: seq must strictly increase across records of an active stream.
awk '{ s = $0; sub(/^.* seq=/, "", s); sub(/ .*/, "", s);
       if (NR > 1 && s + 0 <= prev + 0) { print "FAIL: seq not increasing"; exit 1 }
       prev = s }' build/host-dev/stream.out || exit 1

echo "--- toggle off (state pid alive -> SIGTERM -> release) ---"
"$DAEMON" toggle
if [ -f "$STATE" ]; then echo "FAIL: state file still present after toggle off" >&2; exit 1; fi
if [ -f "$STATUS" ]; then echo "FAIL: status file still present after toggle off" >&2; exit 1; fi
sleep 0.2
echo "--- fake module log (requests) ---"
cat "$FAKE_LOG"
grep -q 'joystick_begin' "$FAKE_LOG" || { echo "FAIL: fake module saw no joystick_begin" >&2; exit 1; }
grep -q 'joystick_end' "$FAKE_LOG" || { echo "FAIL: fake module saw no joystick_end" >&2; exit 1; }
echo "--- daemon log ---"
cat "$RUNROOT/guerradr_elrs_joy/elrs_joy.log"

kill "$FAKE" 2>/dev/null || true
kill "$DPID" 2>/dev/null || true
wait "$FAKE" 2>/dev/null || true
wait "$DPID" 2>/dev/null || true
echo "daemon host test passed"
