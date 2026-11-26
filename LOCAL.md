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

`sim/box_sim.cpp` compiles the REAL `src/` headers (link17, store, reply, settings, ota, mainlogic) on this
Mac, with a simulated clock and filesystem, and drives them through libcurl against `tools/mock_server.py`.
Scenarios: `steady outage settings ota ota_bad resend crash soak`. The soak is gap G11: 120 simulated days
with outages, the 1.5 MB store cap, resends, skew 401s and settings changes, in a few seconds of wall time.

```sh
E2E_PY=$PWD/.venv-tools/bin/python firmware/synthetic_wifi/sim/run_e2e.sh mock
# a subset:  E2E_SCENARIOS="steady ota" ...
# keep the logs somewhere: E2E_SCRATCH=/tmp/e2e-run
```

Test keys are generated per run in the scratch directory and never committed. Per scenario logs land in
`scn-<name>.log` and `mock-<name>.log`, results in `state-<name>/result-<name>.json`.

Sanitizers: box_sim is built with AddressSanitizer and UBSan. LeakSanitizer is NOT supported on macOS
(ASan aborts if leak detection is on), so leak checking is separate: the script also builds a UBSan only
`box_sim_leaks` and runs each scenario under `leaks --atExit`. `E2E_NO_LEAKS=1` skips that pass.

## 4. Vectors mode

Asks the real headers, per Rootstock vector, whether the box agrees with the server: every X-Sig is
recomputed with the box's HMAC code, reply classes, reply parsing, settings and manifest verification,
the GET path, the clock-skew re-post, signature and key/value decoding.
Prints `N vectors, A agree, D disagree, S n/a`, and exits non-zero on any disagreement.

```sh
E2E_PY=$PWD/.venv-tools/bin/python firmware/synthetic_wifi/sim/run_e2e.sh vectors /tmp/rs/protocol
```

Vectors that are only a server's job (auth storage, quarantine, halting a release) count as n/a.

## 5. Rootstock mode (PENDING)

Rootstock's stack does not exist yet, so this exits 3 when the URL is unreachable. When it is up:

```sh
firmware/synthetic_wifi/sim/run_e2e.sh rootstock https://<rootstock-base-url>
```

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
