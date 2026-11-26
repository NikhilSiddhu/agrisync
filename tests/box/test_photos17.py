"""Task 9: the content-addressed photo store and its route (design 7.7).

The vectors cover the wire (photo-good, photo-same-bytes, photo-same-name-different-bytes, the 400s
and the 401); these cover what a vector cannot: the files on disk, the quota, the size limit, a failed
write, the gallery order and the 1.x / 1.7 boundary."""
import base64
import hashlib
import hmac
import json
import os
from datetime import datetime, timedelta, timezone

import mongomock
import pytest

from src.box import photos
from tests.box import harness

DEV = "TEST-BOX-1"
NOW = datetime(2026, 11, 26, 12, 0, tzinfo=timezone.utc)
JPEG1 = b"\xff\xd8\xff\xe0\x00\x10JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00TEST-PHOTO-1\xff\xd9"
JPEG2 = JPEG1.replace(b"PHOTO-1", b"PHOTO-2")
SHA1 = hashlib.sha256(JPEG1).hexdigest()
SHA2 = hashlib.sha256(JPEG2).hexdigest()
META = {"aec": 300, "agc": 4, "mean": 118, "tries": 2, "psram": 1}


@pytest.fixture
def db():
    d = mongomock.MongoClient()["photos"]
    d.devices.insert_one({"_id": DEV, "protocol": "1.7", "status": "active"})
    return d


def final_path(root, sha):
    return root / "photos" / "sha256" / sha[:2] / f"{sha}.jpg"


# ---------------------------------------------------------------- the store

def test_same_name_different_bytes_both_stored(db, tmp_path):
    assert photos.store(db, tmp_path, DEV, JPEG1, "img_00062_000004.jpg", META, NOW) == ("stored", SHA1)
    assert photos.store(db, tmp_path, DEV, JPEG2, "img_00062_000004.jpg", META, NOW) == ("stored", SHA2)
    assert db.photos.count_documents({}) == 2
    assert final_path(tmp_path, SHA1).read_bytes() == JPEG1
    assert final_path(tmp_path, SHA2).read_bytes() == JPEG2


def test_same_bytes_already_here(db, tmp_path):
    photos.store(db, tmp_path, DEV, JPEG1, "img_00062_000004.jpg", META, NOW)
    assert photos.store(db, tmp_path, DEV, JPEG1, "img_00062_000005.jpg", META, NOW) == ("already_here", SHA1)
    assert db.photos.count_documents({}) == 1
    assert db.photos.find_one({})["name"] == "img_00062_000004.jpg"      # the first one stands


def test_same_bytes_from_another_box_is_still_one_photo(db, tmp_path):
    photos.store(db, tmp_path, DEV, JPEG1, "img_00062_000004.jpg", META, NOW)
    assert photos.store(db, tmp_path, "TEST-BOX-2", JPEG1, "img_00001_000001.jpg", META, NOW)[0] == "already_here"


def test_exposure_fields_saved(db, tmp_path):
    photos.store(db, tmp_path, DEV, JPEG1, "img_00062_000004.jpg", META, NOW)
    doc = db.photos.find_one({"_id": SHA1})
    assert doc == {"_id": SHA1, "sha256": SHA1, "device_id": DEV, "name": "img_00062_000004.jpg",
                   "captured_at": doc["captured_at"], "tq": None, "aec": 300, "agc": 4, "mean": 118,
                   "tries": 2, "psram": 1, "bytes": len(JPEG1), "received_at": doc["received_at"],
                   "season_id": None}
    assert doc["captured_at"].replace(tzinfo=timezone.utc) == NOW      # a photo has no clock: when it arrived
    assert doc["received_at"].replace(tzinfo=timezone.utc) == NOW


def test_a_missing_exposure_field_is_none_not_absent(db, tmp_path):
    photos.store(db, tmp_path, DEV, JPEG1, "img_00062_000004.jpg", {}, NOW)
    doc = db.photos.find_one({"_id": SHA1})
    assert all(doc[k] is None for k in ("aec", "agc", "mean", "tries", "psram"))


def test_file_lands_at_the_content_address(db, tmp_path):
    photos.store(db, tmp_path, DEV, JPEG1, "img_00062_000004.jpg", META, NOW)
    assert final_path(tmp_path, SHA1).is_file()
    leftovers = [p for p in (tmp_path / "photos").rglob("*") if p.is_file() and p != final_path(tmp_path, SHA1)]
    assert leftovers == []


def test_quota_507(db, tmp_path):
    quota = len(JPEG1) + len(JPEG2) - 1
    photos.store(db, tmp_path, DEV, JPEG1, "img_00062_000004.jpg", META, NOW, quota_bytes=quota)
    with pytest.raises(photos.Rejected) as err:
        photos.store(db, tmp_path, DEV, JPEG2, "img_00062_000005.jpg", META, NOW, quota_bytes=quota)
    assert err.value.status == 507
    assert db.photos.count_documents({}) == 1
    assert not final_path(tmp_path, SHA2).exists()


def test_a_photo_already_held_is_not_refused_by_the_quota(db, tmp_path):
    photos.store(db, tmp_path, DEV, JPEG1, "img_00062_000004.jpg", META, NOW)
    assert photos.store(db, tmp_path, DEV, JPEG1, "x.jpg", META, NOW, quota_bytes=1)[0] == "already_here"


def test_over_one_megabyte_413(db, tmp_path):
    big = JPEG1 + b"\0" * (photos.MAX_BYTES - len(JPEG1) + 1)
    with pytest.raises(photos.Rejected) as err:
        photos.store(db, tmp_path, DEV, big, "img_00062_000004.jpg", META, NOW)
    assert err.value.status == 413
    exactly = JPEG1 + b"\0" * (photos.MAX_BYTES - len(JPEG1))
    assert photos.store(db, tmp_path, DEV, exactly, "img_00062_000004.jpg", META, NOW)[0] == "stored"


def test_not_a_jpeg_400_and_quarantined(db, tmp_path):
    with pytest.raises(photos.Rejected) as err:
        photos.store(db, tmp_path, DEV, b"hello world", "img_00062_000004.jpg", META, NOW)
    assert err.value.status == 400
    q = db.quarantine.find_one({"device_id": DEV})
    assert q["reason"] == "photo:not_jpeg" and q["seq"] is None
    assert db.photos.count_documents({}) == 0
    assert not (tmp_path / "photos").exists()


def test_empty_body_is_400(db, tmp_path):
    with pytest.raises(photos.Rejected) as err:
        photos.store(db, tmp_path, DEV, b"", "img_00062_000004.jpg", META, NOW)
    assert err.value.status == 400


@pytest.mark.parametrize("fail", ["fsync", "replace"])
def test_a_write_failure_leaves_nothing_at_the_final_path(db, tmp_path, monkeypatch, fail):
    def boom(*a, **k):
        raise OSError("disk full")
    monkeypatch.setattr(photos.os, fail, boom)
    with pytest.raises(OSError):
        photos.store(db, tmp_path, DEV, JPEG1, "img_00062_000004.jpg", META, NOW)
    assert not final_path(tmp_path, SHA1).exists()
    assert [p for p in (tmp_path / "photos").rglob("*") if p.is_file()] == []      # no .part left either
    assert db.photos.count_documents({}) == 0
    monkeypatch.undo()
    assert photos.store(db, tmp_path, DEV, JPEG1, "img_00062_000004.jpg", META, NOW)[0] == "stored"


def test_file_without_a_doc_is_repaired_by_the_retry(db, tmp_path):
    """A crash between the rename and the insert: the retry must end with both."""
    path = final_path(tmp_path, SHA1)
    path.parent.mkdir(parents=True)
    path.write_bytes(JPEG1)
    assert photos.store(db, tmp_path, DEV, JPEG1, "img_00062_000004.jpg", META, NOW)[0] == "stored"
    assert db.photos.count_documents({}) == 1


def test_doc_without_a_file_is_repaired_by_the_retry(db, tmp_path):
    photos.store(db, tmp_path, DEV, JPEG1, "img_00062_000004.jpg", META, NOW)
    final_path(tmp_path, SHA1).unlink()
    assert photos.store(db, tmp_path, DEV, JPEG1, "img_00062_000004.jpg", META, NOW)[0] == "already_here"
    assert final_path(tmp_path, SHA1).read_bytes() == JPEG1


def test_parse_meta_keeps_tries_1_to_3_and_drops_nonsense():
    assert photos.parse_meta({"aec": "300", "agc": "4", "mean": "118", "tries": "3", "psram": "1"}) == \
        {"aec": 300, "agc": 4, "mean": 118, "tries": 3, "psram": 1}
    assert photos.parse_meta({"tries": "0"})["tries"] is None
    assert photos.parse_meta({"tries": "4"})["tries"] is None
    assert photos.parse_meta({"aec": "abc", "mean": "1.5"}) == {k: None for k in photos.META_FIELDS}


# ---------------------------------------------------------------- the gallery

@pytest.fixture
def web(vector_env):
    client, db = vector_env({"now": int(NOW.timestamp()), "state": {"collections": {"devices": [
        {"_id": DEV, "protocol": "1.7", "status": "active", "key_epoch": 2, "key_id": DEV},
        {"_id": "esp32-legacy-01", "protocol": "1.x"}]}}})
    return client, db


def test_gallery_orders_by_captured_at_not_mtime(web, tmp_path):
    client, db = web
    from main.app import create_app  # noqa: F401  (the app is built by the fixture)
    app = client.application
    root = tmp_path / "root"
    old, new = NOW - timedelta(days=2), NOW
    photos.store(db, root, DEV, JPEG1, "img_00001_000001.jpg", META, new, captured_at=new)
    photos.store(db, root, DEV, JPEG2, "img_00001_000002.jpg", META, old, captured_at=old)
    # mtime says the opposite: the first file is made the oldest on disk
    os.utime(final_path(root, SHA1), (1, 1))
    app.config["PHOTO_STORE_ROOT"] = str(root)
    with app.app_context():
        from src.api import photos as gallery
        listed = gallery.list_photos()
    assert [p["name"] for p in listed] == [SHA1, SHA2]
    assert [p["label"] for p in listed] == ["img_00001_000001.jpg", "img_00001_000002.jpg"]
    os.utime(final_path(root, SHA1), (9e9, 9e9))
    os.utime(final_path(root, SHA2), (1, 1))
    with app.app_context():
        assert [p["name"] for p in gallery.list_photos()] == [SHA1, SHA2]


def test_gallery_still_lists_legacy_files_by_mtime(web, tmp_path):
    client, db = web
    app = client.application
    legacy = tmp_path / "photos"
    legacy.mkdir(exist_ok=True)
    (legacy / "img_00062_000004.jpg").write_bytes(JPEG1)
    app.config["PHOTO_STORE_ROOT"] = str(tmp_path / "root")
    with app.app_context():
        from src.api import photos as gallery
        assert [p["name"] for p in gallery.list_photos()] == ["img_00062_000004.jpg"]


# ---------------------------------------------------------------- the route

def _key(device=DEV):
    rec = json.loads((harness.TEST_ONLY_DIR / "device-keys.json").read_text())[device]
    return bytes.fromhex(rec["key_hex"])


def _legacy_secret():
    return (harness.TEST_ONLY_DIR / "legacy-secret.txt").read_text().strip().encode()


def _sig(key, body, ts=None):
    ts = str(int(NOW.timestamp()) if ts is None else ts)
    return f"{ts}." + hmac.new(key, ts.encode() + b"." + body, hashlib.sha256).hexdigest()


def post(client, query, body, key, content_type="text/plain"):
    return client.post("/api/v1/photos" + query, data=body, content_type=content_type,
                       headers={"X-Sig": _sig(key, body)})


Q = "?device=TEST-BOX-1&name=img_00062_000004.jpg&enc=b64&aec=300&agc=4&mean=118&tries=3&psram=1"


def test_route_stores_and_replies(web, tmp_path):
    client, db = web
    client.application.config["PHOTO_STORE_ROOT"] = str(tmp_path / "root")
    r = post(client, Q, base64.b64encode(JPEG1), _key())
    assert (r.status_code, r.get_json()["status"]) == (201, "stored")
    doc = db.photos.find_one({"_id": SHA1})
    assert doc["device_id"] == DEV and doc["tries"] == 3 and doc["aec"] == 300 and doc["season_id"] is None
    assert final_path(tmp_path / "root", SHA1).read_bytes() == JPEG1
    r = post(client, Q.replace("00004", "00005"), base64.b64encode(JPEG1), _key())
    assert (r.status_code, r.get_json()["status"]) == (200, "already_here")


def test_route_over_one_megabyte_413_before_the_body_is_read(web, tmp_path):
    client, db = web
    client.application.config["PHOTO_STORE_ROOT"] = str(tmp_path / "root")
    body = base64.b64encode(JPEG1 + b"\0" * photos.MAX_BYTES)
    r = post(client, Q, body, _key())
    assert r.status_code == 413
    assert db.photos.count_documents({}) == 0 and db.auth_failures.count_documents({}) == 0


def test_route_over_the_limit_after_decoding_413(web, tmp_path):
    client, db = web
    client.application.config["PHOTO_STORE_ROOT"] = str(tmp_path / "root")
    body = base64.b64encode(JPEG1 + b"\0" * (photos.MAX_BYTES - len(JPEG1) + 1))
    assert len(body) <= photos.b64_len(photos.MAX_BYTES)               # passes the cheap check
    assert post(client, Q, body, _key()).status_code == 413


def test_route_quota_507(web, tmp_path):
    client, db = web
    client.application.config["PHOTO_STORE_ROOT"] = str(tmp_path / "root")
    client.application.config["PHOTO_QUOTA_GB"] = (len(JPEG1) + 1) / 1024 ** 3
    assert post(client, Q, base64.b64encode(JPEG1), _key()).status_code == 201
    assert post(client, Q, base64.b64encode(JPEG2), _key()).status_code == 507


def test_route_not_a_jpeg_quarantines(web, tmp_path):
    client, db = web
    client.application.config["PHOTO_STORE_ROOT"] = str(tmp_path / "root")
    assert post(client, Q, base64.b64encode(b"hello world"), _key()).status_code == 400
    assert db.quarantine.count_documents({"device_id": DEV}) == 1


def test_route_write_failure_is_a_500_and_leaves_no_photo(web, tmp_path, monkeypatch):
    client, db = web
    client.application.config["PHOTO_STORE_ROOT"] = str(tmp_path / "root")
    monkeypatch.setattr(photos.os, "replace", lambda *a: (_ for _ in ()).throw(OSError("disk full")))
    assert post(client, Q, base64.b64encode(JPEG1), _key()).status_code == 500
    assert db.photos.count_documents({}) == 0


# ---- 1.x and 1.7 do not mix

def test_a_17_device_on_the_legacy_secret_is_401(web, tmp_path):
    client, db = web
    client.application.config["PHOTO_STORE_ROOT"] = str(tmp_path / "root")
    r = post(client, Q, base64.b64encode(JPEG1), _legacy_secret())
    assert r.status_code == 401
    assert db.photos.count_documents({}) == 0


@pytest.mark.parametrize("where", ["query", "form"])
def test_a_17_device_named_elsewhere_cannot_use_the_legacy_secret(web, tmp_path, where):
    """No ?device= at all, the 1.7 id in device_id (query) or a form field: still its own key or 401."""
    client, db = web
    client.application.config["PHOTO_DIR"] = str(tmp_path / "legacy")
    if where == "query":
        r = post(client, "?name=img_00062_000004.jpg&device_id=TEST-BOX-1", JPEG1, _legacy_secret())
    else:
        body = b"device=TEST-BOX-1"
        r = post(client, "?name=img_00062_000004.jpg", body, _legacy_secret(),
                 content_type="application/x-www-form-urlencoded")
    assert r.status_code == 401
    assert not (tmp_path / "legacy").exists()


def test_a_17_device_named_by_device_id_with_its_own_key_is_accepted(web, tmp_path):
    client, db = web
    client.application.config["PHOTO_STORE_ROOT"] = str(tmp_path / "root")
    r = post(client, "?name=img_00062_000004.jpg&device_id=TEST-BOX-1", JPEG1, _key())
    assert r.status_code == 201 and db.photos.find_one({})["device_id"] == DEV


def test_a_17_device_cannot_hide_behind_a_second_named_device(web, tmp_path):
    client, db = web
    r = post(client, "?device=esp32-legacy-01&device_id=TEST-BOX-1&name=img_00062_000004.jpg", JPEG1, _legacy_secret())
    assert r.status_code == 401


def test_legacy_upload_without_device_works_exactly_as_before(web, tmp_path):
    client, db = web
    legacy = tmp_path / "legacy"
    client.application.config["PHOTO_DIR"] = str(legacy)
    r = post(client, "?name=img_00062_000004.jpg&enc=b64", base64.b64encode(JPEG1), _legacy_secret())
    assert (r.status_code, r.get_json()) == (201, {"status": "stored", "name": "img_00062_000004.jpg",
                                                   "bytes": len(JPEG1)})
    assert (legacy / "img_00062_000004.jpg").read_bytes() == JPEG1
    assert db.photos.count_documents({}) == 0
    r = post(client, "?name=img_00062_000004.jpg&enc=b64", base64.b64encode(JPEG1), _legacy_secret())
    assert (r.status_code, r.get_json()["status"]) == (200, "already_here")
    assert post(client, "?name=img_00062_000009.jpg", JPEG1, b"wrong").status_code == 401


def test_a_1x_device_named_by_query_still_uses_the_legacy_path(web, tmp_path):
    client, db = web
    client.application.config["PHOTO_DIR"] = str(tmp_path / "legacy")
    r = post(client, "?device=esp32-legacy-01&name=img_00062_000004.jpg", JPEG1, _legacy_secret())
    assert r.status_code == 201 and (tmp_path / "legacy" / "img_00062_000004.jpg").is_file()


# ---------------------------------------------------------------- review fixes

def _second_box(db):
    db.devices.insert_one({"_id": "TEST-BOX-2", "protocol": "1.7", "status": "active", "key_epoch": 1,
                           "key_id": "TEST-BOX-2"})


@pytest.mark.parametrize("signer", [DEV, "TEST-BOX-2"])
def test_two_different_17_ids_are_401_whichever_key_signs(web, tmp_path, signer):
    client, db = web
    _second_box(db)
    client.application.config["PHOTO_STORE_ROOT"] = str(tmp_path / "root")
    r = post(client, "?device=TEST-BOX-1&device_id=TEST-BOX-2&name=img_00062_000004.jpg", JPEG1, _key(signer))
    assert r.status_code == 401 and db.photos.count_documents({}) == 0


def test_b64_of_exactly_the_limit_is_accepted(web, tmp_path):
    client, db = web
    client.application.config["PHOTO_STORE_ROOT"] = str(tmp_path / "root")
    exact = JPEG1 + b"\0" * (photos.MAX_BYTES - len(JPEG1))
    assert len(exact) == 1_000_000
    assert post(client, Q, base64.b64encode(exact), _key()).status_code == 201


def test_oversize_with_a_bad_signature_is_413_not_401(web):
    client, db = web
    body = base64.b64encode(JPEG1 + b"\0" * photos.MAX_BYTES)
    assert post(client, Q, body, b"wrong key").status_code == 413


def test_content_length_exactly_at_the_limit_passes_the_guard(web, tmp_path):
    client, db = web
    client.application.config["PHOTO_STORE_ROOT"] = str(tmp_path / "root")
    body = b"\xff\xd8\xff" + b"\0" * (photos.b64_len(photos.MAX_BYTES) - 3)
    assert len(body) == photos.b64_len(photos.MAX_BYTES)
    assert post(client, Q, body, _key()).status_code == 400            # past the guard: not base64
    assert post(client, Q, body + b"0", _key()).status_code == 413


def test_chunked_body_without_content_length_is_413_before_auth(web):
    import io
    client, db = web
    r = client.post("/api/v1/photos" + Q, input_stream=io.BytesIO(b"x"), headers={
        "Transfer-Encoding": "chunked", "X-Sig": _sig(b"wrong key", b"x")})
    assert r.status_code == 413


def test_quota_exactly_full_is_accepted_and_one_byte_over_is_507(db, tmp_path):
    photos.store(db, tmp_path, DEV, JPEG1, "img_00062_000004.jpg", META, NOW, quota_bytes=len(JPEG1) + len(JPEG2))
    assert photos.store(db, tmp_path, DEV, JPEG2, "img_00062_000005.jpg", META, NOW,
                        quota_bytes=len(JPEG1) + len(JPEG2))[0] == "stored"
    third = JPEG1 + b"\0"
    with pytest.raises(photos.Rejected) as err:
        photos.store(db, tmp_path, DEV, third, "img_00062_000006.jpg", META, NOW,
                     quota_bytes=len(JPEG1) + len(JPEG2) + len(third) - 1)
    assert err.value.status == 507


@pytest.fixture
def viewer(web, tmp_path, monkeypatch):
    client, db = web
    from src.api import photos as gallery
    monkeypatch.setattr(gallery, "_viewer", lambda: "a@example.com")
    monkeypatch.setattr(gallery.visitors, "is_granted", lambda e: True)
    root = tmp_path / "root"
    client.application.config["PHOTO_STORE_ROOT"] = str(root)
    photos.store(db, root, DEV, JPEG1, "img_00062_000004.jpg", META, NOW)
    return client


def test_image_route_serves_a_sha(viewer):
    r = viewer.get(f"/photos/img/{SHA1}")
    assert r.status_code == 200 and r.data == JPEG1


@pytest.mark.parametrize("bad", [SHA1.upper(), SHA1[:63], SHA1 + "%0a"])
def test_image_route_refuses_malformed_shas(viewer, bad):
    assert viewer.get(f"/photos/img/{bad}").status_code in (400, 404)


def test_download_takes_a_sha_and_refuses_a_newline_sha(viewer):
    r = viewer.post("/photos/download", data={"name": SHA1})
    assert r.status_code == 200 and r.mimetype == "application/zip"
    assert viewer.post("/photos/download", data={"name": SHA1 + "\n"}).status_code == 404


def test_gallery_survives_a_doc_without_captured_at(web, tmp_path):
    client, db = web
    db.photos.insert_one({"_id": SHA1, "name": "x.jpg", "bytes": 5, "received_at": NOW})
    with client.application.app_context():
        from src.api import photos as gallery
        assert [p["name"] for p in gallery.list_photos()] == [SHA1]


def test_photos_bytes_index_is_declared():
    from src import db as db_module
    assert ("photos", ("bytes",)) in {(c, tuple(k for k, _ in keys)) for c, keys, _ in db_module.BOX_INDEXES}
