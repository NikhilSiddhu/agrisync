#pragma once
/*
 * simshim.h - the box simulator's Arduino layer. It is test/arduino_shim.h (the same fake
 * LittleFS, NVS and OTA slots the host tests use) with two changes the simulator needs:
 *   millis()  returns uint32_t, so it wraps at 2^32 ms exactly as the board's does;
 *   upMs()    the 64-bit uptime (esp_timer on the board).
 * g_millis stays the 64-bit uptime that arduino_shim.h keeps; only the view of it is narrowed.
 * sim/Arduino.h, LittleFS.h and Preferences.h include this file, so the real headers'
 * __has_include(<Preferences.h>) / <LittleFS.h> checks find a shim and take their board paths.
 * ARDUINO is deliberately NOT defined: crashlog.h then takes its host paths.
 */
#include <stdint.h>

#include <algorithm>
#include <string>

#define millis shim_millis_orig
#include "arduino_shim.h"
#undef millis

inline uint32_t millis() { return (uint32_t)g_millis; }
static uint64_t g_bootMs0 = 0;                 // g_millis at this boot's start
inline uint64_t upMs() { return (uint64_t)g_millis - g_bootMs0; }

struct SimEsp {
  uint32_t getFreeHeap() { return 180000; }
  uint32_t getMinFreeHeap() { return 150000; }
};
static SimEsp ESP;
