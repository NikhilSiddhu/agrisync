"""Ask a restored box to resend from a seq (design 7.4).

    python -m scripts.set_resend --device TEST-BOX-1 --from-seq 41

Used after a database restore. The 1.7 reply then carries resend_from until ack_through reaches the
target (the last ack_through in acks.log, or --target N).
It refuses (exit 3) when acks.log cannot be read and no --target is given; the box closes the gap by resending what it still holds
and declaring the rest `lost`. Each set and clear is written to acks.log.
"""
import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from src.box import acks


def _connect():
    from pymongo import MongoClient

    from src.config import Config
    return MongoClient(Config.MONGO_URI, serverSelectionTimeoutMS=3000).get_default_database()


def main(argv=None) -> int:
    from src.config import Config
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--device", required=True)
    ap.add_argument("--from-seq", required=True, type=int)
    ap.add_argument("--target", type=int, help="clear once ack_through reaches this; overrides the acks.log value")
    ap.add_argument("--log", default=Config.ACKS_LOG, help="acks.log path (default: config ACKS_LOG)")
    args = ap.parse_args(argv)
    if args.from_seq < 1:
        print("--from-seq must be at least 1", file=sys.stderr)
        return 2
    try:
        target = acks.set_resend(_connect(), args.device, args.from_seq, log_path=args.log, target=args.target)
    except acks.LogUnavailable as exc:
        print(f"refusing: {exc}. Fix the log or give --target N.", file=sys.stderr)
        return 3
    except KeyError:
        print(f"no such device: {args.device}", file=sys.stderr)
        return 1
    print(f"{args.device}: resend_from={args.from_seq}, clears once ack_through >= {target}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
