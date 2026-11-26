#pragma once
/*
 * The bench link (TRANSPORT=1, env bench_wifi): Board A on the desk over WiFi to mock_server.py,
 * plain HTTP to PI_HOST ("<Mac IP>:<port>"). Bench only; the field build (TRANSPORT=2) never
 * includes this file.
 *
 * The 1.7 calls are the modem's: setLink17, getSigned17, postPhoto17 and the batch signing come
 * from link17.h, the same code the cellular Modem runs, so the same X-Sig, the same pre-send checks
 * and the same Date rule (noteDate). Only the exchange differs: HTTPClient here, AT+HTTP* there.
 * The device key is the one in NVS ps17/hkey, passed in by main.cpp as on the field build; nothing
 * secret is compiled in, and the key never reaches a log.
 *
 * The clock: SNTP stands in for the modem's AT+CNTP (one real sync per connect; forgetClock() on a
 * drop asks again), else a server Date adopted under the same rule, run on by millis().
 */
#if !defined(TRANSPORT) || TRANSPORT != 1
#error "wifilink.h is bench-only: it compiles only with TRANSPORT=1 (env bench_wifi), never the field build"
#endif

#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <esp_sntp.h>
#include <time.h>

#include "link17.h"
#include "modem.h"          // MODEM_AT_*, modemDelay (the watchdog hook)

class WifiLink : public Link17<WifiLink> {
  friend class Link17<WifiLink>;   // getSigned17 / postPhoto17 call exchange17
public:
  WifiLink(const char *ssid, const char *pass) : _ssid(ssid), _pass(pass) {}

  void begin(unsigned long) {
    WiFi.persistent(false);          // the credentials stay out of the WiFi NVS area
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    sntp_set_time_sync_notification_cb(onNtp);
  }

  bool connected() const { return WiFi.status() == WL_CONNECTED; }

  /* Join the network, waiting up to waitMs (0: start joining and return at once). */
  bool connect(uint32_t waitMs) {
    if (connected()) return true;
    if (!_joining) { WiFi.begin(_ssid, _pass); _joining = true; _joinMs = millis(); }
    else if ((uint32_t)(millis() - _joinMs) > 30000u) { WiFi.disconnect(); WiFi.begin(_ssid, _pass); _joinMs = millis(); }
    uint32_t t0 = millis();
    while (!connected() && (uint32_t)(millis() - t0) < waitMs) modemDelay(250);
    if (connected()) {
      _joining = false;
      Serial.printf("[wifi] up, %s rssi %d\n", WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
      return true;
    }
    return false;
  }

  /* The bench's "cut": leave the network and forget the clock, as a modem power cut does. */
  void disconnect() {
    WiFi.disconnect();
    _joining = false;
    forgetClock();
  }

  /* SNTP for the modem's AT+CNTP: a real sync is asked for each time the clock was forgotten. The
     synced time, or 0 (the Date rule is then the only way the time comes back, as on the field). */
  long syncTime() {
    if (_timeSynced) {
      long t = sysTime();
      if (t) return t;
    }
    s_ntpOk = false;
    configTime(0, 0, "pool.ntp.org", "time.google.com", "in.pool.ntp.org");   // UTC
    uint32_t t0 = millis();
    while (!s_ntpOk && (uint32_t)(millis() - t0) < 15000u) modemDelay(250);
    long t = s_ntpOk ? sysTime() : 0;
    if (t) _timeSynced = true;
    return t;
  }

  /* The clock the 1.7 link signs with: SNTP once synced, else a server Date; 0 when neither. */
  long clockNow() {
    if (_timeSynced) {
      long t = sysTime();
      if (t) return t;
    }
    return dateClock();
  }

  /* RSSI as the modem's CSQ (0..31, 99 unknown), so main.cpp's dBm mapping stays one line. */
  int signal() {
    if (!connected()) return 99;
    int csq = ((int)WiFi.RSSI() + 113) / 2;
    return csq < 0 ? 0 : csq > 31 ? 31 : csq;
  }

  // The modem's housekeeping has nothing to do over WiFi.
  bool configureLink(bool) { return true; }   // plain HTTP to the desk; no Access token on the bench
  void sleepAllowed(bool) {}

  /*
   * POST one batch to http://host MODEM_BATCH_PATH, signed as Modem::postBatch (signBatch, link17.h).
   * reply and dateHdr as there: the Date is copied whatever the status, the body only when it fits
   * (MODEM_EBIG otherwise). Returns the HTTP status, or MODEM_EFAIL when no HTTP answer came.
   */
  int postBatch(const char *host, const char *json, size_t len, const char *keyHex, uint32_t sendEpoch,
                char *reply, size_t cap, char *dateHdr, size_t dcap) {
    if (reply && cap) reply[0] = 0;
    if (dateHdr && dcap) dateHdr[0] = 0;
    char pfx[16], sig[65];
    int se = signBatch(keyHex, host, json, len, sendEpoch, pfx, sig);
    if (se) return se;
    _lastDate[0] = 0;
    char url[URL_CMD_MAX];
    int n = snprintf(url, sizeof url, "http://%s" MODEM_BATCH_PATH, host);
    if (n < 0 || (size_t)n >= sizeof url) return MODEM_ELONG;
    int st = request(url, "application/json", (const uint8_t *)json, len, pfx, sig, reply, cap, false);
    if (dateHdr && dcap) {
      size_t k = strlen(_lastDate);
      if (k > dcap - 1) k = dcap - 1;
      memcpy(dateHdr, _lastDate, k);
      dateHdr[k] = 0;
    }
    return st;
  }

private:
  /* One signed 1.7 exchange with the setLink17 host (link17.h calls this). */
  int exchange17(const char *a, const char *b, const uint8_t *body, size_t len, const char *pfx,
                 const char *sig, char *out, size_t cap) {
    _lastDate[0] = 0;
    char url[URL_CMD_MAX];
    int n = snprintf(url, sizeof url, "http://%s%s%s", _host17, a, b);
    if (n < 0 || (size_t)n >= sizeof url) return MODEM_ELONG;
    return request(url, "text/plain", body, len, pfx, sig, out, cap, body != nullptr);
  }

  /* GET (body null) or POST; X-Sig: pfx+sig. _lastDate gets the Date and noteDate runs on any HTTP
     status. out gets the body when it fits; a POST's 2xx keeps its status when it does not (the photo
     is stored), anything else becomes MODEM_EBIG, as on the modem. */
  int request(const char *url, const char *ctype, const uint8_t *body, size_t len, const char *pfx,
              const char *sig, char *out, size_t cap, bool keep2xx) {
    if (!connected()) return MODEM_EFAIL;
    WiFiClient client;
    HTTPClient http;
    http.setReuse(false);
    // One call can block here up to 10 s (connect) + 30 s (read) with no watchdog check-in. That
    // is bench-only (TRANSPORT=1, guarded above) and stays under the 60 s TWDT (SUP_TWDT_MS); the
    // field modem path checks in through modemDelay instead.
    http.setConnectTimeout(10000);
    http.setTimeout(30000);
    if (!http.begin(client, url)) return MODEM_EFAIL;
    static const char *hdrs[] = {"Date"};
    http.collectHeaders(hdrs, 1);
    char xsig[16 + 65];
    snprintf(xsig, sizeof xsig, "%s%s", pfx, sig);
    http.addHeader("X-Sig", xsig);
    int st;
    if (body) {
      http.addHeader("Content-Type", ctype);
      st = http.POST(const_cast<uint8_t *>(body), len);
    } else {
      st = http.GET();
    }
    if (st < 100 || st > 599) { http.end(); return MODEM_EFAIL; }   // no HTTP answer (refused, timeout)

    strlcpy(_lastDate, http.header("Date").c_str(), sizeof _lastDate);
    noteDate(st);
    if (out && cap) {
      String r = http.getString();
      if (r.length() >= cap) {
        if (!(keep2xx && st >= 200 && st <= 299)) st = MODEM_EBIG;
      } else {
        memcpy(out, r.c_str(), r.length() + 1);
      }
    }
    http.end();
    return st;
  }

  static long sysTime() {
    time_t t = time(nullptr);
    return (t < MODEM_EPOCH_FLOOR || (int64_t)t > 0x7FFFFFFFLL) ? 0 : (long)t;
  }

  static void onNtp(struct timeval *) { s_ntpOk = true; }
  static inline volatile bool s_ntpOk = false;

  const char *_ssid;
  const char *_pass;
  bool _joining = false;
  uint32_t _joinMs = 0;
};
