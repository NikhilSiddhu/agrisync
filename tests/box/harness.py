"""Replays protocol/1.7 vectors against the Flask app.

A vector is one JSON file (format: protocol/1.7/PROTOCOL.md). This module holds
the parts that are not pytest fixtures: loading, the "subset" matcher, the
frozen clock and the request replayer.
"""
import datetime
import json
import os
import sys
import time
from pathlib import Path

from src.box import kv

PROTOCOL_DIR = Path(__file__).resolve().parents[2] / "protocol" / "1.7"
VECTOR_DIR = PROTOCOL_DIR / "vectors"
KEY_DIR = PROTOCOL_DIR / "keys"
TEST_ONLY_DIR = KEY_DIR / "TEST-ONLY"


def load_vectors(kinds=None):
    out = []
    for path in sorted(VECTOR_DIR.glob("*.json")):
        vec = json.loads(path.read_text(encoding="utf-8"))
        if kinds is None or vec["kind"] in kinds:
            out.append(vec)
    return out


def pending_mark(vec):
    """Vectors the current server cannot satisfy yet carry the number of the
    task that will make them pass. They xfail strictly: when that task lands
    the vector turns into an XPASS failure and the task adds its number to
    DONE_TASKS in tools/make_vectors.py, then regenerates."""
    import pytest
    if vec.get("task") is None:
        return []
    return [pytest.mark.xfail(strict=True, reason=f"Task {vec['task']}")]


# ---------------------------------------------------------------- matching

def _verifies(actual_dict, key, matcher):
    """{"$verifies_body_with": "<pub>.pem"}: this value is an ECDSA signature
    (128 hex r||s) over the sibling "body" string. Server signatures are random, so
    they are checked, not compared."""
    pub = (KEY_DIR / matcher["$verifies_body_with"]).read_bytes()
    body = actual_dict.get("body")
    sig = actual_dict.get(key)
    return isinstance(body, str) and isinstance(sig, str) and kv.verify_body(pub, body, sig)


def to_datetime(epoch):
    return datetime.datetime.fromtimestamp(epoch, datetime.timezone.utc)


def revive(value):
    """Turn {"$ts": epoch} markers in vector state into UTC datetimes, so a
    JSON vector can seed a collection with a time."""
    if isinstance(value, dict):
        if set(value) == {"$ts"}:
            return to_datetime(value["$ts"])
        return {k: revive(v) for k, v in value.items()}
    if isinstance(value, list):
        return [revive(v) for v in value]
    return value


def subset(actual, expected, parent=None, key=None):
    """True when `expected` is contained in `actual`.

    dict: every expected key matches (extra actual keys are fine).
    list: every expected element matches SOME actual element.
    {"$ts": epoch}: a datetime equal to that UTC time (naive = UTC).
    scalar: equality (bool is not an int here).
    """
    if isinstance(expected, dict) and set(expected) == {"$ts"}:
        if not isinstance(actual, datetime.datetime):
            return False
        stamp = actual if actual.tzinfo else actual.replace(tzinfo=datetime.timezone.utc)
        return stamp == to_datetime(expected["$ts"])
    if isinstance(expected, dict) and "$verifies_body_with" in expected:
        return parent is not None and _verifies(parent, key, expected)
    if isinstance(expected, dict):
        if not isinstance(actual, dict):
            return False
        return all(k in actual and subset(actual[k], v, actual, k) for k, v in expected.items())
    if isinstance(expected, list):
        if not isinstance(actual, list):
            return False
        return all(any(subset(a, e) for a in actual) for e in expected)
    if isinstance(expected, bool) or isinstance(actual, bool):
        return type(expected) is type(actual) and expected == actual
    return actual == expected


def _doc_flags(doc):
    flags = list((doc.get("qc") or {}).get("flags") or [])
    flags += list(doc.get("quality_flags") or [])
    return flags


def doc_matches(doc, expected):
    """subset() for a stored document, plus {"$flags": [...]}: the document's
    flags (qc.flags or quality_flags, whichever the server uses) include all of
    these."""
    expected = dict(expected)
    wanted = expected.pop("$flags", [])
    have = _doc_flags(doc)
    return all(f in have for f in wanted) and subset(doc, expected)


# ---------------------------------------------------------------- clock

class _FrozenDatetime(datetime.datetime):
    frozen_ts = 0.0

    @classmethod
    def now(cls, tz=None):
        return datetime.datetime.fromtimestamp(cls.frozen_ts, tz)

    @classmethod
    def utcnow(cls):
        return datetime.datetime.fromtimestamp(cls.frozen_ts, datetime.timezone.utc).replace(tzinfo=None)


def freeze_clock(monkeypatch, epoch):
    """Pin time.time() and datetime.now() for the app's own modules.

    `from datetime import datetime` copies the class into each module, so each
    src.* / main.* module that holds the real class gets the frozen one. A
    module that does `import datetime` and calls datetime.datetime.now() is not
    covered: write `from datetime import datetime` in server code.
    """
    _FrozenDatetime.frozen_ts = float(epoch)
    monkeypatch.setattr(time, "time", lambda: float(epoch))
    for name, mod in list(sys.modules.items()):
        if mod is None or not (name == "main" or name.startswith(("src.", "main."))):
            continue
        if getattr(mod, "datetime", None) is datetime.datetime:
            monkeypatch.setattr(mod, "datetime", _FrozenDatetime)


# ---------------------------------------------------------------- replay

def send(client, request):
    """Send a vector request byte for byte."""
    headers = dict(request.get("headers") or {})
    content_type = headers.pop("Content-Type", None)
    return client.open(
        request["path"], method=request["method"],
        data=request["body"].encode("utf-8"),
        content_type=content_type, headers=headers)


UNSUPPORTED = ()


def seed_releases(fw_dir, releases):
    """Write each `state.releases` entry as a release folder (src/box/ota.py's layout): the image is served as
    is, the manifest and its signature are the vector's own."""
    import base64
    for rel in releases:
        folder = Path(fw_dir) / rel["sha256"]
        folder.mkdir(parents=True)
        (folder / "image.bin").write_bytes(base64.b64decode(rel["image_b64"]))
        (folder / "manifest.kv").write_text(rel["manifest_body"])
        (folder / "manifest.sig").write_text(rel["manifest_sig"])
        (folder / "release.json").write_text(json.dumps({
            "fw": rel["fw"], "fw_num": 0, "sha256": rel["sha256"], "stage": rel["stage"], "key": rel["key"],
            "history": [{"stage": rel["stage"], "at": "seed", "by": "vector", "why": "seed"}]}))


def stored_releases(fw_dir):
    out = []
    for path in sorted(Path(fw_dir).glob("*/release.json")):
        out.append(json.loads(path.read_text()))
    return out


def check_response(resp, db, expect, fw_dir=None):
    """Return a list of human-readable mismatches (empty = pass)."""
    problems = []
    if resp.status_code != expect["status"]:
        problems.append(f"status {resp.status_code} != {expect['status']}")
    for name in expect.get("headers", []):
        if name not in resp.headers:
            problems.append(f"missing header {name}")
    body = resp.get_json(silent=True)
    if "json" in expect and not subset(body, expect["json"]):
        problems.append(f"json {body!r} does not contain {expect['json']!r}")
    if "text" in expect and resp.get_data(as_text=True) != expect["text"]:
        problems.append(f"text {resp.get_data(as_text=True)[:80]!r} != {expect['text'][:80]!r}")
    for k in expect.get("json_absent", []):
        if isinstance(body, dict) and k in body:
            problems.append(f"json has {k!r} but must not")
    for k, n in (expect.get("json_len") or {}).items():
        if not isinstance(body, dict) or not isinstance(body.get(k), list) or len(body[k]) != n:
            problems.append(f"json[{k!r}] length != {n}")
    for exp in expect.get("releases", []):
        if not any(subset(r, exp) for r in stored_releases(fw_dir or os.environ["FIRMWARE_DIR"])):
            problems.append(f"releases: none matches {exp!r}")
    for coll, want in (expect.get("db") or {}).items():
        docs = list(db[coll].find({}))
        if "count" in want and len(docs) != want["count"]:
            problems.append(f"{coll}: {len(docs)} docs != {want['count']}")
        for exp in want.get("has", []):
            if not any(doc_matches(d, exp) for d in docs):
                problems.append(f"{coll}: no doc matches {exp!r}")
    return problems
