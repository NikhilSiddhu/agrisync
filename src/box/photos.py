"""Content-addressed photo store (design 7.7, plan Task 9).

A photo lives at <root>/photos/sha256/<aa>/<sha>.jpg, where <sha> is the sha256 of its bytes and <aa>
its first two hex digits. The photo doc is {_id: sha, sha256, device_id, name, captured_at, tq, aec, agc,
mean, tries, psram, bytes, received_at, season_id: None}. Dedupe is by sha only: the same name with other
bytes is a different photo, the same bytes under another name (or from another box) is the same photo.

A photo carries no clock (no `t` / `tq` on the wire), so captured_at is when it arrived unless the caller
knows better, and `tq` is None.

Writes go tmp -> fsync -> rename, so the final path never holds a partial file. The file is written
before the doc is inserted: a crash in between leaves a file with no doc, which the box's retry repairs
(the retry finds no doc, rewrites the same bytes, inserts). A doc whose file is missing is repaired the
same way.
"""
import hashlib
import os
import re
import uuid
from datetime import datetime

from pymongo.errors import DuplicateKeyError

from src.box import quarantine

MAX_BYTES = 1_000_000                  # a JPEG over 1 MB is not what the camera makes
DEFAULT_QUOTA_GB = 20.0
META_FIELDS = ("aec", "agc", "mean", "tries", "psram")
_INT = re.compile(r"^-?\d{1,9}$")


class Rejected(Exception):
    """The photo cannot be accepted; `status` is the HTTP status, `error` the reply's error string."""

    def __init__(self, status: int, error: str):
        super().__init__(f"{status} {error}")
        self.status, self.error = status, error


def b64_len(n: int) -> int:
    """Length of the base64 of n bytes."""
    return (n + 2) // 3 * 4


def quota_from_gb(gb) -> int:
    try:
        gb = float(gb)
    except (TypeError, ValueError):
        gb = DEFAULT_QUOTA_GB
    return int((gb if gb > 0 else DEFAULT_QUOTA_GB) * 1024 ** 3)


def path_for(root, sha: str):
    return root / "photos" / "sha256" / sha[:2] / f"{sha}.jpg"


def parse_meta(args) -> dict:
    """The exposure diagnostics from the query. Anything that is not a whole number is None, never an
    error: a bad diagnostic must not cost the photo. `tries` is 1..3 or None."""
    out = {}
    for field in META_FIELDS:
        text = args.get(field)
        out[field] = int(text) if isinstance(text, str) and _INT.match(text) else None
    if out["tries"] is not None and not 1 <= out["tries"] <= 3:
        out["tries"] = None
    return out


def _write(path, data: bytes):
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f".{path.name}.{uuid.uuid4().hex}.part")
    try:
        with open(tmp, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, path)
    except BaseException:
        try:
            tmp.unlink()
        except OSError:
            pass
        raise
    try:                                   # make the rename itself durable; best effort
        fd = os.open(path.parent, os.O_RDONLY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
    except OSError:
        pass


def _have_file(path, size: int) -> bool:
    try:
        return path.stat().st_size == size
    except OSError:
        return False


def _used_bytes(db) -> int:
    rows = list(db.photos.aggregate([{"$group": {"_id": None, "n": {"$sum": "$bytes"}}}]))
    return int(rows[0]["n"]) if rows else 0


def store(db, root, device_id, data: bytes, name: str, meta: dict, now: datetime, *,
          quota_bytes: "int | None" = None, captured_at: "datetime | None" = None):
    """-> ("stored" | "already_here", sha256). Raises Rejected(400 | 413 | 507); an OSError from the
    disk propagates (nothing is left at the final path)."""
    if not data:
        raise Rejected(400, "empty body")
    if len(data) > MAX_BYTES:
        raise Rejected(413, "too large")
    if data[:3] != b"\xff\xd8\xff":
        quarantine.put(db, device_id, None, "photo:not_jpeg",
                       {"name": name, "bytes": len(data), "head": data[:16].hex()}, now)
        raise Rejected(400, "not a jpeg")

    sha = hashlib.sha256(data).hexdigest()
    path = path_for(root, sha)

    if db.photos.find_one({"_id": sha}, {"_id": 1}):
        if not _have_file(path, len(data)):
            _write(path, data)
        return "already_here", sha

    limit = quota_bytes if quota_bytes is not None else quota_from_gb(DEFAULT_QUOTA_GB)
    if _used_bytes(db) + len(data) > limit:
        raise Rejected(507, "photo quota full")

    if not _have_file(path, len(data)):
        _write(path, data)
    doc = {"_id": sha, "sha256": sha, "device_id": device_id, "name": name,
           "captured_at": captured_at or now, "tq": None,
           **{f: (meta or {}).get(f) for f in META_FIELDS},
           "bytes": len(data), "received_at": now, "season_id": None}
    try:
        db.photos.insert_one(doc)
    except DuplicateKeyError:              # a concurrent identical upload won the insert
        return "already_here", sha
    return "stored", sha
