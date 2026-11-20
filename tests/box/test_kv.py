"""The k=v; body format and its ECDSA signature (design 7.4, 8.2)."""
import re

import pytest
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import encode_dss_signature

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


def test_signature_is_128_lowercase_hex_r_s():
    sig = kv.sign_body(TEST_PRIV, "v=1")
    assert re.fullmatch(r"[0-9a-f]{128}", sig)


def test_valid_signature_reencoded_as_der_is_rejected():
    sig = kv.sign_body(TEST_PRIV, "v=1")
    der = encode_dss_signature(int(sig[:64], 16), int(sig[64:], 16)).hex()
    assert der != sig and len(der) != 128
    assert kv.verify_body(TEST_PUB, "v=1", sig)
    assert kv.verify_body(TEST_PUB, "v=1", der) is False


def test_upper_case_hex_signature_is_rejected():
    # Lower-case only: the firmware emits it and the vectors pin it. Pick a
    # signature that has at least one letter so upper-casing changes it.
    for n in range(50):
        sig = kv.sign_body(TEST_PRIV, f"v=1;n={n}")
        if sig != sig.upper():
            assert kv.verify_body(TEST_PUB, f"v=1;n={n}", sig)
            assert kv.verify_body(TEST_PUB, f"v=1;n={n}", sig.upper()) is False
            return
    pytest.fail("no signature with a hex letter in 50 tries")


@pytest.mark.parametrize("half", ["r", "s"])
def test_r_or_s_with_leading_zero_byte_roundtrips_at_128_chars(half):
    # About 1 signature in 256 has a zero leading byte in r (likewise s). A
    # formatter that drops leading zeros would give 126 chars for it, so keep
    # signing until one turns up (the chance of 20000 misses is nil).
    lo, hi = (0, 2) if half == "r" else (64, 66)
    for n in range(20000):
        body = f"v=1;n={n}"
        sig = kv.sign_body(TEST_PRIV, body)
        assert len(sig) == 128
        if sig[lo:hi] == "00":
            assert kv.verify_body(TEST_PUB, body, sig)
            return
    pytest.fail(f"no signature with a zero leading byte in {half}")


def test_verify_never_raises_on_bad_signature_input():
    sig = kv.sign_body(TEST_PRIV, "v=1")
    for junk in [None, 5, b"00" * 64, "", "0" * 128, "f" * 128, "F" * 128, sig[:-1], sig + "0", " " + sig[1:], "g" * 128]:
        assert kv.verify_body(TEST_PUB, "v=1", junk) is False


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
