#!/usr/bin/env bash
# Build and run every test/*_host_test.cpp on this computer.
#   firmware/synthetic_wifi/test/run_all.sh [name-substring]
# Host tests link Homebrew mbedtls@3 (NOT the default 4.x, whose API differs
# from the mbedTLS bundled with ESP-IDF 5.5) and openssl@3.
set -u
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/.." && pwd)"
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

echo
echo "suites passed: $pass, failed: $fail"
[ "$fail" -eq 0 ] || { printf 'failed: %s\n' "${failed[@]}"; exit 1; }
