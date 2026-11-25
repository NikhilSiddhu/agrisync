#pragma once
/*
 * The 1.7 link's transport-free half (PROTOCOL.md 1.7, items 1 and 9), shared by the cellular
 * Modem (modem.h, the field) and the bench WiFi link (wifilink.h, TRANSPORT=1). One copy of:
 *
 *   signing   X-Sig: <ts>.<hex HMAC-SHA256(key32, "<ts>." + body)>; a GET signs its path+query
 *             exactly as sent. The key is the 32-byte device key from NVS ps17/hkey, never printed.
 *   checks    what refuses a call before anything is sent (EKEY, EARG, ELONG, ETOOBIG, ENOCLOCK).
 *   the Date  rule at noteDate, and the server-Date clock run on by millis().
 *
 * A link derives from Link17<itself> and supplies:
 *   long clockNow();                                    the time to sign with, 0 if none
 *   int  exchange17(a, b, body, len, pfx, sig, out, cap) one signed exchange with _host17 (GET when
 *                                                       body is null), _lastDate set, noteDate(st) on
 *                                                       an HTTP status
 */
#if __has_include(<Arduino.h>)
#include <Arduino.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "modemctl.h"       // MODEM_E* results
#include "reply.h"          // parseHttpDate
#include "mbedtls/md.h"

// Anything before 2025-01-01 means the clock was never set.
#define MODEM_EPOCH_FLOOR 1735689600L
#define MODEM_BATCH_PATH "/api/v1/sensors/readings/batch"
#define MODEM_PHOTO_PATH "/api/v1/photos"

template <class Link>
class Link17 {
public:
  /* True once NTP has set the link's clock this power-up. Only then is its
     time worth copying to the board (main.cpp syncClock). */
  bool timeSynced() const { return _timeSynced; }

  /* Take a server's Date header ("Wed, 25 Nov 2026 06:00:00 GMT") as the time now. False, and the
     clock unchanged, when it does not parse or is implausible. */
  bool adoptDate(const char *httpDate) {
    int64_t t = httpDate ? parseHttpDate(httpDate) : -1;
    if (t < MODEM_EPOCH_FLOOR || t > 0x7FFFFFFFLL) return false;
    _dateEpoch = (long)t;
    _dateMs = millis();
    _dateKnown = true;
    return true;
  }

  /* Every cut (CPOF, PWRKEY, the supply, a WiFi drop) calls this: NTP is asked again and a Date is
     needed again. */
  void forgetClock() {
    _timeSynced = false;
    _dateKnown = false;
  }

  /* The Date header of the last postBatch / getSigned17 / postPhoto17 response; "" when it had none. */
  const char *lastDate() const { return _lastDate; }

  /* Host (no scheme, no path) and the 64-hex-digit device key for getSigned17 / postPhoto17. */
  bool setLink17(const char *host, const char *keyHex) {
    uint8_t k[32];
    if (!host || !atSafe(host) || strlen(host) >= sizeof _host17 || strchr(host, '/') || !decodeKey(keyHex, k)) {
      memset(k, 0, sizeof k);
      return false;
    }
    memcpy(_key17, k, sizeof k);
    memset(k, 0, sizeof k);
    strcpy(_host17, host);
    _keySet = true;
    return true;
  }

  /*
   * GET pathAndQuery (e.g. "/api/v1/firmware/chunk?v=1.7.1&off=5&len=9&device=<id>") from the
   * setLink17 host.
   *
   *   header:  X-Sig: <ts>.<hex HMAC-SHA256(key, "<ts>." + pathAndQuery)>
   *
   * pathAndQuery is signed exactly as sent; a bare path is signed without a '?'. The Pi checks the
   * GET's ts against +-900 s with no ts=0 exemption, so with no clock (clockNow() == 0) nothing is
   * sent and MODEM_ENOCLOCK comes back. A 401 with a Date: that Date is adopted (lastDate() has it)
   * and the caller retries once. Other Dates follow the rule at noteDate.
   *
   * out (cap) gets the body, "" on failure. Returns the HTTP status, a transport status, or
   * MODEM_EBIG (body needs more than cap-1) / EFAIL / EDNS / EKEY / ENOCLOCK / EARG / ELONG.
   */
  int getSigned17(const char *pathAndQuery, char *out, size_t cap) {
    if (out && cap) out[0] = 0;
    if (!_keySet) return MODEM_EKEY;
    if (!pathAndQuery || pathAndQuery[0] != '/' || !atSafe(pathAndQuery)) return MODEM_EARG;
    if (!urlFits(pathAndQuery, "")) return MODEM_ELONG;
    long ts = self().clockNow();
    if (ts <= 0) return MODEM_ENOCLOCK;
    char pfx[16];
    int pl = snprintf(pfx, sizeof pfx, "%ld.", ts);
    char sig[65];
    if (!hmacRaw(_key17, sizeof _key17, (const uint8_t *)pfx, (size_t)pl,
                 (const uint8_t *)pathAndQuery, strlen(pathAndQuery), sig))
      return MODEM_EFAIL;
    return self().exchange17(pathAndQuery, "", nullptr, 0, pfx, sig, out, cap);
  }

  /*
   * POST one base64 photo to MODEM_PHOTO_PATH?<query> (query: "device=<id>&name=&enc=b64&aec=&agc=
   * &mean=&tries=&psram=", a leading '?' tolerated), Content-Type text/plain.
   *
   *   header:  X-Sig: <ts>.<hex HMAC-SHA256(key, "<ts>." + body)>    ts = clockNow(), 0 with no clock
   *
   * The body goes from the caller's buffer (no copy). Dates follow the rule at noteDate.
   * modemPhotoOutcome() says what the result means: 201 / 200 done; 400 / 413 / 507 final; 401 and
   * transport errors retry. A 2xx is returned as it is even when its reply is bigger than cap (out "",
   * the cut traced): the photo is stored, and MODEM_EBIG would have it sent again. Otherwise returns
   * as getSigned17, or MODEM_ETOOBIG over 60000 bytes; no clock is not an error here.
   */
  int postPhoto17(const char *query, const uint8_t *b64, size_t len, char *out, size_t cap) {
    if (out && cap) out[0] = 0;
    if (!_keySet) return MODEM_EKEY;
    if (query && *query == '?') query++;
    if (!query || !*query || !atSafe(query) || !b64 || !len) return MODEM_EARG;
    if (len > 60000) return MODEM_ETOOBIG;
    if (!urlFits(MODEM_PHOTO_PATH "?", query)) return MODEM_ELONG;
    char pfx[16];
    int pl = snprintf(pfx, sizeof pfx, "%ld.", self().clockNow());
    char sig[65];
    if (!hmacRaw(_key17, sizeof _key17, (const uint8_t *)pfx, (size_t)pl, b64, len, sig)) return MODEM_EFAIL;
    return self().exchange17(MODEM_PHOTO_PATH "?", query, b64, len, pfx, sig, out, cap);
  }

protected:
  static constexpr size_t URL_CMD_MAX = 320;

  /* postBatch's checks and signature, before anything is sent: pfx gets "<sendEpoch>.", sig the hex
     HMAC over pfx + json. 0, or MODEM_EKEY / EFAIL / ETOOBIG (in that order). The key is wiped. */
  static int signBatch(const char *keyHex, const char *host, const char *json, size_t len, uint32_t sendEpoch,
                       char pfx[16], char sig[65]) {
    uint8_t key[32];
    if (!decodeKey(keyHex, key)) return MODEM_EKEY;
    if (!host || !*host || !json || !len) { memset(key, 0, sizeof key); return MODEM_EFAIL; }
    if (len > 60000) { memset(key, 0, sizeof key); return MODEM_ETOOBIG; }
    int pl = snprintf(pfx, 16, "%lu.", (unsigned long)sendEpoch);
    bool signedOk = hmacRaw(key, sizeof key, (const uint8_t *)pfx, (size_t)pl,
                            (const uint8_t *)json, len, sig);
    memset(key, 0, sizeof key);
    return signedOk ? 0 : MODEM_EFAIL;
  }

  /* The Date rule, every 1.7 reply (batch, GET, photo): a 401's Date always resets the clock, since
     ours was wrong; any other reply's Date is taken only when the box has no clock, so NTP or an
     earlier Date is never overwritten. After a cut, a 2xx batch reply is how the time comes back. */
  void noteDate(int st) {
    if (st == 401) {
      if (adoptDate(_lastDate)) _timeSynced = false;
    } else if (!_timeSynced && !_dateKnown) {
      adoptDate(_lastDate);
    }
  }

  /* The server-Date clock: the last adopted Date run on by millis(); 0 when none this power-up. */
  long dateClock() const {
    return _dateKnown ? _dateEpoch + (long)((uint32_t)(millis() - _dateMs) / 1000u) : 0;
  }

  static int hexNib(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  }

  /* Exactly 64 hex digits -> 32 bytes. */
  static bool decodeKey(const char *hex, uint8_t out[32]) {
    if (!hex) return false;
    for (int i = 0; i < 32; i++) {
      int hi = hexNib(hex[2 * i]);
      if (hi < 0) return false;
      int lo = hexNib(hex[2 * i + 1]);
      if (lo < 0) return false;
      out[i] = (uint8_t)(hi << 4 | lo);
    }
    return hex[64] == 0;
  }

  /* Printable ASCII with no space, '"' or '\': safe inside an AT string and a URL. Non-empty. */
  static bool atSafe(const char *s) {
    if (!*s) return false;
    for (; *s; s++)
      if (*s < 0x21 || *s > 0x7E || *s == '"' || *s == '\\') return false;
    return true;
  }

  /* The cellular AT+HTTPPARA="URL","https://<host><a><b>" limit; the bench link keeps it so a URL
     that works on the desk works in the field. */
  bool urlFits(const char *a, const char *b) const {
    return 19 + 8 + strlen(_host17) + strlen(a) + strlen(b) + 1 < URL_CMD_MAX;
  }

  static bool hmacRaw(const uint8_t *key, size_t klen, const uint8_t *a, size_t alen,
                      const uint8_t *b, size_t blen, char hex[65]) {
    uint8_t out[32];
    mbedtls_md_context_t ctx;
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    mbedtls_md_init(&ctx);
    bool ok = info && mbedtls_md_setup(&ctx, info, 1) == 0 &&      // 1 = HMAC mode
              mbedtls_md_hmac_starts(&ctx, key, klen) == 0 &&
              mbedtls_md_hmac_update(&ctx, a, alen) == 0 &&
              mbedtls_md_hmac_update(&ctx, b, blen) == 0 &&
              mbedtls_md_hmac_finish(&ctx, out) == 0;
    mbedtls_md_free(&ctx);
    hex[0] = 0;
    if (!ok) return false;
    for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", out[i]);
    memset(out, 0, sizeof out);
    return true;
  }

  bool _timeSynced = false;
  bool _dateKnown = false;   // _dateEpoch was a server Date at millis() == _dateMs, this power-up
  long _dateEpoch = 0;
  uint32_t _dateMs = 0;
  char _lastDate[40] = {0};
  bool _keySet = false;      // setLink17
  uint8_t _key17[32] = {0};
  char _host17[65] = {0};

private:
  Link &self() { return static_cast<Link &>(*this); }
};
