"""Acknowledgement (design 7.4): ack_through, missing and resend_from.

ack_through is the highest seq N such that every seq in (floor, N] was received: stored in `readings`,
kept in `quarantine`, or declared `lost` by the box. The server never infers a gap on its own: a seq
the box has not sent and has not declared lost stays in `missing`. A `lost` range counts as received
for this walk but is only a marker; it never hides or removes a stored reading.

ack_through lives on the device document and only moves up ($max), so two racing batches cannot lower it.
acks.log (a path the caller passes; from config in the app) records each advance and each resend
set/clear outside the database, so a restore of the database cannot forget what the box was told.
"""
import json
import logging
from datetime import datetime, timezone
from pathlib import Path

from pymongo import ReturnDocument

log = logging.getLogger(__name__)

BLOCK = 500
MISSING_RANGES = 8
WINDOW = 20000
STALL_REPLIES = 6


def _log(path, event, device_id, **fields):
    """Append one JSON line; a log that cannot be written never fails a reply."""
    if not path:
        return
    line = {"at": datetime.now(timezone.utc).isoformat(), "device": device_id, "event": event, **fields}
    try:
        with open(path, "a", encoding="utf-8") as fh:
            fh.write(json.dumps(line, separators=(",", ":")) + "\n")
    except OSError:
        log.exception("acks.log: could not write")


class LogUnavailable(Exception):
    """acks.log is unset, missing or unreadable, so the resend target cannot be taken from it."""


def last_logged_ack(path, device_id):
    """The last ack_through the log holds for the device, or None. LogUnavailable when the log cannot be read."""
    if not path:
        raise LogUnavailable("no acks.log path is configured")
    last = None
    try:
        fh = open(path, encoding="utf-8")
    except OSError as exc:
        raise LogUnavailable(f"cannot read acks.log at {path}: {exc.strerror or exc}") from exc
    with fh:
        for raw in fh:
            try:
                rec = json.loads(raw)
            except ValueError:
                continue
            if rec.get("device") == device_id and rec.get("event") == "ack" and isinstance(rec.get("ack_through"), int):
                last = rec["ack_through"]
    return last


def _floor(dev):
    return max(dev.get("ack_through") or 0, dev.get("seq_base") or 0)


def _covered(db, device_id, lo, hi):
    """bytearray c where c[i] is 1 when seq lo+1+i is stored, quarantined or inside a lost range (lo < seq <= hi)."""
    c = bytearray(max(hi - lo, 0))
    span = {"$gt": lo, "$lte": hi}
    for coll in (db.readings, db.quarantine):
        for d in coll.find({"device_id": device_id, "seq": span}, {"seq": 1}):
            c[d["seq"] - lo - 1] = 1
    for d in db.lost.find({"device_id": device_id, "through": {"$gt": lo}, "from": {"$lte": hi}},
                          {"from": 1, "through": 1}):
        a, b = max(d["from"], lo + 1), min(d["through"], hi)
        c[a - lo - 1:b - lo] = b"\x01" * (b - a + 1)
    return c


def advance(db, device_id, log_path=None) -> int:
    """Walk forward from the stored ack_through while the next seq is received; persist and return the result."""
    dev = db.devices.find_one({"_id": device_id}, {"ack_through": 1, "seq_base": 1}) or {}
    stored, a = dev.get("ack_through") or 0, _floor(dev)
    while True:
        block = _covered(db, device_id, a, a + BLOCK)
        n = block.find(0)
        step = BLOCK if n < 0 else n
        a += step
        if n >= 0:
            break
    if a <= stored:
        return stored
    new = db.devices.find_one_and_update({"_id": device_id}, {"$max": {"ack_through": a}},
                                         return_document=ReturnDocument.AFTER, projection={"ack_through": 1})
    if new is None:
        return a
    if new["ack_through"] > stored:
        _log(log_path, "ack", device_id, ack_through=new["ack_through"])
    return new["ack_through"]


def _max_seq(db, device_id):
    best = 0
    for coll in (db.readings, db.quarantine):
        top = coll.find_one({"device_id": device_id, "seq": {"$gt": 0}}, {"seq": 1},
                            sort=[("seq", -1)])
        if top:
            best = max(best, top["seq"])
    return best


def max_seq(db, device_id) -> int:
    """Highest stored or quarantined seq (0 when none)."""
    return _max_seq(db, device_id)


def missing(db, device_id, limit_ranges=MISSING_RANGES, window=WINDOW) -> list:
    """Gaps in (ack_through, max_seq], lowest first, at most `limit_ranges`, only within `window` above ack_through."""
    dev = db.devices.find_one({"_id": device_id}, {"ack_through": 1, "seq_base": 1}) or {}
    ack = _floor(dev)
    hi = min(_max_seq(db, device_id), ack + window)
    if hi <= ack:
        return []
    c = _covered(db, device_id, ack, hi)
    out, i, n = [], 0, len(c)
    while i < n and len(out) < limit_ranges:
        i = c.find(0, i)
        if i < 0:
            break
        j = c.find(1, i)
        j = n if j < 0 else j
        out.append([ack + 1 + i, ack + j])
        i = j
    return out


# ---------------------------------------------------------------- resend_from

def set_resend(db, device_id, from_seq, log_path=None, now=None, target=None) -> int:
    """Ask the box to resend from `from_seq`. The target that clears it is `target` when given, else the last
    ack_through in acks.log (what the box was told before a restore). LogUnavailable when neither exists, so a
    target is never silently taken from from_seq alone. Returns the target."""
    if target is None:
        target = last_logged_ack(log_path, device_id)
        if target is None:
            raise LogUnavailable(f"acks.log holds no ack for {device_id}; pass an explicit target")
    target = max(target, from_seq)
    res = db.devices.update_one({"_id": device_id}, {"$set": {"resend_from": from_seq, "resend_target": target}})
    if not res.matched_count:
        raise KeyError(device_id)
    _log(log_path, "set_resend", device_id, resend_from=from_seq, target=target)
    return target


def _clear_resend(db, device_id, dev, ack, log_path):
    """Clear resend_from once ack_through has reached its target. Returns the still-active resend_from or None."""
    rf = dev.get("resend_from")
    if rf is None:
        return None
    if ack < dev.get("resend_target", rf):
        return rf
    db.devices.update_one({"_id": device_id, "resend_from": rf}, {"$unset": {"resend_from": "", "resend_target": ""}})
    _log(log_path, "clear_resend", device_id, resend_from=rf, ack_through=ack)
    return None


# ---------------------------------------------------------------- stall guard

def _stall_guard(db, device_id, miss, now):
    """Count consecutive replies with the same non-empty `missing`; the sixth raises one P2."""
    if not miss:
        db.devices.update_one({"_id": device_id, "stall_n": {"$gt": 0}}, {"$set": {"stall_n": 0, "stall_sig": None}})
        return
    sig = json.dumps(miss, separators=(",", ":"))
    hit = db.devices.find_one_and_update({"_id": device_id, "stall_sig": sig}, {"$inc": {"stall_n": 1}},
                                         return_document=ReturnDocument.AFTER, projection={"stall_n": 1})
    if hit is None:
        db.devices.update_one({"_id": device_id}, {"$set": {"stall_sig": sig, "stall_n": 1}})
        return
    if hit["stall_n"] == STALL_REPLIES:
        db.box_alerts.update_one(
            {"device_id": device_id, "kind": "ack_stall", "severity": "P2", "day": now.strftime("%Y-%m-%d"),
             "missing": sig},
            {"$inc": {"count": 1}, "$setOnInsert": {"first_at": now}, "$set": {"last_at": now}}, upsert=True)


def reply_fields(db, device_id, log_path=None, now=None) -> dict:
    """The ack fields of a 1.7 batch reply."""
    now = now or datetime.now(timezone.utc)
    dev = db.devices.find_one({"_id": device_id}, {"ack_through": 1, "seq_base": 1, "resend_from": 1,
                                                   "resend_target": 1}) or {}
    ack = dev.get("ack_through") or 0
    miss = missing(db, device_id)
    _stall_guard(db, device_id, miss, now)
    return {"ack_through": ack, "missing": miss, "resend_from": _clear_resend(db, device_id, dev, ack, log_path)}
