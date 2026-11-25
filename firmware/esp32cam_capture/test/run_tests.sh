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

# Static check: setup() must release the deep-sleep holds before the flash LED
# is driven and before Serial/camera init (an EN reset keeps them otherwise).
awk '/^void setup\(\)/{f=1} f&&/gpio_deep_sleep_hold_dis/{a=NR} f&&/gpio_hold_dis\(\(gpio_num_t\)PWDN_GPIO_NUM\)/{b=NR}
     f&&/gpio_hold_dis\(\(gpio_num_t\)FLASH_LED_PIN\)/{c=NR} f&&/holdFlashLedLow\(/{d=NR} f&&/Serial\.begin/{e=NR}
     END{ if(a&&b&&c&&d&&e&&a<b&&b<c&&c<d&&d<e){print "ok   setup_releases_gpio_holds_first"} else {print "FAIL setup_releases_gpio_holds_first"; exit 1} }' "$here/../src/main.cpp"
