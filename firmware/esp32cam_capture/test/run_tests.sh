#!/usr/bin/env bash
# Host tests for Board B capture logic (no Arduino, no ESP toolchain).
#   firmware/esp32cam_capture/test/run_tests.sh
set -eu
here="$(cd "$(dirname "$0")" && pwd)"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -g \
  -fsanitize=address,undefined -fno-sanitize-recover=undefined \
  -I"$here/../src" "$here/capture_host_test.cpp" -o "$out/capture_host_test"
"$out/capture_host_test"
