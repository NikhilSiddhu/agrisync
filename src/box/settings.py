"""Signed settings for 1.7 boxes (design 7.4, 7.5; plan Task 6).

The box takes its settings from the reply to a batch: a `k=v;k=v` body (key order from
protocol/1.7/settings.json, see src.box.kv) and an ECDSA P-256 signature over the exact body bytes,
raw r||s in 128 lower-case hex. The private key is `settings-key.pem` in the secrets directory
(ROOTSTOCK_SECRETS_DIR or $CREDENTIALS_DIRECTORY); a missing or unreadable key means no settings in the
reply, logged once an hour, never an error on the batch path.

Seq: a new seq is exactly the last signed seq + 1. `settings_log` has a unique index on (device_id, seq), so
two replies racing for the same seq cannot sign two different bodies: the loser offers the winner's body.
While the box reports a set_seq below the current seq the same body and seq are offered again. The box's own
reported set_seq (not the stored maximum) decides this, so a box that lost its NVS and reports less than it
once did gets the normal re-offer.

Signer guards: the full key set is always signed. s1, s2, s3 must be at most 14000 mV and descend by at
least 200 mV; otherwise sign_settings raises ValueError and nothing is signed.
"""
import logging
import os
from datetime import datetime, timedelta, timezone
from pathlib import Path

from pymongo import ASCENDING
from pymongo.errors import DuplicateKeyError

from src.box import kv, registry

log = logging.getLogger(__name__)

KEY_FILE = "settings-key.pem"
REFRESH_AFTER = timedelta(hours=24)
MAX_SEQ = 4294967295
SEQ_HEADROOM = 1000            # never sign this close to 2**32-1
SHED_MAX_MV = 14000
SHED_STEP_MV = 200
SLOPE_FALLING_V_PER_DAY = -0.05
WET_BATTERY_FLOOR_V = 12.0     # the wet-night interval needs at least the first shed step in reserve
WET_INTERVAL_S = 150
WET_RH_PCT = 90.0
WET_RAIN_WET = 0.5
NIGHT_IST = (18, 10)           # wet nights run from 18:00 to 10:00 India time
BUCKET_HOURS = 6
KEY_LOG_EVERY = timedelta(hours=1)

_last_key_log = None


class SigningUnavailable(Exception):
    """The settings private key is missing or unreadable: nothing can be signed."""


# ---------------------------------------------------------------- signing

def _key_path():
    base = os.environ.get("ROOTSTOCK_SECRETS_DIR") or os.environ.get("CREDENTIALS_DIRECTORY")
    return Path(base) / KEY_FILE if base else None


def _private_key() -> bytes:
    path = _key_path()
    if path is None:
        raise SigningUnavailable("no secrets directory is configured")
    try:
        return path.read_bytes()
    except OSError as exc:
        raise SigningUnavailable(f"cannot read {path}: {exc.strerror or exc}") from exc


def _check(values: dict, seq, last_seq, spec: dict):
    keys = [k for k in registry.settings_order() if k != "seq"]
    if set(values) != set(keys):
        raise ValueError(f"the full key set is signed: got {sorted(values)}, want {sorted(keys)}")
    for k in keys:
        v, s = values[k], spec[k]
        if s["type"] == "int":
            if isinstance(v, bool) or not isinstance(v, int) or not s["min"] <= v <= s["max"]:
                raise ValueError(f"{k}={v!r} is outside {s['min']}..{s['max']}")
    for k in ("s1", "s2", "s3"):
        if values[k] > SHED_MAX_MV:
            raise ValueError(f"{k}={values[k]} is above {SHED_MAX_MV} mV")
    if values["s1"] - values["s2"] < SHED_STEP_MV or values["s2"] - values["s3"] < SHED_STEP_MV:
        raise ValueError("s1, s2, s3 must descend by at least 200 mV")
    for n, name in ((seq, "seq"), (last_seq, "last_seq")):
        if isinstance(n, bool) or not isinstance(n, int) or n < 0:
            raise ValueError(f"{name} must be a non-negative integer")
    if seq != last_seq + 1:
        raise ValueError(f"seq {seq} is not last signed seq {last_seq} + 1")
    if not 1 <= seq <= MAX_SEQ - SEQ_HEADROOM:
        raise ValueError(f"seq {seq} is out of range")
    ct = values["ct"]
    items = ct.split(",") if isinstance(ct, str) and ct else []
    if (not isinstance(ct, str) or len(items) > spec["ct"]["max_items"]
            or not all(i.isdigit() and spec["ct"]["min"] <= int(i) <= spec["ct"]["max"] for i in items)):
        raise ValueError(f"bad ct {ct!r}")


def sign_settings(values: dict, seq: int, last_seq: int) -> dict:
    """{"body", "sig"} for the full `values` at `seq`; ValueError (nothing signed) when the box would clamp
    the set or seq is not last_seq + 1. SigningUnavailable when the key cannot be read."""
    _check(values, seq, last_seq, registry.settings_spec())
    body = kv.encode({"seq": seq, **values}, registry.settings_order())
    return {"body": body, "sig": kv.sign_body(_private_key(), body)}


# ---------------------------------------------------------------- policy

def _clamp(key, value, spec):
    s = spec[key]
    if s["type"] == "list":
        items = [str(value)] if isinstance(value, int) else [p for p in str(value).split(",") if p.strip()]
        out = []
        for p in items[:s["max_items"]]:
            out.append(str(max(s["min"], min(s["max"], int(p)))))
        return ",".join(out)
    return max(s["min"], min(s["max"], int(value)))


def _slope_per_day(series):
    """Least-squares slope of evenly spaced samples that cover three days, in V per day."""
    n = len(series)
    if n < 2:
        return 0.0
    step = 3.0 / n
    mx, my = (n - 1) / 2.0, sum(series) / n
    den = sum((i - mx) ** 2 for i in range(n))
    return sum((i - mx) * (y - my) for i, y in enumerate(series)) / den / step


def _wet_night(latest, now):
    hour = (now.astimezone(timezone.utc) + timedelta(hours=5, minutes=30)).hour
    if not (hour >= NIGHT_IST[0] or hour < NIGHT_IST[1]):
        return False
    rh, rain = latest.get("humidity_pct"), latest.get("rain_wet")
    return (rh is not None and rh >= WET_RH_PCT) or (rain is not None and rain >= WET_RAIN_WET)


def _global_ota():
    return os.environ.get("OTA_ENABLED", "1") == "1"


def policy(latest: dict, battery_3d: list, now: datetime, overrides: dict) -> dict:
    """The full settings values (without seq), clamped to settings.json.

    Wet-night interval only with power_state 0 and battery_v at or above WET_BATTERY_FLOOR_V. A falling 3-day
    battery trend (below -0.05 V/day) or power_state >= 1 doubles the interval and raises the batch to its max.
    `overrides` may name any settings key; ota_enabled is the device override and is ANDed with the global
    OTA_ENABLED (read now, default on): either off makes the body say 0.
    """
    spec = registry.settings_spec()
    latest, overrides = latest or {}, overrides or {}
    values = {k: spec[k]["default"] for k in registry.settings_order() if k != "seq"}
    for k, v in overrides.items():
        if k in values and k != "ota_enabled" and v is not None:
            values[k] = v
    ivl = values["i"]
    power, batt = latest.get("power_state"), latest.get("battery_v")
    if power == 0 and batt is not None and batt >= WET_BATTERY_FLOOR_V and _wet_night(latest, now):
        ivl = min(ivl, WET_INTERVAL_S)
    stressed = (isinstance(power, int) and power >= 1) or _slope_per_day(battery_3d or []) < SLOPE_FALLING_V_PER_DAY
    if stressed:
        ivl *= 2
        values["b"] = spec["b"]["max"]
    values["i"] = ivl
    values["ota_enabled"] = int(_global_ota() and overrides.get("ota_enabled", 1) not in (0, False, None))
    return {k: _clamp(k, v, spec) for k, v in values.items()}


# ---------------------------------------------------------------- reply

def ensure_indexes(db):
    db.settings_log.create_index([("device_id", ASCENDING), ("seq", ASCENDING)], unique=True)


def _aware(t):
    return t if t is None or t.tzinfo else t.replace(tzinfo=timezone.utc)


def battery_series(db, device_id, now):
    """Mean battery_v in six-hour buckets over the last three days, oldest first (empty buckets skipped)."""
    start = now - timedelta(days=3)
    sums = {}
    for d in db.readings.find({"device_id": device_id, "ts": {"$gte": start}, "battery_v": {"$ne": None}},
                              {"ts": 1, "battery_v": 1}):
        if isinstance(d.get("battery_v"), (int, float)) and d["battery_v"] > 0:
            idx = int((_aware(d["ts"]) - start).total_seconds() // (BUCKET_HOURS * 3600))
            s = sums.setdefault(min(idx, 71 // BUCKET_HOURS), [0.0, 0])
            s[0] += d["battery_v"]
            s[1] += 1
    return [s[0] / s[1] for _, s in sorted(sums.items())]


def _note_key_problem(now, exc):
    global _last_key_log
    if _last_key_log is None or now - _last_key_log >= KEY_LOG_EVERY:
        _last_key_log = now
        log.error("settings: cannot sign, no settings in the reply: %s", exc)


def _sign(dev, device_id, values, seq):
    if "ota_enabled" not in dev:
        log.warning("device %s has no ota_enabled override; provision it with "
                    "scripts/settings.py set ota_enabled=0", device_id)
    return sign_settings(values, seq=seq, last_seq=seq - 1)


def _offer(signed, seq):
    return {"body": signed["body"], "sig": signed["sig"], "seq": seq}


def _reason(prev, values, dev):
    if dev.get("settings_force"):
        return dev.get("settings_reason") or "cli"
    if prev is None:
        return "first"
    changed = [k for k in values if prev.get("values", {}).get(k) != values[k]]
    return "policy: " + ",".join(changed) if changed else "daily refresh"


def reply(db, device_id, latest, now):
    """{"body", "sig", "seq"} to put in the reply, or None when there is nothing to send (or nothing can be
    signed: the key is unreadable, or the policy produced a set the box would clamp)."""
    latest = latest or {}
    dev = db.devices.find_one({"_id": device_id})
    if dev is None:
        return None
    reported = latest.get("set_seq")
    if isinstance(reported, int) and not isinstance(reported, bool) and reported >= 0:
        db.devices.update_one({"_id": device_id}, {"$max": {"settings_applied_seq": reported}})
    else:
        reported = dev.get("settings_applied_seq") or 0
    current = dev.get("settings_seq") or 0
    force = bool(dev.get("settings_force"))
    try:
        if current and reported < current and not force:
            doc = db.settings_log.find_one({"device_id": device_id, "seq": current})
            if doc:
                return _offer(_sign(dev, device_id, doc["values"], current), current)
        ensure_indexes(db)
        prev = db.settings_log.find_one({"device_id": device_id, "seq": current}) if current else None
        values = policy(latest, battery_series(db, device_id, now), now,
                        {"ota_enabled": dev["ota_enabled"]} if "ota_enabled" in dev else {})
        if (prev is not None and not force and prev["values"] == values
                and now - _aware(prev["signed_at"]) < REFRESH_AFTER):
            return None
        seq = current + 1
        signed = _sign(dev, device_id, values, seq)
        try:
            db.settings_log.insert_one({"device_id": device_id, "seq": seq, "values": values,
                                        "reason": _reason(prev, values, dev), "signed_at": now})
        except DuplicateKeyError:        # another reply took this seq first: offer its body, not ours
            won = db.settings_log.find_one({"device_id": device_id, "seq": seq})
            db.devices.update_one({"_id": device_id}, {"$max": {"settings_seq": seq}})
            return _offer(_sign(dev, device_id, won["values"], seq), seq) if won else None
        db.devices.update_one({"_id": device_id}, {"$max": {"settings_seq": seq}})
        if force:
            db.devices.update_one({"_id": device_id}, {"$unset": {"settings_force": "", "settings_reason": ""}})
        return _offer(signed, seq)
    except SigningUnavailable as exc:
        _note_key_problem(now, exc)
    except ValueError:
        log.exception("settings: refused to sign for %s, no settings in the reply", device_id)
    return None
