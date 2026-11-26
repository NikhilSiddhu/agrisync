# PI_INSTALL: putting the 1.7 field box on the Pi

A step sheet for **you**, run by hand on the Pi. No session SSHes or deploys for you. Each step gives the command, what you should see, and what to do if you do not. If a step fails, stop there and do not run the next one.

**One rule above the rest:** the API is stopped for a short time in step 8 (about 30 to 60 seconds). From the moment you stop it, never stop partway. Finish with the restart in step 8, or run the rollback in step 11. The box keeps its readings queued while the API is down and sends them when it returns.

## Prerequisites (check now, before anything else)

```bash
python3 --version                      # must be 3.11 or newer
python3 -c "import venv, ensurepip"    # must print nothing; if it errors: sudo apt install python3-venv
docker ps --format '{{.Names}}' | grep -x mongo
```

What you should see: a version of 3.11 or higher, no error, and `mongo`. The lock file is built for Python 3.11 and newer, so an older Python fails at step 3. If the Mongo container has another name, use that name wherever this sheet says `mongo`.

## Set these once per SSH session

`D` is the box's device id and `SHA` is the commit the coordinator gave you. `APP` is the app folder, the one that holds `.env`; take it from the unit file so you do not guess.

```bash
export D=<device id>
export SHA=<40-character commit from the coordinator>
export APP=$(systemctl cat agrisync-api | sed -n 's/^WorkingDirectory=//p')
echo "$APP"; ls "$APP/.env"
systemctl cat agrisync-api | grep -E '^User='
export PY=$APP/.venv/bin/python      # the interpreter for every `$PY` below (step 3 points it at .venv-new until step 8 swaps it)
```

`PY` is the app's Python. Between steps 3 and 7 the new environment is `.venv-new`, so step 3 re-exports `PY` for that time and step 8 sets it back to `.venv`; in any later session just run the `export PY=` line above. What you should see: a folder path such as `/home/pi/AgriSync`, `.env` listed there, and the service user. If `APP` is empty or has no `.env`, stop and ask. Use `$APP` for every path below. If you open a new SSH session mid-install, set these again.

## Not built yet (read this first)

These pieces are in the plan but are not in the code. Tasks 6, 7 and 9 (settings, OTA, photos) **are** now merged; they are in the table below only so you can confirm your commit has them. Each step says what to do in the meantime.

| Piece | Status | Safe interim |
|---|---|---|
| Ingest service split on 127.0.0.1:5001, `rootstock` user, sandboxed units, `deploy/phase1.sh` (Task 11) | Not built yet | Keep the existing `deploy/agrisync-api.service` (gunicorn on port 5000, one worker). The box talks to it through whatever proxy or tunnel serves the API today. |
| Mongo auth, digest-pinned container, `deploy/mongo/run.sh`, secrets bundle (Task 21) | Not built yet | Keep the existing Mongo container. Make sure it is bound to 127.0.0.1 (step 4). No Mongo users yet. |
| `provision_device.py` and `LEGACY_V1` switch (Task 12) | Not built yet | Make the key with the firmware tool and wrap it by hand (step 5). A device whose doc says `protocol: "1.7"` already refuses the legacy secret. |
| Gate A bench checklist `verification/2.0/GATE-A.md` (Task 14) | Not built yet | Steps 8 and 9 are the minimum. Run Gate A when it exists, before the box goes on the pole. |
| Signed-tag deploys, `deploy/update2.sh` (Task 22) | Not built yet | Pin by commit SHA by hand (step 2). Do **not** run `deploy/update.sh` for this install (see step 2). |
| `scripts/settings.py`, signed settings in the batch reply (Task 6) | Merged | Needed for 7b, 9c and 10. Your `SHA` must contain it (check below). |
| `scripts/release.py`, `scripts/sign_release.py`, `scripts/publish_firmware.py --release`, per-device OTA serving (Task 7) | Merged | Needed for step 10. Without it no OTA exists for 1.7 and the box cannot be updated in the field. |
| Content-addressed photo store `src/box/photos.py`, quota, 1.7 photo key check (Task 9) | Merged | A 1.7 box's photos go to the new store (step 9d); a 1.x box's still go to `PHOTO_DIR`. |
| Crash records (Task 8), alert router (Task 10) | Not built yet | Not needed to install. (The local Mac stack, Task 26, is built under `tools/local/`; it is for the Mac, not the Pi.) |

Check what your commit has before you start (this only needs the fetch from step 2a; run it after that):

```bash
cd "$APP"
git cat-file -t $SHA        # prints: commit
git ls-tree -r --name-only $SHA | grep -E '^scripts/(settings|release|sign_release|publish_firmware)\.py$|^src/box/(settings|ota|photos)\.py$'
```

What you should see: `commit`, then all seven files (`scripts/publish_firmware.py`, `release.py`, `settings.py`, `sign_release.py`, `src/box/ota.py`, `photos.py`, `settings.py`).

**If Task 6 is missing from your commit** (it should not be): skip 7b, 9c and 10, but still do 7a, 8 and the rest of 9. Tell the coordinator. If Task 7 or 9 is missing, skip step 10 or 9d's Task 9 part in the same way.

---

## 1. Before you start

**Bring:**
- The Pi, on Ethernet, powered, with you able to SSH in.
- The box on the bench with USB power (keep it off the pole).
- This repo at the commit `SHA`.
- A Mac with the repo and the firmware repo, for making keys (step 5).

**1a. Take a database backup** with the script the Pi already has.

```bash
cd "$APP"
bash scripts/backup_mongo.sh
ls -lh ~/agrisync-backups | tail -3
```

What you should see: a line `... wrote .../agrisync-backups/agrisync-YYYYMMDD-HHMM.archive.gz (NNM)` and the new file, not zero bytes. If it says `No such container: mongo`, find the real name with `docker ps` and tell the coordinator before going on.

**1b. Prove the backup restores.** This restores into a scratch database, not the real one.

```bash
LATEST=$(ls -t ~/agrisync-backups/agrisync-*.archive.gz | head -1)
docker exec -i mongo mongorestore --archive --gzip \
  --nsFrom='agrisync.*' --nsTo='restorecheck.*' < "$LATEST" 2>&1 | tail -3
docker exec mongo mongosh --quiet --eval '
  print("live readings:    " + db.getSiblingDB("agrisync").readings.countDocuments({}));
  print("restored readings:" + db.getSiblingDB("restorecheck").readings.countDocuments({}));'
```

What you should see: the two counts match, or the restored one is smaller only by the readings that arrived in the last few minutes. If the restored count is 0 or far lower, the backup is bad: stop and tell the coordinator. Then remove the scratch database:

```bash
docker exec mongo mongosh --quiet --eval 'db.getSiblingDB("restorecheck").dropDatabase()'
```

**1c. Back up the current code, and record where it is.** The tarball contains `.env` (secrets): keep it mode 600.

```bash
cd "$APP"
BEFORE=$(git rev-parse HEAD)
BRANCH=$(git symbolic-ref -q --short HEAD || true)
echo "BEFORE=$BEFORE"; echo "BRANCH=${BRANCH:-<detached>}"
tar --exclude=.venv -czf ~/agrisync-code-$(date +%Y%m%d-%H%M).tar.gz -C "$(dirname "$APP")" "$(basename "$APP")"
chmod 600 ~/agrisync-code-*.tar.gz
ls -lh ~/agrisync-code-*.tar.gz
```

What you should see: a 40-character commit and a branch name (or `<detached>`). **Write both down.** They are your rollback target. The tarball has a size. If `tar` reports "file changed as we read it", rerun it.

**1d. Copy the dump off the Pi.** Run this **on the Mac**. One copy on the Pi is not a backup of the Pi. Include `acks.log` if the Pi already has one (it will not, on a box that has never run 1.7):

```bash
scp "<user>@<pi>:agrisync-backups/agrisync-*.archive.gz" ~/agrisync-offpi/
scp "<user>@<pi>:<APP>/data/acks.log" ~/agrisync-offpi/ 2>/dev/null || echo "no acks.log yet (fine on a first install)"
```

What you should see: the dump listed in `~/agrisync-offpi/` (create the folder first with `mkdir -p`). Keep the dump and the `acks.log` copy until the install has been healthy for a week.

---

## 2. Get the code onto the Pi

`deploy/update.sh` only fast-forwards to the tip of `origin/main` and rolls back on its own; it cannot pin a commit, so it is **not** used here. Do it by hand, and never run `update.sh` afterwards without asking.

```bash
cd "$APP"
git status --short | grep -v '^??' | grep -v ' data/field_log.csv$'     # must print nothing
git fetch origin                                                          # this is step 2a
git checkout --detach $SHA
git log -1 --format='%H %s'
```

What you should see: no output from the status line, then the full `SHA` and its subject line. That `git log -1` line is how you confirm the right code is on the Pi. The status line deliberately ignores `data/field_log.csv`, which is the field notebook: never discard it, never `git checkout -f` or `git reset` over it. If `git checkout` refuses because of it, stop and ask. If `git status` lists any other modified tracked file, someone changed code by hand: stop and ask. If the checkout says `reference is not a tree`, the commit is not on GitHub yet: ask the coordinator to push it or send a `git bundle`, then `git fetch <bundle-file>` and retry. `.env`, `data/` and the backups are untracked and are not touched.

**Leaving HEAD detached is on purpose** after a successful install: the Pi is pinned to exactly `SHA` and nothing moves it by accident. Rollback (step 11) goes back to the branch you wrote down.

The running API keeps the old code in memory, so it keeps working. The checkout changes the files under it, so a box request in the next minute may see one transient error and retries; that is harmless.

---

## 3. Python environment with hashed requirements (API still running)

Build the new environment **beside** the old one. Nothing stops yet.

```bash
cd "$APP"
if [ -e .venv-old ] || [ -e .venv-new ]; then echo "STOP: .venv-old or .venv-new already exists. Ask before going on."; else
  python3 -m venv .venv-new
  .venv-new/bin/pip install --require-hashes -r requirements.lock
fi
```

What you should see: pip downloads and ends with `Successfully installed ...`. `--require-hashes` makes pip refuse any package whose hash is not in `requirements.lock`; if it says `THESE PACKAGES DO NOT MATCH THE HASHES`, do not work around it, tell the coordinator. If the guard printed `STOP`, a previous install attempt left a folder: stop and ask (do not delete it yourself).

Check that both apps load from the new environment:

```bash
.venv-new/bin/python -c "from main.app import create_app as a; a(); from dashboard.app import create_app as d; d(); print('api and dashboard load')"
.venv-new/bin/pip list 2>/dev/null | grep -iE '^(gunicorn|cryptography|pymongo) '
export PY=$APP/.venv-new/bin/python
```

What you should see: `api and dashboard load` and three package lines. If the load check fails, **nothing has been stopped**: remove nothing, tell the coordinator, and go to step 11 to put the checkout back. `PY` is the interpreter for steps 4 to 7; step 8 points it at the final `.venv`.

---

## 4. Mongo: version, binding, indexes

**4a. Version and where it listens.**

```bash
docker exec mongo mongod --version | head -1
ss -ltnp | grep 27017
```

What you should see: a version line (the plan wants 8.0.x; older still works for this install, tell the coordinator the number) and `127.0.0.1:27017` in `ss`, nothing on `0.0.0.0:27017` or `[::]:27017`. Use `ss`, not `docker port`, to decide.

**Docker bypasses the Pi's firewall.** A port Docker publishes is opened by Docker's own rules, ahead of `ufw`, so `ufw deny 27017` does **not** protect Mongo. If `ss` shows `0.0.0.0` or `[::]`, Mongo is open to the network with no password and must be re-published on loopback. The data lives in the container's volume, so look at it first:

```bash
docker inspect mongo --format '{{json .Mounts}}'
docker inspect mongo --format '{{.Config.Image}} {{json .Config.Cmd}}'
```

Write down the mounts, the image and the command. Then recreate with the same mounts and the same command, changing only the published port. Keep the old container (stopped and renamed) until the check passes:

```bash
docker stop mongo && docker rename mongo mongo-old
docker run -d --name mongo --restart unless-stopped -p 127.0.0.1:27017:27017 \
  -v <the same mount as above> <image> <the same command as above>
ss -ltnp | grep 27017
curl -fsS localhost:5000/health/db ; echo
```

What you should see: `127.0.0.1:27017` only, and `{"db":"reachable","status":"ok"}`. Check the readings count against step 1b. If anything is off, `docker stop mongo && docker rm mongo && docker rename mongo-old mongo && docker start mongo` brings back the old one. If you are not sure of a mount, stop and ask the coordinator. The alternative is a rule in Docker's own `DOCKER-USER` chain, which the coordinator can give you. The proper fix is `deploy/mongo/run.sh` (Task 21, not built yet).

**Interim auth note (Not built yet: Task 21).** There are no Mongo users yet. That is why Mongo must only listen on 127.0.0.1.

**4b. Create the 1.7 indexes once.** The app also does this at every start, but run it now so a failure shows up here and not in a log.

```bash
cd "$APP"
$PY - <<'PY'
from pymongo import MongoClient
from src.config import Config
from src.db import ensure_box_indexes
db = MongoClient(Config.MONGO_URI, serverSelectionTimeoutMS=3000).get_default_database()
ensure_box_indexes(db)
for c in ("readings", "quarantine", "lost", "photos", "box_alerts"):
    print(c, sorted(db[c].index_information()))
PY
```

What you should see: five lines. `readings` and `quarantine` list `device_id_1_seq_1` (`readings` also lists its older 1.x indexes, plus `_id_`), `lost` lists `device_id_1_from_1_through_1`, `photos` lists `bytes_1` and `captured_at_-1`, `box_alerts` lists `device_id_1_kind_1_day_1_seq_1`. (The `settings_log` index is not made here: the app creates it the first time it signs a settings reply.) If it raises `ServerSelectionTimeoutError`, Mongo is not up or `MONGO_URI` in `.env` is wrong. If it raises `DuplicateKeyError` or `IndexOptionsConflict`, the database already holds conflicting data: stop and send the message to the coordinator unedited. Re-running is safe. If you later roll back, these indexes are harmless to leave in place (step 11 says how to drop them).

---

## 5. Secrets, acks log and photo folder

The Pi reads per-device keys from `device-keys.json` in `ROOTSTOCK_SECRETS_DIR` (or in systemd's `$CREDENTIALS_DIRECTORY` once units use `LoadCredential`; the current unit does not, so use the env var). **Keys are made on your Mac and copied once.** Never paste one into chat, git, a web form or an email.

**5a. Folders and `.env` lines on the Pi.** Use the service user from the Set-these step.

```bash
install -d -m 0700 -o "$(id -un)" ~/agrisync-secrets
install -d "$APP/data" "$APP/data/canopy"
touch "$APP/data/acks.log"
ls -ld ~/agrisync-secrets "$APP/data/canopy" "$APP/data/acks.log"
echo "$HOME/agrisync-secrets"; echo "$APP/data/acks.log"; echo "$APP/data/canopy"
df -h "$APP/data"
```

What you should see: `drwx------` on the secrets folder, the three full paths printed, and the free space on the disk that holds `data/` (the photo store may take up to 20 GB, see below). If you are not logged in as the service user from the Set-these step, `chown` these folders to that user, or the service cannot write photos or `acks.log`. Add these three lines to `.env` by hand (`nano "$APP/.env"`; nothing reads or prints `.env` for you), with the full paths printed above, since a service does not expand `~`:

```
ROOTSTOCK_SECRETS_DIR=<full path to agrisync-secrets>
ACKS_LOG=<full path to acks.log>
PHOTO_DIR=<full path to canopy>
```

Optional lines, only if you want other values (leave them out to take the defaults): `PHOTO_STORE_ROOT` (where 1.7 photos go, under `photos/sha256/`; empty means the parent of `PHOTO_DIR`, here `$APP/data`), `PHOTO_QUOTA_GB` (default 20; a 1.7 photo that would push the store over it is refused with 507 `photo quota full`) and `FIRMWARE_DIR` (where OTA releases are stored; default `$APP/data/firmware`). A change to `.env` needs the restart in step 8.

Set the three explicitly: the built-in defaults point to `/home/agrisync/agrisync/...`, which may not be your folder, and an unwritable `acks.log` is silently skipped (the reply still goes out, but a database restore could then forget what the box was told).

**5b. The device key.**

*Make or find the key, on the Mac, in the firmware repo.*
- **A new box:** `tools/provision.py newkey OUT_FILE`. It writes a bare 64-hex key, refuses to overwrite an existing file, and refuses any path inside a git repo, so put `OUT_FILE` under `~/.agrisync/provision/`.
- **The box you already bench-flashed:** the key is the **same file that fed `provision.py build`** (the one `AGRISYNC_HKEY_FILE` points to). Do **not** make a new one: the box holds that key and a new one would never match.

*Wrap it, on the Mac.* The Pi reads `{"<device id>": {"epoch": 1, "key_hex": "<64 hex>"}}`. This one-liner builds it from the bare key file without printing the key and refuses to overwrite its output:

```bash
python3 -c "import json,os,sys; k=open(sys.argv[1]).read().strip(); assert len(k)==64; int(k,16); fd=os.open(sys.argv[3],os.O_WRONLY|os.O_CREAT|os.O_EXCL,0o600); os.write(fd,json.dumps({sys.argv[2]:{'epoch':1,'key_hex':k}}).encode())" \
  <bare key file> "$D" ~/.agrisync/provision/device-keys.new
```

What you should see: no output, and the new file with mode `-rw-------`. If it says `FileExistsError`, a fragment is already there: look at it, do not overwrite. Remember `epoch` here must equal `key_epoch` in the device document (step 6), or the key is treated as absent and the box gets 401.

*Copy it, always as a new name.* **Never `scp` over a live `device-keys.json`.** First, on the Pi:

```bash
ls -l ~/agrisync-secrets/
```

Then, on the Mac:

```bash
scp ~/.agrisync/provision/device-keys.new <user>@<pi>:agrisync-secrets/device-keys.new
```

*Merge it, on the Pi.* This works whether or not a `device-keys.json` already exists. It keeps every other device's key, refuses to replace an entry for the same device, writes mode 0600, and prints no key values:

```bash
cd ~/agrisync-secrets
[ -e device-keys.json ] && cp -p device-keys.json device-keys.json.bak
python3 - <<'PY'
import json, os
new = json.load(open("device-keys.new"))
try:
    cur = json.load(open("device-keys.json"))
except FileNotFoundError:
    cur = {}
dup = [k for k in new if k in cur]
if dup:
    raise SystemExit("STOP: already has an entry for " + ", ".join(dup) + ". Ask before replacing.")
cur.update(new)
fd = os.open("device-keys.tmp", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
os.write(fd, json.dumps(cur).encode()); os.close(fd)
os.replace("device-keys.tmp", "device-keys.json")
print({k: (v["epoch"], len(v["key_hex"])) for k, v in cur.items()})
PY
chmod 600 device-keys.json; rm -f device-keys.new; ls -l
```

What you should see: `{'<device id>': (1, 64)}` plus any other devices (never the key itself), and `-rw-------` on `device-keys.json`. If the length is not 64 the file is wrong; the Pi silently treats a bad entry as no key. After the box is provisioned, delete the Mac copies of the wrapped fragment and keep the bare key in your offline store.

**5c. The settings signing key `settings-key.pem`.** The Pi reads it from `ROOTSTOCK_SECRETS_DIR` (or `$CREDENTIALS_DIRECTORY`). The Pi signs the box's settings with this P-256 private key. The box has the matching **public** key baked into its firmware, so the Pi's key must match **the header the box was flashed with**. Never generate a key at install time.

*Gate, on the Mac, in the firmware repo (on the release branch's header), before copying anything.* The field keys live in `~/agrisync-keys/`, made by firmware's `tools/keys.py gen --out ~/agrisync-keys --settings`: `release_k1.pem`, `release_k2.pem`, `settings_priv.pem`, `settings_pub.pem`.

```bash
python tools/keys.py check --pem ~/agrisync-keys/settings_priv.pem --header src/keys_pub.h --name SETTINGS_PUB
echo "exit code: $?"
```

Run the same check for the release keys (`--name RELEASE_PUB_K1` with `release_k1.pem`, `--name RELEASE_PUB_K2` with `release_k2.pem`). All must exit 0. **The `keys_pub.h` at firmware HEAD is marked TEST KEYS and no private key matches it anywhere, so this check must fail against it.** A box flashed with those headers can never be given settings or OTA. `~/agrisync-bench-keys/` are throwaway bench keys: never for the field. The Pi's `settings-key.pem` is `~/agrisync-keys/settings_priv.pem`, copied and renamed.

*If it exits 0:*

```bash
# on the Mac
scp ~/agrisync-keys/settings_priv.pem <user>@<pi>:agrisync-secrets/settings-key.pem.new
# on the Pi
cd ~/agrisync-secrets
if [ -e settings-key.pem ]; then echo "STOP: settings-key.pem already exists. Ask before replacing."; else mv settings-key.pem.new settings-key.pem && chmod 600 settings-key.pem; fi
ls -l
```

What you should see: `-rw-------` on `settings-key.pem` and no `.new` file left.

*If the check fails, or the key does not exist:* **skip 5c.** Do not make a key to get past it. What this means: readings and acks still work, but settings are never applied to the box, and the only fix is a reflash with a new header. Tell the coordinator and firmware. The service logs a missing key at most once an hour, and a missing key never fails a batch.

**5d. OTA keys.** The OTA private keys (`~/agrisync-keys/release_k1.pem`, `release_k2.pem`) **stay on the Mac** and sign releases there (`scripts/sign_release.py`, Mac only). The Pi needs no OTA key: it serves signed bytes it cannot alter. The public halves are in the box firmware. Do not copy an OTA private key to the Pi. Never use anything from `protocol/1.7/keys/TEST-ONLY/`; those are published test keys.

---

## 6. Register the 1.7 device document

Do this only after steps 4 and 5. The `_id` is the device id; `key_epoch` must equal `epoch` in `device-keys.json`.

**6a. Look first.** Never write before you have seen what is there.

```bash
docker exec mongo mongosh --quiet agrisync --eval 'printjson(db.devices.findOne({_id: "'"$D"'"}))'
```

What you should see: `null` for a new box, or the existing document. Write down what it says.

- `null`: this step will **create** the document. Go on.
- A document with `protocol: "1.7"`: it is already registered. Compare `key_epoch` with your key file, and do **not** change `seq_base` or `ack_through`. Skip to step 7 unless the coordinator says otherwise.
- A document with any other `protocol` (or none), **and that box is in the field right now**: **STOP.** Flipping it to 1.7 makes the Pi refuse its old shared secret, so it gets 401 on every batch until it is reflashed. Do not go on. Tell the coordinator.
- Any other document with a different protocol whose box is on the bench with you: go on, knowing step 6c will flip it.

**6b. Pick `seq_base`.** The server expects `seq_base + 1` as the box's first seq, so `seq_base` = the box's first seq minus 1. For a box that has never booted, its first seq is `PROV_SEQ0` (from `platformio.ini` / `main.cpp`), so `seq_base = PROV_SEQ0 - 1`.

**Caveat:** `PROV_SEQ0` applies only when the box's NVS holds no `ps17`/`seq_hi`. A box that has already booted continues from its stored `seq_hi`, not from `PROV_SEQ0`. So for any box that has booted, take the real first seq from the serial `[seq]` line, or from its first batch, and set `seq_base` to that minus 1.

For a reflash of a box that already reported, do not guess; let it drain first:

```bash
cd "$APP"
$PY -m scripts.box_status --device $D
```

Repeat every few minutes until `q_unacked` shows `0`, then run it once more and take `next_seq (PROV_SEQ0)` from that fresh output. Never use `ack_through + 1`: a seq that was stored, quarantined or lost above `ack_through` would be reused. `box_status` writes nothing. `no such device` means a new device.

**A wrong `seq_base` looks like this:** `ack_through` stalls and `missing` shows a permanent range (a `seq_base` too low leaves a range the box never sends, a `seq_base` too high makes the server skip real readings). If you see it, fix `seq_base` with the same command, then watch `box_status`.

**6c. Write the document** (set `PROV_SEQ0` to your number):

```bash
docker exec mongo mongosh --quiet agrisync --eval '
  const D = "'"$D"'", PROV_SEQ0 = 1;
  printjson(db.devices.updateOne(
    { _id: D },
    { $set: { protocol: "1.7", key_id: "e1", key_epoch: 1, status: "active", seq_base: PROV_SEQ0 - 1 } },
    { upsert: true }));
  printjson(db.devices.findOne({ _id: D }));'
```

What you should see: `acknowledged: true` with an `upsertedId` if it was created, and the document showing `protocol: '1.7'`, `status: 'active'`, your `key_epoch` and `seq_base`. `$set` leaves existing fields (`ack_through`, history) alone. `key_id` is only a label.

**6d. Write down what step 6 did, so rollback can undo exactly that:**
- **Created** (`upsertedId` present): the undo is `db.devices.deleteOne({_id: D})`.
- **Flipped** (it existed): the undo is `db.devices.updateOne({_id: D}, {$set: {protocol: "<old value>"}, $unset: {key_id: "", key_epoch: "", seq_base: ""}})`, putting back any of those three fields that 6a showed you had.

---

## 7. OTA off for the season

The season runs with OTA off; it is only switched on for an emergency (step 10). There are two switches and both matter. Both sides read the global one with the **same default, 0**: the offer side (`src/box/ota.py`) and the settings side (`src/box/settings.py`) each treat a missing `OTA_ENABLED` as 0, so OTA stays off if the line is lost.

**7a. Global switch in the env file.** Edit `.env` yourself and make sure this line is there:

```
OTA_ENABLED=0
```

```bash
grep -E '^OTA_ENABLED=' "$APP/.env"
```

What you should see: `OTA_ENABLED=0`. Keep the line anyway, so the setting is visible: with it unset both sides still read 0 (offers off, and the settings body the box receives says `ota_enabled=0`). Also note this turns the legacy 1.6 OTA off too, so a 1.x box on this Pi gets no update offers either. The setting takes effect at the restart in step 8.

**7b. Per-device switch.** Run this once, now. A device with no override signs `ota_enabled` from the env alone, and every signing for a device without an override logs a WARNING.

```bash
cd "$APP"
$PY -m scripts.settings --device $D set ota_enabled=0 --why provision
$PY -m scripts.settings --device $D show
```

What you should see: `set` prints `<D>: ota_enabled=0; a new signed seq goes out on the next reply (cli: <you> provision)`. `show` prints `signed seq:`, `applied seq:`, `ota_enabled override: 0 (set)`, `global OTA_ENABLED: 0` (read from `.env`; a missing line also shows 0), and, until the box has fetched it, `pending new seq: cli: <you> provision`. Exit codes: 0 ok, 1 no such device (the device must exist **and** have `protocol: "1.7"`; go back to step 6), 2 bad arguments, 3 the database could not be reached. The next batch reply carries a new signed seq with `ota_enabled=0`; step 9c checks the box applied it. (The `.env` is read by these scripts, so run them from `$APP`.) The body's `ota_enabled` is the env value **and** the device override, and a missing override counts as 1, so the override must be written, not assumed.

---

## 8. Swap the environment, restart, check (the short outage)

From the next command until the health checks pass, do not stop partway. If something fails, go to step 11.

First check the services will come back by themselves:

```bash
systemctl is-enabled agrisync-api agrisync-dashboard
docker inspect mongo --format '{{.HostConfig.RestartPolicy.Name}}'
```

What you should see: `enabled` twice and `unless-stopped` or `always`. If not: `sudo systemctl enable agrisync-api agrisync-dashboard` and `docker update --restart unless-stopped mongo`.

Now the swap. The API is down from the first line to the `start`, about 30 to 60 seconds:

```bash
cd "$APP"
sudo systemctl stop agrisync-api agrisync-dashboard
mv .venv .venv-old && mv .venv-new .venv
export PY=$APP/.venv/bin/python
sudo systemctl daemon-reload
sudo systemctl start agrisync-api
sleep 5
curl -fsS localhost:5000/health ; echo
curl -fsS localhost:5000/health/db ; echo
sudo systemctl start agrisync-dashboard
systemctl is-active agrisync-api agrisync-dashboard
journalctl -u agrisync-api -n 30 --no-pager
```

What you should see: `{"service":"agrisync-api","status":"ok"}`, `{"db":"reachable","status":"ok"}`, then `active` twice. The log contains `mongo indexes ready` and no tracebacks. If `/health/db` says `unreachable`, Mongo is down: `docker ps`, start the container. If a unit says `failed`, read `journalctl -u agrisync-api -n 80`; fix it in a minute or go to step 11.

**What exists today** (all in `deploy/`): `agrisync-api.service` (gunicorn, one worker, `0.0.0.0:5000`, reads `.env`), `agrisync-dashboard.service`, `agrisync-watchdog.service` and `.timer`, `agrisync-feeds.service` and `.timer`, `agrisync-serial-bridge.service` (only for a USB-wired board; leave it off for the 4G box). The units already on the Pi do not change with the commit: the code is read from the working folder. You do **not** need to reinstall them. **Not built yet (Task 11):** `agrisync-ingest` on 127.0.0.1:5001; today the box posts to `agrisync-api` on 5000. Do not change the bind.

If the box reaches the Pi through a tunnel or reverse proxy, a `curl` from the Pi only proves the service is up. Check the route from outside as well (the coordinator knows the hostname).

Watch the live log while the box connects (Ctrl-C stops):

```bash
journalctl -u agrisync-api -f
```

---

## 9. Health checks with the bench box

Power the box on the bench and let it send. Keep `journalctl -u agrisync-api -f` open in a second terminal.

**9a. A batch is accepted.** In the log you should see a gunicorn access line like `"POST /api/v1/sensors/readings/batch HTTP/1.1" 200`. There is no separate "stored" line; the reply body counts them. A `401` line is followed by `rejected POST ... from <source> (device <D>): <reason>`. The reasons mean:
- `no key for device`: the device doc, the `device-keys.json` entry or `ROOTSTOCK_SECRETS_DIR` is wrong (steps 5 and 6). The file is read on every request, so no restart is needed for a key fix; a `.env` change does need one.
- `malformed X-Sig`: the box is sending a signature the server cannot parse. Not a Pi fault; tell firmware.
- `signature mismatch`: the key in the box and the key on the Pi differ. Stop, do not retry in a loop, and re-check which key file fed the box.
- `clock_skew`: the box's clock is off. The response carries a `Date` header it uses to fix itself. **A few of these at first contact are normal.** If they continue for more than a few cycles, tell the coordinator.
- `no single device named`: the body names no device or more than one. A firmware or body problem, not a key problem.
- `device param missing, repeated or not last`: a firmware GET or photo URL is malformed (the `device=` parameter must be last).

If a rejection line has **no** `(device ...)`, or the 401 line does not appear but the request still fails, the request took the legacy path: look at the device doc (`status`, `protocol`, `key_epoch`) with the command from 6a.

**9b. Progress.**

```bash
cd "$APP"
$PY -m scripts.box_status --device $D
tail -3 "$APP/data/acks.log"
```

What you should see: `ack_through` rising between two runs a few minutes apart, `missing` showing `none`, `max_seq` at or just above `ack_through`, and `q_unacked` small and falling. `acks.log` lines look like `{"at":"...","device":"<D>","event":"ack","ack_through":N}`. If the log stays empty while `ack_through` moves, `ACKS_LOG` is wrong or unwritable (step 5a). If `missing` lists ranges that do not go away, send the output to the coordinator and check `seq_base` (step 6b); do not edit the database.

**9c. Settings reply.** The batch reply carries `settings: {body, sig, seq}` once the key exists.

```bash
$PY -m scripts.settings --device $D show
$PY -m scripts.box_status --device $D | grep settings
```

What you should see: `settings_seq / applied` (and `signed seq` / `applied seq` in `settings show`) converge, for example `1 / 1`, within a few batches after the box applies it. If applied stays below seq, check that `settings-key.pem` exists with mode 600. With no key the reply simply has no settings, logged at most once an hour, and the batch never fails (5c explains what that means if the key was skipped). A WARNING per signing means the device has no `ota_enabled` override: run 7b.

**9d. A photo is stored.** Let the box send one (or have firmware trigger it), then:

```bash
journalctl -u agrisync-api --since '10 min ago' | grep -E 'POST /api/v1/photos|photo (stored|already_here)|photo from'
find "$APP/data/photos" -name '*.jpg' -mmin -15 | head -3
docker exec mongo mongosh --quiet agrisync --eval 'printjson(db.photos.find({}, {device_id:1, name:1, bytes:1, captured_at:1}).sort({captured_at:-1}).limit(2).toArray())'
```

What you should see, for a 1.7 box: an access line `201` (new photo) or `200` (the same bytes were already here), a log line `photo stored: <sha256> (N bytes)` (no device in that line; a refusal logs `photo from <D> refused: ...`), a file at `photos/sha256/<aa>/<sha>.jpg` under `PHOTO_STORE_ROOT` (by default `$APP/data/photos/...`, not `canopy/`), and a `photos` document whose `_id` is the sha256. The `find` path changes if you set `PHOTO_STORE_ROOT`. A `401` means the device key is not being accepted for photos (look at the `rejected` line, as in 9a). Other refusals, with the reply's error: `400 bad filename`, `400 not a jpeg` (the bytes also go to `quarantine`), `413 too large` (over 1,000,000 bytes), `507 photo quota full` (`PHOTO_QUOTA_GB`), `500 storage` (the folder is not writable by the service user). A 1.x box with no `protocol: "1.7"` document still stores into `PHOTO_DIR` as before.

**9e. No authentication failures.**

```bash
docker exec mongo mongosh --quiet agrisync --eval 'printjson(db.auth_failures.find().sort({hour:-1}).limit(5).toArray())'
```

What you should see: an empty list, or only old hours (a few `clock_skew` counts at first contact are normal). Counts that keep rising mean something keeps failing: use the `rejected` log lines from 9a. (`hour` is Unix seconds divided by 3600.)

**9f. Every response has a Date header, and the right code is running.**

```bash
curl -si localhost:5000/health | grep -i '^date:'
git -C "$APP" log -1 --format='%H %s'
```

What you should see: one `Date:` line with the current time in GMT, and the full `SHA` you were given. The Date line proves the header is sent; only `git log -1` proves which commit is on the Pi.

**9g. Survive a reboot.** Do it on the bench, now. First confirm step 8's checks (`systemctl is-enabled` showed `enabled` and Docker's restart policy was `unless-stopped` or `always`).

```bash
sudo reboot
# wait about a minute, SSH back in
curl -fsS localhost:5000/health/db ; echo
```

What you should see: `{"db":"reachable","status":"ok"}` without you starting anything, then `box_status` showing `ack_through` still moving once the box next reports.

The full bench test (faults, 7-day soak) is Gate A (`verification/2.0/GATE-A.md`, Not built yet, Task 14). The box goes on the pole only when Gate A passes.

---

## Final step: pi_check (run on the Pi, from `$APP`)

This is the last step of the install. It is read-only: it writes nothing to Mongo, files or services, and never prints a key. Run it after step 9 with the box connected and, ideally, one hour after the box first reported.

```bash
cd "$APP"
bash tools/pi_check.sh --device "$D"
# options: [--api http://127.0.0.1:5000] [--v1 URL] [--max-age-min 60]
echo "exit code: $?"
```

`APP` comes from the `agrisync-api` unit, or set it yourself with `APP=...`. The secrets folder it reads is `ROOTSTOCK_SECRETS_DIR` from `.env`. `--v1` is the public URL the box really uses (optional; without it `V1` is SKIP). `--max-age-min` is how old the newest reading may be (default 60).

**What you should see:** one line per check, `PASS <ID> <text>`, `SKIP <ID> <text>` or `FAIL <ID> <text> -- fix: <hint>`, then a `PI_STATE ...` line (second to last) and `RESULT PASS` (last). On failure the last line is `RESULT FAIL n_fail=<n>`. Exit code 0 only when nothing FAILed; the install is done when you see `RESULT PASS`. Example ending:

```
PI_STATE device=<D> fw=1.7.0 next_seq=1864 ack_through=1863 max_seq=1863 settings_seq=1 settings_applied_seq=1 ota_state=- last_contact_utc=2026-11-26T06:15:22Z keyfp=<16hex> setfp=<16hex> k1fp=- k2fp=- ota_enabled=0
RESULT PASS
```

A fingerprint is the first 16 hex characters of the sha256 of the key (never the key). **Compare with the Mac, by eye:** in the firmware repo, `mac_check.sh` on the Mac prints the same `DEV`, `KEYFP`, `SETFP`, `K1FP`, `K2FP` and `SEQ0` values. They must match the Pi's, line for line. If any differs, the box and the Pi hold different keys or a different first seq: do not put the box on the pole; fix the Pi side (steps 5 and 6) or reflash, and ask. `K1FP` and `K2FP` are SKIP on the Pi, and that is expected: the Pi holds no OTA key (step 5d); the Mac prints them.

Not built: `BIND` and the ingest on 127.0.0.1:5001 (Task 11). The box posts to port 5000 today, so `BIND` is always SKIP. SKIP lines are fine; only FAIL matters.

| ID | PASS means | On FAIL |
|---|---|---|
| DEV | the device document is `protocol: "1.7"`, `status: "active"` (prints the id) | Spelling of `$D`, then step 6 (6c writes the document). |
| KEYFP | a usable key exists for the device (prints its fingerprint) | Step 5b: entry in `$ROOTSTOCK_SECRETS_DIR/device-keys.json`, 64 hex, `epoch` equal to `key_epoch` on the device document. |
| SETFP | `settings-key.pem` is a P-256 key (prints the fingerprint of its public point) | Step 5c; check `ROOTSTOCK_SECRETS_DIR` in `.env` and restart. If 5c was skipped, settings never work (reflash). |
| SETKEY-MODE | `settings-key.pem` has mode 600 | `chmod 600 <path printed>`. |
| K1FP, K2FP | an OTA public key is in the secrets folder (rare) | Normally SKIP on the Pi. Nothing to do. |
| SEQ0 | `seq_base` is a whole number 0 or more (prints `seq_base+1`, the box's first seq) | Step 6b/6c: set `seq_base = first seq - 1`. |
| LAST | the newest reading is under `--max-age-min` minutes old | Box offline or rejected: 9a (the `rejected` lines) and the Troubleshooting table. |
| OTA | OTA is off for this device (prints `0`) | Set `OTA_ENABLED=0` in `.env`, restart, run 7b (`settings ... set ota_enabled=0 --why provision`). If you are in an emergency (step 10) it is expected to be 1. |
| SVC | `agrisync-api` is active | `sudo systemctl restart agrisync-api; journalctl -u agrisync-api -n 50` (step 8). |
| SVC-DASH | `agrisync-dashboard` is active (SKIP if there is no such unit) | `sudo systemctl restart agrisync-dashboard; journalctl -u agrisync-dashboard -n 50`. |
| MONGO | container `mongo` runs and `/health/db` gives 200 | `docker start mongo` (step 1); `docker logs --tail 30 mongo`; check `MONGO_URI` in `.env`. |
| HEALTH | `/health` on `--api` gives 200 | Restart the API; check the port: `ss -ltnp \| grep 5000`. |
| V1 | the `--v1` URL gives 200 (SKIP without `--v1`) | The tunnel or proxy that serves the public URL. |
| BIND | always SKIP today (Task 11 not built) | Nothing. |
| SEQ | at least 2 readings in the last 2 h and at most 3 missing ranges / 64 missing seqs | Box not sending (9a), or a gap that should resend by itself; see `seq gaps` below. |
| ACKS | `ack_through` is within 32 of `max_seq` | A gap blocks acks: `$PY -m scripts.box_status --device $D` shows `missing`; wait for the resend (step 12 if after a restore). |
| PHOTO | a photo arrived in the last 24 h | Step 9d; the box takes a photo only on its schedule, so wait and rerun. Check `PHOTO_STORE_ROOT` and the disk. |
| SETTINGS | `settings_applied_seq` equals `settings_seq` (SKIP while under 2 h old) | Step 9c: key present with mode 600, box sending batches. |
| ALERTS | no open P1 alert | `$PY -m scripts.release alerts --device $D`; read it, fix the cause, then `resolve` (step 10). |
| KILL | SKIP when the kill switch is off; PASS means it is ON (no offers) | Informational. |
| FIELD | only appears as SKIP: a release is at stage `field` while `OTA_ENABLED=0` | Nothing is offered now; `OTA_ENABLED=1` would offer it at once. Retire it if unwanted (step 10). |
| OTA_STATE | the newest reading's `ota_state` is not `fail:...` or `rolled_back:...` | `$PY -m scripts.release alerts --device $D`; see step 10. Do not stage the release again. |

If Mongo itself cannot be read you also get `FAIL DB`: start the container and check `MONGO_URI`.

---

## 10. Emergency OTA procedure

Only for a fault that makes the box unusable in the field. The season image stays pinned and OTA stays off otherwise. It needs `scripts/settings.py` and `scripts/release.py`, which are in your commit (check at the top of this sheet).

**10a. Getting a signed release onto the Pi.** Signing is done on the **Mac only**, with the OTA private key from `~/agrisync-keys/` (`release_k1.pem` or `release_k2.pem`; never in the repo: `sign_release.py` refuses a key inside the repo). The image must be built **without secrets** (the device secret empty), be an ESP32 app image, and fit the update slot; both signing and publishing refuse it otherwise.

```bash
# on the Mac, in the repo
python3 scripts/sign_release.py --image <firmware.bin> --elf <firmware.elf> --fw <version, e.g. 1.7.1> \
  --min <lowest version allowed to take it> --seq <release seq> --expires-days <days> \
  --key ~/agrisync-keys/release_k1.pem \
  --header <firmware worktree>/firmware/synthetic_wifi/src/keys_pub.h --out ~/release-<version>/
```

`--header` must be the `keys_pub.h` that was flashed into the box. The script refuses the key unless its public half equals `RELEASE_PUB_K1` (or `K2`) in that file, so a release the box would reject is never written. It also refuses to run without `--header` (or `--pub`, for test keys only). `--key-id k1|k2` is optional (default `k1`; it must name the key you pass: `release_k1.pem` is `k1`, `release_k2.pem` is `k2`). `--out` must not exist or must be empty. What you should see: `signed <version>: sha256 <16 hex>... -> <folder>`; the folder holds `image.bin`, `manifest.kv`, `manifest.sig`, `firmware.elf` and `release.json`. Copy the whole folder to a **scratch folder** on the Pi (`scp -r`), then on the Pi:

```bash
cd "$APP"
$PY -m scripts.publish_firmware --release <scratch folder>
ls "${FIRMWARE_DIR:-$APP/data/firmware}"
$PY -m scripts.release list
```

What you should see: `installed <version> (sha256 <16 hex>...) at stage bench: move it on with scripts/release.py stage`; a folder named with the full 64-character sha256; and a `list` line `<12-hex sha>  <version>  bench  k1`. **The release lands at stage `bench`, which is never offered.** `publish_firmware.py --release` exits 1 with `refused: ...` if that release (same sha256) is already in the store: its stage, pin and history are never replaced. To change anything, sign a new build. Do this ahead of time, not during the emergency. All `release.py` commands below that take a sha need the **full 64-character** one (the folder name): `export REL=<that sha256>`.

**10b. The procedure.** The order matters: global switch first, then the per-device one, and back out in the reverse order. Run it from `$APP`.

```bash
cd "$APP"
# 1. Global switch on: edit .env so it says OTA_ENABLED=1, then restart
sudo systemctl restart agrisync-api
# 2. List open alerts on the box (an open P1 blocks every offer; see below, resolve only after judging)
$PY -m scripts.release alerts --device $D
# 3. Per-device switch on
$PY -m scripts.settings --device $D set ota_enabled=1 --why "emergency: <reason>"
# 4. Wait until applied seq equals signed seq (repeat every few minutes; the box must send a batch)
$PY -m scripts.settings --device $D show
# 5. Stage the release for the field
$PY -m scripts.release stage $REL field --why "emergency: <reason>"
# 6. Watch for the box to report ok:<version>
docker exec mongo mongosh --quiet agrisync --eval 'printjson(db.readings.find({device_id:"'"$D"'"},{seq:1,firmware:1,ota_state:1}).sort({seq:-1}).limit(3).toArray())'
journalctl -u agrisync-api -f
# 7. Per-device switch off
$PY -m scripts.settings --device $D set ota_enabled=0 --why "emergency over"
# 8. The last step: global switch off. Edit .env back to OTA_ENABLED=0, then restart
sudo systemctl restart agrisync-api
```

What you should see: in step 4, `show` prints `ota_enabled override: 1 (set)`, `global OTA_ENABLED: 1`, no `pending new seq` line, `signed seq` equal to `applied seq`, and a `values:` line containing `ota_enabled=1`. The `stage` command prints `<version> -> field` (it does not print a bench-skipped note on screen; the history records `bench skipped: no twin` when there is no twin device, which is expected). In step 6, `ota_state` on the newest readings reaches `ok:<version>` and `firmware` shows the new version after the box reboots into the new image; the unstaged `release list` does not show box state. If the box reports `fail:sig`, `fail:sha` or `rolled_back`, the server halts the release by itself (`release list` shows stage `halted`, and `release alerts` shows a P1): do not stage it again, tell the coordinator. The emergency is not over until step 8 is done.

**Why no offer appears.** The offer rides on the reply to a batch, and every condition must hold at that moment; otherwise there is simply no offer and nothing is logged (except the P1 line below). Check these before you suspect the code:
- It is between **09:00 and 16:00 IST**.
- The reading the box just sent says: battery **12.4 V or more**, power state **0**, signal **-93 dBm or better** (the Pi's `OTA_MIN_RSSI_DBM` can change that threshold), and it was **sampled within the last hour** (`sampled_at`). A box flushing a backlog of old readings gets no offer until a fresh one arrives.
- The box has not just installed an OTA (24 hours quiet after a `reset: ota` reading).
- The release is at stage `canary` or `field`, has not expired (`--expires-days` at signing), is newer than the firmware the box runs, and the box's firmware is not below the release's `--min`.
- The kill switch is off, and `OTA_ENABLED=1` is in the **running** API's environment (a changed `.env` needs the restart).
- The box's latest signed settings say `ota_enabled=1` and the device override is not 0 (step 4).
- No open **P1** alert for the box.

Do not hold a box to a time you cannot meet: if it is night, wait for 09:00.

**An open P1 blocks offers.** If step 2 lists a P1 for the box, read it (`reason` says what halted what). The API logs one INFO line an hour, `an open P1 alert is the only gate holding back an offer`, when that is the only gate that is closed. If you judge it a false trip or already dealt with, close it, saying why, and then go on with step 3:

```bash
$PY -m scripts.release resolve --device $D [--kind <kind>] --why "judged: <reason>"
```

`resolve` prints `resolved N alert(s) for <D>` and closes the open P1 and P2 alerts for that box (all of them, unless you pass `--kind`). A halt that fires again reopens the P1. Do not resolve a P1 you have not read.

**Bench reflash warning.** Cable-flashing an older image onto the box within 72 hours of an OTA install looks like a firmware regression to the server and may halt that release, unless the reset reason is `poweron`. Power-cycle the box after a bench reflash, and check `release alerts` afterwards.

**Offer to one box, once (`force-offer`).** For a box that the settings gate holds back:

```bash
$PY -m scripts.release force-offer $REL --device $D --once
```

It skips only the settings `ota_enabled` gate and the 24 hour install gate, for one offer to that box within one hour. `OTA_ENABLED=1` in `.env`, the kill switch, the window, battery, power, signal, fresh-reading and open-P1 gates all still apply, and the release must be at `canary` or `field`. It is not a way around the order above.

**Kill switch (stops all offers at once):**

```bash
$PY -m scripts.release kill
$PY -m scripts.release unkill    # to allow offers again later
```

`kill` prints `kill switch ON: N box settings set to ota_enabled=0`: it also writes `ota_enabled=0` into **every** 1.7 box's settings. `unkill` clears only the flag; the boxes stay at 0 until you run `settings set ota_enabled=1` again, so after a kill, run `unkill` before step 3 of the procedure. `release.py pin <sha>` / `unpin <sha>` mark the season image: a pinned release is never deleted and cannot be retired until unpinned.

**Withdraw a release.** To stop a release being offered or used for good:

```bash
$PY -m scripts.release stage <full 64-hex sha> retired --why "<reason>"
```

Stages are `bench canary field halted retired` (`src/box/ota.py` `STAGES`). `release list` shows only the first **12** characters of the sha, but `stage` needs the full **64** (the folder name under `$FIRMWARE_DIR`, or `ls "${FIRMWARE_DIR:-$APP/data/firmware}"`). A pinned release must be unpinned first. This only stops offers; it does not change a box that already took the release.

**Undoing a bad update.** OTA only ever offers a version **higher** than the one the box runs, so staging an older release back to `field` produces no offer. To undo an update, rebuild the previous code under a higher version number, sign it as a new release (10a), and take it through 10b. Meanwhile, `kill` stops further offers.

---

## 11. Rolling back the install

Use this if any step fails and you cannot fix it quickly. It returns the Pi to the state in step 1. Do the **targeted undo first**. A full database restore is the last resort.

**11a. Stop and put the code and environment back.**

```bash
cd "$APP"
sudo systemctl stop agrisync-api agrisync-dashboard
if [ -n "$BRANCH" ]; then git checkout "$BRANCH"; else git checkout --detach "$BEFORE"; fi
git log -1 --format='%H'        # must equal BEFORE from step 1c
if [ -d .venv-old ]; then rm -rf .venv && mv .venv-old .venv; else echo "no .venv-old: leave .venv as is"; fi
```

What you should see: the commit you wrote down in step 1c. If `BRANCH` and `BEFORE` are empty in this shell, take them from your notes. If the failure came before step 8, `.venv-new` may exist; leave it for the coordinator to look at. Never `git checkout -f` or `git reset` here: `data/field_log.csv` must not be discarded.

**11b. Undo exactly what step 6 did to the device document** (see 6d): `deleteOne` if it was created, or set `protocol` back if it was flipped:

```bash
docker exec mongo mongosh --quiet agrisync --eval 'printjson(db.devices.deleteOne({_id: "'"$D"'"}))'
```

or, if it existed before:

```bash
docker exec mongo mongosh --quiet agrisync --eval 'printjson(db.devices.updateOne({_id: "'"$D"'"}, {$set: {protocol: "<old value>"}, $unset: {key_id: "", key_epoch: "", seq_base: ""}}))'
```

**11c. The indexes** from step 4b are harmless to leave, as are the other things the new code added: extra fields on the device document (`ota_enabled`, `settings_*`), the collections `settings_log`, `photos`, `box_alerts`, `ota_control`, `ota_attempts`, the `data/photos` and `data/firmware` folders and the new `.env` lines. Leave them all. Drop the indexes only if the coordinator asks:

```bash
docker exec mongo mongosh --quiet agrisync --eval '
  db.readings.dropIndex("device_id_1_seq_1"); db.quarantine.dropIndex("device_id_1_seq_1");
  db.lost.dropIndex("device_id_1_from_1_through_1"); db.box_alerts.dropIndex("device_id_1_kind_1_day_1_seq_1");
  db.photos.dropIndex("captured_at_-1"); db.photos.dropIndex("bytes_1")'
```

**11d. Restart and check** as in step 8:

```bash
sudo systemctl daemon-reload
sudo systemctl start agrisync-api agrisync-dashboard
curl -fsS localhost:5000/health/db ; echo
journalctl -u agrisync-api -n 30 --no-pager
```

What you should see: healthy. The box's queued readings arrive within minutes.

**11e. Last resort: restore the dump.** Only if 11b and 11c did not give you back a good database. This **replaces** the live database with the dump from step 1a, so every **1.x reading written since the dump is lost** (plus anything the box sent). The copy of the dump you took to the Mac in step 1d is your safety net if the file on the Pi is damaged.

```bash
LATEST=$(ls -t ~/agrisync-backups/agrisync-*.archive.gz | head -1)
docker exec -i mongo mongorestore --archive --gzip --drop < "$LATEST"
```

`--drop` replaces only the collections that are in the dump, so `settings_log`, `photos` and `ota_*` made after the dump survive. If you will re-register a 1.7 device afterwards, ask the coordinator first whether to clear its old `settings_log` entries: the restored device document has lost its `settings_seq`, and a leftover entry for seq 1 would be offered to the box in place of a fresh one. Then go to step 12. If you also need the old code from the tarball (for example `git` is damaged), extract it beside the folder and compare before replacing anything:

```bash
mkdir -p ~/agrisync-restore && tar -xzf ~/agrisync-code-<stamp>.tar.gz -C ~/agrisync-restore
```

Remove `$APP/.venv-old` and the scratch restore folder only when the new install has been healthy for a week.

**Rollback in short (code, then data).** Code: `cd "$APP"; sudo systemctl stop agrisync-api agrisync-dashboard; git checkout --detach <previous full SHA>` (or `git checkout <branch>`), put `.venv-old` back as `.venv`, then `sudo systemctl start agrisync-api agrisync-dashboard` and `curl -fsS localhost:5000/health/db`. Data: only if needed, 11e (`mongorestore --archive --gzip --drop`). **Known caveat:** `--drop` leaves `settings_log` (and `photos`, `ota_*`) behind; see 11e before re-registering a device.

---

## 12. After a database restore: ask the box to resend

A restore puts the database back to the time of the dump. The box has already been told a higher `ack_through`, so it has dropped those readings from its queue; `resend_from` tells it to send them again.

**12a. Find N, the first seq the restored database lacks:**

```bash
cd "$APP"
$PY -m scripts.box_status --device $D
```

Use `max_seq + 1` from the restored database as `N`. If unsure, ask the coordinator before running the next command. A too-low `N` only makes the box resend what the Pi already has (duplicates are discarded); a too-high `N` leaves a gap.

**12b. Set the resend:**

```bash
$PY -m scripts.set_resend --device $D --from-seq N
```

What you should see: `<D>: resend_from=N, clears once ack_through >= <target>`. The target comes from the last `ack_through` in `acks.log` (the `ACKS_LOG` path from step 5a, outside the database on purpose so a restore cannot erase it). Exit codes: 1 no such device, 2 bad arguments, 3 `acks.log` could not be read. For exit 3, fix the path or permissions, or, if the log is gone, restore it from the copy you took off the Pi in step 1d, or pass the target yourself with `--target <last ack_through the box was told>` (the coordinator can give you that number). Take a fresh copy of `acks.log` off the Pi whenever you take a dump.

**12c. Know it cleared.** Run every few minutes:

```bash
$PY -m scripts.box_status --device $D
grep -E 'set_resend|clear_resend' "$APP/data/acks.log" | tail -3
```

What you should see: while it works, `resend_from` shows `N` and `ack_through` climbs. When done, `resend_from` shows `None`, `ack_through` is at or above the target, `missing` is `none`, and `acks.log` has a new `clear_resend` line for the device. If `ack_through` stops rising for a long time while `resend_from` stays set, the box no longer holds those readings: it declares them `lost` and the gap closes by itself, which `box_status` shows as `lost through` moving. Send the output to the coordinator if it still has not cleared after a few hours.

---

## 13. Troubleshooting

| Symptom | Likely cause | Fix |
|---|---|---|
| API does not start, or `Address already in use` / port 5000 busy | An old gunicorn or another program holds the port; or a bad `.env`/import error | `ss -ltnp \| grep 5000`; `sudo systemctl stop agrisync-api`, check again, then `sudo systemctl start agrisync-api`. Read `journalctl -u agrisync-api -n 80 --no-pager`. Do not kill processes you do not recognise: ask. Port comes from the unit (`--bind 0.0.0.0:5000`). |
| Mongo container down (`MONGO` FAIL, `No such container`) | Container stopped or has another name | `docker ps -a`; `docker start mongo`; `docker logs --tail 30 mongo`. Confirm the restart policy (step 8). |
| `/health/db` says `unreachable` or fails | Mongo down, or wrong `MONGO_URI` in `.env` | Start Mongo as above, check `MONGO_URI` in `$APP/.env`, `sudo systemctl restart agrisync-api`. |
| Box gets 401 | Read the `rejected POST ... (device <D>): <reason>` log line (9a): `no key for device` (key file, epoch, `ROOTSTOCK_SECRETS_DIR`), `signature mismatch` (box and Pi keys differ), `malformed X-Sig`, or `clock_skew`. `clock_skew` is only enforced when the box's newest reading says `tq: "synced"` (window +/-900 s); a box that is not synced is not checked, so a persistent skew means a synced box with a wrong clock | Fix the key per the reason (steps 5 and 6; key file edits need no restart, `.env` edits do). For `clock_skew`, a few at first contact are normal (the reply `Date` header lets the box correct itself); if they continue, tell the coordinator. Never retry a `signature mismatch` in a loop. |
| Seq gaps (`missing` in `box_status`) | Box is resending, or `seq_base` is wrong | Wait for the resend. If a range never closes, check `seq_base` (6b). After a restore use step 12. Do not edit the database. |
| No acks (`ack_through` not moving, `ACKS` FAIL) | A gap blocks the acks; or box not reaching the Pi; or `ACKS_LOG` unwritable (log stays empty while `ack_through` moves) | `$PY -m scripts.box_status --device $D`; see the row above; check `ACKS_LOG` path and owner (5a). |
| Settings not applied (`SETTINGS` FAIL) | `settings-key.pem` missing or not mode 600, or the box is not sending batches | 9c: `settings show` and `box_status`; `ls -l ~/agrisync-secrets`; `chmod 600`. If the key was skipped in 5c, only a reflash fixes it. |
| No photo (`PHOTO` FAIL) | Box has not sent one yet; refusal (`400`, `413`, `507 photo quota full`, `500 storage`); wrong store folder | 9d: grep the journal for `POST /api/v1/photos` and `photo from`; free disk or raise `PHOTO_QUOTA_GB`; make the store writable by the service user. |
| `pi_check` FAIL lines | See the table in "Final step: pi_check": each ID has its fix | Fix the first FAIL, rerun `bash tools/pi_check.sh --device "$D"`. |
| Disk full | Photo store (up to `PHOTO_QUOTA_GB`, default 20), backups, Docker logs, journal | `df -h "$APP/data" /`; `du -sh "$APP/data"/* ~/agrisync-backups`; delete old dumps only after copying one off the Pi (1d); `sudo journalctl --vacuum-size=200M`. Do not delete `data/field_log.csv`, `acks.log` or anything under `data/photos` or `data/firmware` by hand: ask. |
| No OTA offer appears | One of the gates is closed | Go through the list "Why no offer appears" in step 10. |

---

## 14. Logs: where to look

- **API:** `journalctl -u agrisync-api -n 80 --no-pager` (last lines), `journalctl -u agrisync-api -f` (live; Ctrl-C stops), `journalctl -u agrisync-api --since '10 min ago'` (or `--since today`). The unit writes gunicorn access and error logs to the journal (`SyslogIdentifier=agrisync-api`); there is no log file for it. The dashboard is `-u agrisync-dashboard`, and likewise `agrisync-watchdog` and `agrisync-feeds`.
- **Mongo:** `docker logs --tail 50 mongo` (add `-f` to follow, `--since 10m`).
- **App files that exist:** `$APP/data/acks.log` (the `ACKS_LOG` path: ack, set_resend and clear_resend events, one JSON per line); `$APP/data/field_log.csv` (the field notebook; never discard); `~/agrisync-backup.log` only if you put the cron line from `scripts/backup_mongo.sh` in place.
- **Photos:** 1.7 photos live under `<PHOTO_STORE_ROOT>/photos/sha256/<aa>/<sha>.jpg`; by default `$APP/data/photos/...`. A 1.x box's photos go to `PHOTO_DIR` (`canopy/`).
- Useful phrases to grep in the API log: `rejected POST`, `photo stored`, `photo from`, `mongo indexes ready`, `an open P1 alert is the only gate`.

---

## 15. Known issues (deferred)

- **CONFIRM BEFORE INSTALL:** the bench-flashed 1.7 must carry the REAL `keys_pub.h` made from `~/agrisync-keys`. Check it in the firmware repo with `tools/keys.py check` (step 5c). The `keys_pub.h` at firmware HEAD is TEST keys (and `protocol/1.7/keys/` public keys are test-only too, with private halves in the repo): if the box has those, reflash at the bench before install.
- The photo GET query (name, aec, agc and so on) is not signed (M6); deferred to firmware 1.8.
- The Task 11 ingest split onto 127.0.0.1:5001 is not built; the box posts to :5000 (`BIND` is SKIP).
- Rolling back by staging an older release cannot work: offers must be strictly newer. Re-sign the old code under a higher version (step 10).
- The firmware e2e simulator's steady scenario fails the CNTP check under `--no-ctl`. This is a simulator clock artifact, not a server bug.
- **Done (26 Nov, reviewed and approved):**
  - I1: the single-reading route refuses 1.7 ids.
  - M1: GETs use the verified device id.
  - M2: deep JSON gets 400/401, not 500.
  - M3: a release key must be k1 or k2.
  - M4: sign_release checks min, seq and the key against firmware `keys_pub.h` via `--header`.
  - M5: one `OTA_ENABLED` default, which is 0.
  - pi_check.sh is in place.
- **Open (OTA only, harmless while OTA is off):**
  - `sign_release.sign()` called as a Python library without `pub`/`header` still checks against the repo TEST pubkey. Always use the command line, which refuses to run without `--header`.
  - The regression scan ignores readings with no integer `seq`. Ingest always stores one today.
- OTA server polish and minor review items are deferred. OTA stays off for the season (`ota_enabled=0`) unless there is an emergency.
