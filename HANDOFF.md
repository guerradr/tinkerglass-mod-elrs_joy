# ELRS Joy — Handoff

Mod id: `guerradr_elrs_joy` (renamed from `elrs_joy` for publication)
Version: `0.1.2` - tag `v0.1.2` (RC stream ABI v1 unchanged since 0.1.0)
Published repository (contents of `mod/`): <https://github.com/guerradr/tinkerglass-mod-elrs_joy>
Release asset: `tinkerglass-mod.zip`
SHA-256 (v0.1.0 manual asset): `EA4CB32772D47FBEEF461FCE4540E2AF6F36E781E7E5B4228C7E56B6D7D12A2A`; v0.1.1 and v0.1.2 are built by GitHub Actions, digests on the release page
Target: DJI Goggles 3 (`zv902`), firmware `>=1.0.1600`, Tinkerglass SDK `1.6.0`
License: AGPL-3.0-or-later; vendored protocol core (`mod/core/vendor/elrs_ref/`) MIT

This file is the contract for the next consumer (StickTime). The implementation lives in
`mod/`; the development/monorepo copy is the parent of `mod/`.

---

## 1. RC snapshot ABI v1 (frozen for `v0.1.0`)

### 1.1 Where the data is

| Item | Value |
|---|---|
| Producer | `elrs_joyd` (runs while the **ELRS Joy** switch is on) |
| On-goggles socket | `$TG_RUN_ROOT/guerradr_elrs_joy/stream.sock` (normally `/data/tinkerglass/run/guerradr_elrs_joy/stream.sock`) |
| Host access | Tinkerglass link stream for mod id `guerradr_elrs_joy` (`StreamOpen`/`core.link`), while the daemon is running |
| Protocol | raw AF_UNIX stream with fixed 84-byte records, **no request/response**, server pushes |
| Clients | **one connected consumer at a time** (see §1.5) |
| Record cadence | first record immediately on connect (latest snapshot), then one record per published snapshot: every applied frame (250 Hz default, 500 Hz configured) and one per failsafe entry/recovery |
| Socket lifetime | created when the daemon starts after the switch is turned on; unlinked on clean stop |

This replaces the `tg_hub.h` RC snapshot idea from the early plan: a third-party mod cannot add
hub topics (`core.hub` only exposes IMU `TG_HUB_TOPIC_IMU`), and preload code must not block or
own sockets. The daemon is a `build.bins` program behind a menu `kind: "toggle"` switch.

### 1.2 Record layout — 84 bytes, little-endian

| Offset | Size | Type | Field |
|---:|---:|---|---|
| 0 | 4 | bytes | magic ASCII `E L R J` (`0x45 0x4C 0x52 0x4A`) |
| 4 | 1 | u8 | version = `1` |
| 5 | 1 | u8 | flags; bit 0 = `link_ok`, bits 1..7 = 0 |
| 6 | 2 | u8[2] | reserved = 0 |
| 8 | 4 | u32 LE | `seq` — publication sequence, wraps at 2^32; compare by inequality, not `>` |
| 12 | 8 | u64 LE | `stamp_us` — `CLOCK_MONOTONIC` receive timestamp of the last applied frame, µs; on failsafe publication it is the detection time |
| 20 | 64 | f32[16] LE | normalized channels, IEEE-754 binary32 |
| **84** | | | next record immediately follows |

Code: `mod/src/joy_wire.h` (`joy_wire_encode`/`joy_wire_decode`, `JOY_WIRE_BYTES = 84`,
`JOY_WIRE_VERSION = 1`). Reference reader: `mod/test/stream_client.c`; in-toolkit reader:
`mod/src/ui_view.c`.

### 1.3 Channel mapping and normalization

| Index | Channel | Range | Rule |
|---:|---|---|---|
| 0 | CH1 Roll | −1.0 … +1.0 | reference `wifi_raw_to_stick(raw) / 1024.0` |
| 1 | CH2 Pitch | −1.0 … +1.0 | same |
| 2 | CH3 Throttle | 0.0 … 1.0 | `raw / 32767.0` |
| 3 | CH4 Yaw | −1.0 … +1.0 | same as roll |
| 4..15 | CH5..CH16 | −1.0 … +1.0 | same as roll; CH9..CH16 are two/three-position switches |
| missing channels in a frame | — | neutral 0.0 | channels beyond the frame's count are 0 |

Float test values from a real ELRS module at rest: `[-0.005, 0.006, 0.002, -0.004, 0.967,
-0.312, -1, -1, -1, -1, -1, -1, 0, 0, 0, 0]` (sticks centered, throttle low, switches at ends).

### 1.4 Semantics and failsafe

- A **published snapshot** is emitted for every valid channel frame. Raw ELRS frames are
  `u8 type(1), u8 count(4..16), u16le raw[count]` (0..32767); placeholder frames containing
  `0xF26A` in any channel are dropped by the reference engine, as are all-out-of-range frames
  and frames from a second source while another module is locked.
- `link_ok` is `true` while the last valid frame is ≤ **150 000 µs** old
  (`ELRS_JOY_FAILSAFE_US`). When the deadline passes, the watchdog publishes exactly one
  snapshot with `flags.link_ok = 0`, **all 16 channels = 0.0**, a new `seq`, and `stamp_us` = the
  detection time. It does not require another frame to observe failsafe.
- On the next valid frame after a failsafe, a normal frame snapshot is published and
  `link_ok` returns to `1`; no explicit re-arm event exists.
- After ~3 s of silence the daemon releases its module lock and enters SEARCHING; if the module
  comes back (or another beacon appears) it re-activates automatically. `link_ok` is already 0
  throughout SEARCHING (no snapshot is published simply for entering SEARCHING; the last one
  already had `link_ok = 0`).
- **Consumer rule:** treat `link_ok = 0` as real failsafe: throttle = 0, roll/pitch/yaw = 0,
  hold or pause physics, and do not rely on receiving more records while the link is down. The
  source already supplies zeroed channels; do not re-normalize or reinterpret them.
- `seq` increments on every published snapshot (applied frame + failsafe publication + first
  frame after recovery). It is not the number of raw frames on the air; use it only to detect
  new records after reading.
- `stamp_us` is monotonic. Do not mix it with wall-clock time; differences are valid for
  interval/age calculations. The daemon's stats (rate/P50/P99/loss) are **not** in the stream;
  read the status file only for monitoring, never for flight control.

### 1.5 Client rules, limits and recommended reconnect logic

1. Connect when starting the consumer. If the socket is missing or `connect()` fails, retry
   every ~300 ms while the game/sim is waiting; show SEARCHING/OFFLINE locally.
2. **Only one client is served at a time.** `elrs_joyd` accepts one connection and sends records
   to it until it closes; a second client's `connect()` can sit in the backlog and receive
   nothing until the first closes. Do not leave the **ELRS Sticks** app or a host `tg` stream
   open while StickTime is consuming. For a multi-consumer future, fan out snapshots inside
   StickTime or change the daemon (ABI break).
3. Read exactly 84 bytes per record (loop on short reads). The first record is guaranteed to
   start at connection byte 0. Validate magic and version; on mismatch close and reconnect.
4. EOF means the daemon stopped or the link was closed. Close the socket, apply local failsafe
   (throttle 0), then retry connecting every ~300 ms. The socket file disappears on clean stop
   and is recreated when the switch is turned back on.
5. The daemon never blocks its UDP receive path on a slow consumer: the stream thread sends
   non-blocking and drops/closes a client whose socket would block. Keep reads prompt.
6. Snapshot rate is the requested frame rate (default 250 Hz, max 1000 Hz supported). A consumer
   that only needs 100–250 Hz should process every record or keep the latest by `seq`; do not
   queue unbounded snapshots.

### 1.6 Example reader pseudocode

```c
int fd = connect_unix("/data/tinkerglass/run/guerradr_elrs_joy/stream.sock");
for (;;) {
    uint8_t rec[84];
    if (read_full(fd, rec, sizeof rec) != 0) { local_failsafe(); sleep_ms(300); fd = reconnect(); continue; }
    rc_snapshot_t s;
    if (!joy_wire_decode(rec, &s)) { close(fd); fd = reconnect(); continue; }
    if (!s.link_ok) { st_set_sticks_zero(&sim); } else { st_set_sticks(&sim, s.ch); }
    st_step_and_render(&sim, &s);   /* use s.stamp_us for dt/age */
}
```

---

## 2. Files, status, configuration, lifecycle

### 2.1 Status file (`run/guerradr_elrs_joy/status`)

Key/value lines, written whole via `tg_status_store` only when text changes (state changes
immediately, otherwise at most once per second). Begins with `tg_status_self` lines (`pid=`,
`start=`). Keys: `tone` (`grey` SEARCHING/STOPPED, `green` ACTIVE, `red` FAILSAFE, `amber`
ERROR), `value` (`SEARCHING`, `ACTIVE 250 Hz`, `FAILSAFE`, `ERROR`, `Stopped`), `detail`
(source IP, P99 ms, rolling loss %, target/rate/channels when searching), `short=ELRS Joy`.
Log file `run/guerradr_elrs_joy/elrs_joy.log` lists activation, state transitions, release.
The Home card reads the status file through core.settings.

### 2.2 Config (`/data/tinkerglass/config/guerradr_elrs_joy.conf`, `tg config guerradr_elrs_joy`)

| Key | Default | Range / meaning |
|---|---|---|
| `target_ip` | `""` | IPv4 of the ELRS module; empty = discover by UDP beacon |
| `rate_hz` | `250` | 10..1000, becomes `interval_us = round(1e6 / rate_hz)` in the `joystick_begin` POST |
| `channels` | `16` | 4..16 requested channels |

Read once at daemon start. Changing them requires toggling **ELRS Joy** off/on (the settings
help says so). Invalid values fall back to defaults and log a `config:` line.

### 2.3 Switch / process lifecycle

- Manifest entry: `kind: "toggle"`, `run: "elrs_joyd"`, `args: ["toggle"]`, `state:
  "guerradr_elrs_joy/daemon.pid"`.
- Both directions launch `elrs_joyd toggle`. It reads the pid+start in `daemon.pid`; if alive,
  sends SIGTERM and waits up to 4 s. Otherwise it starts as the daemon.
- The daemon writes `daemon.pid` (`tg_status_self`), answers clean stop by calling
  `wifi_proto_release`/`joystick_end` (up to 1.5 s, then aborts), logs
  `Released <ip>: it broadcasts again...`, and removes `status`, `stream.sock` and then
  `daemon.pid` last. Killing it with SIGKILL can leave the module streaming; power-cycle the TX
  module to recover.
- On the real module: clean stop logs `Released 192.168.4.105...` and the module re-appears by
  beacon on the next switch-on (measured <8 s including beacon wait/reconnect).
- The mod contains **no preload**; nothing runs in `dji_glasses` and no `/system` or `/vendor`
  file is written.

### 2.4 Network protocol handled by the core

- Module discovery: ELRS UDP beacon `"ELRS" u8 version, u16le port, u8 name_len, name` (every
  ~5 s while idle); Crossfire `VELOCIDRONE...`.
- Activation: HTTP `POST http://<module>:80/udpcontrol` with body
  `action=joystick_begin&interval=<us>&channels=<n>`; release/restart uses
  `action=joystick_end` (restart = end then begin). Reference rules R1–R14 live unmodified in
  `mod/core/vendor/elrs_ref/`.
- Stream frames: UDP to port 11000 on the poster (`u8 type, u8 count, u16le[count]`).
- Endpoint in the verified field setup: goggles hotspot `Goggles3-ELRS` (2.4 GHz channel 6,
  `192.168.4.1`) ← ELRS TX module as station (DHCP `192.168.4.105`), target empty.

---

## 3. Verification evidence (2026-12-22)

- **Host tests** (`sh core/tests/run_tests.sh`): 117 parser + 44 stats + 78 mod-logic checks,
  fake-module integration at 250 Hz×16 and 500 Hz×8, failsafe zero/recover, clean release.
  Host daemon integration (`mod/test/daemon_host_test.sh`) reaches `ACTIVE 500 Hz`, decodes 4
  stream records, toggles off via SIGTERM and reports `Released`. UI previews
  (`mod/test/run_ui_preview.sh`) render 1920×1080 active/searching/failsafe/offline frames.
- **Device build/check**: NDK r27c, checkout Tinkerglass SDK 1.6.0; standalone release packed and
  `tg dev check --release=... --target=g3` → compatible, 0 errors, 0 warnings. `tgd` stayed pid
  3749 for the whole real-module session (no supervisor restarts).
- **Goggles RAM try** (`v0.5.0-dev-63d0d18-19cb2fc3`, all persistent legacy mods replaced in RAM
  only): console toggle works, `ui_view` renders from the stream, Home status works.
- **Real ELRS module on goggles**: beacon auto-discovery and explicit lock at `192.168.4.105`;
  ACTIVE 248–252 Hz; P99 6–10 ms; rolling loss 0–1.6% (real 2.4 GHz hotspot). User moved sticks
  and confirmed the bars followed.
- **Failsafe/recovery**: user powered TX off and on. Status/log: `ACTIVE` → red `FAILSAFE`
  (`no frames >150 ms from 192.168.4.105`) → `Source ... went quiet` → `searching` →
  `Discovery beacon ... activating` → `POST 200 OK` → locked → `ACTIVE` again automatically;
  user reported “reconnection works flawlessly”.
- **Soak/resource**: 309.9 s active observation including the power-cycle drill, daemon CPU
  11.03 s ≈ 3.6% of one core, VmRSS ≈ 2.1 MB, no `tgd` restart or crash. (A stricter 5-minute
  uninterrupted window after the drill was not separately timed; the 310 s window includes
  ~15–20 s of failsafe/searching.)
- **Clean teardown**: switch off → `Released 192.168.4.105...`, state/status/socket removed;
  switch on → ACTIVE 249 Hz in <8 s without a module power cycle.
- Evidence files under `build/` (git-ignored): `ondevice-real-active.png`,
  `ondevice-real-after-recovery.png`, `ondevice-real-console.png`, `ondevice-real-soak.log`,
  `ondevice-real-final.log`; bench probe logs `probe-bench-250.log`, `probe-bench-500x8.log`,
  `probe-bench-discover.log`.

---

## 4. Known limitations and things to watch

1. **One stream client at a time.** Close ELRS Sticks/host clients before StickTime connects.
2. **No sanitizer run on this Windows host** (w64devkit has no ASan/UBSan runtime). Run
   `SAN=1 sh core/tests/run_tests.sh` under Linux/WSL2/CI before a release if possible.
3. **Loss metric** is rolling rate deficit over ≤1 s (expected frames at requested interval minus
   received), not per-packet sequence loss; there is no sequence number in the ELRS WiFi frames.
4. **Crossfire is implemented by the reference engine but not tested here.** The guide targets
   ELRS ≥ 3.4 (250/500 Hz tested on the real module).
5. **Settings are read at start**; toggle the switch after editing.
6. **Real radio contention** between the goggles hotspot (2.4 GHz ch 6) and the ELRS RC link was
   not instrumented; P99 ~6–10 ms in the quiet bench test. For field use, try channels 1/6/11
   away from the RC link; this is the first thing to inspect if jitter rises.
7. **Publishing trust:** `v0.1.0` was uploaded manually; `v0.1.1` and `v0.1.2` are built and attested by GitHub Actions in the mod repository (shared `mod-release.yml`) and announced to the proxy. Both were attested by a maintainer after review (`v0.1.2` in review issue #48, archive SHA-256 `9dca19bcc7c5c9c5c62136e295a5d228d819afe817e00c8538c04d5fe812231f`); `v0.1.2` Beta is trusted by maintainers and appears in the default marketplace listing without Developer mode.
8. The published repository is a mirror of `mod/` (tag `v0.1.2` plus follow-up docs commits); edit `mod/` here, bump the
   version, rebuild/pack, then update that repository's files and tag. Do not edit the GitHub
   copy independently.

---

## 5. Build / test / release commands

```sh
# host tests (from monorepo root; portable toolchain in tools/ on this PC)
sh core/tests/run_tests.sh
sh mod/test/run_ui_preview.sh
sh mod/test/daemon_host_test.sh

# keep mod/core in sync after editing core/
sh scripts/sync-mod-core.sh

# device build + release (from vendor/tinkerglass checkout)
cd vendor/tinkerglass
ANDROID_NDK_HOME=... pnpm tg dev pack --dir=../../mod --platform=zv902
pnpm tg dev check --release=out/tinkerglass-mod.zip --target=g3
```

Trying on the goggles is RAM-only via preview + confirm (installed legacy mods must be replaced
for the temporary session):

```sh
pnpm tg dev push background pcdisplay sounds aircraft_list analog osd_fonts network screencast guerradr_elrs_joy --preview
# repeat with --confirm=<hash> from the preview
```

---

## 6. Repo map

```
PLAN.md / STATUS.md / DECISIONS.md / HANDOFF.md   project docs
core/                 portable C core (+ vendored MIT reference protocol engine, tests)
host/probe_main.c     native probe CLI
mod/                  self-contained published mod (mod.json at its root)
  mod.json id guerradr_elrs_joy, platforms zv902 >=1.0.1600, sdk ^1.6.0
  contract.json + gen/tg_guerradr_elrs_joy_contract.h
  src/elrs_joyd.c, ui_view.c, joy_config.*, joy_status.*, joy_wire.h
  core/               synced copy of root core/
  test/               host logic test, fake module (host + on-device), stream client, UI preview
docs/                 Phase 2/3/5 checklists
scripts/              sync-mod-core.sh
```
