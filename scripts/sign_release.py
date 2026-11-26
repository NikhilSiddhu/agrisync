"""Sign a firmware release. Runs on the Mac only: the OTA private key never goes near the repo or the Pi.

    python3 scripts/sign_release.py --image firmware.bin --elf firmware.elf --fw 1.7.1 --min 1.7.0 \\
        --seq 8 --expires-days 30 --key ~/.agrisync/ota-k1.pem --out release/

Writes into --out: image.bin (the image, byte for byte), manifest.kv, manifest.sig (raw r||s, 128 hex),
firmware.elf and release.json (stage bench). Then `scripts/publish_firmware.py --release release/` on the Pi
installs it. The image is never re-signed or converted here; it carries its own signature.

It refuses an image that fails publish_firmware.check_image, and a key that lives inside the repo
(SIGN_RELEASE_ALLOW_REPO_KEY=1 is the test override; there is no default key path).
"""
import argparse
import hashlib
import json
import os
import shutil
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO))

from scripts import publish_firmware  # noqa: E402
from src import device_link  # noqa: E402
from src.box import kv, ota, registry  # noqa: E402


def key_in_repo(key: Path) -> bool:
    try:
        key.resolve().relative_to(REPO.resolve())
        return True
    except ValueError:
        return False


def sign(image: Path, elf: Path, fw: str, min_fw: str, seq: int, expires_days: int, key: Path, out: Path,
         key_id: str = "k1", now: "float | None" = None) -> dict:
    if key_in_repo(key) and os.getenv("SIGN_RELEASE_ALLOW_REPO_KEY") != "1":
        raise SystemExit(f"sign_release: refused: {key} is inside the repo; keep the OTA key outside it (e.g. ~/.agrisync/)")
    if key_id not in ("k1", "k2"):
        raise SystemExit("sign_release: --key-id must be k1 or k2")
    for label, version in (("--fw", fw), ("--min", min_fw)):
        if device_link.parse_version(version) is None:
            raise SystemExit(f"sign_release: {label} {version!r} is not a version like 1.7.1")
    data = image.read_bytes()
    problems = publish_firmware.check_image(data)
    if problems:
        raise SystemExit("sign_release: refused:\n  - " + "\n  - ".join(problems))
    sha = hashlib.sha256(data).hexdigest()
    expires = int((time.time() if now is None else now) + expires_days * 86400)
    body = kv.encode({"fw": fw, "min": min_fw, "size": len(data), "sha256": sha, "seq": seq, "exp": expires,
                      "hw": registry.manifest_hw()}, registry.manifest_order())
    sig = kv.sign_body(key.read_bytes(), body)
    out.mkdir(parents=True, exist_ok=True)
    (out / "image.bin").write_bytes(data)
    (out / "manifest.kv").write_text(body)
    (out / "manifest.sig").write_text(sig)
    shutil.copyfile(elf, out / "firmware.elf")
    meta = {"fw": fw, "fw_num": ota.fw_num(fw), "sha256": sha, "stage": "bench", "key": key_id, "history": []}
    (out / "release.json").write_text(json.dumps(meta, indent=2, sort_keys=True))
    return {"body": body, "sig": sig, "sha256": sha}


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--image", type=Path, required=True)
    ap.add_argument("--elf", type=Path, required=True)
    ap.add_argument("--fw", required=True)
    ap.add_argument("--min", dest="min_fw", required=True)
    ap.add_argument("--seq", type=int, required=True)
    ap.add_argument("--expires-days", type=int, required=True)
    ap.add_argument("--key", type=Path, required=True)
    ap.add_argument("--key-id", default="k1")
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args(argv)
    got = sign(args.image, args.elf, args.fw, args.min_fw, args.seq, args.expires_days,
               args.key.expanduser(), args.out, args.key_id)
    print(f"signed {args.fw}: sha256 {got['sha256'][:16]}... -> {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
