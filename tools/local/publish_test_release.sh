#!/usr/bin/env bash
# Sign a TEST release with the local OTA k1, install it in the local firmware store and stage it canary.
#   bash tools/local/publish_test_release.sh [fw-version]      (default 1.7.1; min 1.7.0, the smoke box runs 1.7.0)
# Idempotent: the image is a fixed fake (0xE9 + filler), so a second run re-installs the same release.
# TEST ONLY: the image is never flashed anywhere and the key lives in .local/secrets (git-ignored).
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
LOCAL=$ROOT/.local
PY=$ROOT/.venv/bin/python
FW=${1:-1.7.1}
OUT=$LOCAL/release
export FIRMWARE_DIR=${FIRMWARE_DIR:-$LOCAL/firmware}      # the directory the local ingest serves from (up.sh)
export MONGO_URI=${MONGO_URI:-mongodb://127.0.0.1:27018/agrisync_local}
export OTA_ENABLED=1
mkdir -p "$OUT" "$FIRMWARE_DIR"
"$PY" tools/local/keys.py ensure --root "$LOCAL" >/dev/null
"$PY" -I -c 'import sys;open(sys.argv[1],"wb").write(b"\xe9"+bytes((i*7+3)%256 for i in range(9000)));open(sys.argv[2],"wb").write(b"TEST-ONLY fake elf\n")' \
  "$OUT/test-image.bin" "$OUT/test-firmware.elf"
rm -rf "$OUT/signed"
# sign_release refuses a key inside the repo; .local/ is inside it (git-ignored), so the override is set here only.
SIGN_RELEASE_ALLOW_REPO_KEY=1 "$PY" scripts/sign_release.py --image "$OUT/test-image.bin" --elf "$OUT/test-firmware.elf" \
  --fw "$FW" --min 1.7.0 --seq 1 --expires-days 30 --key "$LOCAL/secrets/ota-k1.pem" --pub "$LOCAL/keys/ota-k1.pub.pem" --key-id k1 --out "$OUT/signed"
"$PY" scripts/publish_firmware.py --release "$OUT/signed"
SHA=$("$PY" -I -c 'import json,sys;print(json.load(open(sys.argv[1]))["sha256"])' "$OUT/signed/release.json")
"$PY" scripts/release.py stage "$SHA" canary --why "local test release"
echo "staged TEST release $FW ($SHA) canary in $FIRMWARE_DIR"
