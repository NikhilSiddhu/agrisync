"""Task 6: signed settings, the energy-aware policy, the signer guards and scripts/settings.py."""
import logging
import threading
from datetime import datetime, timedelta, timezone

import mongomock
import pytest

from scripts import settings as cli
from src.box import kv, registry, settings
from tests.box import harness

PUB = (harness.KEY_DIR / "settings.pub.pem").read_bytes()
NOW = datetime(2026, 11, 20, 20, 0, tzinfo=timezone.utc)        # 01:30 IST: night
DAY = datetime(2026, 11, 20, 8, 0, tzinfo=timezone.utc)         # 13:30 IST
WET = {"power_state": 0, "battery_v": 12.9, "humidity_pct": 95.0, "set_seq": 0}


@pytest.fixture(autouse=True)
def env(monkeypatch):
    monkeypatch.setenv("ROOTSTOCK_SECRETS_DIR", str(harness.TEST_ONLY_DIR))
    monkeypatch.delenv("OTA_ENABLED", raising=False)
    monkeypatch.setattr(settings, "_last_key_log", None)


@pytest.fixture
def db():
    d = mongomock.MongoClient()["t6"]
    d.devices.insert_one({"_id": "D", "protocol": "1.7", "settings_seq": 0, "settings_applied_seq": 0})
    return d


def vals(**over):
    return {**settings.policy({}, [], NOW, {}), **over}


def test_body_order_and_signature_verify_with_public_key(db):
    out = settings.reply(db, "D", WET, NOW)
    assert out["seq"] == 1
    keys = [p.split("=")[0] for p in out["body"].split(";")]
    assert keys == registry.settings_order()
    assert len(out["sig"]) == 128 and out["sig"] == out["sig"].lower()
    assert kv.verify_body(PUB, out["body"], out["sig"])
    assert not kv.verify_body(PUB, out["body"].replace("i=150", "i=151"), out["sig"])


def test_wet_night_shortens_interval_only_with_power_state_0():
    assert settings.policy(WET, [], NOW, {})["i"] == 150
    assert settings.policy({**WET, "power_state": 1}, [], NOW, {})["i"] == 600
    assert settings.policy({**WET, "battery_v": 11.5}, [], NOW, {})["i"] == 300
    assert settings.policy(WET, [], DAY, {})["i"] == 300                    # not at night
    assert settings.policy({**WET, "humidity_pct": 60.0}, [], NOW, {})["i"] == 300


def test_falling_battery_lengthens_interval_and_max_batch():
    out = settings.policy({"power_state": 0, "battery_v": 12.6}, [13.0, 12.9, 12.8, 12.7, 12.6], NOW,
                          {"b": 4})
    assert (out["i"], out["b"]) == (600, 12)
    flat = settings.policy({"power_state": 0, "battery_v": 12.9}, [12.9, 12.9, 12.88], NOW, {"b": 4})
    assert (flat["i"], flat["b"]) == (300, 4)
    assert settings.policy(WET, [13.0, 12.5, 12.0], NOW, {})["i"] == 300    # wet 150 x 2


def test_values_clamped_to_registry():
    out = settings.policy({}, [], NOW, {"i": 5, "u": 99999, "b": 0, "s1": 20000, "hr": 50, "ce": 9,
                                        "ct": "5000,10"})
    spec = registry.settings_spec()
    assert out["i"] == 60 and out["u"] == 3600 and out["b"] == 1 and out["s1"] == 14000
    assert out["hr"] == spec["hr"]["min"] and out["ce"] == 2 and out["ct"] == "1439,10"
    assert set(out) == set(registry.settings_order()) - {"seq"}


def test_seq_increases_only_on_change_or_daily_refresh(db):
    assert settings.reply(db, "D", WET, NOW)["seq"] == 1
    applied = {**WET, "set_seq": 1}
    assert settings.reply(db, "D", applied, NOW + timedelta(minutes=5)) is None
    assert db.devices.find_one({"_id": "D"})["settings_applied_seq"] == 1
    changed = settings.reply(db, "D", {**applied, "humidity_pct": 50.0}, NOW + timedelta(minutes=10))
    assert changed["seq"] == 2
    assert settings.reply(db, "D", {**applied, "set_seq": 2, "humidity_pct": 50.0},
                          NOW + timedelta(hours=24, minutes=11))["seq"] == 3
    log = list(db.settings_log.find({"device_id": "D"}).sort("seq", 1))
    assert [d["seq"] for d in log] == [1, 2, 3]
    assert log[0]["reason"] == "first" and log[2]["reason"] == "daily refresh"


def test_reoffer_same_body_until_applied_and_torn_nvs(db):
    first = settings.reply(db, "D", WET, NOW)
    again = settings.reply(db, "D", {**WET, "humidity_pct": 50.0}, NOW + timedelta(hours=1))
    assert (again["seq"], again["body"]) == (1, first["body"])
    assert settings.reply(db, "D", {**WET, "set_seq": 1}, NOW + timedelta(hours=1)) is None
    torn = settings.reply(db, "D", {**WET, "set_seq": 0}, NOW + timedelta(hours=2))   # box lost its NVS
    assert (torn["seq"], torn["body"]) == (1, first["body"])
    assert db.devices.find_one({"_id": "D"})["settings_applied_seq"] == 1             # $max kept


def test_ota_kill_switch_reflected_in_body(db, monkeypatch, caplog):
    with caplog.at_level(logging.WARNING):
        out = settings.reply(db, "D", WET, NOW)
    assert out["body"].endswith("ota_enabled=1")
    assert "has no ota_enabled override" in caplog.text
    assert settings.policy({}, [], NOW, {"ota_enabled": 0})["ota_enabled"] == 0
    monkeypatch.setenv("OTA_ENABLED", "0")
    assert settings.policy({}, [], NOW, {"ota_enabled": 1})["ota_enabled"] == 0
    monkeypatch.setenv("OTA_ENABLED", "1")
    assert settings.policy({}, [], NOW, {"ota_enabled": 1})["ota_enabled"] == 1


def test_signer_refuses_shed_step_above_14000_or_not_descending_by_200():
    ok = vals(s1=14000, s2=13800, s3=13600)
    assert settings.sign_settings(ok, seq=2, last_seq=1)["body"].count(";") == 12
    for bad in (dict(s1=14001), dict(s1=12000, s2=11900), dict(s2=11800, s3=11650), dict(s2=14001)):
        with pytest.raises(ValueError):
            settings.sign_settings(vals(**bad), seq=2, last_seq=1)
    partial = vals()
    del partial["hm"]
    with pytest.raises(ValueError):
        settings.sign_settings(partial, seq=2, last_seq=1)


def test_refused_set_signs_nothing_and_burns_no_seq(db):
    db.devices.update_one({"_id": "D"}, {"$set": {"s_bad": 1}})
    out = settings.reply(db, "D", WET, NOW)       # sanity: first goes out
    assert out["seq"] == 1
    # a policy set the signer refuses: shed steps that are not 200 mV apart
    orig = settings.policy
    try:
        settings.policy = lambda *a, **k: {**orig(*a, **k), "s1": 11900, "s2": 11800}
        assert settings.reply(db, "D", {**WET, "set_seq": 1}, NOW + timedelta(days=2)) is None
    finally:
        settings.policy = orig
    assert db.settings_log.count_documents({}) == 1
    assert db.devices.find_one({"_id": "D"})["settings_seq"] == 1


def test_new_seq_is_exactly_last_plus_one(db):
    for seq, last in ((5, 5), (7, 5), (4, 5), (0, -1)):
        with pytest.raises(ValueError):
            settings.sign_settings(vals(), seq=seq, last_seq=last)
    with pytest.raises(ValueError):
        settings.sign_settings(vals(), seq=4294967295, last_seq=4294967294)
    seqs = []
    for n in range(4):
        out = settings.reply(db, "D", {**WET, "humidity_pct": 90.0 + n * 2 if n % 2 == 0 else 50.0,
                                       "set_seq": n, "power_state": n % 2},
                             NOW + timedelta(minutes=n))
        seqs.append(out["seq"])
    assert seqs == [1, 2, 3, 4]


def test_two_concurrent_replies_never_sign_two_bodies_for_one_seq(db):
    db.devices.update_one({"_id": "D"}, {"$set": {"settings_seq": 1, "settings_applied_seq": 1}})
    db.settings_log.insert_one({"device_id": "D", "seq": 1, "values": vals(), "reason": "test",
                                "signed_at": NOW - timedelta(hours=30)})
    results, barrier = [], threading.Barrier(2)

    def go(power):
        barrier.wait()
        results.append(settings.reply(db, "D", {**WET, "set_seq": 1, "power_state": power}, NOW))

    ts = [threading.Thread(target=go, args=(p,)) for p in (0, 1)]
    [t.start() for t in ts]
    [t.join() for t in ts]
    assert {r["seq"] for r in results} == {2}
    assert db.settings_log.count_documents({"device_id": "D", "seq": 2}) == 1
    assert len({r["body"] for r in results}) == 1


def test_unique_index_on_device_and_seq(db):
    from pymongo.errors import DuplicateKeyError
    settings.ensure_indexes(db)
    db.settings_log.insert_one({"device_id": "D", "seq": 1})
    with pytest.raises(DuplicateKeyError):
        db.settings_log.insert_one({"device_id": "D", "seq": 1})


def test_missing_key_gives_no_settings_and_logs_once_an_hour(db, monkeypatch, tmp_path, caplog):
    monkeypatch.setenv("ROOTSTOCK_SECRETS_DIR", str(tmp_path))
    with caplog.at_level(logging.ERROR):
        assert settings.reply(db, "D", WET, NOW) is None
        assert settings.reply(db, "D", WET, NOW + timedelta(minutes=30)) is None
        assert caplog.text.count("cannot sign") == 1
        assert settings.reply(db, "D", WET, NOW + timedelta(minutes=61)) is None
        assert caplog.text.count("cannot sign") == 2
    assert db.settings_log.count_documents({}) == 0
    assert db.devices.find_one({"_id": "D"})["settings_seq"] == 0


def test_settings_cli_toggles_device_ota_enabled_with_new_seq_and_log(db, monkeypatch, capsys):
    monkeypatch.setattr(cli.getpass, "getuser", lambda: "alice")
    assert settings.reply(db, "D", WET, NOW)["seq"] == 1
    assert cli.main(["--device", "D", "set", "ota_enabled=0", "--why", "provision"], db=db) == 0
    assert db.devices.find_one({"_id": "D"})["ota_enabled"] == 0
    out = settings.reply(db, "D", {**WET, "set_seq": 1}, NOW + timedelta(minutes=5))   # forced, though applied
    assert out["seq"] == 2 and out["body"].endswith("ota_enabled=0")
    doc = db.settings_log.find_one({"device_id": "D", "seq": 2})
    assert doc["reason"] == "cli: alice provision" and doc["values"]["ota_enabled"] == 0
    assert settings.reply(db, "D", {**WET, "set_seq": 2}, NOW + timedelta(minutes=10)) is None
    assert cli.main(["--device", "D", "show"], db=db) == 0
    shown = capsys.readouterr().out
    assert "signed seq: 2" in shown and "applied seq: 2" in shown and "0 (set)" in shown
    assert db.settings_log.count_documents({}) == 2                      # show wrote nothing


def test_settings_cli_exit_codes(db, capsys):
    assert cli.main(["--device", "NOPE", "show"], db=db) == 1
    assert cli.main(["--device", "NOPE", "set", "ota_enabled=1", "--why", "x"], db=db) == 1
    assert cli.main(["--device", "D", "set", "i=100", "--why", "x"], db=db) == 2
    assert cli.main(["--device", "D", "set", "ota_enabled=2", "--why", "x"], db=db) == 2
    with pytest.raises(SystemExit) as e:
        cli.main(["--device", "D", "set", "ota_enabled=1"], db=db)          # --why missing
    assert e.value.code == 2
    assert "ota_enabled" not in db.devices.find_one({"_id": "D"})
