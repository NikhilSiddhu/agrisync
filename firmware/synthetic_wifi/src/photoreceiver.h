#pragma once
/*
 * Board A - receive an image from the camera and post it over cellular.
 *
 * Goes at:  ~/agrisync/firmware/synthetic_wifi/src/photoreceiver.h
 *
 * WHAT IT DOES
 *   Watches UART1 for a framed image from Board B, holds it in RAM just long
 *   enough to POST it through the modem, and answers yes or no.
 *
 * WHAT IT DELIBERATELY DOES NOT DO
 *   Buffer images. If the POST fails it says no, and the camera keeps the file
 *   on its SD card to retry later. The card already holds weeks of images;
 *   copying that responsibility onto Board A's small flash would create a
 *   second thing to fill up and go wrong, for no gain.
 *
 * WHY IT CANNOT DISTURB THE SENSOR CYCLE (Task 15, Review Focus 5)
 *   Every wait is bounded and the pure core photoRxFrame() never blocks more
 *   than 10 s in one call: the scan phase is capped in time AND in bytes (a
 *   babbling camera cannot hold it), the frame phase has a hard 10 s budget
 *   (~115 KB at 115200 baud, hence PHOTORX_MAX_BYTES), and an idle gap of
 *   PHOTOLINK_RX_IDLE_MS (8 s) ends a stalled frame. All time arithmetic is
 *   (uint32_t)(now - then), so the millis() wrap is harmless. The core talks
 *   to a PhotoIo shim (host-tested in test/camctl_host_test.cpp); the
 *   HardwareSerial glue and the modem POST sit under #ifdef ARDUINO.
 *
 * MEMORY
 *   One malloc of the image size, freed before returning. A 30KB image on a
 *   board with 320KB is comfortable, and the allocation is checked - if it
 *   fails the frame is drained and refused rather than crashing the node that
 *   is doing the actual job.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifdef ARDUINO
#include <Arduino.h>
#endif
#include "photolink.h"
#include "config.h"

#ifndef PHOTO_PATH
#define PHOTO_PATH "/api/v1/photos"
#endif

/* Receive limits. The frame budget is the longest the core holds the caller after the magic was seen. */
#define PHOTORX_FRAME_MS      10000u    // magic .. last byte
#define PHOTORX_MAX_BYTES     110000u   // 10 s of 115200 baud is ~115 KB; below PHOTOLINK_MAX_BYTES on purpose
#define PHOTORX_POLL_BYTES    512u      // non-magic bytes eaten per loop() poll
#define PHOTORX_CHECKIN_MS    500u      // supervisor check-in cadence inside any wait
#define PHOTORX_DRAIN_MS      1000u     // a drain after a refusal never exceeds this
#define PHOTORX_DRAIN_BYTES   2048u
/* The modem sends a photo as base64 (modem.h postPhoto17 refuses a body over 60000 chars, MODEM_ETOOBIG).
   base64 is 4 chars per 3 bytes, so the largest JPEG that can ever be sent is 45000 B. camctl.h receives
   no more than that: anything bigger would be taken off Board B only to be refused later. test/run_all.sh
   greps modem.h so this cannot drift from the modem's limit. */
#define PHOTORX_B64_MAX       60000u
#define PHOTORX_JPEG_MAX      ((PHOTORX_B64_MAX / 4u) * 3u)

/* Hardware shim: the firmware wires UART1, millis() and delay(1); the host test scripts them. */
struct PhotoIo {
  void *ctx;
  int (*avail)(void *);                    // bytes waiting
  int (*rd)(void *);                       // one byte (only after avail() > 0)
  void (*wr)(void *, const char *);        // a reply or CAMCFG line
  uint32_t (*now)(void *);                 // millis()
  void (*idle)(void *);                    // ~1 ms pause
  void (*checkIn)(void *);                 // supervisor check-in (may be null)
};

struct PhotoRxState { uint8_t win[PHOTOLINK_MAGIC_LEN]; };   // scan window, kept across polls

struct PhotoRxCfg {
  uint32_t scanMs;        // 0 = poll: look only at what is already queued
  uint32_t silenceMs;     // 0 = off; no byte at all for this long ends the scan (NONE)
  uint32_t scanMaxBytes;  // non-magic bytes tolerated before PRX_BABBLE
  uint32_t frameMs;       // hard budget for the frame once the magic is seen
  uint32_t idleMs;        // gap inside a frame that ends it
  uint32_t maxBytes = PHOTORX_MAX_BYTES;   // largest image accepted; a bigger one is refused (NAK) and flagged tooBig
  bool (*abort)(void *) = nullptr;         // polled at every check-in (<= 500 ms): true ends the call with PRX_ABORT
  void *abortCtx = nullptr;
};

enum PhotoRxResult : uint8_t {
  PRX_NONE,    // nothing (silent), nothing to do
  PRX_BABBLE,  // bytes, but no frame: byte cap or time spent. A NAK is NOT sent (no frame to answer)
  PRX_BAD,     // a frame began and was refused (NAK already sent)
  PRX_ABORT,   // cfg.abort fired (the modem woke while the camera was on): the caller cuts power
  PRX_GOT      // a good frame: out.data is malloc'd, the caller frees it and answers ACK or NAK
};

struct PhotoFrame {
  char name[PHOTOLINK_MAX_NAME + 1];
  uint8_t *data;
  uint32_t len;
  bool sawBytes;     // any byte at all arrived during this call
  bool tooBig;       // PRX_BAD because the image is over cfg.maxBytes (NAK sent): the caller lowers the resolution
};

/* Check in every PHOTORX_CHECKIN_MS, and (with cfg) ask cfg.abort at the same cadence. False: stop now. */
static inline bool photoRxTick(const PhotoIo &io, uint32_t &lastCk, const PhotoRxCfg *cfg = nullptr) {
  uint32_t n = io.now(io.ctx);
  if ((uint32_t)(n - lastCk) >= PHOTORX_CHECKIN_MS) {
    lastCk = n;
    if (io.checkIn) io.checkIn(io.ctx);
    if (cfg && cfg->abort && cfg->abort(cfg->abortCtx)) return false;
  }
  return true;
}

/* Throw away what is on the wire, but never for long and never for many bytes. */
static inline void photoRxDrain(const PhotoIo &io, uint32_t quietMs = 300) {
  uint32_t t0 = io.now(io.ctx), last = t0, ck = t0, eaten = 0;
  for (;;) {
    while (io.avail(io.ctx) > 0 && eaten < PHOTORX_DRAIN_BYTES) { io.rd(io.ctx); eaten++; last = io.now(io.ctx); }
    uint32_t n = io.now(io.ctx);
    if (eaten >= PHOTORX_DRAIN_BYTES || (uint32_t)(n - t0) >= PHOTORX_DRAIN_MS || (uint32_t)(n - last) >= quietMs) return;
    photoRxTick(io, ck);
    io.idle(io.ctx);
  }
}

/* Read exactly n bytes inside the frame budget (t0 + frameMs) and an idle gap. */
static inline bool photoRxRead(const PhotoIo &io, uint8_t *dst, size_t n, const PhotoRxCfg &c, uint32_t t0, uint32_t &ck, bool &ab) {
  size_t got = 0;
  uint32_t last = io.now(io.ctx);
  while (got < n) {
    if (io.avail(io.ctx) > 0) {
      dst[got++] = (uint8_t)io.rd(io.ctx);
      last = io.now(io.ctx);
      if ((uint32_t)(last - t0) >= c.frameMs) return got == n;
      if (!photoRxTick(io, ck, &c)) { ab = true; return false; }
    } else {
      uint32_t now = io.now(io.ctx);
      if ((uint32_t)(now - last) > c.idleMs || (uint32_t)(now - t0) >= c.frameMs) return false;
      if (!photoRxTick(io, ck, &c)) { ab = true; return false; }
      io.idle(io.ctx);
    }
  }
  return true;
}

static inline PhotoRxResult photoRxFrame(const PhotoIo &io, const PhotoRxCfg &c, PhotoRxState &st, PhotoFrame &out) {
  out.data = nullptr; out.len = 0; out.name[0] = 0; out.sawBytes = false; out.tooBig = false;
  uint32_t t0 = io.now(io.ctx), lastByte = t0, ck = t0, junk = 0;
  bool magic = false;
  if (io.checkIn) io.checkIn(io.ctx);      // a wait starts with a check-in
  for (; !magic;) {
    while (io.avail(io.ctx) > 0) {
      memmove(st.win, st.win + 1, PHOTOLINK_MAGIC_LEN - 1);
      st.win[PHOTOLINK_MAGIC_LEN - 1] = (uint8_t)io.rd(io.ctx);
      out.sawBytes = true;
      uint32_t n = io.now(io.ctx);
      lastByte = n;
      if (memcmp(st.win, PHOTOLINK_MAGIC, PHOTOLINK_MAGIC_LEN) == 0) { memset(st.win, 0, sizeof st.win); magic = true; break; }
      if (++junk > c.scanMaxBytes) return PRX_BABBLE;
      if (c.scanMs && (uint32_t)(n - t0) >= c.scanMs) return PRX_BABBLE;
      if (!photoRxTick(io, ck, &c)) return PRX_ABORT;
    }
    if (magic) break;
    if (c.scanMs == 0) return out.sawBytes ? PRX_BABBLE : PRX_NONE;
    uint32_t n = io.now(io.ctx);
    if (c.silenceMs && (uint32_t)(n - lastByte) >= c.silenceMs) return out.sawBytes ? PRX_BABBLE : PRX_NONE;
    if ((uint32_t)(n - t0) >= c.scanMs) return out.sawBytes ? PRX_BABBLE : PRX_NONE;
    if (!photoRxTick(io, ck, &c)) return PRX_ABORT;
    io.idle(io.ctx);
  }

  // Frame phase: one hard budget from here.
  uint32_t f0 = io.now(io.ctx);
  auto refuse = [&](bool drain) { if (drain) photoRxDrain(io); io.wr(io.ctx, PHOTOLINK_NAK); return PRX_BAD; };
  bool ab = false;
  auto fail = [&](bool drain) { return ab ? PRX_ABORT : refuse(drain); };   // an abort is not a bad frame: no NAK, no drain
  uint8_t nameLen = 0;
  if (!photoRxRead(io, &nameLen, 1, c, f0, ck, ab) || nameLen == 0 || nameLen > PHOTOLINK_MAX_NAME) return fail(true);
  if (!photoRxRead(io, (uint8_t *)out.name, nameLen, c, f0, ck, ab)) return fail(true);
  out.name[nameLen] = 0;
  uint8_t hdr[8];
  if (!photoRxRead(io, hdr, 8, c, f0, ck, ab)) return fail(true);
  uint32_t len = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) | ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
  uint32_t wantCrc = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) | ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24);
  if (len > c.maxBytes) out.tooBig = true;
  if (len == 0 || len > c.maxBytes || len > PHOTOLINK_MAX_BYTES) return refuse(true);
  uint8_t *buf = (uint8_t *)malloc(len);
  if (!buf) return refuse(true);   // refuse cleanly; the camera still has the file
  if (!photoRxRead(io, buf, len, c, f0, ck, ab)) { free(buf); return fail(true); }
  if (photolinkCrc32Final(photolinkCrc32(buf, len)) != wantCrc) { free(buf); return refuse(false); }
  out.data = buf; out.len = len;
  return PRX_GOT;
}

#ifdef ARDUINO
#include <HardwareSerial.h>
#include "modem.h"
#include "supervisor.h"

HardwareSerial camSerial(1);        // UART1: modem has UART2, USB has UART0

void photoReceiverBegin() {
  /*
   * 8KB receive buffer, up from the 256-byte default. MUST be called before begin() or it is ignored.
   * The camera pushes its image in one continuous burst; any pause on this side (timer interrupt, the
   * rain gauge ISR, the modem driver) would overflow 256 bytes and the bytes would be gone. 8KB is 70ms
   * of headroom at 115200 instead of 2ms.
   */
  camSerial.setRxBufferSize(8192);
  camSerial.begin(PHOTOLINK_BAUD, SERIAL_8N1, PIN_CAM_RX, PIN_CAM_TX);
  camSerial.setTimeout(50);
}

static int phAvail(void *) { return camSerial.available(); }
static int phRd(void *) { return camSerial.read(); }
static void phWr(void *, const char *s) { camSerial.print(s); }
static uint32_t phNow(void *) { return (uint32_t)millis(); }
static void phIdle(void *) { delay(1); }
static void phCheckIn(void *) { supCheckIn(T_COMMS); }

/* The real UART1 behind the shim. */
static inline PhotoIo photoPortIo() { return PhotoIo{nullptr, phAvail, phRd, phWr, phNow, phIdle, phCheckIn}; }

/*
 * Call from loop(). Cheap when nothing is happening (a poll never waits).
 * Returns true if an image was received and accepted by the server. Legacy path: the POST happens here,
 * with the modem up. The 1.7 camera path is camctl.h's camRun, which buffers instead (modem off).
 */
bool photoReceiverService(Modem &modem, const char *host, const char *secret, bool cellReady) {
  static PhotoRxState st = {{0}};
  PhotoRxCfg cfg = {0, 0, PHOTORX_POLL_BYTES, PHOTORX_FRAME_MS, PHOTOLINK_RX_IDLE_MS};
  PhotoFrame f;
  PhotoIo io = photoPortIo();
  if (photoRxFrame(io, cfg, st, f) != PRX_GOT) return false;
  Serial.printf("[photo] %s  %lu bytes\n", f.name, (unsigned long)f.len);
  if (!cellReady) {
    Serial.println("[photo] no cellular link - refusing, camera keeps it");
    free(f.data); camSerial.print(PHOTOLINK_NAK);
    return false;
  }
  // Filename in the query string. This modem can only carry one custom header and the signature has it.
  char path[128];
  snprintf(path, sizeof(path), PHOTO_PATH "?name=%s", f.name);
  int code = modem.postBinary(host, path, f.data, f.len, secret);
  free(f.data);
  Serial.printf("[photo] HTTP %d\n", code);
  if (code >= 200 && code < 300) { camSerial.print(PHOTOLINK_ACK); return true; }
  if (code == 401) Serial.println("        signature rejected - secret or clock");
  camSerial.print(PHOTOLINK_NAK);
  return false;
}
#endif  // ARDUINO
