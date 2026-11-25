# Protocol 1.7: registry, signing, shared vectors

The contract between the box (firmware 1.7, project 01) and the Pi (Rootstock 2.0,
project 03). Both sides test against the same files in this directory, byte for byte.
Design: `03-rootstock-2/design.md` sections 7 and 8, 17.2.

| File | What it is |
|---|---|
| `fields.json` | Every reading field: type, unit, range, nullable, owner, enum; also the `/batch` body shapes. QC ranges come from here. It is a superset of design 7.3: it covers every field firmware 1.7 sends (`set_seq`, `q_unacked`, `ota_state`, `rain_wet`, `sky_temp_c`, `ir_amb_c`, ...), and leaves out `buffered_count`, which 1.7 does not send. |
| `settings.json` | Settings keys in wire order, with clamps and defaults. |
| `manifest.json` | OTA manifest keys in wire order, and `hw`. |
| `keys/*.pub.pem` | TEST public keys: `settings`, OTA `k1`, OTA `k2`. |
| `keys/TEST-ONLY/` | TEST private keys and device secrets (see below). |
| `vectors/*.json` | One test case each. |

Code: `src/box/registry.py` loads the JSON; `src/box/kv.py` encodes, decodes, signs and verifies.

## Signed bodies

`k=v;k=v`, keys in the fixed order of `settings.json` / `manifest.json`, no trailing `;`,
values printable ASCII without `;` or `=`. Signature: ECDSA P-256 over SHA-256 of the UTF-8
bytes, encoded as raw `r||s`: r and s each 32 bytes big-endian, left-zero-padded, written as
128 lower-case hex characters. DER and upper-case hex are not accepted: a verifier returns false for
anything that is not exactly 128 lower-case hex characters (never an exception). The box verifies the bytes it received
and never re-serialises.

Request auth: `X-Sig: <send_ts>.<hex HMAC-SHA256(device_key, "<send_ts>." + raw body)>`,
device key = 32 bytes. The +/-900 s window applies only when the newest reading (highest
`seq`, wherever it sits in the array) has `tq` = `synced`; exactly 900 s is inside it. When the
box has no clock (`tq` = `none`) it sends `ts=0` and no window applies. On a 401 `clock_skew`
the reply carries a `Date` header; the box then drops to `tq=none` and retries with `ts=0`
(`clock-skew-401-then-ts0-accepted`). Every 1.7 response carries `Date`.

A **GET has no body**, so the signed material is the path with its query exactly as sent
(`/api/v1/firmware/chunk?v=1.7.1&off=5&len=9&device=TEST-BOX-1`): `X-Sig: <ts>.<hex HMAC(key, "<ts>." + path_and_query)>`.
The vector builder's `req` helper does this for `method: "GET"` (empty body, no Content-Type).
A 1.7 GET appends `&device=<id>` as the **last** query parameter, inside the signed path+query. The Pi verifies
the raw path+query exactly as received (no re-encoding, no reordering), checks only that device's 32-byte key,
and the +/-900 s window **always** applies, `ts=0` included (the box sends a GET only with a known clock).
A GET without `device=` is the legacy 1.6 global-secret path (agreed with 01, 25 Nov). Vectors:
`ota-chunk-wrong-device-key-401`, `ota-chunk-ts0-401`, `ota-chunk-unknown-device-401` (Task 3).

### The `/batch` body

Two shapes, both `POST /api/v1/sensors/readings/batch`:

- **Array** (no lost declaration): a plain JSON array of 1..32 readings. An empty array answers 401
  (no device to name, so no key to check). Over 32 answers 413.
- **Object** (a lost declaration): `{"device_id": "<id>", "readings": [...], "lost": [[a,b], ...]}`.
  The top-level `device_id` is required and selects the key (also for a lost-only body, which has
  `readings: []`). Every reading's `device_id` must equal it, else 400. An object body with no `lost`
  or with `lost: []` is 400. `lost` has at most 8 ranges of integers with `1 <= a <= b`; anything else is 400.

Lost ranges are seqs the box says it will never send. The server stores the readings first, then
applies `lost`:

- `b` above the high-water seq after this body's readings: 400 `lost_above_high_water`, nothing in the
  body is stored.
- Parts at or below `ack_through` are ignored.
- Lost seqs count as received for `ack_through`, `missing` and `resend_from`.
- A lost range never hides a stored reading, and a reading that later arrives for a lost seq is stored.
- Without a declaration a gap stays in `missing` and `ack_through` stops below it.
- The reply has the same shape as a normal batch reply:
  `status, stored, duplicate, quarantined, ack_through, missing (up to 8 ranges), resend_from,
  settings{body,sig,seq}, ota{body,sig,key}`.

## Vector format

```
id, kind (http | kv | sign | settings_sign), description, task (3..9 or null), spec
```

**http** adds `now` (frozen epoch; the default 1795586400 is 2026-11-25 11:30 IST, inside the
OTA window), `device`, `signed_with` (`TEST-BOX-1@2` = device@epoch, or `legacy`),
`sig_check` (`valid` | `mismatch` | `absent` | `malformed`: does the header match
`signed_with`'s key over the body and send time as sent), `state`, `setup`, `request`, `expect`.

- `state`: `env` (environment variables), `collections` (documents inserted before the run),
  `releases` (OTA release documents). `{"$ts": epoch}` anywhere in a seeded document becomes a UTC datetime.
- `setup`: requests replayed first, same shape as `request`. A setup step may carry its own `expect`
  (same shape as the main one: `status`, `json`, `headers`, `db`); the harness checks it. Without one a step
  only has to answer below 500. `clock-skew-401-then-ts0-accepted` uses it to assert the 401 `clock_skew` and its `Date` header.
- `request`: `method`, `path` (with query), `headers`, `body` (the exact string; sign and send it as is; a GET has `""` and signs the path).
- `expect`: `status`; `json` (contained in the reply, see below); `json_absent` (keys that must not be
  there); `json_len` (list lengths); `text` (the exact response text); `headers` (must be present, `Date` on every 1.7 vector);
  `db` (`{collection: {count, has: [doc subset]}}`); `releases` (OTA release documents that must exist afterwards).

Matching: a dict is contained when every expected key matches (extra keys are fine); a list is
contained when every expected element matches some actual element; scalars compare by equality.
`{"$verifies_body_with": "<pub>.pem"}` as the value of `sig` checks that the sibling `body`
verifies under that public key (server signatures are random, so they are verified, never compared).
`{"$ts": epoch}` matches a datetime. In `db.has`, `"$flags": [...]` checks the union of `qc.flags`
and `quality_flags`.

**settings_sign**: `{values, seq, last_seq, expect: "signed" | "refused", expect_body?}`. The Pi's settings signer
is given the full settings `values`, the new `seq` and the last signed `seq`; it returns `{body, sig}` (`expect_body` is the
exact body, `sig` verifies under `settings.pub.pem`) or raises `ValueError` and signs nothing. The tests call
`src.box.settings.sign_settings(values, seq=, last_seq=)`, a name chosen here for Task 6 to adopt or change.
It always signs the full key set and refuses when `s1`, `s2` or `s3` is above 14000 mV, when the shed steps do not descend
by at least 200 mV (`s1 - s2 >= 200`, `s2 - s3 >= 200`; the box checks the merged set and clamps otherwise, so it would
report CLAMPED), or when `seq` is not exactly `last_seq + 1`.

**kv**: `{op: "encode", order, values, expect | expect_error}` or `{op: "decode", body, expect | expect_error}`.

**sign**: `{pub, body, sig_hex, expect}`: a verifier fed `sig_hex` must answer `expect`. `sig_hex` is 128 hex `r||s`, except in the negative vectors `sign-der-encoding-rejected` (a valid signature re-encoded as DER) and `sign-wrong-length-rejected`, which must answer `false`.

### The `task` number

A vector the current server cannot satisfy has `task: N`, the first task after which it passes. The
harness (`tests/box/test_vectors.py`) marks it `xfail(strict=True, reason="Task N")`, so it is a failure
the moment it starts passing: the task that makes it pass adds N to `DONE_TASKS` (top of
`tools/make_vectors.py`), regenerates, and its vectors are ordinary tests from then on. Groups set the
default: auth 3, ingest 4, ack 5, settings 6, ota 7, crash 8, photo 9. A vector can override its group
(`task=` in the builder, or `PASSES_AFTER`): `photo-bad-signature`, `photo-not-jpeg` and `photo-bad-base64`
pass once Task 3 authenticates; so do the body-shape 400s the legacy handler already answers
(`batch-oversized-33`, `lost-malformed-range-400`, `lost-nine-ranges-400`, `lost-zero-seq-400`, `lost-non-integer-400`,
`object-body-without-lost-400`, `object-body-empty-lost-400`, `lost-object-device-mismatch-400`: Task 3 makes the device
come from the object body). `lost-above-high-water-400` needs the stored high-water, so it is Task 4; vectors that assert
`ack_through` or `missing` are Task 5. The kv, sign and legacy groups pass already.

The harness does not yet load `state.releases` or check `expect.releases`; the 27 OTA vectors that do
fail loudly until Task 7 adds that to `tests/box/conftest.py`.

## Regenerating

```
.venv/bin/python tools/make_vectors.py
```

Keys are made only when missing; a signature is made once per exact body and kept in
`keys/TEST-ONLY/signatures.json`; the vectors are plain functions of those. Running it twice
changes nothing (a test enforces it). To rotate everything, delete `keys/` and run it again.

## TEST-ONLY policy

Every key under `protocol/` is a TEST key made by `tools/make_vectors.py`. Public keys are in
`keys/`. Private keys and device HMAC keys are in `keys/TEST-ONLY/`, whose README says
"TEST ONLY — never provisioned to a real box". Real keys are made by provisioning, kept outside the
repository, and never copied here. `.gitignore` re-includes the named files only (`settings.pub.pem`,
`ota-k1.pub.pem`, `ota-k2.pub.pem`, and in `TEST-ONLY/`: `README`, `settings-key.pem`, `ota-k1.pem`,
`ota-k2.pem`, `device-keys.json`, `extra-keys.json`, `legacy-secret.txt`, `signatures.json`), so a stray key
there stays ignored. `.gitleaks.toml` allowlists those same TEST-ONLY names and the flat `vectors/*.json`
(HMAC outputs and digests over TEST bodies, never a key).
A test fails if a PEM private-key header appears anywhere under `protocol/` outside `keys/TEST-ONLY/`.

`ROOTSTOCK_SECRETS_DIR` for the tests points at `keys/TEST-ONLY/`: `device-keys.json`
(`{device_id: {epoch, key_hex}}`) and `settings-key.pem` are laid out as the server will read them.
`extra-keys.json` holds the keys of `TEST-BOX-1@1` (old epoch) and `TEST-BOX-9@1` (unknown device),
which the server must not know. `legacy-secret.txt` is the 1.x shared secret.

## Open points the vectors take a side on

Each of these is a choice the design leaves open or that 01 and 03 settled by message. The task that
implements it may disagree: change the vector, regenerate, and tell 01.

1. **Signature encoding**: raw `r||s`, 128 lower-case hex (coordinator ruling, matches the firmware 1.7 plan).
   DER and upper case are negative vectors.
2. **`missing`**: the 8 lowest gaps are listed (design: "up to 8 gap ranges").
3. **Settings `seq`**: starts at 1; the daily refresh (25 h) re-signs with the next `seq`. Settings are
   offered again whenever the box's `set_seq` is below the current settings `seq` (stored as
   `devices.settings_seq`); `set_seq` 0 means none applied. `devices.settings_applied_seq` is what the box last reported.
4. **`resend_from`** lives in `devices.resend_from` and is cleared when the gap closes, whether by stored or lost seqs.
5. **Storage names the vectors assert**: `readings.seq`, `readings.boot`, `readings.extra`,
   `readings.rain_tips_delta`, `readings.ts_source` (`device_uptime`), `quarantine.device_id`,
   `crashes.{device_id,boot,firmware,core,idf,reset,crash,symbolized}`, `photos.{device_id,name,sha256}`,
   `devices.replays`, `devices.lost_count` (seqs declared lost, minus any later stored), and the `lost`
   collection (`device_id, from, through, boot, received_at`). The quarantine reason field (`why` in the
   design) and where flags live (`qc.flags` or `quality_flags`) are deliberately not asserted.
6. **Out-of-range values are quarantined** (design 7.3 "impossible values"), which differs from 1.x
   flag-and-store. Humidity 99.4 is censored (stored); 340 is quarantined. The RH ceiling is 105
   (`sht_rh_pct`, `humidity_pct`): 105.0 is stored (and flagged censored), 105.1 is quarantined.
7. **Non-JSON and empty-array bodies answer 401**: there is no device to name, so no key to check.
   This is the array form only; an object body always names its device.
8. **Enums**: `tq` is `synced|holdover|none|stepped` and `ts_src` is `none|cntp|nitz|date`. An unknown value
   flags the reading (`tq:enum`, `ts_src:enum`, `reset:enum`) and it is stored, never quarantined.
9. **Photos**: `POST /api/v1/photos?device=<id>&name=&enc=b64&aec=&agc=&mean=&tries=&psram=`, `X-Sig` over the
   raw body. `device` selects the key; the other query values are diagnostics. Replies: 201 `stored`,
   200 `already_here`, 400 (not base64, not a JPEG: quarantined), 401, 413 over 1 MB, 507 over quota. Dedupe is
   by sha256 only: the same name with other bytes is stored (`photo-same-name-different-bytes`).
10. **Error strings** the vectors assert: `unauthorized`, `clock_skew`, `lost_above_high_water`. Other 400s
    assert the status only.
11. **"Newest" means highest `seq`**, wherever it sits in the array, for the `tq` window rule.
12. **The Pi never gates on `ota_state` or `q_unacked`** (alerts only, both optional: the box may omit them,
    `ota_state` null | `ok:<ver>` | `fail:<stage>:<ver>` | `rolled_back:<ver>`); the box's own gate stays authoritative.
    **The offer gate** (all must hold): IST 09:00-16:00 window, `battery_v >= 12.4`, `power_state` 0,
    `rssi >= OTA_MIN_RSSI_DBM` (default -93), the Pi's current signed settings for the device carry `ota_enabled=1`,
    no install in the last 24 h, no open P1, global `OTA_ENABLED=1`, and the release stage is canary or field.
    `set_seq` is **not** a gate: a box that has not applied the latest settings is still offered (the offer vectors
    seed `devices.settings_seq` 5 and `settings_applied_seq` 0). Device field names: `devices.settings_seq` is the Pi's
    current seq, `devices.settings_applied_seq` is the box's reported `set_seq`.
    **Halts**: a reported `fail:sig`, `fail:sha` or `rolled_back` halts the release at once and makes no offer
    (`fail:begin|chunk|fetch|write|end` are alerts only: the offer stands). Independently, the release halts when the
    box is back on the previous firmware with a non-power-on reset, or still on the old firmware after 3 offer windows
    (`ota-halts-when-firmware-unchanged-after-3-windows` seeds three `ota_attempts` docs
    `{device_id, release, offered_at, progress, result, verdict}` (`offered_at` a datetime): that seed shape is Rootstock's reading of design section 10).
    **Probation** (72 h after the install): `panic`, `watchdog`, `other` or an unknown reset trips it; `brownout` only when it
    repeats (2 or more in 72 h) while `battery_v` stays at or above 12.0 V; `ota` and `software` never trip it.
    A seq rate under 90 %, worse `sens`, heap under 80 % and a battery slope also trip it (Task 7's own tests).
    `ota.key` stays: the box tries `k1` and `k2`.
13. **Release storage** (filesystem or `releases` collection) is kept neutral through `state.releases`.
    The chunk GET (`/api/v1/firmware/chunk?v=&off=&len=`) returns base64 of `image[off:off+len]`, signed per above.
14. **Every 1.7 batch goes to `/api/v1/sensors/readings/batch`**, including a single reading (design 7.3).
15. Not covered: the 1 MB photo limit (a vector would be 1.4 MB of base64), the photo quota, `Date`
    accuracy, and season stamping (Task 4's own tests).
16. **Photos store the exposure fields**: `photo-good` asserts `aec`, `agc`, `mean` and `psram` on the photo doc
    (plan Task 9's doc shape). `tries` is a diagnostic and is not asserted. There are no `t` / `tq` query fields.
17. **Settings bounds**: `s1`, `s2`, `s3` have a ceiling of 14000 mV, the steps descend by at least 200 mV, and a new
    seq is exactly the last one + 1 (`settings-refuse-s1-above-14000`, `settings-refuse-not-descending`, and the
    other `settings_sign` vectors; Task 6).

## Settled with 01

- **Reset strings** (01, 25 Nov): `poweron | brownout | panic | watchdog | software | deepsleep | external | other | ota`.
  Power-on is exactly `poweron`. An unknown value is flagged `reset:enum` and stored (`enum-unknown-reset-flagged-stored`).
- **Accepted names**: `devices.lost_count`, the `lost` collection, the `tq:enum` / `ts_src:enum` / `reset:enum` flags,
  and trimmed `lost` storage.
