# ELRS Joy — ExpressLRS Wi-Fi joystick on the DJI Goggles 3

> Published as <https://github.com/guerradr/tinkerglass-mod-elrs_joy> (current tag `v0.1.2`, built by GitHub Actions).
> This folder is self-contained for the mod (manifest, sources, core copy and mod tests).
> The host probe, reference protocol engine tests and integration harness live in the
> development monorepo; `HANDOFF.md` documents the frozen RC stream ABI.

A Tinkerglass mod (schema 3, Goggles 3 `zv902`, firmware `01.00.1600` or later 1.x) that listens
for an ExpressLRS TX module's **Wi-Fi joystick** stream and turns it into normalized RC sticks.
No preload, no `/system` or `/vendor` writes, RAM-try safe.

> Status: beta. Host tests pass; on-goggles use (firmware `01.00.1600`, ELRS ≥ 3.4) is verified
> for ACTIVE 250 Hz streaming, failsafe recovery, clean teardown, and StickTime input.

## What it does

- **Daemon `elrs_joyd`** (menu switch **ELRS Joy**): binds UDP 11000, discovers an ELRS module by
  its `ELRS` beacon (or uses the configured IPv4 address), activates it with
  `POST /udpcontrol action=joystick_begin&interval=<us>&channels=<n>`, parses channel frames,
  publishes a lock-free normalized `rc_snapshot_t` with a 150 ms failsafe, and releases the module
  with `action=joystick_end` on switch-off / SIGTERM / SIGINT / SIGHUP.
- **Home card + Mods page status** (`run/guerradr_elrs_joy/status`): tone, `value` and `detail` for
  SEARCHING / ACTIVE / FAILSAFE / ERROR, plus the latest statistics.
- **Stream** (`run/guerradr_elrs_joy/stream.sock`, via `tg_stream_listen("guerradr_elrs_joy")`): 84-byte snapshot
  records for real-time consumers such as the future StickTime port. One client at a time.
- **ELRS Sticks** (menu app `ui_view`): full-screen monitor of link state and the Roll, Pitch,
  Throttle and Yaw bars, fed only from the stream socket.
- **Log**: `run/guerradr_elrs_joy/elrs_joy.log` (listed under Home → Logs → ELRS Joy).

## Settings (`More → tinkerglass → Mods → ELRS Joy` / `tg config guerradr_elrs_joy`)

| Key | Default | Meaning |
|---|---|---|
| `target_ip` | empty | Module IPv4 address; empty uses beacon discovery |
| `rate_hz` | 250 | Requested update rate, 10..1000 Hz |
| `channels` | 16 | Requested channel count, 4..16 |

The daemon reads these once at start; **switch ELRS Joy off and on** after changing them.

## Channel contract (`rc_snapshot_t`, `core/elrs_joy.h`)

| Field | Meaning |
|---|---|
| `ch[16]` | CH1 roll, CH2 pitch, CH3 throttle (0..1), CH4 yaw, CH5..CH16 switches; others −1..+1 |
| `stamp_us` | Monotonic receive timestamp of the frame |
| `seq` | Publication sequence: one per applied frame, plus one per failsafe entry/recovery |
| `link_ok` | `false` when no valid frame arrived for more than 150 ms (`ELRS_JOY_FAILSAFE_US`) |

Normalization: CH1/2/4 and CH5..16 use the reference `wifi_raw_to_stick(raw) / 1024.0` mapping;
CH3 throttle is `raw / 32767.0`. On failsafe the published snapshot has all channels zeroed (so
throttle is exactly 0), `link_ok = false`. A raw wire frame is `u8 type, u8 count, count × u16le`
(count 4..16); placeholder `0xF26A` frames are dropped.

## Stream wire format (84 bytes, little-endian)

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | magic `E L R J` |
| 4 | 1 | version = 1 |
| 5 | 1 | flags: bit 0 = `link_ok` |
| 6 | 2 | reserved = 0 |
| 8 | 4 | `seq` (uint32) |
| 12 | 8 | `stamp_us` (uint64) |
| 20 | 64 | `ch[16]` (float32 each) |
| **84** | | end of record |

The first record after connecting is the current snapshot; then one record per change. A record
with `link_ok = 0` carries zeroed channels. `ui_view` is the reference reader
(`src/joy_wire.h`).

## Menu switch behaviour

Both directions launch `elrs_joyd toggle` (Tinkerglass `kind: "toggle"`, state
`guerradr_elrs_joy/daemon.pid`). If `daemon.pid` names a live process, the new invocation sends it SIGTERM
and waits up to `stop_wait_ms` (4 s); the daemon releases the module (`joystick_end`, up to 1.5 s)
before removing `daemon.pid` last. Otherwise the invocation starts the daemon itself.

If a previous client crashed without `joystick_end`, the ELRS module keeps streaming and stops
beaconing; power-cycle the module (or its Wi-Fi) to recover. The daemon logs release failures.

## Build and test

Host core/probe/integration tests (no hardware, fake module included):

```sh
sh core/tests/run_tests.sh
```

Needs a C11 compiler with pthreads (`gcc`/`cc`) and Python 3. On this Windows machine a portable
`w64devkit` and Python in `tools/` were used (see `DECISIONS.md`).

Probe on a bench module (WSL2 or Linux recommended):

```sh
./build/tests/probe                 # auto-discover, 250 Hz, 16 channels
./build/tests/probe --tx 192.168.4.2 --rate 500 --channels 8
./build/tests/probe --json --seconds 5
```

The mod folder is self-contained (core copied under `core/`; sync with `scripts/sync-mod-core.sh`).
Device build/try from a Tinkerglass checkout with the Android NDK and `mods-external/guerradr_elrs_joy`
pointing at this folder:

```sh
pnpm tg dev check --dir=mod --target=g3
pnpm tg dev build --only=guerradr_elrs_joy
pnpm tg dev push guerradr_elrs_joy            # RAM-only try, on the goggles
```

## On-device loopback check (no radio needed)

To exercise the real daemon/core/ui_view/stream path on the goggles without an ELRS module, build
`mod/test/fake_elrs_ondevice.c` for Android and run it from `/data/local/tmp`:

```sh
$NDK/toolchains/llvm/prebuilt/windows-x86_64/bin/aarch64-linux-android28-clang.cmd \
    -O2 -fPIE -pie -o build/android/fake_elrs mod/test/fake_elrs_ondevice.c -lm
adb push build/android/fake_elrs /data/local/tmp/elrs_fake
adb shell "chmod 755 /data/local/tmp/elrs_fake; /data/local/tmp/elrs_fake /data/local/tmp/elrs_fake_mode > /data/local/tmp/elrs_fake.log 2>&1 &"
```

Set `target_ip=127.0.0.1` with `tg config guerradr_elrs_joy target_ip=127.0.0.1`, toggle ELRS Joy on, then
watch `run/guerradr_elrs_joy/status` / open ELRS Sticks. `echo silent > /data/local/tmp/elrs_fake_mode`
stops the frames (FAILSAFE); `rm /data/local/tmp/elrs_fake_mode` resumes. Clean up afterwards:
kill the fake process, remove `/data/local/tmp/elrs_fake*`, and clear the setting
(`tg config guerradr_elrs_joy target_ip=` or delete `config/guerradr_elrs_joy.conf`). This was used successfully on
2026-12-22 (250 Hz ACTIVE, failsafe drill, 60 s soak); the fake sends from user space, so its
jitter numbers are not a radio/Wi-Fi measurement.

## Layout

```
core/                     portable core (also copied to mod/core for the publishable mod)
  elrs_joy.[ch]           socket loop, worker, normalization, stats, failsafe, snapshot
  vendor/elrs_ref/        unmodified MIT protocol engine + HTTP POST client
  tests/                  run_tests.sh, unit tests, fake_elrs.py, integration tests
host/probe_main.c         CLI probe
mod/                      publishable Tinkerglass mod (mod.json at its root)
  src/elrs_joyd.c         daemon program
  src/ui_view.c           full-screen sticks view for goggles / --demo on host
  src/joy_config.[ch]     config text parsing (SDK-independent)
  src/joy_status.[ch]     status text formatting (SDK-independent)
  src/joy_wire.h          stream record codec
  contract.json, gen/     mod-owned constants + generated header
  test/                   host test for config/status/wire

core/vendor/elrs_ref and mod/core/vendor/elrs_ref are MIT (juricabi/ELRS-Crossfire-WiFi-Joystick-Linux).
The mod itself is AGPL-3.0-or-later (see LICENSE).
```
