#pragma once
/*
 * SIMCOM A7670C over UART2, signed HTTP(S) to the AgriSync ingest endpoint.
 *
 * REPLACES the version written from the SIM7080 manual before the hardware
 * arrived. Every command in that file (AT+CNACT, AT+SHCONF, AT+SHCONN,
 * AT+SHREQ) returns ERROR on an A7670C. Verified: AT+CNACT? gives a bare
 * ERROR with CMEE=2 set, while AT+HTTPINIT gives OK.
 *
 * v2 fixed two parsing bugs found on the first live run:
 *   - the reader returned the instant "+HTTPACTION:" matched, before the
 *     " 1,201,132" that follows it, so every POST reported -1.
 *   - localIP() looked for quotes. This firmware answers
 *     "+CGPADDR: 1,100.66.107.166" with none.
 *
 * 1.7 (Task 8) reads the modem a whole line at a time (waitLine):
 *   - F7: a reply of ERROR, +CME ERROR or +CMS ERROR ends any wait at once.
 *     The old reader looked only for OK and sat out the whole timeout (up to
 *     90 s on HTTPACTION) on every refusal.
 *   - F8: settle() stops after 2 s however long the modem babbles. The old one
 *     waited for 200 ms of quiet, which a chattering modem never gives.
 *
 * HTTPS (F3 of the review, research.md): error 715 against Cloudflare is a
 * failed handshake, and this modem sends no SNI unless told to, which
 * Cloudflare requires. configureLink(true) turns SNI on and lets the modem offer
 * every TLS version it has (sslversion 4 = ALL), so it negotiates the highest
 * Cloudflare accepts; the bench (B10) records whether that is enough. configureLink(false) is the old
 * plain HTTP, which is still safe: each payload is signed with HMAC-SHA256,
 * so watching the traffic lets nobody forge a reading.
 *
 * postBatch() is the 1.7 send. getSigned(), postBinary() and postJson() are the
 * 1.6 paths main.cpp still calls; Task 13 moves main.cpp onto postBatch.
 *
 * WIRING
 *   ESP32 GPIO26 (TX2) -> modem RXD
 *   ESP32 GPIO27 (RX2) <- modem TXD
 *   GPIO13 -> DTR (sleep), GPIO4 -> PWRKEY through an NPN, GPIO23 -> supply switch
 *   common ground, modem on its own supply with 1000uF at its pins
 *
 * POWER
 *   The A7670C draws up to 2A in bursts. A supply that sags resets it
 *   mid-request, which looks exactly like a firmware bug and is not one.
 *
 * ANTENNA
 *   Attached before power, every time.
 */

#if __has_include(<Arduino.h>)
#include <Arduino.h>
#endif
#if __has_include(<Preferences.h>)
#include <Preferences.h>
#endif
#include "config.h"
#include "modemctl.h"
#include "reply.h"          // parseHttpDate
#include "mbedtls/md.h"
#include "mbedtls/base64.h"

/*
 * Images go over the wire base64 encoded. Measured, not assumed: a JPEG sent
 * raw through AT+HTTPDATA arrives with the SAME byte count and a valid JPEG
 * header, but a different hash - so the modem is substituting byte values in
 * flight, not dropping them. JSON readings never hit this because they are
 * plain ASCII.
 *
 * Base64 puts the image in that same safe character set. It costs 33% more
 * data (a 45KB image becomes 60KB, roughly 5.5MB/day at 15 minute intervals)
 * which is nothing on a data SIM, and it removes a whole class of problem.
 *
 * Encoded in 3072-byte chunks. That is a multiple of 3, so each chunk encodes
 * cleanly with no padding until the last one, and the pieces concatenate to
 * exactly base64(whole image). Chunking keeps a 60KB string off the heap.
 */
#define B64_CHUNK_IN  3072
#define B64_CHUNK_OUT 4100

#ifndef MODEM_TRACE
#define MODEM_TRACE 0
#endif

// Anything before 2025-01-01 means the clock was never set.
#define MODEM_EPOCH_FLOOR 1735689600L

// command() results
#define MODEM_AT_OK 1
#define MODEM_AT_TIMEOUT 0
#define MODEM_AT_ERROR (-1)

// postBatch() results other than an HTTP status (MODEM_E*) are in modemctl.h: the ladder reads them.

#define MODEM_LINE_MAX 200          // longest modem line judged; longer ones are noise
#define MODEM_SETTLE_MAX_MS 2000u   // F8
#define MODEM_BATCH_PATH "/api/v1/sensors/readings/batch"
#define MODEM_PHOTO_PATH "/api/v1/photos"
#define MODEM_NVS_NS "ps17"         // cfid / cfsec: the Cloudflare Access service token, set on the bench

// The supply switch's ON level. HIGH until the bench says the P-FET stage inverts.
#ifndef MODEM_EN_ON
#define MODEM_EN_ON HIGH
#endif

/*
 * Watchdog check-ins. Several waits here are longer than the supervisor's 60 s task watchdog
 * (HTTPACTION 90 s, AT+COPS=0 60 s, CGATT + CGACT about 65 s), so every wait and pause in this file
 * goes through modemDelay(), which calls the hook at least every 500 ms. The timeouts are unchanged.
 * main.cpp sets the hook to supCheckIn(T_COMMS), the comms task's check-in on its user-handle
 * TWDT entry (not esp_task_wdt_reset); with none set nothing is called.
 */
typedef void (*ModemFeedFn)();
inline ModemFeedFn &modemFeedSlot() { static ModemFeedFn f = nullptr; return f; }
inline void modemSetFeedHook(ModemFeedFn f) { modemFeedSlot() = f; }
inline void modemFeed() { ModemFeedFn f = modemFeedSlot(); if (f) f(); }
inline void modemDelay(uint32_t ms) {
  while (ms) {
    uint32_t d = ms > 500 ? 500 : ms;
    delay(d);
    ms -= d;
    modemFeed();
  }
}

class Modem {
public:
  Modem(HardwareSerial &port, int rxPin, int txPin, const char *apn)
      : _s(port), _rx(rxPin), _tx(txPin), _apn(apn) {}

  void begin(uint32_t baud = 115200) {
    _s.begin(baud, SERIAL_8N1, _rx, _tx);
    modemDelay(200);
  }

  /* One command, one answer. OK -> MODEM_AT_OK; ERROR, +CME ERROR or +CMS ERROR -> MODEM_AT_ERROR the
     moment it arrives (F7); nothing decisive within timeout -> MODEM_AT_TIMEOUT. The other lines of the
     answer go to out (when given), joined by '\n' and cut to cap. */
  int command(const char *cmd, uint32_t timeout, char *out = nullptr, size_t cap = 0) {
    drain();
    traceCmd(cmd);
    _s.print(cmd); _s.print("\r\n");
    int r = waitLine(nullptr, WL_OKENDS | WL_COLLECT, timeout, out, cap);
    settle(r == WL_TIMEOUT ? 200 : 20);
    return r == WL_OK ? MODEM_AT_OK : r == WL_ERROR ? MODEM_AT_ERROR : MODEM_AT_TIMEOUT;
  }

  /* The A7670 ignores the first few bytes after power-up, so be patient
     rather than clever. */
  bool sync(uint8_t attempts = 15) {
    for (uint8_t i = 0; i < attempts; i++) {
      if (at("AT", 1000)) {
        at("ATE0", 1000);          // stop it echoing our own commands back
        at("AT+CMEE=2", 1000);     // verbose errors, worth having
        return true;
      }
      modemDelay(800);
    }
    return false;
  }

  bool answersAt() { return command("AT", 1000) == MODEM_AT_OK; }

  bool simReady()   { return atContains("AT+CPIN?", "READY", 5000); }
  bool registered() { return atContains("AT+CREG?", ",1", 3000)
                          || atContains("AT+CREG?", ",5", 3000); }
  bool attached()   { return atContains("AT+CGATT?", "+CGATT: 1", 8000); }

  /* The LTE registration stat from "+CEREG: <n>,<stat>[,...]": 1 home, 5 roaming, 3 denied, 0/2/4
     not yet. -1 when there is no readable answer. */
  int regStat() {
    char r[128];
    if (command("AT+CEREG?", 3000, r, sizeof r) != MODEM_AT_OK) return -1;
    const char *p = strstr(r, "+CEREG:");
    if (!p) return -1;
    p = strchr(p, ',');
    if (!p) return -1;
    p++;
    while (*p == ' ') p++;
    if (*p < '0' || *p > '9') return -1;
    return atoi(p);
  }

  /* Context 1 active. */
  bool pdpUp() { return atContains("AT+CGACT?", "+CGACT: 1,1", 3000); }

  /* Ask for packet data: APN, attach, activate. Every refusal ends at once (F7). */
  void activatePdp() {
    char buf[96];
    snprintf(buf, sizeof(buf), "AT+CGDCONT=1,\"IP\",\"%s\"", _apn);
    command(buf, 5000);
    command("AT+CGATT=1", 20000);
    command("AT+CGACT=1,1", 30000);
  }

  int signal() {
    String r;
    if (!atRead("AT+CSQ", r, 3000)) return 99;
    int i = r.indexOf("+CSQ:");
    if (i < 0) return 99;
    return r.substring(i + 6, r.indexOf(',', i)).toInt();   // 0-31, 99 = none
  }

  /*
   * Bring up packet data, and recover it if it has dropped (1.6; the 1.7
   * ladder in modemctl.h replaces it when Task 13 rewrites main.cpp).
   */
  bool dataUp() {
    char buf[96];
    snprintf(buf, sizeof(buf), "AT+CGDCONT=1,\"IP\",\"%s\"", _apn);
    at(buf, 5000);

    for (int i = 0; i < 6; i++) { if (attached()) return true; modemDelay(2500); }

    trace("--", "not attached, asking");
    at("AT+CGATT=1", 20000);
    for (int i = 0; i < 6; i++) { if (attached()) return true; modemDelay(2500); }

    trace("--", "still not attached, cycling the radio");
    at("AT+CFUN=0", 15000);
    modemDelay(3000);
    at("AT+CFUN=1", 15000);
    modemDelay(8000);
    for (int i = 0; i < 15; i++) { if (attached()) return true; modemDelay(2500); }

    return false;
  }

  /* +CGPADDR: 1,100.66.107.166,254.128...    no quotes on this firmware */
  String localIP() {
    String r;
    atRead("AT+CGPADDR=1", r, 3000);
    int i = r.indexOf("+CGPADDR:");
    if (i < 0) return "";
    int c1 = r.indexOf(',', i);
    if (c1 < 0) return "";

    int c2 = r.indexOf(',', c1 + 1);
    int nl = r.indexOf('\n', c1);
    int end = r.length();
    if (c2 > 0)               end = c2;
    if (nl > 0 && nl < end)   end = nl;
    return r.substring(c1 + 1, end);
  }

  // -------------------------------------------------------------------------
  // Link settings (1.7)
  // -------------------------------------------------------------------------

  /*
   * Once per attach. https: SNI on and every TLS version (4 = ALL) for SSL context 0 (postBatch
   * binds the HTTP session to it). Always: AT+CTZU=1, so the network may set
   * the clock. epoch() takes the zone back off, so the result is UTC either way.
   * Also loads the Cloudflare Access token from NVS. True when every command
   * was taken.
   */
  bool configureLink(bool https) {
    _https = https;
    bool ok = true;
    if (https) {
      // authmode stays at its default, 0: no server verification. That is a decision, not an
      // oversight. Settings and OTA images are ECDSA-signed and checked on the box, so a forged
      // server can change nothing; the ack (ack_through) is unauthenticated, and a forged ack can only
      // make the box drop readings it has sent: an accepted risk. Pinning a CA was rejected: a
      // Cloudflare CA rotation would cut the never-cabled box off for the whole season, its only OTA
      // path included. TLS here hides the Access token and the readings from the path, no more.
      if (command("AT+CSSLCFG=\"enableSNI\",0,1", 5000) != MODEM_AT_OK) ok = false;
      if (command("AT+CSSLCFG=\"sslversion\",0,4", 5000) != MODEM_AT_OK) ok = false;   // 4 = ALL
    }
    if (command("AT+CTZU=1", 3000) != MODEM_AT_OK) ok = false;
    loadAccess();
    return ok;
  }

  /*
   * true: the modem may sleep (AT+CSCLK=1, then DTR high).
   * false: wake it (DTR low, give the UART 50 ms) and keep it awake (AT+CSCLK=0).
   */
  void sleepAllowed(bool allowed) {
    pinMode(PIN_MODEM_DTR, OUTPUT);
    if (allowed) {
      command("AT+CSCLK=1", 2000);
      digitalWrite(PIN_MODEM_DTR, HIGH);
    } else {
      digitalWrite(PIN_MODEM_DTR, LOW);
      modemDelay(50);
      command("AT+CSCLK=0", 2000);
    }
  }

  /* Orderly power-down before the supply is cut. 2 s at most whatever the modem does; no settle.
     The clock goes with the power: it is learned again after (forgetClock). */
  void cpof() {
    forgetClock();
    drain();
    traceCmd("AT+CPOF");
    _s.print("AT+CPOF"); _s.print("\r\n");
    waitLine(nullptr, WL_OKENDS, 2000);
  }

  // -------------------------------------------------------------------------
  // Clock. The modem keeps UTC from its NTP sync. 1.7 signs the send time,
  // and an unsynced box sends ts=0 (the server skips the window for it).
  // -------------------------------------------------------------------------

  long epoch() {
    String r;
    if (!atRead("AT+CCLK?", r, 5000)) return 0;
    int q = r.indexOf('"');
    if (q < 0) return 0;

    int yy = r.substring(q + 1,  q + 3).toInt();
    int mo = r.substring(q + 4,  q + 6).toInt();
    int dd = r.substring(q + 7,  q + 9).toInt();
    int hh = r.substring(q + 10, q + 12).toInt();
    int mi = r.substring(q + 13, q + 15).toInt();
    int ss = r.substring(q + 16, q + 18).toInt();

    int tzq = 0;
    char sign = r.charAt(q + 18);
    if (sign == '+' || sign == '-') {
      tzq = r.substring(q + 19, q + 21).toInt();
      if (sign == '-') tzq = -tzq;
    }

    struct tm t = {};
    t.tm_year = (2000 + yy) - 1900;
    t.tm_mon  = mo - 1;
    t.tm_mday = dd;
    t.tm_hour = hh;
    t.tm_min  = mi;
    t.tm_sec  = ss;

    long utc = mktime(&t) - (long)tzq * 15 * 60;

    // "70/01/01" is the unset default. Checking the result is plausible beats
    // guessing at year ranges - 70 parsed as 2070 slipped through once.
    return (utc < MODEM_EPOCH_FLOOR) ? 0 : utc;
  }

  /*
   * Returns a usable epoch.
   *
   * Forces one real NTP sync per boot rather than trusting whatever the clock
   * already reads. A clock can be plausible and still wrong: this modem once
   * sat 8 hours fast, which passes every sanity check and fails every
   * signature. After the first successful sync we trust it for the session.
   *
   * 1.6 turned CTZU off here, after an offset that seemed to land on top of
   * the NTP result. 1.7 sets AT+CTZU=1 in configureLink() and reads the clock
   * through epoch(), which removes whatever zone CCLK reports, so a network
   * zone cannot skew the UTC it returns. NTP is asked for UTC (",0").
   */
  long syncTime() {
    long t = epoch();
    if (t && _timeSynced) return t;        // already synced this boot

    at("AT+CNTPCID=1", 3000);   // ERROR on some firmware, harmless

    const char *servers[] = { "pool.ntp.org", "time.google.com", "in.pool.ntp.org" };
    for (auto s : servers) {
      char buf[64];
      snprintf(buf, sizeof(buf), "AT+CNTP=\"%s\",0", s);   // 0 = give us UTC
      at(buf, 5000);

      /*
       * AT+CNTP answers OK the moment it accepts the command, and reports
       * the actual outcome much later as a "+CNTP: 0" URC. Waiting only for
       * the OK reads the clock before the sync has landed - which cost a
       * failed POST on every boot until this was fixed.
       */
      char r[48];
      drain();
      traceCmd("AT+CNTP");
      _s.print("AT+CNTP"); _s.print("\r\n");
      int got = waitLine("+CNTP:", 0, 45000, r, sizeof r);
      trace("<<", r);
      settle(20);

      if (got != WL_MATCH) continue;               // no result, try the next server
      if (strncmp(r, "+CNTP: 0", 8) != 0) continue;   // non-zero means it failed

      modemDelay(300);
      t = epoch();
      if (t) { _timeSynced = true; return t; }
    }

    // NTP failed. Fall back to whatever the clock says, but do not mark it
    // synced, so the next attempt tries again.
    return epoch();
  }

  /* True once NTP has set the modem's clock this power-up. Only then is its
     time worth copying to the board (main.cpp adoptModemClock). */
  bool timeSynced() const { return _timeSynced; }

  /* The clock the 1.7 link signs with: the modem's NTP-synced clock, else a server Date adopted this
     power-up, run on by millis(); 0 when neither is known. */
  long clockNow() {
    if (_timeSynced) {
      long t = epoch();
      if (t) return t;
    }
    if (_dateKnown) return _dateEpoch + (long)((uint32_t)(millis() - _dateMs) / 1000u);
    return 0;
  }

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

  /* Every cut (CPOF, PWRKEY, the supply) calls this: NTP is asked again and a Date is needed again. */
  void forgetClock() {
    _timeSynced = false;
    _dateKnown = false;
  }

  /* The Date header of the last postBatch / getSigned17 / postPhoto17 response; "" when it had none. */
  const char *lastDate() const { return _lastDate; }

  // -------------------------------------------------------------------------
  // The 1.7 send
  // -------------------------------------------------------------------------

  /*
   * POST one batch to MODEM_BATCH_PATH on host, over HTTPS when configureLink(true) ran (the default).
   *
   *   header:  X-Sig: <ts>.<hex HMAC-SHA256(key, "<ts>." + json)>
   *   ts:      sendEpoch, the send time; 0 when the box has no synced clock
   *   key:     64 hex digits, the 32-byte device key
   *
   * Over HTTPS with the NVS token loaded (configureLink), USERDATA also carries
   * CF-Access-Client-Id and CF-Access-Client-Secret, joined by a literal "\r\n"
   * as SIMCom's USERDATA expects. Without both, or over plain HTTP, neither is sent.
   *
   * reply (cap) gets the response body ("" when the read fails); dateHdr (dcap) gets the response's
   * Date header, whatever the status, cut to fit (lastDate() has it too; the Date rule at noteDate
   * may set the clock from it). Either may be null. An empty or failed body carries
   * no ack_through, so nothing is acked and the batch IS sent again next cycle; the server dedupes
   * the repeat by its seq numbers.
   *
   * Returns the HTTP status, a modem status from +HTTPACTION (713/714: DNS; 715: TLS), MODEM_EDNS
   * when the modem refuses with a DNS +CME ERROR, MODEM_EBIG when the body needs more than cap-1
   * bytes (reply "", the Date still read), or MODEM_EFAIL / ETOOBIG / EKEY / ELONG.
   * The HTTP session is always closed (AT+HTTPTERM is the last command) once it was opened.
   */
  int postBatch(const char *host, const char *json, size_t len, const char *keyHex, uint32_t sendEpoch,
                char *reply, size_t cap, char *dateHdr, size_t dcap) {
    if (reply && cap) reply[0] = 0;
    if (dateHdr && dcap) dateHdr[0] = 0;
    uint8_t key[32];
    if (!decodeKey(keyHex, key)) return MODEM_EKEY;
    if (!host || !*host || !json || !len) { memset(key, 0, sizeof key); return MODEM_EFAIL; }
    if (len > 60000) { memset(key, 0, sizeof key); return MODEM_ETOOBIG; }

    char pfx[16];
    int pl = snprintf(pfx, sizeof pfx, "%lu.", (unsigned long)sendEpoch);
    char sig[65];
    bool signedOk = hmacRaw(key, sizeof key, (const uint8_t *)pfx, (size_t)pl,
                            (const uint8_t *)json, len, sig);
    memset(key, 0, sizeof key);
    if (!signedOk) return MODEM_EFAIL;

    _lastDate[0] = 0;
    command("AT+HTTPTERM", 3000);                  // clear any half-open session
    if (command("AT+HTTPINIT", 8000) != MODEM_AT_OK) {
      modemDelay(1000);
      if (command("AT+HTTPINIT", 8000) != MODEM_AT_OK) return MODEM_EFAIL;
    }

    int st = MODEM_EFAIL;
    char cmd[320];
    do {
      if (_https && command("AT+HTTPPARA=\"SSLCFG\",0", 5000) != MODEM_AT_OK) break;
      int n = snprintf(cmd, sizeof cmd, "AT+HTTPPARA=\"URL\",\"%s://%s" MODEM_BATCH_PATH "\"",
                       _https ? "https" : "http", host);
      if (n < 0 || (size_t)n >= sizeof cmd) { st = MODEM_ELONG; break; }
      if (command(cmd, 5000) != MODEM_AT_OK) break;
      if (command("AT+HTTPPARA=\"CONTENT\",\"application/json\"", 5000) != MODEM_AT_OK) break;

      if (_https && _cfId[0] && _cfSec[0])          // the Access token never goes out in clear text
        n = snprintf(cmd, sizeof cmd,
                     "AT+HTTPPARA=\"USERDATA\",\"X-Sig: %s%s\\r\\nCF-Access-Client-Id: %s"
                     "\\r\\nCF-Access-Client-Secret: %s\"", pfx, sig, _cfId, _cfSec);
      else
        n = snprintf(cmd, sizeof cmd, "AT+HTTPPARA=\"USERDATA\",\"X-Sig: %s%s\"", pfx, sig);
      if (n < 0 || (size_t)n >= sizeof cmd) { st = MODEM_ELONG; break; }
      int ud = command(cmd, 5000);
      memset(cmd, 0, sizeof cmd);                  // the Access secret does not linger on the stack
      if (ud != MODEM_AT_OK) break;                // an unsigned POST is pointless

      // The modem answers DOWNLOAD then counts bytes. Anything extra becomes payload.
      snprintf(cmd, sizeof cmd, "AT+HTTPDATA=%u,30000", (unsigned)len);
      drain();
      traceCmd(cmd);
      _s.print(cmd); _s.print("\r\n");
      if (waitLine("DOWNLOAD", WL_PROMPT, 8000) != WL_MATCH) { trace("--", "no DOWNLOAD prompt"); break; }
      // This modem duplicates bytes when fed much more than 4 KB without a pause (see postBinary).
      if (len > 1024) writePaced((const uint8_t *)json, len);
      else _s.write((const uint8_t *)json, len);
      if (waitLine(nullptr, WL_OKENDS, 12000) != WL_OK) { trace("--", "body not accepted"); break; }
      settle(20);

      traceCmd("AT+HTTPACTION=1");
      _s.print("AT+HTTPACTION=1"); _s.print("\r\n");   // 1 = POST
      char line[96];
      int r = waitLine("+HTTPACTION:", 0, 90000, line, sizeof line);   // its first OK is not the answer
      if (r == WL_ERROR) { st = mentionsDns(_lastErr) ? MODEM_EDNS : MODEM_EFAIL; break; }
      if (r != WL_MATCH) { trace("--", "no HTTPACTION response"); break; }
      trace("<<", line);
      long rlen = 0;
      st = actionResult(line, rlen);
      if (st < 100 || st > 599) break;             // a modem status (7xx): no HTTP response to read

      readDate(_lastDate, sizeof _lastDate);
      noteDate(st);
      if (dateHdr && dcap) {
        size_t k = strlen(_lastDate);
        if (k > dcap - 1) k = dcap - 1;
        memcpy(dateHdr, _lastDate, k);
        dateHdr[k] = 0;
      }
      if (reply && cap && rlen > 0) {
        if ((size_t)rlen >= cap) { st = MODEM_EBIG; break; }   // not half a reply that looks whole
        size_t pos = 0;
        bool ok = httpRead(0, rlen, [&](char c) { if (pos + 1 < cap) reply[pos++] = c; });
        reply[ok && pos == (size_t)rlen ? pos : 0] = 0;
      }
    } while (0);

    command("AT+HTTPTERM", 5000);
    return st;
  }

  // -------------------------------------------------------------------------
  // The 1.7 link: signed GET and photo POST (PROTOCOL.md 1.7, item 9)
  // -------------------------------------------------------------------------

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
   * GET pathAndQuery (e.g. "/api/v1/firmware/chunk?v=1.7.1&off=5&len=9") from the setLink17 host,
   * over HTTPS when configureLink(true) ran, with the CF Access headers as postBatch sends them.
   *
   *   header:  X-Sig: <ts>.<hex HMAC-SHA256(key, "<ts>." + pathAndQuery)>
   *
   * pathAndQuery is signed exactly as sent; a bare path is signed without a '?'. The Pi checks the
   * GET's ts against +-900 s with no ts=0 exemption, so with no clock (clockNow() == 0) nothing is
   * sent and MODEM_ENOCLOCK comes back. A 401 with a Date: that Date is adopted (lastDate() has it)
   * and the caller retries once. Other Dates follow the rule at noteDate.
   *
   * out (cap) gets the body, "" on failure. Returns the HTTP status, a 7xx modem status, or
   * MODEM_EBIG (body needs more than cap-1) / EFAIL / EDNS / EKEY / ENOCLOCK / EARG / ELONG.
   */
  int getSigned17(const char *pathAndQuery, char *out, size_t cap) {
    if (out && cap) out[0] = 0;
    if (!_keySet) return MODEM_EKEY;
    if (!pathAndQuery || pathAndQuery[0] != '/' || !atSafe(pathAndQuery)) return MODEM_EARG;
    if (!urlFits(pathAndQuery, "")) return MODEM_ELONG;
    long ts = clockNow();
    if (ts <= 0) return MODEM_ENOCLOCK;
    char pfx[16];
    int pl = snprintf(pfx, sizeof pfx, "%ld.", ts);
    char sig[65];
    if (!hmacRaw(_key17, sizeof _key17, (const uint8_t *)pfx, (size_t)pl,
                 (const uint8_t *)pathAndQuery, strlen(pathAndQuery), sig))
      return MODEM_EFAIL;
    return exchange17(pathAndQuery, "", nullptr, 0, pfx, sig, out, cap);
  }

  /*
   * POST one base64 photo to MODEM_PHOTO_PATH?<query> (query: "device=<id>&name=&enc=b64&aec=&agc=
   * &mean=&tries=&psram=", a leading '?' tolerated), Content-Type text/plain.
   *
   *   header:  X-Sig: <ts>.<hex HMAC-SHA256(key, "<ts>." + body)>    ts = clockNow(), 0 with no clock
   *
   * The body goes from the caller's buffer in paced 256-byte writes (no copy), the watchdog hook
   * called throughout. Dates follow the rule at noteDate. modemPhotoOutcome() says what the result
   * means: 201 / 200 done; 400 / 413 / 507 final; 401 and transport errors retry.
   * A 2xx is returned as it is even when its reply is bigger than cap (out "", the cut traced): the
   * photo is stored, and MODEM_EBIG would have it sent again. Otherwise returns as getSigned17, or
   * MODEM_ETOOBIG over 60000 bytes; no clock is not an error here.
   */
  int postPhoto17(const char *query, const uint8_t *b64, size_t len, char *out, size_t cap) {
    if (out && cap) out[0] = 0;
    if (!_keySet) return MODEM_EKEY;
    if (query && *query == '?') query++;
    if (!query || !*query || !atSafe(query) || !b64 || !len) return MODEM_EARG;
    if (len > 60000) return MODEM_ETOOBIG;
    if (!urlFits(MODEM_PHOTO_PATH "?", query)) return MODEM_ELONG;
    char pfx[16];
    int pl = snprintf(pfx, sizeof pfx, "%ld.", clockNow());
    char sig[65];
    if (!hmacRaw(_key17, sizeof _key17, (const uint8_t *)pfx, (size_t)pl, b64, len, sig)) return MODEM_EFAIL;
    return exchange17(MODEM_PHOTO_PATH "?", query, b64, len, pfx, sig, out, cap);
  }

  // -------------------------------------------------------------------------
  // The 1.6 sends (main.cpp, until Task 13)
  // -------------------------------------------------------------------------

  /*
   * POST one JSON body, signed, over plain HTTP.
   *
   *   header:  X-Sig: <unix_timestamp>.<hex_hmac_sha256>
   *   signed:  "<unix_timestamp>." + body
   *
   * Returns the HTTP status, -1 if the exchange never completed, or -2 if
   * there is no usable clock.
   */
  int postJson(const char *host, const char *path, const String &body,
               const char *hmacSecret, String *reply = nullptr) {
    long ts = syncTime();
    if (!ts) { trace("--", "no clock, cannot sign"); return -2; }

    String sig = hmacHex(hmacSecret, String(ts) + "." + body);
    String hdr = String(ts) + "." + sig;

    char buf[256];

    at("AT+HTTPTERM", 3000);                       // clear any half-open session
    if (!at("AT+HTTPINIT", 8000)) {
      modemDelay(1000);
      if (!at("AT+HTTPINIT", 8000)) return -1;
    }

    snprintf(buf, sizeof(buf), "AT+HTTPPARA=\"URL\",\"http://%s%s\"", host, path);
    if (!at(buf, 5000)) { at("AT+HTTPTERM", 3000); return -1; }

    at("AT+HTTPPARA=\"CONTENT\",\"application/json\"", 5000);

    String h = "AT+HTTPPARA=\"USERDATA\",\"X-Sig: " + hdr + "\"";
    at(h.c_str(), 5000);

    snprintf(buf, sizeof(buf), "AT+HTTPDATA=%u,10000", (unsigned)body.length());
    drain();
    traceCmd(buf);
    _s.print(buf); _s.print("\r\n");
    if (waitLine("DOWNLOAD", WL_PROMPT, 8000) != WL_MATCH) {
      trace("--", "no DOWNLOAD prompt");
      at("AT+HTTPTERM", 3000);
      return -1;
    }

    if (body.length() > 1024) writePaced((const uint8_t *)body.c_str(), body.length());
    else _s.print(body);
    if (waitLine(nullptr, WL_OKENDS, 12000) != WL_OK) {
      trace("--", "body not accepted");
      at("AT+HTTPTERM", 3000);
      return -1;
    }
    settle(20);

    traceCmd("AT+HTTPACTION=1");
    _s.print("AT+HTTPACTION=1"); _s.print("\r\n");     // 1 = POST
    char resp[96];
    if (waitLine("+HTTPACTION:", 0, 60000, resp, sizeof resp) != WL_MATCH) {
      trace("--", "no HTTPACTION response");
      at("AT+HTTPTERM", 3000);
      return -1;
    }
    trace("<<", resp);

    long len = 0;
    int status = actionResult(resp, len);

    // From 1.6.0 the reply carries the Pi's signed settings. Read at most
    // 768 bytes of it: the Pi keeps it well under that.
    if (reply) {
      *reply = "";
      if (status >= 200 && status < 300 && len > 0) readBody(0, len > 768 ? 768 : len, *reply);
    }

    at("AT+HTTPTERM", 5000);
    return status;
  }

  /*
   * GET, signed over the path (1.6.0: firmware pieces). There is no body to
   * sign, so the signature covers "<ts>." + path, query included, which ties
   * it to that one request. The reply, up to maxLen bytes, lands in out.
   */
  int getSigned(const char *host, const String &path, const char *hmacSecret,
                String &out, size_t maxLen) {
    out = "";
    long ts = syncTime();
    if (!ts) { trace("--", "no clock, cannot sign"); return -2; }
    String hdr = String(ts) + "." + hmacHex(hmacSecret, String(ts) + "." + path);

    at("AT+HTTPTERM", 3000);
    if (!at("AT+HTTPINIT", 8000)) {
      modemDelay(1000);
      if (!at("AT+HTTPINIT", 8000)) return -1;
    }
    String u = "AT+HTTPPARA=\"URL\",\"http://" + String(host) + path + "\"";
    if (!at(u.c_str(), 5000)) { at("AT+HTTPTERM", 3000); return -1; }
    String h = "AT+HTTPPARA=\"USERDATA\",\"X-Sig: " + hdr + "\"";
    at(h.c_str(), 5000);

    traceCmd("AT+HTTPACTION=0");
    _s.print("AT+HTTPACTION=0"); _s.print("\r\n");     // 0 = GET
    char resp[96];
    if (waitLine("+HTTPACTION:", 0, 60000, resp, sizeof resp) != WL_MATCH) {
      at("AT+HTTPTERM", 3000);
      return -1;
    }
    trace("<<", resp);
    long len = 0;
    int status = actionResult(resp, len);
    if (status == 200 && len > 0) {
      if ((size_t)len > maxLen) { at("AT+HTTPTERM", 3000); return -4; }
      for (long off = 0; off < len; ) {
        long n = len - off > 1000 ? 1000 : len - off;
        String piece;
        if (!readBody(off, n, piece) || (long)piece.length() != n) { at("AT+HTTPTERM", 3000); return -1; }
        out += piece;
        off += n;
      }
    }
    at("AT+HTTPTERM", 5000);
    return status;
  }

  /* HMAC-SHA256 in hex, the same as every 1.6 signature this file sends. Public
     so main.cpp can check the Pi's signature on the settings it sends back. */
  static String sign(const char *key, const String &msg) { return hmacHex(key, msg); }

  /*
   * POST raw bytes - used for JPEGs from the camera.
   *
   * Separate from postJson because Arduino's String is null-terminated and
   * cannot hold binary safely: a JPEG containing a zero byte would be
   * silently truncated.
   *
   * The signature covers "<ts>." followed by the raw bytes, exactly as for a
   * JSON body, so the server needs only one verification path.
   *
   * Put the filename in the query string of `path`. This firmware can only
   * carry one custom header reliably and the signature has it.
   */
  int postBinary(const char *host, const char *path,
                 const uint8_t *data, size_t len, const char *hmacSecret) {
    long ts = syncTime();
    if (!ts) { trace("--", "no clock, cannot sign"); return -2; }

    size_t b64len = ((len + 2) / 3) * 4;

    if (b64len > 60000) {
      /* AT+HTTPDATA has a body ceiling on this firmware, and its <time>
         argument tops out at 60000 - 90000 is rejected outright and the
         DOWNLOAD prompt never arrives. Measured the hard way. */
      trace("--", "encoded body too large for AT+HTTPDATA");
      return -3;
    }

    /* ---- single buffer, one hash, one write --------------------------------
       The previous version encoded the image twice - once to feed the HMAC,
       once to feed the modem - and started a separate write burst per chunk.
       A size sweep showed that any payload spanning more than one chunk with a
       partial last chunk arrived with exactly one byte wrong, at the first
       character of that final chunk. 21848 bytes sent, one byte altered at
       offset 20480. Always the same place.

       Encoding once and writing one continuous stream removes the boundary,
       and with it the bug. It costs roughly 4/3 of the image in heap, which
       is a fair price for uploads that actually verify. */
    uint8_t *b64 = (uint8_t *)malloc(b64len + 1);
    if (!b64) { trace("--", "no heap for encode buffer"); return -1; }

    size_t olen = 0;
    if (mbedtls_base64_encode(b64, b64len + 1, &olen, data, len) != 0 ||
        olen != b64len) {
      free(b64);
      trace("--", "base64 encode failed");
      return -1;
    }

    char pfx[24];
    int pfxLen = snprintf(pfx, sizeof(pfx), "%ld.", ts);

    /* Signs what actually goes on the wire - the base64 text, not the raw
       image - so any alteration in flight is caught. hmacHex2 hashes the
       prefix and the body without joining them, keeping one more copy of a
       30KB payload off the heap. */
    String hdr = String(ts) + "." +
                 hmacHex2(hmacSecret, (const uint8_t *)pfx, pfxLen, b64, olen);

    char buf[256];

    at("AT+HTTPTERM", 3000);
    if (!at("AT+HTTPINIT", 8000)) {
      modemDelay(1000);
      if (!at("AT+HTTPINIT", 8000)) { free(b64); return -1; }
    }

    snprintf(buf, sizeof(buf),
             "AT+HTTPPARA=\"URL\",\"http://%s%s&enc=b64\"", host, path);
    if (!at(buf, 5000)) { at("AT+HTTPTERM", 3000); free(b64); return -1; }

    at("AT+HTTPPARA=\"CONTENT\",\"text/plain\"", 5000);

    String h = "AT+HTTPPARA=\"USERDATA\",\"X-Sig: " + hdr + "\"";
    at(h.c_str(), 5000);

    snprintf(buf, sizeof(buf), "AT+HTTPDATA=%u,60000", (unsigned)b64len);
    drain();
    traceCmd(buf);
    _s.print(buf); _s.print("\r\n");
    if (waitLine("DOWNLOAD", WL_PROMPT, 15000) != WL_MATCH) {
      trace("--", "no DOWNLOAD prompt");
      at("AT+HTTPTERM", 3000);
      free(b64);
      return -1;
    }

    /* Pacing matters as much as the buffer.

       Measured: fed more than 4096 bytes without a pause, the modem repeats
       two characters at the boundary - not substitution, duplication, which
       shifts everything after it. So: smaller pieces, flush after each so the
       UART has genuinely drained before more is queued, and a longer breath
       every 2KB. Costs well under a second on a 32KB body. */
    writePaced(b64, olen);
    free(b64);

    if (waitLine(nullptr, WL_OKENDS, 30000) != WL_OK) {
      trace("--", "body not accepted");
      at("AT+HTTPTERM", 3000);
      return -1;
    }
    settle(20);

    traceCmd("AT+HTTPACTION=1");
    _s.print("AT+HTTPACTION=1"); _s.print("\r\n");
    char resp[96];
    if (waitLine("+HTTPACTION:", 0, 90000, resp, sizeof resp) != WL_MATCH) {
      at("AT+HTTPTERM", 3000);
      return -1;
    }
    trace("<<", resp);
    long rlen = 0;
    int status = actionResult(resp, rlen);

    at("AT+HTTPTERM", 5000);
    return status;
  }

  /* 1.6 sleep, CSCLK only (main.cpp). 1.7 uses sleepAllowed(), which also drives DTR. */
  void sleep() { at("AT+CSCLK=1", 2000); }
  void wake()  { at("AT+CSCLK=0", 2000); }

private:
  enum { WL_TIMEOUT = 0, WL_OK = 1, WL_MATCH = 2, WL_ERROR = -1 };
  enum { WL_OKENDS = 1, WL_COLLECT = 2, WL_PROMPT = 4 };

  static bool isErrorLine(const char *l) {
    return strcmp(l, "ERROR") == 0 || strncmp(l, "+CME ERROR", 10) == 0 || strncmp(l, "+CMS ERROR", 10) == 0;
  }

  /*
   * Read the modem line by line until one decides, or timeout (wrap-safe):
   *   ERROR / +CME ERROR / +CMS ERROR  -> WL_ERROR at once (F7); the line is kept in _lastErr
   *   OK, with WL_OKENDS               -> WL_OK
   *   a line starting with want        -> WL_MATCH; the line goes to out
   *   want with no line end yet, with WL_PROMPT (DOWNLOAD) -> WL_MATCH
   * With WL_COLLECT every other non-empty line goes to out, joined by '\n', cut to cap.
   * Lines longer than MODEM_LINE_MAX are dropped as noise. Returns as soon as it decides, so whatever
   * follows stays unread.
   */
  int waitLine(const char *want, int flags, uint32_t timeout, char *out = nullptr, size_t cap = 0) {
    char line[MODEM_LINE_MAX];
    size_t n = 0, used = 0, wlen = want ? strlen(want) : 0;
    bool over = false;
    if (out && cap) out[0] = 0;
    uint32_t start = millis();
    for (;;) {
      while (_s.available()) {
        int c = _s.read();
        if (c < 0) break;
        if (c == '\r') continue;
        if (c != '\n') {
          if (n < sizeof line - 1) line[n++] = (char)c; else over = true;
          if ((flags & WL_PROMPT) && !over && n == wlen && memcmp(line, want, wlen) == 0) return WL_MATCH;
          continue;
        }
        line[n] = 0;
        size_t len = n;
        n = 0;
        if (over) { over = false; continue; }
        if (!len) continue;
        if ((flags & WL_OKENDS) && strcmp(line, "OK") == 0) return WL_OK;
        if (isErrorLine(line)) {
          snprintf(_lastErr, sizeof _lastErr, "%s", line);
          trace("<<", line);
          return WL_ERROR;
        }
        if (want && strncmp(line, want, wlen) == 0) {
          if (out && cap) snprintf(out, cap, "%s", line);
          return WL_MATCH;
        }
        if ((flags & WL_COLLECT) && out && cap && used + 1 < cap) {
          if (used) out[used++] = '\n';
          size_t k = len < cap - 1 - used ? len : cap - 1 - used;
          memcpy(out + used, line, k);
          used += k;
          out[used] = 0;
        }
      }
      if ((uint32_t)(millis() - start) >= timeout) return WL_TIMEOUT;
      modemDelay(5);
    }
  }

  /* One raw byte, or -1 once timeout has passed since start. */
  int readByte(uint32_t start, uint32_t timeout) {
    for (;;) {
      if (_s.available()) return _s.read();
      if ((uint32_t)(millis() - start) >= timeout) return -1;
      modemDelay(1);
    }
  }

  /* Stale input out before a command, at most 512 bytes so a babbling modem cannot hold us here. */
  void drain() {
    for (int i = 0; i < 512 && _s.available(); i++) _s.read();
  }

  /* Let trailing bytes finish arriving before the next command goes out: quietMs of silence, but never
     more than MODEM_SETTLE_MAX_MS in all (F8). */
  void settle(uint32_t quietMs = 200) {
    uint32_t start = millis(), last = start;
    while ((uint32_t)(millis() - last) < quietMs && (uint32_t)(millis() - start) < MODEM_SETTLE_MAX_MS) {
      while (_s.available() && (uint32_t)(millis() - start) < MODEM_SETTLE_MAX_MS) { _s.read(); last = millis(); }
      modemDelay(5);
    }
  }

  /*
   * n bytes of the reply from offset off, each handed to put:
   *     AT+HTTPREAD=<off>,<n>
   *     OK
   *     +HTTPREAD: <k>          (or "+HTTPREAD: DATA,<k>" on some firmware)
   *     <k raw bytes>           ... as many blocks as the modem likes
   *     +HTTPREAD: 0
   * True when exactly n bytes came.
   */
  template <typename Put>
  bool httpRead(long off, long n, Put put, uint32_t timeout = 15000) {
    char cmd[48];
    snprintf(cmd, sizeof(cmd), "AT+HTTPREAD=%ld,%ld", off, n);
    drain();
    traceCmd(cmd);
    _s.print(cmd); _s.print("\r\n");
    uint32_t start = millis();
    long got = 0;
    char line[64];
    for (;;) {
      uint32_t el = millis() - start;
      if (el >= timeout) return false;
      if (waitLine("+HTTPREAD:", 0, timeout - el, line, sizeof line) != WL_MATCH) { settle(20); return false; }
      const char *p = line + 10;
      while (*p == ' ') p++;
      if (strncmp(p, "DATA,", 5) == 0) p += 5;
      long k = atol(p);
      if (k <= 0) break;
      for (long i = 0; i < k; i++) {
        int c = readByte(start, timeout);
        if (c < 0) return false;
        if (got < n) put((char)c);
        got++;
      }
    }
    settle(20);
    return got == n;
  }

  /* 1.6 callers: the reply as a String (text only: JSON, base64). */
  bool readBody(long off, long n, String &out) {
    out = "";
    return httpRead(off, n, [&](char c) { out += c; });
  }

  /*
   * The Date header of the last response, via AT+HTTPHEAD ("+HTTPHEAD: <n>" then n raw bytes),
   * matched without regard to case, trimmed, cut to dcap-1. "" when absent.
   */
  void readDate(char *date, size_t dcap) {
    date[0] = 0;
    drain();
    traceCmd("AT+HTTPHEAD");
    _s.print("AT+HTTPHEAD"); _s.print("\r\n");
    char line[64];
    if (waitLine("+HTTPHEAD:", 0, 5000, line, sizeof line) != WL_MATCH) { settle(20); return; }
    long n = atol(line + 10);
    char h[96];
    size_t hn = 0;
    bool over = false;
    uint32_t start = millis();
    for (; n > 0; n--) {
      int c = readByte(start, 5000);
      if (c < 0) break;
      if (c == '\r') continue;
      if (c != '\n') { if (hn < sizeof h - 1) h[hn++] = (char)c; else over = true; continue; }
      h[hn] = 0;
      if (!over) takeDate(h, date, dcap);
      hn = 0; over = false;
    }
    if (hn && !over) { h[hn] = 0; takeDate(h, date, dcap); }
    waitLine(nullptr, WL_OKENDS, 2000);
    settle(20);
  }

  static void takeDate(const char *h, char *date, size_t dcap) {
    const char *d = "date:";
    for (int i = 0; i < 5; i++) {
      char c = h[i];
      if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
      if (c != d[i]) return;
    }
    const char *v = h + 5;
    while (*v == ' ' || *v == '\t') v++;
    size_t k = strlen(v);
    while (k && (v[k - 1] == ' ' || v[k - 1] == '\t')) k--;
    if (k > dcap - 1) k = dcap - 1;
    memcpy(date, v, k);
    date[k] = 0;
  }

  static bool mentionsDns(const char *s) {
    for (; s[0] && s[1] && s[2]; s++)
      if ((s[0] | 32) == 'd' && (s[1] | 32) == 'n' && (s[2] | 32) == 's') return true;
    return false;
  }

  /* The Access token from NVS (MODEM_NVS_NS: cfid, cfsec). Both, printable, no '"' or '\', or neither. */
  void loadAccess() {
    _cfId[0] = _cfSec[0] = 0;
    Preferences p;
    if (!p.begin(MODEM_NVS_NS, true)) return;
    String id = p.getString("cfid");
    String sec = p.getString("cfsec");
    p.end();
    if (!tokenOk(id, sizeof _cfId) || !tokenOk(sec, sizeof _cfSec)) return;
    memcpy(_cfId, id.c_str(), id.length() + 1);
    memcpy(_cfSec, sec.c_str(), sec.length() + 1);
  }

  static bool tokenOk(const String &v, size_t cap) {
    if (v.length() == 0 || v.length() >= cap) return false;
    for (unsigned i = 0; i < v.length(); i++) {
      char c = v[i];
      if (c < 0x21 || c > 0x7E || c == '"' || c == '\\') return false;
    }
    return true;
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

  /* 256 bytes at a time, flushed, with a breath every 2 KB (see postBinary). */
  void writePaced(const uint8_t *p, size_t n) {
    size_t sent = 0;
    while (sent < n) {
      size_t w = (n - sent > 256) ? 256 : (n - sent);
      _s.write(p + sent, w);
      _s.flush();
      sent += w;
      modemDelay(4);
      if ((sent & 2047) == 0) modemDelay(20);
    }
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

  /* Printable ASCII with no space, '"' or '\': safe inside an AT string and a URL. Non-empty. */
  static bool atSafe(const char *s) {
    if (!*s) return false;
    for (; *s; s++)
      if (*s < 0x21 || *s > 0x7E || *s == '"' || *s == '\\') return false;
    return true;
  }

  static const size_t URL_CMD_MAX = 320;

  bool urlFits(const char *a, const char *b) const {
    // AT+HTTPPARA="URL","https://<host><a><b>"
    return 19 + 8 + strlen(_host17) + strlen(a) + strlen(b) + 1 < URL_CMD_MAX;
  }

  /*
   * One signed 1.7 exchange with the setLink17 host: GET when body is null, else POST text/plain from
   * body in paced writes. URL = scheme://host + a + b. HTTPTERM is the last command once a session
   * was opened. _lastDate gets the response's Date; a 401 that carries one sets the clock from it.
   */
  int exchange17(const char *a, const char *b, const uint8_t *body, size_t len, const char *pfx,
                 const char *sig, char *out, size_t cap) {
    _lastDate[0] = 0;
    command("AT+HTTPTERM", 3000);                  // clear any half-open session
    if (command("AT+HTTPINIT", 8000) != MODEM_AT_OK) {
      modemDelay(1000);
      if (command("AT+HTTPINIT", 8000) != MODEM_AT_OK) return MODEM_EFAIL;
    }
    int st = MODEM_EFAIL;
    char cmd[URL_CMD_MAX];
    do {
      if (_https && command("AT+HTTPPARA=\"SSLCFG\",0", 5000) != MODEM_AT_OK) break;
      int n = snprintf(cmd, sizeof cmd, "AT+HTTPPARA=\"URL\",\"%s://%s%s%s\"", _https ? "https" : "http",
                       _host17, a, b);
      if (n < 0 || (size_t)n >= sizeof cmd) { st = MODEM_ELONG; break; }
      if (command(cmd, 5000) != MODEM_AT_OK) break;
      if (body && command("AT+HTTPPARA=\"CONTENT\",\"text/plain\"", 5000) != MODEM_AT_OK) break;

      if (_https && _cfId[0] && _cfSec[0])          // the Access token never goes out in clear text
        n = snprintf(cmd, sizeof cmd,
                     "AT+HTTPPARA=\"USERDATA\",\"X-Sig: %s%s\\r\\nCF-Access-Client-Id: %s"
                     "\\r\\nCF-Access-Client-Secret: %s\"", pfx, sig, _cfId, _cfSec);
      else
        n = snprintf(cmd, sizeof cmd, "AT+HTTPPARA=\"USERDATA\",\"X-Sig: %s%s\"", pfx, sig);
      if (n < 0 || (size_t)n >= sizeof cmd) { st = MODEM_ELONG; break; }
      int ud = command(cmd, 5000);
      memset(cmd, 0, sizeof cmd);                  // the Access secret does not linger on the stack
      if (ud != MODEM_AT_OK) break;

      if (body) {
        snprintf(cmd, sizeof cmd, "AT+HTTPDATA=%u,60000", (unsigned)len);
        drain();
        traceCmd(cmd);
        _s.print(cmd); _s.print("\r\n");
        if (waitLine("DOWNLOAD", WL_PROMPT, 8000) != WL_MATCH) { trace("--", "no DOWNLOAD prompt"); break; }
        writePaced(body, len);                     // straight from the caller's buffer, fed throughout
        if (waitLine(nullptr, WL_OKENDS, 12000) != WL_OK) { trace("--", "body not accepted"); break; }
        settle(20);
      }

      const char *act = body ? "AT+HTTPACTION=1" : "AT+HTTPACTION=0";
      traceCmd(act);
      _s.print(act); _s.print("\r\n");
      char line[96];
      int r = waitLine("+HTTPACTION:", 0, 90000, line, sizeof line);   // its first OK is not the answer
      if (r == WL_ERROR) { st = mentionsDns(_lastErr) ? MODEM_EDNS : MODEM_EFAIL; break; }
      if (r != WL_MATCH) { trace("--", "no HTTPACTION response"); break; }
      trace("<<", line);
      long rlen = 0;
      st = actionResult(line, rlen);
      if (st < 100 || st > 599) break;             // a modem status (7xx): no HTTP response to read

      readDate(_lastDate, sizeof _lastDate);
      noteDate(st);
      if (out && cap && rlen > 0) {
        if ((size_t)rlen >= cap) {
          if (body && st >= 200 && st <= 299) { trace("--", "photo stored; reply larger than cap, dropped"); break; }
          st = MODEM_EBIG;
          break;
        }
        size_t pos = 0;
        bool ok = httpRead(0, rlen, [&](char c) { if (pos + 1 < cap) out[pos++] = c; });
        out[ok && pos == (size_t)rlen ? pos : 0] = 0;
      }
    } while (0);

    command("AT+HTTPTERM", 5000);
    return st;
  }

  /* "+HTTPACTION: <method>,<status>,<length>" -> status, and length. */
  static int actionResult(const char *resp, long &len) {
    len = 0;
    const char *i = strstr(resp, "+HTTPACTION:");
    if (!i) return -1;
    const char *c1 = strchr(i, ',');
    const char *c2 = c1 ? strchr(c1 + 1, ',') : nullptr;
    if (!c1 || !c2) return -1;
    len = atol(c2 + 1);
    int st = atoi(c1 + 1);
    return st > 0 ? st : -1;
  }

  HardwareSerial &_s;
  int _rx, _tx;
  const char *_apn;
  bool _timeSynced = false;
  bool _https = true;        // 1.7 sends over HTTPS; configureLink(false) is the plain fallback
  char _lastErr[64] = {0};
  char _cfId[48] = {0};
  char _cfSec[80] = {0};
  bool _dateKnown = false;   // _dateEpoch was a server Date at millis() == _dateMs, this power-up
  long _dateEpoch = 0;
  uint32_t _dateMs = 0;
  char _lastDate[40] = {0};
  bool _keySet = false;      // setLink17
  uint8_t _key17[32] = {0};
  char _host17[65] = {0};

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

  /* 1.6: the key is the secret string itself. */
  static String hmacHex(const char *key, const String &msg) {
    char hex[65];
    hmacRaw((const uint8_t *)key, strlen(key), (const uint8_t *)msg.c_str(), msg.length(),
            (const uint8_t *)"", 0, hex);
    return String(hex);
  }

  /* HMAC over two buffers without joining them. Used by postBinary so a
     30KB image never has to be duplicated in RAM just to be signed. */
  static String hmacHex2(const char *key,
                         const uint8_t *a, size_t alen,
                         const uint8_t *b, size_t blen) {
    char hex[65];
    hmacRaw((const uint8_t *)key, strlen(key), a, alen, b, blen, hex);
    return String(hex);
  }

  void trace(const char *dir, const String &s) {
#if MODEM_TRACE
    Serial.printf("  %s %s\n", dir, s.c_str());
#else
    (void)dir; (void)s;
#endif
  }

  /* Commands as sent, except USERDATA, which can carry the Access secret. */
  void traceCmd(const char *cmd) {
    trace(">>", strncmp(cmd, "AT+HTTPPARA=\"USERDATA\"", 22) == 0 ? "AT+HTTPPARA=\"USERDATA\",<hidden>" : cmd);
  }

  bool at(const char *cmd, uint32_t timeout) { return command(cmd, timeout) == MODEM_AT_OK; }

  bool atContains(const char *cmd, const char *needle, uint32_t timeout) {
    char r[256];
    return command(cmd, timeout, r, sizeof r) == MODEM_AT_OK && strstr(r, needle) != nullptr;
  }

  /* The answer's lines (without OK) in out. True when the modem answered at all, OK or ERROR. */
  bool atRead(const char *cmd, String &out, uint32_t timeout) {
    char r[256];
    int x = command(cmd, timeout, r, sizeof r);
    out = r;
    trace("<<", out);
    return x != MODEM_AT_TIMEOUT;
  }
};

// ---------------------------------------------------------------------------------------------
// Hardware glue for modemctl.h. Thin on purpose: the decisions are in modemctl.h, which the host
// tests run; these only drive the modem and the pins.
// ---------------------------------------------------------------------------------------------

/* Cut the modem's supply for offMs, then restore it. The modem boots on its own when power returns. */
inline void modemPowerCut(uint32_t offMs = 5000) {
  pinMode(PIN_MODEM_EN, OUTPUT);
  digitalWrite(PIN_MODEM_EN, !MODEM_EN_ON);
  modemDelay(offMs);
  digitalWrite(PIN_MODEM_EN, MODEM_EN_ON);
}

struct ModemLinkOps : ModemOps {
  Modem &m;
  int pwrkeyPin;
  explicit ModemLinkOps(Modem &mm, int pin = PIN_MODEM_PWRKEY) : m(mm), pwrkeyPin(pin) {}

  /* AT, then CEREG, then the PDP context (asked for once when it is down). */
  LinkState check() override {
    if (!m.answersAt()) return LINK_DEAD;
    int st = m.regStat();
    if (st == 3) return LINK_DENIED;
    if (st != 1 && st != 5) return LINK_SEARCHING;
    if (m.pdpUp()) return LINK_UP;
    m.activatePdp();
    return m.pdpUp() ? LINK_UP : LINK_NOPDP;
  }
  void resync() override {
    m.sync(3);
    m.command("AT+COPS=0", 60000);      // automatic operator selection: register again
  }
  void cfunCycle() override {
    m.command("AT+CFUN=0", 15000);
    modemDelay(3000);
    m.command("AT+CFUN=1", 15000);
  }
  /* Through the NPN, HIGH holds PWRKEY low. A 3 s hold powers a running A7670C down; after 3 s off a
     0.5 s press starts it. Timings to confirm on the bench. */
  void pwrkey() override {
    if (pwrkeyPin < 0) return;
    m.forgetClock();
    pinMode(pwrkeyPin, OUTPUT);
    digitalWrite(pwrkeyPin, HIGH);
    modemDelay(3000);
    digitalWrite(pwrkeyPin, LOW);
    modemDelay(3000);
    digitalWrite(pwrkeyPin, HIGH);
    modemDelay(500);
    digitalWrite(pwrkeyPin, LOW);
  }
  bool answersAt() override { return m.answersAt(); }
  void cpof() override { m.cpof(); }
  void powerCut(uint32_t offMs) override { m.forgetClock(); modemPowerCut(offMs); }
  void restart() override { ESP.restart(); }
  void dnsFallback() override { m.command("AT+CDNSCFG=\"1.1.1.1\",\"8.8.8.8\"", 3000); }   // ERROR ignored
};
