"""Quarantine: a record the server cannot accept is kept raw, with the reason, and still
counts as received (design 7.3, 01's rule), so the box's ack never stalls on one bad record.

`box_alerts` below is the smallest possible hook for the alert rules; routing (P1 pages, P2
digests) is not Task 4's.
"""
import json
from datetime import datetime

import bson
from bson.errors import InvalidDocument
from pymongo.errors import DuplicateKeyError

P1_REASONS = {"seq_conflict"}


def _day(now: datetime) -> str:
    return now.strftime("%Y-%m-%d")


def _raise_alert(db, device_id, seq, reason, now):
    """seq_conflict: one P1 per record. Any other reason: one P2 per kind of reason a day."""
    kind = reason.split(":", 1)[0]
    if reason in P1_REASONS:
        key = {"device_id": device_id, "kind": reason, "seq": seq, "severity": "P1"}
    else:
        key = {"device_id": device_id, "kind": f"quarantine:{kind}", "day": _day(now), "severity": "P2"}
    db.box_alerts.update_one(key, {"$inc": {"count": 1}, "$setOnInsert": {"first_at": now, "reason": reason},
                                   "$set": {"last_at": now}}, upsert=True)


def put(db, device_id: str, seq: "int | None", reason: str, raw, now: datetime) -> bool:
    """Store one rejected record. False when this (device, seq) is already quarantined
    (a resend); the record then counts as a duplicate, not a second row."""
    doc = {"device_id": device_id, "seq": seq, "reason": reason, "raw": raw, "received_at": now}
    try:
        bson.encode(doc)
    except (OverflowError, InvalidDocument):
        # The record that cannot be stored is kept as text, so the evidence survives.
        doc["raw"] = json.dumps(raw, default=str)
    if seq is not None and db.quarantine.find_one({"device_id": device_id, "seq": seq}, {"_id": 1}):
        return False
    try:
        db.quarantine.insert_one(doc)
    except DuplicateKeyError:
        return False
    _raise_alert(db, device_id, seq, reason, now)
    return True
