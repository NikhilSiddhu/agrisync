#!/usr/bin/env python3
"""Build the TEST releases the e2e OTA scenarios use, into DIST (all signed with scratch TEST keys).

  mkdist.py --tools DIR --keys DIR --out DIST

  1.7.1  good image, good manifest (k1), seq 1
  1.7.2  a valid manifest (k1, right size and sha) over an image whose 512-byte trailer was signed by
         the OTHER key (k2): the box must refuse it with fail:sig
  1.7.3  good again, seq 3 (the release a box takes after a bad one)

Each image carries its own version as a C string, which sign_release.py requires.
"""
import argparse
import hashlib
import importlib.util
import os
import sys
from pathlib import Path


def load_sign(tools):
    spec = importlib.util.spec_from_file_location("sign_release", Path(tools) / "sign_release.py")
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tools", required=True)
    ap.add_argument("--keys", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--now", type=int, default=1794974400)
    a = ap.parse_args()
    sr = load_sign(a.tools)
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    k1 = sr.load_private_key(Path(a.keys) / "release_k1.pem")
    k2 = sr.load_private_key(Path(a.keys) / "release_k2.pem")
    exp = a.now + 400 * 86400
    for ver, seq, signer in (("1.7.1", 1, k1), ("1.7.2", 2, k2), ("1.7.3", 3, k1)):
        img = b"\xe9" + os.urandom(9000) + b"\0" + ver.encode() + b"\0" + os.urandom(64)
        signed = img + sr.image_trailer(signer, img)
        body = sr.manifest_body(ver, "1.7.0", len(signed), hashlib.sha256(signed).hexdigest(), seq, exp)
        (out / f"firmware-{ver}.signed.bin").write_bytes(signed)
        (out / f"manifest-{ver}.txt").write_text(f"{body}\n{sr.raw_sig_hex(k1, body.encode())}\n")
        print(f"{ver}: {len(signed)} bytes, seq {seq}, image trailer by {'k1' if signer is k1 else 'k2'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
