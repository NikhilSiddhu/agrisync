/*
 * power.h - battery/panel calibration, resting voltage and staged load shedding.
 *
 * Pure logic apart from pcalLoad/pcalSave (NVS "ps17", key "pcal", same Preferences
 * pattern as settings.h). Host test: test/power_host_test.cpp. Include
 * test/arduino_shim.h first on a computer.
 *
 * Raw input is ADS1115 mV x 6 (Task 9). calMv() applies the desk-calibration gain.
 *
 * Decisions where the plan was silent:
 *   - PowerCal is stored as one string "<batt_permille>,<panel_permille>" (1000 = gain 1.0).
 *     A missing store, or a side that is not a plain integer, falls back to 1.0 for that side
 *     (a wrong field count falls back for both); a number outside 800..1200 clamps.
 *   - pcalFromTwoPoints() fits gain = (meterA + meterB) / (rawA + rawB) and refuses (false,
 *     gain untouched) when a raw is 0 or the gain is outside 0.8..1.2. Task 13's `K` calls it.
 *   - RestRing::push takes (mv, takenMs, lastTxMs, txSeen). txSeen is the armed flag the
 *     millis-wrap rule demands (0 is never "never"). A reading is excluded when
 *     txSeen && (uint32_t)(takenMs - lastTxMs) < 60000. Excluded readings are dropped, not stored.
 *   - restingMv(last10, n) is the median of the first min(n,10) values given (callers pass the
 *     already filtered ring). Even count: mean of the two middle values, rounded down.
 *     n == 0 returns 0, which means "unknown": powerState() then holds prev.
 *   - RestRing drops readings outside 9000..16000 mV (0 = dead ADS) like tx-excluded ones;
 *     see powerStateUnknown() for what happens when nothing valid arrives.
 *   - A ring that holds no accepted reading returns 0 (unknown); once it has any it keeps
 *     its old readings while new ones are excluded.
 *   - State 3 has no modem flag in BoxSettings (settings.h is not ours), so powerApply sets
 *     upload_s = POWER_UPLOAD_NEVER (0xFFFF) and powerModemOff(state) says the same thing.
 *   - Thresholds used are the settings' shed1..3, each raised to its hard floor
 *     (11800/11600/11300); the order s1>s2>s3 is settings.h's job. A threshold is entered
 *     when rest < threshold; a state is left upward only at rest >= threshold + 200.
 *   - powerApply only slows the schedule (max of the input and the state's period) and
 *     never speeds it up. It also writes the floored thresholds into `effective`.
 */
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "settings.h"

static const uint16_t POWER_FLOOR1_MV = 11800, POWER_FLOOR2_MV = 11600, POWER_FLOOR3_MV = 11300;
static const uint16_t POWER_UPLOAD_NEVER = 0xFFFF;
static const uint32_t POWER_TX_QUIET_MS = 60000;
static const uint8_t REST_RING_N = 10;
static const uint16_t POWER_PLAUSIBLE_MIN_MV = 9000, POWER_PLAUSIBLE_MAX_MV = 16000;
static const uint32_t POWER_UNKNOWN_LIMIT_MS = 6u * 3600u * 1000u;

struct PowerCal { float battGain = 1.0f, panelGain = 1.0f; };

inline float pcalClampGain(float g) {
  if (g != g) return 1.0f;
  if (g < 0.8f) return 0.8f;
  if (g > 1.2f) return 1.2f;
  return g;
}

inline uint16_t calMv(uint16_t rawMv, float gain) {
  float v = (float)rawMv * pcalClampGain(gain) + 0.5f;
  return v >= 65535.0f ? 65535 : (uint16_t)v;
}

inline bool pcalFromTwoPoints(uint16_t rawA, uint16_t meterA, uint16_t rawB, uint16_t meterB, float &gain) {
  if (rawA == 0 || rawB == 0) return false;
  float g = ((float)meterA + (float)meterB) / ((float)rawA + (float)rawB);
  if (!(g >= 0.8f - 1e-6f && g <= 1.2f + 1e-6f)) return false;
  gain = pcalClampGain(g);
  return true;
}

namespace power_detail {
inline bool parsePermille(const char *s, size_t n, float &g) {
  char t[20];
  if (n < 1 || n >= sizeof t) return false;
  memcpy(t, s, n); t[n] = 0;
  long long v;
  if (!settingsInt(t, v) || v < 0) return false;
  g = pcalClampGain((float)v / 1000.0f);
  return true;
}
}  // namespace power_detail

inline void pcalParse(const char *s, PowerCal &out) {
  out = PowerCal();
  const char *c = strchr(s, ',');
  if (!c || strchr(c + 1, ',')) return;
  float g;
  if (power_detail::parsePermille(s, (size_t)(c - s), g)) out.battGain = g;
  if (power_detail::parsePermille(c + 1, strlen(c + 1), g)) out.panelGain = g;
}

inline void pcalLoad(PowerCal &out) {
  out = PowerCal();
  Preferences p;
  if (!p.begin("ps17", true)) return;
  String s = p.getString("pcal", "");
  p.end();
  if (s.length() > 0 && s.length() <= 24) pcalParse(s.c_str(), out);
}

inline bool pcalSave(const PowerCal &c) {
  char buf[32];
  snprintf(buf, sizeof buf, "%d,%d", (int)lroundf(pcalClampGain(c.battGain) * 1000.0f),
           (int)lroundf(pcalClampGain(c.panelGain) * 1000.0f));
  Preferences p;
  if (!p.begin("ps17", false)) return false;
  bool ok = p.putString("pcal", buf) != 0;
  p.end();
  return ok;
}

/* Median of the first min(n,10) values; even count: mean of the middle pair, rounded down. 0 when n == 0. */
inline uint16_t restingMv(const uint16_t *last10, uint8_t n) {
  if (!last10 || n == 0) return 0;
  if (n > REST_RING_N) n = REST_RING_N;
  uint16_t a[REST_RING_N];
  for (uint8_t i = 0; i < n; i++) {
    uint16_t v = last10[i];
    uint8_t j = i;
    while (j > 0 && a[j - 1] > v) { a[j] = a[j - 1]; j--; }
    a[j] = v;
  }
  if (n & 1) return a[n / 2];
  return (uint16_t)(((uint32_t)a[n / 2 - 1] + a[n / 2]) / 2);
}

struct RestRing {
  uint16_t mv[REST_RING_N] = {0};
  uint8_t n = 0, head = 0;
  void push(uint16_t v, uint32_t takenMs, uint32_t lastTxMs, bool txSeen) {
    if (v < POWER_PLAUSIBLE_MIN_MV || v > POWER_PLAUSIBLE_MAX_MV) return;  // dead ADS (0) or garbage
    if (txSeen && (uint32_t)(takenMs - lastTxMs) < POWER_TX_QUIET_MS) return;
    mv[head] = v;
    head = (uint8_t)((head + 1) % REST_RING_N);
    if (n < REST_RING_N) n++;
  }
  uint8_t count() const { return n; }
  uint16_t resting() const { return restingMv(mv, n); }  // order is irrelevant to a median
};

namespace power_detail {
inline uint16_t thr(uint8_t state, const BoxSettings &s) {  // threshold for entering `state` (1..3)
  uint16_t v = state == 1 ? s.shed1_mv : state == 2 ? s.shed2_mv : s.shed3_mv;
  uint16_t f = state == 1 ? POWER_FLOOR1_MV : state == 2 ? POWER_FLOOR2_MV : POWER_FLOOR3_MV;
  return v < f ? f : v;
}
}  // namespace power_detail

inline uint8_t powerState(uint16_t restMv, uint8_t prev, const BoxSettings &s) {
  if (prev > 3) prev = 3;
  if (restMv == 0) return prev;  // unknown: hold
  uint8_t raw = restMv < power_detail::thr(3, s) ? 3 : restMv < power_detail::thr(2, s) ? 2 : restMv < power_detail::thr(1, s) ? 1 : 0;
  if (raw >= prev) return raw;  // dropping (or same) is immediate
  uint8_t st = prev;
  while (st > 0 && restMv >= (uint32_t)power_detail::thr(st, s) + (uint32_t)SHED_HYSTERESIS_MV) st--;
  return st;
}

/* No valid resting value (every reading implausible or none yet). Task 13 passes
   (uint32_t)(nowMs - lastValidRestingMs), so this is millis-wrap-safe. Holds prev until
   6 h unknown, then max(prev, 1): camera off, hourly upload, modem and data kept, so a dead
   ADS can neither hide a dying battery under the heaviest load nor cut the data. */
inline uint8_t powerStateUnknown(uint8_t prev, uint32_t unknownMs) {
  if (prev > 3) prev = 3;
  return (unknownMs >= POWER_UNKNOWN_LIMIT_MS && prev < 1) ? 1 : prev;
}

inline bool powerModemOff(uint8_t state) { return state >= 3; }

inline void powerApply(uint8_t state, const BoxSettings &in, BoxSettings &effective) {
  effective = in;
  effective.shed1_mv = power_detail::thr(1, in);
  effective.shed2_mv = power_detail::thr(2, in);
  effective.shed3_mv = power_detail::thr(3, in);
  auto slower = [](uint16_t &v, uint16_t period) { if (v < period) v = period; };
  if (state >= 1) { slower(effective.upload_s, 3600); effective.cam_n = 0; }
  if (state == 2) { slower(effective.interval_s, 900); slower(effective.upload_s, 10800); }
  if (state >= 3) { slower(effective.interval_s, 1800); effective.upload_s = POWER_UPLOAD_NEVER; }
}
