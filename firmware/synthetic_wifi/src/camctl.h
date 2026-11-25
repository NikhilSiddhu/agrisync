#pragma once
/*
 * camctl.h - Board A's control of Board B, the camera (1.7, Task 15; gaps G3, G10, Review Focus 5).
 *
 * camDue()  PURE. A shot is due at each cam_min slot +-5 min, only in power state 0, only when the time is
 *           known (tq != none) and only in daylight: panel >= 6.0 V, or no panel at all (panelMv < 0).
 *           `localMinutes` and `lastShotMin` are ABSOLUTE local minutes (days * 1440 + minute of day), so
 *           "not twice in one slot" survives midnight and a slot's window is the same one tomorrow.
 *           lastShotMin = CAM_NEVER (0xFFFFFFFF) when there was none.
 * camRun()  the whole shot. Refuses (CAM_GUARDED, no pin touched) when the crash guard blocks G_CAM or the
 *           modem is awake (loadsAllowed(cam on, modem off), G3). Otherwise: IO0 high, PIN_CAM_EN on,
 *           settle, CAMCFG line, receive through photoRxFrame, hand the JPEG to hw.store (the LittleFS buffer;
 *           the modem sends it later), ACK/NAK, PIN_CAM_EN off on EVERY exit path (a destructor does it).
 *           Never waits more than 10 s on silence, caps babble in bytes and time, checks in to the
 *           supervisor at least every 500 ms (PhotoIo::checkIn), and uses wrap-safe time only.
 * Results   CAM_OK, CAM_NO_REPLY (silent or babbling: no frame ever started), CAM_BAD_FRAME (a frame
 *           started and failed, or could not be stored), CAM_GUARDED. Three NO_REPLY in a row mark the camera
 *           dead (camStateName() == "dead" for sens.cam); a dead camera is tried once a day, and a camRun
 *           inside that day returns CAM_NO_REPLY without powering anything. Any frame (OK or BAD) proves
 *           life and clears the count.
 * Hardware  behind CamHw (GPIO, UART, millis, guard, modem state, store) so the host test can drive it;
 *           camHwDefault() is the real wiring on the board. Task 13 calls camBind() once and camRun() from the
 *           comms task with the modem off.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "settings.h"
#include "mainlogic.h"
#include "photoreceiver.h"

static const uint32_t CAM_NEVER = 0xFFFFFFFFu;
static const int CAM_SLOT_TOL_MIN = 5;
static const int16_t CAM_PANEL_MIN_MV = 6000;
static const uint32_t CAM_SETTLE_MS = 1500;         // Board B boots before it can hear CAMCFG
static const uint32_t CAM_SILENCE_MS = 10000;       // no byte at all for this long: cut it (Review Focus 5)
static const uint32_t CAM_SCAN_MS = 20000;          // power-on to magic, hard cap even if it babbles
static const uint32_t CAM_BABBLE_BYTES = 4096;      // non-frame bytes tolerated (a boot log is ~1 KB)
static const uint32_t CAM_DEAD_RETRY_MS = 24u * 3600000u;
static const uint8_t CAM_DEAD_AFTER = 3;
static const uint8_t CAM_FRAME_DEFAULT = 8;         // f=4..12 (4 QVGA, 8 SVGA, 12 UXGA): B's own default; smaller f = smaller JPEG
static const uint8_t CAM_FRAME_MIN = 4;
static const uint32_t CAM_JPEG_MAX = PHOTORX_JPEG_MAX;   // 45000 B = 60000 base64 chars, the modem's photo body limit
static const uint8_t CAM_STEPUP_OK = 3;            // consecutive small OK frames that earn one step back up (never above CAM_FRAME_DEFAULT)
static const uint32_t CAM_STEPUP_BELOW = CAM_JPEG_MAX / 2;   // "small" = strictly under half the cap, so a size hovering near it never steps up
static const uint32_t CAM_FLUSH_BYTES = 8192;       // the UART RX buffer: all a refused frame can have left behind
static const uint32_t CAM_FLUSH_MS = 1000;
static const size_t CAM_NAME_MAX = 47;

enum CamResult : uint8_t { CAM_OK, CAM_NO_REPLY, CAM_BAD_FRAME, CAM_GUARDED };

/* Board B's exposure meta, parsed and bounded. Board B is untrusted: nothing from its name field reaches the
   signed POST query except these numbers and a name checked against [A-Za-z0-9_.-]. */
struct CamMeta { uint16_t aec = 0; uint8_t agc = 0, mean = 0, tries = 0; bool psram = false; };
struct CamShot {
  char name[CAM_NAME_MAX + 1];         // safe: [A-Za-z0-9_.-], 1..47 (photoService's name[48]) or CAM_FALLBACK_NAME
  CamMeta meta;
  bool hasMeta;                        // false: send NO meta fields (none, or malformed)
  bool malformed;                      // the name or the meta was bad and has been replaced (log it)
  const uint8_t *jpeg;
  uint32_t len;
};
#define CAM_FALLBACK_NAME "unnamed.jpg"

inline bool camNameOk(const char *s, size_t n) {
  if (n < 1 || n > CAM_NAME_MAX || s[0] == '.') return false;
  for (size_t i = 0; i < n; i++) {
    char c = s[i];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-')) return false;
  }
  return true;
}
/* "key=<digits>" at p (1..5 digits, value <= hi), then `sep`; advances p. */
inline bool camMetaNum(const char *&p, const char *key, unsigned long hi, char sep, unsigned long &v) {
  size_t k = strlen(key);
  if (strncmp(p, key, k) != 0 || p[k] != '=') return false;
  p += k + 1;
  size_t d = 0; v = 0;
  while (p[d] >= '0' && p[d] <= '9' && d < 6) { v = v * 10 + (unsigned long)(p[d] - '0'); d++; }
  if (d < 1 || d > 5 || v > hi) return false;
  p += d;
  if (sep) { if (*p != sep) return false; p++; } else if (*p) return false;
  return true;
}
/* Split B's name at the first '?'. Strict and total: any deviation drops the meta (hasMeta=false) and sets
   malformed; a bad name becomes CAM_FALLBACK_NAME. The image is still sent. `raw` is NUL-terminated. */
inline void camParseName(const char *raw, CamShot &o) {
  o.meta = CamMeta(); o.hasMeta = false; o.malformed = false;
  const char *q = strchr(raw, '?');
  size_t nl = q ? (size_t)(q - raw) : strlen(raw);
  if (camNameOk(raw, nl)) { memcpy(o.name, raw, nl); o.name[nl] = 0; }
  else { strcpy(o.name, CAM_FALLBACK_NAME); o.malformed = true; }
  if (!q) return;                                   // a catch-up image: no meta, not an error
  const char *p = q + 1;
  unsigned long aec, agc, mean, tries, ps;
  if (camMetaNum(p, "aec", 65535, '&', aec) && camMetaNum(p, "agc", 255, '&', agc) && camMetaNum(p, "mean", 255, '&', mean) &&
      camMetaNum(p, "tries", 3, '&', tries) && camMetaNum(p, "psram", 1, 0, ps)) {
    o.meta.aec = (uint16_t)aec; o.meta.agc = (uint8_t)agc; o.meta.mean = (uint8_t)mean;
    o.meta.tries = (uint8_t)tries; o.meta.psram = ps != 0; o.hasMeta = true;
  } else {
    o.meta = CamMeta(); o.malformed = true;
  }
}
/* The photos path query, built only from checked values: "name=<n>[&aec=..&agc=..&mean=..&tries=..&psram=..]". */
inline int camPostQuery(const CamShot &s, char *out, size_t cap) {
  int n = snprintf(out, cap, "name=%s", s.name);
  if (n < 0 || (size_t)n >= cap) return -1;
  if (s.hasMeta) {
    int m = snprintf(out + n, cap - n, "&aec=%u&agc=%u&mean=%u&tries=%u&psram=%u", (unsigned)s.meta.aec, (unsigned)s.meta.agc,
                     (unsigned)s.meta.mean, (unsigned)s.meta.tries, s.meta.psram ? 1u : 0u);
    if (m < 0 || (size_t)m >= cap - n) return -1;
    n += m;
  }
  return n;
}

inline bool camDue(const BoxSettings &s, int localMinutes, uint8_t powerState, uint32_t lastShotMin,
                   bool timeKnown, int16_t panelMv) {
  if (!timeKnown || powerState != 0 || localMinutes < 0) return false;
  if (panelMv >= 0 && panelMv < CAM_PANEL_MIN_MV) return false;     // dark panel; absent panel (<0) is fine
  const long long now = localMinutes, dayStart = now - now % 1440;
  for (int i = 0; i < s.cam_n && i < 4; i++) {
    if (s.cam_min[i] >= 1440) continue;
    for (int d = -1; d <= 1; d++) {
      long long c = dayStart + (long long)d * 1440 + s.cam_min[i];
      if (llabs(now - c) > CAM_SLOT_TOL_MIN) continue;
      if (lastShotMin != CAM_NEVER && llabs((long long)lastShotMin - c) <= CAM_SLOT_TOL_MIN) continue;   // this slot is done
      return true;
    }
  }
  return false;
}

struct CamHw {
  void *ctx;
  PhotoIo io;                                                    // UART to Board B, millis, delay, check-in
  void (*gpio)(void *, int pin, bool high);                      // PIN_CAM_EN, PIN_CAM_IO0
  bool (*guardBlocked)(void *);                                  // crash guard on G_CAM
  bool (*modemOn)(void *);                                       // is the modem powered
  bool (*store)(void *, const CamShot &);                         // the LittleFS buffer; false: could not keep it
  void (*log)(void *, const char *);                             // optional (null): malformed name/meta notes
  void (*camPower)(void *, bool on);                             // optional (null): B's supply is about to go on (true) / is off (false)
};
/* Logical to electrical: gpio() is told "on" for PIN_CAM_EN and "high" for IO0. The supply switch's ON level is
   CAM_EN_ON (HIGH or LOW); off is the other level. IO0 is not a supply: high is high. */
inline bool camPinLevel(int pin, bool on, bool enOnHigh) { return pin == PIN_CAM_EN ? (on ? enOnHigh : !enOnHigh) : on; }

struct CamCtl {
  uint8_t noReply = 0;
  bool dead = false;
  uint32_t deadAtMs = 0;       // when the last NO_REPLY made or kept it dead
  uint8_t frame = CAM_FRAME_DEFAULT;   // CAMCFG f: lowered one step per oversize frame, RAM only (a reboot starts again)
  uint8_t smallOk = 0;         // consecutive OK frames under CAM_STEPUP_BELOW; any other result restarts it
  bool floorHit = false;       // an oversize frame arrived at f=CAM_FRAME_MIN: the smallest size is still too big
};
static CamCtl g_camctl;
static const CamHw *g_camHw = nullptr;
static const BoxSettings *g_camSet = nullptr;

inline void camBind(const CamHw &hw, const BoxSettings &s) { g_camHw = &hw; g_camSet = &s; }
inline void camReset() { g_camctl = CamCtl(); }
inline bool camDead() { return g_camctl.dead; }
inline uint8_t camFrame() { return g_camctl.frame; }
inline bool camFrameFloorHit() { return g_camctl.floorHit; }
inline const char *camStateName() { return g_camctl.dead ? "dead" : nullptr; }   // sens.cam
/* True when a dead camera is still inside its day off: Task 13 may skip the shot (camRun would anyway). */
inline bool camDeadHold(uint32_t nowMs) { return g_camctl.dead && (uint32_t)(nowMs - g_camctl.deadAtMs) < CAM_DEAD_RETRY_MS; }

namespace camctl_detail {
/* B's supply, on every way out of camRun: camPower(true) when the run starts, PIN_CAM_EN off (if it was raised)
   and then camPower(false) when it ends. IO0 stays high. */
struct PowerCut {
  const CamHw &hw;
  bool en = false;
  explicit PowerCut(const CamHw &h) : hw(h) { if (hw.camPower) hw.camPower(hw.ctx, true); }
  void on() { hw.gpio(hw.ctx, PIN_CAM_EN, true); en = true; }
  ~PowerCut() { if (en) hw.gpio(hw.ctx, PIN_CAM_EN, false); if (hw.camPower) hw.camPower(hw.ctx, false); }
};
static bool modemAbort(void *p) { const CamHw *h = (const CamHw *)p; return h->modemOn(h->ctx); }
/* Bounded: <= CAM_FLUSH_BYTES and <= CAM_FLUSH_MS, checking in as it goes. */
static void flushRx(const PhotoIo &io) {
  uint32_t t0 = io.now(io.ctx), ck = t0, eaten = 0;
  if (io.checkIn) io.checkIn(io.ctx);
  while (io.avail(io.ctx) > 0 && eaten < CAM_FLUSH_BYTES) {
    io.rd(io.ctx);
    if ((++eaten & 63u) == 0) { if ((uint32_t)(io.now(io.ctx) - t0) >= CAM_FLUSH_MS) break; photoRxTick(io, ck); }
  }
  if (io.checkIn) io.checkIn(io.ctx);
}
}  // namespace camctl_detail

/* Task 13: hw.store runs between two check-ins but is not itself watched; keep it under ~500 ms or check in from it. */
inline CamResult camRun(uint32_t nowMs) {
  if (!g_camHw || !g_camSet) return CAM_GUARDED;
  const CamHw &hw = *g_camHw;
  if (hw.guardBlocked(hw.ctx)) return CAM_GUARDED;                 // crash guard: not a pin is touched
  if (!loadsAllowed(true, hw.modemOn(hw.ctx))) return CAM_GUARDED; // G3: never with the modem awake
  if (camDeadHold(nowMs)) return CAM_NO_REPLY;                     // dead: one try a day

  const PhotoIo &io = hw.io;
  hw.gpio(hw.ctx, PIN_CAM_IO0, true);                              // normal boot, never the update wire
  camctl_detail::flushRx(io);                                      // leftovers of a refused frame must not count as babble
  CamResult res;
  bool smallFrame = false;
  {
    camctl_detail::PowerCut cut(hw);                               // main now publishes "camera on" and refuses a modem start
    if (!loadsAllowed(true, hw.modemOn(hw.ctx))) return CAM_GUARDED;   // it began in the gap: B is never powered
    cut.on();

    // Board B needs its boot to finish before it listens for CAMCFG. The modem may start meanwhile: stop if so.
    uint32_t t0 = io.now(io.ctx), ck = t0;
    while ((uint32_t)(io.now(io.ctx) - t0) < CAM_SETTLE_MS) {
      uint32_t n = io.now(io.ctx);
      if ((uint32_t)(n - ck) >= PHOTORX_CHECKIN_MS) {
        ck = n; if (io.checkIn) io.checkIn(io.ctx);
        if (hw.modemOn(hw.ctx)) return CAM_GUARDED;
      }
      io.idle(io.ctx);
    }
    char line[48];
    int ev = g_camSet->cam_ev < -2 ? -2 : g_camSet->cam_ev > 2 ? 2 : g_camSet->cam_ev;           // B rejects out-of-range lines
    unsigned gn = g_camSet->cam_gain > 6 ? 6 : g_camSet->cam_gain;
    snprintf(line, sizeof line, PHOTOLINK_CAMCFG "ev=%d;g=%u;f=%u\n", ev, gn, (unsigned)g_camctl.frame);
    io.wr(io.ctx, line);

    PhotoRxState st;
    memset(&st, 0, sizeof st);
    PhotoRxCfg cfg = {CAM_SCAN_MS, CAM_SILENCE_MS, CAM_BABBLE_BYTES, PHOTORX_FRAME_MS, PHOTOLINK_RX_IDLE_MS,
                      CAM_JPEG_MAX, camctl_detail::modemAbort, (void *)&hw};
    PhotoFrame f;
    PhotoRxResult pr = photoRxFrame(io, cfg, st, f);
    if (io.checkIn) io.checkIn(io.ctx);
    switch (pr) {
      case PRX_ABORT: return CAM_GUARDED;                          // the modem woke mid-slot: cut B, no verdict on it
      case PRX_GOT: {
        if (hw.modemOn(hw.ctx)) { free(f.data); io.wr(io.ctx, PHOTOLINK_NAK); return CAM_GUARDED; }   // B keeps the file
        CamShot shot;
        camParseName(f.name, shot);
        shot.jpeg = f.data; shot.len = f.len;
        smallFrame = f.len < CAM_STEPUP_BELOW;
        if (shot.malformed && hw.log) hw.log(hw.ctx, "[cam] malformed name/meta from Board B, meta dropped");
        bool kept = hw.store(hw.ctx, shot);
        free(f.data);
        if (io.checkIn) io.checkIn(io.ctx);
        io.wr(io.ctx, kept ? PHOTOLINK_ACK : PHOTOLINK_NAK);
        res = kept ? CAM_OK : CAM_BAD_FRAME;
        break;
      }
      case PRX_BAD:
        res = CAM_BAD_FRAME;
        if (f.tooBig) {                                            // refused (NAK sent): ask for a smaller picture next time
          if (g_camctl.frame > CAM_FRAME_MIN) g_camctl.frame--; else g_camctl.floorHit = true;
        }
        break;
      default: res = CAM_NO_REPLY; break;                          // silent, or babble with no frame
    }
  }                                                                // PIN_CAM_EN is off here, whatever happened

  if (res == CAM_NO_REPLY) {
    if (g_camctl.noReply < 255) g_camctl.noReply++;
    if (g_camctl.noReply >= CAM_DEAD_AFTER) { g_camctl.dead = true; g_camctl.deadAtMs = nowMs; }
  } else {
    g_camctl.noReply = 0;
    g_camctl.dead = false;
    if (res == CAM_OK) g_camctl.floorHit = false;
  }
  if (res == CAM_OK && smallFrame) {
    if (++g_camctl.smallOk >= CAM_STEPUP_OK) {
      g_camctl.smallOk = 0;
      if (g_camctl.frame < CAM_FRAME_DEFAULT) g_camctl.frame++;
    }
  } else g_camctl.smallOk = 0;
  return res;
}

#ifdef ARDUINO
#include "crashguard.h"
#ifndef CAM_EN_ON
#define CAM_EN_ON HIGH   // Board B supply switch ON level (same default and name as main.cpp's)
#endif
static void chGpio(void *, int pin, bool high) {
  pinMode(pin, OUTPUT);
  digitalWrite(pin, camPinLevel(pin, high, (CAM_EN_ON) == HIGH) ? HIGH : LOW);
}
static bool chGuard(void *) { return guardCamBlocked(); }
static bool chNoModem(void *) { return false; }    // Task 13 replaces this with its Loads.modem
static bool chNoStore(void *, const CamShot &) { return false; }   // Task 13: the LittleFS photo buffer
/* The real wiring. Task 13 overrides modemOn and store with its own (Loads.modem, the photo buffer). */
static inline CamHw camHwDefault() {
  return CamHw{nullptr, photoPortIo(), chGpio, chGuard, chNoModem, chNoStore, nullptr, nullptr};
}
#endif
