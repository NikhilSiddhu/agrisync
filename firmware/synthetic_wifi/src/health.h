#pragma once
/*
 * health.h - pure sensor logic for Task 9. No Arduino includes; host test:
 * test/health_host_test.cpp. sensors.h is the thin hardware glue on top.
 *
 * Contents: the per-sensor health state machine and recovery ladder, plausible(),
 * median3, the rain-plate mapping, the rain-gauge pulse debounce and the SHT45
 * heater policy.
 *
 * Time: every uint32_t nowMs comparison is (uint32_t)(now - then) >= period, so it
 * survives the 49.7-day millis() wrap. Nothing here stores "then + period", and
 * "never happened" is a bool, not 0. The one value that must outlive a wrap
 * (sht_heater_s_ago: a dry spell can last weeks) is accumulated in 64-bit from
 * tick() deltas; it is exact as long as tick() runs at least once per 49 days
 * (it runs every sample).
 *
 * Decisions where the plan was silent:
 *  - plausible(K_TEMP) jump rule: |v - last| <= max(2.0, 5.0 * dt / 300000) degrees,
 *    i.e. 5 C per 5 min scaled linearly with dt, but never tighter than 2 C so a
 *    60 s sample interval or a retry right after a recovery step is not rejected for
 *    ordinary noise. last = NAN (no previous good value) skips the jump check, and so
 *    does the caller whenever the sensor is not S_OK (a sensor coming back from
 *    recovery, or after a gap past the 49.7-day wrap, takes its first value on range alone).
 *  - The same temperature rule is used for air (BME280, SHT45), canopy and soil
 *    (DS18B20): soil moves slower than air, so the shared rule is only looser there, never
 *    wrongly strict. SKY (MLX object temp) and the other kinds are range-only.
 *  - healthOnResult(): a failing probe of an ABSENT sensor stays ABSENT (fails not counted,
 *    no recovery); a DEAD sensor stays DEAD and returns R_GIVEUP. The returned RStep is only
 *    an instruction when h.st is S_SUSPECT or S_RECOVERING; otherwise it is R_GIVEUP
 *    ("nothing to do"). h.step is the step last handed out (R_RECONFIG while healthy).
 *  - Ladder: fail 2 -> SUSPECT + R_RECONFIG; fail 3 -> RECOVERING + R_SOFTRESET; fail 4 ->
 *    R_BUSCLEAR; fail 5 -> R_POWERCYCLE; fail 6 (the sample after the power cycle) -> DEAD.
 *  - A Health that was never probed (Health{} or probed == false) is due for a probe at once.
 *  - SHT heater: RH >= hr must hold on every reading for hm minutes; a reading below hr, or
 *    a NaN (failed) reading, restarts the clock. After a pulse the clock restarts, so the
 *    next pulse needs another full hm of continuous high RH. Pulse = command 0x39.
 *  - Rain plate: the raindrop module's AO pin falls with wetness, so raw RAIN_DRY_RAW maps to 0
 *    and RAIN_WET_RAW to 1 (mean of the 4 samples, clamped). The two constants are bench
 *    estimates for a 3.3 V 12-bit read: calibrate on the desk.
 */
#include <math.h>
#include <stdint.h>
#include <string.h>

#ifndef IRAM_ATTR
#define IRAM_ATTR
#endif

static const int32_t HEALTH_NO_INT = INT32_MIN;      // same value as READING_NO_INT in record.h
static const uint32_t HEALTH_REPROBE_MS = 3600000UL; // ABSENT / DEAD reprobe period

enum SState { S_ABSENT, S_OK, S_SUSPECT, S_RECOVERING, S_DEAD };
enum RStep { R_RECONFIG, R_SOFTRESET, R_BUSCLEAR, R_POWERCYCLE, R_GIVEUP };
enum Kind { K_TEMP, K_RH, K_PRESS, K_SKY, K_MV };

struct Health {
  SState st = S_ABSENT;
  uint8_t fails = 0;               // consecutive failures (counted only for a sensor that has been OK)
  RStep step = R_RECONFIG;         // recovery step last handed out
  uint32_t lastProbeMs = 0;        // last healthOnResult call; valid only when probed
  uint32_t lastGoodMs = 0;         // last success; valid only when st was ever S_OK
  float last = NAN;                // last good value; set by the caller
  bool probed = false;
};

inline bool plausible(Kind k, float v, float last, uint32_t dtMs) {
  if (!isfinite(v)) return false;
  switch (k) {
    case K_TEMP: {
      if (v < -20.0f || v > 60.0f) return false;
      if (isfinite(last)) {
        float allowed = 5.0f * (float)dtMs / 300000.0f;
        if (allowed < 2.0f) allowed = 2.0f;
        if (fabsf(v - last) > allowed) return false;
      }
      return true;
    }
    case K_RH:    return v >= 0.0f && v <= 100.5f;
    case K_PRESS: return v >= 850.0f && v <= 1100.0f;
    case K_SKY:   return v >= -60.0f && v <= 60.0f;
    case K_MV:    return v >= 0.0f && v <= 4096.0f;
  }
  return false;
}

/* Wrap-safe "still inside dur ms of then". */
inline bool withinMs(uint32_t now, uint32_t then, uint32_t dur) { return (uint32_t)(now - then) < dur; }

/* ADS1115 at 0 V reads a few LSB negative (1 LSB = 0.125 mV at +-4.096 V). -10..0 mV is
 * noise and becomes 0; anything below -10 mV is left alone so plausible() rejects it. */
inline float adsCleanMv(float mv) { return (mv >= -10.0f && mv < 0.0f) ? 0.0f : mv; }

/* Feed one probe/read result. Returns the recovery step to perform now (see header comment). */
inline RStep healthOnResult(Health &h, bool ok, uint32_t nowMs) {
  h.probed = true;
  h.lastProbeMs = nowMs;
  if (ok) {
    h.st = S_OK; h.fails = 0; h.step = R_RECONFIG; h.lastGoodMs = nowMs;
    return R_GIVEUP;
  }
  switch (h.st) {
    case S_ABSENT: return R_GIVEUP;
    case S_DEAD:   h.step = R_GIVEUP; return R_GIVEUP;
    case S_OK:
      if (h.fails < 255) h.fails++;
      if (h.fails < 2) return R_GIVEUP;
      h.st = S_SUSPECT; h.step = R_RECONFIG;
      return h.step;
    case S_SUSPECT:
      if (h.fails < 255) h.fails++;
      h.st = S_RECOVERING; h.step = R_SOFTRESET;
      return h.step;
    case S_RECOVERING:
      if (h.fails < 255) h.fails++;
      if (h.step == R_POWERCYCLE) { h.st = S_DEAD; h.step = R_GIVEUP; return R_GIVEUP; }
      h.step = (RStep)(h.step + 1);
      return h.step;
  }
  return R_GIVEUP;
}

inline bool healthShouldReprobe(const Health &h, uint32_t nowMs) {
  if (h.st != S_ABSENT && h.st != S_DEAD) return false;
  if (!h.probed) return true;
  return (uint32_t)(nowMs - h.lastProbeMs) >= HEALTH_REPROBE_MS;
}

inline const char *healthName(SState s) {
  switch (s) {
    case S_ABSENT: return "absent";
    case S_OK: return "ok";
    case S_SUSPECT: return "suspect";
    case S_RECOVERING: return "recovering";
    case S_DEAD: return "dead";
  }
  return "absent";
}

/* sens{} name: "guarded" (driver skipped by the 12b block hook) wins; "heating" qualifies only an OK sensor. */
inline const char *sensName(SState st, bool heating, bool guarded) {
  if (guarded) return "guarded";
  if (st == S_OK && heating) return "heating";
  return healthName(st);
}

/* The glue skipped a BUSCLEAR/POWERCYCLE (already ran this sample): give the step back so the
 * next failure hands it out again instead of burning a rung of the ladder. */
inline void healthUnconsume(Health &h) {
  if (h.step == R_BUSCLEAR || h.step == R_POWERCYCLE) h.step = (RStep)(h.step - 1);
}

/* Boot-time init of one channel. The block hook is asked first: a blocked driver gets no init
 * (no bus traffic), is flagged guarded and leaves its Health untouched. Otherwise the crumb is
 * dropped before every init attempt (so a crash-looping init is attributable), one retry after
 * pause(), and the result is fed to the health layer. */
template <typename Block, typename Crumb, typename Init, typename Pause>
inline bool bootChannel(Health &h, bool &guarded, uint8_t sub, uint32_t nowMs,
                        Block block, Crumb crumb, Init init, Pause pause) {
  guarded = block(sub);
  if (guarded) return false;
  crumb(sub);
  bool ok = init();
  if (!ok) { pause(); crumb(sub); ok = init(); }
  healthOnResult(h, ok, nowMs);
  return ok;
}

// ---------------------------------------------------------------- DS18B20 ROM pinning
/* Canopy = first probe ever discovered, soil = second; pinned by ROM so a dead probe never
 * promotes the other one into its role. Persisted in NVS ps17/ds_rom as a 17-byte blob. */
struct DsPins {
  bool hasCanopy = false, hasSoil = false;
  uint8_t canopy[8] = {0}, soil[8] = {0};
  void clear() { hasCanopy = hasSoil = false; memset(canopy, 0, 8); memset(soil, 0, 8); }
};
struct DsMatch { int canopy = -1, soil = -1; bool changed = false; };   // indices into the scanned list

/* Accepted limitation: with a canopy-only pin, a replacement canopy probe that appears while the
 * old one is dead is adopted as soil. dsRomReset() (desk serial command) is the fix. */
inline DsMatch dsAssign(DsPins &p, const uint8_t (*roms)[8], int n) {
  DsMatch m;
  for (int i = 0; i < n; i++) {
    if (p.hasCanopy && m.canopy < 0 && !memcmp(roms[i], p.canopy, 8)) m.canopy = i;
    else if (p.hasSoil && m.soil < 0 && !memcmp(roms[i], p.soil, 8)) m.soil = i;
  }
  if (n >= 1 && !p.hasCanopy && !p.hasSoil) {          // first discovery
    memcpy(p.canopy, roms[0], 8); p.hasCanopy = true; m.canopy = 0; m.changed = true;
    if (n >= 2) { memcpy(p.soil, roms[1], 8); p.hasSoil = true; m.soil = 1; }
    return m;
  }
  if (p.hasCanopy && !p.hasSoil) {                      // a second probe appears later
    for (int i = 0; i < n; i++)
      if (i != m.canopy) { memcpy(p.soil, roms[i], 8); p.hasSoil = true; m.soil = i; m.changed = true; break; }
  }
  return m;
}

static const size_t DS_PINS_BLOB = 17;                  // flags byte (1=canopy, 2=soil) + 8 + 8
inline void dsPinsPack(const DsPins &p, uint8_t out[DS_PINS_BLOB]) {
  out[0] = (uint8_t)((p.hasCanopy ? 1 : 0) | (p.hasSoil ? 2 : 0));
  memcpy(out + 1, p.canopy, 8); memcpy(out + 9, p.soil, 8);
}
inline bool dsPinsUnpack(DsPins &p, const uint8_t *in, size_t len) {
  if (!in || len != DS_PINS_BLOB || in[0] > 3) return false;
  p.hasCanopy = in[0] & 1; p.hasSoil = in[0] & 2;
  memcpy(p.canopy, in + 1, 8); memcpy(p.soil, in + 9, 8);
  return true;
}

template <typename T> inline T median3(T a, T b, T c) {
  if (a > b) { T t = a; a = b; b = t; }
  if (b > c) { T t = b; b = c; c = t; }
  if (a > b) { T t = a; a = b; b = t; }
  return b;
}

// ---------------------------------------------------------------- rain plate
static const int RAIN_DRY_RAW = 3600;
static const int RAIN_WET_RAW = 1500;

/* 4 raw 12-bit samples -> 0 (dry) .. 1 (wet). NAN if any sample is outside 0..4095. */
inline float rainWetFromRaw(const int raw[4]) {
  long sum = 0;
  for (int i = 0; i < 4; i++) {
    if (raw[i] < 0 || raw[i] > 4095) return NAN;
    sum += raw[i];
  }
  float mean = (float)sum / 4.0f;
  float w = ((float)RAIN_DRY_RAW - mean) / (float)(RAIN_DRY_RAW - RAIN_WET_RAW);
  if (w < 0.0f) w = 0.0f;
  if (w > 1.0f) w = 1.0f;
  return w;
}

// ---------------------------------------------------------------- rain gauge
/* Debounced pulse counter. onEdge() runs in the ISR; value() in the sampler. */
struct PulseCounter {
  volatile uint32_t count = 0;
  volatile uint32_t lastMs = 0;
  volatile bool seen = false;       // armed flag: false until the first tip
  void IRAM_ATTR onEdge(uint32_t nowMs) {
    if (seen && (uint32_t)(nowMs - lastMs) < 200) return;
    seen = true; lastMs = nowMs; count = count + 1;
  }
  /* The cumulative tip count since boot, or HEALTH_NO_INT (null) until the first tip. */
  int32_t value() const {
    uint32_t c = count;
    return seen ? (int32_t)(c > 0x7FFFFFFFu ? 0x7FFFFFFF : c) : HEALTH_NO_INT;
  }
};

// ---------------------------------------------------------------- SHT45 heater
struct ShtHeater {
  static const uint32_t HEATING_FLAG_MS = 120000;   // readings this soon after a pulse are "heating"
  bool humid = false;               // RH has been >= hr since humidSinceMs
  uint32_t humidSinceMs = 0;
  bool pulsed = false;
  uint64_t agoMs = 0;               // ms since the last pulse (64-bit: outlives millis() wraps)
  bool ticked = false;
  uint32_t lastTickMs = 0;

  void tick(uint32_t nowMs) {
    if (ticked && pulsed) agoMs += (uint32_t)(nowMs - lastTickMs);
    ticked = true; lastTickMs = nowMs;
  }
  /* Call once per sample with the SHT45 RH. True means: pulse the heater (0x39) now. */
  bool update(float rh, uint8_t hr, uint8_t hm, uint32_t nowMs) {
    tick(nowMs);
    if (!isfinite(rh) || rh < (float)hr) { humid = false; return false; }
    if (!humid) { humid = true; humidSinceMs = nowMs; }
    if ((uint32_t)(nowMs - humidSinceMs) >= (uint32_t)hm * 60000UL) {
      pulsed = true; agoMs = 0; humidSinceMs = nowMs;
      return true;
    }
    return false;
  }
  bool heating(uint32_t nowMs) { tick(nowMs); return pulsed && agoMs < HEATING_FLAG_MS; }
  /* sht_heater_s_ago: whole seconds since the last pulse, HEALTH_NO_INT (null) before the first. */
  int32_t sAgo(uint32_t nowMs) {
    tick(nowMs);
    if (!pulsed) return HEALTH_NO_INT;
    uint64_t s = agoMs / 1000;
    return s > 0x7FFFFFFFu ? 0x7FFFFFFF : (int32_t)s;
  }
};
