"""Read-only health check of the Pi after an install. Run it with tools/pi_check.sh:

    bash tools/pi_check.sh --device <D> [--api http://127.0.0.1:5000] [--v1 URL] [--max-age-min 60]

Output, one line each:  PASS|FAIL|SKIP <ID> <text>   (a FAIL ends with ` -- fix: <hint>`). Exit 0 when nothing FAILed.
DEV, KEYFP, SETFP, K1FP, K2FP, SEQ0, LAST and OTA print the same values as the box-side mac_check.sh.
A PI_STATE line (for mac_check.sh) and `RESULT PASS` or `RESULT FAIL n_fail=<n>` end the output.
A fingerprint is the first 16 hex chars of sha256. It never writes to Mongo, files or services, and never
prints a key.
"""
import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import urllib.request
from datetime import datetime, timedelta, timezone
from pathlib import Path
from urllib.parse import urlparse

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from scripts.box_status import status

BATCH = 32                              # readings a box sends in one batch (src/box/ingest.py MAX_BATCH)
SEQ_WINDOW = timedelta(hours=2)
PHOTO_WINDOW = timedelta(hours=24)
SETTINGS_LAG = timedelta(hours=2)
SMALL_GAPS = (3, 64)                    # at most 3 missing ranges, 64 seqs in all, counts as small
BAD_OTA = re.compile(r"^(fail:|rolled_back:)")


def _aware(t):
    return t.replace(tzinfo=timezone.utc) if t is not None and t.tzinfo is None else t


def _iso(t):
    return _aware(t).strftime("%Y-%m-%dT%H:%M:%SZ") if t else "-"


# ---------------------------------------------------------------- probes (shell and network; injectable)

class Probes:
    def unit(self, name):
        """'active', 'inactive', 'not-found', ... or None when systemctl does not exist here."""
        try:
            r = subprocess.run(["systemctl", "is-active", name], capture_output=True, text=True, timeout=10)
        except (OSError, subprocess.SubprocessError):
            return None
        return (r.stdout.strip() or r.stderr.strip() or "unknown")

    def unit_exists(self, name):
        try:
            r = subprocess.run(["systemctl", "cat", name], capture_output=True, text=True, timeout=10)
        except (OSError, subprocess.SubprocessError):
            return False
        return r.returncode == 0

    def container_running(self, name):
        """True / False, or None when docker cannot be asked."""
        try:
            r = subprocess.run(["docker", "inspect", "-f", "{{.State.Running}}", name],
                               capture_output=True, text=True, timeout=15)
        except (OSError, subprocess.SubprocessError):
            return None
        if r.returncode != 0:
            return False if "No such" in r.stderr else None
        return r.stdout.strip() == "true"

    def http(self, url):
        """(status code, body text) or (None, error text)."""
        try:
            with urllib.request.urlopen(url, timeout=8) as resp:  # nosec B310 (operator-given http URL)
                return resp.status, resp.read(2000).decode("utf-8", "replace")
        except urllib.error.HTTPError as exc:
            return exc.code, ""
        except Exception as exc:  # noqa: BLE001
            return None, str(exc)


# ---------------------------------------------------------------- the checks

class Report:
    def __init__(self):
        self.lines, self.fails = [], 0
        self.state = {}                          # values for the PI_STATE line

    def ok(self, cid, text):
        self.lines.append(f"PASS {cid} {text}")

    def skip(self, cid, text):
        self.lines.append(f"SKIP {cid} {text}")

    def bad(self, cid, text, fix):
        self.fails += 1
        self.lines.append(f"FAIL {cid} {text} -- fix: {fix}")


def fp(data: bytes) -> str:
    """Fingerprint: first 16 hex chars of sha256."""
    return hashlib.sha256(data).hexdigest()[:16]


def _point(pem: bytes) -> bytes:
    """The 65-byte uncompressed P-256 public point (0x04||X||Y) of a PEM private or public key."""
    from cryptography.hazmat.primitives import serialization as ser
    try:
        key = ser.load_pem_private_key(pem, password=None).public_key()
    except (ValueError, TypeError):
        key = ser.load_pem_public_key(pem)
    return key.public_bytes(ser.Encoding.X962, ser.PublicFormat.UncompressedPoint)


def _secrets_dir():
    from src.box import devices
    path = devices._secrets_path()
    return path.parent if path else None


def _check_shell(rep, probes, api, v1):
    st = probes.unit("agrisync-api")
    if st == "active":
        rep.ok("SVC", "agrisync-api active")
    else:
        rep.bad("SVC", f"agrisync-api is {st or 'not checkable here (no systemctl)'}",
                "sudo systemctl restart agrisync-api; journalctl -u agrisync-api -n 50 (PI_INSTALL step 8)")
    st = probes.unit("agrisync-dashboard")
    if st == "active":
        rep.ok("SVC-DASH", "agrisync-dashboard active")
    elif st is None or not probes.unit_exists("agrisync-dashboard"):
        rep.skip("SVC-DASH", "no agrisync-dashboard unit here (fine if you do not use it)")
    else:
        rep.bad("SVC-DASH", f"agrisync-dashboard is {st}",
                "sudo systemctl restart agrisync-dashboard; journalctl -u agrisync-dashboard -n 50")
    running = probes.container_running("mongo")
    code, body = probes.http(api.rstrip("/") + "/health/db")
    if running is False:
        rep.bad("MONGO", "docker container 'mongo' is not running", "docker start mongo (PI_INSTALL step 1)")
    elif running is None:
        rep.bad("MONGO", "cannot ask docker about container 'mongo'",
                "run as a user that may use docker, or check: sudo docker ps | grep mongo")
    elif code == 200:
        rep.ok("MONGO", "container mongo running, /health/db 200")
    else:
        rep.bad("MONGO", f"container runs but /health/db gave {code or body[:80]}",
                f"curl -s {api}/health/db; docker logs --tail 30 mongo; check MONGO_URI in $APP/.env")
    code, body = probes.http(api.rstrip("/") + "/health")
    if code == 200:
        rep.ok("HEALTH", f"{api}/health 200")
    else:
        rep.bad("HEALTH", f"{api}/health gave {code or body[:80]}",
                "sudo systemctl restart agrisync-api; check the port: ss -ltnp | grep -E '5000|5001'")
    if v1:
        code, body = probes.http(v1)
        if code == 200:
            rep.ok("V1", f"{v1} 200")
        else:
            rep.bad("V1", f"{v1} gave {code or body[:80]}", "check the tunnel/proxy that serves the public URL")
    else:
        rep.skip("V1", "no --v1 URL given")
    port = urlparse(api).port or 80
    rep.skip("BIND", f"checked port {port}; the box posts to 5000 today, to 5001 after Task 11")


def _check_identity(rep, dev, device):
    from src.box import devices, settings
    if dev.get("protocol") == "1.7" and dev.get("status") == "active":
        rep.ok("DEV", device)
    else:
        rep.bad("DEV", f"{device} protocol={dev.get('protocol')!r} status={dev.get('status')!r}",
                "register it as 1.7 and active: PI_INSTALL step 6")
    entry = devices._load_file().get(device)
    key_hex = entry.get("key_hex") if isinstance(entry, dict) else None
    if devices.key_for(device) is not None and isinstance(key_hex, str):
        rep.state["keyfp"] = fp(key_hex.encode("ascii"))
        rep.ok("KEYFP", rep.state["keyfp"])
    else:
        rep.bad("KEYFP", "no usable key for this device (file, epoch, length, or device not active 1.7)",
                "PI_INSTALL step 6: put the device in $ROOTSTOCK_SECRETS_DIR/device-keys.json with the epoch on its device document")
    path = settings._key_path()
    try:
        mode = os.stat(path).st_mode & 0o777 if path else None
        point = _point(path.read_bytes()) if path else None
    except (OSError, ValueError):
        mode = point = None
    if point is None:
        rep.bad("SETFP", "settings key missing or not a P-256 key (is ROOTSTOCK_SECRETS_DIR set in .env?)",
                "PI_INSTALL step 6: put settings-key.pem in the secrets folder")
    else:
        rep.state["setfp"] = fp(point)
        rep.ok("SETFP", rep.state["setfp"])
        if mode != 0o600:
            rep.bad("SETKEY-MODE", f"settings-key.pem has mode {mode:03o}, must be 600", f"chmod 600 {path}")
        else:
            rep.ok("SETKEY-MODE", "settings-key.pem mode 600")
    base = _secrets_dir()
    for n in (1, 2):
        pem = None
        for name in (f"ota-k{n}.pub.pem", f"ota-k{n}.pem"):
            if base and (base / name).is_file():
                pem = base / name
                break
        try:
            point = _point(pem.read_bytes()) if pem else None
        except (OSError, ValueError):
            point = None
        if point is None:
            rep.skip(f"K{n}FP", "the Pi holds no release key k%d" % n)
        else:
            rep.state[f"k{n}fp"] = fp(point)
            rep.ok(f"K{n}FP", rep.state[f"k{n}fp"])
    sb = dev.get("seq_base")
    if isinstance(sb, int) and not isinstance(sb, bool) and sb >= 0:
        rep.ok("SEQ0", str(sb + 1))
    else:
        rep.bad("SEQ0", f"seq_base is {sb!r}, must be a whole number 0 or more",
                "PI_INSTALL step 6: set seq_base = PROV_SEQ0 - 1 on the device document")


def _check_flow(rep, db, device, st, now, max_age_min):
    newest = db.readings.find_one({"device_id": device}, sort=[("received_at", -1)])
    at = _aware(newest.get("received_at")) if newest else None
    if at is None:
        rep.bad("LAST", "no reading from this device yet",
                "check the box has power and signal; PI_INSTALL step 9a (access log lines for the device)")
    else:
        age = max(0, int((now - at).total_seconds() // 60))
        text = f"{age} min fw={st['firmware'] or '-'}"
        if age < max_age_min:
            rep.ok("LAST", text)
        else:
            rep.bad("LAST", text, "box offline or its posts are rejected: PI_INSTALL step 9a (look at the 'rejected' lines)")
    recent = list(db.readings.find({"device_id": device, "received_at": {"$gte": now - SEQ_WINDOW},
                                    "seq": {"$gt": 0}}, {"seq": 1}).sort("seq", 1))
    gaps = st["missing"]
    total = sum(b - a + 1 for a, b in gaps)
    if len(recent) < 2 or recent[-1]["seq"] <= recent[0]["seq"]:
        rep.bad("SEQ", f"fewer than 2 readings in the last 2 h (max_seq={st['max_seq']})",
                "box not sending: PI_INSTALL step 9a; check the box's serial log for post errors")
    elif len(gaps) > SMALL_GAPS[0] or total > SMALL_GAPS[1]:
        rep.bad("SEQ", f"seq {recent[0]['seq']}..{recent[-1]['seq']} but {total} seqs missing: {gaps}",
                "the box should resend by itself; if not, PI_INSTALL (set_resend) or scripts.recover_buffer")
    else:
        rep.ok("SEQ", f"seq {recent[0]['seq']}..{recent[-1]['seq']} in 2 h" + (f", small gaps {gaps}" if gaps else ""))
    behind = st["max_seq"] - st["ack_through"]
    text = f"ack_through={st['ack_through']} max_seq={st['max_seq']}"
    if behind <= BATCH:
        rep.ok("ACKS", text)
    else:
        rep.bad("ACKS", f"{text}, {behind} behind (limit {BATCH})",
                "a gap blocks the acks: python -m scripts.box_status --device D shows 'missing'; wait for the resend")
    photo = db.photos.find_one({"device_id": device, "received_at": {"$gte": now - PHOTO_WINDOW}})
    if photo:
        rep.ok("PHOTO", f"photo received {_iso(photo['received_at'])}")
    else:
        rep.bad("PHOTO", "no photo in the last 24 h",
                "PI_INSTALL step 9d: let the box send one; check camera/photo log lines ('photo stored:') and PHOTO_STORE_ROOT")


def _check_settings(rep, db, device, st, now):
    seq, applied = st["settings_seq"], st["settings_applied_seq"]
    if seq is None:
        rep.bad("SETTINGS", "no signed settings yet (settings_seq not set)",
                "the first batch reply signs them; check SETFP above and PI_INSTALL step 9c")
    elif applied == seq:
        rep.ok("SETTINGS", f"settings_seq={seq} applied")
    else:
        last = db.settings_log.find_one({"device_id": device}, sort=[("seq", -1)])
        signed = _aware(last.get("signed_at")) if last else None
        if signed and now - signed > SETTINGS_LAG:
            rep.bad("SETTINGS", f"applied={applied} lags settings_seq={seq} for over 2 h (signed {_iso(signed)})",
                    "box is not applying: PI_INSTALL step 9c; check the box's set_seq")
        else:
            rep.skip("SETTINGS", f"pending: applied={applied}, signed={seq}, under 2 h old")


def _check_ota(rep, db, device, newest):
    from src.box import ota
    from src.config import ota_enabled_global
    if ota.open_p1(db, device):
        rep.bad("ALERTS", "an unresolved P1 alert is open",
                f"python -m scripts.release alerts --device {device}; read it, fix the cause, then `resolve`")
    else:
        rep.ok("ALERTS", "no unresolved P1 alert")
    dev = db.devices.find_one({"_id": device}) or {}
    override = dev.get("ota_enabled", 1)         # a missing override counts as 1, as the settings body does
    on = int(ota_enabled_global() and override not in (0, False, None))
    rep.state["ota_enabled"] = on
    if on == 0:
        rep.ok("OTA", "0")
    else:
        rep.bad("OTA", "1", f"in season it must be 0: set OTA_ENABLED=0 in $APP/.env and `python -m scripts.settings --device {device} set ota_enabled=0 --why provision` (PI_INSTALL step 7b)")
    rep.ok("KILL", "kill switch ON (no offers)") if ota.kill_active(db) else rep.skip("KILL", "kill switch off")
    if not ota_enabled_global():
        try:
            field = [r["fw"] for r in ota.list_releases() if r.get("stage") == "field"]
        except Exception:  # noqa: BLE001  a bad firmware folder must not stop the check
            field = []
        if field:
            rep.skip("FIELD", f"release(s) {field} at stage field but OTA_ENABLED=0: nothing offered; OTA_ENABLED=1 would offer them at once")
    state = (newest or {}).get("ota_state")
    if isinstance(state, str) and BAD_OTA.match(state):
        rep.bad("OTA_STATE", state, "run release alerts; see PI_INSTALL 10")
    else:
        rep.ok("OTA_STATE", state or "-")


def _finish(rep, device):
    st = rep.state
    keys = ("fw", "next_seq", "ack_through", "max_seq", "settings_seq", "settings_applied_seq", "ota_state",
            "last_contact_utc", "keyfp", "setfp", "k1fp", "k2fp", "ota_enabled")
    vals = " ".join(f"{k}={'-' if st.get(k) in (None, '') else st[k]}" for k in keys)
    rep.lines.append(f"PI_STATE device={device} {vals}")
    rep.lines.append("RESULT PASS" if rep.fails == 0 else f"RESULT FAIL n_fail={rep.fails}")
    return rep.lines, rep.fails


def run_checks(db, device, *, api="http://127.0.0.1:5000", v1=None, max_age_min=60, probes=None, now=None):
    """Returns (output lines ending in PI_STATE and RESULT, number of FAILs). Writes nothing anywhere."""
    probes = probes or Probes()
    now = now or datetime.now(timezone.utc)
    rep = Report()
    _check_shell(rep, probes, api, v1)
    try:
        dev = db.devices.find_one({"_id": device})
    except Exception as exc:  # noqa: BLE001
        rep.bad("DB", f"cannot read Mongo: {type(exc).__name__}", "start the mongo container; check MONGO_URI in $APP/.env")
        return _finish(rep, device)
    if dev is None:
        rep.bad("DEV", f"no device document for {device}", "check the id spelling; register it: PI_INSTALL step 6")
        return _finish(rep, device)
    from src import db as db_module
    db_module._db = db
    _check_identity(rep, dev, device)
    st = status(db, device, now)
    newest = db.readings.find_one({"device_id": device}, sort=[("received_at", -1)]) or {}
    at = _aware(newest.get("received_at"))
    rep.state.update({k: st[k] for k in ("next_seq", "ack_through", "max_seq", "settings_seq", "settings_applied_seq")})
    rep.state.update(fw=newest.get("firmware"), ota_state=newest.get("ota_state"), last_contact_utc=_iso(at) if at else None)
    _check_flow(rep, db, device, st, now, max_age_min)
    _check_settings(rep, db, device, st, now)
    _check_ota(rep, db, device, newest)
    return _finish(rep, device)


def main(argv=None, probes=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--device", required=True)
    ap.add_argument("--api", default="http://127.0.0.1:5000")
    ap.add_argument("--v1")
    ap.add_argument("--max-age-min", type=int, default=60)
    args = ap.parse_args(argv)
    from pymongo import MongoClient

    from src.config import Config
    db = MongoClient(Config.MONGO_URI, serverSelectionTimeoutMS=3000).get_default_database()
    lines, fails = run_checks(db, args.device, api=args.api, v1=args.v1, max_age_min=args.max_age_min, probes=probes)
    print("\n".join(lines))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
