#!/usr/bin/env python3
"""TEST-ONLY key material and device registration for the local field-box stack.

    keys.py ensure   --root .local --device sim-01 [--device ...]
    keys.py register --root .local --mongo-uri mongodb://127.0.0.1:27018/agrisync_local --device sim-01 ...

Layout under ROOT (all of it TEST ONLY, never provisioned to a real box, git-ignored):
    secrets/device-keys.json   {device: {epoch, key_hex}}   what the server reads (ROOTSTOCK_SECRETS_DIR)
    secrets/settings-key.pem   settings signing key         (named as protocol/1.7/keys/TEST-ONLY/)
    secrets/ota-k1.pem, ota-k2.pem                          OTA release keys
    keys/<device>/hmac.txt, settings_pub.pem, release_pub.pem
                               exactly what the firmware sim's `rootstock` mode reads
                               (hmac.txt = 64 hex chars, no newline; the PEMs are SubjectPublicKeyInfo;
                               release_pub.pem is OTA k1)
    keys/settings.pub.pem, ota-k1.pub.pem, ota-k2.pub.pem   public halves, for smoke.py
Existing files are never overwritten, so a second run changes nothing.
"""
import argparse
import json
import os
import secrets
import sys
from pathlib import Path

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec

EPOCH = 1
BANNER = ("TEST ONLY: made by tools/local/keys.py for the local stack on the Mac. "
          "Never provisioned to a real box, never used anywhere real.\n")
DEFAULT_DEVICES = ("sim-01", "esp32-smoke-01")    # sim-01 is ours; esp32-smoke-01 is the firmware mock's id


def _write(path: Path, data: bytes, mode: int):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, mode)
    with os.fdopen(fd, "wb") as fh:
        fh.write(data)
    os.chmod(path, mode)


def _keypair(secrets_dir: Path, keys_dir: Path, private_name: str, public_name: str):
    """Make the pair once; later runs keep it. Returns the public PEM bytes."""
    priv_path, pub_path = secrets_dir / private_name, keys_dir / public_name
    if priv_path.exists():
        key = serialization.load_pem_private_key(priv_path.read_bytes(), None)
    else:
        key = ec.generate_private_key(ec.SECP256R1())
        pem = key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                serialization.NoEncryption())
        _write(priv_path, BANNER.encode() + pem, 0o600)
    pub = key.public_key().public_bytes(serialization.Encoding.PEM,
                                        serialization.PublicFormat.SubjectPublicKeyInfo)
    if not pub_path.exists():
        _write(pub_path, pub, 0o644)
    return pub


def device_keys(root: Path) -> dict:
    try:
        data = json.loads((Path(root) / "secrets" / "device-keys.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    return data if isinstance(data, dict) else {}


def ensure(root, devices=DEFAULT_DEVICES) -> dict:
    """Create what is missing. Returns {device: key_hex}."""
    root = Path(root)
    secrets_dir, keys_dir = root / "secrets", root / "keys"
    for d in (secrets_dir, keys_dir):
        d.mkdir(parents=True, exist_ok=True)
    os.chmod(secrets_dir, 0o700)
    for d in (secrets_dir, keys_dir):
        if not (d / "TEST-ONLY.txt").exists():
            _write(d / "TEST-ONLY.txt", BANNER.encode(), 0o644)

    settings_pub = _keypair(secrets_dir, keys_dir, "settings-key.pem", "settings.pub.pem")
    k1_pub = _keypair(secrets_dir, keys_dir, "ota-k1.pem", "ota-k1.pub.pem")
    _keypair(secrets_dir, keys_dir, "ota-k2.pem", "ota-k2.pub.pem")

    table = device_keys(root)
    changed = False
    for dev in devices:
        if dev not in table:
            table[dev] = {"epoch": EPOCH, "key_hex": secrets.token_hex(32)}
            changed = True
    if changed or not (secrets_dir / "device-keys.json").exists():
        tmp = secrets_dir / "device-keys.json.part"
        tmp.unlink(missing_ok=True)
        _write(tmp, (json.dumps(table, indent=2) + "\n").encode(), 0o600)
        tmp.replace(secrets_dir / "device-keys.json")

    for dev in devices:
        d = keys_dir / dev
        d.mkdir(exist_ok=True)
        for name, data in (("hmac.txt", table[dev]["key_hex"].encode()),
                           ("settings_pub.pem", settings_pub), ("release_pub.pem", k1_pub)):
            if not (d / name).exists():
                _write(d / name, data, 0o644)
    return {dev: table[dev]["key_hex"] for dev in devices}


def register(db, devices):
    """Create the device documents. Counters and the ota_enabled override of an existing device are kept.
    ota_enabled is not set here: provisioning goes through the settings CLI (up.sh, smoke.py)."""
    for dev in devices:
        db.devices.update_one({"_id": dev}, {"$set": {
            "protocol": "1.7", "key_epoch": EPOCH, "status": "active", "seq_base": 0}}, upsert=True)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("cmd", choices=["ensure", "register"])
    ap.add_argument("--root", default=".local")
    ap.add_argument("--device", action="append")
    ap.add_argument("--mongo-uri", default="mongodb://127.0.0.1:27018/agrisync_local")
    a = ap.parse_args(argv)
    devices = a.device or list(DEFAULT_DEVICES)
    if a.cmd == "ensure":
        ensure(a.root, devices)
        print(f"keys ready in {Path(a.root).resolve()}/keys (TEST ONLY): {', '.join(devices)}")
        return 0
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
    from pymongo import MongoClient
    client = MongoClient(a.mongo_uri, serverSelectionTimeoutMS=3000)
    from src.db import ensure_box_indexes
    ensure_box_indexes(client.get_default_database())      # real Mongo only: mongomock cannot build these
    register(client.get_default_database(), devices)
    print(f"registered {', '.join(devices)} in {client.get_default_database().name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
