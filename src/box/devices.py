"""Device registry: which 1.7 box may sign, and with which key.

The keys live in a secrets file outside the database and outside git:
<ROOTSTOCK_SECRETS_DIR or $CREDENTIALS_DIRECTORY>/device-keys.json
    {device_id: {"epoch": int, "key_hex": str}}
The `devices` document says which epoch is current; a key whose epoch is not
the document's is treated as absent.
"""
import json
import os
from pathlib import Path

from src.db import get_db

KEY_FILE = "device-keys.json"
KEY_BYTES = 32


def _secrets_path():
    base = os.environ.get("ROOTSTOCK_SECRETS_DIR") or os.environ.get("CREDENTIALS_DIRECTORY")
    return Path(base) / KEY_FILE if base else None


def _load_file() -> dict:
    path = _secrets_path()
    if path is None:
        return {}
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    return data if isinstance(data, dict) else {}


def _key_from(entry, doc):
    if not isinstance(entry, dict) or not isinstance(doc, dict):
        return None
    if doc.get("status") != "active" or doc.get("protocol") != "1.7":
        return None
    epoch = entry.get("epoch")
    if isinstance(epoch, bool) or epoch != doc.get("key_epoch"):
        return None
    try:
        key = bytes.fromhex(entry.get("key_hex", ""))
    except (TypeError, ValueError):
        return None
    return key if len(key) == KEY_BYTES else None


def protocol_of(device_id: str):
    """The device document's protocol ("1.x" or "1.7"), None when there is no document."""
    doc = get_db().devices.find_one({"_id": device_id}, {"protocol": 1})
    return doc.get("protocol") if doc else None


def key_for(device_id: str) -> bytes | None:
    """The device's current 32-byte key, or None for anything short of a fully valid entry."""
    if not isinstance(device_id, str) or not device_id:
        return None
    doc = get_db().devices.find_one({"_id": device_id})
    return _key_from(_load_file().get(device_id), doc)


def active_keys() -> dict[str, bytes]:
    out = {}
    entries = _load_file()
    for doc in get_db().devices.find({"protocol": "1.7", "status": "active"}):
        key = _key_from(entries.get(doc["_id"]), doc)
        if key is not None:
            out[doc["_id"]] = key
    return out
