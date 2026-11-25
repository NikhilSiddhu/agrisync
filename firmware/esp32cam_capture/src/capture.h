#pragma once
/*
 * Board B (ESP32-CAM) capture logic, firmware 1.2.0.
 *
 * Pure C++ with no Arduino includes, so it runs under the host test in
 * test/capture_host_test.cpp. The camera, the sensor driver and the GPIO sit
 * behind three small interfaces (FrameSource, SensorApi, GpioApi); main.cpp
 * binds them to esp_camera and the real pins.
 *
 * ---------------------------------------------------------------------------
 * WIRE FORMAT  (Board A MUST match this; Board A is Task 15)
 *
 * A -> B   one line on the photo link UART (115200, shared with B's console):
 *            CAMCFG ev=<int>;g=<uint>;f=<uint>\n
 *          ev  AE level, -2..2.   g  gain ceiling enum, 0..6 (0 = 2x ... 6 = 128x).
 *          f   framesize enum, 4..12 (4 QVGA, 8 SVGA, 12 UXGA).
 *          Fixed key order, single spaces/semicolons, decimal digits only (no
 *          '+', no leading zeros), optional trailing \r. Anything else is
 *          rejected and Board B uses CamCfg defaults (ev=0, g=2, f=8). B ignores
 *          other lines (boot ROM noise), so A may send CAMCFG once, early.
 *
 * B -> A   the existing photolink frame, unchanged ("AGS1", nameLen, name,
 *          dataLen LE32, crc32 LE32, JPEG). The exposure meta rides in the
 *          NAME field as a query string appended to the file name:
 *            img_00012_000034.jpg?aec=1200&agc=9&mean=128&tries=2&psram=1
 *          Board A splits the name at the first '?': the part before it is the
 *          photo name, the part after it is appended to the POST query as
 *          POST /api/v1/photos?device=<id>&name=<file>&enc=b64&aec=..&agc=..&mean=..&tries=..&psram=..
 *          The name field stays within PHOTOLINK_MAX_NAME (63). A name with no
 *          '?' (a catch-up image from the SD backlog) carries no meta.
 *
 * A reply timeout of 12 s (PHOTOLINK_REPLY_MS in photolink.h) applies to B.
 * ---------------------------------------------------------------------------
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FLASH_LED_PIN        4     // AI-Thinker white flash LED, active high
#define PHOTOLINK_NAME_MAX   63    // must equal PHOTOLINK_MAX_NAME in photolink.h

#define CAP_MEAN_MIN         40
#define CAP_MEAN_MAX         215
#define CAP_STABLE_DELTA     3     // |delta mean| below this counts as steady
#define CAP_STABLE_RUN       3     // ... for this many consecutive frames
#define CAP_MANUAL_FRAMES    3
#define CAP_MANUAL_AEC_BRIGHT 150
#define CAP_MANUAL_AEC_DARK   800
#define CAP_MANUAL_GAIN_BOOST 2
#define CAP_GAINCEILING_MAX  6     // GAINCEILING_128X
#define CAP_EV_MIN          (-2)
#define CAP_EV_MAX            2

struct CamCfg { int8_t ev; uint8_t gain; uint8_t frame; };
struct CapMeta { uint16_t aec; uint8_t agc; uint8_t mean; uint8_t tries; bool psram; };

static const CamCfg CAMCFG_DEFAULT = { 0, 2, 8 };

/* ------------------------------------------------------------ interfaces */

/* The sensor driver calls the capture logic makes. Values are passed straight
   through to the esp32-camera sensor_t of the same name. */
struct SensorApi {
  virtual ~SensorApi() {}
  virtual void set_exposure_ctrl(int v) = 0;
  virtual void set_aec2(int v) = 0;
  virtual void set_ae_level(int v) = 0;
  virtual void set_aec_value(int v) = 0;
  virtual void set_gain_ctrl(int v) = 0;
  virtual void set_gainceiling(int v) = 0;
  virtual void set_whitebal(int v) = 0;
  virtual void set_awb_gain(int v) = 0;
  virtual void set_lenc(int v) = 0;
  virtual void set_bpc(int v) = 0;
  virtual void set_wpc(int v) = 0;
  virtual uint16_t aecValue() = 0;   // sensor status after the last frame
  virtual uint8_t  agcGain() = 0;
};

/* Holds "the current frame". A failed grab (null) never discards a good one. */
template <typename F>
struct FrameKeeper {
  F* cur = nullptr;
  template <typename Release>
  bool offer(F* fresh, Release release) {
    if (!fresh) return false;
    if (cur) release(cur);
    cur = fresh;
    return true;
  }
};

/* A camera. grabMean() takes a frame, keeps it as "the current frame" (the
   one the caller will send), and reports its mean luma 0..255. A failed grab
   returns false and MUST keep the previous good frame. */
struct FrameSource {
  virtual ~FrameSource() {}
  virtual SensorApi& sensor() = 0;
  virtual bool grabMean(uint8_t& mean) = 0;   // false: no new frame this time
  virtual bool haveFrame() = 0;               // any good frame held?
  virtual uint32_t nowMs() = 0;
  virtual bool psram() = 0;
};

struct GpioApi {
  virtual ~GpioApi() {}
  virtual void pinModeOutput(uint8_t pin) = 0;
  virtual void write(uint8_t pin, bool high) = 0;
};

/* --------------------------------------------------------------- flash LED */

/* Call first thing in setup(). The level is written before the pin becomes an
   output so the LED never pulses high on boot. */
static inline void holdFlashLedLow(GpioApi& g) {
  g.write(FLASH_LED_PIN, false);
  g.pinModeOutput(FLASH_LED_PIN);
}

/* ----------------------------------------------------------------- warm-up */

/* Grab frames until the mean has been steady (|delta| < 3) for 3 consecutive
   frames. Gives up after maxFrames grabs or maxMs elapsed. A failed grab
   breaks the run. *lastMean receives the last good mean (0 if none). */
static inline bool warmUpUntilStable(FrameSource& fs, uint8_t maxFrames = 20,
                                     uint32_t maxMs = 3000, uint8_t* lastMean = nullptr) {
  const uint32_t t0 = fs.nowMs();
  uint8_t last = 0;
  bool havePrev = false;
  int run = 0;
  bool stable = false;
  for (uint8_t i = 0; i < maxFrames; i++) {
    if (i > 0 && (uint32_t)(fs.nowMs() - t0) >= maxMs) break;
    uint8_t cur = 0;
    if (!fs.grabMean(cur)) { run = 0; havePrev = false; continue; }
    if (havePrev) {
      int d = (int)cur - (int)last;
      if (d < 0) d = -d;
      run = (d < CAP_STABLE_DELTA) ? run + 1 : 0;
    }
    havePrev = true;
    last = cur;
    if (run >= CAP_STABLE_RUN) { stable = true; break; }
  }
  if (lastMean) *lastMean = last;
  return stable;
}

/* ------------------------------------------------------------- capture one */

static inline int capClampEv(int ev) {
  return ev < CAP_EV_MIN ? CAP_EV_MIN : (ev > CAP_EV_MAX ? CAP_EV_MAX : ev);
}

/* Explicit AE settings, warm up, and if the picture is too dark or too bright
   retry once with ev moved one step, then fall back to manual exposure (gap
   G9). The frame left "current" in the FrameSource is the one to send. */
static inline CapMeta captureOne(FrameSource& fs, const CamCfg& cfg) {
  SensorApi& s = fs.sensor();
  s.set_exposure_ctrl(1);
  s.set_aec2(1);
  s.set_ae_level(cfg.ev);
  s.set_gain_ctrl(1);
  s.set_gainceiling(cfg.gain);
  s.set_whitebal(1);
  s.set_awb_gain(1);
  s.set_lenc(1);
  s.set_bpc(1);
  s.set_wpc(1);

  uint8_t mean = 0;
  uint8_t tries = 1;
  warmUpUntilStable(fs, 20, 3000, &mean);

  if (mean < CAP_MEAN_MIN || mean > CAP_MEAN_MAX) {
    const int ev = capClampEv(cfg.ev + (mean < CAP_MEAN_MIN ? 1 : -1));
    s.set_ae_level(ev);
    tries = 2;
    warmUpUntilStable(fs, 20, 3000, &mean);
  }

  if (mean < CAP_MEAN_MIN || mean > CAP_MEAN_MAX) {
    const bool dark = mean < CAP_MEAN_MIN;
    s.set_exposure_ctrl(0);
    s.set_aec2(0);
    if (dark) {
      s.set_aec_value(CAP_MANUAL_AEC_DARK);
      int g = cfg.gain + CAP_MANUAL_GAIN_BOOST;
      s.set_gainceiling(g > CAP_GAINCEILING_MAX ? CAP_GAINCEILING_MAX : g);
    } else {
      s.set_aec_value(CAP_MANUAL_AEC_BRIGHT);
    }
    tries = 3;
    for (int i = 0; i < CAP_MANUAL_FRAMES; i++) {
      uint8_t m;
      if (fs.grabMean(m)) mean = m;
    }
  }

  CapMeta meta;
  meta.aec = s.aecValue();
  meta.agc = s.agcGain();
  meta.mean = mean;
  meta.tries = tries;
  meta.psram = fs.psram();
  return meta;
}

/* The one capture attempt of a power-up. False means no usable frame at all;
   the caller then idles (Board A times out, its designed path). Never loops. */
static inline bool captureAttempt(FrameSource& fs, const CamCfg& cfg, CapMeta& meta) {
  meta = captureOne(fs, cfg);
  return fs.haveFrame();
}

/* ------------------------------------------------------------ CAMCFG parse */

/* Decimal, 1..3 digits, no leading zero unless the value is "0". */
static inline bool capParseUint(const char*& p, bool allowNeg, int& out) {
  bool neg = false;
  if (allowNeg && *p == '-') { neg = true; p++; }
  if (*p < '0' || *p > '9') return false;
  if (*p == '0' && p[1] >= '0' && p[1] <= '9') return false;
  int v = 0, n = 0;
  while (*p >= '0' && *p <= '9') {
    if (++n > 3) return false;
    v = v * 10 + (*p - '0');
    p++;
  }
  out = neg ? -v : v;
  return true;
}

static inline bool capExpect(const char*& p, const char* lit) {
  size_t n = strlen(lit);
  if (strncmp(p, lit, n) != 0) return false;
  p += n;
  return true;
}

/* Strict: exactly "CAMCFG ev=<int>;g=<uint>;f=<uint>" plus an optional
   \r and/or \n. Out-of-range values are rejected. `out` is untouched on failure. */
static inline bool parseCamCfg(const char* line, CamCfg& out) {
  if (!line) return false;
  const char* p = line;
  int ev = 0, g = 0, f = 0;
  if (!capExpect(p, "CAMCFG ev=") || !capParseUint(p, true, ev)) return false;
  if (!capExpect(p, ";g=") || !capParseUint(p, false, g)) return false;
  if (!capExpect(p, ";f=") || !capParseUint(p, false, f)) return false;
  if (*p == '\r') p++;
  if (*p == '\n') p++;
  if (*p != '\0') return false;
  if (ev < CAP_EV_MIN || ev > CAP_EV_MAX) return false;
  if (g < 0 || g > CAP_GAINCEILING_MAX) return false;
  if (f < 4 || f > 12) return false;
  out.ev = (int8_t)ev; out.gain = (uint8_t)g; out.frame = (uint8_t)f;
  return true;
}

/* Length-aware: rejects an embedded NUL and any byte outside printable ASCII
   (0x20..0x7E), other than a trailing \r and/or \n. */
static inline bool parseCamCfgN(const char* line, size_t n, CamCfg& out) {
  if (!line || n == 0 || n >= 64) return false;
  size_t m = n;
  if (line[m - 1] == '\n') m--;
  if (m && line[m - 1] == '\r') m--;
  for (size_t i = 0; i < m; i++) {
    unsigned char c = (unsigned char)line[i];
    if (c < 0x20 || c > 0x7E) return false;
  }
  char tmp[64];
  memcpy(tmp, line, n);
  tmp[n] = 0;
  return parseCamCfg(tmp, out);
}

static inline CamCfg camCfgOrDefault(const char* line) {
  CamCfg c;
  return parseCamCfg(line, c) ? c : CAMCFG_DEFAULT;
}

/* Byte-at-a-time line reader for the UART. feed() returns true once a line
   that starts with "CAMCFG" has ended: `valid` says whether it parsed, and
   `cfg` holds the parsed values or the safe defaults. Other lines are ignored.
   Lines longer than the buffer are truncated, never overflowed. */
struct CamCfgReader {
  char buf[48];
  size_t n;
  bool valid;
  CamCfg cfg;
  CamCfgReader() : n(0), valid(false), cfg(CAMCFG_DEFAULT) { buf[0] = 0; }
  bool feed(char c) {
    if (c != '\n') {
      if (n < sizeof(buf) - 1) buf[n++] = c;
      else n = sizeof(buf);              // marks "too long"
      return false;
    }
    const bool tooLong = (n == sizeof(buf));
    const size_t len = tooLong ? sizeof(buf) - 1 : n;
    buf[len] = 0;
    const bool isCfg = strncmp(buf, "CAMCFG", 6) == 0;
    bool done = false;
    if (isCfg) {
      valid = !tooLong && parseCamCfgN(buf, len, cfg);
      if (!valid) cfg = CAMCFG_DEFAULT;
      done = true;
    }
    n = 0;
    buf[0] = 0;
    return done;
  }
};

/* ------------------------------------------------------------ meta on wire */

static inline bool formatMetaQuery(const CapMeta& m, char* out, size_t cap) {
  int w = snprintf(out, cap, "?aec=%u&agc=%u&mean=%u&tries=%u&psram=%u",
                   (unsigned)m.aec, (unsigned)m.agc, (unsigned)m.mean,
                   (unsigned)m.tries, m.psram ? 1u : 0u);
  return w > 0 && (size_t)w < cap;
}

/* "<base>?aec=..." for the photolink name field. False if it will not fit in
   63 bytes (the caller then sends the bare name). */
static inline bool photoNameWithMeta(const char* base, const CapMeta& m, char* out, size_t cap) {
  size_t bl = strlen(base);
  if (bl >= cap) return false;
  memcpy(out, base, bl);
  if (!formatMetaQuery(m, out + bl, cap - bl)) return false;
  return strlen(out) <= PHOTOLINK_NAME_MAX;
}
