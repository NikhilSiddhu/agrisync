# Local build, test and end-to-end (firmware 1.7)

Everything here runs on this Mac. Nothing opens a serial port, flashes a board or needs a secret.
All commands start from the worktree root, `firmware-1-7/`.

## 1. Install the tools (once)

```sh
brew install libcurl openssl@3 mbedtls@3        # mbedtls@3, NOT the default 4.x
python3 -m venv .venv-tools
.venv-tools/bin/pip install -r firmware/synthetic_wifi/tools/requirements.txt
```

ArduinoJson comes from the PlatformIO libdeps copy, which the host tests and the simulator both read.
If `firmware/synthetic_wifi/.pio/libdeps/esp32dev/ArduinoJson` is missing:

```sh
cd firmware/synthetic_wifi && pio pkg install
```

## 2. Host unit tests

```sh
export ROOTSTOCK_PROTOCOL_DIR=<dir holding a read-only export of Rootstock protocol/1.7>
cd firmware/synthetic_wifi
PROTOCOL_DIR=$ROOTSTOCK_PROTOCOL_DIR test/run_all.sh
../../.venv-tools/bin/python -I tools/test_tools.py        # or: .venv-tools/bin/python -I -m pytest tools
```

The vector tests fail, never skip, when the vectors are missing. Export them read-only, for example:

```sh
mkdir -p /tmp/rs && git -C <rootstock checkout> archive 6941749 protocol | tar -x -C /tmp/rs
export ROOTSTOCK_PROTOCOL_DIR=/tmp/rs/protocol/1.7
```

## 3. Box simulator against the mock server

`sim/box_sim.cpp` compiles the REAL `src/` headers (link17, queue and record (the store), reply, settings, ota, mainlogic) on this
Mac, with a simulated clock and filesystem, and drives them through libcurl against `tools/mock_server.py`.
Scenarios: `steady outage settings ota ota_bad ota_enable ota_rollback ota_bad_image ota_trust_field ota_trust_release ota_trust_settings resend crash soak`.
The `ota_*` ones prove the whole OTA path (offer, engine verdict, download, install, reboot, trial, markValid or rollback, ok:/rolled_back:/fail: reports). The `ota_trust_*` ones run with a throwaway "field" key pair as the box's trust anchor: a field-signed release installs, a TEST-signed release is refused (MAN_BADSIG, nothing installed, 1.7.0 kept), TEST-signed settings are refused and field-signed ones apply. The soak is gap G11: 120 simulated days
with outages, the store cap (0x160000, about 1.375 MiB), resends, skew 401s and settings changes, in a few seconds of wall time.

```sh
E2E_PY=$PWD/.venv-tools/bin/python firmware/synthetic_wifi/sim/run_e2e.sh mock
# a subset:  E2E_SCENARIOS="steady ota" ...
# keep the logs somewhere: E2E_SCRATCH=/tmp/e2e-run
```

Test keys are generated per run in the scratch directory and never committed. Per scenario logs land in
`scn-<name>.log` and `mock-<name>.log`, results in `state-<name>/result-<name>.json`.

Sanitizers: box_sim is built with AddressSanitizer and UBSan. LeakSanitizer is NOT supported on macOS
(leak detection is simply off), so leak checking is separate: the script also builds a UBSan only
`box_sim_leaks` and runs each scenario under `leaks --atExit`. `E2E_NO_LEAKS=1` skips that pass. On macOS ASan runs with leak detection off from the start, so there is no abort noise.

Coverage limit: the sim re-writes the glue of `src/main.cpp` (sampleOnce, commsCycle, bootBox, otaService). It
therefore covers the `src/` logic, not the main.cpp wiring; that wiring is covered by the host tests and the bench.

## 4. Vectors mode

Asks the real headers, per Rootstock vector, whether the box agrees with the server: every X-Sig is
recomputed with the box's HMAC code, reply classes, reply parsing, settings and manifest verification,
the GET path, the clock-skew re-post, signature and key/value decoding.
Prints `N vectors, A agree, D disagree, S n/a`, and exits non-zero on any disagreement.

```sh
E2E_PY=$PWD/.venv-tools/bin/python firmware/synthetic_wifi/sim/run_e2e.sh vectors /tmp/rs/protocol
```

Vectors that are only a server's job (auth storage, quarantine, halting a release) count as n/a.

## 5. Rootstock mode

Two modes.

**Self-contained (no URL, the default)**: `run_e2e.sh rootstock` starts, per scenario, a private instance of
Rootstock's REAL `create_app()` (from the rootstock-2 tree, `ROOTSTOCK_TREE` to override) under its own gunicorn,
on a free port and a scratch database `agrisync_e2e_<pid>` on the shared mongod (`E2E_MONGO`), dropped afterwards.
`sim/rs_stack.py` gives that code a settable clock (`time.time` and the `datetime` name in its modules) and the
control routes the sim needs (`/_time /_reset /_state /_fault /_settings /_release`), so simulated days run in
seconds. Its server code, auth, store, ack, settings signing, OTA offers, halts and P1 alerts are the real ones.
Test keys are generated in scratch. The two Rootstock gates that matter are real: the 09:00-16:00 IST offer window
(the clock decides) and "device ota_enabled=0 means no offer". Two stand-ins: `/_release` does what the operator's
`release.py stage` and `resolve` do, and a halted release is put back to canary after the real halt (so the box's own
refusal can be exercised again; the halts are listed in /_state `halts`; `RS_REOPEN=0` turns that off). The 24 h
post-install quiet period is set to 0 (`RS_QUIET_HOURS`) so releases can be chained.
Default scenarios: `steady outage crash ota_enable ota_rollback ota_bad_image ota_trust_field ota_trust_release ota_trust_settings`.

A control the real server cannot honour answers 501 and the scenario reports `UNSUPPORTED <scn>` (exit code 4 if
nothing failed); it is never a silent skip. Not covered on Rootstock, by scenario and control:
- `settings`: `force=1`, `replay_settings` (the server never serves an old settings seq)
- `ota_bad`: crafted manifests (`badsig_manifest`, `wrong_hw`, `replay_manifest`, `stale_manifest`); Rootstock only serves what it signed
- `resend`: `resend_from`; `soak`: `drop_ack`, `trunc`, `resend_from`; `photo_quota`
These stay mock only (and vectors mode covers the same refusals against Rootstock's vectors).

**Live stack (a URL)**: `steady outage crash` against a stack that is already up, real clock, no control
endpoints (`--no-ctl`). Use its TEST keys and a registered device:

```sh
export ROOTSTOCK_KEY_DIR=<dir with hmac.txt, settings_pub.pem, release_pub.pem for a registered test device>
export ROOTSTOCK_DEVICE=esp32-smoke-01      # default
export ROOTSTOCK_SEQ0=<server next_seq>     # first run only
E2E_PY=$PWD/.venv-tools/bin/python firmware/synthetic_wifi/sim/run_e2e.sh rootstock http://127.0.0.1:5001
```

It exits 3 when the URL is unreachable. Two things differ from the mock, on purpose:
- The sim clock starts at real wall time (`--wall-epoch`), so the CNTP time is inside the server's skew
  window and the "clock from CNTP" check is real. Simulated time then runs ahead of the real server, so later
  posts may get a clock_skew 401 and the box falls back to the reply Date, which is correct box behaviour.
- The server keeps state, so the box carries its seq forward across runs, as a real box does in NVS: the
  next seq is kept in `$E2E_SEQ_FILE` (default `$TMPDIR/agrisync-e2e-seq-<device>`) and every run starts there.
  A first run needs `ROOTSTOCK_SEQ0`, the server's next_seq for the device (the `PROV_SEQ0` of a real box).
  Delete the file to start again. No dup or ack assertion is weakened.
The live stack has no clock seam, so OTA there is offer-window bound (09:00-16:00 IST, battery, signal, fresh reading);
that is why OTA is proven in the self-contained mode.

Findings worth knowing: on a serial-flashed first OTA (other slot never validated) the rollback call is refused, so a
failed trial leaves the box on the new image (trial.h caveat, bench item for Task 19). A rolled-back release needs a
re-issued higher-seq manifest (replay floor). On Rootstock fail:sig, fail:sha and rolled_back halt the release and open a
P1 that blocks offers until `resolve`.

## 6. Firmware builds (compile only, no upload)

Field build (cellular). `PROV_SEQ0` is the server's next_seq for the box:

```sh
export PROV_SEQ0=<n> CELL_APN=jionet
cd firmware/synthetic_wifi && pio run -e esp32dev
```

Bench build over WiFi, talking to `tools/mock_server.py --host 0.0.0.0`:

```sh
export PROV_SEQ0=<n> CELL_APN=x
export WIFI_SSID='<ssid>' WIFI_PASSWORD='<password>' PI_HOST='<mac-lan-ip>:8717'
cd firmware/synthetic_wifi && pio run -e bench_wifi
```

Board B (camera):

```sh
cd firmware/esp32cam_capture && pio run -e esp32cam
```

Add `-t upload` only when a board is plugged in and you mean to flash it.
