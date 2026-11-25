#pragma once
/*
 * crashguard.h - crash-loop guard (1.7, Task 12b, gap G2).
 *
 * A deterministic crash in one subsystem (the camera relay, one sensor driver) on a box that cannot be
 * recabled would loop for ever: the image is already marked valid, so rollback does not help, and each
 * loop costs a modem boot. This disables that ONE subsystem for 24 h and then lets it try again.
 *
 * PURE (host-tested, test/crashguard_host_test.cpp): stageToGuard, guardOnBoot, guardBlocks, guardName,
 * the blob pack / unpack (magic + CRC), guardLoad / guardSave (RTC, then the NVS mirror).
 * Include test/arduino_shim.h and crashlog.h first on a computer.
 *
 * Guardable: guard_ids.h already owns `enum Guardable` (GD_BME=2 .. GD_RAIN=7, shared with sensors.h's
 * sub-codes), so G_NONE=0, G_CAM=1 and G_SENS_* are constants of that type, static_assert-matched to
 * the GD_ values. Never guardable: G_NONE, i.e. the sampler core, queue, comms and OTA (any stage but 7,
 * and stage 2 without a sensor sub-code 2..7).
 *
 * WHAT COUNTS. Only THIS boot's reset string, panic or watchdog (crashReason(), the payload's top-level
 * `reset`). ota (first boot of a new image), software (planned, and the trial's rollback restart), poweron,
 * brownout, deepsleep, external and other never count. A crash record that is re-reported on later boots
 * (crashlog keeps it until the Pi acks) arrives on a boot whose reset is NOT panic|watchdog, so it is
 * never counted twice: a crash counts once, on the boot that follows it.
 * Caveat for Task 13: stage/sub come from crashInfo(); a watchdog reset while an older record is still
 * unacked reports the OLDER record's stage (crashDecide keeps it). See the report.
 *
 * ARMING. Every counted crash (including G_NONE ones) is pushed on a 4-entry ring, oldest first. The guard
 * arms for one Guardable when the THREE most recent counted crashes are all that Guardable and the oldest
 * of the three is under 6 h old ("all with the same breadcrumb stage", GAPS G2). A crash at another stage
 * or in the core in between breaks the streak. Arming empties the ring. Arming while another guard is
 * still running replaces it (one slot).
 *
 * EXPIRY AND RE-ARM. The guard blocks for 24 h. After that nothing blocks, but `active` is remembered for
 * 6 h (GUARD_REARM_S): the next counted crash at that same Guardable inside that window re-arms for 24 h
 * at once (ONE crash, not three: the retry failed). A crash at the same stage later than 6 h after expiry
 * is an ordinary crash and needs three again, so one random crash a week later cannot switch the camera
 * off. A crash during the guard (it should not happen) neither extends nor re-arms it.
 *
 * CLOCK. Each boot restarts up_s at 0 and the wall clock is not synced at boot, so neither serves.
 * The state carries `accumS`, accumulated UPTIME in seconds: every boot adds the previous boot's
 * up_s at its end (the caller reads it from its RTC heartbeat, 0 when unknown) plus 1 s, so a loop of
 * zero-uptime boots still moves the clock. Now = accumS + this boot's up_s (guardBlocks' nowUpS). All
 * comparisons are modular uint32 differences, so the 2^32 s wrap is harmless. Uptime is the honest
 * measure for a crash loop (boots seconds apart). Time with the power off is not counted, so after a
 * power cut the windows stretch (the safe direction); a boot whose state came from NVS may be missing
 * the last boot's uptime for the same reason.
 *
 * PERSISTENCE. 38-byte blob: magic "CG17", ring, n, active, untilUpS, accumS, CRC32. It lives in
 * RTC_NOINIT (g_guardRtc) and is mirrored to NVS ps17/cg (hex) on every change (guardSave, once per
 * boot). At boot: RTC if magic and CRC and ranges are valid, else NVS, else empty.
 *
 * TASK 13 WIRING. guardBegin(prevBootUpS) once at boot after crashBegin(); sensorsSetBlockHook(guardBlockHook);
 * camRun checks guardCamBlocked(); the payload's crash.guard is guardToJson(crashObject) (name or null);
 * the guarded sensor reports sens.<x>="guarded" through sensors.h. guardUpS() is this boot's up_s,
 * robust to the 49-day millis wrap provided it is called at least every ~49 days (the hooks do).
 */
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <ArduinoJson.h>

#include "guard_ids.h"
#include "crashlog.h"
#if __has_include(<Preferences.h>)
#include <Preferences.h>
#endif

#ifdef ARDUINO
#include <esp_attr.h>
#define GUARD_RTC RTC_NOINIT_ATTR
#else
#define GUARD_RTC
#endif

constexpr Guardable G_NONE = (Guardable)0;
constexpr Guardable G_CAM = (Guardable)1;
constexpr Guardable G_SENS_BME = GD_BME;
constexpr Guardable G_SENS_SHT = GD_SHT;
constexpr Guardable G_SENS_ADS = GD_ADS;
constexpr Guardable G_SENS_MLX = GD_MLX;
constexpr Guardable G_SENS_DS = GD_DS;
constexpr Guardable G_SENS_RAIN = GD_RAIN;
static_assert(G_SENS_BME == 2 && G_SENS_SHT == 3 && G_SENS_ADS == 4 && G_SENS_MLX == 5 && G_SENS_DS == 6 && G_SENS_RAIN == 7,
              "Guardable values are the sensors.h sub-codes");

static const uint32_t GUARD_WINDOW_S = 6 * 3600u;
static const uint32_t GUARD_HOLD_S = 24 * 3600u;
static const uint32_t GUARD_REARM_S = 6 * 3600u;
static const uint8_t GUARD_RING = 4;
static const uint8_t GUARD_NEED = 3;
static const uint8_t GUARD_MAX_ID = 7;

struct CrashGuard {
  uint8_t ring[GUARD_RING];        // counted crashes, oldest first, [0..n)
  uint32_t ringUpS[GUARD_RING];    // accumS at each crash
  uint8_t n;
  Guardable active;                // G_NONE, or the guarded one (remembered 6 h past expiry for the re-arm)
  uint32_t untilUpS;               // accumulated-uptime second the guard ends
  uint32_t accumS;                 // accumulated uptime at the start of this boot
};

inline void guardInit(CrashGuard &g) { memset(&g, 0, sizeof g); }

inline Guardable stageToGuard(uint8_t stage, uint8_t sub) {
  if (stage == STG_CAM) return G_CAM;
  if (stage == STG_SAMPLE && sub >= GD_BME && sub <= GD_RAIN) return (Guardable)sub;
  return G_NONE;
}

inline const char *guardName(Guardable g) {
  switch ((uint8_t)g) {
    case 1: return "cam";
    case 2: return "bme";
    case 3: return "sht";
    case 4: return "ads";
    case 5: return "mlx";
    case 6: return "ds";
    case 7: return "rain";
    default: return nullptr;
  }
}

inline bool guardExpired(const CrashGuard &g, uint32_t now) { return (int32_t)(now - g.untilUpS) >= 0; }

inline bool guardIsCrashReset(const char *r) { return r && (!strcmp(r, "panic") || !strcmp(r, "watchdog")); }

/* One boot. `prevBootUpS` = the previous boot's up_s at its end (0 if unknown). */
inline void guardOnBoot(CrashGuard &g, const char *reset, uint8_t stage, uint8_t sub, uint32_t prevBootUpS) {
  g.accumS += prevBootUpS + 1;
  uint32_t now = g.accumS;
  if (g.active != G_NONE && guardExpired(g, now) && (uint32_t)(now - g.untilUpS) >= GUARD_REARM_S) {
    g.active = G_NONE; g.untilUpS = 0;                 // re-arm window over
  }
  if (!guardIsCrashReset(reset)) return;
  Guardable gd = stageToGuard(stage, sub);
  if (g.n == GUARD_RING) {
    memmove(g.ring, g.ring + 1, GUARD_RING - 1);
    memmove(g.ringUpS, g.ringUpS + 1, (GUARD_RING - 1) * sizeof g.ringUpS[0]);
    g.n--;
  }
  g.ring[g.n] = (uint8_t)gd; g.ringUpS[g.n] = now; g.n++;
  if (gd == G_NONE) return;
  if (g.active == gd) {
    if (!guardExpired(g, now)) return;                 // crashed under the guard: no extension
    g.untilUpS = now + GUARD_HOLD_S; g.n = 0;          // retry failed inside the window: re-arm on ONE crash
    return;
  }
  if (g.n < GUARD_NEED) return;
  for (uint8_t i = g.n - GUARD_NEED; i < g.n; i++) if (g.ring[i] != (uint8_t)gd) return;
  if ((uint32_t)(now - g.ringUpS[g.n - GUARD_NEED]) >= GUARD_WINDOW_S) return;
  g.active = gd; g.untilUpS = now + GUARD_HOLD_S; g.n = 0;
}

/* nowUpS = this boot's up_s; the guard's own clock adds the uptime of earlier boots. */
inline bool guardBlocks(const CrashGuard &g, Guardable who, uint32_t nowUpS) {
  return who != G_NONE && g.active == who && !guardExpired(g, g.accumS + nowUpS);
}

// ---- persistence: blob = magic, n, active, ring[4], ringUpS[4], until, accum, crc32 ----
static const uint32_t GUARD_MAGIC = 0x43473137u;   // "CG17"
static const size_t GUARD_BLOB = 38;
struct GuardBlob { uint8_t b[GUARD_BLOB]; };

inline uint32_t guardCrc32(const uint8_t *p, size_t n) {
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < n; i++) { c ^= p[i]; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u))); }
  return ~c;
}
inline void guardPut32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
inline uint32_t guardGet32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

inline GuardBlob guardPack(const CrashGuard &g) {
  GuardBlob o; memset(&o, 0, sizeof o);
  uint8_t *p = o.b;
  guardPut32(p, GUARD_MAGIC); p[4] = g.n; p[5] = (uint8_t)g.active;
  memcpy(p + 6, g.ring, GUARD_RING);
  for (int i = 0; i < GUARD_RING; i++) guardPut32(p + 10 + 4 * i, g.ringUpS[i]);
  guardPut32(p + 26, g.untilUpS); guardPut32(p + 30, g.accumS);
  guardPut32(p + 34, guardCrc32(p, 34));
  return o;
}

inline bool guardUnpack(const uint8_t *p, CrashGuard &out) {
  if (guardGet32(p) != GUARD_MAGIC || guardGet32(p + 34) != guardCrc32(p, 34)) return false;
  if (p[4] > GUARD_RING || p[5] > GUARD_MAX_ID) return false;
  for (int i = 0; i < GUARD_RING; i++) if (p[6 + i] > GUARD_MAX_ID) return false;
  guardInit(out);
  out.n = p[4]; out.active = (Guardable)p[5];
  memcpy(out.ring, p + 6, GUARD_RING);
  for (int i = 0; i < GUARD_RING; i++) out.ringUpS[i] = guardGet32(p + 10 + 4 * i);
  out.untilUpS = guardGet32(p + 26); out.accumS = guardGet32(p + 30);
  return true;
}

GUARD_RTC static uint8_t g_guardRtc[GUARD_BLOB];
static CrashGuard g_cg;

inline bool guardNvsRead(CrashGuard &out) {
  Preferences p;
  if (!p.begin("ps17", true)) return false;
  String s = p.getString("cg", "");
  p.end();
  if (s.length() != GUARD_BLOB * 2) return false;
  uint8_t b[GUARD_BLOB];
  for (size_t i = 0; i < GUARD_BLOB; i++) {
    unsigned v = 0;
    for (int k = 0; k < 2; k++) {
      char c = s[(unsigned)(i * 2 + k)];
      unsigned d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : 16;
      if (d > 15) return false;
      v = v * 16 + d;
    }
    b[i] = (uint8_t)v;
  }
  return guardUnpack(b, out);
}

/* RTC if valid, else the NVS mirror, else empty. */
inline void guardLoad(CrashGuard &out) {
  if (guardUnpack(g_guardRtc, out)) return;
  if (guardNvsRead(out)) return;
  guardInit(out);
}

/* RTC always; NVS mirror too. False when NVS refused the write (RTC still holds the state). */
inline bool guardSave(const CrashGuard &g) {
  GuardBlob b = guardPack(g);
  memcpy(g_guardRtc, b.b, GUARD_BLOB);
  char hex[GUARD_BLOB * 2 + 1];
  for (size_t i = 0; i < GUARD_BLOB; i++) snprintf(hex + i * 2, 3, "%02x", b.b[i]);
  Preferences p;
  if (!p.begin("ps17", false)) return false;
  bool ok = p.putString("cg", hex) != 0;
  p.end();
  return ok;
}

// ---- this boot's up_s: accumulates millis deltas as u32, so the 49-day millis wrap is harmless ----
static uint32_t g_guardLastMs = 0;
static uint64_t g_guardUpMs = 0;
inline uint32_t guardUpS() {
  uint32_t m = (uint32_t)millis();
  g_guardUpMs += (uint32_t)(m - g_guardLastMs);
  g_guardLastMs = m;
  return (uint32_t)(g_guardUpMs / 1000u);
}

/* Test hook and cold start: empty state, RTC blob invalid, clock anchored now. */
inline void guardBootReset() {
  guardInit(g_cg);
  memset(g_guardRtc, 0, sizeof g_guardRtc);
  g_guardUpMs = 0; g_guardLastMs = (uint32_t)millis();
}

/* Once per boot, after crashBegin(). prevBootUpS: the previous boot's up_s at its end (0 if unknown). */
inline void guardBegin(uint32_t prevBootUpS) {
  guardLoad(g_cg);
  bool crashed = crashPending();
  guardOnBoot(g_cg, crashReason(), crashed ? crashInfo().stage : 0, crashed ? crashInfo().sub : 0, prevBootUpS);
  guardSave(g_cg);
  g_guardUpMs = 0; g_guardLastMs = (uint32_t)millis();
}

// ---- hooks and payload ----
inline bool guardBlockHook(uint8_t sub) { return guardBlocks(g_cg, (Guardable)sub, guardUpS()); }   // sensorsSetBlockHook
inline bool guardCamBlocked() { return guardBlockHook((uint8_t)G_CAM); }

/* Name of the subsystem currently blocked, or nullptr. */
inline const char *guardPayloadName() {
  uint32_t up = guardUpS();
  if (g_cg.active == G_NONE || guardExpired(g_cg, g_cg.accumS + up)) return nullptr;
  return guardName(g_cg.active);
}
inline void guardToJson(JsonObject crash) {
  const char *n = guardPayloadName();
  if (n) crash["guard"] = n; else crash["guard"] = nullptr;
}
