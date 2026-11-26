"""The local stack's smoke checks, run in-process against the app factory on mongomock.

The same checks (tools/local/smoke.py) run over HTTP against the real stack. Settings, OTA and photos
all run here: a test release is signed with the local OTA k1 and staged canary, and the window gate is
pinned open for the test (the real stack does the same through tools/local/wsgi.py)."""
import json
import stat
from datetime import datetime, timezone

import mongomock
import pytest

from src import db as db_module
from tools.local import keys as local_keys
from tools.local import smoke


@pytest.fixture
def stack(monkeypatch, tmp_path):
    client = mongomock.MongoClient()
    fake_db = client["agrisync_local"]
    monkeypatch.setattr(db_module, "_client", client)
    monkeypatch.setattr(db_module, "_db", fake_db)
    monkeypatch.setattr(db_module, "init_db", lambda app: None)
    secrets = tmp_path / "local" / "secrets"
    monkeypatch.setenv("ROOTSTOCK_SECRETS_DIR", str(secrets))
    monkeypatch.setenv("OTA_ENABLED", "1")
    monkeypatch.setenv("FIRMWARE_DIR", str(tmp_path / "firmware"))
    from src.box import ota
    monkeypatch.setattr(ota, "in_window", lambda now: True)

    from main.app import create_app

    class Cfg:
        MONGO_URI = "mongodb://fake"
        DEVICE_API_KEY = ""
        DEVICE_HMAC_SECRET = "TEST-ONLY"
        PHOTO_DIR = str(tmp_path / "photos")
        ACKS_LOG = str(tmp_path / "acks.log")
        SITE_NAME, SITE_LAT, SITE_LON, SITE_TZ, FLASK_PORT = "Hapur", 28.7, 77.7, "Asia/Kolkata", 5000
        TESTING = True

    app = create_app(Cfg)
    monkeypatch.setattr(db_module, "_db", fake_db)
    return app.test_client(), fake_db, tmp_path


def stage_release(root):
    from scripts import sign_release
    from src.box import ota
    keys = local_keys.ensure(root / "local", ["sim-01"])
    assert keys
    image, elf = root / "image.bin", root / "fw.elf"
    image.write_bytes(b"\xe9" + bytes(range(256)) * 20)
    elf.write_bytes(b"elf")
    sign_release.sign(image, elf, "1.7.1", "1.7.0", 1, 30, root / "local" / "secrets" / "ota-k1.pem", root / "signed",
                      pub=root / "local" / "keys" / "ota-k1.pub.pem")
    now = datetime.now(timezone.utc)
    rel = ota.install_release(root / "signed", by="test", now=now)
    ota.set_stage(rel["sha256"], "canary", by="test", why="test", now=now, db=None)


def test_smoke_passes_in_process(stack):
    client, db, root = stack
    stage_release(root)
    lines = []
    code = smoke.run(smoke.FlaskTransport(client), db=db, root=root / "local", out=lines.append)
    assert code == 0, "\n".join(lines)
    assert lines[-1] == "SMOKE OK"
    text = "\n".join(lines)
    for check in ("PASS health", "PASS batch accepted", "PASS replay stores nothing", "PASS lost range acks",
                  "PASS settings signed and verified", "PASS ota offer, signature and image chunks",
                  "PASS photo stored (201), same bytes again is a duplicate"):
        assert check in text
    assert "SKIP" not in text


def test_smoke_ota_skips_without_a_staged_release(stack):
    client, db, root = stack
    lines = []
    assert smoke.run(smoke.FlaskTransport(client), db=db, root=root / "local", out=lines.append) == 0
    assert any(line.startswith("SKIP ota (no offer") for line in lines)


def test_smoke_twice_in_a_row_is_fine(stack):
    client, db, root = stack
    stage_release(root)
    for _ in range(2):
        assert smoke.run(smoke.FlaskTransport(client), db=db, root=root / "local", out=lambda _l: None) == 0


def test_smoke_fails_when_ack_does_not_advance(stack, monkeypatch):
    client, db, root = stack
    lines = []
    real = smoke.FlaskTransport.post

    def broken(self, path, body, headers):
        status, data = real(self, path, body, headers)
        if isinstance(data, dict) and "ack_through" in data:
            data = {**data, "ack_through": 0}
        return status, data

    monkeypatch.setattr(smoke.FlaskTransport, "post", broken)
    assert smoke.run(smoke.FlaskTransport(client), db=db, root=root / "local", out=lines.append) == 1
    assert any(line.startswith("FAIL batch accepted") for line in lines)


def test_keys_layout_matches_the_firmware_sim(tmp_path):
    local_keys.ensure(tmp_path, devices=["sim-01", "esp32-smoke-01"])
    for dev in ("sim-01", "esp32-smoke-01"):
        d = tmp_path / "keys" / dev
        assert sorted(p.name for p in d.iterdir()) == ["hmac.txt", "release_pub.pem", "settings_pub.pem"]
        hmac_txt = (d / "hmac.txt").read_text()
        assert len(hmac_txt) == 64 and hmac_txt == hmac_txt.lower() and "\n" not in hmac_txt
        bytes.fromhex(hmac_txt)
        for pem in ("release_pub.pem", "settings_pub.pem"):
            assert (d / pem).read_text().startswith("-----BEGIN PUBLIC KEY-----")
        # the key the box signs with is the key the server verifies with
        entry = json.loads((tmp_path / "secrets" / "device-keys.json").read_text())[dev]
        assert entry["key_hex"] == hmac_txt and entry["epoch"] == 1


def test_keys_are_stable_and_private_files_are_closed(tmp_path):
    local_keys.ensure(tmp_path, devices=["sim-01"])
    first = (tmp_path / "keys" / "sim-01" / "hmac.txt").read_text()
    local_keys.ensure(tmp_path, devices=["sim-01", "other-01"])
    assert (tmp_path / "keys" / "sim-01" / "hmac.txt").read_text() == first
    assert (tmp_path / "keys" / "other-01").is_dir()
    for p in (q for q in (tmp_path / "secrets").iterdir() if q.suffix != ".txt"):
        assert stat.S_IMODE(p.stat().st_mode) & 0o077 == 0
    names = {p.name for p in (tmp_path / "secrets").iterdir()}
    assert {"device-keys.json", "settings-key.pem", "ota-k1.pem", "ota-k2.pem"} <= names
    assert (tmp_path / "keys" / "TEST-ONLY.txt").exists()


def test_register_devices_is_idempotent(tmp_path):
    db = mongomock.MongoClient()["agrisync_local"]
    local_keys.register(db, ["sim-01"])
    db.devices.update_one({"_id": "sim-01"}, {"$set": {"ack_through": 9}})
    local_keys.register(db, ["sim-01"])
    doc = db.devices.find_one({"_id": "sim-01"})
    assert doc["protocol"] == "1.7" and doc["status"] == "active" and doc["key_epoch"] == 1
    assert doc["seq_base"] == 0 and "ota_enabled" not in doc
    assert doc["ack_through"] == 9
