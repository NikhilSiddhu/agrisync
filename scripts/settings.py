"""Show or change a 1.7 box's settings overrides (design 7.5).

    python -m scripts.settings --device TEST-BOX-1 show
    python -m scripts.settings --device TEST-BOX-1 set ota_enabled=0 --why provision

`show` is read-only. `set` writes the device override, queues a `cli: <user> <why>` reason and forces a new
signed seq on the box's next reply. Provisioning step for every real box: `set ota_enabled=0 --why provision`
(a device with no override signs ota_enabled=1 while the server's OTA_ENABLED is on; the global default is 0).
Emergency fix: set ota_enabled=1, wait for settings_applied_seq to reach the new seq, stage the release `field`,
watch for ok:<ver>, then set ota_enabled=0.
Exit codes: 0 ok, 1 no such device, 2 bad arguments, 3 the database could not be reached or failed.
"""
import argparse
import getpass
import os
import sys
from pathlib import Path

from dotenv import load_dotenv
from pymongo.errors import PyMongoError

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from src.config import ota_enabled_global  # noqa: E402

SETTABLE = {"ota_enabled": (0, 1)}


def _connect():
    from pymongo import MongoClient

    from src.config import Config
    return MongoClient(Config.MONGO_URI, serverSelectionTimeoutMS=3000).get_default_database()


def _show(db, device_id, dev):
    last = db.settings_log.find_one({"device_id": device_id}, sort=[("seq", -1)])
    override = f"{dev['ota_enabled']} (set)" if "ota_enabled" in dev else "not set (defaults to 1)"
    print(f"device: {device_id}")
    print(f"signed seq: {dev.get('settings_seq') or 0}")
    print(f"applied seq: {dev.get('settings_applied_seq') or 0}")
    print(f"ota_enabled override: {override}")
    print(f"global OTA_ENABLED: {int(ota_enabled_global())}")
    if dev.get("settings_force"):
        print(f"pending new seq: {'; '.join(dev.get('settings_reasons') or [])}")
    if last:
        print(f"last signed: seq {last['seq']} at {last['signed_at']} ({last.get('reason')})")
        print("values: " + ";".join(f"{k}={v}" for k, v in last["values"].items()))


def main(argv=None, db=None) -> int:
    load_dotenv()                      # the same .env the app reads, so `show` reports what the server uses
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--device", required=True)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("show")
    st = sub.add_parser("set")
    st.add_argument("assignment", help="ota_enabled=0|1")
    st.add_argument("--why", required=True)
    args = ap.parse_args(argv)
    key = value = None
    if args.cmd == "set":
        key, _, raw = args.assignment.partition("=")
        if key not in SETTABLE or raw not in {str(v) for v in SETTABLE[key]}:
            print(f"cannot set {args.assignment!r}: only ota_enabled=0|1", file=sys.stderr)
            return 2
        if not args.why.strip():
            print("--why must not be empty", file=sys.stderr)
            return 2
        value = int(raw)
    try:
        db = db if db is not None else _connect()
        dev = db.devices.find_one({"_id": args.device, "protocol": "1.7"})
        if dev is None:
            print(f"no such device: {args.device}", file=sys.stderr)
            return 1
        if args.cmd == "show":
            _show(db, args.device, dev)
            return 0
        reason = f"cli: {getpass.getuser()} {args.why.strip()}"
        db.devices.update_one({"_id": args.device}, {"$set": {key: value, "settings_force": True},
                                                     "$push": {"settings_reasons": reason}})
    except PyMongoError as exc:
        print(f"database error: {type(exc).__name__}: {exc}".splitlines()[0], file=sys.stderr)
        return 3
    print(f"{args.device}: {key}={value}; a new signed seq goes out on the next reply ({reason})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
