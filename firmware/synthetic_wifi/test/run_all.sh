#!/usr/bin/env bash
# Build and run every test/*_host_test.cpp on this computer.
#   firmware/synthetic_wifi/test/run_all.sh [name-substring]
# Host tests link Homebrew mbedtls@3 (NOT the default 4.x, whose API differs
# from the mbedTLS bundled with ESP-IDF 5.5) and openssl@3.
set -u
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/.." && pwd)"
# No stale bytecode: python never writes it here (-B, and the variable for anything it starts),
# and any left from an older run is cleared so a deleted .py cannot be served from its .pyc.
export PYTHONDONTWRITEBYTECODE=1
find "$root/tools" "$here" -name __pycache__ -type d -prune -exec rm -rf {} + 2>/dev/null
MBED="$(brew --prefix mbedtls@3)"
SSL="$(brew --prefix openssl@3)"
[ -d "$MBED/include" ] || { echo "mbedtls@3 not found: brew install mbedtls@3" >&2; exit 2; }
[ -d "$SSL/include" ]  || { echo "openssl@3 not found: brew install openssl@3" >&2; exit 2; }

# Shared protocol vectors (read only; owned by the Pi server, Rootstock). The
# vector tests FAIL, never skip, when this directory is missing.
export PROTOCOL_DIR="${PROTOCOL_DIR:-/Users/nikhilsiddhu/Project/worktrees/rootstock-2/protocol/1.7}"
# ArduinoJson comes from the PlatformIO libdeps copy (not vendored into git).
AJ="$root/.pio/libdeps/esp32dev/ArduinoJson/src"
[ -f "$AJ/ArduinoJson.h" ] || { echo "ArduinoJson not found at $AJ: cd $root && pio pkg install" >&2; exit 2; }

# Board A and Board B share one wire format: the two photolink.h must be byte-identical, and the camera
# receive cap (photoreceiver.h) must stay tied to the link's 60000-char photo body limit (link17.h).
drift=0
if ! cmp -s "$root/src/photolink.h" "$root/../esp32cam_capture/src/photolink.h"; then
  echo "DRIFT: synthetic_wifi/src/photolink.h differs from esp32cam_capture/src/photolink.h"; drift=1; fi
if ! grep -q 'if (len > 60000) return MODEM_ETOOBIG' "$root/src/link17.h" || ! grep -q 'define PHOTORX_B64_MAX *60000u' "$root/src/photoreceiver.h"; then
  echo "DRIFT: link17.h photo limit (60000) and photoreceiver.h PHOTORX_B64_MAX disagree"; drift=1; fi

out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT
filter="${1:-}"
pass=0; fail=0; failed=()

for src in "$here"/*_host_test.cpp; do
  name="$(basename "$src" .cpp)"
  [ -n "$filter" ] && [[ "$name" != *"$filter"* ]] && continue
  echo "=== $name"
  if ! ${CXX:-c++} -std=c++17 -Wall -fsanitize=address,undefined -fno-sanitize-recover=undefined -g \
      -I "$root/src" -I "$here" -isystem "$AJ" -I "$MBED/include" -I "$SSL/include" \
      "$src" -o "$out/$name" \
      -L "$MBED/lib" -L "$SSL/lib" -lmbedcrypto -lmbedtls -lmbedx509 -lcrypto; then
    echo "BUILD FAILED: $name"; fail=$((fail+1)); failed+=("$name"); continue
  fi
  if "$out/$name"; then pass=$((pass+1)); else
    echo "TEST FAILED: $name"; fail=$((fail+1)); failed+=("$name"); fi
done

# Build-time settings and bench fault images (tools/build_env.py): its unit tests, and the static
# proof that a default build carries no fault code. Skipped by a name filter, like the suites.
if [ -z "$filter" ] || [[ "build_env fault_guard glue sign_release keys" == *"$filter"* ]]; then
  echo "=== build_env (python -I -B)"
  if python3 -I -B "$root/tools/test_build_env.py"; then pass=$((pass+1)); else
    echo "TEST FAILED: build_env"; fail=$((fail+1)); failed+=("build_env"); fi
  echo "=== fault_guard (python -I -B)"
  if python3 -I -B "$here/fault_guard_check.py"; then pass=$((pass+1)); else
    echo "TEST FAILED: fault_guard"; fail=$((fail+1)); failed+=("fault_guard"); fi
  # main.cpp glue (call sites into the tested logic, and LINK_HOST per build), each check mutant-proven.
  echo "=== glue (python -I -B)"
  if python3 -I -B "$here/glue_check.py"; then pass=$((pass+1)); else
    echo "TEST FAILED: glue"; fail=$((fail+1)); failed+=("glue"); fi
  # sign_release.py refuses bench images and a wrong --version (needs cryptography: python3 if it has it,
  # else Rootstock's venv, read only). FAILS, never skips, when neither has it.
  echo "=== sign_release (python -I -B)"
  spy=python3
  python3 -I -c 'import cryptography' 2>/dev/null || spy="${SIGN_PY:-${PROTOCOL_DIR%/protocol/1.7}/.venv/bin/python}"
  if "$spy" -I -B "$root/tools/test_sign_release.py"; then pass=$((pass+1)); else
    echo "TEST FAILED: sign_release ($spy)"; fail=$((fail+1)); failed+=("sign_release"); fi
  # keys.py: TEST/FIELD header markers and gen's public PEMs (same python as sign_release).
  echo "=== keys (python -I -B)"
  if "$spy" -I -B "$root/tools/test_keys.py"; then pass=$((pass+1)); else
    echo "TEST FAILED: keys ($spy)"; fail=$((fail+1)); failed+=("keys"); fi
  # mac_check.sh pre/post gate (pytest, cryptography and esp_idf_nvs_partition_gen; set MAC_CHECK_TEST_PY
  # to a python that has them). A python without them fails here: it is never a silent skip.
  echo "=== mac_check (pytest)"
  mpy="${MAC_CHECK_TEST_PY:-$spy}"
  if "$mpy" -I -B -m pytest -q -p no:cacheprovider "$root/tools/test_mac_check.py"; then pass=$((pass+1)); else
    echo "TEST FAILED: mac_check ($mpy; set MAC_CHECK_TEST_PY to a python with pytest, cryptography, esp_idf_nvs_partition_gen)"
    fail=$((fail+1)); failed+=("mac_check"); fi
fi

echo
[ "$drift" -eq 0 ] || { fail=$((fail+1)); failed+=("drift check"); }
echo "suites passed: $pass, failed: $fail"
[ "$fail" -eq 0 ] || { printf 'failed: %s\n' "${failed[@]}"; exit 1; }
