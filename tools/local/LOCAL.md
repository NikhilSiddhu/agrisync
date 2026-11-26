# Local field-box stack (Mac, 127.0.0.1 only, TEST keys only)

The server half of the box e2e: the real ingest app, MongoDB and generated TEST keys, so the firmware sim
(`firmware/synthetic_wifi/sim/run_e2e.sh rootstock`) can talk to Rootstock without a Pi.

    bash tools/local/up.sh                    # mongo (reused if on 27018), keys, devices, ingest on :5001
    .venv/bin/python tools/local/smoke.py     # last line: SMOKE OK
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
- `smoke.py`: health, a signed 1.7 batch (ack advances), the identical replay (stores nothing), a declared
  `lost` range. Each run uses a fresh throw-away device. Settings signature, OTA offer plus chunks, and a photo
  run only when `src.box.settings`, `src.box.ota`, `src.box.photos` exist; otherwise `SKIP <check> (lands with
  Task N)`. The settings check expects the reply's `settings{body,sig,seq}` to verify with
  `.local/keys/settings.pub.pem`: how the server finds the settings key (`.local/secrets/settings-key.pem`) is
  Task 6's call, so wire that in when it lands.
- `publish_test_release.sh [device]`: signs a TEST release with OTA k1 and stages it canary. Exits 3 until
  Task 7's `scripts/sign_release.py` and `scripts/release.py` exist; the flags it passes are a guess to adjust.
- `tests/local/test_smoke_contract.py`: the same checks in-process on mongomock.
- `env.local.example`: copy to `.local/env.local` to change ports or the device list.

Not here yet (the rest of Task 26, after install): web :5000, dashboard :8080, the jobs loop, backups and
drills, the ntfy sink, Mongo auth, migrations, the Task 13 boxsim (the firmware sim is the box). `.local/public/v1`
is served on 127.0.0.1:8088 and may be empty.
