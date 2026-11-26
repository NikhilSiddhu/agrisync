# PI_INSTALL: putting the 1.7 field box on the Pi

A step sheet for **you**, run by hand on the Pi. No session SSHes or deploys for you. Each step gives the command, what you should see, and what to do if you do not. If a step fails, stop there and do not run the next one.

Throughout, `D` is the box's device id and `SHA` is the commit the coordinator gave you. Typing them each time is error-prone, so set them once per SSH session:

```bash
export D=<device id>
export SHA=<40-character commit from the coordinator>
```

Every command that starts `cd ~/agrisync` assumes that folder holds `.env`. If yours is elsewhere (the unit file says `/home/pi/AgriSync`), find it and use that instead:

```bash
systemctl cat agrisync-api | grep -E '^(User|WorkingDirectory)'
```

## Not built yet (read this first)

These pieces are in the plan but are not in the code at commit a3a0554. Each step below says what to do in the meantime.

| Piece | Status | Safe interim |
|---|---|---|
| Ingest service split on 127.0.0.1:5001, `rootstock` user, sandboxed units, `deploy/phase1.sh` (Task 11) | Not built yet | Keep the existing `deploy/agrisync-api.service` (gunicorn on port 5000, one worker). The box talks to it through whatever proxy or tunnel serves the API today. |
| Mongo auth, digest-pinned container, `deploy/mongo/run.sh`, secrets bundle (Task 21) | Not built yet | Keep the existing Mongo container. Check it is bound to 127.0.0.1 (step 4). No Mongo users yet. |
| `provision_device.py` and `LEGACY_V1` switch (Task 12) | Not built yet | Make the Pi's `device-keys.json` by hand (step 5). Legacy secret is refused for a device whose doc says `protocol: "1.7"`; that already works. |
| Gate A bench checklist `verification/2.0/GATE-A.md` (Task 14) | Not built yet | Steps 8 and 9 here are the minimum. Run Gate A when it exists, before the box goes on the pole. |
| Signed-tag deploys, `deploy/update2.sh` (Task 22) | Not built yet | Pin by commit SHA by hand (step 2). Do **not** run `deploy/update.sh` for this install (see step 2). |
| `scripts/settings.py`, signed settings in the batch reply, `OTA_ENABLED` for 1.7 (Task 6) | Lands with Task 6 | Steps 7, 9 (settings check) and 10 need it. Do not go further than step 6 if it is not in your commit. |
| `scripts/release.py`, `scripts/sign_release.py`, per-device OTA serving (Task 7) | Lands with Task 7 | Step 10 needs it. Without it, no OTA exists for 1.7 and the box cannot be updated in the field. |
| Content-addressed photo store, quota, 1.7 photo key check (Task 9) | Lands with Task 9 | The existing `POST /api/v1/photos` stores to `PHOTO_DIR`. Step 9 checks only that a file appears. |
| Crash records (Task 8), alert router (Task 10), local Mac stack (Task 26) | Not built yet | Not needed to install. |

Check what your commit has before you start:

```bash
cd ~/agrisync
git cat-file -t $SHA        # prints: commit
git ls-tree -r --name-only $SHA | grep -E '^scripts/(settings|release|sign_release)\.py$|^src/box/(settings|ota|photos)\.py$'
```

What you should see: `commit`, then one line for each Task 6, 7 and 9 file your commit contains. Missing lines mean that task is not in your commit; skip the steps that need it and tell the coordinator.

---

## 1. Before you start

**Bring:**
- The Pi, on Ethernet, powered, with you able to SSH in.
- The box on the bench with USB power (the same one you will flash or have flashed; keep it off the pole).
- This repo at the commit `SHA` (the coordinator gives you the 40-character commit).
- A Mac with the repo, for making keys (step 5).

**1a. Take a database backup.** This uses the script the Pi already has.

```bash
cd ~/agrisync
bash scripts/backup_mongo.sh
ls -lh ~/agrisync-backups | tail -3
```

What you should see: a line `... wrote /home/.../agrisync-backups/agrisync-YYYYMMDD-HHMM.archive.gz (NNM)` and the new file, not zero bytes. If it says `No such container: mongo`, find the real name with `docker ps` and tell the coordinator before going on.

**1b. Prove the backup restores.** This restores into a scratch database, not the real one.

```bash
LATEST=$(ls -t ~/agrisync-backups/agrisync-*.archive.gz | head -1)
docker exec -i mongo mongorestore --archive --gzip \
  --nsFrom='agrisync.*' --nsTo='restorecheck.*' < "$LATEST" 2>&1 | tail -3
docker exec mongo mongosh --quiet --eval '
  print("live readings:    " + db.getSiblingDB("agrisync").readings.countDocuments({}));
  print("restored readings:" + db.getSiblingDB("restorecheck").readings.countDocuments({}));'
```

What you should see: the two counts match, or the restored one is smaller by only the readings that arrived in the last few minutes. If the restored count is 0 or far lower, the backup is bad: do not continue, tell the coordinator. When satisfied, remove the scratch database:

```bash
docker exec mongo mongosh --quiet --eval 'db.getSiblingDB("restorecheck").dropDatabase()'
```

**1c. Back up the current code and settings.** The archive contains `.env` (secrets), so keep it on the Pi and not readable by others.

```bash
cd ~
BEFORE=$(git -C ~/agrisync rev-parse HEAD); echo "$BEFORE"
tar --exclude=.venv -czf ~/agrisync-code-$(date +%Y%m%d-%H%M).tar.gz -C ~ agrisync
chmod 600 ~/agrisync-code-*.tar.gz
ls -lh ~/agrisync-code-*.tar.gz
```

What you should see: a 40-character commit (write it down; it is your rollback commit) and a tarball with a size. If `tar` reports "file changed as we read it", rerun it.

---

## 2. Get the code onto the Pi

`deploy/update.sh` only fast-forwards to the tip of `origin/main` and rolls back on its own; it cannot pin a commit, so it is **not** used here. Do it by hand, and never run `update.sh` afterwards without asking.

```bash
cd ~/agrisync
git status --short | grep -v '^??'     # must print nothing
git fetch origin
git checkout --detach $SHA
git log -1 --format='%H %s'
```

What you should see: no output from the status line, then the `SHA` and its subject line. If `git status` lists modified tracked files, someone changed code by hand on the Pi: stop and ask. If the checkout says `reference is not a tree`, the commit is not on GitHub yet: ask the coordinator to push it or to send you a `git bundle`, then `git fetch <bundle-file>` and retry. `.env`, `data/` and the backups are untracked and are not touched by the checkout.

---

## 3. Python environment with hashed requirements

Stop the app first so nothing runs on a half-built environment. The box keeps its readings queued while the API is down and sends them when it returns.

```bash
cd ~/agrisync
sudo systemctl stop agrisync-api agrisync-dashboard
mv .venv .venv-old
python3 -m venv .venv
.venv/bin/pip install --require-hashes -r requirements.lock
```

What you should see: pip downloads and ends with `Successfully installed ...`. `--require-hashes` makes pip refuse any package whose hash is not in `requirements.lock`; if it says `THESE PACKAGES DO NOT MATCH THE HASHES`, do not work around it. The lock is built for Python 3.11 and newer, so check `python3 --version` first if it complains about the version.

Check the app loads:

```bash
.venv/bin/python -c "from main.app import create_app; create_app(); print('api loads')"
.venv/bin/pip list 2>/dev/null | grep -iE '^(gunicorn|cryptography|pymongo) '
```

What you should see: `api loads` and three package lines. If the load check fails, go to step 11 (rollback).

---

## 4. Mongo: version, binding, indexes

**4a. Version and where it listens.**

```bash
docker exec mongo mongod --version | head -1
docker port mongo
ss -ltn | grep 27017
```

What you should see: a version line (the plan wants 8.0.x; older still works for this install, tell the coordinator the number) and `27017/tcp -> 127.0.0.1:27017` with `127.0.0.1:27017` in `ss`. If either shows `0.0.0.0` or `[::]`, Mongo is open to the network and has no password. Do not recreate the container yourself, because the data lives in its volume. Close the port with the firewall (`sudo ufw status` to look, and `sudo ufw deny 27017/tcp`) and ask the coordinator to fix the bind. The proper fix is `deploy/mongo/run.sh` (Task 21, not built yet).

**Interim auth note (Not built yet: Task 21).** There are no Mongo users yet. That is why Mongo must only listen on 127.0.0.1 and the Pi's firewall must not expose 27017. Add auth when Task 21 lands.

**4b. Create the 1.7 indexes once.** The app also does this at every start, but run it now so a failure is visible here and not buried in a log.

```bash
cd ~/agrisync
.venv/bin/python - <<'PY'
from pymongo import MongoClient
from src.config import Config
from src.db import ensure_box_indexes
db = MongoClient(Config.MONGO_URI, serverSelectionTimeoutMS=3000).get_default_database()
ensure_box_indexes(db)
for c in ("readings", "quarantine", "lost", "box_alerts"):
    print(c, sorted(db[c].index_information()))
PY
```

What you should see: four lines, each listing index names. `readings` has `device_id_1_seq_1`, `quarantine` has `device_id_1_seq_1`, `lost` has `device_id_1_from_1_through_1`, `box_alerts` has `device_id_1_kind_1_day_1_seq_1`. If it raises `ServerSelectionTimeoutError`, Mongo is not up (`docker ps`) or `MONGO_URI` in `.env` is wrong. If it raises `DuplicateKeyError` or `IndexOptionsConflict`, the database already holds conflicting data: stop and send the message to the coordinator unedited. Re-running is safe.

---

## 5. Secrets directory and keys

The Pi reads per-device keys from `device-keys.json` in `ROOTSTOCK_SECRETS_DIR` (or in systemd's `$CREDENTIALS_DIRECTORY` when the units use `LoadCredential`; the current unit does not, so use the env var). **Keys are made on your Mac and copied once.** Never paste one into chat, git, a web form or an email.

**5a. Create the folder on the Pi.** Use the same user the service runs as (the unit's `User=`, `pi` by default).

```bash
install -d -m 0700 -o "$(id -un)" ~/agrisync-secrets
ls -ld ~/agrisync-secrets
```

What you should see: `drwx------` and your user. Then add this line to `.env` with `nano ~/agrisync/.env` (do it yourself; nothing reads or prints `.env` for you):

```
ROOTSTOCK_SECRETS_DIR=/home/<user>/agrisync-secrets
```

Use the full path, since a service does not expand `~`.

**5b. The device key file.** Format (the file is JSON, one entry per device, `epoch` is a whole number, `key_hex` is 64 hex characters = 32 bytes):

```
{"<device id>": {"epoch": 1, "key_hex": "<64 hex characters>"}}
```

- The `epoch` here must equal `key_epoch` in the device document (step 6); if they differ, the key is treated as absent and the box gets 401.
- The key is the one flashed into the box's NVS. Whoever flashes the box owns it; it must be the **same** 32 bytes.
- **Not built yet (Task 12):** `scripts/provision_device.py` will generate the key on the Mac and write this fragment. Until then, the coordinator and firmware agree how the key is produced; the Pi only needs the finished file.

Copy it **from the Mac** (run this on the Mac, not the Pi):

```bash
scp ~/.agrisync/provision/device-keys.json <user>@<pi>:agrisync-secrets/device-keys.json
```

Then on the Pi, lock it down and delete nothing else:

```bash
chmod 600 ~/agrisync-secrets/device-keys.json
ls -l ~/agrisync-secrets
.venv/bin/python -c "import json,os; d=json.load(open(os.path.expanduser('~/agrisync-secrets/device-keys.json'))); print({k:(v['epoch'], len(v['key_hex'])) for k,v in d.items()})"
```

What you should see: `-rw-------` and `{'<device id>': (1, 64)}` (the key itself is never printed). If the length is not 64 or it fails to parse, fix the file; the Pi silently treats a bad entry as no key. Remove the copy on the Mac when the box is provisioned and you have a backup of it in your password manager or offline store.

**5c. The settings signing key `settings-key.pem` (lands with Task 6).** The Pi signs the box's settings with this P-256 private key; the box has the matching **public** key baked in. Rules:
- Make it on the Mac and copy it the same way to `~/agrisync-secrets/settings-key.pem`, then `chmod 600`.
- **Not built yet:** no script in the repo generates it. A plain P-256 key (`openssl ecparam -name prime256v1 -genkey -noout`) is the right kind, but **confirm with firmware which public key is in the box before you generate one**; a new key whose public half the box does not hold means the box rejects every settings message. Never use anything from `protocol/1.7/keys/TEST-ONLY/`; those are published test keys.
- Without it, the reply carries no settings and logs once an hour. Readings are still accepted.

**5d. OTA keys.** The OTA private keys (`ota-k1`, `ota-k2`) **stay on the Mac** and sign releases there (`sign_release.py`, lands with Task 7). The Pi needs no OTA key: it serves signed bytes it cannot alter. The public halves are in the box firmware. Do not copy an OTA private key to the Pi.

---

## 6. Register the 1.7 device document

Do this only after steps 4 and 5 are done. The `_id` is the device id; `key_epoch` must equal `epoch` in `device-keys.json`.

**Pick `seq_base` first.** The server expects `seq_base + 1` as the box's first seq.

- **New box, never reported to this database:** if the box's first seq will be `PROV_SEQ0`, then `seq_base = PROV_SEQ0 - 1`. **Confirm what PROV_SEQ0 means with firmware before running this (they have not answered yet).** If it is 1, `seq_base` is 0.
- **Reflash of a box that already reported:** do not guess. Run the status script and let the box drain first:

```bash
cd ~/agrisync
.venv/bin/python -m scripts.box_status --device $D
```

Repeat every few minutes until `q_unacked` shows `0` (the box has nothing waiting), then run it once more and take `next_seq (PROV_SEQ0)` from that fresh output as `PROV_SEQ0`. Never use `ack_through + 1`: a seq that was stored, quarantined or lost above `ack_through` would be reused. `box_status.py` writes nothing. If it prints `no such device`, the device is new: use the case above.

**Write the document** (replace the three values; `PROV_SEQ0` is the number you picked):

```bash
docker exec mongo mongosh --quiet agrisync --eval '
  const D = "'"$D"'", PROV_SEQ0 = 1;
  printjson(db.devices.updateOne(
    { _id: D },
    { $set: { protocol: "1.7", key_id: "e1", key_epoch: 1, status: "active", seq_base: PROV_SEQ0 - 1 } },
    { upsert: true }));
  printjson(db.devices.findOne({ _id: D }));'
```

What you should see: `acknowledged: true` and the document with `protocol: '1.7'`, `status: 'active'`, `key_epoch: 1` and your `seq_base`. `$set` leaves any existing fields (`ack_through`, history) alone. `key_id` is only a label. If `key_epoch` is not 1, change it and the `epoch` in `device-keys.json` together.

From now on this device is refused on the old shared secret and must sign with its own key.

---

## 7. OTA off for the season (lands with Task 6 for the per-device part)

The season runs with OTA off; it is only switched on for an emergency (step 10).

**7a. Global switch in the env file.** Edit `.env` yourself:

```
OTA_ENABLED=0
```

Check it, printing only that one line:

```bash
grep -E '^OTA_ENABLED=' ~/agrisync/.env
```

What you should see: `OTA_ENABLED=0`. No line also means off (the default is 0), but write it down so it is explicit.

**7b. Per-device switch (lands with Task 6).**

```bash
cd ~/agrisync
.venv/bin/python scripts/settings.py --device $D set ota_enabled=0 --why provision
.venv/bin/python scripts/settings.py --device $D show
```

What you should see: `show` lists current values with `ota_enabled` 0 and the signed seq and applied seq. Exit codes: 0 fine, 1 no such device (go back to step 6), 2 bad arguments. The next batch reply forces a new signed seq carrying `ota_enabled=0`; check that the box has applied it in step 9. Both switches are needed because the offer requires both to be on.

---

## 8. systemd and the service

**What exists today** (all in `deploy/`): `agrisync-api.service` (gunicorn, one worker, `0.0.0.0:5000`, reads `.env`), `agrisync-dashboard.service`, `agrisync-watchdog.service` + `.timer`, `agrisync-feeds.service` + `.timer`, `agrisync-serial-bridge.service` (only for a USB-wired board; leave it off for the 4G box). The units already installed on the Pi do not change with the commit: the code is read from the working folder. You do **not** need to reinstall them for this step unless `systemctl cat agrisync-api` fails.

**Not built yet (Task 11):** `agrisync-ingest` on 127.0.0.1:5001. Today the box posts to the `agrisync-api` service on 5000.

Reload, start in this order (API first, then the dashboard that talks to it), then watch:

```bash
sudo systemctl daemon-reload
sudo systemctl restart agrisync-api
sleep 5
curl -fsS localhost:5000/health ; echo
curl -fsS localhost:5000/health/db ; echo
sudo systemctl restart agrisync-dashboard
systemctl is-active agrisync-api agrisync-dashboard
journalctl -u agrisync-api -n 30 --no-pager
```

What you should see: `{"service":"agrisync-api","status":"ok"}`, `{"db":"reachable","status":"ok"}`, then `active` twice. The log contains `mongo indexes ready` and no tracebacks. If `/health/db` says `unreachable`, Mongo is down: `docker ps`, then start the container. If a unit says `failed`, read `journalctl -u agrisync-api -n 80` and fix or go to step 11.

Where the box connects: `curl` from the Pi only proves the service is up. If the box reaches the Pi through a tunnel or reverse proxy, check that route from outside the Pi too (the coordinator knows the hostname). Port 5000 on 0.0.0.0 is how the box reaches it today; do not change the bind (Task 11 does that).

Watch live logs while the box connects (Ctrl-C stops):

```bash
journalctl -u agrisync-api -f
```

---

## 9. Health checks with the bench box

Power the box on the bench and let it send. Keep `journalctl -u agrisync-api -f` open in a second terminal.

**9a. A batch is accepted.**

What you should see in the log: a gunicorn access line like `"POST /api/v1/sensors/readings/batch HTTP/1.1" 200`. There is no separate "stored" log line today; the reply body says how many were stored. A `401` line is always followed by a warning `rejected POST /api/v1/sensors/readings/batch from <source> (device <D>): <reason>`:
- `unknown device` or no key: the device doc, `device-keys.json` entry, or `ROOTSTOCK_SECRETS_DIR` is wrong (steps 5 and 6). The file is read on every request, so no restart is needed.
- `clock_skew`: the box's clock is off; the response carries a `Date` header it uses to correct itself. Wait one more cycle.
- Signature mismatch: the key in the box and the key on the Pi differ. Stop and re-provision; do not retry in a loop.

**9b. Progress.**

```bash
cd ~/agrisync
.venv/bin/python -m scripts.box_status --device $D
```

What you should see: `ack_through` rising between two runs a few minutes apart, `missing` showing `none`, `max_seq` at or just above `ack_through`, and `q_unacked` small and falling. If `missing` lists ranges that do not go away, send the output to the coordinator; do not edit the database.

**9c. Settings reply (lands with Task 6).** The batch reply gets `settings: {body, sig, seq}` once the key exists. Check the Pi's view:

```bash
.venv/bin/python scripts/settings.py --device $D show
.venv/bin/python -m scripts.box_status --device $D | grep settings
```

What you should see: `settings_seq / applied` converge, for example `1 / 1`, within a few batches after the box applies it (`set_seq` in its status). If applied stays 0 or below seq, check the key file `settings-key.pem` exists with mode 600 and that the service log has no "settings key" warning.

**9d. A photo is stored.** Let the box send one (or have firmware trigger it), then:

```bash
ls -lt "$(grep -E '^PHOTO_DIR=' ~/agrisync/.env | cut -d= -f2- || true)" 2>/dev/null | head -3
journalctl -u agrisync-api --since '10 min ago' | grep 'POST /api/v1/photos'
```

What you should see: a `... 200` or `201` access line and a new `.jpg`. If `PHOTO_DIR` is not in `.env`, the default is `/home/agrisync/agrisync/data/canopy`; look there. A 401 means the device key is not being accepted for photos. Store location changes to `photos/sha256/<aa>/<sha>.jpg` with quota and exposure fields (lands with Task 9).

**9e. No authentication failures.**

```bash
docker exec mongo mongosh --quiet agrisync --eval 'printjson(db.auth_failures.find().sort({hour:-1}).limit(5).toArray())'
```

What you should see: an empty list, or only old hours. Counts rising in the current hour mean something keeps failing auth: use the `rejected` log lines from 9a to find which device and why. (Pi time to hour: hour = Unix seconds / 3600.)

**9f. Every response has a Date header.**

```bash
curl -si localhost:5000/health | grep -i '^date:'
```

What you should see: one `Date:` line with the current time in GMT. If missing, the code is not at `SHA`: check step 2.

**9g. Survive a reboot.** Do it on the bench, now.

```bash
sudo reboot
# wait about a minute, SSH back in
curl -fsS localhost:5000/health/db ; echo
```

What you should see: `{"db":"reachable","status":"ok"}` without you starting anything, then `box_status` showing `ack_through` still moving once the box next reports. If Mongo is not back, the container needs `--restart unless-stopped` (`docker update --restart unless-stopped mongo`).

The full bench test (faults, 7-day soak) is Gate A (`verification/2.0/GATE-A.md`, Not built yet, Task 14). The box goes on the pole only when Gate A passes.

---

## 10. Emergency OTA procedure (lands with Tasks 6 and 7)

Only for a fault that makes the box unusable in the field. The season image stays pinned and OTA stays off otherwise. Needs `scripts/settings.py` (Task 6) and `scripts/release.py` (Task 7). Release signing happens on the Mac (`sign_release.py` with the key in `~/.agrisync/`, never in the repo) and the signed folder is copied to the Pi's `data/firmware/<sha256>/`.

```bash
cd ~/agrisync
# 1. Allow OTA for this box (also needs OTA_ENABLED=1 in .env and a restart of agrisync-api)
.venv/bin/python scripts/settings.py --device $D set ota_enabled=1 --why "emergency: <reason>"
# 2. Wait: run this every few minutes until settings_seq == settings_applied
.venv/bin/python -m scripts.box_status --device $D | grep settings
# 3. Stage the fixed release for the field
.venv/bin/python scripts/release.py stage <release sha> field
# 4. Watch the box's report: ota_state must reach ok:<version>
.venv/bin/python scripts/release.py list
journalctl -u agrisync-api -f
# 5. When done, turn it off again, both switches
.venv/bin/python scripts/settings.py --device $D set ota_enabled=0 --why "emergency over"
```

Set `OTA_ENABLED=1` in `.env` before step 3 and back to `0` after step 5, restarting with `sudo systemctl restart agrisync-api` each time. Offers happen only between 09:00 and 16:00 IST with the battery at 12.4 V or more, and the box must report power state 0 and have a signal (rssi -93 dBm or better), so do not expect an offer at night.

What you should see: `ok:<version>` in the release status after the box reboots into the new image. If it reports `fail:sig`, `fail:sha` or `rolled_back`, the release is halted automatically: do not stage it again, tell the coordinator.

**Kill switch (stops all offers at once):**

```bash
.venv/bin/python scripts/release.py kill
.venv/bin/python scripts/release.py unkill    # to allow offers again later
```

**Roll back to the previous image** (stage the previous release again; `stage` can move any release, including the pinned season image, back to `field`):

```bash
.venv/bin/python scripts/release.py stage <previous release sha> field
```

Then wait for `ok:<previous version>` and finish with step 5.

---

## 11. Rolling back the install

Use this if any step fails and you cannot fix it quickly. It returns the Pi to the state in step 1.

```bash
sudo systemctl stop agrisync-api agrisync-dashboard
cd ~/agrisync
git checkout --detach <BEFORE commit from step 1c>
rm -rf .venv && mv .venv-old .venv
```

The code and the old environment are back. If the database changed in a way you want undone (for example the indexes, the device doc, or a bad run), restore the dump from step 1a. This **replaces** the live database with the backup; anything the box sent after the backup is lost from it:

```bash
LATEST=$(ls -t ~/agrisync-backups/agrisync-*.archive.gz | head -1)
docker exec -i mongo mongorestore --archive --gzip --drop < "$LATEST"
```

If you also need the old code from the tarball instead (for example `git` is damaged), extract it beside the folder first and compare before replacing anything:

```bash
mkdir -p ~/agrisync-restore && tar -xzf ~/agrisync-code-<stamp>.tar.gz -C ~/agrisync-restore
```

Then restart and run the same checks as step 8:

```bash
sudo systemctl daemon-reload
sudo systemctl restart agrisync-api agrisync-dashboard
curl -fsS localhost:5000/health/db ; echo
journalctl -u agrisync-api -n 30 --no-pager
```

What you should see: healthy, as in step 8. After a database restore, go on to step 12. Remove `~/agrisync/.venv-old` and the scratch restore folder only when the new install has been healthy for a week.

---

## 12. After a database restore: ask the box to resend

A restore puts the database back to the time of the dump. The box has already been told `ack_through` is higher, so it has dropped those readings from its queue; `resend_from` tells it to send them again.

**12a. Find N, the first seq the restored database lacks:**

```bash
cd ~/agrisync
.venv/bin/python -m scripts.box_status --device $D
```

Use `max_seq + 1` from the restored database as `N`. If unsure which number to use, ask the coordinator before running the next command. A too-low `N` only makes the box resend what the Pi already has (duplicates are discarded); a too-high `N` leaves a gap.

**12b. Set the resend:**

```bash
.venv/bin/python -m scripts.set_resend --device $D --from-seq N
```

What you should see: `<D>: resend_from=N, clears once ack_through >= <target>`. The target comes from the last `ack_through` in `acks.log` (path `ACKS_LOG`, default `/home/agrisync/agrisync/data/acks.log`, outside the database on purpose so a restore cannot erase it). Exit codes: 1 no such device, 2 bad arguments, 3 the `acks.log` could not be read. For exit 3, fix the path or permissions on the log, or, if the log is truly gone, pass the target yourself with `--target <last ack_through the box was told>` (the coordinator can give you that number).

**12c. Know it cleared.** Run `box_status` every few minutes:

```bash
.venv/bin/python -m scripts.box_status --device $D
grep -E 'set_resend|clear_resend' "$(grep -E '^ACKS_LOG=' ~/agrisync/.env | cut -d= -f2-)" | tail -3
```

What you should see: while it is working, `resend_from` shows `N` and `ack_through` climbs; when it is done, `resend_from` shows `None`, `ack_through` is at or above the target, `missing` is `none`, and `acks.log` has a new `clear_resend` line for the device. If `ack_through` stops rising for a long time while `resend_from` stays set, the box no longer holds those readings: it declares them `lost` and the gap closes by itself, which `box_status` shows as `lost through` moving. Send the output to the coordinator if it still has not cleared after a few hours.
