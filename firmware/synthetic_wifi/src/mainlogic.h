#pragma once
/*
 * The pure decisions behind main.cpp (Task 13). No Arduino, no RTOS: main.cpp
 * owns the pins, tasks and RTC_NOINIT placement, and asks these functions.
 *
 *   Loads            camera (Board B, PIN_CAM_EN) and modem are never powered together (G3)
 *   Deadline         wrap-safe periodic timers: (uint32_t)(now - last) >= period, plus armed (G1)
 *   BrownoutRtc/BootGate  the modem waits at boot until the battery is above the shedding
 *                    floor; after a brownout floor + 0.4 V; two brownouts within an hour
 *                    hold the modem off 60 min (G4)
 *   HeartbeatRtc     up_s of this boot kept in RTC_NOINIT with magic + CRC, so the next
 *                    boot knows how long the last one ran (crash guard, brownout window)
 *   commsNextDelayMs upload pacing and failure backoff (never a tight loop)
 *   otaWindowOpen    updates only 09:00-16:00 IST, battery >= 12.4 V, queue < 100
 *   provSeqSeed      PROV_SEQ0 seeds the seq counter only on a box with no stored seq_hi
 *   resetStringValid the reset-reason contract strings
 *   mlGetPath        the signed GET path: &device=<id> appended last, inside the signed bytes
 *   mlPhotoQuery     the photo POST query; mlGetRetry: one retry after a dated 401
 *   mlLinkVerdict    what an HTTP result says about the link (trialLinkUp feed)
 */
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdio>

// ------------------------------------------------------------------ CRC32
inline uint32_t mlCrc32(const void *data, size_t n) {
  const uint8_t *p = static_cast<const uint8_t *>(data);
  uint32_t c = 0xFFFFFFFFu;
  while (n--) {
    c ^= *p++;
    for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
  }
  return ~c;
}

// ------------------------------------------------------------------ Loads (G3)
struct Loads {
  bool cam = false;
  bool modem = false;
};
// The one decision (plan.md G3): never both.
inline bool loadsAllowed(bool cam, bool modem) { return !(cam && modem); }
inline bool loadsCamOn(Loads &l) { if (!loadsAllowed(true, l.modem)) return false; l.cam = true; return true; }
inline void loadsCamOff(Loads &l) { l.cam = false; }
inline bool loadsModemOn(Loads &l) { if (!loadsAllowed(l.cam, true)) return false; l.modem = true; return true; }
inline void loadsModemOff(Loads &l) { l.modem = false; }

// ------------------------------------------------------------------ Deadline (G1)
struct Deadline {
  uint32_t last = 0;
  bool armed = false;
};
inline bool deadlineDue(const Deadline &d, uint32_t now, uint32_t period) {
  return !d.armed || (uint32_t)(now - d.last) >= period;
}
inline void deadlineMark(Deadline &d, uint32_t now) { d.last = now; d.armed = true; }

// ------------------------------------------------------------------ boot gate (G4)
static const uint32_t ML_BROWNOUT_MAGIC = 0xB0A7C0DEu;
static const uint32_t ML_BROWNOUT_WINDOW_S = 3600;
static const uint16_t ML_BROWNOUT_LIFT_MV = 400;
static const uint32_t ML_BROWNOUT_HOLD_MS = 60u * 60u * 1000u;
static const uint32_t ML_UNKNOWN_MS = 6u * 3600u * 1000u;   // == POWER_UNKNOWN_LIMIT_MS

struct BrownoutRtc {          // lives in RTC_NOINIT
  uint32_t magic;
  uint32_t count;             // brownouts in the current window
  uint32_t ageS;              // seconds since the first of them (summed over boots)
  uint32_t crc;
};
inline void brownoutSeal(BrownoutRtc &r) { r.magic = ML_BROWNOUT_MAGIC; r.crc = mlCrc32(&r, offsetof(BrownoutRtc, crc)); }
inline bool brownoutValid(const BrownoutRtc &r) {
  return r.magic == ML_BROWNOUT_MAGIC && r.crc == mlCrc32(&r, offsetof(BrownoutRtc, crc));
}

struct BootGate {
  uint16_t gateMv = 0;        // the resting battery must be above this
  uint32_t holdMs = 0;        // and the boot at least this old
  bool open = false;          // latched once both hold
};

// At boot. prevBootUpS: how long the previous boot ran (the heartbeat; 0 if unknown).
// floorMv: the power-state-3 threshold (the shedding floor).
inline BootGate bootGateBegin(BrownoutRtc &r, bool isBrownout, uint32_t prevBootUpS, uint16_t floorMv) {
  if (!brownoutValid(r)) { r.count = 0; r.ageS = 0; }
  if (r.count) {
    uint64_t a = (uint64_t)r.ageS + prevBootUpS;
    r.ageS = a > UINT32_MAX ? UINT32_MAX : (uint32_t)a;
    if (r.ageS >= ML_BROWNOUT_WINDOW_S) { r.count = 0; r.ageS = 0; }
  }
  if (isBrownout) {
    if (r.count == 0) r.ageS = 0;
    if (r.count < 255) r.count++;
  }
  brownoutSeal(r);
  BootGate g;
  g.gateMv = (uint16_t)(floorMv + (isBrownout ? ML_BROWNOUT_LIFT_MV : 0));
  g.holdMs = r.count >= 2 ? ML_BROWNOUT_HOLD_MS : 0;
  return g;
}

// While running: clears the brownout count once the hour has passed.
inline void brownoutTick(BrownoutRtc &r, uint32_t upS) {
  if (!brownoutValid(r) || r.count == 0) return;
  if ((uint64_t)r.ageS + upS >= ML_BROWNOUT_WINDOW_S) { r.count = 0; r.ageS = 0; brownoutSeal(r); }
}

// restMv: the resting battery (0 = unknown); unknownMs: how long it has been unknown.
inline bool bootGateOpen(BootGate &g, uint16_t restMv, uint32_t sinceBootMs, uint32_t unknownMs) {
  if (g.open) return true;
  if (sinceBootMs < g.holdMs) return false;
  if ((restMv != 0 && restMv > g.gateMv) || (restMv == 0 && unknownMs >= ML_UNKNOWN_MS)) g.open = true;
  return g.open;
}

// ------------------------------------------------------------------ heartbeat
static const uint32_t ML_HB_MAGIC = 0x48B7EA75u;
struct HeartbeatRtc {         // lives in RTC_NOINIT
  uint32_t magic;
  uint32_t upS;
  uint32_t crc;
};
inline void hbWrite(HeartbeatRtc &h, uint32_t upS) {
  h.magic = ML_HB_MAGIC;
  h.upS = upS;
  h.crc = mlCrc32(&h, offsetof(HeartbeatRtc, crc));
}
// The up_s last written, or 0 when the record is not valid (power-on garbage).
inline uint32_t hbRead(const HeartbeatRtc &h) {
  if (h.magic != ML_HB_MAGIC || h.crc != mlCrc32(&h, offsetof(HeartbeatRtc, crc))) return 0;
  return h.upS;
}

// ------------------------------------------------------------------ pacing
// sentOk: the last batch was acked. moreQueued: records are still waiting.
// failStreak: failed cycles in a row (EBIG, unparsed or empty reply, transport, 5xx).
inline uint32_t commsNextDelayMs(bool sentOk, bool moreQueued, uint32_t uploadS, uint32_t failStreak) {
  const uint32_t minMs = 30000;
  uint32_t upMs = uploadS * 1000u;
  if (upMs < minMs) upMs = minMs;
  if (sentOk) return moreQueued ? 5000 : upMs;
  uint32_t sh = failStreak ? failStreak - 1 : 0;
  if (sh > 5) sh = 5;
  uint32_t d = 60000u << sh;
  if (d > upMs) d = upMs;
  return d < minMs ? minMs : d;
}

inline bool restartAllowed(bool trialActive) { return !trialActive; }

// The fs lock waiter keeps checking in while it waits, but not forever: a holder
// stuck for 10 min is a real hang the watchdog should see.
inline bool fsWaitFeed(uint32_t waitedMs) { return waitedMs < 10u * 60u * 1000u; }

inline bool otaWindowOpen(int64_t nowEpoch, bool synced, uint16_t battMv, uint32_t qUnacked) {
  if (!synced || nowEpoch <= 1700000000) return false;
  int64_t local = nowEpoch + 19800;          // IST, UTC+05:30
  int hour = (int)((local % 86400) / 3600);
  return hour >= 9 && hour < 16 && battMv >= 12400 && qUnacked < 100;
}

// The battery reading is unknown: no resting value, none ever accepted, or the
// last accepted one is 6 h old.
inline bool powerUnknown(uint16_t restMv, bool armed, uint32_t lastValidMs, uint32_t nowMs) {
  return restMv == 0 || !armed || (uint32_t)(nowMs - lastValidMs) >= ML_UNKNOWN_MS;
}

inline uint32_t provSeqSeed(bool haveStored, uint32_t stored, uint32_t prov) {
  return haveStored ? stored : prov;
}

inline bool resetStringValid(const char *s) {
  static const char *const ok[] = {"poweron", "brownout", "panic", "watchdog", "software",
                                   "deepsleep", "external", "other", "ota"};
  if (!s) return false;
  for (const char *o : ok) if (!strcmp(s, o)) return true;
  return false;
}

// ------------------------------------------------------------------ the 1.7 link
// Error codes match modemctl.h (main.cpp static_asserts them): nothing was sent.
static const int ML_ELONG = -7;
static const int ML_EARG = -10;

// A device id goes into URLs raw, so only [A-Za-z0-9_-], 1..64 characters.
inline bool mlDeviceIdOk(const char *id) {
  if (!id || !*id) return false;
  size_t n = 0;
  for (const char *p = id; *p; p++, n++) {
    char c = *p;
    bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    if (!ok || n >= 64) return false;
  }
  return true;
}

inline bool mlQuerySafe(const char *s, bool allowSep) {
  for (const char *p = s; *p; p++) {
    char c = *p;
    bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
              c == '-' || c == '.' || (allowSep && (c == '=' || c == '&'));
    if (!ok) return false;
  }
  return true;
}

// Every 1.7 GET: base ("/path" or "/path?q") + "&device=<id>" LAST, inside the signed
// path_and_query. The Pi verifies these exact bytes, so build once and sign/send the same.
// Returns the length, ML_EARG (bad path or device id) or ML_ELONG (does not fit); out "" on error.
inline int mlGetPath(const char *base, const char *deviceId, char *out, size_t cap) {
  if (out && cap) out[0] = 0;
  if (!out || !cap || !base || base[0] != '/' || !mlDeviceIdOk(deviceId)) return ML_EARG;
  const char *sep = strchr(base, '?') ? "&" : "?";
  size_t need = strlen(base) + 1 + 7 + strlen(deviceId);   // sep + "device=" + id
  if (need + 1 > cap) return ML_ELONG;
  strcpy(out, base);
  strcat(out, sep);
  strcat(out, "device=");
  strcat(out, deviceId);
  return (int)need;
}

// The photo query for postPhoto17: "device=<id>&name=<name>&enc=b64" then "&<meta>" (Board B's
// aec/agc/mean/tries/psram) when there is any. Same codes as mlGetPath.
inline int mlPhotoQuery(const char *deviceId, const char *name, const char *meta, char *out, size_t cap) {
  if (out && cap) out[0] = 0;
  if (!out || !cap || !mlDeviceIdOk(deviceId) || !name || !*name || !mlQuerySafe(name, false) ||
      (meta && !mlQuerySafe(meta, true)))
    return ML_EARG;
  bool hasMeta = meta && *meta;
  size_t need = 7 + strlen(deviceId) + 6 + strlen(name) + 8 + (hasMeta ? 1 + strlen(meta) : 0);
  if (need + 1 > cap) return ML_ELONG;
  snprintf(out, cap, "device=%s&name=%s&enc=b64%s%s", deviceId, name, hasMeta ? "&" : "", hasMeta ? meta : "");
  return (int)need;
}

// One GET, retried at most once, and only after a 401 that carried a Date (getSigned17 has
// adopted it, so the retry is signed with the Pi's clock).
template <class Get, class HadDate>
inline int mlGetRetry(Get get, HadDate hadDate) {
  int st = get();
  if (st == 401 && hadDate()) st = get();
  return st;
}

// For trialLinkUp: 1 an HTTP response came back (EBIG too), 0 a transport failure,
// -1 nothing was sent (EKEY -6, ETOOBIG -3, ELONG -7, ENOCLOCK -9, EARG -10).
inline int mlLinkVerdict(int status) {
  if (status == -6 || status == -3 || status == -7 || status == -9 || status == -10) return -1;
  if ((status >= 100 && status <= 599) || status == -8) return 1;
  return 0;
}
