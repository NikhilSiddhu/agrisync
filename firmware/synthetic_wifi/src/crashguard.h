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
 * brownout, deepsleep, external (the TPL5010's reset) and other never count. A task hang is caught first by
 * the 60 s TWDT, which is a `watchdog` reset and does count; the TPL5010 only fires when that fails. A crash record that is re-reported on later boots
 * (crashlog keeps it until the Pi acks) arrives on a boot whose reset is NOT panic|watchdog, so it is
 * never counted twice: a crash counts once, on the boot that follows it.
 * stage/sub are the dead boot's OWN breadcrumb (crashBootStage()/crashBootSub(), 0 = unknown -> G_NONE),
 * not the carried unacked record's.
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
 * up_s at its end (the caller reads it from its RTC heartbeat, 0 when unknown; capped at 25 h so a
 * garbage value cannot push the clock around) plus 1 s, so a loop of zero-uptime boots still moves the
 * clock. Now = accumS + this boot's up_s (guardBlocks' nowUpS). Comparisons are modular uint32 differences.
 * A guard whose end is more than 24 h ahead of now (corrupt or hostile state) counts as expired and is
 * cleared, and ring entries from the future are dropped, on load and at every boot: nothing can hold a
 * subsystem off for longer than 24 h.
 * Power cuts: RTC is lost, so the previous boot's uptime is unknown. guardTick() (the sampler loop calls
 * it) checkpoints accumS + up to NVS at most once per hour of uptime while a guard runs or a crash is
 * inside the 6 h window. A boot that restores from NVS adds one checkpoint interval (GUARD_CKPT_S), the
 * most uptime a cut can lose, so uptime is never under-counted: a guard is held for at most 24 h of
 * real uptime (and a little less per power cut), never longer.
 * up_s comes from esp_timer_get_time() (64-bit, monotonic, thread-safe, no shared state), so hooks may be
 * called from either task. The only mutable state is g_cg, written at boot (guardBegin) and by the
 * sampler's guardTick (one word, nvsS); everything else reads it.
 *
 * PERSISTENCE. 42-byte blob: magic "CG17", ring, n, active, untilUpS, accumS, nvsS, CRC32. It lives in
 * RTC_NOINIT (g_guardRtc), rewritten on every boot, and is mirrored to NVS ps17/cg (hex) only when the
 * guard changes (arm, re-arm, clear), or the ring changes and the last NVS write is over an hour of
 * accumulated uptime old (or never), or on the guardTick checkpoint: a 100-boot crash loop at the core is a
 * handful of writes. RTC survives panic and watchdog resets; NVS only matters across power cuts. At boot:
 * RTC if magic, CRC and ranges are valid, else NVS, else empty.
 *
 * TASK 13 WIRING. guardBegin(prevBootUpS) once at boot after crashBegin(); sensorsSetBlockHook(guardBlockHook);
 * camRun checks guardCamBlocked(); the payload's crash.guard is guardToJson(crashObject) (name or null);
 * the guarded sensor reports sens.<x>="guarded" through sensors.h; the sampler loop calls guardTick().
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
#include <esp_timer.h>
#define GUARD_RTC RTC_NOINIT_ATTR
inline uint64_t guardMonoUs() { return (uint64_t)esp_timer_get_time(); }   // since boot, 64-bit, thread-safe
#else
#define GUARD_RTC
static uint64_t g_guardMonoUs = 0;                                          // host fake: the test sets it
inline uint64_t guardMonoUs() { return g_guardMonoUs; }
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
static const uint32_t GUARD_PREV_MAX_S = 25 * 3600u;   // a boot's reported uptime is capped here
static const uint32_t GUARD_CKPT_S = 3600u;            // NVS checkpoint interval; also the bonus on an NVS restore

struct CrashGuard {
  uint8_t ring[GUARD_RING];        // counted crashes, oldest first, [0..n)
  uint32_t ringUpS[GUARD_RING];    // accumS at each crash
  uint8_t n;
  Guardable active;                // G_NONE, or the guarded one (remembered 6 h past expiry for the re-arm)
  uint32_t untilUpS;               // accumulated-uptime second the guard ends
  uint32_t accumS;                 // accumulated uptime at the start of this boot
  uint32_t nvsS;                   // accumulated uptime at the last NVS write (0 = never)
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

/* A guard is on only while its end is 1..24 h ahead of now: past, or further than 24 h ahead (corrupt), is expired. */
inline bool guardExpired(const CrashGuard &g, uint32_t now) { return (uint32_t)(g.untilUpS - now - 1u) >= GUARD_HOLD_S; }

inline bool guardIsCrashReset(const char *r) { return r && (!strcmp(r, "panic") || !strcmp(r, "watchdog")); }

/* Clear a guard that ends more than 24 h ahead and drop ring entries from the future. */
inline void guardSanitise(CrashGuard &g) {
  if (g.n > GUARD_RING) g.n = 0;
  if (g.active != G_NONE && (int32_t)(g.untilUpS - g.accumS) > (int32_t)GUARD_HOLD_S) { g.active = G_NONE; g.untilUpS = 0; }
  uint8_t k = 0;
  for (uint8_t i = 0; i < g.n; i++) {
    if ((int32_t)(g.accumS - g.ringUpS[i]) < 0) continue;
    g.ring[k] = g.ring[i]; g.ringUpS[k] = g.ringUpS[i]; k++;
  }
  g.n = k;
}

/* One boot. `prevBootUpS` = the previous boot's up_s at its end (0 if unknown). */
inline void guardOnBoot(CrashGuard &g, const char *reset, uint8_t stage, uint8_t sub, uint32_t prevBootUpS) {
  if (prevBootUpS > GUARD_PREV_MAX_S) prevBootUpS = GUARD_PREV_MAX_S;
  g.accumS += prevBootUpS + 1;
  guardSanitise(g);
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

// ---- persistence: blob = magic, n, active, ring[4], ringUpS[4], until, accum, nvsS, crc32 ----
static const uint32_t GUARD_MAGIC = 0x43473137u;   // "CG17"
static const size_t GUARD_BLOB = 42;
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
  guardPut32(p + 26, g.untilUpS); guardPut32(p + 30, g.accumS); guardPut32(p + 34, g.nvsS);
  guardPut32(p + 38, guardCrc32(p, 38));
  return o;
}

inline bool guardUnpack(const uint8_t *p, CrashGuard &out) {
  if (guardGet32(p) != GUARD_MAGIC || guardGet32(p + 38) != guardCrc32(p, 38)) return false;
  if (p[4] > GUARD_RING || p[5] > GUARD_MAX_ID) return false;
  for (int i = 0; i < GUARD_RING; i++) if (p[6 + i] > GUARD_MAX_ID) return false;
  guardInit(out);
  out.n = p[4]; out.active = (Guardable)p[5];
  memcpy(out.ring, p + 6, GUARD_RING);
  for (int i = 0; i < GUARD_RING; i++) out.ringUpS[i] = guardGet32(p + 10 + 4 * i);
  out.untilUpS = guardGet32(p + 26); out.accumS = guardGet32(p + 30); out.nvsS = guardGet32(p + 34);
  guardSanitise(out);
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

/* RTC if valid, else the NVS mirror (plus one checkpoint interval: what a cut can have lost), else empty. */
inline bool guardLoad(CrashGuard &out) {   // true when it came from NVS (the caller must write the bonus back)
  if (guardUnpack(g_guardRtc, out)) return false;
  if (guardNvsRead(out)) { out.accumS += GUARD_CKPT_S; guardSanitise(out); return true; }
  guardInit(out);
  return false;
}

inline void guardSaveRtc(const CrashGuard &g) { GuardBlob b = guardPack(g); memcpy(g_guardRtc, b.b, GUARD_BLOB); }

/* The NVS mirror. False when NVS refused the write. */
inline bool guardSaveNvs(const CrashGuard &g) {
  GuardBlob b = guardPack(g);
  char hex[GUARD_BLOB * 2 + 1];
  for (size_t i = 0; i < GUARD_BLOB; i++) snprintf(hex + i * 2, 3, "%02x", b.b[i]);
  Preferences p;
  if (!p.begin("ps17", false)) return false;
  bool ok = p.putString("cg", hex) != 0;
  p.end();
  return ok;
}

/* RTC always; NVS too. False when NVS refused the write (RTC still holds the state). */
inline bool guardSave(const CrashGuard &g) { guardSaveRtc(g); return guardSaveNvs(g); }

/* This boot's up_s: 64-bit, monotonic, no state. */
inline uint32_t guardUpS() { return (uint32_t)(guardMonoUs() / 1000000ull); }

static uint32_t g_guardLastCkptUp = 0;   // up_s of the last checkpoint this boot (sampler task only)

/* Cold start / test hook: empty state, RTC blob invalid. */
inline void guardBootReset() {
  guardInit(g_cg);
  memset(g_guardRtc, 0, sizeof g_guardRtc);
  g_guardLastCkptUp = 0;
}

/* Once per boot, after crashBegin(). prevBootUpS: the previous boot's up_s at its end (0 if unknown). */
inline void guardBegin(uint32_t prevBootUpS) {
  bool fromNvs = guardLoad(g_cg);
  CrashGuard before = g_cg;
  guardOnBoot(g_cg, crashReason(), crashBootStage(), crashBootSub(), prevBootUpS);
  bool guardChanged = before.active != g_cg.active || before.untilUpS != g_cg.untilUpS;
  bool ringChanged = before.n != g_cg.n || memcmp(before.ring, g_cg.ring, sizeof before.ring) != 0 ||
                     memcmp(before.ringUpS, g_cg.ringUpS, sizeof before.ringUpS) != 0;
  bool nvs = guardChanged || fromNvs || (ringChanged && (g_cg.nvsS == 0 || (uint32_t)(g_cg.accumS - g_cg.nvsS) >= GUARD_CKPT_S));
  if (nvs) g_cg.nvsS = g_cg.accumS;
  guardSaveRtc(g_cg);
  if (nvs) guardSaveNvs(g_cg);
  g_guardLastCkptUp = 0;
}

/* Sampler loop, any rate. While a guard runs or a crash is inside the 6 h window, checkpoint the
 * accumulated uptime to NVS at most once per hour of uptime (what a power cut would otherwise lose). */
inline void guardTick() {
  uint32_t up = guardUpS();
  if ((uint32_t)(up - g_guardLastCkptUp) < GUARD_CKPT_S) return;
  g_guardLastCkptUp = up;
  uint32_t now = g_cg.accumS + up;
  bool need = g_cg.active != G_NONE && !guardExpired(g_cg, now);
  for (uint8_t i = 0; i < g_cg.n && !need; i++) if ((uint32_t)(now - g_cg.ringUpS[i]) < GUARD_WINDOW_S) need = true;
  if (!need) return;
  CrashGuard c = g_cg;
  c.accumS = now; c.nvsS = now;
  g_cg.nvsS = now;
  guardSaveRtc(g_cg);
  guardSaveNvs(c);
}

// ---- hooks and payload ----
inline bool guardBlockHook(uint8_t sub) { return guardBlocks(g_cg, (Guardable)sub, guardUpS()); }   // sensorsSetBlockHook
inline bool guardCamBlocked() { return guardBlockHook((uint8_t)G_CAM); }

/* Name of the subsystem currently blocked, or nullptr. */
inline const char *guardPayloadName() {
  if (g_cg.active == G_NONE || guardExpired(g_cg, g_cg.accumS + guardUpS())) return nullptr;
  return guardName(g_cg.active);
}
inline void guardToJson(JsonObject crash) {
  const char *n = guardPayloadName();
  if (n) crash["guard"] = n; else crash["guard"] = nullptr;
}
