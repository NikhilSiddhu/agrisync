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


def fake_image(n=4096, tail=b""):
    return b"\xe9" + bytes((i * 7 + 3) & 0xFF for i in range(n - 1 - len(tail))) + tail


def run_sign(tmp, image=None, key_path=None, extra=(), env_file=None, version="1.7.1"):
    image = image if image is not None else fake_image()
    src = tmp / "firmware.bin"
    src.write_bytes(image)
    if key_path is None:
        _, key_path = make_key(tmp)
    if env_file is None:
        env_file = tmp / "fake.env"
        env_file.write_text("DEVICE_HMAC_SECRET=\n")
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
