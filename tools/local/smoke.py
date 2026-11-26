#!/usr/bin/env python3
"""Smoke test for the local field-box stack. Exit 0 and a last line `SMOKE OK` when it passes.

    .venv/bin/python tools/local/smoke.py [--base http://127.0.0.1:5001]

Each run provisions its own throw-away TEST device (smoke-<hex>), so it can be repeated against the
same database. Run tools/local/publish_test_release.sh first or the ota check prints SKIP. Checks for code
that is missing print `SKIP <check> (lands with Task N)` and do not fail the run. tests/local/test_smoke_contract.py runs the same checks in-process.
"""
import argparse
import base64
import contextlib
import io
import hashlib
import hmac
import importlib.util
import json
import os
import secrets
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from tools.local import keys as local_keys  # noqa: E402

LANDS_WITH = {"settings": 6, "ota": 7, "photos": 9}
CHUNK = 3072     # src/api/firmware.MAX_CHUNK


def code_present(name: str) -> bool:
    try:
        return importlib.util.find_spec(f"src.box.{name}") is not None
    except ImportError:
        return False


class HttpTransport:
    def __init__(self, base):
        self.base = base.rstrip("/")

    def _call(self, req):
        try:
            with urllib.request.urlopen(req, timeout=15) as resp:
                status, raw = resp.status, resp.read()
        except urllib.error.HTTPError as exc:
            status, raw = exc.code, exc.read()
        return status, _decode(raw)

    def get(self, path, headers=None):
        return self._call(urllib.request.Request(self.base + path, headers=headers or {}))

    def post(self, path, body, headers):
        return self._call(urllib.request.Request(self.base + path, data=body, headers=headers, method="POST"))


class FlaskTransport:
    def __init__(self, client):
        self.client = client

    def get(self, path, headers=None):
        r = self.client.get(path, headers=headers or {})
        return r.status_code, _decode(r.data)

    def post(self, path, body, headers):
        r = self.client.post(path, data=body, headers=headers)
        return r.status_code, _decode(r.data)


def _decode(raw: bytes):
    try:
        data = json.loads(raw)
    except ValueError:
        return raw
    return data if isinstance(data, dict) else raw      # a chunk is base64 text: never let digits parse as a number


def xsig(key_hex: str, ts: int, payload: bytes) -> str:
    mac = hmac.new(bytes.fromhex(key_hex), f"{ts}.".encode() + payload, hashlib.sha256).hexdigest()
    return f"{ts}.{mac}"


def reading(device, seq, now, boot=1):
    return {
        "device_id": device, "seq": seq, "tq": "synced", "ts_src": "cntp", "sync_age_s": 120,
        "boot": boot, "up_s": seq * 300, "sampled_at": now - 60 * (40 - seq),
        "sht_temp_c": 28.4, "sht_rh_pct": 61.2, "sht_heater_s_ago": 3600,
        "air_temp_c": 28.3, "humidity_pct": 61.0, "pressure_hpa": 1008.3,
        "canopy_temp_c": 27.1, "soil_temp_c": 24.6, "soil_kpa": 31.5, "leaf_wet_mv": 412,
        "rain_tips": 0, "rain_wet": 0.0, "sky_temp_c": 12.5, "ir_amb_c": 27.0, "panel_v": None,
        "battery_v": 12.9, "power_state": 0,
        "sens": {"sht": "ok", "bme": "ok", "mlx": "ok", "soil": "ok", "leaf": "ok", "rain": "ok"},
        "modem_steps": {"attach": 1, "pdp": 1, "http": 1},
        "crash": None, "reset": None, "core": "3.3.13", "idf": "5.5.6", "firmware": "1.7.0",
        "rssi": -75, "free_heap": 182340, "min_heap": 150120, "flash_free_kb": 1920,
        "interval_s": 300, "set_seq": 0, "q_unacked": 0, "ota_state": None}


class Smoke:
    def __init__(self, transport, key_hex, device, root, out):
        self.t, self.key, self.device, self.root, self.out = transport, key_hex, device, Path(root), out
        self.failed = 0
        self.last_reply = {}
        self.settings_offer = self.ota_offer = None

    def ok(self, name):
        self.out(f"PASS {name}")

    def fail(self, name, why):
        self.failed += 1
        self.out(f"FAIL {name}: {why}")

    def skip(self, name):
        self.out(f"SKIP {name} (lands with Task {LANDS_WITH[name]})")

    def post_batch(self, body):
        data = json.dumps(body, separators=(",", ":")).encode()
        status, reply = self.t.post("/api/v1/sensors/readings/batch", data, {
            "Content-Type": "application/json", "X-Sig": xsig(self.key, int(time.time()), data)})
        if isinstance(reply, dict):
            self.last_reply = reply
            self.settings_offer = reply.get("settings") or self.settings_offer
            self.ota_offer = reply.get("ota") or self.ota_offer
        return status, reply

    def expect(self, name, status, reply, **want):
        bad = [] if status == 200 else [f"status {status}"]
        if not isinstance(reply, dict):
            bad.append(f"reply {reply!r}")
        else:
            bad += [f"{k}={reply.get(k)!r}, wanted {v!r}" for k, v in want.items() if reply.get(k) != v]
        self.fail(name, "; ".join(bad)) if bad else self.ok(name)

    # ---- checks

    def health(self):
        status, reply = self.t.get("/health")
        if status == 200 and isinstance(reply, dict) and reply.get("status") == "ok":
            self.ok("health")
        else:
            self.fail("health", f"{status} {reply!r}")

    def batch(self):
        now = int(time.time())
        self.first = [reading(self.device, s, now) for s in (1, 2, 3)]
        status, reply = self.post_batch(self.first)
        self.expect("batch accepted", status, reply, stored=3, ack_through=3)

    def replay(self):
        status, reply = self.post_batch(self.first)
        self.expect("replay stores nothing", status, reply, stored=0, duplicate=3, ack_through=3)

    def lost(self):
        now = int(time.time())
        status, reply = self.post_batch({"device_id": self.device, "lost": [[4, 6]],
                                         "readings": [reading(self.device, s, now) for s in (7, 8)]})
        self.expect("lost range acks", status, reply, stored=2, ack_through=8, missing=[])

    def settings(self):
        if not code_present("settings"):
            return self.skip("settings")
        from src.box import kv
        offer = self.settings_offer or {}
        pub = (self.root / "keys" / "settings.pub.pem").read_bytes()
        if not (offer.get("body") and kv.verify_body(pub, offer["body"], offer.get("sig", ""))):
            return self.fail("settings", f"no settings in a batch reply that verify with settings_pub.pem: {offer!r}")
        values = kv.decode(offer["body"])
        if str(values.get("seq")) != str(offer.get("seq")) or str(values.get("ota_enabled")) != "1":
            return self.fail("settings", f"body {offer['body']!r} disagrees with seq {offer.get('seq')!r} or ota_enabled=1")
        self.ok("settings signed and verified")

    def _download(self, m):
        """Every chunk of the image the manifest names, decoded."""
        image = b""
        while len(image) < int(m["size"]):
            path = (f"/api/v1/firmware/chunk?v={m['fw']}&off={len(image)}"
                    f"&len={min(CHUNK, int(m['size']) - len(image))}&device={self.device}")
            status, data = self.t.get(path, {"X-Sig": xsig(self.key, int(time.time()), path.encode())})
            if status != 200 or not isinstance(data, (bytes, bytearray)):
                raise ValueError(f"chunk at {len(image)} gave {status}")
            image += base64.b64decode(data, validate=True)
        return image

    def ota(self):
        if not code_present("ota"):
            return self.skip("ota")
        offer = self.ota_offer
        if not offer:
            return self.out("SKIP ota (no offer: stage a test release first, tools/local/publish_test_release.sh)")
        from src.box import kv
        pub = (self.root / "keys" / f"ota-{offer.get('key', 'k1')}.pub.pem").read_bytes()
        if not kv.verify_body(pub, offer.get("body", ""), offer.get("sig", "")):
            return self.fail("ota offer", "manifest signature does not verify with the TEST key")
        m = kv.decode(offer["body"])
        try:
            image = self._download(m)
        except ValueError as exc:
            return self.fail("ota offer and chunks", str(exc))
        if hashlib.sha256(image).hexdigest() == m["sha256"] and len(image) == int(m["size"]):
            self.ok("ota offer, signature and image chunks")
        else:
            self.fail("ota offer and chunks", "downloaded bytes do not match the manifest sha256")

    def photos(self):
        if not code_present("photos"):
            return self.skip("photos")
        jpeg = b"\xff\xd8\xff\xe0" + secrets.token_bytes(48) + b"\xff\xd9"     # unique per run: a new sha
        body = base64.b64encode(jpeg)
        path = f"/api/v1/photos?device={self.device}&name=img_00001_000001.jpg&enc=b64"

        def post():
            return self.t.post(path, body, {"Content-Type": "text/plain",
                                            "X-Sig": xsig(self.key, int(time.time()), body)})
        status, reply = post()
        sha = hashlib.sha256(jpeg).hexdigest()
        if status != 201 or not isinstance(reply, dict) or reply.get("sha256") != sha:
            return self.fail("photo stored", f"{status} {reply!r}")
        status, reply = post()
        if status == 200 and isinstance(reply, dict) and reply.get("status") == "already_here":
            self.ok("photo stored (201), same bytes again is a duplicate")
        else:
            self.fail("photo duplicate", f"{status} {reply!r}")


def run(transport, db, root, out=print, device=None) -> int:
    """All checks. `db` registers the throw-away device; `root` is the .local directory."""
    device = device or f"smoke-{secrets.token_hex(4)}"
    key_hex = local_keys.ensure(root, [device])[device]
    local_keys.register(db, [device])
    if code_present("settings"):            # the real provisioning CLI, so the first signed settings say ota_enabled=1
        from scripts import settings as settings_cli
        with contextlib.redirect_stdout(io.StringIO()):
            settings_cli.main(["--device", device, "set", "ota_enabled=1", "--why", "local smoke"], db=db)
    s = Smoke(transport, key_hex, device, root, out)
    s.health()
    s.batch()
    s.replay()
    s.lost()
    s.settings()
    s.ota()
    s.photos()
    out("SMOKE OK" if not s.failed else f"SMOKE FAILED ({s.failed})")
    return 1 if s.failed else 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--base", default="http://127.0.0.1:5001")
    ap.add_argument("--root", default=str(Path(__file__).resolve().parents[2] / ".local"))
    ap.add_argument("--mongo-uri", default=os.environ.get("MONGO_URI", "mongodb://127.0.0.1:27018/agrisync_local"))
    a = ap.parse_args(argv)
    from pymongo import MongoClient
    db = MongoClient(a.mongo_uri, serverSelectionTimeoutMS=3000).get_default_database()
    return run(HttpTransport(a.base), db, Path(a.root))


if __name__ == "__main__":
    sys.exit(main())
