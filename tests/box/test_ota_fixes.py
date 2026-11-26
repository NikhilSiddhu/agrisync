"""Task 7 review fixes: probation edge cases, the P1 runbook commands, chunk bounds, install and sign guards."""
import getpass
import hashlib
import json
import logging
import os
import shutil
from datetime import datetime, timedelta, timezone

import pytest

from scripts import publish_firmware
from scripts import release as release_cli
from scripts import settings as settings_cli
from scripts import sign_release
from src import device_link
from src.box import kv, ota
from tests.box import harness
from tests.box.test_ota import (DEV, IMAGE, KEYS, NOW, _fresh_reading, _signed_get, at, client, db, env,  # noqa: F401
                                make_release, reading, rel, stored)

FW_URL = "/api/v1/firmware/chunk?v=1.7.1"


# ---------------------------------------------------------------- I1: an old install is not re-judged

def _old_install(db, *, watchdog_at=None, gap=None, step_h=6):
    """1.7.1 installed 20 days ago (outside the 11-day look-back), clean since except what the test adds."""
    stored(db, 1, at(days=-20, hours=-1), firmware="1.7.0", interval_s=step_h * 3600)
    stored(db, 2, at(days=-20), firmware="1.7.1", reset="ota", interval_s=step_h * 3600)
    seq, t = 3, at(days=-12)
    while t <= NOW:
        if not (gap and gap[0] <= t < gap[1]):
            stored(db, seq, t, firmware="1.7.1", interval_s=step_h * 3600,
                   reset="watchdog" if watchdog_at is not None and t == watchdog_at else None)
            seq += 1
        t += timedelta(hours=step_h)


def test_a_watchdog_nine_days_ago_does_not_halt_a_release_installed_twenty_days_ago(db, rel):
    _old_install(db, watchdog_at=at(days=-9))
    ota._check_probation(db, DEV, NOW)
    assert ota.get_release(rel["sha256"])["stage"] == "canary"
    assert db.box_alerts.count_documents({"severity": "P1"}) == 0
    assert ota.probation(db, rel["sha256"], NOW)["verdict"] == "running"


def test_a_ten_hour_gap_ten_days_ago_does_not_halt_a_release_installed_twenty_days_ago(db, rel):
    _old_install(db, gap=(at(days=-10), at(days=-10, hours=10)), step_h=1)
    ota._check_probation(db, DEV, NOW)
    assert ota.get_release(rel["sha256"])["stage"] == "canary"
    assert not ota.open_p1(db, DEV)


def test_an_install_that_replaced_a_newer_firmware_is_not_an_install(db, rel):
    stored(db, 1, at(days=-5), firmware="1.7.2", interval_s=3600)
    stored(db, 2, at(days=-4, hours=-20), firmware="1.7.1", interval_s=3600, reset="watchdog")
    assert ota.probation(db, rel["sha256"], NOW)["verdict"] == "running"


# ---------------------------------------------------------------- I2: the rate follows each reading's own interval

def _rate_case(db, rel, segments):
    """An install reading at -total hours, then segments of (hours, step_s, interval_s); returns the verdict."""
    db.readings.delete_many({})
    total = sum(h for h, _, _ in segments)
    stored(db, 1, at(hours=-total - 1), firmware="1.7.0", interval_s=300)
    t, seq, first = at(hours=-total), 2, True
    for hours, step, interval in segments:
        end = t + timedelta(hours=hours)
        while t < end:
            stored(db, seq, t, firmware="1.7.1", reset="ota" if first else None, interval_s=interval,
                   sens={"sht": "ok"}, min_heap=150000)
            first, seq, t = False, seq + 1, t + timedelta(seconds=step)
    return ota.probation(db, rel["sha256"], NOW)


def _retag_last(db, interval_s):
    last = db.readings.find_one(sort=[("seq", -1)])
    db.readings.update_one({"_id": last["_id"]}, {"$set": {"interval_s": interval_s}})


@pytest.mark.parametrize("tail", [150, 600])
def test_clean_ten_hours_at_300s_does_not_trip_when_the_newest_reading_has_another_interval(db, rel, tail):
    _rate_case(db, rel, [(10, 300, 300)])
    _retag_last(db, tail)
    assert ota.probation(db, rel["sha256"], NOW) == {"verdict": "running", "reasons": []}


def test_a_wet_night_hour_at_150s_after_nine_hours_at_300s_is_clean(db, rel):
    assert _rate_case(db, rel, [(9, 300, 300), (1, 150, 150)]) == {"verdict": "running", "reasons": []}


@pytest.mark.parametrize("tail", [None, 150])
def test_half_the_readings_still_trip_whatever_the_tail_interval(db, rel, tail):
    _rate_case(db, rel, [(10, 600, 300)])
    if tail:
        _retag_last(db, tail)
    got = ota.probation(db, rel["sha256"], NOW)
    assert got["verdict"] == "trip" and any("seq_rate" in r for r in got["reasons"])


# ---------------------------------------------------------------- I3: alerts, resolve, the log line

def _alerts(db):
    db.box_alerts.insert_many([
        {"device_id": DEV, "severity": "P1", "kind": "ota:halt:1.7.1", "count": 1, "reason": "probation: crash"},
        {"device_id": DEV, "severity": "P2", "kind": "ota_state:unknown", "count": 3},
        {"device_id": DEV, "severity": "P1", "kind": "old", "resolved": True},
        {"device_id": "OTHER", "severity": "P1", "kind": "ota:halt:1.7.1"},
    ])


def test_release_alerts_lists_open_p1_and_p2_and_filters_by_device(db, capsys):
    _alerts(db)
    out = []
    assert release_cli.main(["alerts"], db=db, now=NOW, out=out.append) == 0
    assert len(out) == 3 and not any("old" in line for line in out)
    out.clear()
    assert release_cli.main(["alerts", "--device", DEV], db=db, now=NOW, out=out.append) == 0
    assert len(out) == 2 and all(DEV in line for line in out)
    assert any("P1" in line and "ota:halt:1.7.1" in line for line in out)


def test_release_resolve_closes_open_alerts_for_the_device_only(db, monkeypatch):
    monkeypatch.setattr(getpass, "getuser", lambda: "tester")
    _alerts(db)
    out = []
    assert release_cli.main(["resolve", "--device", DEV, "--why", "judged: false trip"], db=db, now=NOW,
                            out=out.append) == 0
    assert out == ["resolved 2 alert(s) for TEST-BOX-1"]
    done = list(db.box_alerts.find({"device_id": DEV, "resolved": True, "resolved_by": "tester"}))
    assert len(done) == 2 and all(d.get("resolved_why") for d in done)
    mine = db.box_alerts.find_one({"kind": "ota:halt:1.7.1", "device_id": DEV})
    assert mine["resolved_at"].replace(tzinfo=None) == NOW.replace(tzinfo=None) and mine["resolved_why"] == "judged: false trip"
    assert db.box_alerts.find_one({"device_id": "OTHER"}).get("resolved") is not True
    assert not ota.open_p1(db, DEV)


def test_release_resolve_by_kind_and_why_is_required(db, monkeypatch):
    _alerts(db)
    out = []
    assert release_cli.main(["resolve", "--device", DEV, "--kind", "ota_state:unknown", "--why", "seen"],
                            db=db, now=NOW, out=out.append) == 0
    assert out == ["resolved 1 alert(s) for TEST-BOX-1"] and ota.open_p1(db, DEV)
    with pytest.raises(SystemExit):
        release_cli.main(["resolve", "--device", DEV], db=db, now=NOW, out=out.append)
    with pytest.raises(SystemExit):
        release_cli.main(["resolve", "--why", "x"], db=db, now=NOW, out=out.append)


def test_a_repeat_halt_after_resolving_reopens_the_p1(db, rel):
    ota.halt(db, rel, DEV, "probation: crash", NOW)
    release_cli.main(["resolve", "--device", DEV, "--why", "judged"], db=db, now=NOW, out=lambda *_: None)
    assert not ota.open_p1(db, DEV)
    ota.set_stage(rel["sha256"], "canary", by="t", why="again", now=NOW)
    ota.halt(db, ota.get_release(rel["sha256"]), DEV, "probation: crash", NOW)
    assert ota.open_p1(db, DEV)


def test_open_p1_as_the_only_closed_gate_logs_once_an_hour(db, rel, caplog):
    caplog.set_level(logging.INFO, logger="src.box.ota")
    db.box_alerts.insert_one({"device_id": DEV, "severity": "P1", "kind": "x"})

    def lines():
        return [r for r in caplog.records if "open P1" in r.getMessage()]
    assert ota.offer(db, DEV, reading(), NOW) is None
    assert len(lines()) == 1 and DEV in lines()[0].getMessage() and lines()[0].levelno == logging.INFO
    assert ota.offer(db, DEV, reading(), NOW + timedelta(minutes=59)) is None
    assert len(lines()) == 1
    assert ota.offer(db, DEV, reading(), NOW + timedelta(minutes=61)) is None
    assert len(lines()) == 2


def test_no_p1_line_when_another_gate_is_also_closed(db, rel, caplog):
    caplog.set_level(logging.INFO, logger="src.box.ota")
    db.box_alerts.insert_one({"device_id": DEV, "severity": "P1", "kind": "x"})
    db.settings_log.delete_many({})                                 # settings gate shut too
    assert ota.offer(db, DEV, reading(), NOW) is None
    assert ota.offered_for_download(db, DEV, NOW) is None
    assert not [r for r in caplog.records if "open P1" in r.getMessage()]


def test_the_download_path_logs_the_p1_too(db, rel, caplog):
    caplog.set_level(logging.INFO, logger="src.box.ota")
    db.box_alerts.insert_one({"device_id": DEV, "severity": "P1", "kind": "x"})
    assert ota.offered_for_download(db, DEV, NOW) is None
    assert [r for r in caplog.records if "open P1" in r.getMessage()]


# ---------------------------------------------------------------- M1: chunk bounds and the survivors

@pytest.mark.parametrize("query", ["off=-1&len=9", f"off={len(IMAGE)}&len=9", "off=0&len=0", "off=0&len=-1",
                                   "off=0&len=3073", "off=9999999999&len=9"])
def test_chunk_out_of_bounds_is_416(client, rel, query):
    assert _signed_get(client, f"{FW_URL}&{query}").status_code == 416


def test_chunk_edges_that_are_allowed(client, rel):
    import base64
    last = _signed_get(client, f"{FW_URL}&off={len(IMAGE) - 1}&len=9")
    assert last.status_code == 200 and base64.b64decode(last.get_data()) == IMAGE[-1:]
    full = _signed_get(client, f"{FW_URL}&off=0&len=3072")
    assert full.status_code == 200 and base64.b64decode(full.get_data()) == IMAGE


def test_chunk_with_a_device_never_falls_back_to_the_legacy_image(client, rel, tmp_path):
    src = tmp_path / "legacy.bin"
    src.write_bytes(IMAGE + b"legacy")
    publish_firmware.publish(src, "1.6.5", device_link.firmware_dir())
    assert device_link.firmware_path("1.6.5") is not None                       # the legacy image is there
    assert _signed_get(client, "/api/v1/firmware/chunk?v=1.6.5&off=0&len=9").status_code == 404


def test_force_offer_serves_the_forced_release_not_the_newest(db, rel, tmp_path):
    newer = make_release(tmp_path, fw="1.7.2", image=IMAGE + b"2", name="n", seq=8)
    assert ota.offer(db, DEV, reading(), NOW)["body"] == newer["body"]
    ota.force_offer(db, rel["sha256"], DEV, by="me", now=NOW)
    assert ota.offer(db, DEV, reading(), NOW)["body"] == rel["body"]


def test_a_used_force_still_expires_for_downloads(db, rel):
    db.settings_log.delete_many({})
    ota.force_offer(db, rel["sha256"], DEV, by="me", now=NOW)
    db.ota_control.update_one({"_id": f"force:{DEV}"}, {"$set": {"used": True}})
    assert ota.offered_for_download(db, DEV, NOW + timedelta(minutes=59))["sha256"] == rel["sha256"]
    assert ota.offered_for_download(db, DEV, NOW + timedelta(hours=1, seconds=1)) is None


def _never_offered(db, sha):
    assert ota.get_release(sha) is None
    assert sha not in [r["sha256"] for r in ota.list_releases()]
    assert ota.offer(db, DEV, reading(), NOW) is None


def test_corrupt_signature_text_is_never_offered(db, rel):
    path = rel["folder"] / "manifest.sig"
    path.write_text(path.read_text().upper())                         # raw r||s must be lower-case hex
    _never_offered(db, rel["sha256"])


def test_wrong_size_in_the_manifest_is_never_offered(db, rel):
    path = rel["folder"] / "manifest.kv"
    body = path.read_text()
    assert f"size={len(IMAGE)}" in body
    path.write_text(body.replace(f"size={len(IMAGE)}", f"size={len(IMAGE) + 1}"))
    _never_offered(db, rel["sha256"])


def test_an_image_with_the_right_size_but_other_bytes_is_never_offered(db, rel):
    (rel["folder"] / "image.bin").write_bytes(IMAGE[:-1] + b"Z")
    _never_offered(db, rel["sha256"])


def test_a_folder_not_named_after_its_sha_is_never_offered(db, rel):
    moved = rel["folder"].parent / ("f" * 64)
    rel["folder"].rename(moved)
    assert ota.get_release("f" * 64) is None and ota.list_releases() == []
    assert ota.offer(db, DEV, reading(), NOW) is None


def test_a_release_without_a_key_is_k1_and_a_k2_release_says_k2(db, tmp_path):
    k1 = make_release(tmp_path, name="a")
    meta = json.loads((k1["folder"] / "release.json").read_text())
    meta.pop("key")
    (k1["folder"] / "release.json").write_text(json.dumps(meta))
    assert ota.get_release(k1["sha256"])["key"] == "k1"
    assert ota.offer(db, DEV, reading(), NOW)["key"] == "k1"
    src = tmp_path / "k2-src"
    src.mkdir()
    (src / "fw.bin").write_bytes(IMAGE + b"k2")
    (src / "fw.elf").write_bytes(b"ELF")
    out = tmp_path / "k2-out"
    sign_release.sign(src / "fw.bin", src / "fw.elf", "1.7.2", "1.7.0", 8, 30, KEYS / "ota-k2.pem", out,
                      key_id="k2", now=NOW.timestamp())
    k2 = ota.install_release(out, by="t", now=NOW)
    ota.set_stage(k2["sha256"], "canary", by="t", why="t", now=NOW)
    got = ota.offer(db, DEV, reading(), NOW)
    assert got["key"] == "k2"
    assert kv.verify_body((harness.KEY_DIR / "ota-k2.pub.pem").read_bytes(), got["body"], got["sig"])


# ---------------------------------------------------------------- M1: probation boundaries

def _clean_after_install(db, hours_ago=80):
    stored(db, 1, at(hours=-hours_ago - 2), firmware="1.7.0")
    stored(db, 2, at(hours=-hours_ago), firmware="1.7.1", reset="ota", interval_s=7200)
    for i in range(3, 3 + hours_ago // 2):
        stored(db, i, at(hours=-hours_ago + 2 * (i - 2)), firmware="1.7.1", interval_s=7200)


def test_probation_window_is_72_hours(db, rel):
    _clean_after_install(db)
    stored(db, 500, at(hours=-80 + 71), firmware="1.7.1", crash={"guard": 0})              # inside
    assert ota.probation(db, rel["sha256"], NOW)["verdict"] == "trip"
    db.readings.delete_many({"seq": 500})
    stored(db, 501, at(hours=-80 + 73), firmware="1.7.1", crash={"guard": 0})              # after
    assert ota.probation(db, rel["sha256"], NOW) == {"verdict": "pass", "reasons": []}


def test_seq_rate_is_judged_from_six_hours_inclusive(db, rel):
    def verdict(elapsed):
        db.readings.delete_many({})
        stored(db, 1, at(hours=-30), firmware="1.7.0", interval_s=300)
        stored(db, 2, NOW - elapsed, firmware="1.7.1", reset="ota", interval_s=300)
        return ota.probation(db, rel["sha256"], NOW)
    assert verdict(timedelta(hours=5, minutes=59, seconds=59))["verdict"] == "running"
    got = verdict(timedelta(hours=6))
    assert got["verdict"] == "trip" and any("seq_rate" in r for r in got["reasons"])


def _slope_case(db, rel, span_h):
    db.readings.delete_many({})
    for i in range(72):
        stored(db, i, at(days=-4, hours=i), firmware="1.7.0", battery_v=12.9, interval_s=3600)
    for i in range(span_h + 1):
        stored(db, 100 + i, at(hours=-span_h - 1 + i), firmware="1.7.1", reset="ota" if i == 0 else None,
               battery_v=12.9 - 0.02 * i, interval_s=3600)
    return ota.probation(db, rel["sha256"], NOW)


def test_battery_slope_needs_a_twelve_hour_span(db, rel):
    assert _slope_case(db, rel, 11) == {"verdict": "running", "reasons": []}
    got = _slope_case(db, rel, 12)
    assert got["verdict"] == "trip" and any("battery_slope" in r for r in got["reasons"])


def test_halt_is_idempotent_one_p1_and_one_history_row(db, rel):
    stale = ota.get_release(rel["sha256"])
    ota.halt(db, stale, DEV, "first", NOW)
    ota.halt(db, stale, DEV, "second", NOW)
    assert db.box_alerts.count_documents({"severity": "P1"}) == 1
    assert db.box_alerts.find_one({"severity": "P1"})["count"] == 1
    assert [h["stage"] for h in ota.get_release(rel["sha256"])["history"]].count("halted") == 1


def test_brownouts_with_no_battery_reading_count_toward_the_trip(db, rel):
    stored(db, 1, at(hours=-5), firmware="1.7.0")
    stored(db, 2, at(hours=-3), firmware="1.7.1", reset="ota")
    stored(db, 3, at(hours=-2), firmware="1.7.1", reset="brownout", battery_v=None)
    assert ota.probation(db, rel["sha256"], NOW)["verdict"] == "running"
    stored(db, 4, at(hours=-1), firmware="1.7.1", reset="brownout", battery_v=None)
    assert ota.probation(db, rel["sha256"], NOW)["verdict"] == "trip"


# ---------------------------------------------------------------- M3: what the gating reading may say

@pytest.mark.parametrize("over", [{"battery_v": float("nan")}, {"battery_v": float("inf")}, {"battery_v": True},
                                  {"rssi": float("nan")}, {"rssi": True}, {"power_state": False},
                                  {"power_state": 0.0}, {"power_state": "0"}, {"power_state": float("nan")}])
def test_non_finite_bool_and_non_int_gating_values_close_the_offer(db, rel, over):
    assert ota.offer(db, DEV, reading(), NOW)
    assert ota.offer(db, DEV, reading(**over), NOW) is None


def test_the_gating_reading_must_be_recent(db, rel):
    now_s = int(NOW.timestamp())
    assert ota.offer(db, DEV, reading(sampled_at=now_s - 59 * 60), NOW)
    assert ota.offer(db, DEV, reading(sampled_at=now_s - 61 * 60), NOW) is None        # a backlog flush
    assert ota.offer(db, DEV, reading(sampled_at=now_s + 61 * 60), NOW) is None        # a clock in the future
    for bad in (None, "now", True, float("nan")):
        assert ota.offer(db, DEV, reading(sampled_at=bad), NOW) is None
    stale = {k: v for k, v in reading().items() if k != "sampled_at"}
    stale["sampled_at"] = None
    assert ota.offer(db, DEV, stale, NOW) is None


def test_expiry_that_cannot_be_read_is_expired():
    for bad in (None, "", "abc", "1.5e9", [], {}):
        assert ota._expired({"exp": bad}, NOW) is True
    assert ota._expired({}, NOW) is True
    assert ota._expired({"exp": str(int(NOW.timestamp()) + 1)}, NOW) is False
    assert ota._expired({"exp": str(int(NOW.timestamp()))}, NOW) is True


# ---------------------------------------------------------------- M2: the device override

def test_kill_then_unkill_before_the_next_batch_does_not_reopen_offers_or_chunks(client, db, rel):
    assert _signed_get(client, f"{FW_URL}&off=0&len=9").status_code == 200
    ota.kill(db, by="t", now=NOW)
    ota.unkill(db, by="t", now=NOW)                        # the box has not yet signed ota_enabled=0
    assert db.devices.find_one({"_id": DEV})["ota_enabled"] == 0
    assert ota.offer(db, DEV, reading(), NOW) is None
    assert _signed_get(client, f"{FW_URL}&off=0&len=9").status_code == 404


def test_settings_set_ota_enabled_0_closes_chunks_at_once(client, db, rel):
    assert _signed_get(client, f"{FW_URL}&off=0&len=9").status_code == 200
    assert settings_cli.main(["--device", DEV, "set", "ota_enabled=0", "--why", "t"], db=db) == 0
    assert _signed_get(client, f"{FW_URL}&off=0&len=9").status_code == 404
    assert ota.offer(db, DEV, reading(), NOW) is None
    assert settings_cli.main(["--device", DEV, "set", "ota_enabled=1", "--why", "t"], db=db) == 0
    assert ota.offer(db, DEV, reading(), NOW)


def test_a_missing_override_counts_as_on_and_an_unknown_device_is_closed(db, rel):
    assert "ota_enabled" not in db.devices.find_one({"_id": DEV})
    assert ota.offer(db, DEV, reading(), NOW)
    db.devices.delete_many({})
    assert ota.offer(db, DEV, reading(), NOW) is None


# ---------------------------------------------------------------- M4: no work without a live release

def test_on_batch_does_nothing_when_no_release_is_at_canary_or_field(db, tmp_path, monkeypatch):
    r = make_release(tmp_path, stage="bench")
    calls = []
    monkeypatch.setattr(ota, "_history_rows", lambda *a, **k: calls.append(1) or [])

    class Res:
        stored, newest = 1, reading()
    assert ota.on_batch(db, DEV, Res, NOW) is None and calls == []
    for stage in ("halted", "retired"):
        ota.set_stage(r["sha256"], stage, by="t", why="t", now=NOW)
        assert ota.on_batch(db, DEV, Res, NOW) is None and calls == []
    ota.set_stage(r["sha256"], "canary", by="t", why="t", now=NOW)
    assert ota.on_batch(db, DEV, Res, NOW)
    assert calls


# ---------------------------------------------------------------- M5: install_release

def _source(tmp_path, **kw):
    r = make_release(tmp_path, **kw)
    return r, tmp_path / "rel-out"


def test_publishing_a_live_pinned_canary_again_is_refused_and_changes_nothing(rel, tmp_path, capsys):
    ota.set_pinned(rel["sha256"], True, by="t", now=NOW)
    before = {p.name: p.read_bytes() for p in rel["folder"].iterdir()}
    with pytest.raises(ota.ReleaseExists):
        ota.install_release(tmp_path / "rel-out", by="t", now=NOW)
    assert publish_firmware.main(["--release", str(tmp_path / "rel-out")]) == 1
    assert "already exists" in capsys.readouterr().err
    assert {p.name: p.read_bytes() for p in rel["folder"].iterdir()} == before
    got = ota.get_release(rel["sha256"])
    assert got["stage"] == "canary" and got["pinned"] is True and len(got["history"]) == 3


def test_an_inconsistent_source_never_touches_an_existing_release(rel, tmp_path):
    before = {p.name: p.read_bytes() for p in rel["folder"].iterdir()}
    bad = tmp_path / "bad"
    shutil.copytree(tmp_path / "rel-out", bad)
    (bad / "image.bin").write_bytes(IMAGE[:-1] + b"Z")
    with pytest.raises(ValueError):
        ota.install_release(bad, by="t", now=NOW)
    assert {p.name: p.read_bytes() for p in rel["folder"].iterdir()} == before
    assert ota.get_release(rel["sha256"])["stage"] == "canary"


def test_an_inconsistent_new_source_leaves_nothing_behind(tmp_path):
    src = tmp_path / "src"
    src.mkdir()
    (src / "fw.bin").write_bytes(IMAGE)
    (src / "fw.elf").write_bytes(b"ELF")
    sign_release.sign(src / "fw.bin", src / "fw.elf", "1.7.1", "1.7.0", 7, 30, KEYS / "ota-k1.pem", tmp_path / "o",
                      now=NOW.timestamp())
    (tmp_path / "o" / "image.bin").write_bytes(IMAGE[:-1] + b"Z")
    with pytest.raises(ValueError, match="not consistent"):
        ota.install_release(tmp_path / "o", by="t", now=NOW)
    assert list(ota.releases_dir().iterdir()) == []


@pytest.mark.parametrize("sha", ["../evil", "A" * 64, "a" * 63, "", None, 7])
def test_the_release_sha_must_be_64_lowercase_hex(tmp_path, sha):
    out = tmp_path / "o"
    out.mkdir()
    (out / "release.json").write_text(json.dumps({"sha256": sha, "fw": "1.7.1"}))
    with pytest.raises(ValueError, match="sha256"):
        ota.install_release(out, by="t", now=NOW)
    assert not (tmp_path / "evil").exists()
    assert not ota.releases_dir().exists() or list(ota.releases_dir().iterdir()) == []


def test_install_runs_check_image_on_the_pi(tmp_path, monkeypatch):
    src = tmp_path / "src"
    src.mkdir()
    (src / "fw.bin").write_bytes(IMAGE)
    (src / "fw.elf").write_bytes(b"ELF")
    sign_release.sign(src / "fw.bin", src / "fw.elf", "1.7.1", "1.7.0", 7, 30, KEYS / "ota-k1.pem", tmp_path / "o",
                      now=NOW.timestamp())
    monkeypatch.setattr(publish_firmware, "check_image", lambda data: ["contains DEVICE_HMAC_SECRET"])
    with pytest.raises(ValueError, match="DEVICE_HMAC_SECRET"):
        ota.install_release(tmp_path / "o", by="t", now=NOW)
    assert list(ota.releases_dir().iterdir()) == []


def test_a_fresh_install_lands_at_bench_with_a_published_row(tmp_path):
    r = make_release(tmp_path, stage="bench")
    assert r["stage"] == "bench" and r["history"][0]["why"] == "published"
    assert [p.name for p in ota.releases_dir().iterdir()] == [r["sha256"]]


# ---------------------------------------------------------------- M6: sign_release

def _inputs(tmp_path):
    (tmp_path / "fw.bin").write_bytes(IMAGE)
    (tmp_path / "fw.elf").write_bytes(b"ELF")
    return tmp_path / "fw.bin", tmp_path / "fw.elf"


def _nothing_written(tmp_path):
    return sorted(p.name for p in tmp_path.iterdir()) == ["fw.bin", "fw.elf"] or \
        sorted(p.name for p in tmp_path.iterdir()) == ["fw.bin"]


def test_sign_release_checks_every_input_before_writing(tmp_path):
    image, elf = _inputs(tmp_path)
    out = tmp_path / "out"
    with pytest.raises(SystemExit, match="elf"):
        sign_release.sign(image, tmp_path / "missing.elf", "1.7.1", "1.7.0", 1, 30, KEYS / "ota-k1.pem", out)
    with pytest.raises(SystemExit, match="expires"):
        sign_release.sign(image, elf, "1.7.1", "1.7.0", 1, 0, KEYS / "ota-k1.pem", out)
    with pytest.raises(SystemExit, match="expires"):
        sign_release.sign(image, elf, "1.7.1", "1.7.0", 1, -3, KEYS / "ota-k1.pem", out)
    with pytest.raises(SystemExit, match="key-id"):
        sign_release.sign(image, elf, "1.7.1", "1.7.0", 1, 30, KEYS / "ota-k1.pem", out, key_id="k3")
    with pytest.raises(SystemExit, match="key"):
        sign_release.sign(image, elf, "1.7.1", "1.7.0", 1, 30, tmp_path / "nokey.pem", out)
    assert sorted(p.name for p in tmp_path.iterdir()) == ["fw.bin", "fw.elf"]       # nothing, not even a temp dir


def test_sign_release_writes_via_a_temp_dir_and_leaves_only_out(tmp_path):
    image, elf = _inputs(tmp_path)
    sign_release.sign(image, elf, "1.7.1", "1.7.0", 1, 30, KEYS / "ota-k1.pem", tmp_path / "out")
    assert sorted(p.name for p in tmp_path.iterdir()) == ["fw.bin", "fw.elf", "out"]
    assert sorted(p.name for p in (tmp_path / "out").iterdir()) == [
        "firmware.elf", "image.bin", "manifest.kv", "manifest.sig", "release.json"]


def test_sign_release_refuses_a_non_empty_out(tmp_path):
    image, elf = _inputs(tmp_path)
    (tmp_path / "out").mkdir()
    (tmp_path / "out" / "keep").write_text("x")
    with pytest.raises(SystemExit, match="already exists"):
        sign_release.sign(image, elf, "1.7.1", "1.7.0", 1, 30, KEYS / "ota-k1.pem", tmp_path / "out")
    assert [p.name for p in (tmp_path / "out").iterdir()] == ["keep"]


def test_sign_release_verifies_its_own_signature(tmp_path, monkeypatch):
    image, elf = _inputs(tmp_path)
    monkeypatch.setattr(sign_release.kv, "sign_body", lambda key, body: "0" * 128)
    with pytest.raises(SystemExit, match="signature"):
        sign_release.sign(image, elf, "1.7.1", "1.7.0", 1, 30, KEYS / "ota-k1.pem", tmp_path / "out")
    assert sorted(p.name for p in tmp_path.iterdir()) == ["fw.bin", "fw.elf"]


# ---------------------------------------------------------------- M7: force-offer refuses what cannot be offered

@pytest.mark.parametrize("stage,code", [("bench", 1), ("halted", 1), ("retired", 1), ("canary", 0), ("field", 0)])
def test_cli_force_offer_only_for_canary_or_field(db, rel, capsys, stage, code):
    ota.set_stage(rel["sha256"], stage, by="t", why="t", now=NOW)
    out = []
    assert release_cli.main(["force-offer", rel["sha256"], "--device", DEV, "--once"], db=db, now=NOW,
                            out=out.append) == code
    if code:
        assert "canary or field" in capsys.readouterr().err
        assert db.ota_control.find_one({"_id": f"force:{DEV}"}) is None and not out
    else:
        assert db.ota_control.find_one({"_id": f"force:{DEV}"}) and out


# ---------------------------------------------------------------- M8: release.json is replaced atomically

def test_write_meta_fsyncs_and_a_failed_replace_leaves_the_old_file_whole(rel, monkeypatch):
    path = rel["folder"] / "release.json"
    synced = []
    real_fsync = os.fsync
    monkeypatch.setattr(ota.os, "fsync", lambda fd: (synced.append(fd), real_fsync(fd))[1])
    ota.set_pinned(rel["sha256"], True, by="t", now=NOW)
    assert synced and json.loads(path.read_text())["pinned"] is True
    before = path.read_bytes()

    def boom(src, dst):
        raise OSError("disk full")
    monkeypatch.setattr(ota.os, "replace", boom)
    with pytest.raises(OSError):
        ota.set_pinned(rel["sha256"], False, by="t", now=NOW)
    assert path.read_bytes() == before
    assert hashlib.sha256(IMAGE).hexdigest() == rel["sha256"]
