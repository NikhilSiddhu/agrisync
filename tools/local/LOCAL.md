# Local field-box stack (Mac, 127.0.0.1 only, TEST keys only)

The server half of the box e2e: the real ingest app, MongoDB and generated TEST keys, so the firmware sim
(`firmware/synthetic_wifi/sim/run_e2e.sh rootstock`) can talk to Rootstock without a Pi.

    bash tools/local/up.sh                    # mongo (reused if on 27018), keys, devices, ingest on :5001
    bash tools/local/publish_test_release.sh  # sign a TEST release (OTA k1), stage it canary
    .venv/bin/python tools/local/smoke.py     # last line: SMOKE OK; every check PASS
    ROOTSTOCK_KEY_DIR=$PWD/.local/keys/sim-01 \
      bash <firmware>/firmware/synthetic_wifi/sim/run_e2e.sh rootstock http://127.0.0.1:5001
    bash tools/local/down.sh

What is here
- `up.sh` / `down.sh`: down stops only what up started (pid files in `.local/run`). A mongod already listening
  on 27018 is reused and never stopped. Database: `agrisync_local`, no auth.
- `keys.py`: TEST-only keys under `.local/` (git-ignored): `secrets/` for the server (`device-keys.json`,
  `settings-key.pem`, `ota-k1.pem`, `ota-k2.pem`), `keys/<device>/{hmac.txt,settings_pub.pem,release_pub.pem}`
  for the sim. `release_pub.pem` is OTA k1. Devices: `sim-01` and `esp32-smoke-01` (the mock's id). Existing
  keys are never rewritten. Device documents: `{protocol: "1.7", key_epoch: 1, status: "active", seq_base: 0,
  ota_enabled: 0}`.
- `up.sh` also sets, for this stack only, `OTA_ENABLED=1`, `FIRMWARE_DIR=.local/firmware` (releases are stored
  and served from there) and `ROOTSTOCK_SECRETS_DIR=.local/secrets` (Task 6 loads `settings-key.pem` from it).
  It provisions each device with `python -m scripts.settings --device D set ota_enabled=1 --why local` (only
  when the device has no override yet). Ingest runs as `tools.local.wsgi:app`: the real app, except that with
  `LOCAL_OTA_ANYTIME=1` (default here) the 09:00-16:00 IST offer window is always open so a smoke run at night
  still gets an offer. Every other OTA gate is real. `LOCAL_OTA_ANYTIME=0` restores the real window.
- `smoke.py`: health, a signed 1.7 batch (ack advances), the identical replay (stores nothing), a declared
  `lost` range, signed settings in a batch reply (verified with `.local/keys/settings.pub.pem`), an OTA offer
  (manifest verified with the OTA k1 public key, the image downloaded chunk by chunk and its sha256 checked),
  and a signed 1.7 photo POST (201, then the same bytes again report `already_here`). Each run uses a fresh
  throw-away device, provisioned with the real settings CLI (`ota_enabled=1`). The ota check prints `SKIP ota (no
  offer...)` if no test release is staged. The readings satisfy the real gates (battery 12.9 V, power_state 0,
  rssi -75, firmware 1.7.0, below the release's 1.7.1).
- `publish_test_release.sh [fw]`: fixed fake ESP32 image, `scripts/sign_release.py` (key `ota-k1.pem`,
  `SIGN_RELEASE_ALLOW_REPO_KEY=1` set in this script only), `scripts/publish_firmware.py --release`,
  `scripts/release.py stage <sha> canary`. Safe to repeat.
- `tests/local/test_smoke_contract.py`: the same checks in-process on mongomock (stages its own test release and pins the window gate open).
- `env.local.example`: copy to `.local/env.local` to change ports or the device list.

Not here yet (the rest of Task 26, after install): web :5000, dashboard :8080, the jobs loop, backups and
drills, the ntfy sink, Mongo auth, migrations, the Task 13 boxsim (the firmware sim is the box). `.local/public/v1`
is served on 127.0.0.1:8088 and may be empty.
