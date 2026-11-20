"""The ``k=v;k=v`` body format and its ECDSA signature (design 7.4, 8.2).

Settings and OTA manifests travel as plain strings. The box verifies the exact
bytes it received and never re-serialises them, so the server must emit the
same bytes every time: keys come out in a fixed order (protocol/1.7/*.json),
values carry no ``;`` or ``=``, and there is no trailing ``;``.

Signature: ECDSA P-256 over SHA-256 of the UTF-8 body, encoded as raw r||s:
r and s are each 32 bytes big-endian, left-zero-padded, written as 128
lower-case hex characters (matches the firmware 1.7 plan). DER is not
accepted. See protocol/1.7/PROTOCOL.md.
"""
import math
import re

from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import (
    decode_dss_signature, encode_dss_signature)

_SIG_HEX = re.compile(r"[0-9a-f]{128}")


def _is_printable_ascii(text: str) -> bool:
    return all(0x20 <= ord(ch) <= 0x7E for ch in text)


def _render(key: str, value) -> str:
    # bool is an int subclass and None is "missing", not a value: both would
    # silently become "True" / "None" on the wire.
    if isinstance(value, bool) or value is None:
        raise ValueError(f"{key}: bool/None cannot be encoded")
    if isinstance(value, float):
        if not math.isfinite(value):
            raise ValueError(f"{key}: non-finite number")
        text = repr(value)
    elif isinstance(value, (int, str)):
        text = str(value)
    else:
        raise ValueError(f"{key}: unsupported value type {type(value).__name__}")
    if ";" in text or "=" in text:
        raise ValueError(f"{key}: value contains ';' or '='")
    if not _is_printable_ascii(text):
        raise ValueError(f"{key}: value is not printable ASCII")
    return text


def encode(values: dict, order: list) -> str:
    """Render ``values`` as ``k=v;k=v`` with keys in ``order``.

    Keys absent from ``values`` are skipped. A key in ``values`` that is not in
    ``order`` is an error: a typo must not silently drop a setting.
    """
    if len(set(order)) != len(order):
        raise ValueError("duplicate key in order")
    unknown = set(values) - set(order)
    if unknown:
        raise ValueError(f"keys not in order: {sorted(unknown)}")
    parts = []
    for key in order:
        if key in values:
            if ";" in key or "=" in key or not key or not _is_printable_ascii(key):
                raise ValueError(f"bad key {key!r}")
            parts.append(f"{key}={_render(key, values[key])}")
    return ";".join(parts)


def decode(body: str) -> dict:
    """Parse ``k=v;k=v`` into a dict of strings.

    One trailing ``;`` is tolerated. Anything else odd (no ``=``, empty key,
    empty segment in the middle, a repeated key, a second ``=``) is an error.
    """
    if body == "":
        return {}
    segments = body.split(";")
    if segments[-1] == "":
        segments.pop()
    out = {}
    for seg in segments:
        key, sep, value = seg.partition("=")
        if not sep or not key or "=" in value:
            raise ValueError(f"malformed segment {seg!r}")
        if key in out:
            raise ValueError(f"duplicate key {key!r}")
        out[key] = value
    return out


def _load_p256_private(pem: bytes):
    key = serialization.load_pem_private_key(pem, password=None)
    if not isinstance(key, ec.EllipticCurvePrivateKey) or not isinstance(key.curve, ec.SECP256R1):
        raise ValueError("private key is not ECDSA P-256")
    return key


def _load_p256_public(pem: bytes):
    key = serialization.load_pem_public_key(pem)
    if not isinstance(key, ec.EllipticCurvePublicKey) or not isinstance(key.curve, ec.SECP256R1):
        raise ValueError("public key is not ECDSA P-256")
    return key


def sign_body(private_key_pem: bytes, body: str) -> str:
    """128 lower-case hex characters: ECDSA P-256 / SHA-256 over the exact
    UTF-8 body as raw r||s (32 bytes each, big-endian, zero-padded)."""
    key = _load_p256_private(private_key_pem)
    der = key.sign(body.encode("utf-8"), ec.ECDSA(hashes.SHA256()))
    r, s = decode_dss_signature(der)
    return f"{r:064x}{s:064x}"


def verify_body(public_key_pem: bytes, body: str, sig_hex: str) -> bool:
    """True only for a valid r||s signature of exactly 128 lower-case hex characters.

    Anything else (DER, wrong length, non-hex, not a string, a bad signature)
    is False and never raises. A key of the wrong type or curve is still a
    ValueError: that is a setup bug, not a bad signature.
    """
    key = _load_p256_public(public_key_pem)
    if not isinstance(sig_hex, str) or not _SIG_HEX.fullmatch(sig_hex):
        return False
    r, s = int(sig_hex[:64], 16), int(sig_hex[64:], 16)
    try:
        key.verify(encode_dss_signature(r, s), body.encode("utf-8"), ec.ECDSA(hashes.SHA256()))
    except (InvalidSignature, ValueError):
        return False
    return True
