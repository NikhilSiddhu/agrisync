"""Task 7: signed releases, staged offers, halts, probation, the kill switch and the release scripts.

Every gate has one test that flips only that gate and shows the offer disappear (the offer is built from a
baseline in which everything is open, and the baseline is itself asserted to offer)."""
import hashlib
import json
import re
from datetime import datetime, timedelta, timezone
from pathlib import Path

import mongomock
import pytest

from scripts import release as release_cli
from scripts import sign_release
from src import db as db_module
from src.box import kv, ota
from tests.box import harness

KEYS = harness.TEST_ONLY_DIR
NOW = datetime.fromtimestamp(1795586400, timezone.utc)      # 11:30 IST
DEV = "TEST-BOX-1"
IMAGE = b"\xe9" + b"ROOTSTOCK-TEST-IMAGE-1.7.1" * 4


@pytest.fixture(autouse=True)
def env(monkeypatch, tmp_path):
    monkeypatch.setenv("FIRMWARE_DIR", str(tmp_path / "fw"))
    monkeypatch.setenv("OTA_ENABLED", "1")
    monkeypatch.delenv("OTA_MIN_RSSI_DBM", raising=False)
    monkeypatch.setenv("SIGN_RELEASE_ALLOW_REPO_KEY", "1")


@pytest.fixture(autouse=True)
def _fresh_reading(monkeypatch):
    """A gating reading must carry a recent `sampled_at`; tests that do not care get one a minute old."""
    real = ota.offer

    def wrapped(db, device_id, latest, now):
        if isinstance(latest, dict) and "sampled_at" not in latest:
            latest = {**latest, "sampled_at": int(now.timestamp()) - 60}
        return real(db, device_id, latest, now)
    monkeypatch.setattr(ota, "offer", wrapped)
    ota._P1_LOGGED.clear()


@pytest.fixture
def db():
    d = mongomock.MongoClient()["agrisync_ota"]
    d.devices.insert_one({"_id": DEV, "protocol": "1.7", "status": "active", "key_epoch": 2, "settings_seq": 5})
    d.settings_log.insert_one({"device_id": DEV, "seq": 5, "values": {"i": 300, "ota_enabled": 1}})
    return d


def make_release(tmp_path, fw="1.7.1", min_fw="1.7.0", stage="canary", seq=7, image=IMAGE, name="rel", expires_days=30):
    src = tmp_path / f"{name}-src"
    src.mkdir()
    (src / "fw.bin").write_bytes(image)
    (src / "fw.elf").write_bytes(b"ELF")
    out = tmp_path / f"{name}-out"
    sign_release.sign(src / "fw.bin", src / "fw.elf", fw, min_fw, seq, expires_days, KEYS / "ota-k1.pem", out,
                      now=NOW.timestamp())
    rel = ota.install_release(out, by="test", now=NOW)
    if stage != "bench":
        ota.set_stage(rel["sha256"], stage, by="test", why="test", now=NOW)
    return ota.get_release(rel["sha256"])


def reading(**over):
    r = {"device_id": DEV, "seq": 1, "firmware": "1.7.0", "battery_v": 12.9, "power_state": 0, "rssi": -75,
         "reset": None, "crash": None, "q_unacked": 0, "set_seq": 0}
    r.update(over)
    return r


def at(**kw):
    return NOW + timedelta(**kw)


def stored(db, seq, ts, **over):
    doc = reading(seq=seq, ts=ts, **over)
    db.readings.insert_one(doc)
    return doc


@pytest.fixture
def rel(tmp_path):
    return make_release(tmp_path)


# ---------------------------------------------------------------- the manifest

def test_manifest_body_fields_in_order_and_signed_by_k1(rel):
    got = ota.offer(mongomock.MongoClient()["x"], DEV, reading(), NOW)
    assert got is None                       # no settings doc in an empty db: closed, never a half offer
    db = mongomock.MongoClient()["y"]
    db.devices.insert_one({"_id": DEV, "protocol": "1.7"})
    db.settings_log.insert_one({"device_id": DEV, "seq": 1, "values": {"ota_enabled": 1}})
    got = ota.offer(db, DEV, reading(), NOW)
    assert list(kv.decode(got["body"])) == ["fw", "min", "size", "sha256", "seq", "exp", "hw"]
    fields = kv.decode(got["body"])
    assert fields["fw"] == "1.7.1" and fields["hw"] == "phytoplex-a-wroom32d"
    assert fields["sha256"] == rel["sha256"] == hashlib.sha256(IMAGE).hexdigest()
    assert int(fields["size"]) == len(IMAGE) and int(fields["exp"]) == int(NOW.timestamp()) + 30 * 86400
    assert got["key"] == "k1" and re.fullmatch(r"[0-9a-f]{128}", got["sig"])
    assert kv.verify_body((harness.KEY_DIR / "ota-k1.pub.pem").read_bytes(), got["body"], got["sig"])
    assert not kv.verify_body((harness.KEY_DIR / "ota-k2.pub.pem").read_bytes(), got["body"], got["sig"])


# ---------------------------------------------------------------- one test per gate

def test_baseline_offers(db, rel):
    assert ota.offer(db, DEV, reading(), NOW)["body"] == rel["body"]


@pytest.mark.parametrize("now", [datetime.fromtimestamp(1795568400, timezone.utc),         # 06:30 IST
                                 datetime(2026, 11, 25, 3, 29, 59, tzinfo=timezone.utc),   # 08:59:59 IST
                                 datetime(2026, 11, 25, 10, 30, tzinfo=timezone.utc)])     # 16:00 IST
def test_no_offer_outside_window(db, rel, now):
    assert ota.offer(db, DEV, reading(), now) is None


def test_window_edges_are_inclusive_of_nine_exclusive_of_sixteen(db, rel):
    assert ota.offer(db, DEV, reading(), datetime(2026, 11, 25, 3, 30, tzinfo=timezone.utc))      # 09:00 IST
    assert ota.offer(db, DEV, reading(), datetime(2026, 11, 25, 10, 29, 59, tzinfo=timezone.utc))  # 15:59:59


def test_no_offer_outside_window_or_low_battery_or_power_state(db, rel):
    assert ota.offer(db, DEV, reading(battery_v=12.39), NOW) is None
    assert ota.offer(db, DEV, reading(battery_v=12.4), NOW)
    assert ota.offer(db, DEV, reading(battery_v=None), NOW) is None
    assert ota.offer(db, DEV, {k: v for k, v in reading().items() if k != "battery_v"}, NOW) is None
    for state in (1, 2, 3, None):
        assert ota.offer(db, DEV, reading(power_state=state), NOW) is None
    assert ota.offer(db, DEV, {k: v for k, v in reading().items() if k != "power_state"}, NOW) is None


def test_rssi_floor_default_and_override(db, rel, monkeypatch):
    assert ota.offer(db, DEV, reading(rssi=-93), NOW)
    assert ota.offer(db, DEV, reading(rssi=-93.5), NOW) is None
    assert ota.offer(db, DEV, reading(rssi=None), NOW) is None
    monkeypatch.setenv("OTA_MIN_RSSI_DBM", "-80")
    assert ota.offer(db, DEV, reading(rssi=-81), NOW) is None
    assert ota.offer(db, DEV, reading(rssi=-80), NOW)


def test_settings_gate_reads_the_highest_seq_doc_and_no_doc_is_closed(db, rel):
    db.settings_log.insert_one({"device_id": DEV, "seq": 6, "values": {"ota_enabled": 0}})
    assert ota.offer(db, DEV, reading(), NOW) is None
    db.settings_log.insert_one({"device_id": DEV, "seq": 7, "values": {"ota_enabled": 1}})
    assert ota.offer(db, DEV, reading(), NOW)
    db.settings_log.delete_many({"device_id": DEV})
    assert ota.offer(db, DEV, reading(), NOW) is None
    db.settings_log.insert_one({"device_id": DEV, "seq": 1, "values": {"i": 300}})   # key absent
    assert ota.offer(db, DEV, reading(), NOW) is None


def test_global_env_gate(db, rel, monkeypatch):
    monkeypatch.setenv("OTA_ENABLED", "0")
    assert ota.offer(db, DEV, reading(), NOW) is None
    monkeypatch.delenv("OTA_ENABLED")
    assert ota.offer(db, DEV, reading(), NOW) is None


def test_no_offer_within_24h_of_an_install(db, rel):
    stored(db, 1, at(hours=-23), reset="ota", firmware="1.7.0")
    assert ota.offer(db, DEV, reading(), NOW) is None
    db.readings.delete_many({})
    stored(db, 1, at(hours=-25), reset="ota", firmware="1.7.0")
    assert ota.offer(db, DEV, reading(), NOW)


def test_open_p1_blocks_and_resolved_or_p2_does_not(db, rel):
    db.box_alerts.insert_one({"device_id": DEV, "severity": "P2", "kind": "x"})
    db.box_alerts.insert_one({"device_id": "OTHER", "severity": "P1", "kind": "x"})
    db.box_alerts.insert_one({"device_id": DEV, "severity": "P1", "kind": "x", "resolved": True})
    assert ota.offer(db, DEV, reading(), NOW)
    db.box_alerts.insert_one({"device_id": DEV, "severity": "P1", "kind": "y"})
    assert ota.offer(db, DEV, reading(), NOW) is None


def test_offer_only_for_canary_or_field_and_newer_than_running(db, tmp_path):
    r = make_release(tmp_path, stage="bench")
    assert ota.offer(db, DEV, reading(), NOW) is None
    for stage, want in (("canary", True), ("field", True), ("halted", False), ("retired", False), ("bench", False)):
        ota.set_stage(r["sha256"], stage, by="t", why="t", now=NOW)
        assert bool(ota.offer(db, DEV, reading(), NOW)) is want, stage
    ota.set_stage(r["sha256"], "field", by="t", why="t", now=NOW)
    assert ota.offer(db, DEV, reading(firmware="1.7.1"), NOW) is None        # already running it
    assert ota.offer(db, DEV, reading(firmware="1.7.2"), NOW) is None        # newer than the release
    assert ota.offer(db, DEV, reading(firmware="1.6.9"), NOW) is None        # below the release's own min
    assert ota.offer(db, DEV, reading(firmware="garbage"), NOW) is None
    assert ota.offer(db, DEV, reading(firmware=None), NOW) is None


def test_expired_release_is_not_offered(db, tmp_path):
    make_release(tmp_path, expires_days=1)
    assert ota.offer(db, DEV, reading(), NOW)
    assert ota.offer(db, DEV, reading(), NOW + timedelta(days=1)) is None


def test_newest_eligible_release_wins(db, tmp_path):
    make_release(tmp_path, fw="1.7.1")
    newer = make_release(tmp_path, fw="1.7.2", image=IMAGE + b"2", name="b", seq=8)
    assert ota.offer(db, DEV, reading(), NOW)["body"] == newer["body"]


def test_q_unacked_and_set_seq_never_gate_the_offer(db, rel):
    assert ota.offer(db, DEV, reading(q_unacked=9999, set_seq=0), NOW)
    assert ota.offer(db, DEV, {k: v for k, v in reading().items() if k not in ("q_unacked", "set_seq", "ota_state")}, NOW)


def test_a_damaged_release_folder_is_never_offered(db, rel):
    (rel["folder"] / "image.bin").write_bytes(IMAGE + b"x")           # bytes no longer match the signed manifest
    assert ota.offer(db, DEV, reading(), NOW) is None


# ---------------------------------------------------------------- ota_state and halts

@pytest.mark.parametrize("state", ["fail:sha:1.7.1", "fail:sig:1.7.1", "rolled_back:1.7.1"])
def test_fail_sha_or_rolled_back_halts_release_and_p1(db, rel, state):
    ota.note_state(db, DEV, state, NOW)
    assert ota.get_release(rel["sha256"])["stage"] == "halted"
    assert db.box_alerts.find_one({"device_id": DEV, "severity": "P1"})
    assert ota.offer(db, DEV, reading(), NOW) is None
    assert ota.get_release(rel["sha256"])["history"][-1]["stage"] == "halted"


@pytest.mark.parametrize("stage", ["fetch", "begin", "chunk", "write", "end"])
def test_other_failures_alert_only_and_the_offer_stands(db, rel, stage):
    ota.note_state(db, DEV, f"fail:{stage}:1.7.1", NOW)
    assert ota.get_release(rel["sha256"])["stage"] == "canary"
    assert db.box_alerts.find_one({"device_id": DEV, "severity": "P2"})
    assert not db.box_alerts.find_one({"severity": "P1"})
    assert ota.offer(db, DEV, reading(), NOW)


def test_ok_none_and_unknown_states_are_never_errors(db, rel):
    ota.note_state(db, DEV, None, NOW)
    ota.note_state(db, DEV, "ok:1.7.1", NOW)
    assert db.box_alerts.count_documents({}) == 0
    for odd in ("what", "fail:nope:1.7.1", "fail:sha", "", 7, ["x"]):
        ota.note_state(db, DEV, odd, NOW)
    assert db.box_alerts.count_documents({"kind": "ota_state:unknown"}) >= 1
    assert ota.get_release(rel["sha256"])["stage"] == "canary"
    assert db.box_alerts.count_documents({"severity": "P1"}) == 0


def test_note_state_halts_only_the_named_version(db, rel, tmp_path):
    other = make_release(tmp_path, fw="1.7.2", image=IMAGE + b"2", name="o", seq=8)
    ota.note_state(db, DEV, "fail:sha:1.7.2", NOW)
    assert ota.get_release(other["sha256"])["stage"] == "halted"
    assert ota.get_release(rel["sha256"])["stage"] == "canary"


def _scan(db, ts):
    ota._scan_regressions(db, DEV, ts)


def test_firmware_going_back_after_a_non_poweron_reset_halts(db, rel):
    stored(db, 1, at(hours=-3), firmware="1.7.1", reset="ota")
    stored(db, 2, at(hours=-2), firmware="1.7.0", reset="software")
    _scan(db, NOW)
    assert ota.get_release(rel["sha256"])["stage"] == "halted"


def test_firmware_going_back_after_poweron_does_not_halt(db, rel):
    stored(db, 1, at(hours=-3), firmware="1.7.1", reset="ota")
    stored(db, 2, at(hours=-2), firmware="1.7.0", reset="poweron")
    _scan(db, NOW)
    assert ota.get_release(rel["sha256"])["stage"] == "canary"


def test_unchanged_after_three_offer_windows_halts_only_with_all_three(db, rel):
    stored(db, 1, at(hours=-1), firmware="1.7.0")
    for days in (1, 2):
        db.ota_attempts.insert_one({"device_id": DEV, "release": "1.7.1", "offered_at": at(days=-days)})
    _scan(db, NOW)
    assert ota.get_release(rel["sha256"])["stage"] == "canary"
    db.ota_attempts.insert_one({"device_id": DEV, "release": "1.7.1", "offered_at": at(days=-3)})
    _scan(db, NOW)
    assert ota.get_release(rel["sha256"])["stage"] == "halted"


def test_offers_are_recorded_once_per_ist_day(db, rel):
    ota.offer(db, DEV, reading(), NOW)
    ota.offer(db, DEV, reading(), NOW + timedelta(hours=1))
    assert db.ota_attempts.count_documents({"device_id": DEV, "release": "1.7.1"}) == 1
    ota.offer(db, DEV, reading(), NOW + timedelta(days=1))
    assert db.ota_attempts.count_documents({}) == 2


# ---------------------------------------------------------------- probation

def _install(db, hours_ago=3, **over):
    stored(db, 1, at(hours=-hours_ago - 2), firmware="1.7.0")
    stored(db, 2, at(hours=-hours_ago), firmware="1.7.1", reset="ota", **over)


def test_probation_trips_on_crash_and_passes_on_clean_72h(db, rel):
    _install(db, hours_ago=3)
    assert ota.probation(db, rel["sha256"], NOW)["verdict"] == "running"
    stored(db, 3, at(hours=-1), firmware="1.7.1", crash={"guard": 0})
    got = ota.probation(db, rel["sha256"], NOW)
    assert got["verdict"] == "trip" and any("crash" in x for x in got["reasons"])
    db.readings.delete_many({})
    _install(db, hours_ago=80)
    for i in range(3, 40):
        stored(db, i, at(hours=-80 + 2 * i), firmware="1.7.1", interval_s=7200, min_heap=150000, sens={"sht": "ok"})
    assert ota.probation(db, rel["sha256"], NOW) == {"verdict": "pass", "reasons": []}


@pytest.mark.parametrize("reset,trips", [("panic", True), ("watchdog", True), ("other", True), ("mystery", True),
                                        ("ota", False), ("software", False), ("poweron", False), ("deepsleep", False),
                                        ("external", False), (None, False)])
def test_probation_resets(db, rel, reset, trips):
    _install(db)
    stored(db, 3, at(hours=-1), firmware="1.7.1", reset=reset)
    assert (ota.probation(db, rel["sha256"], NOW)["verdict"] == "trip") is trips


def test_brownout_trips_only_when_repeated_and_battery_held(db, rel):
    _install(db)
    stored(db, 3, at(hours=-2), firmware="1.7.1", reset="brownout")
    assert ota.probation(db, rel["sha256"], NOW)["verdict"] == "running"
    stored(db, 4, at(hours=-1), firmware="1.7.1", reset="brownout", battery_v=11.8)
    assert ota.probation(db, rel["sha256"], NOW)["verdict"] == "running"       # the second was a flat battery
    stored(db, 5, at(minutes=-30), firmware="1.7.1", reset="brownout", battery_v=12.0)
    assert ota.probation(db, rel["sha256"], NOW)["verdict"] == "trip"


def test_probation_trips_on_worse_sens_and_heap_and_rate(db, rel):
    for i in range(6):
        stored(db, i, at(days=-3, hours=i), firmware="1.7.0", sens={"sht": "ok"}, min_heap=150000, interval_s=300)
    stored(db, 10, at(hours=-20), firmware="1.7.1", reset="ota", sens={"sht": "ok"}, min_heap=150000, interval_s=300)
    base = ota.probation(db, rel["sha256"], NOW)
    assert "seq_rate" in base["reasons"][0] or base["verdict"] == "trip"            # one reading in 20 h
    db.readings.delete_many({"seq": 10})
    for n, (over, reason) in enumerate([({"sens": {"sht": "guarded"}}, "sens:sht"),
                                        ({"min_heap": 100000}, "min_heap")]):
        db.readings.delete_many({"seq": {"$gte": 10}})
        for k in range(10, 10 + 240):          # a reading every 5 min for 20 h: the rate is healthy
            ts = at(hours=-20, minutes=5 * (k - 10))
            doc = {"sens": {"sht": "ok"}, "min_heap": 150000, "interval_s": 300}
            doc.update(over if k == 100 else {})
            stored(db, k, ts, firmware="1.7.1", reset="ota" if k == 10 else None, **doc)
        got = ota.probation(db, rel["sha256"], NOW)
        assert got["verdict"] == "trip" and any(reason in r for r in got["reasons"]), (over, got)
    db.readings.delete_many({"seq": {"$gte": 10}})
    for k in range(10, 10 + 240):
        stored(db, k, at(hours=-20, minutes=5 * (k - 10)), firmware="1.7.1", reset="ota" if k == 10 else None,
               sens={"sht": "ok"}, min_heap=125000, interval_s=300)
    assert ota.probation(db, rel["sha256"], NOW)["verdict"] == "running"           # 83% of baseline heap: fine


def test_probation_trips_on_battery_slope_worse_than_baseline(db, rel):
    for i in range(0, 72):
        stored(db, i, at(days=-4, hours=i), firmware="1.7.0", battery_v=12.9, interval_s=3600)
    for i in range(0, 24):
        stored(db, 100 + i, at(hours=-24 + i), firmware="1.7.1", reset="ota" if i == 0 else None,
               battery_v=12.9 - 0.02 * i, interval_s=3600)
    got = ota.probation(db, rel["sha256"], NOW)
    assert got["verdict"] == "trip" and any("battery_slope" in r for r in got["reasons"])


def test_a_trip_halts_the_release_on_the_next_batch(db, rel):
    _install(db)
    stored(db, 3, at(hours=-1), firmware="1.7.1", reset="panic")
    ota._check_probation(db, DEV, NOW)
    assert ota.get_release(rel["sha256"])["stage"] == "halted"
    assert db.box_alerts.find_one({"severity": "P1", "kind": "ota:halt:1.7.1"})


# ---------------------------------------------------------------- kill switch

def test_kill_switch_removes_offer_and_sets_settings_ota_0(db, rel, monkeypatch):
    from src.box import settings as box_settings
    from tests.box.harness import TEST_ONLY_DIR
    monkeypatch.setenv("ROOTSTOCK_SECRETS_DIR", str(TEST_ONLY_DIR))
    db.devices.insert_one({"_id": "OLD", "protocol": "1.x"})
    assert ota.offer(db, DEV, reading(), NOW)
    assert ota.kill(db, by="t", now=NOW) == 1
    assert ota.offer(db, DEV, reading(), NOW) is None
    dev = db.devices.find_one({"_id": DEV})
    assert dev["ota_enabled"] == 0 and dev["settings_force"] and dev["settings_reasons"] == ["kill: t"]
    assert "settings_force" not in db.devices.find_one({"_id": "OLD"})
    # the next reply signs the kill through Task 6's normal path
    out = box_settings.reply(db, DEV, reading(), NOW)
    assert out and out["seq"] == 6 and out["body"].endswith(";ota_enabled=0")
    last = db.settings_log.find_one({"device_id": DEV}, sort=[("seq", -1)])
    assert last["seq"] == 6 and last["values"]["ota_enabled"] == 0 and last["reason"] == "kill: t"
    assert last["signed_at"] is not None
    assert db.settings_log.count_documents({"device_id": "OLD"}) == 0
    ota.unkill(db, by="t", now=NOW)
    assert ota.offer(db, DEV, reading(), NOW) is None      # the box's own setting stays 0 until set back
    db.settings_log.insert_one({"device_id": DEV, "seq": 7, "values": {"ota_enabled": 1}})
    assert ota.offer(db, DEV, reading(), NOW) is None      # the server-side override is still 0
    db.devices.update_one({"_id": DEV}, {"$set": {"ota_enabled": 1}})      # what `settings set ota_enabled=1` does
    assert ota.offer(db, DEV, reading(), NOW)


# ---------------------------------------------------------------- serving

@pytest.fixture
def client(db, monkeypatch):
    monkeypatch.setattr(db_module, "_db", db)
    monkeypatch.setattr(db_module, "_client", mongomock.MongoClient())
    monkeypatch.setattr(db_module, "init_db", lambda app: None)
    monkeypatch.setenv("ROOTSTOCK_SECRETS_DIR", str(harness.TEST_ONLY_DIR))
    from main.app import create_app

    class Cfg:
        MONGO_URI = "mongodb://fake"
        DEVICE_API_KEY = ""
        DEVICE_HMAC_SECRET = "x" * 16
        PHOTO_DIR = "/tmp/none"
        ACKS_LOG = None
        SITE_NAME, SITE_LAT, SITE_LON, SITE_TZ, FLASK_PORT, TESTING = "H", 28.7, 77.7, "Asia/Kolkata", 5000, True
    app = create_app(Cfg)
    monkeypatch.setattr(db_module, "_db", db)
    return app.test_client()


def _signed_get(client, path, device=DEV):
    import hmac
    key = bytes.fromhex(json.loads((KEYS / "device-keys.json").read_text())[device]["key_hex"])
    target = f"{path}{'&' if '?' in path else '?'}device={device}"
    ts = int(datetime.now(timezone.utc).timestamp())
    sig = hmac.new(key, f"{ts}.".encode() + target.encode(), hashlib.sha256).hexdigest()
    return client.get(target, headers={"X-Sig": f"{ts}.{sig}"})


def test_chunk_route_serves_only_offered_release_bytes(client, db, rel):
    import base64
    got = _signed_get(client, "/api/v1/firmware/chunk?v=1.7.1&off=3&len=9")
    assert got.status_code == 200 and got.headers["Cache-Control"] == "no-store"
    assert base64.b64decode(got.get_data()) == IMAGE[3:12]
    whole = b"".join(base64.b64decode(_signed_get(client, f"/api/v1/firmware/chunk?v=1.7.1&off={o}&len=40").get_data())
                     for o in range(0, len(IMAGE), 40))
    assert whole == IMAGE                                                     # byte for byte
    assert _signed_get(client, "/api/v1/firmware/chunk?v=1.7.2&off=0&len=9").status_code == 404
    assert _signed_get(client, "/api/v1/firmware/chunk?v=1.7.1&off=999&len=9").status_code == 416
    man = _signed_get(client, "/api/v1/firmware/manifest").get_json()
    assert man == {"version": "1.7.1", "size": len(IMAGE), "sha256": rel["sha256"]}


@pytest.mark.parametrize("flip", ["halted", "kill", "env", "settings", "p1"])
def test_chunk_and_manifest_close_with_the_offer(client, db, rel, monkeypatch, flip):
    if flip == "halted":
        ota.set_stage(rel["sha256"], "halted", by="t", why="t", now=NOW)
    elif flip == "kill":
        ota.kill(db, by="t", now=NOW)
    elif flip == "env":
        monkeypatch.setenv("OTA_ENABLED", "0")
    elif flip == "settings":
        db.settings_log.update_many({}, {"$set": {"values.ota_enabled": 0}})
    else:
        db.box_alerts.insert_one({"device_id": DEV, "severity": "P1", "kind": "x"})
    assert _signed_get(client, "/api/v1/firmware/chunk?v=1.7.1&off=0&len=9").status_code == 404
    assert _signed_get(client, "/api/v1/firmware/manifest").status_code == 404


def test_legacy_get_without_device_is_unchanged(client, rel):
    assert client.get("/api/v1/firmware/manifest").status_code in (401, 404)


# ---------------------------------------------------------------- release scripts

def test_sign_release_refuses_key_inside_repo(tmp_path, monkeypatch):
    monkeypatch.delenv("SIGN_RELEASE_ALLOW_REPO_KEY")
    (tmp_path / "fw.bin").write_bytes(IMAGE)
    (tmp_path / "fw.elf").write_bytes(b"ELF")
    with pytest.raises(SystemExit, match="inside the repo"):
        sign_release.sign(tmp_path / "fw.bin", tmp_path / "fw.elf", "1.7.1", "1.7.0", 1, 30, KEYS / "ota-k1.pem",
                          tmp_path / "out")
    assert not (tmp_path / "out").exists()
    outside = tmp_path / "k.pem"
    outside.write_bytes((KEYS / "ota-k1.pem").read_bytes())
    got = sign_release.sign(tmp_path / "fw.bin", tmp_path / "fw.elf", "1.7.1", "1.7.0", 1, 30, outside, tmp_path / "out")
    assert (tmp_path / "out" / "image.bin").read_bytes() == IMAGE
    assert (tmp_path / "out" / "manifest.sig").read_text() == got["sig"]


def test_sign_release_refuses_a_bad_image(tmp_path):
    (tmp_path / "fw.bin").write_bytes(b"\x00not an esp image")
    (tmp_path / "fw.elf").write_bytes(b"ELF")
    with pytest.raises(SystemExit, match="refused"):
        sign_release.sign(tmp_path / "fw.bin", tmp_path / "fw.elf", "1.7.1", "1.7.0", 1, 30, KEYS / "ota-k1.pem",
                          tmp_path / "out")


def test_pinned_release_is_never_deleted_and_retire_is_refused(rel):
    ota.set_pinned(rel["sha256"], True, by="t", now=NOW)
    with pytest.raises(PermissionError):
        ota.set_stage(rel["sha256"], "retired", by="t", why="t", now=NOW)
    ota.set_stage(rel["sha256"], "halted", by="t", why="t", now=NOW)
    with pytest.raises(PermissionError):
        ota.delete_release(rel["sha256"])
    ota.set_stage(rel["sha256"], "field", by="t", why="rollback target", now=NOW)      # any release, back to field
    assert ota.get_release(rel["sha256"])["stage"] == "field"
    ota.set_pinned(rel["sha256"], False, by="t", now=NOW)
    with pytest.raises(PermissionError):
        ota.delete_release(rel["sha256"])                                              # not retired yet
    ota.set_stage(rel["sha256"], "retired", by="t", why="t", now=NOW)
    assert (rel["folder"] / "image.bin").exists()                                      # retire keeps the folder
    ota.delete_release(rel["sha256"])
    assert not rel["folder"].exists()


def test_cli_refuses_retiring_a_pinned_release(rel, db):
    out = []
    assert release_cli.main(["pin", rel["sha256"]], db=db, now=NOW, out=out.append) == 0
    assert release_cli.main(["stage", rel["sha256"], "retired"], db=db, now=NOW, out=out.append) == 1
    assert ota.get_release(rel["sha256"])["stage"] == "canary"
    assert release_cli.main(["list"], db=db, now=NOW, out=out.append) == 0
    assert any("PINNED" in line for line in out)


def test_bench_to_canary_notes_the_missing_twin(db, tmp_path):
    r = make_release(tmp_path, stage="bench")
    got = ota.set_stage(r["sha256"], "canary", by="t", why="go", now=NOW, db=db)
    assert "no twin" in got["history"][-1]["why"]
    db.devices.insert_one({"_id": "TWIN", "protocol": "1.7", "twin": True})
    ota.set_stage(r["sha256"], "bench", by="t", why="again", now=NOW, db=db)
    got = ota.set_stage(r["sha256"], "canary", by="t", why="go", now=NOW, db=db)
    assert "no twin" not in got["history"][-1]["why"]


def test_force_offer_skips_only_settings_and_24h_gates_once_and_is_logged(db, rel, caplog):
    db.settings_log.delete_many({})                                    # settings gate closed
    stored(db, 1, at(hours=-2), reset="ota", firmware="1.7.0")         # 24 h install gate closed
    assert ota.offer(db, DEV, reading(), NOW) is None
    ota.force_offer(db, rel["sha256"], DEV, by="me", now=NOW)
    assert ota.get_release(rel["sha256"])["history"][-1]["why"].startswith("force-offer")
    # every other gate still applies
    for bad in (reading(battery_v=12.0), reading(power_state=1), reading(rssi=-100)):
        assert ota.offer(db, DEV, bad, NOW) is None
    assert ota.offer(db, DEV, reading(), NOW - timedelta(hours=6)) is None            # window (05:30 IST)
    db.box_alerts.insert_one({"device_id": DEV, "severity": "P1", "kind": "x"})
    assert ota.offer(db, DEV, reading(), NOW) is None
    db.box_alerts.delete_many({})
    ota.kill(db, by="t", now=NOW)
    assert ota.offer(db, DEV, reading(), NOW) is None
    ota.unkill(db, by="t", now=NOW)
    db.settings_log.delete_many({})
    assert ota.offer(db, DEV, reading(), NOW)                          # the one offer
    assert ota.offer(db, DEV, reading(), NOW) is None                  # used


def test_force_offer_expires_after_an_hour(db, rel):
    db.settings_log.delete_many({})
    ota.force_offer(db, rel["sha256"], DEV, by="me", now=NOW)
    assert ota.offer(db, DEV, reading(), NOW + timedelta(hours=1, seconds=1)) is None
    assert ota.offer(db, DEV, reading(), NOW + timedelta(minutes=59))


def test_force_offer_is_for_the_named_device_and_release(db, rel, tmp_path):
    db.devices.insert_one({"_id": "TEST-BOX-2", "protocol": "1.7"})
    other = make_release(tmp_path, fw="1.7.2", image=IMAGE + b"2", name="o", seq=8, stage="bench")
    db.settings_log.delete_many({})
    ota.force_offer(db, other["sha256"], DEV, by="me", now=NOW)
    ota.set_stage(other["sha256"], "canary", by="t", why="t", now=NOW)
    assert ota.offer(db, "TEST-BOX-2", reading(device_id="TEST-BOX-2"), NOW) is None
    assert ota.offer(db, DEV, reading(), NOW)["body"] == other["body"]


def test_on_batch_never_raises_and_offers_nothing_on_a_fault(db, rel, monkeypatch):
    class Res:
        stored, newest = 1, reading()
    monkeypatch.setattr(ota, "note_state", lambda *a: 1 / 0)
    assert ota.on_batch(db, DEV, Res, NOW) is None


def test_probation_seq_rate_floor_is_ninety_percent_after_six_hours(db, rel):
    def run(step_min, interval_s=300, hours=20):
        db.readings.delete_many({})
        n = hours * 60 // step_min
        stored(db, 0, at(hours=-hours - 1), firmware="1.7.0", interval_s=interval_s)     # the install needs a reading before it
        for k in range(n):
            stored(db, k + 1, at(hours=-hours, minutes=step_min * k), firmware="1.7.1",
                   reset="ota" if k == 0 else None, interval_s=interval_s, sens={"sht": "ok"}, min_heap=150000)
        return ota.probation(db, rel["sha256"], NOW)
    got = run(10)                                    # half the expected readings
    assert got["verdict"] == "trip" and any("seq_rate" in r for r in got["reasons"])
    assert run(5)["verdict"] == "running"            # every reading present
    assert run(5 * 1, hours=3)["verdict"] == "running"     # under six hours the rate is not judged


def test_forced_release_stays_downloadable_after_the_offer_but_only_that_release(client, db, rel, tmp_path):
    now = datetime.now(timezone.utc)
    other = make_release(tmp_path, fw="1.7.2", image=IMAGE + b"2", name="o", seq=8)
    db.settings_log.delete_many({})                                    # settings gate closed for everything
    assert _signed_get(client, "/api/v1/firmware/chunk?v=1.7.1&off=0&len=9").status_code == 404
    ota.force_offer(db, rel["sha256"], DEV, by="me", now=now)
    db.ota_control.update_one({"_id": f"force:{DEV}"}, {"$set": {"used": True}})     # the offer went out
    assert _signed_get(client, "/api/v1/firmware/chunk?v=1.7.1&off=0&len=9").status_code == 200
    assert _signed_get(client, "/api/v1/firmware/chunk?v=1.7.2&off=0&len=9").status_code == 404
    assert other["fw"] == "1.7.2"
