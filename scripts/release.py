"""Stage, halt, pin and force-offer OTA releases (design 8.4).

    python3 scripts/release.py list
    python3 scripts/release.py stage <sha> bench|canary|field|halted|retired
    python3 scripts/release.py kill | unkill
    python3 scripts/release.py pin <sha> | unpin <sha>
    python3 scripts/release.py force-offer <sha> --device D --once
    python3 scripts/release.py alerts [--device D]
    python3 scripts/release.py resolve --device D [--kind K] --why TEXT

`kill` stops every offer and writes ota_enabled=0 into each 1.7 box's settings. `pin` marks the season image:
it is never deleted and cannot be retired until unpinned. `force-offer` skips only the settings ota_enabled gate
and the 24 h install gate, for one offer to one box within an hour; the kill switch, window, battery, power,
rssi and open-P1 gates still apply; it refuses a release that is not at canary or field.
`alerts` lists open P1/P2 box_alerts. An open P1 stops every later offer to that box until `resolve` closes it
(do that only after judging the alert).
"""
import argparse
import getpass
import sys
from datetime import datetime, timezone
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from dotenv import load_dotenv  # noqa: E402

load_dotenv()

from src.box import ota  # noqa: E402


def main(argv=None, db=None, now=None, out=print):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("list")
    p = sub.add_parser("stage")
    p.add_argument("sha")
    p.add_argument("stage", choices=ota.STAGES)
    p.add_argument("--why", default="release.py")
    sub.add_parser("kill")
    sub.add_parser("unkill")
    for name in ("pin", "unpin"):
        sub.add_parser(name).add_argument("sha")
    p = sub.add_parser("force-offer")
    p.add_argument("sha")
    p.add_argument("--device", required=True)
    p.add_argument("--once", action="store_true", required=True, help="required: a force-offer is always one offer")
    p = sub.add_parser("alerts")
    p.add_argument("--device")
    p = sub.add_parser("resolve")
    p.add_argument("--device", required=True)
    p.add_argument("--kind")
    p.add_argument("--why", required=True)
    args = ap.parse_args(argv)
    now = now or datetime.now(timezone.utc)
    by = getpass.getuser()
    if db is None and args.cmd != "list" and args.cmd not in ("pin", "unpin"):
        from pymongo import MongoClient    # the CLI has no Flask app, so src.db.init_db was never called
        from src.config import Config
        db = MongoClient(Config.MONGO_URI, serverSelectionTimeoutMS=3000).get_default_database()
    try:
        if args.cmd == "list":
            for r in ota.list_releases():
                out(f"{r['sha256'][:12]}  {r['fw']:<8} {r['stage']:<8} {r['key']}{'  PINNED' if r.get('pinned') else ''}")
        elif args.cmd == "stage":
            r = ota.set_stage(args.sha, args.stage, by=by, why=args.why, now=now, db=db)
            out(f"{r['fw']} -> {r['stage']}")
        elif args.cmd == "kill":
            out(f"kill switch ON: {ota.kill(db, by=by, now=now)} box settings set to ota_enabled=0")
        elif args.cmd == "unkill":
            ota.unkill(db, by=by, now=now)
            out("kill switch cleared (box settings stay ota_enabled=0 until set back)")
        elif args.cmd in ("pin", "unpin"):
            r = ota.set_pinned(args.sha, args.cmd == "pin", by=by, now=now)
            out(f"{r['fw']} {'pinned' if r['pinned'] else 'unpinned'}")
        elif args.cmd == "alerts":
            query = {"severity": {"$in": ["P1", "P2"]}, "resolved": {"$ne": True}}
            if args.device:
                query["device_id"] = args.device
            for a in db.box_alerts.find(query).sort([("device_id", 1), ("severity", 1), ("kind", 1)]):
                out(f"{a['severity']}  {a['device_id']}  {a['kind']}  count={a.get('count', 1)}  "
                    f"last={a.get('last_at')}  {a.get('reason') or a.get('state') or ''}".rstrip())
        elif args.cmd == "resolve":
            query = {"device_id": args.device, "severity": {"$in": ["P1", "P2"]}, "resolved": {"$ne": True}}
            if args.kind:
                query["kind"] = args.kind
            res = db.box_alerts.update_many(query, {"$set": {"resolved": True, "resolved_by": by, "resolved_at": now,
                                                             "resolved_why": args.why}})
            out(f"resolved {res.modified_count} alert(s) for {args.device}")
        else:
            rel = ota.get_release(args.sha)
            if rel is not None and rel["stage"] not in ota.OFFERED_STAGES:
                raise ValueError(f"release {rel['fw']} is at stage {rel['stage']}: only a release at canary or field "
                                 f"can be force-offered")
            ota.force_offer(db, args.sha, args.device, by=by, now=now)
            out(f"one offer of {args.sha[:12]} to {args.device}, expires in 1 h")
    except (ValueError, PermissionError) as exc:
        print(f"release: refused: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
