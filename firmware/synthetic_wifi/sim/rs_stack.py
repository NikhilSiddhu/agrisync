"""A private instance of Rootstock's REAL box code on a fake clock, with the mock's /_ control routes.

Why: the 5001 stack uses the real clock and has no /_ endpoints, so a scenario that needs hours of simulated
time (an OTA install, a trial, a rollback) cannot be driven against it. This module imports Rootstock's own
create_app() (src/box/*, src/api/*, the real HMAC checks, the real settings signer, the real OTA offer gates)
and puts only two things around it: a settable clock (time.time and the `datetime` that src.* modules use) and
the control routes below. Nothing in the Rootstock tree is edited; it runs from RS_ROOTSTOCK as a library.

Run (env, see sim/run_e2e.sh):  gunicorn -w 1 -b 127.0.0.1:PORT --chdir <this dir> rs_stack:app
  RS_ROOTSTOCK   path of a Rootstock checkout (read only)
  RS_ROOT        scratch dir this stack owns (secrets, firmware store, photos, acks log)
  RS_MONGO       mongodb URI with a SCRATCH database name (it is dropped on /_reset)
  RS_DEVICE      device id;  RS_HMAC_FILE  its hex key;  RS_SETTINGS_KEY  the PEM the server signs settings with
  RS_DIST        dir with manifest-X.txt and firmware-X.signed.bin (sim/mkdist.py), for /_release
  RS_QUIET_HOURS Rootstock's 24 h "installed recently" quiet period (src/box/ota.INSTALL_QUIET); default 24
  RS_REOPEN      1 (default): when the server halts a release (fail:sig, fail:sha, rolled_back, probation) the
                 halt, its P1 alert and its history are real, then the release is put back to canary and the
                 alert resolved, so the BOX's own refusal can be tested on the next offer. 0: leave it halted.

Control routes (same shape as tools/mock_server.py). Anything this stack cannot do answers 501
{"error": "unsupported", "control": "<what was asked>"}; the simulator prints it and exits 78, never a SKIP.
  /_time?now=EPOCH|real   /_reset   /_state   /_release?v=X.Y.Z|none   /_settings?k=v&...
  /_fault?mode=ok|500|clock_skew|badsig_settings|bad_image
"""
import base64
import datetime as _dt
import json
import os
import re
import shutil
import sys
import tempfile
import time
from pathlib import Path
from urllib.parse import parse_qs

RS = os.environ["RS_ROOTSTOCK"]
ROOT = Path(os.environ["RS_ROOT"])
DEVICE = os.environ["RS_DEVICE"]
DIST = Path(os.environ["RS_DIST"]) if os.environ.get("RS_DIST") else None
for sub in ("secrets", "firmware", "photos", "release-tmp"):
    (ROOT / sub).mkdir(parents=True, exist_ok=True)
sys.dont_write_bytecode = True
sys.path.insert(0, RS)

os.environ.update({
    "MONGO_URI": os.environ["RS_MONGO"], "ROOTSTOCK_SECRETS_DIR": str(ROOT / "secrets"),
    "FIRMWARE_DIR": str(ROOT / "firmware"), "PHOTO_DIR": str(ROOT / "photos"), "ACKS_LOG": str(ROOT / "acks.log"),
    "OTA_ENABLED": "1", "DEVICE_API_KEY": "", "DEVICE_HMAC_SECRET": "TEST-ONLY-e2e-legacy-secret"})

# ---------------------------------------------------------------- clock
_real_time = time.time
FIXED = None        # epoch seconds, or None for the real clock


def _now():
    return float(FIXED) if FIXED is not None else _real_time()


time.time = _now

from main.app import create_app          # noqa: E402  (after the environment and the clock are set)
from src.box import ota, settings as box_settings   # noqa: E402
from src.db import ensure_box_indexes, get_db        # noqa: E402
from tools.local.keys import EPOCH                   # noqa: E402

_REAL_DT = _dt.datetime


class _Meta(type):
    def __instancecheck__(cls, obj):
        return isinstance(obj, _REAL_DT)


class FakeDT(_REAL_DT, metaclass=_Meta):
    @classmethod
    def now(cls, tz=None):
        return _REAL_DT.fromtimestamp(_now(), tz)


flask_app = create_app()
for _name, _mod in list(sys.modules.items()):
    if _name.split(".")[0] in ("src", "main") and getattr(_mod, "datetime", None) is _REAL_DT:
        _mod.datetime = FakeDT

if os.environ.get("RS_QUIET_HOURS"):
    ota.INSTALL_QUIET = _dt.timedelta(hours=float(os.environ["RS_QUIET_HOURS"]))

# ---------------------------------------------------------------- state this stack adds
FAULT = "ok"
OVERRIDES = {}          # settings values other than ota_enabled that /_settings set (a policy override)
CHUNK = {"count": 0, "last_off": None, "versions": {}}
HALTS = []
REOPEN = os.environ.get("RS_REOPEN", "1") != "0"

_orig_policy = box_settings.policy


def _policy(latest, battery_3d, now, overrides):
    values = _orig_policy(latest, battery_3d, now, overrides)
    spec = box_settings.registry.settings_spec()
    for k, v in OVERRIDES.items():
        values[k] = box_settings._clamp(k, v, spec)
    return values


box_settings.policy = _policy

_orig_halt = ota.halt


def _resolve_alerts(db, by, why, now):
    db.box_alerts.update_many({"severity": {"$in": ["P1", "P2"]}, "resolved": {"$ne": True}},
                              {"$set": {"resolved": True, "resolved_by": by, "resolved_at": now, "resolved_why": why}})


def _halt(db, rel, device_id, why, now, **kw):
    was = ota.get_release(rel["sha256"])
    _orig_halt(db, rel, device_id, why, now, **kw)
    if was is not None and was["stage"] not in ("halted", "retired"):
        HALTS.append({"fw": rel["fw"], "why": str(why)[:120], "device": device_id})
        if REOPEN:
            ota.set_stage(rel["sha256"], "canary", by="rs_stack", why="reopened to test the box's own refusal",
                          now=now, db=db)
            _resolve_alerts(db, "rs_stack", "reopen", now)


ota.halt = _halt


# ---------------------------------------------------------------- stack provisioning
def provision():
    hexkey = Path(os.environ["RS_HMAC_FILE"]).read_text().strip()
    sec = ROOT / "secrets"
    (sec / "device-keys.json").write_text(json.dumps({DEVICE: {"epoch": EPOCH, "key_hex": hexkey}}))
    shutil.copyfile(os.environ["RS_SETTINGS_KEY"], sec / "settings-key.pem")
    for p in (sec / "device-keys.json", sec / "settings-key.pem"):
        os.chmod(p, 0o600)
    db = get_db()
    ensure_box_indexes(db)
    db.devices.update_one({"_id": DEVICE}, {"$set": {"protocol": "1.7", "key_epoch": EPOCH, "status": "active",
                                                     "seq_base": 0}}, upsert=True)


def reset():
    global FAULT
    db = get_db()
    db.client.drop_database(db.name)
    fw = ROOT / "firmware"
    for child in fw.iterdir():
        shutil.rmtree(child, ignore_errors=True) if child.is_dir() else child.unlink()
    FAULT = "ok"
    OVERRIDES.clear()
    HALTS.clear()
    CHUNK.update({"count": 0, "last_off": None, "versions": {}})
    box_settings._last_logged.clear()
    getattr(ota, "_P1_LOGGED", {}).clear()
    provision()


# ---------------------------------------------------------------- control routes
def _json(start, status, doc):
    body = json.dumps(doc).encode()
    start(status, [("Content-Type", "application/json"), ("Content-Length", str(len(body)))])
    return [body]


def _unsupported(start, what):
    return _json(start, "501 Not Implemented", {"error": "unsupported", "control": what})


def state():
    db = get_db()
    dev = db.devices.find_one({"_id": DEVICE}) or {}
    out = {}
    rows = list(db.readings.find({"device_id": DEVICE, "seq": {"$type": ["int", "long"]}},
                                 {"seq": 1, "ota_state": 1, "set_seq": 1}).sort("seq", 1))
    if dev:
        log, prev = [], None
        for r in rows:
            if "ota_state" in r and r["ota_state"] != prev:
                prev = r["ota_state"]
                log.append([r["seq"], prev])
        out[DEVICE] = {"ack_through": dev.get("ack_through", -1), "lost_count": dev.get("lost_count", 0),
                       "stored": len(rows), "quarantined": db.quarantine.count_documents({"device_id": DEVICE}),
                       "ota_log": log[-200:], "chunk_gets": dict(CHUNK),
                       "settings_applied_seq": dev.get("settings_applied_seq", 0)}
        if rows:
            out[DEVICE]["last"] = {k: rows[-1][k] for k in ("seq", "ota_state", "set_seq") if k in rows[-1]}
    live = [r for r in ota.list_releases() if r["stage"] in ota.OFFERED_STAGES]
    return {"release": {"fw": live[-1]["fw"]} if live else None, "fault": FAULT, "now": int(_now()),
            "settings_seq": dev.get("settings_seq", 0), "devices": out, "halts": list(HALTS),
            "releases": {r["fw"]: r["stage"] for r in ota.list_releases()},
            "open_alerts": db.box_alerts.count_documents({"resolved": {"$ne": True}, "severity": {"$in": ["P1", "P2"]}})}


_RELEASE_V = re.compile(r"[0-9]{1,4}\.[0-9]{1,4}\.[0-9]{1,4}")


def release(start, v):
    db = get_db()
    now = _REAL_DT.fromtimestamp(_now(), _dt.timezone.utc)
    if DIST is None:
        return _json(start, "400 Bad Request", {"error": "no_dist"})
    live = [r for r in ota.list_releases() if r["stage"] in ota.OFFERED_STAGES]
    if v == "none":
        for r in live:
            ota.set_stage(r["sha256"], "retired", by="rs_stack", why="withdrawn", now=now, db=db)
        return _json(start, "200 OK", {"release": None, "seq": None, "sha256": None})
    if not _RELEASE_V.fullmatch(v):
        return _json(start, "400 Bad Request", {"error": "bad_version"})
    try:
        man = (DIST / f"manifest-{v}.txt").read_text().splitlines()
        image = (DIST / f"firmware-{v}.signed.bin").read_bytes()
        fields = dict(p.split("=", 1) for p in man[0].split(";"))
        sha = fields["sha256"]
    except (OSError, IndexError, KeyError, ValueError):
        return _json(start, "400 Bad Request", {"error": "release_unreadable"})
    if ota.get_release(sha) is None:
        tmp = Path(tempfile.mkdtemp(prefix="rel-", dir=ROOT / "release-tmp"))
        (tmp / "image.bin").write_bytes(image)
        (tmp / "manifest.kv").write_text(man[0])
        (tmp / "manifest.sig").write_text(man[1])
        (tmp / "release.json").write_text(json.dumps({"fw": fields["fw"], "fw_num": ota.fw_num(fields["fw"]),
                                                      "sha256": sha, "stage": "bench", "key": "k1", "history": []}))
        try:
            ota.install_release(tmp, by="rs_stack", now=now)
        except ValueError as exc:
            return _json(start, "400 Bad Request", {"error": "release_refused", "why": str(exc)[:200]})
    for r in live:
        if r["sha256"] != sha:
            ota.set_stage(r["sha256"], "retired", by="rs_stack", why="superseded", now=now, db=db)
    ota.set_stage(sha, "canary", by="rs_stack", why="e2e release", now=now, db=db)
    _resolve_alerts(db, "rs_stack", "new release", now)     # the operator's `release.py resolve`
    return _json(start, "200 OK", {"release": fields["fw"], "seq": int(fields["seq"]), "sha256": sha})


def settings_ctl(start, q):
    force = q.pop("force", [""])[0] == "1"
    if force:
        return _unsupported(start, "/_settings force=1 (Rootstock refuses to sign out-of-bounds values)")
    db = get_db()
    known = set(box_settings.registry.settings_order()) - {"seq"}
    if any(k not in known for k in q):
        return _json(start, "400 Bad Request", {"error": "unknown_key"})
    upd = {"settings_force": True}
    for k, v in q.items():
        try:
            val = int(v[0])
        except ValueError:
            return _json(start, "400 Bad Request", {"error": "bad_value"})
        if k == "ota_enabled":
            upd["ota_enabled"] = val
        else:
            OVERRIDES[k] = val
    db.devices.update_one({"_id": DEVICE}, {"$set": upd, "$push": {"settings_reasons": "e2e /_settings"}})
    dev = db.devices.find_one({"_id": DEVICE}) or {}
    return _json(start, "200 OK", {"seq": (dev.get("settings_seq") or 0) + 1})


def control(environ, start):
    global FAULT, FIXED
    path = environ["PATH_INFO"]
    q = parse_qs(environ.get("QUERY_STRING", ""), keep_blank_values=True)
    if path == "/_time":
        v = (q.get("now") or [""])[0]
        if v == "real":
            FIXED = None
        elif v.isdigit():
            FIXED = int(v)
        else:
            return _json(start, "400 Bad Request", {"error": "bad_now"})
        return _json(start, "200 OK", {"now": int(_now())})
    if path == "/_fault":
        mode = (q.get("mode") or [""])[0]
        if mode in ("ok", "500", "clock_skew", "badsig_settings", "bad_image"):
            FAULT = mode
            return _json(start, "200 OK", {"mode": mode})
        return _unsupported(start, f"/_fault?mode={mode}")
    if path == "/_settings":
        return settings_ctl(start, q)
    if path == "/_release":
        return release(start, (q.get("v") or [""])[0])
    if path == "/_state":
        return _json(start, "200 OK", state())
    if path == "/_reset":
        reset()
        return _json(start, "200 OK", {"reset": True})
    return _json(start, "404 Not Found", {"error": "not_found"})


# ---------------------------------------------------------------- the WSGI wrapper
def _flip_sig(doc):
    s = doc.get("settings")
    if isinstance(s, dict) and isinstance(s.get("sig"), str) and s["sig"]:
        s["sig"] = s["sig"][:-1] + ("0" if s["sig"][-1] != "0" else "1")
        return True
    return False


def app(environ, start_response):
    path = environ.get("PATH_INFO", "")
    if path.startswith("/_"):
        return control(environ, start_response)
    if FAULT == "500":
        return _json(start_response, "500 Internal Server Error", {"error": "fault"})
    if FAULT == "clock_skew":
        return _json(start_response, "401 Unauthorized", {"error": "clock_skew"})
    cap = {}

    def sr(status, headers, exc_info=None):
        cap["status"], cap["headers"] = status, list(headers)

    body = b"".join(flask_app(environ, sr))
    code = int(cap["status"].split()[0])
    if path == "/api/v1/firmware/chunk" and code == 200:
        q = parse_qs(environ.get("QUERY_STRING", ""))
        CHUNK["count"] += 1
        CHUNK["last_off"] = (q.get("off") or [None])[0]
        v = (q.get("v") or ["?"])[0]
        CHUNK["versions"][v] = CHUNK["versions"].get(v, 0) + 1
        if FAULT == "bad_image" and body:
            raw = bytearray(base64.b64decode(body))
            raw[len(raw) // 2] ^= 0x01
            body = base64.b64encode(bytes(raw))
    elif FAULT == "badsig_settings" and code in (200, 201):
        try:
            doc = json.loads(body)
            if isinstance(doc, dict) and _flip_sig(doc):
                body = json.dumps(doc).encode()
        except ValueError:
            pass
    heads = [(k, v) for k, v in cap["headers"] if k.lower() != "content-length"] + [("Content-Length", str(len(body)))]
    start_response(cap["status"], heads)
    return [body]


provision()
