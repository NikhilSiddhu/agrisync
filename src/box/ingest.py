"""Batch ingest for 1.7 boxes (design 7.3, 7.4): validation against the field registry,
quarantine-and-acknowledge, dedupe by (device, seq), time placement, derived values.

The reply's ack fields are built by src.box.acks; settings and OTA are Tasks 6 and 7.
"""
import hashlib
import json
import math
import re
from dataclasses import dataclass, field
from datetime import datetime, timedelta, timezone

import bson
from bson.errors import InvalidDocument
from pymongo import WriteConcern
from pymongo.errors import BulkWriteError, DuplicateKeyError

from src.box import acks, quarantine, registry
from src.validation import registry_range

MAX_BATCH = 32
MAX_LOST_RANGES = 8
MAX_BACKFILL_DAYS = 30
DUPLICATE_KEY = 11000

HEATER_WINDOW_S = 30
CENSORED_AT = 99.0
# Reported at send time, not sampled: a resend of the same record may differ in these.
SEND_TIME_FIELDS = ("q_unacked", "ota_state", "set_seq")
# Which fields each `sens` entry speaks for. The sensor names are 01's; the grouping is Rootstock's reading of
# the part list and is the one place to change if the firmware team says otherwise.
SENS_FIELDS = {
    "sht": ("sht_temp_c", "sht_rh_pct"),
    "bme": ("air_temp_c", "humidity_pct", "pressure_hpa"),
    "mlx": ("canopy_temp_c", "sky_temp_c", "ir_amb_c"),
    "soil": ("soil_temp_c", "soil_kpa"),
    "leaf": ("leaf_wet_mv",),
    "rain": ("rain_tips", "rain_wet"),
}
CLOCK_TRUSTED = ("synced", "holdover", "stepped")


class BodyError(Exception):
    def __init__(self, status: int, error: str):
        super().__init__(error)
        self.status, self.error = status, error


@dataclass
class Body:
    device_id: str
    readings: list
    lost: list = field(default_factory=list)


@dataclass
class BatchResult:
    stored: int = 0
    duplicate: int = 0
    quarantined: int = 0
    max_seq: "int | None" = None
    newest: "dict | None" = None


# ---------------------------------------------------------------- body

def _is_int(v):
    return isinstance(v, int) and not isinstance(v, bool)


def _check_ranges(lost):
    if not isinstance(lost, list) or not lost:
        raise BodyError(400, "lost_malformed")
    if len(lost) > MAX_LOST_RANGES:
        raise BodyError(400, "lost_too_many_ranges")
    for r in lost:
        if not (isinstance(r, list) and len(r) == 2 and all(_is_int(x) for x in r) and 1 <= r[0] <= r[1]):
            raise BodyError(400, "lost_malformed")


def parse_body(raw: bytes) -> Body:
    """The plain JSON array, or {device_id, readings, lost}. BodyError carries the HTTP status."""
    try:
        data = json.loads(raw)
    except (ValueError, RecursionError):
        raise BodyError(400, "body must be JSON")
    if isinstance(data, list):
        ids = {str(r.get("device_id")) for r in data if isinstance(r, dict) and r.get("device_id")}
        if not data or len(ids) != 1:
            raise BodyError(400, "body must be a JSON array of readings")
        if len(data) > MAX_BATCH:
            raise BodyError(413, f"at most {MAX_BATCH} readings a batch")
        return Body(ids.pop(), data, [])
    if not isinstance(data, dict):
        raise BodyError(400, "body must be a JSON array of readings")
    device_id = data.get("device_id")
    readings = data.get("readings")
    if not isinstance(device_id, str) or not device_id or not isinstance(readings, list):
        raise BodyError(400, "device_id and readings are required")
    _check_ranges(data.get("lost"))
    if not readings and not data["lost"]:
        raise BodyError(400, "readings may be empty only with lost")
    for r in readings:
        if not isinstance(r, dict) or str(r.get("device_id")) != device_id:
            raise BodyError(400, "device_id_mismatch")
    if len(readings) > MAX_BATCH:
        raise BodyError(413, f"at most {MAX_BATCH} readings a batch")
    return Body(device_id, readings, data["lost"])


# ---------------------------------------------------------------- one record

def _type_ok(spec, value):
    kind = spec.get("type")
    if kind == "float":
        return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)
    if kind == "int":
        return _is_int(value)
    if kind == "str":
        return isinstance(value, str)
    if kind == "object":
        return isinstance(value, dict)
    return True


def validate(raw):
    """(parsed, None) or (None, reason). parsed = {"fields", "extra", "flags"}.

    Quarantined: not an object, no integer seq, a wrong type, a value outside the registry's range.
    Flagged and stored: unknown fields, an enum or pattern miss, anything the derived rules mark."""
    if not isinstance(raw, dict):
        return None, "not_object"
    seq = raw.get("seq")
    if seq is None:
        return None, "no_seq"
    reg = registry.fields()
    fields, extra, flags = {}, {}, []
    for key, value in raw.items():
        spec = reg.get(key)
        if spec is None:
            extra[key] = value
            if "field:unknown" not in flags:
                flags.append("field:unknown")
            continue
        if value is None:
            if spec.get("nullable") or spec.get("optional"):
                continue
            return None, "bad_seq" if key == "seq" else f"type:{key}"
        if not _type_ok(spec, value):
            return None, "bad_seq" if key == "seq" else f"type:{key}"
        lo, hi = registry_range(key)
        if (lo is not None and value < lo) or (hi is not None and value > hi):
            return None, "bad_seq" if key == "seq" else f"range:{key}"
        if "enum" in spec and value not in spec["enum"]:
            flags.append(f"{key}:enum")
        if "pattern" in spec and not re.match(spec["pattern"], value):
            flags.append(f"{key}:pattern")
        fields[key] = value
    return {"fields": fields, "extra": extra, "flags": flags}, None


# After a 401 clock_skew the box re-posts an in-memory copy with the clock fields wiped; the queue keeps the
# original. Either may arrive second, so the clock fields do not count as content.
DESYNCED = {"tq": "none", "ts_src": "none", "sync_age_s": None, "sampled_at": None}


def _content_hash(raw: dict) -> str:
    body = {k: v for k, v in raw.items() if k not in SEND_TIME_FIELDS}
    body.update({k: v for k, v in DESYNCED.items() if k in body})
    body = {k: v for k, v in body.items() if v is not None}
    return hashlib.sha256(json.dumps(body, sort_keys=True, separators=(",", ":")).encode()).hexdigest()


def _derived_flags(f, flags):
    rh = f.get("humidity_pct")
    if rh is not None and rh >= CENSORED_AT:
        flags.append("humidity_pct:censored")
    ago = f.get("sht_heater_s_ago")
    if ago is not None and ago < HEATER_WINDOW_S:
        flags.append("sht:heater")
        flags += [f"{name}:heater" for name in SENS_FIELDS["sht"]]
    sens = f.get("sens")
    if isinstance(sens, dict):
        for name, state in sens.items():
            if state != "ok":
                # A field the record does not carry has nothing to flag.
                flags += [f"{fld}:sens_{state}" for fld in SENS_FIELDS.get(name, ()) if f.get(fld) is not None]


def _utc(ts):
    return ts if ts.tzinfo else ts.replace(tzinfo=timezone.utc)


def _anchor_ts(anchors, f, now):
    """Time from a same-boot reading whose clock is trusted and that is already in this batch."""
    for ref in anchors:
        if ref["boot"] == f.get("boot") and "up_s" in ref and "up_s" in f:
            ts = _utc(ref["ts"]) + timedelta(seconds=f["up_s"] - ref["up_s"])
            if now - timedelta(days=MAX_BACKFILL_DAYS) <= ts <= now + timedelta(minutes=5):
                return ts
    return None


def _build(device_id, parsed, content_hash, now):
    f, flags = parsed["fields"], list(parsed["flags"])
    doc = {k: v for k, v in f.items() if k not in ("device_id", "sampled_at")}
    doc.update(device_id=device_id, received_at=now, payload_sha=content_hash)
    if parsed["extra"]:
        doc["extra"] = parsed["extra"]
    if f.get("sampled_at") is not None:
        doc["sampled_at"] = f["sampled_at"]
    _derived_flags(f, flags)
    return doc, flags


def _place(sensors, db, doc, flags, tq, sampled_at, now, anchors):
    """Set ts and ts_source. tq synced/holdover/stepped (or any value the registry does not know)
    with a sane sampled_at is trusted; otherwise the reading is placed by uptime, else ts:unknown."""
    if tq == "holdover":
        flags.append("ts:holdover")
    if tq != "none" and sampled_at is not None:
        ts, source = sensors._resolve_timestamp(sampled_at, now, MAX_BACKFILL_DAYS)
        if source == sensors.TS_DEVICE:
            doc["ts"], doc["ts_source"] = ts, source
            return True
        flags.append("ts:unknown")
        doc["ts"], doc["ts_source"] = ts, source
        return False
    doc["ts"], doc["ts_source"] = now, sensors.TS_QUEUED
    return False


def _place_by_uptime(sensors, db, doc, flags, now, anchors):
    ts = _anchor_ts(anchors, doc, now)
    if ts is None:
        ts = sensors._place_by_uptime(db, doc, now, MAX_BACKFILL_DAYS)
    if ts is None:
        flags.append("ts:unknown")
        return
    doc["ts"], doc["ts_source"] = ts, sensors.TS_UPTIME


def _backfill_marks(doc, now):
    if (now - _utc(doc["ts"])) > timedelta(minutes=5):
        doc["backfilled"] = True
        doc["delay_seconds"] = int((now - _utc(doc["ts"])).total_seconds())


# ---------------------------------------------------------------- rain

def _prev_tips(db, doc, batch):
    """The nearest earlier reading of the same boot that has a rain count: stored, or new in this batch."""
    cands = [d for d in batch if d is not doc and d.get("boot") == doc.get("boot")
             and d["seq"] < doc["seq"] and d.get("rain_tips") is not None]
    best = max(cands, key=lambda d: d["seq"], default=None)
    stored = db.readings.find_one({"device_id": doc["device_id"], "boot": doc.get("boot"),
                                   "seq": {"$lt": doc["seq"]}, "rain_tips": {"$ne": None}},
                                  {"seq": 1, "rain_tips": 1}, sort=[("seq", -1)])
    if stored is not None and (best is None or stored["seq"] > best["seq"]):
        best = stored
    return best


def _delta(doc, prev):
    """Tips since the previous reading of this boot; the whole count when it is the boot's first.
    None (and a flag) when the counter went down inside one boot."""
    tips = doc["rain_tips"]
    base = 0 if prev is None else prev["rain_tips"]
    return None if tips < base else tips - base


def _apply_rain(db, docs):
    for doc in sorted(docs, key=lambda d: d["seq"]):
        if doc.get("rain_tips") is None or doc.get("boot") is None:
            continue
        delta = _delta(doc, _prev_tips(db, doc, docs))
        if delta is None:
            doc.setdefault("quality_flags", []).append("rain_tips:decreased")
        else:
            doc["rain_tips_delta"] = delta


def _fix_successors(db, docs):
    """A late reading fills a gap: the stored reading after it was differenced against an earlier one."""
    new = {d["seq"] for d in docs}
    for doc in docs:
        if doc.get("rain_tips") is None or doc.get("boot") is None:
            continue
        nxt = db.readings.find_one({"device_id": doc["device_id"], "boot": doc["boot"], "seq": {"$gt": doc["seq"]},
                                    "rain_tips": {"$ne": None}}, sort=[("seq", 1)])
        if nxt is None or nxt["seq"] in new:
            continue
        delta = _delta(nxt, doc)
        if delta != nxt.get("rain_tips_delta"):
            ops = {"$set": {"rain_tips_delta": delta}} if delta is not None else {"$unset": {"rain_tips_delta": ""}}
            db.readings.update_one({"_id": nxt["_id"]}, ops)


# ---------------------------------------------------------------- store

def _qseq(seq):
    """A seq usable as a quarantine key: an integer BSON can hold, else None."""
    return seq if _is_int(seq) and -2**63 <= seq < 2**63 else None


def _key(boot, seq):
    return (boot if _is_int(boot) else -1, seq)


def _insert(db, docs):
    """insert_many(ordered=False) at w=1, j=True. Only a pure duplicate-key failure (a concurrent batch
    holding the same seq) is absorbed; a write-concern or journal error, or any other write error, is
    raised so the box is not acked for data that may be lost.
    Returns (inserted docs, docs that hit a duplicate key)."""
    if not docs:
        return [], []
    coll = db.readings.with_options(write_concern=WriteConcern(w=1, j=True))
    try:
        coll.insert_many(docs, ordered=False)
        return docs, []
    except BulkWriteError as exc:
        details = exc.details or {}
        errors = details.get("writeErrors") or []
        if not errors or details.get("writeConcernErrors") or any(e.get("code") != DUPLICATE_KEY for e in errors):
            raise
        dup_idx = {e["index"] for e in errors}
        return ([d for i, d in enumerate(docs) if i not in dup_idx],
                [d for i, d in enumerate(docs) if i in dup_idx])


def _resolve_races(db, dups, device_id, now, result):
    """Same seq stored by a concurrent batch: identical content is a duplicate, different content a seq_conflict."""
    for doc in dups:
        held = db.readings.find_one({"device_id": device_id, "seq": doc["seq"]}, {"payload_sha": 1})
        if held is not None and held.get("payload_sha") != doc["payload_sha"] \
                and quarantine.put(db, device_id, doc["seq"], "seq_conflict", doc.get("_raw"), now):
            result.quarantined += 1
        else:
            result.duplicate += 1


def _encodable(doc) -> bool:
    try:
        bson.encode(doc)
        return True
    except (OverflowError, InvalidDocument):
        return False


def _advance_device(db, device_id, newest_key, max_seq):
    boot, seq = newest_key
    db.devices.update_one(
        {"_id": device_id, "$or": [{"high_water.boot": {"$lt": boot}},
                                   {"high_water.boot": boot, "high_water.seq": {"$lt": seq}},
                                   {"high_water": {"$exists": False}}]},
        {"$set": {"high_water": {"boot": boot, "seq": seq}}})
    db.devices.update_one({"_id": device_id}, {"$max": {"seq_max": max_seq}})


def _count_replay(db, device_id, newest_key):
    dev = db.devices.find_one({"_id": device_id}, {"high_water": 1}) or {}
    hw = dev.get("high_water") or {}
    if newest_key < (hw.get("boot", 0), hw.get("seq", 0)):
        db.devices.update_one({"_id": device_id}, {"$inc": {"replays": 1}})


def store_batch(db, device_id: str, items: list, now: datetime) -> BatchResult:
    from src.api import sensors
    result = BatchResult()
    valid = {}                       # seq -> (parsed, hash, raw)
    for raw in items:
        parsed, reason = validate(raw)
        seq = raw.get("seq") if isinstance(raw, dict) else None
        seq = _qseq(seq)
        if parsed is None:
            if reason == "no_seq" or seq is None:
                reason = reason if reason in ("no_seq", "not_object") else "bad_seq"
            if quarantine.put(db, device_id, seq, reason, raw, now):
                result.quarantined += 1
            else:
                result.duplicate += 1
            if seq is not None:
                result.max_seq = seq if result.max_seq is None else max(result.max_seq, seq)
            continue
        digest = _content_hash(raw)
        if seq in valid:
            if valid[seq][1] == digest:
                result.duplicate += 1
            elif quarantine.put(db, device_id, seq, "seq_conflict", raw, now):
                result.quarantined += 1
            else:
                result.duplicate += 1
            continue
        valid[seq] = (parsed, digest, raw)

    if valid:
        have = {d["seq"]: d.get("payload_sha") for d in db.readings.find(
            {"device_id": device_id, "seq": {"$in": list(valid)}}, {"seq": 1, "payload_sha": 1})}
        for seq in [s for s in valid if s in have]:
            _, digest, raw = valid.pop(seq)
            if have[seq] == digest:
                result.duplicate += 1
            elif quarantine.put(db, device_id, seq, "seq_conflict", raw, now):
                result.quarantined += 1
            else:
                result.duplicate += 1
                _ = digest

    all_seen = [r for r in items if isinstance(r, dict) and _qseq(r.get("seq")) is not None]
    all_valid_raw = [raw for _, _, raw in valid.values()]
    docs, trusted = [], []
    for seq in sorted(valid):
        parsed, digest, raw = valid[seq]
        doc, flags = _build(device_id, parsed, digest, now)
        tq = parsed["fields"].get("tq")
        sampled_at = parsed["fields"].get("sampled_at")
        if _place(sensors, db, doc, flags, tq, sampled_at, now, trusted):
            trusted.append(doc)
        doc["_flags"] = flags
        docs.append(doc)
    for doc in docs:
        if doc["ts_source"] == sensors.TS_QUEUED and "ts:unknown" not in doc["_flags"]:
            _place_by_uptime(sensors, db, doc, doc["_flags"], now, trusted) if doc.get("up_s") is not None \
                and doc.get("boot") is not None else doc["_flags"].append("ts:unknown")
    for doc in docs:
        _backfill_marks(doc, now)
        flags = doc.pop("_flags")
        if flags:
            doc["quality_flags"] = flags
    good = []
    for doc in docs:
        if _encodable(doc):
            doc["_raw"] = valid[doc["seq"]][2]
            good.append(doc)
        elif quarantine.put(db, device_id, _qseq(doc["seq"]), "unencodable", valid[doc["seq"]][2], now):
            result.quarantined += 1
        else:
            result.duplicate += 1
    docs = good
    _apply_rain(db, docs)

    inserted, dups = _insert(db, [{k: v for k, v in d.items() if k != "_raw"} for d in docs])
    result.stored += len(inserted)
    _resolve_races(db, [{**d, "_raw": valid[d["seq"]][2]} for d in dups], device_id, now, result)
    _fix_successors(db, inserted)

    seen_keys = [_key(r.get("boot"), r["seq"]) for r in all_seen]
    if seen_keys:
        result.max_seq = max(r["seq"] for r in all_seen)
        newest_key = max(seen_keys)
        newest_raw = next(r for r in all_seen if _key(r.get("boot"), r["seq"]) == newest_key)
        if newest_raw in all_valid_raw or any(r is newest_raw for _, _, r in valid.values()) or True:
            result.newest = dict(newest_raw)
        if result.stored or result.quarantined:
            _advance_device(db, device_id, newest_key, result.max_seq)
        elif result.duplicate:
            _count_replay(db, device_id, newest_key)
    if result.stored:
        recount_lost(db, device_id)
    return result


# ---------------------------------------------------------------- lost

def high_water_seq(db, device_id) -> int:
    dev = db.devices.find_one({"_id": device_id}, {"seq_max": 1, "high_water": 1}) or {}
    return max(dev.get("seq_max") or 0, (dev.get("high_water") or {}).get("seq") or 0)


def check_lost(db, device_id, body_readings, ranges):
    """Raise BodyError(400) when a range lies above the high-water seq after this body's readings."""
    high = high_water_seq(db, device_id)
    for r in body_readings:
        if isinstance(r, dict) and _is_int(r.get("seq")):
            high = max(high, r["seq"])
    if any(b > high for _, b in ranges):
        raise BodyError(400, "lost_above_high_water")


def recount_lost(db, device_id):
    """devices.lost_count = declared-lost seqs (each counted once) minus those that were stored after all."""
    docs = list(db.lost.find({"device_id": device_id}, {"from": 1, "through": 1}))
    if not docs:
        db.devices.update_one({"_id": device_id, "lost_count": {"$ne": 0}}, {"$set": {"lost_count": 0}})
        return
    merged = []
    for a, b in sorted((d["from"], d["through"]) for d in docs):
        if merged and a <= merged[-1][1] + 1:
            merged[-1][1] = max(merged[-1][1], b)
        else:
            merged.append([a, b])
    total = 0
    for a, b in merged:
        have = db.readings.count_documents({"device_id": device_id, "seq": {"$gte": a, "$lte": b}})
        total += (b - a + 1) - have
    db.devices.update_one({"_id": device_id}, {"$set": {"lost_count": total}})


def store_lost(db, device_id: str, ranges: list, boot, now: datetime):
    """One `lost` doc per declared range (parts at or below ack_through dropped). Never touches readings."""
    _check_ranges(ranges)
    dev = db.devices.find_one({"_id": device_id}, {"ack_through": 1}) or {}
    acked = dev.get("ack_through") or 0
    for a, b in ranges:
        a = max(a, acked + 1)
        if a > b:
            continue
        try:
            db.lost.update_one({"device_id": device_id, "from": a, "through": b},
                               {"$setOnInsert": {"boot": boot, "received_at": now}}, upsert=True)
        except DuplicateKeyError:
            pass        # a concurrent batch declared the same range first
    recount_lost(db, device_id)


def handle(db, raw: bytes, now: datetime, acks_log=None) -> BatchResult:
    """The whole body: validate the shape and the lost ranges, then readings, then lost, then ack_through. BodyError on refusal."""
    body = parse_body(raw)
    if body.lost:
        check_lost(db, body.device_id, body.readings, body.lost)
    result = store_batch(db, body.device_id, body.readings, now)
    if body.lost:
        boot = (result.newest or {}).get("boot")
        store_lost(db, body.device_id, body.lost, boot if _is_int(boot) else None, now)
    acks.advance(db, body.device_id, acks_log)
    return result
