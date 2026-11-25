"""Task 3: per-device keys, 1.7 request authentication, the Date header.
TEST-ONLY keys only (protocol/1.7/keys/TEST-ONLY)."""
import hashlib
import hmac
import json

import pytest

from tests.box import harness

NOW = 1795586400
BATCH = "/api/v1/sensors/readings/batch"
CHUNK = "/api/v1/firmware/chunk?v=1.7.1&off=5&len=9"


def _keys():
    raw = json.loads((harness.TEST_ONLY_DIR / "device-keys.json").read_text())
    return {d: bytes.fromhex(v["key_hex"]) for d, v in raw.items()}


def sign(key, ts, payload: bytes) -> str:
    return f"{ts}." + hmac.new(key, f"{ts}.".encode() + payload, hashlib.sha256).hexdigest()


def reading(seq=1, tq="synced", device="TEST-BOX-1"):
    return {"device_id": device, "seq": seq, "boot": 7, "tq": tq}


def post(client, readings, key=None, ts=NOW, path=BATCH, device="TEST-BOX-1"):
    body = json.dumps(readings, separators=(",", ":")).encode()
    key = _keys()[device] if key is None else key
    return client.post(path, data=body, content_type="application/json",
                       headers={"X-Sig": sign(key, ts, body)})


def get(client, path, ts=NOW, device="TEST-BOX-1", key=None):
    key = _keys()[device] if key is None else key
    return client.get(path, headers={"X-Sig": sign(key, ts, path.encode())})


def _state():
    def dev(i, epoch, **o):
        return {"_id": i, "protocol": "1.7", "key_id": i, "key_epoch": epoch, "status": "active", **o}
    return {"collections": {"devices": [dev("TEST-BOX-1", 2), dev("TEST-BOX-2", 1),
                                        {"_id": "esp32-legacy-01", "protocol": "1.x"}]}}


@pytest.fixture
def box17(vector_env):
    client, db = vector_env({"now": NOW, "state": _state()})
    client.db = db
    return client


@pytest.fixture
def client(vector_env):
    c, db = vector_env({"now": NOW, "state": {"collections": {}}})
    c.db = db
    return c


def legacy_key():
    return (harness.TEST_ONLY_DIR / "legacy-secret.txt").read_text().strip().encode()


def test_17_batch_signed_with_device_key_is_accepted(client, box17):
    assert post(box17, [reading()]).status_code == 200


def test_17_batch_with_legacy_secret_is_401(client, box17):
    r = post(box17, [reading()], key=legacy_key())
    assert r.status_code == 401 and r.get_json() == {"error": "unauthorized"}


def test_unsynced_batch_outside_window_is_accepted(client, box17):
    assert post(box17, [reading(tq="none")], ts=NOW - 2 * 86400).status_code == 200


def test_synced_batch_outside_window_is_401_with_date_and_clock_skew(client, box17):
    r = post(box17, [reading()], ts=NOW - 3600)
    assert r.status_code == 401 and r.get_json() == {"error": "clock_skew"}
    assert "Date" in r.headers


def test_unknown_device_is_401(client):
    r = post(client, [reading(device="TEST-BOX-9")], key=b"\x01" * 32)
    assert r.status_code == 401


def test_mixed_device_ids_in_one_batch_is_401(client, box17):
    assert post(box17, [reading(1), reading(2, device="TEST-BOX-2")]).status_code == 401


def test_firmware_get_signed_with_device_key_and_device_param_is_accepted(client, box17):
    box17.application.config["TESTING"] = True
    r = get(box17, CHUNK + "&device=TEST-BOX-1")
    assert r.status_code != 401


def test_firmware_get_ts0_is_401(client, box17):
    assert get(box17, CHUNK + "&device=TEST-BOX-1", ts=0).status_code == 401


def test_firmware_get_device_param_not_last_is_401(client, box17):
    assert get(box17, CHUNK.replace("v=1.7.1", "device=TEST-BOX-1&v=1.7.1")).status_code == 401
    assert get(box17, CHUNK + "&device=TEST-BOX-1&device=TEST-BOX-1").status_code == 401


def test_firmware_get_without_device_param_takes_legacy_path(client):
    assert get(client, CHUNK, key=legacy_key()).status_code != 401
    assert get(client, CHUNK, key=b"\x02" * 32).status_code == 401


def test_every_response_has_date_header(client, box17):
    assert "Date" in post(box17, [reading()]).headers
    assert "Date" in box17.get("/health").headers
    assert "Date" in post(box17, [reading()], ts=NOW - 3600).headers


def test_failures_are_counted_per_source_and_hour(client, box17):
    for _ in range(5):
        post(box17, [reading()], key=b"\x03" * 32)
    docs = list(box17.db.auth_failures.find({}))
    assert len(docs) == 1 and docs[0]["count"] == 5


# ---- unit tests of the verifiers

def _ctx(app):
    return app.test_request_context()


def test_verify_post_edge_cases(box17):
    from src.box import auth, devices
    key = _keys()["TEST-BOX-1"]
    with box17.application.app_context():
        body = b"[]"
        good = sign(key, NOW, body)
        assert auth.verify_post(body, good, "TEST-BOX-1", "synced", NOW).ok
        assert not auth.verify_post(body, good.upper(), "TEST-BOX-1", "synced", NOW).ok
        assert not auth.verify_post(body, "x", "TEST-BOX-1", None, NOW).ok
        assert not auth.verify_post(body, good, "TEST-BOX-9", None, NOW).ok
        r = auth.verify_post(body, sign(key, NOW - 901, body), "TEST-BOX-1", "synced", NOW)
        assert (r.ok, r.reason) == (False, "clock_skew")
        assert auth.verify_post(body, sign(key, NOW - 900, body), "TEST-BOX-1", "synced", NOW).ok
        assert auth.verify_post(body, sign(key, 0, body), "TEST-BOX-1", "none", NOW).ok
        box17.db.devices.delete_one({"_id": "TEST-BOX-1"})
        assert devices.key_for("TEST-BOX-1") is None


def test_key_for_requires_doc_epoch_and_length(box17, monkeypatch):
    from src.box import devices
    with box17.application.app_context():
        assert devices.key_for("TEST-BOX-1") == _keys()["TEST-BOX-1"]
        assert devices.key_for("esp32-legacy-01") is None
        assert set(devices.active_keys()) == {"TEST-BOX-1", "TEST-BOX-2"}
        box17.db.devices.update_one({"_id": "TEST-BOX-1"}, {"$set": {"key_epoch": 1}})
        assert devices.key_for("TEST-BOX-1") is None
        box17.db.devices.update_one({"_id": "TEST-BOX-1"}, {"$set": {"key_epoch": 2, "status": "retired"}})
        assert devices.key_for("TEST-BOX-1") is None


def test_verify_get_edge_cases(box17):
    from src.box import auth
    p = CHUNK + "&device=TEST-BOX-1"
    key = _keys()["TEST-BOX-1"]
    with box17.application.app_context():
        assert auth.verify_get(p, sign(key, NOW, p.encode()), NOW).ok
        assert not auth.verify_get(p, sign(key, 0, p.encode()), NOW).ok
        assert not auth.verify_get(p, sign(key, NOW, b"other"), NOW).ok
        assert not auth.verify_get(p + "&x=1", sign(key, NOW, (p + "&x=1").encode()), NOW).ok


# ---- review 1

def test_non_string_device_id_is_checked_as_the_stored_string(vector_env):
    state = _state()
    state["collections"]["devices"].append({"_id": "7", "protocol": "1.7", "key_id": "7",
                                            "key_epoch": 1, "status": "active"})
    c, db = vector_env({"now": NOW, "state": state})
    r = post(c, [{"device_id": 7, "seq": 1, "boot": 1, "tq": "none"}], key=legacy_key())
    assert r.status_code == 401
    obj = json.dumps({"device_id": 7, "readings": []}, separators=(",", ":")).encode()
    r = c.post(BATCH, data=obj, content_type="application/json",
               headers={"X-Sig": sign(legacy_key(), NOW, obj)})
    assert r.status_code == 401
    assert db.readings.count_documents({}) == 0


def test_unnamed_body_naming_a_17_device_is_401_with_legacy_secret(client, box17):
    r = post(box17, ["junk", reading(1, tq="none")], key=legacy_key())
    assert r.status_code == 401
    assert box17.db.readings.count_documents({}) == 0


def test_short_key_in_secrets_file_is_refused(box17, monkeypatch, tmp_path):
    raw = json.loads((harness.TEST_ONLY_DIR / "device-keys.json").read_text())
    raw["TEST-BOX-1"]["key_hex"] = "ab" * 16
    (tmp_path / "device-keys.json").write_text(json.dumps(raw))
    monkeypatch.setenv("ROOTSTOCK_SECRETS_DIR", str(tmp_path))
    from src.box import devices
    with box17.application.app_context():
        assert devices.key_for("TEST-BOX-1") is None
    assert post(box17, [reading()], key=bytes.fromhex("ab" * 16)).status_code == 401
