#!/usr/bin/env python3
"""Sign a firmware image for the 1.7 over-the-air path.

  sign_release.py firmware.bin --version 1.7.1 --min 1.7.0 --seq N --expires-days 14 \\
      --key ~/agrisync-keys/release_k1.pem --out dist/

Writes, into --out:
  firmware-<ver>.signed.bin   the image with the Updater signature appended: ECDSA P-256
                              over SHA-256 of the image, DER, zero-padded to 512 bytes
                              (the Arduino tools/bin_signing.py layout).
  manifest-<ver>.txt          two lines. Line 1: the body, k=v in the order of Rootstock's
                              manifest.json (fw, min, size, sha256, seq, exp, hw). Line 2:
                              the signature over those body bytes, raw r||s as 128
                              lower-case hex characters (never DER).
size and sha256 describe every byte served, the 512-byte trailer included.

The image is refused if it contains any secret from the AgriSync .env (the rule of
scripts/publish_firmware.py), is not an ESP32 app image, or does not fit the update slot.
The image is also refused if it is a bench image: it holds a BENCH FAULT / BENCH IMAGE / BENCH HOST
banner, "bench test image" or a bench fault name (main.cpp, tools/build_env.py). --allow-bench-fault-image
signs it anyway with a loud WARNING naming what was found (T19 R6: the 1.7.2 ctor_abort and 1.7.3
bad_host cell_bench images); it waives no other check. And it is refused unless --version is the
image's own FIRMWARE_VERSION, a C string in it ("\0" or another non-version byte, then the version,
then "\0").
The key is read only from --key; the default path is never touched unless you leave it out.
"""
import argparse
import base64
import binascii
import hashlib
import json
import os
import re
import sys
import time
from pathlib import Path

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import (
    decode_dss_signature, encode_dss_signature)

SIG_BYTES = 512                 # Updater trailer, fixed (Update.installSignature)
SLOT_BYTES = 0x140000           # the default esp32dev partition table: two 1.25 MB app slots
ESP_IMAGE_MAGIC = 0xE9
HW_ID = "phytoplex-a-wroom32d"
DEFAULT_KEY = "~/agrisync-keys/release_k1.pem"
MANIFEST_ORDER = ("fw", "min", "size", "sha256", "seq", "exp", "hw")
SECRET_NAMES = ("DEVICE_HMAC_SECRET", "WIFI_PASSWORD", "DEVICE_API_KEY")
_VERSION = re.compile(r"^\d{1,4}\.\d{1,4}\.\d{1,4}$")
BENCH_MARKS = (b"BENCH FAULT", b"BENCH IMAGE", b"BENCH HOST", b"bench test image",
               b"ctor_abort", b"setup_hang", b"bad_host", b"bad_chunk")
ALLOW_BENCH = "--allow-bench-fault-image"
REPO_ENV = Path(__file__).resolve().parents[3] / ".env"


def read_env_file(path):
    """KEY=VALUE lines of a .env file as a dict. Comments and blanks are skipped."""
    env = {}
    for line in Path(path).read_text().splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        k = k.strip()
        if k.startswith("export "):
            k = k[7:].strip()
        v = v.strip()
        if v[:1] in ("'", '"'):
            end = v.find(v[0], 1)                     # quoted: up to the closing quote, '#' kept
            v = v[1:end] if end > 0 else v[1:]
        else:
            m = re.search(r"\s#", v)                  # unquoted: " # comment" ends the value
            v = (v[:m.start()] if m else v).strip()
        env[k] = v
    return env


# Same rule as scripts/publish_firmware.py secrets_in(): a value of 8+ characters
# found verbatim in the image. Copied, not imported: that module reads .env on import.
def _encodings(value: str):
    """Every form a secret could take inside a binary: text, hex of the text, and, when the
    value is itself hex, its raw bytes, either case, and base64 / urlsafe base64 of them."""
    text = value.encode()
    forms = {text, text.hex().encode(), text.hex().upper().encode(),
             base64.b64encode(text), base64.urlsafe_b64encode(text)}
    try:
        raw = binascii.unhexlify(value) if len(value) % 2 == 0 else b""
    except (binascii.Error, ValueError):
        raw = b""
    if raw:
        forms |= {raw, value.lower().encode(), value.upper().encode(),
                  base64.b64encode(raw), base64.urlsafe_b64encode(raw)}
    out = set(forms)
    for f in forms:                                   # unpadded base64 too
        if f.endswith(b"="):
            out.add(f.rstrip(b"="))
    return out


def secrets_in(data: bytes, env):
    found = []
    for name in SECRET_NAMES:
        value = env.get(name, "")
        if len(value) >= 8 and any(f in data for f in _encodings(value)):
            found.append(name)
    return found


def bench_marks(data: bytes):
    """The bench banners and fault names in the image, in BENCH_MARKS order."""
    return [m.decode() for m in BENCH_MARKS if m in data]


def version_in(data: bytes, version: str) -> bool:
    """True when the image holds version as a C string of its own (FIRMWARE_VERSION)."""
    return re.search(rb"(?<![0-9A-Za-z._-])" + re.escape(version.encode()) + rb"\0", data) is not None


def check_image(data: bytes, env, version=None, allow_bench=False):
    problems = []
    marks = bench_marks(data)
    if marks and not allow_bench:
        problems.append("a bench image (" + ", ".join(marks) + "): never for the field. Build the field "
                        f"image with -e esp32dev, or give {ALLOW_BENCH} for a deliberate bench fault image")
    if version is not None and not version_in(data, version):
        problems.append(f"FIRMWARE_VERSION {version} is not in the image: --version must be the version it "
                        "was built with (FW_VERSION)")
    if not data or data[0] != ESP_IMAGE_MAGIC:
        problems.append("not an ESP32 app image (first byte is not 0xE9)")
    if len(data) + SIG_BYTES > SLOT_BYTES:
        problems.append(f"{len(data)} bytes plus the {SIG_BYTES}-byte signature does not fit "
                        f"the {SLOT_BYTES}-byte update slot")
    leaked = secrets_in(data, env)
    if leaked:
        problems.append("contains " + ", ".join(leaked) + ": rebuild with the secret empty")
    return problems


def load_private_key(path):
    key = serialization.load_pem_private_key(Path(path).expanduser().read_bytes(), password=None)
    if not isinstance(key, ec.EllipticCurvePrivateKey) or key.curve.name != "secp256r1":
        raise SystemExit("sign_release: the key must be an ECDSA P-256 private key")
    return key


def image_trailer(key, image: bytes) -> bytes:
    der = key.sign(image, ec.ECDSA(hashes.SHA256()))
    return der + bytes(SIG_BYTES - len(der))


def raw_sig_hex(key, body: bytes) -> str:
    r, s = decode_dss_signature(key.sign(body, ec.ECDSA(hashes.SHA256())))
    return f"{r:064x}{s:064x}"


def manifest_body(fw, min_ver, size, sha, seq, exp, hw=HW_ID) -> str:
    values = {"fw": fw, "min": min_ver, "size": size, "sha256": sha, "seq": seq, "exp": exp, "hw": hw}
    return ";".join(f"{k}={values[k]}" for k in MANIFEST_ORDER)


def _flip(sig_hex):
    return sig_hex[:-1] + ("0" if sig_hex[-1] != "0" else "1")


def make_vectors(key, body, sig_hex, signed):
    r, s = int(sig_hex[:64], 16), int(sig_hex[64:], 16)
    pub = key.public_key().public_bytes(serialization.Encoding.X962,
                                        serialization.PublicFormat.UncompressedPoint)
    vec = lambda id_, b, sig, ok, why: {"id": id_, "kind": "sign", "description": why,
                                        "body": b, "sig_hex": sig, "expect": ok}
    return {
        "pub_point_hex": pub.hex(),
        "vectors": [
            vec("manifest-valid", body, sig_hex, True, "the signed manifest body, raw r||s"),
            vec("manifest-der-rejected", body, encode_dss_signature(r, s).hex(), False,
                "a valid signature re-encoded as DER"),
            vec("manifest-upper-case-rejected", body, sig_hex.upper(), False, "upper-case hex"),
            vec("manifest-wrong-length-rejected", body, sig_hex[:126], False, "126 hex characters"),
            vec("manifest-flipped-byte", body, _flip(sig_hex), False, "last nibble changed"),
            vec("manifest-tampered-body", body.replace("seq=", "seq=9", 1), sig_hex, False,
                "body changed after signing"),
        ],
        "image": {"size": len(signed), "sha256": hashlib.sha256(signed).hexdigest(),
                  "trailer_hex": signed[-SIG_BYTES:].hex()},
    }


def build_parser():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("image", type=Path, help="firmware.bin built WITHOUT secrets")
    ap.add_argument("--version", required=True, help="e.g. 1.7.1")
    ap.add_argument("--min", required=True, dest="min_ver", help="lowest version allowed to update")
    ap.add_argument("--seq", required=True, type=int, help="manifest sequence (> 0, rises each release)")
    ap.add_argument("--expires-days", type=float, default=14)
    ap.add_argument("--key", default=DEFAULT_KEY, help=f"release private key PEM (default {DEFAULT_KEY})")
    ap.add_argument("--out", type=Path, default=Path("dist"))
    ap.add_argument("--hw", default=HW_ID)
    ap.add_argument("--env", type=Path, default=None,
                    help="the .env whose secrets must not be in the image (default: the repo .env)")
    ap.add_argument("--no-env-check", action="store_true",
                    help="skip the secret check entirely (loud WARNING; for a box with no .env)")
    ap.add_argument(ALLOW_BENCH, dest="allow_bench", action="store_true",
                    help="sign a bench fault image anyway (loud WARNING naming the fault; T19 R6 only)")
    ap.add_argument("--vectors", type=Path, help="also write test vectors (JSON) here")
    ap.add_argument("--now", type=int, help=argparse.SUPPRESS)
    return ap


def main(argv=None):
    args = build_parser().parse_args(argv)
    for v in (args.version, args.min_ver):
        if not _VERSION.match(v):
            print(f"sign_release: {v!r} is not a version like 1.7.1", file=sys.stderr)
            return 2
    if args.seq < 1:
        print("sign_release: --seq must be 1 or more", file=sys.stderr)
        return 2
    data = args.image.read_bytes()
    if args.no_env_check:
        print("sign_release: WARNING: --no-env-check given, the image was NOT checked for "
              "secrets from the .env", file=sys.stderr)
        env = {}
    else:
        env_path = args.env if args.env is not None else REPO_ENV
        if not env_path.is_file():
            print(f"sign_release: refused: the secret-check .env {env_path} does not exist "
                  "(give --env PATH, or --no-env-check to skip the check)", file=sys.stderr)
            return 1
        try:
            env = read_env_file(env_path)
        except (OSError, UnicodeDecodeError) as e:
            print(f"sign_release: refused: cannot read the secret-check .env {env_path}: "
                  f"{type(e).__name__}", file=sys.stderr)
            return 1
        if not any(len(env.get(n, "")) >= 8 for n in SECRET_NAMES):
            print(f"sign_release: refused: {env_path} defines none of {', '.join(SECRET_NAMES)}, "
                  "so the check would find nothing", file=sys.stderr)
            return 1
    problems = check_image(data, env, args.version, args.allow_bench)
    if problems:
        print("sign_release: refused:\n  - " + "\n  - ".join(problems), file=sys.stderr)
        return 1
    marks = bench_marks(data)
    if marks:
        print("sign_release: " + "*" * 72 + "\nsign_release: WARNING: signing a BENCH FAULT image ("
              + ", ".join(marks) + f") as {args.version} because {ALLOW_BENCH} was given. It must "
              "never reach a field box except as a deliberate T19 R6 force-offer.\nsign_release: "
              + "*" * 72, file=sys.stderr)
    key = load_private_key(args.key)
    signed = data + image_trailer(key, data)
    now = args.now if args.now is not None else int(time.time())
    exp = now + int(args.expires_days * 86400)
    body = manifest_body(args.version, args.min_ver, len(signed), hashlib.sha256(signed).hexdigest(),
                         args.seq, exp, args.hw)
    sig = raw_sig_hex(key, body.encode())
    args.out.mkdir(parents=True, exist_ok=True)
    (args.out / f"firmware-{args.version}.signed.bin").write_bytes(signed)
    (args.out / f"manifest-{args.version}.txt").write_text(f"{body}\n{sig}\n")
    if args.vectors:
        args.vectors.write_text(json.dumps(make_vectors(key, body, sig, signed), indent=2) + "\n")
    print(f"signed {args.version}: {len(signed)} bytes, seq {args.seq}, expires {exp}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
