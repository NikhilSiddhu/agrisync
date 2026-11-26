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
import math
import os
import re
from datetime import datetime, timedelta, timezone
from functools import lru_cache
from pathlib import Path

from src import device_link
from src.config import ota_enabled_global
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
FRESH_READING_S = 3600                      # the gating reading must have been sampled within an hour of now
P1_LOG_EVERY = timedelta(hours=1)
SENS_RANK = {"ok": 0, "guarded": 1}         # anything else ranks 2
_P1_LOGGED: dict = {}                       # device -> when the "open P1 is the only closed gate" line was last logged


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


KEY_IDS = ("k1", "k2")          # the two OTA signing keys the box carries


def _enabled() -> bool:
    return ota_enabled_global()


# ---------------------------------------------------------------- release storage

def releases_dir() -> Path:
    return device_link.firmware_dir()


@lru_cache(maxsize=8)
def _sha_of(path: str, mtime_ns: int, size: int) -> str:
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def _read_release(folder: Path, name: "str | None" = None):
    """The release in a folder as a dict, or None when it is not a complete, self-consistent release.
    `name` is the sha the folder must carry when it is not yet in its final place (a staging folder)."""
    expected = name or folder.name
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
    if not (sha == expected == fields.get("sha256") and meta.get("fw") == fields.get("fw")):
        return None
    if str(stat.st_size) != str(fields.get("size")) or _sha_of(str(image), stat.st_mtime_ns, stat.st_size) != sha:
        return None
    key = meta.get("key", "k1")
    if key not in KEY_IDS:
        return None
    meta = dict(meta)
    meta.update(body=body, sig=sig, key=key, image=image, folder=folder,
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
    with open(tmp, "w") as fh:
        fh.write(json.dumps(keep, indent=2, sort_keys=True))
        fh.flush()
        os.fsync(fh.fileno())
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


class ReleaseExists(ValueError):
    """The release is already in the store. Publishing never replaces one: its stage, pin and history are live."""


def install_release(src_folder: Path, *, by: str, now: datetime) -> dict:
    """Copy a folder made by sign_release.py into the store at stage bench. Used by publish_firmware.py.
    The source is checked in a temp folder beside the store and only renamed into place when it is whole, so a bad
    source never touches an existing release, and an existing release is refused, never replaced."""
    import shutil
    import tempfile
    from scripts import publish_firmware
    try:
        meta = json.loads((src_folder / "release.json").read_text())
    except (OSError, ValueError) as exc:
        raise ValueError(f"release.json is unreadable: {exc}") from exc
    sha = meta.get("sha256") if isinstance(meta, dict) else None
    if not isinstance(sha, str) or not re.fullmatch(r"[0-9a-f]{64}", sha):
        raise ValueError("release.json sha256 must be 64 lowercase hex characters")
    base = releases_dir()
    dest = base / sha
    if dest.exists():
        raise ReleaseExists(f"release {sha} already exists in the store; it is left as it is (stage, pin and history "
                            f"are live). Sign a new build to publish a new release")
    base.mkdir(parents=True, exist_ok=True)
    tmp = Path(tempfile.mkdtemp(prefix=".incoming-", dir=base))
    try:
        for name in ("image.bin", "manifest.kv", "manifest.sig", "firmware.elf", "release.json"):
            if (src_folder / name).exists():
                shutil.copyfile(src_folder / name, tmp / name)
        rel = _read_release(tmp, name=sha)
        if rel is None:
            raise ValueError("the release folder is not consistent (manifest, sha256 or size do not match the image)")
        problems = publish_firmware.check_image(rel["image"].read_bytes())
        if problems:
            raise ValueError("image refused: " + "; ".join(problems))
        rel["stage"], rel["history"] = "bench", []
        _history(rel, "bench", by, "published", now)
        _write_meta(rel)
        # mkdtemp makes the folder 0700; the web server must be able to read it
        os.chmod(tmp, 0o755)  # nosec B103
        if dest.exists():
            raise ReleaseExists(f"release {sha} already exists in the store")
        os.replace(tmp, dest)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    return get_release(sha)


# ---------------------------------------------------------------- control flags (kill, force-offer)

def kill_active(db) -> bool:
    return db.ota_control.find_one({"_id": "kill", "on": True}) is not None


def _latest_settings(db, device_id):
    return db.settings_log.find_one({"device_id": device_id}, sort=[("seq", -1)])


def kill(db, *, by: str, now: datetime) -> int:
    """Stop every offer and turn ota_enabled off on each 1.7 box. The device override goes to 0 and a forced
    settings change is queued with reason "kill: <by>", so the next batch reply (src/box/settings.py) signs a
    new seq with ota_enabled=0 by the normal path; nothing here writes settings_log."""
    db.ota_control.update_one({"_id": "kill"}, {"$set": {"on": True, "at": now, "by": by}}, upsert=True)
    res = db.devices.update_many({"protocol": "1.7"},
                                 {"$set": {"ota_enabled": 0, "settings_force": True},
                                  "$push": {"settings_reasons": f"kill: {by}"}})
    log.warning("ota kill switch ON by %s: %d box settings set to ota_enabled=0", by, res.matched_count)
    return res.matched_count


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
    db.box_alerts.update_one(key, {"$inc": {"count": 1}, "$setOnInsert": {"first_at": now}, "$set": {"last_at": now, "resolved": False}},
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
    # A row without an int seq came from the legacy single-reading route: it has no place in the box's own order.
    return [r for r in rows if r.get("ts") is not None and isinstance(r.get("seq"), int)]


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
    """(index, time) of the install of `fw`: the first reading on `fw` that follows a reading on an older firmware.
    A reading on `fw` with nothing older before it inside the look-back is an install from before it, not this one."""
    want = fw_tuple(fw)
    for i in range(1, len(rows)):
        if rows[i].get("firmware") != fw:
            continue
        before = fw_tuple(rows[i - 1].get("firmware"))
        if want and before and before < want:
            return i, _utc(rows[i]["ts"])
    return None


def _expected_readings(post, now, end):
    """How many readings the box owed over the probation so far: each reading's own stretch (to the next reading,
    the last one to now or the end) divided by that reading's own interval_s. A box that changes its cadence
    (wet nights go faster) is judged by what it said it would do. None when no interval is known."""
    rows = sorted(post, key=lambda r: _utc(r["ts"]))
    ivs = [r["interval_s"] if isinstance(r.get("interval_s"), (int, float)) and not isinstance(r.get("interval_s"), bool)
           and r["interval_s"] > 0 else None for r in rows]
    if not any(ivs):
        return None
    for i in range(len(ivs) - 1, -1, -1):                  # a missing interval takes the next valid one
        if ivs[i] is None and i + 1 < len(ivs):
            ivs[i] = ivs[i + 1]
    for i in range(len(ivs)):                              # or the previous one
        if ivs[i] is None and i:
            ivs[i] = ivs[i - 1]
    stop = min(_utc(now), end)
    total = 0.0
    for i, r in enumerate(rows):
        nxt = _utc(rows[i + 1]["ts"]) if i + 1 < len(rows) else stop
        total += max((nxt - _utc(r["ts"])).total_seconds(), 0.0) / ivs[i]
    return total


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
    if elapsed >= RATE_MIN_ELAPSED:
        expected = _expected_readings(post, now, end)
        if expected and len(post) < RATE_FLOOR * expected:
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
    """The box's signed settings say ota_enabled=1 AND the server-side device override is not 0 (missing counts as
    on). The override is what `settings set` and the kill switch write first, so a kill that was cleared before the
    next batch reply still holds."""
    last = _latest_settings(db, device_id)
    if not (bool(last) and (last.get("values") or {}).get("ota_enabled") == 1):
        return False
    dev = db.devices.find_one({"_id": device_id})
    return dev is not None and dev.get("ota_enabled", 1) not in (0, False, None)


def _note_p1_closed(device_id, now):
    """One INFO line an hour per box when an open P1 is the only thing keeping an offer back."""
    last = _P1_LOGGED.get(device_id)
    if last is None or _utc(now) - last >= P1_LOG_EVERY:
        _P1_LOGGED[device_id] = _utc(now)
        log.info("ota: an open P1 alert is the only gate holding back an offer to %s "
                 "(scripts/release.py alerts --device %s, then resolve after judging)", device_id, device_id)


def _expired(rel, now) -> bool:
    """Unknown or unreadable expiry fails closed."""
    try:
        return int(rel.get("exp")) <= _utc(now).timestamp()
    except (TypeError, ValueError, OverflowError):
        return True


def eligible(db, device_id, now, running=None, *, ignore_settings=False):
    """Releases this box may be offered: stage canary/field, not expired, newer than `running` (when known) and
    not below the release's own `min`. Newest first. The reading-dependent gates are `offer`'s."""
    if not _enabled() or kill_active(db):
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
    if out and open_p1(db, device_id):
        _note_p1_closed(device_id, now)
        return []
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
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
        return None
    return value


def offer(db, device_id, latest, now):
    """{"body", "sig", "key"} for the reply to this reading, or None. Every gate must hold; unknown means closed."""
    if not isinstance(latest, dict):
        return None
    if not in_window(now):
        return None
    battery, rssi = _num(latest.get("battery_v")), _num(latest.get("rssi"))
    if battery is None or battery < MIN_BATTERY_V:
        return None
    power = latest.get("power_state")
    if type(power) is not int or power != 0:       # fields.json: int. 0.0, False, "0" and NaN are not 0
        return None
    sampled = _num(latest.get("sampled_at"))       # a backlog flush of old readings is not a live box
    if sampled is None or abs(_utc(now).timestamp() - sampled) > FRESH_READING_S:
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
            if not any(r["stage"] in OFFERED_STAGES for r in list_releases()):
                return None                     # nothing live: no regression scan, no probation, no offer
            _scan_regressions(db, device_id, now)
            _check_probation(db, device_id, now)
        return offer(db, device_id, latest, now)
    except Exception:
        log.exception("ota evaluation failed for %s; no offer", device_id)
        return None
