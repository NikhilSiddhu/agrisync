#pragma once
/*
 * simlink.h - SimLink, the simulator's transport. It is WifiLink (src/wifilink.h) with libcurl
 * where the ESP's HTTPClient is: everything that matters to the protocol is the REAL link17.h
 * (signBatch, the X-Sig header, getSigned17, noteDate and the Date rule, forgetClock). Only the
 * socket is replaced.
 *
 * Transport faults the mock server cannot make are made here: link down (connect fails), DNS
 * (MODEM_EDNS), denied (MODEM_EFAIL, nothing sent) and no NTP.
 * The mock's own clock is set before each request through its /_time control endpoint, so its
 * +-900 s signature window follows the simulated wall clock (skipped with --no-ctl, for a real
 * server).
 */
#include <curl/curl.h>

#include <string>

#include "link17.h"

struct SimNet {
  bool linkDown = false;     // connect() fails: the modem is cut or out of coverage
  bool dns = false;          // every request ends MODEM_EDNS
  bool denied = false;       // every request ends MODEM_EFAIL, nothing sent
  bool noNtp = false;        // syncTime() returns 0 (the clock then comes from a reply's Date)
  bool chunkFlip = false;    // a firmware chunk arrives with its first byte changed (a bad image, whichever server)
  bool chunkTrunc = false;   // a firmware chunk arrives cut short (the link dropped mid-reply)
  bool useCtl = true;        // set the mock's clock through /_time
  std::string base;          // "http://127.0.0.1:port"
  long reqs = 0;             // requests that reached the wire (not ctl)
};
static SimNet g_net;
static uint64_t g_wallMs = 0;                     // simulated wall time since the start, never reset
static const long SIM_EPOCH0 = 1794974400L;       // 2026-11-12 09:30 IST
static long g_epoch0 = SIM_EPOCH0;                 // --wall-epoch: the real time, for a real server's skew window
inline long simEpoch() { return g_epoch0 + (long)(g_wallMs / 1000ull); }

struct CurlOut {
  std::string body;
  std::string date;
};
static size_t curlWrite(char *p, size_t s, size_t n, void *u) {
  static_cast<CurlOut *>(u)->body.append(p, s * n);
  return s * n;
}
static size_t curlHeader(char *p, size_t s, size_t n, void *u) {
  size_t len = s * n;
  if (len > 6 && !strncasecmp(p, "Date:", 5)) {
    const char *v = p + 5;
    while (*v == ' ') v++;
    const char *e = p + len;
    while (e > v && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ')) e--;
    static_cast<CurlOut *>(u)->date.assign(v, (size_t)(e - v));
  }
  return len;
}

/* One HTTP exchange. Returns the status (100..599), or 0 for no HTTP answer at all. A reply cut
   short (CURLE_PARTIAL_FILE, the mock's trunc fault) still gives its status with the partial body. */
static int curlExchange(const std::string &url, const char *ctype, const char *body, size_t len, const char *xsig,
                        CurlOut &out, long timeoutS = 10) {
  CURL *c = curl_easy_init();
  if (!c) return 0;
  struct curl_slist *h = nullptr;
  if (ctype) { std::string t = std::string("Content-Type: ") + ctype; h = curl_slist_append(h, t.c_str()); }
  if (xsig) { std::string t = std::string("X-Sig: ") + xsig; h = curl_slist_append(h, t.c_str()); }
  h = curl_slist_append(h, "Expect:");
  curl_easy_setopt(c, CURLOPT_URL, url.c_str());
  if (body) {
    curl_easy_setopt(c, CURLOPT_POST, 1L);
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)len);
  }
  curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curlWrite);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);
  curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, curlHeader);
  curl_easy_setopt(c, CURLOPT_HEADERDATA, &out);
  curl_easy_setopt(c, CURLOPT_FORBID_REUSE, 1L);
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, timeoutS);
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 5L);
  CURLcode rc = curl_easy_perform(c);
  long st = 0;
  curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
  curl_slist_free_all(h);
  curl_easy_cleanup(c);
  if (rc != CURLE_OK && rc != CURLE_PARTIAL_FILE) return 0;
  return (int)st;
}

/* Control calls to the mock (/_fault, /_time, /_settings, /_state, /_reset). Never signed. */
static std::string ctlCall(const std::string &pathq, int *status = nullptr) {
  CurlOut o;
  int st = curlExchange(g_net.base + pathq, nullptr, nullptr, 0, nullptr, o);
  if (status) *status = st;
  return o.body;
}

class SimLink : public Link17<SimLink> {
  friend class Link17<SimLink>;
public:
  void begin(unsigned long) {}
  bool connected() const { return !g_net.linkDown; }
  bool connect(uint32_t) { return !g_net.linkDown; }
  /* A cut: leave the network and forget the clock, as a modem power cut does. */
  void disconnect() { forgetClock(); }
  long syncTime() {
    if (g_net.noNtp || g_net.linkDown) return 0;
    _timeSynced = true;
    return simEpoch();
  }
  long clockNow() { return _timeSynced ? simEpoch() : dateClock(); }
  int signal() { return 17; }
  bool configureLink(bool) { return true; }
  void sleepAllowed(bool) {}

  int postBatch(const char *host, const char *json, size_t len, const char *keyHex, uint32_t sendEpoch, char *reply,
                size_t cap, char *dateHdr, size_t dcap) {
    if (reply && cap) reply[0] = 0;
    if (dateHdr && dcap) dateHdr[0] = 0;
    char pfx[16], sig[65];
    int se = signBatch(keyHex, host, json, len, sendEpoch, pfx, sig);
    if (se) return se;
    _lastDate[0] = 0;
    char url[160];
    snprintf(url, sizeof url, "http://%s" MODEM_BATCH_PATH, host);
    int st = request(url, "application/json", json, len, pfx, sig, reply, cap, false);
    if (dateHdr && dcap) { strncpy(dateHdr, _lastDate, dcap - 1); dateHdr[dcap - 1] = 0; }
    return st;
  }

private:
  /* link17.h's hook: the signed GET (body null) and the photo POST. */
  int exchange17(const char *a, const char *b, const uint8_t *body, size_t len, const char *pfx, const char *sig,
                 char *out, size_t cap) {
    _lastDate[0] = 0;
    char url[400];
    snprintf(url, sizeof url, "http://%s%s%s", _host17, a, b);
    return request(url, "text/plain", (const char *)body, len, pfx, sig, out, cap, body != nullptr);
  }

  int request(const char *url, const char *ctype, const char *body, size_t len, const char *pfx, const char *sig,
              char *out, size_t cap, bool keep2xx) {
    if (out && cap) out[0] = 0;
    if (g_net.linkDown) return MODEM_EFAIL;
    if (g_net.dns) return MODEM_EDNS;
    if (g_net.denied) return MODEM_EFAIL;
    if (g_net.useCtl) {
      static long lastSet = -1;
      long now = simEpoch();
      if (now != lastSet) { ctlCall("/_time?now=" + std::to_string(now)); lastSet = now; }
    }
    std::string xs = std::string(pfx) + sig;
    CurlOut o;
    g_net.reqs++;
    int st = curlExchange(url, ctype, body, len, xs.c_str(), o);
    if (st < 100 || st > 599) return MODEM_EFAIL;
    strncpy(_lastDate, o.date.c_str(), sizeof _lastDate - 1);
    _lastDate[sizeof _lastDate - 1] = 0;
    noteDate(st);
    if (st == 200 && strstr(url, "/api/v1/firmware/chunk") && !o.body.empty()) {
      if (g_net.chunkFlip) o.body[0] = o.body[0] == 'A' ? 'B' : 'A';
      if (g_net.chunkTrunc) o.body.resize(o.body.size() / 2 & ~3u);
    }
    if (out && cap) {
      if (o.body.size() >= cap) {
        if (!(keep2xx && st >= 200 && st < 300)) return MODEM_EBIG;
        out[0] = 0;
      } else {
        memcpy(out, o.body.data(), o.body.size());
        out[o.body.size()] = 0;
      }
    }
    return st;
  }
};
