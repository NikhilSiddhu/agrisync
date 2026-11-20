# Protocol 1.7: registry, signing, shared vectors

The contract between the box (firmware 1.7, project 01) and the Pi (Rootstock 2.0,
project 03). Both sides test against the same files in this directory, byte for byte.
Design: `03-rootstock-2/design.md` sections 7 and 8, 17.2.

| File | What it is |
|---|---|
| `fields.json` | Every reading field: type, unit, range, nullable, owner, enum. QC ranges come from here. |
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
128 lower-case hex characters. DER is not accepted: a verifier returns false for anything that
is not exactly 128 hex characters (never an exception). The box verifies the bytes it received
and never re-serialises.

Request auth: `X-Sig: <send_ts>.<hex HMAC-SHA256(device_key, "<send_ts>." + raw body)>`,
device key = 32 bytes. The +/-900 s window applies only when the newest reading (highest
`seq`, wherever it sits in the array) has `tq` = `synced`.

## Vector format

```
id, kind (http | kv | sign), description, task (3..9 or null), spec
```

**http** adds `now` (frozen epoch; the default 1795586400 is 2026-11-25 11:30 IST, inside the
OTA window), `device`, `signed_with` (`TEST-BOX-1@2` = device@epoch, or `legacy`),
`sig_check` (`valid` | `mismatch` | `absent` | `malformed`: does the header match
`signed_with`'s key over the body and send time as sent), `state`, `setup`, `request`, `expect`.

- `state`: `env` (environment variables), `collections` (documents inserted before the run),
  `releases` (OTA release documents). `{"$ts": epoch}` anywhere in a seeded document becomes a UTC datetime.
- `setup`: requests replayed first, same shape as `request`.
- `request`: `method`, `path` (with query), `headers`, `body` (the exact string; sign and send it as is).
- `expect`: `status`; `json` (contained in the reply, see below); `json_absent` (keys that must not be
  there); `json_len` (list lengths); `headers` (must be present, `Date` on every 1.7 vector);
  `db` (`{collection: {count, has: [doc subset]}}`); `releases` (OTA release documents that must exist afterwards).

Matching: a dict is contained when every expected key matches (extra keys are fine); a list is
contained when every expected element matches some actual element; scalars compare by equality.
`{"$verifies_body_with": "<pub>.pem"}` as the value of `sig` checks that the sibling `body`
verifies under that public key (server signatures are random, so they are verified, never compared).
`{"$ts": epoch}` matches a datetime. In `db.has`, `"$flags": [...]` checks the union of `qc.flags`
and `quality_flags`.

**kv**: `{op: "encode", order, values, expect | expect_error}` or `{op: "decode", body, expect | expect_error}`.

**sign**: `{pub, body, sig_hex, expect}`: a verifier fed `sig_hex` must answer `expect`. `sig_hex` is 128 hex `r||s`, except in the negative vectors `sign-der-encoding-rejected` (a valid signature re-encoded as DER) and `sign-wrong-length-rejected`, which must answer `false`.

### The `task` number

A vector the current server cannot satisfy has `task: N`. The harness (`tests/box/test_vectors.py`)
marks it `xfail(strict=True, reason="Task N")`, so it is a failure the moment it starts passing:
the task that makes it pass changes its group in `TASKS` (top of `tools/make_vectors.py`) to `None`,
regenerates, and the vector is an ordinary test from then on. Groups: auth 3, ingest 4, ack 5,
settings 6, ota 7, crash 8, photo 9. The kv, sign and legacy groups pass already.

The harness does not yet load `state.releases` or check `expect.releases`; those 17 OTA vectors fail
loudly until Task 7 adds that to `tests/box/conftest.py`.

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
repository, and never copied here. `.gitignore` re-includes `protocol/1.7/keys/`, and `.gitleaks.toml`
allowlists that directory and `vectors/` (the vectors contain HMAC values over the TEST device keys).
A test fails if a PEM private-key header appears anywhere under `protocol/` outside `keys/TEST-ONLY/`.

`ROOTSTOCK_SECRETS_DIR` for the tests points at `keys/TEST-ONLY/`: `device-keys.json`
(`{device_id: {epoch, key_hex}}`) and `settings-key.pem` are laid out as the server will read them.
`extra-keys.json` holds the keys of `TEST-BOX-1@1` (old epoch) and `TEST-BOX-9@1` (unknown device),
which the server must not know. `legacy-secret.txt` is the 1.x shared secret.

## Open points the vectors take a side on

Each of these is a choice the design leaves open. The task that implements it may disagree:
change the vector, regenerate, and tell 01.

1. **Signature encoding** is settled: raw `r||s`, 128 hex (coordinator ruling, matches the firmware 1.7 plan).
   DER is a negative vector.
2. **`missing`**: the 8 lowest gaps are listed (design: "up to 8 gap ranges").
3. **Settings `seq`**: starts at 1; the daily refresh re-signs with the next `seq`.
4. **`resend_from`** lives in `devices.resend_from` and is cleared when the gap closes.
5. **Storage names the vectors assert**: `readings.seq`, `readings.boot`, `readings.extra`,
   `readings.rain_tips_delta`, `readings.ts_source` (`device_uptime`), `quarantine.device_id`,
   `crashes.{device_id,boot,firmware,core,idf,reset,crash,symbolized}`, `photos.{device_id,name,sha256}`,
   `devices.replays`. The quarantine reason field (`why` in the design) and where flags live
   (`qc.flags` or `quality_flags`) are deliberately not asserted.
6. **Out-of-range values are quarantined** (design 7.3 "impossible values"), which differs from 1.x
   flag-and-store. Humidity 99.4 is censored (stored); 340 is quarantined.
7. **Non-JSON and empty-array bodies answer 401**: there is no device to name, so no key to check.
8. **Photos name the device with `device=` in the query.** The design says only "`X-Sig` over the body".
   If the server instead tries every key, `photo-bad-signature` still holds.
9. **The box's applied settings `seq`** is seeded as `devices.settings_applied_seq`; how the box reports
   it is 01's to say.
10. **Release storage** (filesystem or `releases` collection) is kept neutral through `state.releases`.
11. **OTA vectors send `rssi`**; 1.6 sent `csq`.
12. **Every 1.7 batch goes to `/api/v1/sensors/readings/batch`**, including a single reading (design 7.3).
13. Not covered: the 1 MB photo limit (a vector would be 1.4 MB of base64), `Date` accuracy, and
    season stamping (Task 4's own tests).
