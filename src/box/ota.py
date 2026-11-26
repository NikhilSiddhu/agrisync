"""Rootstock OTA (design 8.4): signed releases, staged offers, halts, probation, kill switch.

A release is a folder `<FIRMWARE_DIR>/<sha256>/` made on the Mac by scripts/sign_release.py:

    image.bin  manifest.kv  manifest.sig  firmware.elf  release.json

The server never signs and never touches the image bytes: it serves `image.bin` as it is and hands the
box `manifest.kv` + `manifest.sig` (raw r||s, 128 hex) in the reply. A wrong offer can brick a box nobody
can reach, so every gate fails closed: a missing field, a missing document or an error means no offer.

Every time window takes an injected `now` (a datetime); nothing here reads the clock.
"""
import hashlib
import json
import logging
import os
import re
from datetime import datetime, timedelta, timezone
from functools import lru_cache
from pathlib import Path

from src import device_link
from src.box import kv, registry

log = logging.getLogger(__name__)

STAGES = ("bench", "canary", "field", "halted", "retired")
OFFERED_STAGES = ("canary", "field")
IST = timezone(timedelta(hours=5, minutes=30), "IST")
WINDOW_HOURS = (9, 16)                      # [09:00, 16:00) IST
MIN_BATTERY_V = 12.4
DEFAULT_MIN_RSSI_DBM = -93.0
INSTALL_QUIET = timedelta(hours=24)
PROBATION = timedelta(hours=72)
BASELINE = timedelta(days=7)
FORCE_TTL = timedelta(hours=1)
UNCHANGED_WINDOWS = 3
STATE_RE = re.compile(registry.fields()["ota_state"]["pattern"])
HALTING_FAILS = ("sig", "sha")             # plus rolled_back
TRIP_RESETS = ("panic", "watchdog", "other")
BROWNOUT_TRIP_COUNT, BROWNOUT_MIN_V = 2, 12.0
RATE_FLOOR, HEAP_FLOOR, SLOPE_WORSE_V_PER_DAY = 0.90, 0.80, 0.05
RATE_MIN_ELAPSED = timedelta(hours=6)       # a rate over minutes is noise
SLOPE_MIN_SPAN = timedelta(hours=12)
SENS_RANK = {"ok": 0, "guarded": 1}         # anything else ranks 2


# ---------------------------------------------------------------- time and versions

def _utc(ts):
    if ts is None:
        return None
    return ts if ts.tzinfo else ts.replace(tzinfo=timezone.utc)


def in_window(now: datetime) -> bool:
    local = _utc(now).astimezone(IST)
    return WINDOW_HOURS[0] <= local.hour < WINDOW_HOURS[1]


def _ist_day(ts) -> str:
    return _utc(ts).astimezone(IST).strftime("%Y-%m-%d")


def fw_tuple(version):
    return device_link.parse_version(version)


def fw_num(version: str) -> int:
    major, minor, patch = (list(fw_tuple(version) or ()) + [0, 0, 0])[:3]
    return major * 1_000_000 + minor * 1_000 + patch


def _min_rssi() -> float:
    try:
        return float(os.getenv("OTA_MIN_RSSI_DBM", str(DEFAULT_MIN_RSSI_DBM)))
    except ValueError:
        return DEFAULT_MIN_RSSI_DBM


def _enabled() -> bool:
    return os.getenv("OTA_ENABLED", "0") == "1"


# ---------------------------------------------------------------- release storage

def releases_dir() -> Path:
    return device_link.firmware_dir()


@lru_cache(maxsize=8)
def _sha_of(path: str, mtime_ns: int, size: int) -> str:
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def _read_release(folder: Path):
    """The release in a folder as a dict, or None when it is not a complete, self-consistent release."""
    try:
        meta = json.loads((folder / "release.json").read_text())
        body = (folder / "manifest.kv").read_text()
        sig = (folder / "manifest.sig").read_text().strip()
        image = folder / "image.bin"
        stat = image.stat()
        fields = kv.decode(body)
    except (OSError, ValueError):
        return None
    if not isinstance(meta, dict) or not re.fullmatch(r"[0-9a-f]{128}", sig):
        return None
    sha = meta.get("sha256")
    if not (sha == folder.name == fields.get("sha256") and meta.get("fw") == fields.get("fw")):
        return None
    if str(stat.st_size) != str(fields.get("size")) or _sha_of(str(image), stat.st_mtime_ns, stat.st_size) != sha:
        return None
    meta = dict(meta)
    meta.update(body=body, sig=sig, key=meta.get("key", "k1"), image=image, folder=folder,
                min=fields.get("min"), exp=fields.get("exp"), size=stat.st_size)
    meta.setdefault("history", [])
    return meta


def list_releases() -> list:
    base = releases_dir()
    out = []
    try:
        folders = sorted(p for p in base.iterdir() if p.is_dir())
    except OSError:
        return out
    for folder in folders:
        rel = _read_release(folder)
        if rel:
            out.append(rel)
    return sorted(out, key=lambda r: (fw_tuple(r["fw"]) or (), r["sha256"]))


def get_release(sha: str):
    if not re.fullmatch(r"[0-9a-f]{64}", sha or ""):
        return None
    return _read_release(releases_dir() / sha)


def _write_meta(rel: dict):
    keep = {k: rel[k] for k in ("fw", "fw_num", "sha256", "stage", "history", "key", "pinned") if k in rel}
    path = rel["folder"] / "release.json"
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(keep, indent=2, sort_keys=True))
    os.replace(tmp, path)


def _history(rel: dict, stage, by, why, now):
    rel["history"].append({"stage": stage, "at": _utc(now).isoformat(), "by": by, "why": why})


def set_stage(sha: str, stage: str, *, by: str, why: str, now: datetime, db=None) -> dict:
    """Move a release to any stage. A pinned release cannot be retired until it is unpinned.
    bench -> canary/field without a registered twin device records "bench skipped: no twin"."""
    rel = get_release(sha)
    if rel is None:
        raise ValueError(f"no such release {sha}")
    if stage not in STAGES:
        raise ValueError(f"stage must be one of {', '.join(STAGES)}")
    if stage == "retired" and rel.get("pinned"):
        raise PermissionError("release is pinned (the season image); unpin it before retiring")
    if rel["stage"] == "bench" and stage in OFFERED_STAGES and not _has_twin(db):
        why = f"{why}; bench skipped: no twin"
    rel["stage"] = stage
    _history(rel, stage, by, why, now)
    _write_meta(rel)
    return rel


def _has_twin(db) -> bool:
    return db is not None and db.devices.find_one({"twin": True}, {"_id": 1}) is not None


def set_pinned(sha: str, pinned: bool, *, by: str, now: datetime) -> dict:
    rel = get_release(sha)
    if rel is None:
        raise ValueError(f"no such release {sha}")
    rel["pinned"] = bool(pinned)
    _history(rel, rel["stage"], by, "pin" if pinned else "unpin", now)
    _write_meta(rel)
    return rel


def delete_release(sha: str) -> None:
    """Only a retired, unpinned release can be deleted; the season image never can."""
    rel = get_release(sha)
    if rel is None:
        raise ValueError(f"no such release {sha}")
    if rel.get("pinned"):
        raise PermissionError("release is pinned; it is never deleted")
    if rel["stage"] != "retired":
        raise PermissionError("only a retired release can be deleted")
    for child in rel["folder"].iterdir():
        child.unlink()
    rel["folder"].rmdir()


def install_release(src_folder: Path, *, by: str, now: datetime) -> dict:
    """Copy a folder made by sign_release.py into the store (stage bench). Used by publish_firmware.py."""
    import shutil
    meta = json.loads((src_folder / "release.json").read_text())
    dest = releases_dir() / meta["sha256"]
    dest.mkdir(parents=True, exist_ok=True)
    for name in ("image.bin", "manifest.kv", "manifest.sig", "firmware.elf", "release.json"):
        if (src_folder / name).exists():
            shutil.copyfile(src_folder / name, dest / name)
    rel = _read_release(dest)
    if rel is None:
        shutil.rmtree(dest)
        raise ValueError("the release folder is not consistent (manifest, sha256 or size do not match the image)")
    rel.setdefault("stage", "bench")
    if not rel["history"]:
        _history(rel, rel["stage"], by, "published", now)
    _write_meta(rel)
    return rel


# ---------------------------------------------------------------- control flags (kill, force-offer)

def kill_active(db) -> bool:
    return db.ota_control.find_one({"_id": "kill", "on": True}) is not None


def _latest_settings(db, device_id):
    return db.settings_log.find_one({"device_id": device_id}, sort=[("seq", -1)])


def kill(db, *, by: str, now: datetime) -> int:
    """Stop every offer and write ota_enabled=0 into each 1.7 box's settings (one new settings_log doc per box,
    seq = last + 1, devices.settings_seq bumped). Task 6 signs and serves it; until then it is unsigned."""
    db.ota_control.update_one({"_id": "kill"}, {"$set": {"on": True, "at": now, "by": by}}, upsert=True)
    changed = 0
    for dev in db.devices.find({"protocol": "1.7"}, {"_id": 1}):
        last = _latest_settings(db, dev["_id"])
        seq = (last["seq"] if last else 0) + 1
        values = dict(last["values"]) if last else {}
        values["ota_enabled"] = 0
        db.settings_log.insert_one({"device_id": dev["_id"], "seq": seq, "values": values,
                                    "reason": "kill", "signed_at": None})
        db.devices.update_one({"_id": dev["_id"]}, {"$max": {"settings_seq": seq}})
        changed += 1
    log.warning("ota kill switch ON by %s: %d box settings set to ota_enabled=0", by, changed)
    return changed


def unkill(db, *, by: str, now: datetime) -> None:
    """Clears the flag only. A box's ota_enabled stays 0 until someone sets it back through settings."""
    db.ota_control.update_one({"_id": "kill"}, {"$set": {"on": False, "at": now, "by": by}}, upsert=True)
    log.warning("ota kill switch cleared by %s", by)


def force_offer(db, sha: str, device_id: str, *, by: str, now: datetime) -> None:
    rel = get_release(sha)
    if rel is None:
        raise ValueError(f"no such release {sha}")
    db.ota_control.update_one({"_id": f"force:{device_id}"},
                              {"$set": {"sha": sha, "device_id": device_id, "at": now, "by": by,
                                        "expires_at": _utc(now) + FORCE_TTL, "used": False}}, upsert=True)
    why = f"force-offer to {device_id} (once, expires {FORCE_TTL})"
    _history(rel, rel["stage"], by, why, now)
    _write_meta(rel)
    log.warning("ota force-offer of %s to %s by %s", rel["fw"], device_id, by)


def _live_force(db, device_id, now):
    doc = db.ota_control.find_one({"_id": f"force:{device_id}", "used": False})
    if doc and _utc(doc["expires_at"]) > _utc(now):
        return doc
    return None


# ---------------------------------------------------------------- alerts

def _alert(db, device_id, kind, severity, now, **extra):
    """One alert per (device, kind, release): box_alerts is the hook the alert rules read."""
    key = {"device_id": device_id, "kind": kind, "severity": severity, **extra}
    db.box_alerts.update_one(key, {"$inc": {"count": 1}, "$setOnInsert": {"first_at": now}, "$set": {"last_at": now}},
                             upsert=True)


def open_p1(db, device_id) -> bool:
    return db.box_alerts.find_one({"device_id": device_id, "severity": "P1", "resolved": {"$ne": True}}) is not None


# ---------------------------------------------------------------- halts and ota_state

def halt(db, rel: dict, device_id, why: str, now, *, by="server", severity="P1"):
    """Stop offering a release. Idempotent."""
    fresh = get_release(rel["sha256"])
    if fresh is None or fresh["stage"] in ("halted", "retired"):
        return
    fresh["stage"] = "halted"
    _history(fresh, "halted", by, why, now)
    _write_meta(fresh)
    _alert(db, device_id, f"ota:halt:{fresh['fw']}", severity, now, release=fresh["sha256"], reason=why)
    log.error("ota release %s halted: %s (device %s)", fresh["fw"], why, device_id)


def _release_by_fw(version):
    live = [r for r in list_releases() if r["fw"] == version and r["stage"] in ("bench", "canary", "field")]
    return live[-1] if live else None


def note_state(db, device_id, state, now):
    """The 1.7 ota_state vocabulary. Stored verbatim by ingest; here only alerts and halts. An unknown string is
    flagged (P2), never an error. fail:sig, fail:sha and rolled_back halt the release at once."""
    if state is None:
        return
    if not isinstance(state, str) or not STATE_RE.match(state):
        _alert(db, device_id, "ota_state:unknown", "P2", now, value=str(state)[:80])
        return
    kind, _, rest = state.partition(":")
    stage, version = (rest.split(":", 1) + [""])[:2] if kind == "fail" else ("", rest)
    db.ota_attempts.find_one_and_update({"device_id": device_id, "release": version},
                                        {"$set": {"result": state}}, sort=[("offered_at", -1)])
    if kind == "ok":
        return
    rel = _release_by_fw(version)
    if kind == "rolled_back" or stage in HALTING_FAILS:
        if rel:
            halt(db, rel, device_id, f"box reported {state}", now)
        else:
            _alert(db, device_id, f"ota:{kind}", "P1", now, state=state)
    else:
        _alert(db, device_id, f"ota:fail:{stage}", "P2", now, release_fw=version)


def _history_rows(db, device_id, now, span=BASELINE + PROBATION):
    since = _utc(now) - span
    rows = list(db.readings.find({"device_id": device_id, "ts": {"$gte": since}}).sort("seq", 1))
    return [r for r in rows if r.get("ts") is not None]


def _scan_regressions(db, device_id, now):
    """Box-derived halts: the firmware went back to an older version after a reset that is not a power-on, or the
    box is still on the old firmware after 3 offer windows. Uses firmware/reset/up_s only."""
    rows = _history_rows(db, device_id, now, PROBATION)
    for prev, cur in zip(rows, rows[1:]):
        a, b = fw_tuple(prev.get("firmware")), fw_tuple(cur.get("firmware"))
        if a and b and b < a and cur.get("reset") != "poweron":
            rel = _release_by_fw(prev["firmware"])
            if rel and rel["stage"] in OFFERED_STAGES:
                halt(db, rel, device_id, f"firmware went back {prev['firmware']} -> {cur['firmware']} "
                                         f"(reset {cur.get('reset')})", now)
    running = fw_tuple(rows[-1].get("firmware")) if rows else None
    if running is None:
        return
    for rel in list_releases():
        if rel["stage"] not in OFFERED_STAGES or not (fw_tuple(rel["fw"]) or ()) > running:
            continue
        days = {_ist_day(a["offered_at"]) for a in db.ota_attempts.find({"device_id": device_id, "release": rel["fw"]})}
        wanted = {_ist_day(_utc(now) - timedelta(days=n)) for n in range(1, UNCHANGED_WINDOWS + 1)}
        if wanted <= days:
            halt(db, rel, device_id, f"still on {rows[-1].get('firmware')} after {UNCHANGED_WINDOWS} offer windows", now)


# ---------------------------------------------------------------- probation

def _install_of(rows, fw):
    """(index of the first reading with `fw`, its time), or None."""
    for i, row in enumerate(rows):
        if row.get("firmware") == fw:
            return i, _utc(row["ts"])
    return None


def _slope_v_per_day(rows):
    pts = [(_utc(r["ts"]).timestamp() / 86400.0, r["battery_v"]) for r in rows if isinstance(r.get("battery_v"), (int, float))]
    if len(pts) < 3 or (pts[-1][0] - pts[0][0]) * 86400 < SLOPE_MIN_SPAN.total_seconds():
        return None
    mx, my = sum(p[0] for p in pts) / len(pts), sum(p[1] for p in pts) / len(pts)
    den = sum((p[0] - mx) ** 2 for p in pts)
    return sum((p[0] - mx) * (p[1] - my) for p in pts) / den if den else None


def _sens_rank(value):
    return SENS_RANK.get(value, 2)


def _probation_device(db, device_id, rel, now):
    """(verdict, reasons) for one box that has installed `rel`."""
    rows = _history_rows(db, device_id, now, BASELINE + PROBATION + timedelta(days=1))
    hit = _install_of(rows, rel["fw"])
    if hit is None:
        return None
    idx, t0 = hit
    end = t0 + PROBATION
    post = [r for r in rows[idx:] if _utc(r["ts"]) <= end and r.get("firmware") == rel["fw"]]
    pre = [r for r in rows[:idx] if _utc(r["ts"]) >= t0 - BASELINE]
    reasons = []
    enum = registry.fields()["reset"]["enum"]
    brownouts = 0
    for r in post:
        reset = r.get("reset")
        if reset is not None and reset not in enum:
            reasons.append("reset:enum")
        elif reset in TRIP_RESETS:
            reasons.append(f"reset:{reset}")
        elif reset == "brownout" and (r.get("battery_v") is None or r["battery_v"] >= BROWNOUT_MIN_V):
            brownouts += 1
        if r.get("crash"):
            reasons.append("crash")
    if brownouts >= BROWNOUT_TRIP_COUNT:
        reasons.append("reset:brownout")
    elapsed = min(_utc(now), end) - t0
    interval = next((r["interval_s"] for r in reversed(post) if isinstance(r.get("interval_s"), (int, float)) and r["interval_s"] > 0), None)
    if interval and elapsed >= RATE_MIN_ELAPSED and len(post) < RATE_FLOOR * elapsed.total_seconds() / interval:
        reasons.append("seq_rate")
    base_sens = {}
    for r in pre:
        for name, status in (r.get("sens") or {}).items():
            base_sens[name] = max(base_sens.get(name, 0), _sens_rank(status))
    for r in post:
        for name, status in (r.get("sens") or {}).items():
            if _sens_rank(status) > base_sens.get(name, 0):
                reasons.append(f"sens:{name}")
    heaps = [r["min_heap"] for r in pre if isinstance(r.get("min_heap"), (int, float))]
    post_heaps = [r["min_heap"] for r in post if isinstance(r.get("min_heap"), (int, float))]
    if heaps and post_heaps and min(post_heaps) < HEAP_FLOOR * min(heaps):
        reasons.append("min_heap")
    before, after = _slope_v_per_day(pre), _slope_v_per_day(post)
    if before is not None and after is not None and after < before - SLOPE_WORSE_V_PER_DAY:
        reasons.append("battery_slope")
    reasons = list(dict.fromkeys(reasons))
    if reasons:
        return "trip", reasons
    return ("pass" if _utc(now) >= end else "running"), []


def probation(db, release_sha: str, now: "datetime | None" = None) -> dict:
    """{"verdict": "pass"|"trip"|"running", "reasons": [...]} across every box that installed the release.
    Judged on firmware, reset, crash and the reading fields, never on ota_state or q_unacked."""
    rel = get_release(release_sha)
    if rel is None:
        return {"verdict": "running", "reasons": []}
    now = now or datetime.now(timezone.utc)
    verdicts, reasons = [], []
    for device_id in db.readings.distinct("device_id", {"firmware": rel["fw"]}):
        got = _probation_device(db, device_id, rel, now)
        if got:
            verdicts.append(got[0])
            reasons += [f"{device_id}:{x}" for x in got[1]]
    if "trip" in verdicts:
        return {"verdict": "trip", "reasons": reasons}
    if verdicts and all(v == "pass" for v in verdicts):
        return {"verdict": "pass", "reasons": []}
    return {"verdict": "running", "reasons": []}


def _check_probation(db, device_id, now):
    for rel in list_releases():
        if rel["stage"] not in OFFERED_STAGES:
            continue
        got = _probation_device(db, device_id, rel, now)
        if got and got[0] == "trip":
            halt(db, rel, device_id, "probation: " + ",".join(got[1]), now, by="probation")


# ---------------------------------------------------------------- the offer

def _installed_recently(db, device_id, now) -> bool:
    return db.readings.find_one({"device_id": device_id, "reset": "ota",
                                 "ts": {"$gte": _utc(now) - INSTALL_QUIET}}) is not None


def _settings_allow(db, device_id) -> bool:
    last = _latest_settings(db, device_id)
    return bool(last) and (last.get("values") or {}).get("ota_enabled") == 1


def _global_ok(db, device_id) -> bool:
    return _enabled() and not kill_active(db) and not open_p1(db, device_id)


def _expired(rel, now) -> bool:
    """Unknown or unreadable expiry fails closed."""
    try:
        return int(rel.get("exp")) <= _utc(now).timestamp()
    except (TypeError, ValueError):
        return True


def eligible(db, device_id, now, running=None, *, ignore_settings=False):
    """Releases this box may be offered: stage canary/field, not expired, newer than `running` (when known) and
    not below the release's own `min`. Newest first. The reading-dependent gates are `offer`'s."""
    if not _global_ok(db, device_id):
        return []
    if not ignore_settings and not _settings_allow(db, device_id):
        return []
    out = []
    for rel in list_releases():
        if rel["stage"] not in OFFERED_STAGES:
            continue
        if _expired(rel, now):
            continue
        if running is not None:
            run, new, floor = fw_tuple(running), fw_tuple(rel["fw"]), fw_tuple(rel.get("min") or "")
            if run is None or new is None or new <= run or (floor and run < floor):
                continue
        out.append(rel)
    return sorted(out, key=lambda r: fw_tuple(r["fw"]), reverse=True)


def offered_for_download(db, device_id, now, version=None):
    """What a signed GET with device= may fetch: the release `version` (or the newest) if it is on offer to this
    box now. No reading is needed, so the window and battery gates (which belong to the reply) are not repeated.
    A force-offer (live, or used within its hour so the box can finish the download it was offered) opens the
    settings gate for its own release only. None means 404."""
    rels = eligible(db, device_id, now)
    doc = db.ota_control.find_one({"_id": f"force:{device_id}"})
    if doc and _utc(doc["expires_at"]) > _utc(now):
        forced = [r for r in eligible(db, device_id, now, ignore_settings=True) if r["sha256"] == doc["sha"]]
        rels = sorted(rels + [r for r in forced if r not in rels], key=lambda r: fw_tuple(r["fw"]), reverse=True)
    if version is not None:
        rels = [r for r in rels if r["fw"] == version]
    return rels[0] if rels else None


def _num(value):
    return value if isinstance(value, (int, float)) and not isinstance(value, bool) else None


def offer(db, device_id, latest, now):
    """{"body", "sig", "key"} for the reply to this reading, or None. Every gate must hold; unknown means closed."""
    if not isinstance(latest, dict):
        return None
    if not in_window(now):
        return None
    battery, rssi = _num(latest.get("battery_v")), _num(latest.get("rssi"))
    if battery is None or battery < MIN_BATTERY_V:
        return None
    if latest.get("power_state") != 0 or isinstance(latest.get("power_state"), bool):
        return None
    if rssi is None or rssi < _min_rssi():
        return None
    running = latest.get("firmware")
    if fw_tuple(running) is None:
        return None
    force = _live_force(db, device_id, now)
    if not force and _installed_recently(db, device_id, now):
        return None
    rels = eligible(db, device_id, now, running, ignore_settings=bool(force))
    if force:
        rels = [r for r in rels if r["sha256"] == force["sha"]]
    if not rels:
        return None
    rel = rels[0]
    _record_attempt(db, device_id, rel, now)
    if force:
        db.ota_control.update_one({"_id": f"force:{device_id}"}, {"$set": {"used": True}})
    return {"body": rel["body"], "sig": rel["sig"], "key": rel["key"]}


def _record_attempt(db, device_id, rel, now):
    """One ota_attempts doc per box, release and IST day: the daily offer window the 3-window halt counts."""
    start = _utc(now).astimezone(IST).replace(hour=0, minute=0, second=0, microsecond=0).astimezone(timezone.utc)
    window = {"$gte": start, "$lt": start + timedelta(days=1)}
    if db.ota_attempts.find_one({"device_id": device_id, "release": rel["fw"], "offered_at": window}):
        return
    db.ota_attempts.insert_one({"device_id": device_id, "release": rel["fw"], "offered_at": _utc(now),
                                "progress": None, "result": None, "verdict": None})


def on_batch(db, device_id, result, now):
    """Called for every accepted 1.7 batch, after ingest: note the box's ota_state, run the box-derived halts and
    probation, then offer. Never raises (a fault here must not hold back the box's ack): errors mean no offer."""
    latest = getattr(result, "newest", None)
    if latest is None:
        return None
    try:
        if result.stored:
            note_state(db, device_id, latest.get("ota_state"), now)
            _scan_regressions(db, device_id, now)
            _check_probation(db, device_id, now)
        return offer(db, device_id, latest, now)
    except Exception:
        log.exception("ota evaluation failed for %s; no offer", device_id)
        return None
