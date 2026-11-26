"""Final review fixes: the single-reading route, GET id from verified auth, nested JSON, release key and signer
checks, one OTA_ENABLED default. TEST-ONLY keys only."""
import hashlib
import hmac
import json

import mongomock
import pytest

from scripts import settings as settings_cli
from scripts import sign_release
from src import device_link
from src.box import ota, settings
from tests.box import harness
from tests.box.test_auth import (BATCH, NOW as AUTH_NOW, box17, client as bare_client, legacy_key, post,  # noqa: F401
                                 sign, _state)
from tests.box.test_ota import (DEV, IMAGE, KEYS, NOW, client, db, env, _fresh_reading, at,  # noqa: F401
                                make_release, reading, stored, rel)

SINGLE = "/api/v1/sensors/readings"


def _single(c, device, headers=None, signer=None):
    body = json.dumps({"device_id": device, "firmware": "1.7.2", "battery_v": 12.9},
                      separators=(",", ":")).encode()
    h = {"X-Sig": sign(signer, AUTH_NOW, body)} if signer else {}
    h.update(headers or {})
    return c.post(SINGLE, data=body, content_type="application/json", headers=h)


# ---------------------------------------------------------------- I1

def test_single_reading_for_a_17_id_with_the_legacy_secret_is_401(box17):
    r = _single(box17, "TEST-BOX-1", signer=legacy_key())
    assert r.status_code == 401
    assert box17.db.readings.count_documents({}) == 0


def test_single_reading_for_a_17_id_with_the_api_key_is_401(box17):
    box17.application.config["DEVICE_API_KEY"] = "test-only-api-key"
    r = _single(box17, "TEST-BOX-1", headers={"X-API-Key": "test-only-api-key"})
    assert r.status_code == 401
    assert box17.db.readings.count_documents({}) == 0


def test_single_reading_for_a_legacy_device_is_still_accepted(box17):
    box17.application.config["DEVICE_API_KEY"] = "test-only-api-key"
    assert _single(box17, "esp32-legacy-01", signer=legacy_key()).status_code == 201
    assert _single(box17, "no-doc-device", headers={"X-API-Key": "test-only-api-key"}).status_code == 201


def test_a_seqless_row_with_a_higher_firmware_cannot_halt_a_release(db, tmp_path):
    r = make_release(tmp_path, fw="1.7.2", seq=8, stage="canary")
    db.readings.insert_one({"device_id": DEV, "ts": at(hours=-3), "firmware": "1.7.2"})        # no seq: legacy-route row
    stored(db, 1, at(hours=-2), firmware="1.7.1")
    stored(db, 2, at(hours=-1), firmware="1.7.1")
    ota._scan_regressions(db, DEV, NOW)
    assert ota.get_release(r["sha256"])["stage"] == "canary"
    assert db.box_alerts.count_documents({"severity": "P1"}) == 0


# ---------------------------------------------------------------- M1

def _twin_get(client, db, monkeypatch, target):
    db.devices.insert_one({"_id": "TEST-BOX-2", "protocol": "1.7", "status": "active", "key_epoch": 1})
    seen = []
    monkeypatch.setattr(ota, "offered_for_download", lambda d, device, *a, **k: seen.append(device))
    key = bytes.fromhex(json.loads((KEYS / "device-keys.json").read_text())["TEST-BOX-2"]["key_hex"])
    ts = int(NOW.timestamp())
    monkeypatch.setattr("src.box.auth.time.time", lambda: ts)
    sig = hmac.new(key, f"{ts}.".encode() + target.encode(), hashlib.sha256).hexdigest()
    return client.get(target, headers={"X-Sig": f"{ts}.{sig}"}), seen


@pytest.mark.parametrize("path", ["/api/v1/firmware/manifest", "/api/v1/firmware/chunk?v=1.7.1&off=0&len=9"])
def test_encoded_device_name_cannot_borrow_another_boxs_offer(client, db, rel, monkeypatch, path):
    sep = "&" if "?" in path else "?"
    resp, seen = _twin_get(client, db, monkeypatch, f"{path}{sep}d%65vice={DEV}&device=TEST-BOX-2")
    assert resp.status_code == 401
    assert DEV not in seen


def test_get_routes_use_the_device_auth_verified(client, db, rel, monkeypatch):
    resp, seen = _twin_get(client, db, monkeypatch, "/api/v1/firmware/manifest?device=TEST-BOX-2")
    assert seen == ["TEST-BOX-2"]


# ---------------------------------------------------------------- M2

DEEP = b"[" * 100000 + b"]" * 100000


@pytest.mark.parametrize("path", [BATCH, SINGLE, "/api/v1/photos"])
def test_deeply_nested_json_is_refused_like_any_unparseable_body(box17, path):
    hdr = {"X-Sig": f"0.{'0' * 64}"}
    plain = box17.post(path, data=b"[[", content_type="application/json", headers=hdr).status_code
    assert box17.post(path, data=DEEP, content_type="application/json", headers=hdr).status_code == plain < 500


def test_deeply_nested_json_with_a_valid_legacy_signature_is_400(box17):
    r = box17.post(BATCH, data=DEEP, content_type="application/json",
                   headers={"X-Sig": sign(legacy_key(), AUTH_NOW, DEEP)})
    assert r.status_code == 400
    r = box17.post(SINGLE, data=DEEP, content_type="application/json",
                   headers={"X-Sig": sign(legacy_key(), AUTH_NOW, DEEP)})
    assert r.status_code == 400


# ---------------------------------------------------------------- M3

def test_a_release_with_an_unknown_key_is_never_offered_or_installed(db, tmp_path):
    out = tmp_path / "o"
    src = tmp_path / "s"
    src.mkdir()
    (src / "fw.bin").write_bytes(IMAGE)
    (src / "fw.elf").write_bytes(b"ELF")
    sign_release.sign(src / "fw.bin", src / "fw.elf", "1.7.1", "1.7.0", 7, 30, KEYS / "ota-k1.pem", out,
                      now=NOW.timestamp())
    meta = json.loads((out / "release.json").read_text())
    meta["key"] = "k3"
    (out / "release.json").write_text(json.dumps(meta))
    with pytest.raises(ValueError):
        ota.install_release(out, by="t", now=NOW)
    assert ota.list_releases() == []


def test_a_stored_release_with_key_k3_is_not_listed(db, tmp_path):
    r = make_release(tmp_path)
    p = r["folder"] / "release.json"
    meta = json.loads(p.read_text())
    meta["key"] = "k3"
    p.write_text(json.dumps(meta))
    assert ota.list_releases() == []


# ---------------------------------------------------------------- M4

def _inputs(tmp_path):
    (tmp_path / "fw.bin").write_bytes(IMAGE)
    (tmp_path / "fw.elf").write_bytes(b"ELF")
    return tmp_path / "fw.bin", tmp_path / "fw.elf"


def test_sign_release_refuses_min_above_fw_and_seq_below_one(tmp_path):
    image, elf = _inputs(tmp_path)
    with pytest.raises(SystemExit, match="min"):
        sign_release.sign(image, elf, "1.7.1", "1.7.2", 1, 30, KEYS / "ota-k1.pem", tmp_path / "o")
    with pytest.raises(SystemExit, match="seq"):
        sign_release.sign(image, elf, "1.7.1", "1.7.0", 0, 30, KEYS / "ota-k1.pem", tmp_path / "o")
    assert not (tmp_path / "o").exists()


def test_sign_release_refuses_a_key_that_is_not_the_published_one(tmp_path):
    image, elf = _inputs(tmp_path)
    with pytest.raises(SystemExit, match="published"):
        sign_release.sign(image, elf, "1.7.1", "1.7.0", 1, 30, KEYS / "ota-k2.pem", tmp_path / "o", key_id="k1")
    with pytest.raises(SystemExit, match="published"):
        sign_release.sign(image, elf, "1.7.1", "1.7.0", 1, 30, KEYS / "ota-k1.pem", tmp_path / "o", key_id="k2")
    assert not (tmp_path / "o").exists()
    sign_release.sign(image, elf, "1.7.1", "1.7.0", 1, 30, KEYS / "ota-k2.pem", tmp_path / "o", key_id="k2")


def test_sign_release_takes_an_explicit_pub_path(tmp_path):
    image, elf = _inputs(tmp_path)
    pub = KEYS.parent / "ota-k2.pub.pem"
    sign_release.sign(image, elf, "1.7.1", "1.7.0", 1, 30, KEYS / "ota-k2.pem", tmp_path / "o", key_id="k1", pub=pub)


# ---------------------------------------------------------------- M5

def test_ota_enabled_defaults_to_off_on_both_sides(monkeypatch, capsys):
    monkeypatch.delenv("OTA_ENABLED", raising=False)
    monkeypatch.setattr("src.config.load_dotenv", lambda *a, **k: None, raising=False)
    assert ota._enabled() is False
    assert settings.policy({}, [], NOW, {"ota_enabled": 1})["ota_enabled"] == 0
    assert device_link.ota_offer(None, DEV, "1.0.0") is None
    monkeypatch.setenv("OTA_ENABLED", "1")
    assert ota._enabled() is True
    assert settings.policy({}, [], NOW, {"ota_enabled": 1})["ota_enabled"] == 1


def test_settings_cli_loads_dotenv_and_prints_the_off_default(monkeypatch, capsys):
    monkeypatch.delenv("OTA_ENABLED", raising=False)
    db = mongomock.MongoClient()["s"]
    db.devices.insert_one({"_id": "D", "protocol": "1.7"})
    settings_cli.main(["--device", "D", "show"], db=db)
    assert "global OTA_ENABLED: 0" in capsys.readouterr().out
    monkeypatch.setattr(settings_cli, "load_dotenv", lambda: monkeypatch.setenv("OTA_ENABLED", "1"))
    settings_cli.main(["--device", "D", "show"], db=db)
    assert "global OTA_ENABLED: 1" in capsys.readouterr().out


# --- sign_release --header: the field key is checked against firmware's keys_pub.h, never the repo TEST pubkeys ---

def _header_for(pem_path, name="RELEASE_PUB_K1"):
    from cryptography.hazmat.primitives import serialization as _ser
    priv = _ser.load_pem_private_key(pem_path.read_bytes(), None)
    pt = priv.public_key().public_bytes(_ser.Encoding.X962, _ser.PublicFormat.UncompressedPoint)
    body = ", ".join(f"0x{b:02x}" for b in pt)
    return f"#pragma once\n#include <cstdint>\ninline constexpr uint8_t {name}[65] = {{{body}}};\n"


def test_sign_release_header_accepts_matching_key(tmp_path, monkeypatch):
    from scripts import sign_release
    monkeypatch.setenv("SIGN_RELEASE_ALLOW_REPO_KEY", "1")
    image, elf = _inputs(tmp_path)
    hdr = tmp_path / "keys_pub.h"
    hdr.write_text(_header_for(KEYS / "ota-k2.pem"))          # a non-repo-default key for k1: header decides
    got = sign_release.sign(image, elf, "1.7.1", "1.7.0", 1, 30, KEYS / "ota-k2.pem", tmp_path / "o",
                            key_id="k1", header=hdr)
    assert len(got["sig"]) == 128


def test_sign_release_header_refuses_other_key(tmp_path, monkeypatch):
    import pytest as _pytest
    from scripts import sign_release
    monkeypatch.setenv("SIGN_RELEASE_ALLOW_REPO_KEY", "1")
    image, elf = _inputs(tmp_path)
    hdr = tmp_path / "keys_pub.h"
    hdr.write_text(_header_for(KEYS / "ota-k1.pem"))
    with _pytest.raises(SystemExit, match="RELEASE_PUB_K1"):
        sign_release.sign(image, elf, "1.7.1", "1.7.0", 1, 30, KEYS / "ota-k2.pem", tmp_path / "o",
                          key_id="k1", header=hdr)
    hdr.write_text("inline constexpr uint8_t SETTINGS_PUB[65] = {0x04};\n")
    with _pytest.raises(SystemExit, match="cannot read RELEASE_PUB_K1"):
        sign_release.sign(image, elf, "1.7.1", "1.7.0", 1, 30, KEYS / "ota-k1.pem", tmp_path / "o2",
                          key_id="k1", header=hdr)


def test_sign_release_cli_requires_header_or_pub(tmp_path):
    import pytest as _pytest
    from scripts import sign_release
    with _pytest.raises(SystemExit) as e:
        sign_release.main(["--image", "x", "--elf", "y", "--fw", "1.7.1", "--min", "1.7.0", "--seq", "1",
                           "--expires-days", "1", "--key", "k", "--out", str(tmp_path / "o")])
    assert e.value.code == 2
