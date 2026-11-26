"""scripts/pi_check.py: the read-only Pi health check. TEST-ONLY keys and data; shell/network probes are faked."""
import hashlib
import json
import re
import shutil
from datetime import datetime, timedelta, timezone

import mongomock
import pytest

from scripts import pi_check
from src import db as db_module
from tests.box import harness

NOW = datetime(2026, 11, 26, 10, 0, tzinfo=timezone.utc)
D = "TEST-BOX-1"


class FakeProbes:
    def __init__(self, **kw):
        self.units = {"agrisync-api": "active", "agrisync-dashboard": "active"}
        self.units.update(kw.get("units", {}))
        self.mongo = kw.get("mongo", True)
        self.urls = kw.get("urls", {})

    def unit(self, name):
        return self.units.get(name, "not-found")

    def unit_exists(self, name):
        return self.units.get(name, "not-found") != "not-found"

    def container_running(self, name):
        return self.mongo

    def http(self, url):
        return self.urls.get(url, (200, "ok"))


@pytest.fixture
def secrets(tmp_path, monkeypatch):
    for n in ("device-keys.json", "settings-key.pem"):
        shutil.copy(harness.TEST_ONLY_DIR / n, tmp_path / n)
    (tmp_path / "settings-key.pem").chmod(0o600)
    monkeypatch.setenv("ROOTSTOCK_SECRETS_DIR", str(tmp_path))
    monkeypatch.setenv("OTA_ENABLED", "0")
    monkeypatch.setenv("FIRMWARE_DIR", str(tmp_path / "fw"))
    return tmp_path


@pytest.fixture
def db(secrets, monkeypatch):
    d = mongomock.MongoClient()["pi_check"]
    monkeypatch.setattr(db_module, "_db", d)
    d.devices.insert_one({"_id": D, "protocol": "1.7", "status": "active", "key_epoch": 2, "seq_base": 0,
                          "ack_through": 100, "settings_seq": 3, "settings_applied_seq": 3})
    for i, mins in enumerate((90, 60, 30, 5), start=97):
        d.readings.insert_one({"device_id": D, "seq": i, "received_at": NOW - timedelta(minutes=mins),
                               "ts": NOW - timedelta(minutes=mins), "firmware": "1.7.1", "ota_state": "ok:1.7.1"})
    d.photos.insert_one({"_id": "a" * 64, "device_id": D, "received_at": NOW - timedelta(hours=3)})
    d.settings_log.insert_one({"device_id": D, "seq": 3, "signed_at": NOW - timedelta(hours=5)})
    return d


def run(db, **kw):
    kw.setdefault("probes", FakeProbes())
    return pi_check.run_checks(db, D, now=NOW, **kw)


def ids(lines, kind):
    return {ln.split()[1] for ln in lines if ln.startswith(kind + " ")}


def line(lines, cid):
    return next(ln for ln in lines if ln.split()[1] == cid)


def fp(data):
    return hashlib.sha256(data).hexdigest()[:16]


def test_happy_path(db, secrets):
    lines, fails = run(db)
    assert fails == 0, "\n".join(lines)
    assert not ids(lines, "FAIL")
    for cid in ("SVC", "MONGO", "HEALTH", "DEV", "KEYFP", "SETFP", "SETKEY-MODE", "SEQ0", "LAST", "SEQ", "ACKS",
                "PHOTO", "SETTINGS", "ALERTS", "OTA", "OTA_STATE"):
        assert cid in ids(lines, "PASS"), cid
    assert {"V1", "BIND", "K1FP", "K2FP"} <= ids(lines, "SKIP")
    assert all(re.match(r"^(PASS|SKIP) \S+ ", ln) for ln in lines[:-2])
    # the shared values, byte for byte
    key_hex = json.loads((secrets / "device-keys.json").read_text())[D]["key_hex"]
    assert line(lines, "DEV") == f"PASS DEV {D}"
    assert line(lines, "KEYFP") == f"PASS KEYFP {fp(key_hex.encode())}"
    assert line(lines, "SEQ0") == "PASS SEQ0 1"
    assert line(lines, "LAST") == "PASS LAST 5 min fw=1.7.1"
    assert line(lines, "OTA") == "PASS OTA 0"
    from cryptography.hazmat.primitives import serialization as ser
    pub = ser.load_pem_private_key((secrets / "settings-key.pem").read_bytes(), None).public_key()
    point = pub.public_bytes(ser.Encoding.X962, ser.PublicFormat.UncompressedPoint)
    assert len(point) == 65 and line(lines, "SETFP") == f"PASS SETFP {fp(point)}"


def test_pi_state_and_result_lines(db, secrets):
    lines, fails = run(db)
    assert lines[-1] == "RESULT PASS"
    state = lines[-2]
    key_hex = json.loads((secrets / "device-keys.json").read_text())[D]["key_hex"]
    pairs = [t.split("=", 1) for t in state.split()[1:]]
    assert state.startswith("PI_STATE ")
    assert [k for k, _ in pairs] == ["device", "fw", "next_seq", "ack_through", "max_seq", "settings_seq",
                                     "settings_applied_seq", "ota_state", "last_contact_utc", "keyfp", "setfp",
                                     "k1fp", "k2fp", "ota_enabled"]
    v = dict(pairs)
    assert v["device"] == D and v["fw"] == "1.7.1" and v["next_seq"] == "101" and v["ack_through"] == "100"
    assert v["max_seq"] == "100" and v["settings_seq"] == "3" and v["settings_applied_seq"] == "3"
    assert v["ota_state"] == "ok:1.7.1" and v["last_contact_utc"] == "2026-11-26T09:55:00Z"
    assert v["keyfp"] == fp(key_hex.encode()) and re.fullmatch(r"[0-9a-f]{16}", v["setfp"])
    assert v["k1fp"] == "-" and v["k2fp"] == "-" and v["ota_enabled"] == "0"
    db.readings.update_one({"seq": 100}, {"$set": {"ota_state": None}})
    assert "ota_state=-" in run(db)[0][-2]


def test_pi_state_all_unknown_and_result_fail(db):
    lines, fails = pi_check.run_checks(db, "NOPE", probes=FakeProbes(), now=NOW)
    assert lines[-2].startswith("PI_STATE device=NOPE fw=- next_seq=- ack_through=- ")
    assert lines[-2].endswith("ota_enabled=-")
    assert lines[-1] == f"RESULT FAIL n_fail={fails}"


def test_release_key_fingerprints(db, secrets):
    shutil.copy(harness.TEST_ONLY_DIR / "ota-k1.pem", secrets / "ota-k1.pem")
    lines, fails = run(db)
    assert fails == 0 and "K1FP" in ids(lines, "PASS") and "K2FP" in ids(lines, "SKIP")


def test_main_exit_codes(db, monkeypatch, capsys):
    import pymongo
    monkeypatch.setattr(pymongo, "MongoClient", lambda *a, **k: type("M", (), {"get_default_database": lambda s: db})())
    monkeypatch.setattr(pi_check.Probes, "unit", lambda s, n: "active")
    monkeypatch.setattr(pi_check.Probes, "unit_exists", lambda s, n: True)
    monkeypatch.setattr(pi_check.Probes, "container_running", lambda s, n: True)
    monkeypatch.setattr(pi_check.Probes, "http", lambda s, u: (200, ""))
    monkeypatch.setattr(pi_check, "datetime", type("DT", (datetime,), {"now": classmethod(lambda c, tz=None: NOW)}))
    assert pi_check.main(["--device", D]) == 0
    assert "FAIL" not in capsys.readouterr().out
    assert pi_check.main(["--device", "NOPE"]) == 1


def fail_of(db, cid, **kw):
    lines, fails = run(db, **kw)
    mine = [ln for ln in lines if ln.startswith(f"FAIL {cid} ")]
    assert mine, "\n".join(lines)
    assert " -- fix: " in mine[0]
    assert lines[-1] == f"RESULT FAIL n_fail={fails}"
    assert fails >= 1
    return lines


def test_service_and_network_fails(db):
    fail_of(db, "SVC", probes=FakeProbes(units={"agrisync-api": "inactive"}))
    fail_of(db, "MONGO", probes=FakeProbes(mongo=False))
    fail_of(db, "MONGO", probes=FakeProbes(urls={"http://127.0.0.1:5000/health/db": (503, "")}))
    fail_of(db, "HEALTH", probes=FakeProbes(urls={"http://127.0.0.1:5000/health": (None, "refused")}))
    fail_of(db, "V1", v1="https://x.test/", probes=FakeProbes(urls={"https://x.test/": (502, "")}))


def test_dashboard_missing_is_skip(db):
    lines, fails = run(db, probes=FakeProbes(units={"agrisync-dashboard": "not-found"}))
    assert "SVC-DASH" in ids(lines, "SKIP") and fails == 0


def test_v1_and_bind(db):
    lines, _ = run(db, v1="https://x.test/", api="http://127.0.0.1:5001")
    assert "V1" in ids(lines, "PASS")
    assert "5001" in line(lines, "BIND")


def test_device_fails(db):
    db.devices.update_one({"_id": D}, {"$set": {"protocol": "1.x"}})
    fail_of(db, "DEV")
    db.devices.update_one({"_id": D}, {"$set": {"protocol": "1.7", "status": "retired"}})
    fail_of(db, "DEV")
    db.devices.update_one({"_id": D}, {"$set": {"status": "active", "key_epoch": 9}})
    fail_of(db, "KEYFP")
    db.devices.update_one({"_id": D}, {"$set": {"key_epoch": 2, "seq_base": -1}})
    fail_of(db, "SEQ0")
    db.devices.update_one({"_id": D}, {"$unset": {"seq_base": ""}})
    fail_of(db, "SEQ0")


def test_unknown_device(db):
    lines, fails = pi_check.run_checks(db, "NOPE", probes=FakeProbes(), now=NOW)
    assert any(ln.startswith("FAIL DEV ") for ln in lines) and fails >= 1


def test_settings_key_file(db, secrets):
    (secrets / "settings-key.pem").chmod(0o644)
    fail_of(db, "SETKEY-MODE")
    (secrets / "settings-key.pem").unlink()
    fail_of(db, "SETFP")


def test_contact_and_flow_fails(db):
    fail_of(db, "LAST", max_age_min=3)
    db.readings.delete_many({"seq": {"$lt": 100}})
    fail_of(db, "SEQ")


def test_gaps_small_is_pass_big_is_fail(db):
    db.devices.update_one({"_id": D}, {"$set": {"ack_through": 96}})
    db.readings.delete_one({"seq": 98})
    lines, fails = run(db)
    assert fails == 0 and "gaps" in line(lines, "SEQ")
    db.readings.insert_one({"device_id": D, "seq": 400, "received_at": NOW, "ts": NOW})
    fail_of(db, "SEQ")


def test_acks_behind(db):
    db.devices.update_one({"_id": D}, {"$set": {"ack_through": 10}})
    fail_of(db, "ACKS")


def test_photo(db):
    db.photos.update_one({}, {"$set": {"received_at": NOW - timedelta(hours=30)}})
    lines = fail_of(db, "PHOTO")
    assert "9d" in line(lines, "PHOTO")


def test_settings(db):
    db.devices.update_one({"_id": D}, {"$set": {"settings_applied_seq": 2}})
    fail_of(db, "SETTINGS")                                  # signed 5 h ago
    db.settings_log.update_one({}, {"$set": {"signed_at": NOW - timedelta(minutes=20)}})
    lines, fails = run(db)
    assert fails == 0 and "SETTINGS" in ids(lines, "SKIP")
    db.devices.update_one({"_id": D}, {"$unset": {"settings_seq": ""}})
    fail_of(db, "SETTINGS")


def test_alerts_and_ota_state(db):
    db.box_alerts.insert_one({"device_id": D, "severity": "P1", "kind": "x", "resolved": False})
    lines = fail_of(db, "ALERTS")
    assert "scripts.release alerts --device TEST-BOX-1" in line(lines, "ALERTS")
    db.box_alerts.update_one({}, {"$set": {"resolved": True}})
    db.readings.update_one({"seq": 100}, {"$set": {"ota_state": "rolled_back:1.7.0"}})
    fail_of(db, "OTA_STATE")
    db.readings.update_one({"seq": 100}, {"$set": {"ota_state": "fail:sig:1.7.2"}})
    fail_of(db, "OTA_STATE")


def test_ota_value(db, monkeypatch):
    monkeypatch.setenv("OTA_ENABLED", "1")
    fail_of(db, "OTA")                                       # env on and no device override counts as on
    db.devices.update_one({"_id": D}, {"$set": {"ota_enabled": 0}})
    lines, fails = run(db)
    assert fails == 0 and line(lines, "OTA") == "PASS OTA 0"


def test_kill_and_field_release(db, monkeypatch):
    db.ota_control.insert_one({"_id": "kill", "on": True})
    monkeypatch.setattr("src.box.ota.list_releases", lambda: [{"fw": "1.7.2", "stage": "field"}])
    lines, fails = run(db)
    assert fails == 0 and "ON" in line(lines, "KILL")
    assert "1.7.2" in line(lines, "FIELD")


def test_never_prints_the_key_and_writes_nothing(db, secrets):
    key_hex = json.loads((secrets / "device-keys.json").read_text())[D]["key_hex"]
    before = {c: list(db[c].find()) for c in db.list_collection_names()}
    lines, _ = run(db)
    text = "\n".join(lines)
    assert key_hex not in text and "BEGIN" not in text
    assert {c: list(db[c].find()) for c in db.list_collection_names()} == before
