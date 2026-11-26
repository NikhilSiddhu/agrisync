"""Fixtures for the protocol vectors: a mongomock app, a frozen clock, and the
TEST-ONLY secrets directory (never a real one)."""
import json

import mongomock
import pytest

from src import db as db_module
from tests.box import harness


@pytest.fixture
def vector_env(monkeypatch, tmp_path):
    """Build an app + test client + db for one vector's `state`.

    Returns a function: env(vec) -> (client, db). Setup requests are the
    caller's job (test_vectors.replay), so this stays about state only.
    """
    def build(vec):
        fake_client = mongomock.MongoClient()
        fake_db = fake_client["agrisync_vectors"]
        monkeypatch.setattr(db_module, "_client", fake_client)
        monkeypatch.setattr(db_module, "_db", fake_db)
        monkeypatch.setattr(db_module, "init_db", lambda app: None)

        state = vec.get("state") or {}
        monkeypatch.setenv("OTA_ENABLED", "1")      # the vectors assume the switch is on unless their env says 0
        for key, value in (state.get("env") or {}).items():
            monkeypatch.setenv(key, str(value))
        monkeypatch.setenv("ROOTSTOCK_SECRETS_DIR", str(harness.TEST_ONLY_DIR))
        legacy_secret = (harness.TEST_ONLY_DIR / "legacy-secret.txt").read_text().strip()
        photo_dir = tmp_path / "photos"
        fw_dir = tmp_path / "firmware"
        monkeypatch.setenv("FIRMWARE_DIR", str(fw_dir))
        harness.seed_releases(fw_dir, state.get("releases") or [])

        from main.app import create_app

        class VectorConfig:
            MONGO_URI = "mongodb://fake"
            DEVICE_API_KEY = ""
            DEVICE_HMAC_SECRET = legacy_secret
            PHOTO_DIR = str(photo_dir)
            ACKS_LOG = str(tmp_path / "acks.log")
            SITE_NAME = "Hapur"
            SITE_LAT = 28.7170
            SITE_LON = 77.7740
            SITE_TZ = "Asia/Kolkata"
            FLASK_PORT = 5000
            TESTING = True

        app = create_app(VectorConfig)
        monkeypatch.setattr(db_module, "_db", fake_db)
        for coll, docs in (state.get("collections") or {}).items():
            if docs:
                fake_db[coll].insert_many([harness.revive(dict(d)) for d in docs])
        harness.freeze_clock(monkeypatch, vec["now"])
        return app.test_client(), fake_db

    return build
