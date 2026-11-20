"""The k=v; body format and its ECDSA signature (design 7.4, 8.2)."""
import pytest
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec

from src.box import kv


def _pem_pair(curve=None):
    key = ec.generate_private_key(curve or ec.SECP256R1())
    priv = key.private_bytes(serialization.Encoding.PEM,
                             serialization.PrivateFormat.PKCS8,
                             serialization.NoEncryption())
    pub = key.public_key().public_bytes(serialization.Encoding.PEM,
                                        serialization.PublicFormat.SubjectPublicKeyInfo)
    return priv, pub


TEST_PRIV, TEST_PUB = _pem_pair()


def test_encode_fixed_order():
    assert kv.encode({"i": 300, "v": 1}, ["v", "i"]) == "v=1;i=300"


def test_encode_skips_keys_not_given():
    assert kv.encode({"i": 300}, ["v", "i", "b"]) == "i=300"


def test_encode_empty():
    assert kv.encode({}, ["v"]) == ""


@pytest.mark.parametrize("bad", ["a;b", "a=b", "tab\there", "naïve", "line\nbreak"])
def test_encode_rejects_separator_or_unprintable_in_value(bad):
    with pytest.raises(ValueError):
        kv.encode({"v": bad}, ["v"])


def test_encode_rejects_key_outside_order():
    with pytest.raises(ValueError):
        kv.encode({"v": 1, "zz": 2}, ["v"])


@pytest.mark.parametrize("value", [None, True, [1], {"a": 1}, float("nan"), float("inf")])
def test_encode_rejects_unrepresentable_values(value):
    with pytest.raises(ValueError):
        kv.encode({"v": value}, ["v"])


def test_encode_rejects_duplicate_order():
    with pytest.raises(ValueError):
        kv.encode({"v": 1}, ["v", "v"])


def test_decode_roundtrip():
    body = kv.encode({"seq": 7, "i": 300, "ct": "630,735"}, ["seq", "i", "ct"])
    assert kv.decode(body) == {"seq": "7", "i": "300", "ct": "630,735"}


def test_decode_tolerates_one_trailing_semicolon_and_empty_body():
    assert kv.decode("v=1;i=300;") == {"v": "1", "i": "300"}
    assert kv.decode("") == {}


@pytest.mark.parametrize("bad", ["v", "=1", "v=1;v=2", "v=1;;i=2", "a=b=c"])
def test_decode_rejects_malformed(bad):
    with pytest.raises(ValueError):
        kv.decode(bad)


def test_sign_then_verify_roundtrip_and_tamper():
    sig = kv.sign_body(TEST_PRIV, "v=1;i=300")
    assert kv.verify_body(TEST_PUB, "v=1;i=300", sig)
    assert not kv.verify_body(TEST_PUB, "v=1;i=301", sig)


def test_signature_is_der_hex():
    sig = kv.sign_body(TEST_PRIV, "v=1")
    raw = bytes.fromhex(sig)
    assert raw[0] == 0x30 and raw[1] == len(raw) - 2      # DER SEQUENCE, not r||s


def test_verify_rejects_wrong_key_and_garbage_signature():
    other_priv, other_pub = _pem_pair()
    sig = kv.sign_body(TEST_PRIV, "v=1")
    assert not kv.verify_body(other_pub, "v=1", sig)
    for junk in ["", "zz", "00", sig[:-2], sig + "00", "30" * 40]:
        assert not kv.verify_body(TEST_PUB, "v=1", junk)


def test_verify_rejects_flipped_signature_byte():
    sig = kv.sign_body(TEST_PRIV, "v=1")
    flipped = sig[:20] + ("0" if sig[20] != "0" else "1") + sig[21:]
    assert not kv.verify_body(TEST_PUB, "v=1", flipped)


def test_wrong_curve_is_an_error_not_a_quiet_false():
    p384_priv, p384_pub = _pem_pair(ec.SECP384R1())
    with pytest.raises(ValueError):
        kv.sign_body(p384_priv, "v=1")
    with pytest.raises(ValueError):
        kv.verify_body(p384_pub, "v=1", "00")
