#!/usr/bin/env bash
# Sign a TEST release with the local OTA k1 and stage it `canary` for the sim device.
# Needs scripts/sign_release.py and scripts/release.py (Task 7); until then it exits 3.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
if [ ! -f scripts/sign_release.py ] || [ ! -f scripts/release.py ]; then
  echo "publish_test_release: lands with Task 7 (scripts/sign_release.py and scripts/release.py are not here yet)" >&2
  exit 3
fi
LOCAL=$ROOT/.local
DEVICE=${1:-sim-01}
OUT=$LOCAL/release
PY=$ROOT/.venv/bin/python
mkdir -p "$OUT"
"$PY" tools/local/keys.py ensure --root "$LOCAL" --device "$DEVICE" >/dev/null
# A fake ESP32 app image (0xE9 magic + filler): TEST ONLY, never flashed anywhere.
"$PY" -I -c 'import os,sys;open(sys.argv[1],"wb").write(b"\xe9"+os.urandom(9000))' "$OUT/test-image.bin"
# sign_release.py refuses a key inside the repo; .local/ is git-ignored but inside it, so say so explicitly
# only if the script offers a test override (see its --help).
"$PY" scripts/sign_release.py --image "$OUT/test-image.bin" --fw 1.7.1 --min 1.7.0 --seq 1 --expires-days 30 \
  --key "$LOCAL/secrets/ota-k1.pem" --out "$OUT/signed"
"$PY" scripts/release.py stage --stage canary --device "$DEVICE" "$OUT/signed"
echo "staged a TEST release canary for $DEVICE (see scripts/release.py --help if the flags differ)"
