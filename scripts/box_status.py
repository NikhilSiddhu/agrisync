"""One-screen, read-only status of a 1.7 box, for the Pi before a bench reflash.

    python -m scripts.box_status --device TEST-BOX-1

Provisioning contract: devices.seq_base = PROV_SEQ0 - 1 when PROV_SEQ0 is the box's first seq (the server
expects seq_base + 1 first). Reflash rule: let the box drain until q_unacked = 0, then set PROV_SEQ0 = next_seq. Never use
ack_through + 1: a stored, quarantined or lost seq above ack_through would be reused.
Writes nothing to any collection.
"""
import argparse
import sys
from datetime import datetime, timezone
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from src.box import acks


def status(db, device_id, now=None) -> dict:
    now = now or datetime.now(timezone.utc)
    dev = db.devices.find_one({"_id": device_id})
    if dev is None:
        raise KeyError(device_id)
    ack = dev.get("ack_through") or 0
    top = db.lost.find_one({"device_id": device_id}, {"through": 1}, sort=[("through", -1)])
    lost_through = top["through"] if top else 0
    top_seq = acks.max_seq(db, device_id)
    last = db.readings.find_one({"device_id": device_id}, sort=[("seq", -1)]) or {}
    at = last.get("received_at")
    if at is not None and at.tzinfo is None:
        at = at.replace(tzinfo=timezone.utc)
    return {"device": device_id, "ack_through": ack, "max_seq": top_seq, "lost_through": lost_through,
            "missing": acks.missing(db, device_id), "q_unacked": last.get("q_unacked"),
            "q_unacked_age_s": int((now - at).total_seconds()) if at else None,
            "firmware": last.get("firmware"), "settings_seq": dev.get("settings_seq"),
            "settings_applied_seq": dev.get("settings_applied_seq"), "resend_from": dev.get("resend_from"),
            "next_seq": max(top_seq, ack, lost_through, dev.get("seq_base") or 0) + 1}


def render(s: dict) -> str:
    rows = [("ack_through", s["ack_through"]), ("max_seq", s["max_seq"]), ("lost through", s["lost_through"]),
            ("missing", s["missing"] or "none"), ("resend_from", s["resend_from"]),
            ("q_unacked", f"{s['q_unacked']} ({s['q_unacked_age_s']} s ago)" if s["q_unacked_age_s"] is not None
             else "no reading"),
            ("firmware", s["firmware"]),
            ("settings_seq / applied", f"{s['settings_seq']} / {s['settings_applied_seq']}"),
            ("next_seq (PROV_SEQ0)", s["next_seq"])]
    return f"{s['device']}\n" + "\n".join(f"  {k:<24}{v}" for k, v in rows)


def main(argv=None) -> int:
    from pymongo import MongoClient

    from src.config import Config
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--device", required=True)
    args = ap.parse_args(argv)
    db = MongoClient(Config.MONGO_URI, serverSelectionTimeoutMS=3000).get_default_database()
    try:
        print(render(status(db, args.device)))
    except KeyError:
        print(f"no such device: {args.device}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
