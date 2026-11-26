"""Task 16 tests: release signing and the fault-injecting mock server.

Run:  python3 -I -m pytest synthetic_wifi/tools/test_tools.py
Keys are generated on the fly in a tmp dir, or are Rootstock's TEST keys. No real key
and no real .env is ever read.
"""
import hashlib
import json
import os
import re
import sys
from pathlib import Path

import pytest
from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import (
    decode_dss_signature, encode_dss_signature)

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import sign_release  # noqa: E402

SIG_BYTES = 512


def make_key(tmp: Path, name="k1.pem"):
    key = ec.generate_private_key(ec.SECP256R1())
    path = tmp / name
    path.write_bytes(key.private_bytes(serialization.Encoding.PEM,
                                       serialization.PrivateFormat.PKCS8,
                                       serialization.NoEncryption()))
    return key, path


def fake_image(n=4096, tail=b"", version="1.7.1"):
    # sign_release refuses an image without its --version as a C string (FIRMWARE_VERSION).
    head = b"\xe9\x00" + version.encode() + b"\x00"
    return head + bytes((i * 7 + 3) & 0xFF for i in range(n - len(head) - len(tail))) + tail


def run_sign(tmp, image=None, key_path=None, extra=(), env_file=None, version="1.7.1"):
    image = image if image is not None else fake_image()
    src = tmp / "firmware.bin"
    src.write_bytes(image)
    if key_path is None:
        _, key_path = make_key(tmp)
    if env_file is None:
        env_file = tmp / "fake.env"
        env_file.write_text("DEVICE_HMAC_SECRET=fixture-secret-not-in-any-image\n")
    out = tmp / "dist"
    rc = sign_release.main([str(src), "--version", version, "--min", "1.7.0", "--seq", "7",
                            "--expires-days", "14", "--key", str(key_path), "--out", str(out),
                            "--env", str(env_file), "--now", "1795586400", *extra])
    return rc, out


def parse_der_like_arduino(trailer: bytes):
    """What UpdaterECDSAVerifier::verify does: read the SEQUENCE header, cut there."""
    assert len(trailer) == SIG_BYTES
    assert trailer[0] == 0x30
    if trailer[1] & 0x80:
        nlen = trailer[1] & 0x7F
        seq_len = int.from_bytes(trailer[2:2 + nlen], "big")
        total = 2 + nlen + seq_len
    else:
        total = 2 + trailer[1]
    assert total <= SIG_BYTES
    assert trailer[total:] == bytes(SIG_BYTES - total), "padding must be zeros"
    return trailer[:total]


def test_manifest_verifies_with_cryptography(tmp_path):
    key, kp = make_key(tmp_path)
    rc, out = run_sign(tmp_path, key_path=kp)
    assert rc == 0
    lines = (out / "manifest-1.7.1.txt").read_text().split("\n")
    assert lines[2:] in ([], [""]) and len(lines[:2]) == 2
    body, sig = lines[0], lines[1]
    # body: keys in manifest.json order
    assert [p.split("=")[0] for p in body.split(";")] == \
        ["fw", "min", "size", "sha256", "seq", "exp", "hw"]
    kv = dict(p.split("=") for p in body.split(";"))
    signed = (out / "firmware-1.7.1.signed.bin").read_bytes()
    assert kv["fw"] == "1.7.1" and kv["min"] == "1.7.0" and kv["seq"] == "7"
    assert kv["exp"] == str(1795586400 + 14 * 86400)
    assert kv["hw"] == "phytoplex-a-wroom32d"
    assert int(kv["size"]) == len(signed)           # size and sha cover the trailer too
    assert kv["sha256"] == hashlib.sha256(signed).hexdigest()
    # signature: raw r||s, 128 lower-case hex, never DER
    assert re.fullmatch(r"[0-9a-f]{128}", sig)
    r, s = int(sig[:64], 16), int(sig[64:], 16)
    key.public_key().verify(encode_dss_signature(r, s), body.encode(), ec.ECDSA(hashes.SHA256()))
    with pytest.raises(InvalidSignature):
        key.public_key().verify(encode_dss_signature(r, s), (body + "x").encode(),
                                ec.ECDSA(hashes.SHA256()))


def test_image_trailer_der_padded_512_verifies(tmp_path):
    key, kp = make_key(tmp_path)
    image = fake_image()
    rc, out = run_sign(tmp_path, image=image, key_path=kp)
    assert rc == 0
    signed = (out / "firmware-1.7.1.signed.bin").read_bytes()
    assert len(signed) == len(image) + SIG_BYTES
    assert signed[:len(image)] == image
    der = parse_der_like_arduino(signed[-SIG_BYTES:])
    key.public_key().verify(der, image, ec.ECDSA(hashes.SHA256()))


def test_trailer_survives_signature_ending_in_zero_byte(tmp_path):
    # The padding must never be confused with a DER tail: parse by header, not rstrip.
    key, kp = make_key(tmp_path)
    image = fake_image()
    rc, out = run_sign(tmp_path, image=image, key_path=kp)
    signed = (out / "firmware-1.7.1.signed.bin").read_bytes()
    der = parse_der_like_arduino(signed[-SIG_BYTES:])
    assert der[0] == 0x30 and der[1] == len(der) - 2


def test_refuses_secret_in_image(tmp_path):
    secret = "s3cr3t-hmac-VALUE-0123456789"
    env = tmp_path / "fake.env"
    env.write_text(f"DEVICE_HMAC_SECRET={secret}\nWIFI_PASSWORD=\nOTHER=1\n")
    rc, out = run_sign(tmp_path, image=fake_image(tail=secret.encode()), env_file=env)
    assert rc != 0
    assert not (out / "firmware-1.7.1.signed.bin").exists()
    assert not (out / "manifest-1.7.1.txt").exists()


def test_secret_error_names_but_never_prints_the_value(tmp_path, capsys):
    secret = "s3cr3t-hmac-VALUE-0123456789"
    env = tmp_path / "fake.env"
    env.write_text(f"DEVICE_HMAC_SECRET={secret}\n")
    run_sign(tmp_path, image=fake_image(tail=secret.encode()), env_file=env)
    err = capsys.readouterr()
    assert "DEVICE_HMAC_SECRET" in err.err + err.out
    assert secret not in err.err + err.out


def test_short_or_quoted_env_values(tmp_path):
    env = tmp_path / "fake.env"
    env.write_text('# c\nWIFI_PASSWORD="quoted-pass-1234"\nDEVICE_API_KEY=short\n')
    # quoted value is unquoted before matching
    rc, _ = run_sign(tmp_path, image=fake_image(tail=b"quoted-pass-1234"), env_file=env)
    assert rc != 0
    # a value under 8 chars is not matched (same rule as publish_firmware.py)
    rc, _ = run_sign(tmp_path, image=fake_image(tail=b"short"), env_file=env)
    assert rc == 0


def test_refuses_non_app_image_and_oversize(tmp_path):
    rc, _ = run_sign(tmp_path, image=b"\x00" + fake_image()[1:])
    assert rc != 0
    rc, _ = run_sign(tmp_path, image=fake_image(0x140000 - 100))   # + 512 trailer > slot
    assert rc != 0


def test_refuses_bad_version(tmp_path):
    rc, _ = run_sign(tmp_path, version="v1.7")
    assert rc != 0


def test_vectors_file(tmp_path):
    key, kp = make_key(tmp_path)
    vec = tmp_path / "vec.json"
    rc, out = run_sign(tmp_path, key_path=kp, extra=("--vectors", str(vec)))
    assert rc == 0
    d = json.loads(vec.read_text())
    by_id = {v["id"]: v for v in d["vectors"]}
    pub = key.public_key()
    ok = by_id["manifest-valid"]
    assert ok["expect"] is True
    r, s = int(ok["sig_hex"][:64], 16), int(ok["sig_hex"][64:], 16)
    pub.verify(encode_dss_signature(r, s), ok["body"].encode(), ec.ECDSA(hashes.SHA256()))
    # negatives are the contract's: DER, upper case, wrong length, flipped byte, tampered body
    for name in ("manifest-der-rejected", "manifest-upper-case-rejected",
                 "manifest-wrong-length-rejected", "manifest-flipped-byte",
                 "manifest-tampered-body"):
        assert by_id[name]["expect"] is False
    assert not re.fullmatch(r"[0-9a-f]{128}", by_id["manifest-der-rejected"]["sig_hex"])
    assert by_id["manifest-upper-case-rejected"]["sig_hex"] == ok["sig_hex"].upper()
    assert len(by_id["manifest-wrong-length-rejected"]["sig_hex"]) != 128
    assert by_id["manifest-tampered-body"]["body"] != ok["body"]
    assert by_id["manifest-flipped-byte"]["sig_hex"] != ok["sig_hex"]
    img = d["image"]
    signed = (out / "firmware-1.7.1.signed.bin").read_bytes()
    assert img["size"] == len(signed) and img["sha256"] == hashlib.sha256(signed).hexdigest()
    assert bytes.fromhex(img["trailer_hex"]) == signed[-SIG_BYTES:]
    pt = pub.public_bytes(serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
    assert d["pub_point_hex"] == pt.hex()


def test_default_key_path_is_only_help_text():
    assert "agrisync-keys" in sign_release.build_parser().format_help()


def test_secrets_in_matches_publish_firmware_logic(tmp_path):
    env = tmp_path / "e.env"
    env.write_text("DEVICE_HMAC_SECRET=abcdefgh12\nDEVICE_API_KEY=zzzzzzzz99\n")
    env_map = sign_release.read_env_file(env)
    assert sign_release.secrets_in(b"..abcdefgh12..", env_map) == ["DEVICE_HMAC_SECRET"]
    assert sign_release.secrets_in(b"clean", env_map) == []


# =====================================================================================
# mock_server.py
# =====================================================================================
import base64  # noqa: E402
import http.client  # noqa: E402
import subprocess  # noqa: E402
import time  # noqa: E402

import mock_server  # noqa: E402
from mock_server import hmac_sig  # noqa: E402

PROTO = Path(os.environ.get("ROOTSTOCK_PROTOCOL_DIR",
                            HERE.parents[3] / "rootstock-2" / "protocol" / "1.7"))
NOT_REPLAYED = ("Rootstock vectors NOT REPLAYED: ROOTSTOCK_PROTOCOL_DIR is unset and the default "
                "../rootstock-2/protocol/1.7 is missing; set it to replay the protocol vectors")
NOW = 1795586400
DEV = "TEST-BOX-1"
KEY = bytes.fromhex("aa" * 32)
BATCH = "/api/v1/sensors/readings/batch"
JPEG = b"\xff\xd8\xff\xe0TEST-PHOTO\xff\xd9"


def reading(seq, tq="synced", **kw):
    r = {"device_id": DEV, "seq": seq, "tq": tq, "ts_src": "cntp", "boot": 7,
         "sampled_at": NOW - 60, "firmware": "1.7.0", "set_seq": 0, "sht_rh_pct": 61.2}
    r.update(kw)
    return r


def body_of(seqs, **kw):
    return json.dumps([reading(s, **kw) for s in seqs], separators=(",", ":"))


class Client:
    def __init__(self, srv):
        self.srv = srv

    def raw(self, method, path, body=b"", headers=None, timeout=10):
        c = http.client.HTTPConnection("127.0.0.1", self.srv.port, timeout=timeout)
        try:
            c.request(method, path, body=body, headers=headers or {})
            r = c.getresponse()
            data = r.read()
            return r.status, r, data
        finally:
            c.close()

    def post(self, path, body, ts=NOW, key=KEY, sig=None):
        b = body.encode() if isinstance(body, str) else body
        h = {"X-Sig": sig if sig is not None else hmac_sig(key, ts, b), "Content-Type": "application/json"}
        return self.raw("POST", path, b, h)

    def batch(self, seqs=None, body=None, **kw):
        status, r, data = self.post(BATCH, body if body is not None else body_of(seqs), **kw)
        try:
            return status, json.loads(data), r
        except ValueError:
            return status, data, r

    def get(self, path, ts=NOW, key=KEY, sig=None):
        h = {"X-Sig": sig if sig is not None else hmac_sig(key, ts, path.encode())}
        return self.raw("GET", path, b"", h)

    def fault(self, mode):
        status, _, data = self.raw("GET", f"/_fault?mode={mode}")
        assert status == 200, data
        return json.loads(data)

    def state(self):
        return json.loads(self.raw("GET", "/_state")[2])


@pytest.fixture
def mock(tmp_path):
    with mock_server.MockServer({DEV: KEY, "TEST-BOX-2": bytes.fromhex("bb" * 32)}, now=NOW,
                                slow_seconds=0.3) as srv:
        yield srv


@pytest.fixture
def c(mock):
    return Client(mock)


def lost_body(readings, lost, device=DEV):
    return json.dumps({"device_id": device, "readings": readings, "lost": lost}, separators=(",", ":"))


# ---------------------------------------------------------------- ack and missing
def test_mock_ack_through_contiguous(c):
    st, j, _ = c.batch(range(1, 13))
    assert st == 200 and j["ack_through"] == 12 and j["missing"] == [] and j["resend_from"] is None
    # a later batch with a hole stops ack_through below the hole
    c.raw("GET", "/_reset")
    st, j, _ = c.batch(range(1, 6))
    st, j, _ = c.batch(range(9, 13))
    assert j["ack_through"] == 5
    # the late batch closes the gap: ack_through jumps to the top
    st, j, _ = c.batch([6, 7, 8])
    assert j["ack_through"] == 12 and j["missing"] == []
    # a pure duplicate is still acknowledged
    st, j, _ = c.batch(range(1, 5))
    assert j["duplicate"] == 4 and j["stored"] == 0 and j["ack_through"] == 12


def test_mock_ack_does_not_start_above_one(c):
    st, j, _ = c.batch([2, 3])
    assert j["ack_through"] == 0 and j["missing"] == [[1, 1]]


def test_mock_missing_ranges(c):
    c.batch(range(1, 6))
    st, j, _ = c.batch([9, 10, 14])
    assert j["ack_through"] == 5 and j["missing"] == [[6, 8], [11, 13]]
    # only the 8 lowest gaps are listed
    c.raw("GET", "/_reset")
    st, j, _ = c.batch(range(1, 22, 2))
    assert j["ack_through"] == 1
    assert j["missing"] == [[n, n] for n in range(2, 17, 2)] and len(j["missing"]) == 8


def test_quarantined_seq_counts_as_received(c):
    c.batch([1, 2, 3])
    body = json.dumps([reading(4), reading(5, sht_rh_pct=340.0), reading(6)])
    st, j, _ = c.batch(body=body)
    assert j["quarantined"] == 1 and j["stored"] == 2 and j["ack_through"] == 6


def test_seq_conflict_is_quarantined(c):
    c.batch([1])
    st, j, _ = c.batch(body=json.dumps([reading(1, sht_rh_pct=10.0)]))
    assert (j["stored"], j["duplicate"], j["quarantined"]) == (0, 0, 1)


# ---------------------------------------------------------------- lost
def test_lost_advances_ack(c):
    c.batch(range(1, 6))
    st, j, _ = c.batch(body=lost_body([reading(s) for s in range(9, 13)], [[6, 8]]))
    assert st == 200 and j["ack_through"] == 12 and j["missing"] == [] and j["stored"] == 4
    assert c.state()["devices"][DEV]["lost_count"] == 3


def test_lost_then_late_reading_is_stored(c):
    c.batch(range(1, 6)); c.batch(range(9, 13))
    c.batch(body=lost_body([], [[6, 8]]))
    st, j, _ = c.batch([7])
    assert j["stored"] == 1 and j["ack_through"] == 12
    assert c.state()["devices"][DEV]["lost_count"] == 2


def test_lost_above_high_water_is_400_and_stores_nothing(c):
    c.batch(range(1, 6))
    st, j, _ = c.batch(body=lost_body([reading(6), reading(7)], [[8, 9]]))
    assert st == 400 and j["error"] == "lost_above_high_water"
    assert c.state()["devices"][DEV]["stored"] == 5


def test_lost_trimmed_to_above_ack(c):
    c.batch(range(1, 10)); c.batch([12, 13])
    st, j, _ = c.batch(body=lost_body([reading(16)], [[7, 11]]))
    assert j["ack_through"] == 13 and j["missing"] == [[14, 15]]
    assert c.state()["devices"][DEV]["lost"] == [[10, 11]]


@pytest.mark.parametrize("lost", [[], [[0, 3]], [[3, 2]], [[1, "a"]], [[1]], [[1, 1]] * 9, "x"])
def test_lost_malformed_is_400(c, lost):
    c.batch(range(1, 4))
    st, j, _ = c.batch(body=lost_body([], lost))
    assert st == 400


def test_object_without_lost_and_device_mismatch_are_400(c):
    st, _, _ = c.batch(body=json.dumps({"device_id": DEV, "readings": [reading(1)]}))
    assert st == 400
    st, _, _ = c.batch(body=json.dumps({"device_id": DEV, "readings": [reading(1, device_id="TEST-BOX-2")],
                                        "lost": [[1, 1]]}))
    assert st == 400


# ---------------------------------------------------------------- auth, window
def test_post_window_boundaries_when_newest_is_synced(c):
    assert c.batch([1], ts=NOW + 900)[0] == 200
    assert c.batch([2], ts=NOW - 900)[0] == 200
    st, j, r = c.batch([3], ts=NOW + 901)
    assert st == 401 and j == {"error": "clock_skew"}
    assert r.getheader("Date")
    assert c.batch([3], ts=NOW - 901)[1] == {"error": "clock_skew"}


def test_post_window_not_applied_when_newest_is_unsynced(c):
    assert c.batch(body=body_of([1], tq="none"), ts=0)[0] == 200
    assert c.batch(body=body_of([2], tq="holdover"), ts=NOW - 86400)[0] == 200
    # synced with ts=0 is not exempt
    assert c.batch(body=body_of([3], tq="synced"), ts=0)[1] == {"error": "clock_skew"}


def test_newest_means_highest_seq_wherever_it_sits(c):
    synced_newest = json.dumps([reading(9, tq="synced"), reading(8, tq="none")])
    assert c.batch(body=synced_newest, ts=0)[1] == {"error": "clock_skew"}
    unsynced_newest = json.dumps([reading(8, tq="synced"), reading(9, tq="none")])
    assert c.batch(body=unsynced_newest, ts=0)[0] == 200


def test_clock_skew_then_ts0_accepted(c):
    assert c.batch(body=body_of([1]), ts=NOW - 7200)[1] == {"error": "clock_skew"}
    assert c.batch(body=body_of([1], tq="none"), ts=0)[0] == 200


@pytest.mark.parametrize("how", ["wrong_key", "tampered_body", "tampered_ts", "unknown_device",
                                 "malformed", "missing", "non_hex"])
def test_post_unauthorized(c, how):
    body = body_of([1])
    good = hmac_sig(KEY, NOW, body.encode())
    if how == "wrong_key":
        r = c.post(BATCH, body, key=b"\x01" * 32)
    elif how == "tampered_body":
        r = c.post(BATCH, body.replace("61.2", "61.3"), sig=good)
    elif how == "tampered_ts":
        r = c.post(BATCH, body, sig=f"{NOW + 1}." + good.split(".")[1])
    elif how == "unknown_device":
        r = c.post(BATCH, body.replace(DEV, "TEST-BOX-9"))
    elif how == "malformed":
        r = c.post(BATCH, body, sig="garbage")
    elif how == "missing":
        r = c.raw("POST", BATCH, body.encode(), {})
    else:
        r = c.post(BATCH, body, sig=f"{NOW}." + "z" * 64)
    status, resp, data = r
    assert status == 401 and json.loads(data) == {"error": "unauthorized"}
    assert resp.getheader("Date")
    assert c.state()["devices"] == {}


def test_empty_array_and_non_json_are_401(c):
    assert c.post(BATCH, "[]")[0] == 401
    assert c.post(BATCH, "not json")[0] == 401


def test_oversized_batch_is_413_and_32_is_fine(c):
    assert c.batch(range(1, 34))[0] == 413
    assert c.batch(range(1, 33))[0] == 200


def test_every_reply_has_a_date_header(c):
    for st, r, _ in (c.raw("GET", "/nope"), c.raw("GET", "/_state"), c.raw("GET", "/_fault?mode=ok"),
                     c.post(BATCH, body_of([1])), c.post(BATCH, "[]")):
        assert r.getheader("Date"), st
    from email.utils import parsedate_to_datetime
    assert int(parsedate_to_datetime(c.raw("GET", "/_state")[1].getheader("Date")).timestamp()) == NOW


# ---------------------------------------------------------------- GET chunk
def _vector(name):
    p = PROTO / "vectors" / name
    if not p.exists():
        pytest.skip(NOT_REPLAYED)
    return json.loads(p.read_text())


def _vector_device_key(device="TEST-BOX-1"):
    return bytes.fromhex(json.loads((PROTO / "keys" / "TEST-ONLY" / "device-keys.json").read_text())[device]["key_hex"])


def _release_from_vector(v):
    rel = v["state"]["releases"][0]
    return mock_server.Release(rel["manifest_body"], rel["manifest_sig"], base64.b64decode(rel["image_b64"]))


def test_chunk_get_signature_vector_ota_chunk_served(tmp_path):
    v = _vector("ota-chunk-served.json")
    key = _vector_device_key()
    req = v["request"]
    path = req["path"]
    if "device=" not in path:                          # the vector will gain &device=TEST-BOX-1
        path += f"&device={v['device']}"
        xsig = hmac_sig(key, v["now"], path.encode())
    else:
        xsig = req["headers"]["X-Sig"]
        assert xsig == hmac_sig(key, v["now"], path.encode()), "vector signature is stale"
    with mock_server.MockServer({v["device"]: key}, now=v["now"], release=_release_from_vector(v)) as srv:
        cl = Client(srv)
        st, r, data = cl.get(path, sig=xsig)
        assert st == 200 and data.decode() == v["expect"]["text"] and r.getheader("Date")
        # the signature covers the path: the same header on a different path is refused
        assert cl.get(path.replace("off=5", "off=6"), sig=xsig)[0] == 401
        # the pre-&device= path (no device) cannot select a key
        old = req["path"].split("&device=")[0]
        assert cl.get(old, sig=hmac_sig(key, v["now"], old.encode()))[0] == 401


def test_chunk_get_device_is_the_last_query_parameter():
    v = _vector("ota-chunk-served.json")
    key = _vector_device_key()
    other = bytes.fromhex("cc" * 32)
    with mock_server.MockServer({"TEST-BOX-1": key, "TEST-BOX-2": other}, now=NOW,
                                release=_release_from_vector(v)) as srv:
        cl = Client(srv)
        base = "/api/v1/firmware/chunk?v=1.7.1&off=0&len=4"
        # device=2 early, device=1 last: key 1 selected, so a key-1 signature passes
        p = base.replace("v=", "device=TEST-BOX-2&v=") + "&device=TEST-BOX-1"
        assert cl.get(p, key=key)[0] == 200
        assert cl.get(p, key=other)[0] == 401
        # device not last: refused even with a good signature
        p2 = base.replace("v=", "device=TEST-BOX-1&v=")
        assert cl.get(p2, key=key)[0] == 401


def test_chunk_get_always_windowed_including_ts0(mock):
    mock.state.release = mock_server.Release("fw=1.7.1;min=1.7.0;size=600;sha256=" + "0" * 64 +
                                             ";seq=7;exp=9;hw=x", "0" * 128, b"A" * 600)
    c = Client(mock)
    p = f"/api/v1/firmware/chunk?v=1.7.1&off=0&len=8&device={DEV}"
    assert c.get(p)[0] == 200
    assert c.get(p, ts=NOW + 900)[0] == 200
    st, r, data = c.get(p, ts=0)
    assert st == 401 and json.loads(data) == {"error": "clock_skew"} and r.getheader("Date")
    assert c.get(p, ts=NOW - 901)[0] == 401


def test_chunk_range_and_version(mock):
    mock.state.release = mock_server.Release("fw=1.7.1;min=1.7.0;size=600;sha256=" + "0" * 64 +
                                             ";seq=7;exp=9;hw=x", "0" * 128, bytes(range(256)) * 3)
    c = Client(mock)
    img = bytes(range(256)) * 3
    g = lambda q: c.get(f"/api/v1/firmware/chunk?{q}&device={DEV}")
    assert base64.b64decode(g("v=1.7.1&off=10&len=5")[2]) == img[10:15]
    assert base64.b64decode(g("v=1.7.1&off=760&len=100")[2]) == img[760:]        # short last chunk
    assert g("v=1.7.1&off=768&len=4")[0] == 400
    assert g("v=1.7.1&off=x&len=4")[0] == 400
    assert g("v=9.9.9&off=0&len=4")[0] == 404


# ---------------------------------------------------------------- settings and OTA offers
def _test_keys():
    d = PROTO / "keys" / "TEST-ONLY"
    if not d.exists():
        pytest.skip(NOT_REPLAYED)
    load = lambda n: serialization.load_pem_private_key((d / n).read_bytes(), None)
    return load("settings-key.pem"), load("ota-k1.pem")


def _verify(pub_key, body, sig_hex):
    r, s = int(sig_hex[:64], 16), int(sig_hex[64:], 16)
    try:
        pub_key.public_key().verify(encode_dss_signature(r, s), body.encode(), ec.ECDSA(hashes.SHA256()))
        return True
    except InvalidSignature:
        return False


@pytest.fixture
def full(tmp_path):
    """A mock with settings, a signed release built by sign_release.py, and the TEST keys."""
    settings_key, ota_key = _test_keys()
    kp = tmp_path / "rel.pem"
    kp.write_bytes(ota_key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                         serialization.NoEncryption()))
    image = fake_image(3000)
    rc, out = run_sign(tmp_path, image=image, key_path=kp)
    assert rc == 0
    rel = mock_server.Release.from_files(out / "manifest-1.7.1.txt", out / "firmware-1.7.1.signed.bin")
    with mock_server.MockServer({DEV: KEY}, now=NOW, settings_key=settings_key, release_key=ota_key,
                                release=rel, slow_seconds=0.3) as srv:
        srv.settings_key_obj, srv.ota_key_obj, srv.signed = settings_key, ota_key, \
            (out / "firmware-1.7.1.signed.bin").read_bytes()
        yield srv


def test_settings_offered_signed_then_absent_when_applied(full):
    c = Client(full)
    st, j, _ = c.batch([1])
    s = j["settings"]
    assert s["seq"] == 1
    assert s["body"] == "seq=1;i=300;u=900;b=12;ct=630,735,840;ce=0;cg=4;hr=95;hm=30;s1=12000;s2=11800;s3=11500;ota_enabled=1"
    assert re.fullmatch(r"[0-9a-f]{128}", s["sig"]) and _verify(full.settings_key_obj, s["body"], s["sig"])
    j2 = c.batch(body=body_of([2], set_seq=1))[1]
    assert "settings" not in j2
    # the operator changes a value: the seq rises and the box is offered it again
    assert c.raw("GET", "/_settings?i=60")[0] == 200
    j3 = c.batch(body=body_of([3], set_seq=1))[1]
    assert j3["settings"]["seq"] == 2 and "i=60" in j3["settings"]["body"]


def test_settings_body_matches_the_rootstock_defaults():
    p = PROTO / "settings.json"
    if not p.exists():
        pytest.skip(NOT_REPLAYED)
    reg = json.loads(p.read_text())
    assert [k for k, _ in mock_server.SETTINGS_DEFAULTS] == [k for k in reg["order"] if k != "seq"]
    for k, v in mock_server.SETTINGS_DEFAULTS:
        assert str(reg["keys"][k]["default"]) == v


def test_ota_offer_when_running_older(full):
    c = Client(full)
    st, j, _ = c.batch([1])
    o = j["ota"]
    assert o["key"] == "k1" and _verify(full.ota_key_obj, o["body"], o["sig"])
    kv = dict(p.split("=") for p in o["body"].split(";"))
    assert int(kv["size"]) == len(full.signed)
    # already on that version: no offer
    assert "ota" not in c.batch(body=body_of([2], firmware="1.7.1"))[1]


# ---------------------------------------------------------------- fault modes
def test_fault_unknown_mode_is_400(c):
    assert c.raw("GET", "/_fault?mode=banana")[0] == 400
    assert c.raw("GET", "/_fault?mode=resend_from=0")[0] == 400
    assert c.raw("GET", "/_fault")[0] == 400


def test_fault_ok_resets(c):
    c.fault("500"); c.fault("ok")
    assert c.batch([1])[0] == 200 and c.state()["fault"] == "ok"


def test_fault_500(c):
    c.fault("500")
    st, j, r = c.batch([1])
    assert st == 500 and r.getheader("Date")
    assert c.state()["devices"] == {}                  # nothing was stored
    assert c.get(f"/api/v1/firmware/chunk?v=1&off=0&len=1&device={DEV}")[0] == 500


def test_fault_slow30_delays_then_answers(c):
    c.fault("slow30")                                  # the fixture shortens 30 s to 0.3 s
    t = time.time()
    st, j, _ = c.batch([1])
    assert st == 200 and time.time() - t >= 0.3
    assert c.raw("GET", "/_state")[0] == 200           # control routes are not slowed


def test_fault_trunc_cuts_the_reply(c):
    c.fault("trunc")
    with pytest.raises(http.client.IncompleteRead):
        c.post(BATCH, body_of([1]))
    assert c.state()["devices"][DEV]["stored"] == 1    # it was processed


def test_fault_drop_ack_stores_but_never_answers(c):
    c.fault("drop_ack")
    with pytest.raises((http.client.RemoteDisconnected, ConnectionError)):
        c.post(BATCH, body_of([1, 2]))
    assert c.state()["devices"][DEV]["ack_through"] == 2
    c.fault("ok")
    st, j, _ = c.batch([1, 2, 3])
    assert j["duplicate"] == 2 and j["ack_through"] == 3


def test_fault_resend_from_n(c):
    c.batch(range(1, 21)); c.batch(range(21, 41))
    c.fault("resend_from=41")
    st, j, _ = c.batch([45])
    assert j["ack_through"] == 40 and j["resend_from"] == 41
    st, j, _ = c.batch(range(41, 46))                  # the gap closes: it is cleared
    assert j["ack_through"] == 45 and j["resend_from"] is None
    assert c.state()["fault"] == "resend_from=41"


def test_fault_clock_skew(c):
    c.fault("clock_skew")
    st, j, r = c.batch([1])
    assert st == 401 and j == {"error": "clock_skew"} and r.getheader("Date")
    # the box's recovery: no clock, ts=0, tq=none is accepted
    assert c.batch(body=body_of([1], tq="none"), ts=0)[0] == 200


def test_fault_photo_quota(c):
    body = base64.b64encode(JPEG)
    c.fault("photo_quota")
    st, r, data = c.post(f"/api/v1/photos?device={DEV}&name=a.jpg&enc=b64", body)
    assert st == 507 and r.getheader("Date")


def test_fault_badsig_settings(full):
    c = Client(full)
    c.fault("badsig_settings")
    s = c.batch([1])[1]["settings"]
    assert not _verify(full.settings_key_obj, s["body"], s["sig"])
    assert re.fullmatch(r"[0-9a-f]{128}", s["sig"])    # well formed, just wrong
    c.fault("ok")
    s = c.batch([2])[1]["settings"]
    assert _verify(full.settings_key_obj, s["body"], s["sig"])


def test_fault_stale_manifest_is_expired_and_validly_signed(full):
    c = Client(full)
    c.fault("stale_manifest")
    o = c.batch([1])[1]["ota"]
    assert _verify(full.ota_key_obj, o["body"], o["sig"])
    assert int(dict(p.split("=") for p in o["body"].split(";"))["exp"]) < NOW


def test_fault_manifest_extras(full):
    c = Client(full)
    c.fault("wrong_hw")
    o = c.batch([1])[1]["ota"]
    assert dict(p.split("=") for p in o["body"].split(";"))["hw"] != "phytoplex-a-wroom32d"
    assert _verify(full.ota_key_obj, o["body"], o["sig"])
    c.fault("replay_manifest")
    o = c.batch([2])[1]["ota"]
    assert dict(p.split("=") for p in o["body"].split(";"))["seq"] == "1"
    c.fault("badsig_manifest")
    o = c.batch([3])[1]["ota"]
    assert not _verify(full.ota_key_obj, o["body"], o["sig"])


def test_fault_bad_image_corrupts_chunks_so_the_sha_fails(full):
    c = Client(full)
    o = c.batch([1])[1]["ota"]
    want = dict(p.split("=") for p in o["body"].split(";"))["sha256"]

    def download():
        out, off = b"", 0
        while off < len(full.signed):
            st, _, data = c.get(f"/api/v1/firmware/chunk?v=1.7.1&off={off}&len=1024&device={DEV}")
            assert st == 200
            out += base64.b64decode(data)
            off += 1024
        return out

    good = download()
    assert hashlib.sha256(good).hexdigest() == want and good == full.signed
    c.fault("bad_image")
    assert hashlib.sha256(download()).hexdigest() != want


# ---------------------------------------------------------------- photos
def photo(c, body, name="img_1.jpg", device=DEV, **kw):
    q = f"/api/v1/photos?device={device}&name={name}&enc=b64&aec=300&agc=4&mean=118&tries=1&psram=1"
    return c.post(q, body, **kw)


def test_photo_stored_then_already_here(c):
    b = base64.b64encode(JPEG)
    st, r, data = photo(c, b)
    assert st == 201 and json.loads(data)["status"] == "stored" and r.getheader("Date")
    st, _, data = photo(c, b)
    assert st == 200 and json.loads(data)["status"] == "already_here"
    assert photo(c, b, name="other.jpg")[0] == 200                    # dedupe is by bytes
    assert photo(c, base64.b64encode(JPEG + b"x"), name="img_1.jpg")[0] == 201   # same name, new bytes
    assert c.state()["photos"] == 2


def test_photo_bad_requests(c):
    assert photo(c, b"!!notbase64!!")[0] == 400
    assert photo(c, base64.b64encode(b"hello world"))[0] == 400       # not a JPEG
    b = base64.b64encode(JPEG)
    assert photo(c, b, sig="1.00")[0] == 401
    assert photo(c, b, key=b"\x02" * 32)[0] == 401
    assert photo(c, b, device="TEST-BOX-9")[0] == 401
    assert c.state()["photos"] == 0


def test_photo_signature_is_over_the_raw_body_and_has_no_window(c):
    b = base64.b64encode(JPEG)
    assert photo(c, b, ts=0)[0] == 201                                 # no readings, no window
    assert photo(c, b, ts=NOW - 10**6, name="b.jpg")[0] == 200


def test_photo_413_over_one_megabyte(c):
    big = b"\xff\xd8" + b"\x00" * (1024 * 1024 - 1)                    # 1 MB + 1 decoded
    assert photo(c, base64.b64encode(big))[0] == 413
    ok = b"\xff\xd8" + b"\x00" * (1024 * 1024 - 2)                     # exactly 1 MB
    assert photo(c, base64.b64encode(ok))[0] == 201


def test_photo_quota_only_blocks_new_photos(c):
    b = base64.b64encode(JPEG)
    photo(c, b)
    c.fault("photo_quota")
    assert photo(c, b)[0] == 200
    assert photo(c, base64.b64encode(JPEG + b"y"))[0] == 507


# ---------------------------------------------------------------- control + CLI
def test_time_control_moves_the_window_and_date(c):
    assert c.raw("GET", f"/_time?now={NOW + 86400}")[0] == 200
    assert c.batch([1])[1] == {"error": "clock_skew"}
    assert c.batch([1], ts=NOW + 86400)[0] == 200
    assert c.raw("GET", "/_time?now=real")[0] == 200
    assert c.raw("GET", "/_time?now=abc")[0] == 400


def test_cli_starts_serves_and_stops(tmp_path):
    dk = tmp_path / "dk.json"
    dk.write_text(json.dumps({DEV: {"epoch": 1, "key_hex": KEY.hex()}}))
    p = subprocess.Popen([sys.executable, "-I", str(HERE / "mock_server.py"), "--port", "0",
                          "--device-keys", str(dk), "--now", str(NOW)], stdout=subprocess.PIPE, text=True)
    try:
        m = re.search(r"http://127.0.0.1:(\d+)", p.stdout.readline())
        assert m
        cl = Client(type("S", (), {"port": int(m.group(1))}))
        assert cl.batch([1])[0] == 200
        assert cl.state()["now"] == NOW
    finally:
        p.terminate()
        p.wait(5)


def test_cli_help_lists_the_fault_modes():
    out = subprocess.run([sys.executable, "-I", str(HERE / "mock_server.py"), "--help"],
                         capture_output=True, text=True).stdout
    for mode in ("slow30", "trunc", "badsig_settings", "stale_manifest", "bad_image", "drop_ack",
                 "resend_from=N", "clock_skew", "photo_quota"):
        assert mode in out
    assert "8717" in out


# =====================================================================================
# Review fixes (T16 review)
# =====================================================================================
import socket  # noqa: E402


def _fast(fn, limit=1.0):
    t = time.time()
    out = fn()
    assert time.time() - t < limit, "server spun on a huge seq span"
    return out


def test_huge_seq_does_not_spin(c):
    c.batch([1, 2, 3])
    st, j, _ = _fast(lambda: c.batch([10**12]))
    assert st == 200 and j["ack_through"] == 3 and j["missing"] == [[4, 10**12 - 1]]
    assert _fast(c.state)["devices"][DEV]["high_water"] == 10**12   # and it still answers


def test_seq_near_uint32_saturation(c):
    c.batch([1, 2, 3])
    top = 2**32 - 1
    st, j, _ = _fast(lambda: c.batch([top - 1, top]))
    assert j["ack_through"] == 3 and j["missing"] == [[4, top - 2]]
    st, j, _ = _fast(lambda: c.batch([top + 1]))
    assert j["missing"] == [[4, top - 2]]


def test_lost_range_of_a_billion(c):
    c.batch([1, 2, 3])
    n = 10**9
    st, j, _ = _fast(lambda: c.batch(body=lost_body([reading(n + 5)], [[4, n + 4]])))
    assert st == 200 and j["ack_through"] == n + 5 and j["missing"] == []
    d = _fast(c.state)["devices"][DEV]
    assert d["lost_count"] == n + 1 and d["lost"] == [[4, n + 4]]


def test_many_gaps_report_only_the_eight_lowest_fast(c):
    c.batch([1])
    seqs = [1 + 2 * i for i in range(1, 30)]            # 29 gaps over a short batch
    j = _fast(lambda: c.batch(seqs[:16])[1])
    assert len(j["missing"]) == 8 and j["missing"][0] == [2, 2]


# ---- sign_release fail-closed env
def _args(tmp, key_path, *extra):
    src = tmp / "firmware.bin"
    src.write_bytes(fake_image())
    return [str(src), "--version", "1.7.1", "--min", "1.7.0", "--seq", "7", "--key", str(key_path),
            "--out", str(tmp / "dist"), "--now", "1795586400", *extra]


def test_missing_default_env_fails_closed(tmp_path, monkeypatch, capsys):
    _, kp = make_key(tmp_path)
    monkeypatch.setattr(sign_release, "REPO_ENV", tmp_path / "nope.env")
    assert sign_release.main(_args(tmp_path, kp)) != 0
    assert "env" in capsys.readouterr().err.lower()
    assert not (tmp_path / "dist" / "firmware-1.7.1.signed.bin").exists()


def test_explicit_missing_env_fails_closed(tmp_path):
    _, kp = make_key(tmp_path)
    assert sign_release.main(_args(tmp_path, kp, "--env", str(tmp_path / "nope.env"))) != 0
    assert not (tmp_path / "dist").exists()


def test_no_env_check_flag_warns_loudly(tmp_path, monkeypatch, capsys):
    _, kp = make_key(tmp_path)
    monkeypatch.setattr(sign_release, "REPO_ENV", tmp_path / "nope.env")
    assert sign_release.main(_args(tmp_path, kp, "--no-env-check")) == 0
    assert "WARNING" in capsys.readouterr().err
    assert (tmp_path / "dist" / "firmware-1.7.1.signed.bin").exists()


def test_env_with_no_secrets_fails_closed(tmp_path):
    # an env file that defines none of the secret names would check nothing: refuse
    _, kp = make_key(tmp_path)
    env = tmp_path / "empty.env"
    env.write_text("OTHER=1\n")
    assert sign_release.main(_args(tmp_path, kp, "--env", str(env))) != 0


# ---- env parsing and encodings
def test_inline_comment_stripped_like_dotenv(tmp_path):
    env = tmp_path / "e.env"
    env.write_text('A=plain-value-123 # note\nB="quoted # keep"\nC=has#hash-notcomment\nD=\'s q\' # c\n')
    m = sign_release.read_env_file(env)
    assert m["A"] == "plain-value-123" and m["B"] == "quoted # keep"
    assert m["C"] == "has#hash-notcomment" and m["D"] == "s q"


def test_secret_with_inline_comment_is_caught(tmp_path):
    env = tmp_path / "fake.env"
    env.write_text("DEVICE_HMAC_SECRET=abcd1234efgh  # the secret\n")
    rc, _ = run_sign(tmp_path, image=fake_image(tail=b"abcd1234efgh"), env_file=env)
    assert rc != 0


@pytest.mark.parametrize("how", ["text", "text_hex_lower", "text_hex_upper", "raw", "hex_upper",
                                 "hex_lower", "b64", "b64url"])
def test_secret_found_in_every_encoding(tmp_path, how):
    secret = "A1b2C3d4E5f60718293a4b5c6d7e8f90"                  # hex-looking
    raw = bytes.fromhex(secret)
    tail = {"text": secret.encode(), "text_hex_lower": secret.encode().hex().encode(),
            "text_hex_upper": secret.encode().hex().upper().encode(), "raw": raw,
            "hex_upper": secret.upper().encode(), "hex_lower": secret.lower().encode(),
            "b64": base64.b64encode(raw), "b64url": base64.urlsafe_b64encode(raw)}[how]
    env = tmp_path / "fake.env"
    env.write_text(f"DEVICE_HMAC_SECRET={secret}\n")
    rc, _ = run_sign(tmp_path, image=fake_image(tail=tail), env_file=env)
    assert rc != 0, how


def test_non_hex_secret_base64_text_is_not_required_but_text_is(tmp_path):
    env = tmp_path / "fake.env"
    env.write_text("WIFI_PASSWORD=hunter2-hunter2\n")
    assert run_sign(tmp_path, image=fake_image(tail=b"hunter2-hunter2"), env_file=env)[0] != 0


def test_length_boundary_seven_passes_eight_refused(tmp_path):
    env = tmp_path / "fake.env"
    env.write_text("DEVICE_API_KEY=abcdefgh\nWIFI_PASSWORD=abcdefg\n")
    m = sign_release.read_env_file(env)
    assert sign_release.secrets_in(b"..abcdefgh..", m) == ["DEVICE_API_KEY"]
    assert sign_release.secrets_in(b"..abcdefg.", {"WIFI_PASSWORD": "abcdefg"}) == []
    assert sign_release.secrets_in(b"..abcdefgh9..", {"DEVICE_API_KEY": "abcdefgh9"}) == ["DEVICE_API_KEY"]


# ---- Content-Length and body timeout
def _raw_socket(srv, payload, wait=1.0):
    s = socket.create_connection(("127.0.0.1", srv.port), timeout=3)
    s.sendall(payload)
    s.settimeout(wait)
    out = b""
    try:
        while True:
            d = s.recv(4096)
            if not d:
                break
            out += d
    except (socket.timeout, ConnectionError):
        pass
    s.close()
    return out


@pytest.mark.parametrize("cl,status", [("-5", b" 400 "), ("abc", b" 400 "), ("1.5", b" 400 "),
                                       (str(10**12), b" 413 "), (str(5 * 1024 * 1024), b" 413 ")])
def test_bad_content_length_is_clean(mock, capfd, cl, status):
    for path in (BATCH, "/api/v1/photos?device=" + DEV):
        out = _raw_socket(mock, f"POST {path} HTTP/1.0\r\nContent-Length: {cl}\r\n\r\n".encode())
        assert status in out.split(b"\r\n")[0] + b" ", out[:80]
        assert b"Date:" in out
    assert "Traceback" not in capfd.readouterr().err
    assert Client(mock).raw("GET", "/_state")[0] == 200              # still serving


def test_short_body_times_out_with_400_not_a_hung_thread(capfd):
    with mock_server.MockServer({DEV: KEY}, now=NOW, body_timeout=0.3) as srv:
        t = time.time()
        out = _raw_socket(srv, f"POST {BATCH} HTTP/1.0\r\nContent-Length: 100\r\n\r\nabc".encode(), wait=3)
        assert b" 400 " in out.split(b"\r\n")[0] + b" " and time.time() - t < 2
        assert "Traceback" not in capfd.readouterr().err
        assert Client(srv).batch([1])[0] == 200


# ---- GET device selection: raw bytes signed, device strictly last
@pytest.mark.parametrize("tail", [f"&device={DEV}&x=1", f"&xdevice={DEV}", "&device=", f"&device={DEV}#f"])
def test_chunk_device_must_be_exactly_last(mock, tail):
    mock.state.release = mock_server.Release("fw=1.7.1;min=1.7.0;size=600;sha256=" + "0" * 64 +
                                             ";seq=7;exp=9;hw=x", "0" * 128, b"A" * 600)
    c = Client(mock)
    p = "/api/v1/firmware/chunk?v=1.7.1&off=0&len=4" + tail
    assert c.get(p)[0] == 401


def test_chunk_signature_covers_the_raw_percent_encoded_path(mock):
    mock.state.release = mock_server.Release("fw=1.7.1;min=1.7.0;size=600;sha256=" + "0" * 64 +
                                             ";seq=7;exp=9;hw=x", "0" * 128, b"A" * 600)
    c = Client(mock)
    raw = "/api/v1/firmware/chunk?v=1.7.1&off=0&len=4&device=TEST%2DBOX-1"
    assert c.get(raw)[0] == 200                                         # signed as received
    decoded = raw.replace("%2D", "-")
    assert c.get(raw, sig=hmac_sig(KEY, NOW, decoded.encode()))[0] == 401   # signed decoded: refused


# ---- vector replay with the resend_from switch
@pytest.mark.parametrize("name", ["reply-resend-from.json", "resend-from-cleared-when-gap-closed.json"])
def test_vector_replay_resend_from(name):
    v = _vector(name)
    key = _vector_device_key()
    dev = v["state"]["collections"]["devices"][0]
    with mock_server.MockServer({v["device"]: key}, now=v["now"]) as srv:
        cl = Client(srv)
        for lo in (1, 21):                                   # the vector starts with 1..40 acked
            body = json.dumps([dict(reading(s), device_id=v["device"]) for s in range(lo, lo + 20)])
            assert cl.post(BATCH, body, ts=v["now"], key=key)[0] == 200
        cl.fault(f"resend_from={dev['resend_from']}")
        req = v["request"]
        st, r, data = cl.raw("POST", req["path"], req["body"].encode(), req["headers"])
        assert st == v["expect"]["status"] and r.getheader("Date")
        j = json.loads(data)
        for k, want in v["expect"]["json"].items():
            assert j[k] == want, k


# =====================================================================================
# Re-review fixes: per-field types, settings guards, env errors, visible skips
# =====================================================================================
def _post_one(c, **kw):
    return c.batch(body=body_of([1], **kw))[1]


@pytest.mark.parametrize("field,bad", [("air_temp_c", "warm"), ("soil_kpa", True), ("rain_tips", 1.5),
                                       ("power_state", "0"), ("sens", "ok"), ("firmware", 170),
                                       ("rssi", [1]), ("battery_v", {"a": 1})])
def test_every_field_is_type_checked(c, field, bad):
    j = _post_one(c, **{field: bad})
    assert j["stored"] == 0 and j["quarantined"] == 1, field


@pytest.mark.parametrize("field,good", [("air_temp_c", 21), ("air_temp_c", None), ("rain_tips", 3),
                                        ("sens", {"sht": "ok"}), ("battery_v", 12.9), ("crash", None),
                                        ("reset", "poweron")])
def test_well_typed_fields_are_stored(c, field, good):
    j = _post_one(c, **{field: good})
    assert j["stored"] == 1 and j["quarantined"] == 0, field


def test_type_table_matches_rootstock_fields_json():
    p = PROTO / "fields.json"
    if not p.exists():
        pytest.skip(NOT_REPLAYED)
    reg = json.loads(p.read_text())["fields"]
    assert {k: v["type"] for k, v in reg.items()} == {k: t for k, t in mock_server.FIELD_TYPES.items()}
    assert {k for k, v in reg.items() if v["nullable"]} == mock_server.NULLABLE


def test_vector_quarantine_type_error_replays():
    v = _vector("quarantine-type-error.json")
    key = _vector_device_key()
    with mock_server.MockServer({v["device"]: key}, now=v["now"]) as srv:
        req = v["request"]
        st, r, data = Client(srv).raw("POST", req["path"], req["body"].encode(), req["headers"])
        j = json.loads(data)
        assert st == 200 and j["stored"] == 0 and j["quarantined"] == 1 and r.getheader("Date")


def _set(c, **kw):
    q = "&".join(f"{k}={v}" for k, v in kw.items())
    return c.raw("GET", "/_settings?" + q)[0]


@pytest.mark.parametrize("kw", [dict(s1=14001), dict(s1=12000, s2=11900), dict(s2=11700, s3=11600),
                                dict(s1=11700), dict(i=59), dict(b=13), dict(ct="1440"),
                                dict(ct="1,2,3,4,5"), dict(ota_enabled=2), dict(hr="x")])
def test_settings_out_of_bounds_refused_by_default(full, kw):
    c = Client(full)
    seq = c.state()["settings_seq"]
    assert _set(c, **kw) == 400
    assert c.state()["settings_seq"] == seq                         # nothing changed


def test_settings_valid_change_accepted_and_seq_is_last_plus_one(full):
    c = Client(full)
    seq = c.state()["settings_seq"]
    assert _set(c, s1=13000, s2=12000, s3=11500) == 200
    assert c.state()["settings_seq"] == seq + 1


def test_settings_force_override_signs_anyway(full):
    c = Client(full)
    assert _set(c, s1=14500, force=1) == 200
    st, j, _ = c.batch([1])
    assert "s1=14500" in j["settings"]["body"]


@pytest.mark.parametrize("name", ["settings-refuse-not-descending.json", "settings-refuse-s1-above-14000.json",
                                  "settings-refuse-s2-s3-gap-under-200.json"])
def test_vector_settings_refuse_replays(full, name):
    v = _vector(name)
    c = Client(full)
    vals = {k: x for k, x in v["values"].items()}
    assert _set(c, **vals) == 400


def test_vector_settings_seq_is_always_last_plus_one(full):
    _vector("settings-refuse-seq-jump.json")                        # the mock numbers settings itself
    c = Client(full)
    a = c.state()["settings_seq"]
    _set(c, i=400)
    _set(c, i=500)
    assert c.state()["settings_seq"] == a + 2


@pytest.mark.parametrize("content", [b"\xff\xfe\x00\x80binary\x00", b"\x80\x81\x82"])
def test_unreadable_env_exits_one_cleanly(tmp_path, capsys, content):
    _, kp = make_key(tmp_path)
    env = tmp_path / "bad.env"
    env.write_bytes(content)
    assert sign_release.main(_args(tmp_path, kp, "--env", str(env))) == 1
    err = capsys.readouterr().err
    assert "env" in err.lower() and "Traceback" not in err


def test_env_that_is_a_directory_exits_one_cleanly(tmp_path, capsys):
    _, kp = make_key(tmp_path)
    assert sign_release.main(_args(tmp_path, kp, "--env", str(tmp_path))) == 1


def test_skip_reason_says_vectors_not_replayed(monkeypatch):
    monkeypatch.setattr(sys.modules[__name__], "PROTO", Path("/nonexistent/proto"))
    with pytest.raises(pytest.skip.Exception) as e:
        _vector("anything.json")
    assert "NOT REPLAYED" in str(e.value) and "ROOTSTOCK_PROTOCOL_DIR" in str(e.value)


@pytest.mark.parametrize("flag", ["0", "true", "yes", ""])
def test_force_only_exactly_one_is_an_override(full, flag):
    c = Client(full)
    seq = c.state()["settings_seq"]
    assert c.raw("GET", f"/_settings?s1=14500&force={flag}")[0] == 400
    assert c.state()["settings_seq"] == seq


@pytest.mark.parametrize("field", ["device_id", "seq", "tq", "ts_src", "boot", "up_s", "power_state",
                                   "sens", "modem_steps", "core", "idf", "firmware", "q_unacked",
                                   "free_heap", "interval_s", "set_seq"])
def test_none_in_a_non_nullable_field_is_quarantined(c, field):
    r = reading(1)
    r[field] = None
    st, j, _ = c.batch(body=json.dumps([r]))
    if field in ("device_id", "seq"):
        return                                       # no device / no seq: 401 or quarantined as no_seq
    assert st == 200 and j["stored"] == 0 and j["quarantined"] == 1, field


# =====================================================================================
# Bench controls: --dist/_release, _state views, --log, downgrade/replay/stale fault modes
# =====================================================================================
def _kv(body):
    return dict(p.split("=", 1) for p in body.split(";"))


@pytest.fixture
def bench(tmp_path):
    """A mock with generated keys, a dist/ holding signed 1.7.1 and 1.7.2, and --dist set."""
    rel_key, rel_path = make_key(tmp_path, "rel.pem")
    set_key, _ = make_key(tmp_path, "set.pem")
    for ver, seq, n in (("1.7.1", "7", 3000), ("1.7.2", "8", 3500)):
        rc, out = run_sign(tmp_path, image=fake_image(n, version=ver), key_path=rel_path, version=ver,
                           extra=("--seq", seq))
        assert rc == 0
    with mock_server.MockServer({DEV: KEY}, now=NOW, settings_key=set_key, release_key=rel_key,
                                dist=out, slow_seconds=0.3, log=True) as srv:
        srv.rel_key, srv.set_key, srv.dist = rel_key, set_key, out
        yield srv


def _chunk(c, v="1.7.1", off=0, device=DEV):
    return c.get(f"/api/v1/firmware/chunk?v={v}&off={off}&len=512&device={device}")


def test_release_route_loads_swaps_and_withdraws_keeping_acks(bench):
    c = Client(bench)
    assert c.batch([1, 2, 3])[0] == 200
    st, _, data = c.raw("GET", "/_release?v=1.7.1")
    j = json.loads(data)
    assert st == 200 and j["release"] == "1.7.1" and j["seq"] == 7
    assert j["sha256"] == _kv((bench.dist / "manifest-1.7.1.txt").read_text().split("\n")[0])["sha256"]
    assert c.state()["release"] == {"fw": "1.7.1", "seq": 7}
    assert "ota" in c.batch([4])[1]
    j = json.loads(c.raw("GET", "/_release?v=1.7.2")[2])
    assert j["release"] == "1.7.2" and j["seq"] == 8
    assert _chunk(c, "1.7.2")[0] == 200 and _chunk(c, "1.7.1")[0] == 404
    assert c.state()["devices"][DEV]["ack_through"] == 4            # nothing forgotten
    assert json.loads(c.raw("GET", "/_release?v=none")[2]) == {"release": None, "seq": None, "sha256": None}
    assert c.state()["release"] is None
    assert "ota" not in c.batch([5])[1]
    assert c.state()["devices"][DEV]["ack_through"] == 5


@pytest.mark.parametrize("v", ["../x", "1.7", "1.7.1.2", "1.7.1/../../x", "..%2Fx", "%31.7.1%0a",
                               "12345.0.0", "1.7.x", "", "%D9%A1.7.1"])
def test_release_route_refuses_bad_versions_and_keeps_the_old_release(bench, v):
    c = Client(bench)
    assert c.raw("GET", "/_release?v=1.7.1")[0] == 200
    assert c.raw("GET", f"/_release?v={v}")[0] == 400
    assert c.state()["release"] == {"fw": "1.7.1", "seq": 7}


def test_release_route_missing_file_and_missing_param_keep_old(bench):
    c = Client(bench)
    c.raw("GET", "/_release?v=1.7.1")
    assert c.raw("GET", "/_release?v=1.7.9")[0] == 400
    assert c.raw("GET", "/_release")[0] == 400
    (bench.dist / "firmware-1.7.2.signed.bin").unlink()               # manifest alone is not enough
    assert c.raw("GET", "/_release?v=1.7.2")[0] == 400
    assert c.state()["release"]["fw"] == "1.7.1"


def test_release_route_without_dist_is_400(mock):
    c = Client(mock)
    assert c.raw("GET", "/_release?v=1.7.1")[0] == 400
    assert c.raw("GET", "/_release?v=none")[0] == 400


def test_state_release_is_null_without_one(c):
    assert c.state()["release"] is None


def test_cli_dist_and_manifest_image_both_work(tmp_path, bench):
    dk = tmp_path / "dk.json"
    dk.write_text(json.dumps({DEV: {"epoch": 1, "key_hex": KEY.hex()}}))
    for extra in (["--dist", str(bench.dist)],
                  ["--manifest", str(bench.dist / "manifest-1.7.1.txt"),
                   "--image", str(bench.dist / "firmware-1.7.1.signed.bin")]):
        p = subprocess.Popen([sys.executable, "-I", "-B", str(HERE / "mock_server.py"), "--port", "0",
                              "--device-keys", str(dk), "--now", str(NOW), *extra],
                             stdout=subprocess.PIPE, text=True)
        try:
            m = re.search(r"http://127.0.0.1:(\d+)", p.stdout.readline())
            cl = Client(type("S", (), {"port": int(m.group(1))}))
            if "--dist" in extra:
                assert cl.state()["release"] is None
                assert cl.raw("GET", "/_release?v=1.7.2")[0] == 200
            else:
                assert cl.state()["release"]["fw"] == "1.7.1"
        finally:
            p.terminate()
            p.wait(5)


def test_state_last_and_ota_log_follow_batches(c):
    mk = lambda s, **kw: reading(s, **kw)
    rs = [mk(1, ota_state="idle", boot=3, up_s=10), mk(2, ota_state="idle"), mk(3, ota_state="downloading"),
          mk(4, ota_state="downloading", crash={"pc": "0x4"}, reset="panic", sens={"a": 1},
             set_seq=2, modem_steps={"x": 1}, power_state=1, battery_v=3.9, up_s=77)]
    assert c.batch(body=json.dumps(rs))[0] == 200
    d = c.state()["devices"][DEV]
    assert d["ota_log"] == [[1, "idle"], [3, "downloading"]]
    last = d["last"]
    assert last["seq"] == 4 and last["crash"] == {"pc": "0x4"} and last["reset"] == "panic"
    assert last["sens"] == {"a": 1} and last["set_seq"] == 2 and last["modem_steps"] == {"x": 1}
    assert last["power_state"] == 1 and last["battery_v"] == 3.9 and last["up_s"] == 77
    assert last["firmware"] == "1.7.0" and last["boot"] == 7 and last["ota_state"] == "downloading"
    assert "q_unacked" not in last and "rain_tips" not in last
    # a later batch, out of order: the highest seq still wins; ota_log only grows on a change
    assert c.batch(body=json.dumps([mk(6, ota_state="idle"), mk(5, ota_state="idle")]))[0] == 200
    d = c.state()["devices"][DEV]
    assert d["last"]["seq"] == 6 and d["ota_log"][-1] == [5, "idle"] and len(d["ota_log"]) == 3
    # a later batch with a LOWER seq: last stays on the highest seq stored
    assert c.batch(body=json.dumps([mk(12, ota_state="idle", battery_v=2.0)]))[0] == 200
    assert c.batch(body=json.dumps([mk(10, ota_state="zzz", battery_v=1.0)]))[0] == 200
    assert c.state()["devices"][DEV]["last"]["seq"] == 12
    assert c.state()["devices"][DEV]["last"]["battery_v"] == 2.0
    # the late seq 10 differs from the previous arrival, so it is logged (arrival order)
    assert c.state()["devices"][DEV]["ota_log"][-1] == [10, "zzz"]
    # a duplicate stores nothing and logs nothing
    c.batch(body=json.dumps([mk(6, ota_state="idle")]))
    assert len(c.state()["devices"][DEV]["ota_log"]) == 4


def test_state_last_omits_absent_fields_and_ota_log_keeps_200(c):
    c.batch([1])
    assert c.state()["devices"][DEV]["last"] == {"seq": 1, "firmware": "1.7.0", "boot": 7, "set_seq": 0,
                                                       "tq": "synced", "ts_src": "cntp", "sht_rh_pct": 61.2}
    assert c.state()["devices"][DEV]["ota_log"] == []
    rs = [reading(s, ota_state=f"s{s}") for s in range(1, 31)]
    for i in range(0, 30, 10):
        c.batch(body=json.dumps(rs[i:i + 10]))
    # push well past 200 changes
    seq = 31
    for _ in range(9):
        c.batch(body=json.dumps([reading(seq + i, ota_state=f"s{seq + i}") for i in range(30)]))
        seq += 30
    log = c.state()["devices"][DEV]["ota_log"]
    assert len(log) == 200 and log[-1][0] == seq - 1


def test_chunk_gets_counts_good_signed_gets_per_device_and_version(bench):
    c = Client(bench)
    c.raw("GET", "/_release?v=1.7.1")
    c.batch([1])
    assert c.state()["devices"][DEV]["chunk_gets"] == {"count": 0, "last_off": None, "versions": {}}
    assert _chunk(c, off=0)[0] == 200 and _chunk(c, off=512)[0] == 200
    assert c.get(f"/api/v1/firmware/chunk?v=1.7.1&off=0&len=512&device={DEV}", sig="1." + "0" * 64)[0] == 401
    assert _chunk(c, "1.7.9", 1024)[0] == 404                      # not served: not counted
    assert c.get(f"/api/v1/firmware/chunk?v=1.7.1&off=1024&len=512&device={DEV}", ts=NOW - 5000)[0] == 401
    assert c.state()["devices"][DEV]["chunk_gets"] == {"count": 2, "last_off": 512, "versions": {"1.7.1": 2}}
    c.raw("GET", "/_release?v=1.7.2")
    assert _chunk(c, "1.7.2", 0)[0] == 200
    g = c.state()["devices"][DEV]["chunk_gets"]
    assert g == {"count": 3, "last_off": 0, "versions": {"1.7.1": 2, "1.7.2": 1}}


def _log_lines(capfd, n, wait=3.0):
    """The log line is printed after the reply is sent, so give the server thread a moment."""
    out, end = "", time.time() + wait
    while out.count("\n") < n and time.time() < end:
        out += capfd.readouterr().out
        time.sleep(0.02)
    return out


def test_log_prints_a_line_per_request_and_never_the_signature(bench, capfd):
    c = Client(bench)
    c.raw("GET", "/_release?v=1.7.1")
    _log_lines(capfd, 1)                                           # drain that request's own line
    body = body_of([1])
    sig = hmac_sig(KEY, NOW, body.encode())
    c.post(BATCH, body, sig=sig)
    path = f"/api/v1/firmware/chunk?v=1.7.1&off=512&len=512&device={DEV}"
    chunk_sig = hmac_sig(KEY, NOW, path.encode())
    c.get(path, sig=chunk_sig)
    c.raw("GET", "/_state?secret=zzz")
    out = _log_lines(capfd, 3)
    assert out.count("\n") == 3
    lines = out.splitlines()
    assert re.match(r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\S* 127\.0\.0\.1 POST /api/v1/sensors/readings/batch 200 "
                    + DEV + "$", lines[0])
    assert lines[1].endswith(f"GET /api/v1/firmware/chunk?v=1.7.1&off=512 200 {DEV}")
    assert "len=" not in lines[1] and "device=" not in lines[1]
    assert "/_state" in lines[2] and "zzz" not in out
    for secret in (sig, chunk_sig, sig.split(".")[1], KEY.hex(), body):
        assert secret not in out


def test_log_is_off_by_default(mock, capfd):
    Client(mock).batch([1])
    assert capfd.readouterr().out == ""


def _offer_state(c, **kw):
    return c.batch(body=json.dumps([reading(kw.pop("seq", 1), **kw)]))[1]


def test_downgrade_manifest_is_validly_signed_one_patch_below_running(bench):
    c = Client(bench)
    c.raw("GET", "/_release?v=1.7.2")
    c.fault("downgrade_manifest")
    o = _offer_state(c, firmware="1.7.1")["ota"]
    assert _kv(o["body"])["fw"] == "1.7.0" and _verify(bench.rel_key, o["body"], o["sig"])
    k = _kv(o["body"])
    assert k["seq"] == "1008" and k["size"] == "4012"             # release seq 8 + 1000
    assert k["min"] == "1.7.0" and k["exp"] == str(NOW + 86400)   # min = fw, not expired
    assert k["hw"] == "phytoplex-a-wroom32d"
    # the gate is bypassed: running == release and running > release still get the offer
    assert _kv(_offer_state(c, seq=2, firmware="1.7.2")["ota"]["body"])["fw"] == "1.7.1"
    assert _kv(_offer_state(c, seq=3, firmware="1.9.4")["ota"]["body"])["fw"] == "1.9.3"
    # floor at x.y.0; min follows fw
    k = _kv(_offer_state(c, seq=4, firmware="1.7.0")["ota"]["body"])
    assert k["fw"] == "1.7.0" and k["min"] == "1.7.0"
    k = _kv(_offer_state(c, seq=7, firmware="1.9.4")["ota"]["body"])
    assert k["fw"] == "1.9.3" and k["min"] == "1.9.3"
    # no release: no offer
    c.raw("GET", "/_release?v=none")
    assert "ota" not in _offer_state(c, seq=6, firmware="1.7.1")


def test_downgrade_manifest_seq_stays_a_valid_u32(bench):
    c = Client(bench)
    rel = mock_server.Release.from_dist(bench.dist, "1.7.1")
    rel.fields["seq"] = str(2**32 - 5)
    bench.state.release = rel
    c.fault("downgrade_manifest")
    seq = int(_kv(_offer_state(c, firmware="1.7.1")["ota"]["body"])["seq"])
    assert 1 <= seq < 2**32 - 1 and seq > 2**32 - 5 - 1


def test_other_modes_still_do_not_offer_to_a_box_that_is_not_older(bench):
    c = Client(bench)
    assert "ota" not in _offer_state(c, firmware="1.7.1")
    c.fault("replay_manifest")
    assert "ota" not in _offer_state(c, seq=2, firmware="1.7.1")


def test_replay_settings_reoffers_the_last_applied_body_and_sig(bench):
    c = Client(bench)
    first = _offer_state(c, set_seq=0)["settings"]
    assert first["seq"] == 1
    c.raw("GET", "/_settings?i=60")
    second = _offer_state(c, seq=2, set_seq=1)["settings"]
    assert second["seq"] == 2
    assert "settings" not in _offer_state(c, seq=3, set_seq=2)    # applied: nothing offered in ok mode
    c.fault("replay_manifest")                                     # unrelated mode: still nothing
    c.fault("replay_settings")
    again = _offer_state(c, seq=4, set_seq=2)["settings"]
    assert again == second and _verify(bench.set_key, again["body"], again["sig"])
    again1 = _offer_state(c, seq=5, set_seq=1)["settings"]         # box on 1: gets 1 back, not 2
    assert again1 == first
    assert "settings" not in _offer_state(c, seq=6, set_seq=0)     # nothing was ever applied


def test_stale_settings_is_a_fresh_valid_body_one_seq_behind_the_box(bench):
    c = Client(bench)
    for _ in range(4):
        c.raw("GET", "/_settings?i=60")                            # settings_seq 5
    c.fault("stale_settings")
    s = _offer_state(c, set_seq=5)["settings"]
    assert s["seq"] == 4 and _kv(s["body"])["seq"] == "4" and _kv(s["body"])["i"] == "60"
    assert _verify(bench.set_key, s["body"], s["sig"])
    assert _kv(_offer_state(c, seq=2, set_seq=2)["settings"]["body"])["seq"] == "1"
    # below 2 there is no stale seq (seq 1 would be newer than 0 and applied): nothing offered
    assert "settings" not in _offer_state(c, seq=3, set_seq=1)
    assert "settings" not in _offer_state(c, seq=4, set_seq=0)


def test_new_modes_are_listed_in_help_and_accepted(c):
    out = subprocess.run([sys.executable, "-I", "-B", str(HERE / "mock_server.py"), "--help"],
                         capture_output=True, text=True).stdout
    for tok in ("downgrade_manifest", "replay_settings", "stale_settings", "--dist", "--log", "/_release"):
        assert tok in out
    for m in ("downgrade_manifest", "replay_settings", "stale_settings"):
        assert c.fault(m) == {"mode": m}


# =====================================================================================
# Review fixes for the bench controls
# =====================================================================================
def _plant(dist, v, mutate=None, image=None):
    """Copy the 1.7.1 manifest+image to version v, optionally mutating the manifest fields."""
    body, sig = (dist / "manifest-1.7.1.txt").read_text().split("\n")[:2]
    img = image if image is not None else (dist / "firmware-1.7.1.signed.bin").read_bytes()
    f = _kv(body)
    if mutate:
        mutate(f)
    (dist / f"manifest-{v}.txt").write_text(mock_server.join_kv(list(f), f) + "\n" + sig + "\n")
    (dist / f"firmware-{v}.signed.bin").write_bytes(img)


def _no_swap(c, v):
    assert c.raw("GET", "/_release?v=1.7.2")[0] == 200
    st, _, data = c.raw("GET", f"/_release?v={v}")
    assert st == 400, data
    assert c.state()["release"]["fw"] == "1.7.2"                   # the old release is kept


def test_release_refuses_manifest_fw_not_equal_to_v(bench):
    c = Client(bench)
    _plant(bench.dist, "1.7.3", lambda f: None)                    # says fw=1.7.1
    _no_swap(c, "1.7.3")


@pytest.mark.parametrize("key", mock_server.MANIFEST_ORDER)
def test_release_refuses_manifest_missing_a_key(bench, key):
    c = Client(bench)
    _plant(bench.dist, "1.7.3", lambda f: (f.update(fw="1.7.3"), f.pop(key, None)))
    _no_swap(c, "1.7.3")


def test_release_refuses_sha256_and_size_mismatch(bench):
    c = Client(bench)
    _plant(bench.dist, "1.7.3", lambda f: f.update(fw="1.7.3", sha256="0" * 64))
    _no_swap(c, "1.7.3")
    _plant(bench.dist, "1.7.4", lambda f: f.update(fw="1.7.4", size=str(int(f["size"]) + 1)))
    _no_swap(c, "1.7.4")
    img = (bench.dist / "firmware-1.7.1.signed.bin").read_bytes()
    _plant(bench.dist, "1.7.5", lambda f: f.update(fw="1.7.5"), image=img[:10] + bytes([img[10] ^ 1]) + img[11:])
    _no_swap(c, "1.7.5")


def test_release_accepts_a_consistent_manifest(bench):
    c = Client(bench)
    _plant(bench.dist, "1.7.3", lambda f: f.update(fw="1.7.3"))
    assert c.raw("GET", "/_release?v=1.7.3")[0] == 200


def test_release_regex_refuses_real_files_with_bad_names(bench):
    c = Client(bench)
    bad = ("1.7.x", "12345.7.1", "1.7.1a")
    for name in bad:                                               # consistent, loadable files
        _plant(bench.dist, name, lambda f, n=name: f.update(fw=n))
    evil = bench.dist.parent / "evil"
    evil.mkdir()
    for n in ("manifest-1.7.1.txt", "firmware-1.7.1.signed.bin"):   # ../evil/<same names>
        (evil / n).write_bytes((bench.dist / n).read_bytes())
    for v in (*bad, "..%2Fevil%2F..%2Fdist%2F1.7.1", "1.7.1%0a"):
        assert c.raw("GET", f"/_release?v={v}")[0] == 400, v
    assert c.state()["release"] is None
    # and a path-shaped v that would reach a real file if the regex were absent
    (bench.dist / "manifest-x.txt").write_text("")
    assert c.raw("GET", "/_release?v=..%2F..%2Fevil%2Fmanifest-1.7.1.txt")[0] == 400


def test_log_never_prints_unvalidated_values(bench, capfd):
    c = Client(bench)
    c.raw("GET", "/_release?v=1.7.1")
    _log_lines(capfd, 1)                                           # drain that request's own line
    for q in ("v=1.7.1%0aFAKE%20LINE&off=0&len=8&device=" + DEV,
              "v=1.7.1&off=5%0d%0aX&len=8&device=" + DEV,
              "v=1.7.1&off=0&len=8&device=BOX%0aFORGED%201%20200%20x"):
        c.get("/api/v1/firmware/chunk?" + q)
    c.raw("GET", "/nope%01bad")
    c.raw("GET", "/_release?v=%0a")
    out = _log_lines(capfd, 5)
    lines = out.splitlines()
    assert len(lines) == 5 and out.count("\n") == 5
    assert "FAKE" not in out and "FORGED" not in out and "\r" not in out
    assert "v=?&off=0" in lines[0]
    assert "off=?" in lines[1] and "v=1.7.1" in lines[1]
    assert lines[2].endswith(" ?")                                 # bad device id
    assert all(ord(ch) >= 32 for ch in out.replace("\n", ""))


def test_cli_log_flag_prints_a_line(tmp_path):
    dk = tmp_path / "dk.json"
    dk.write_text(json.dumps({DEV: {"epoch": 1, "key_hex": KEY.hex()}}))
    p = subprocess.Popen([sys.executable, "-I", "-B", str(HERE / "mock_server.py"), "--port", "0",
                          "--device-keys", str(dk), "--now", str(NOW), "--log"],
                         stdout=subprocess.PIPE, text=True)
    import threading
    watchdog = threading.Timer(5, p.kill)       # a silent mock must fail the test, not hang it
    watchdog.start()
    try:
        m = re.search(r"http://127.0.0.1:(\d+)", p.stdout.readline())
        assert m, "mock did not start"
        cl = Client(type("S", (), {"port": int(m.group(1))}))
        assert cl.batch([1])[0] == 200
        line = p.stdout.readline()              # "" once the watchdog kills a silent mock
        assert line, "no log line printed with --log"
        assert f"POST {BATCH} 200 {DEV}" in line
    finally:
        watchdog.cancel()
        p.kill()
        p.wait(5)


def test_state_last_carries_the_sensor_values(c):
    vals = dict(tq="synced", ts_src="cntp", air_temp_c=21.5, humidity_pct=55.0, pressure_hpa=1013.2,
                sht_temp_c=21.4, sht_rh_pct=55.5, canopy_temp_c=20.1, soil_temp_c=15.2, soil_kpa=-30.5,
                leaf_wet_mv=410.0, rain_wet=0.0, sky_temp_c=-12.0, ir_amb_c=19.9, panel_v=5.1,
                battery_v=3.95, rain_tips=3, sync_age_s=4)
    assert c.batch(body=json.dumps([reading(1, **vals)]))[0] == 200
    last = c.state()["devices"][DEV]["last"]
    for k, v in vals.items():
        if k in ("rain_tips", "sync_age_s"):
            assert k not in last                                   # not on the list
        else:
            assert last[k] == v, k


# =====================================================================================
# Log hardening: path sanitizer and the line lock
# =====================================================================================
LOG_LINE = re.compile(r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\S* 127\.0\.0\.1 (GET|POST) [\x21-\x7e]+ \d{3} \S+$")


def test_log_path_sanitizer_replaces_control_and_non_ascii_bytes(mock, capfd):
    mock.httpd.log_requests = True
    s = socket.create_connection(("127.0.0.1", mock.port), timeout=5)
    s.sendall(b"GET /a\x1b\xffb\x7f HTTP/1.0\r\n\r\n")
    s.recv(4096)
    s.close()
    out = _log_lines(capfd, 1)
    assert out.count("\n") == 1
    assert "GET /a??b? 404 -" in out
    assert not re.search(r"[^\x20-\x7e\n]", out)                  # no raw control or 8-bit byte


def test_log_lines_are_whole_under_concurrent_requests(mock, capfd):
    import threading
    mock.httpd.log_requests = True
    threads, per, nthreads = [], 5, 20
    errors = []

    def work():
        try:
            cl = Client(mock)
            for _ in range(per):
                assert cl.raw("GET", "/_state")[0] == 200
        except Exception as e:                                      # noqa: BLE001
            errors.append(e)

    t0 = time.time()
    for _ in range(nthreads):
        threads.append(threading.Thread(target=work))
        threads[-1].start()
    for t in threads:
        t.join(10)
    assert not errors
    out = _log_lines(capfd, nthreads * per)
    lines = out.split("\n")
    assert lines[-1] == "" and len(lines) - 1 == nthreads * per
    assert all(LOG_LINE.match(ln) for ln in lines[:-1]), [ln for ln in lines if not LOG_LINE.match(ln)][:3]
    assert time.time() - t0 < 2
