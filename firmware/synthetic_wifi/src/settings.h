/*
 * settings.h - ECDSA-signed remote settings, clamped to the box's own bounds.
 *
 * Pure apart from settingsLoad/settingsSave (NVS, namespace "ps17", keys set_kv and set_flr).
 * Host test: test/settings_host_test.cpp. Include test/arduino_shim.h first on a computer.
 *
 * The Pi's reply carries {"settings":{"body":"seq=6;i=300;...","sig":"<128 hex>","seq":6}}.
 * settingsApply():
 *   1. checks the signature (ECDSA P-256 over SHA-256 of the exact body bytes) with
 *      SETTINGS_PUB, or with the `pub` argument (tests inject a throwaway key);
 *   2. refuses a malformed k=v body (duplicate key, segment without '=') and a body
 *      over SETTINGS_BODY_MAX: SET_PARSE;
 *   3. needs the body's seq to equal the reply's seq (SET_PARSE when absent, not a
 *      number, or different), and that seq to be above cur.seq (SET_OLD otherwise:
 *      a replayed or older signed body never applies);
 *   4. parses every key into a COPY of cur: a key that is absent keeps its current value,
 *      an unknown key is ignored, a value that is not a plain decimal integer is SET_PARSE,
 *      a number out of range is CLAMPED to the box's bound (SET_CLAMPED);
 *   5. copies the result over cur only on SET_OK / SET_CLAMPED. Nothing else changes cur.
 *
 * Bounds (the box enforces these whatever the Pi sends; they match Rootstock settings.json):
 *   i 60..1800 s   u 300..3600 s   b 1..12   ce -2..2   cg 0..6   hr 90..99   hm 10..120
 *   ota_enabled 0..1 (0 is the OTA kill switch; absent keeps the current value). The box's default is 0:
 *   no download until a signed body says ota_enabled=1 (also after a lost store: see set_flr)
 *   s1, s2, s3 <= 14000 mV (ceiling, applied first), then s1 >= 11800, s2 >= 11600, s3 >= 11300 mV (hard floors)
 *
 * Decisions where the plan was silent:
 *   - Shed order (the Pi's signer is expected to send descending values, so the box never needs
 *     this rule; it is a backstop and reports CLAMPED). After the ceiling and the floors, s1 > s2 > s3 must hold on the merged set. A step that is not
 *     at least 200 mV (the shed hysteresis) under the one before is lowered to (earlier - 200),
 *     s2 first, then s3. The floors always leave room (s1 >= 11800 -> s2 >= 11600; s2 >= 11600 ->
 *     s3 >= 11400 >= 11300), and an earlier step is never raised. This counts as a clamp.
 *   - ct, the camera times: a comma list of minutes 0..1439. More than 4 entries keep the first 4
 *     and out-of-range minutes clamp to 0..1439 (both SET_CLAMPED, like every other range). An empty
 *     value is a valid empty list (camera schedule off, cam_n 0). A non-number or an empty item
 *     ("1,,2", "1,") is SET_PARSE.
 *   - A second NVS key, set_flr = "seq,ota_enabled", is written BEFORE set_kv, so the floor is never
 *     behind what was applied (a failed set_kv write leaves it ahead, which is only more conservative:
 *     a valid set_kv still wins, and a lost one still keeps the newest kill switch). When set_kv
 *     is missing or corrupt and set_flr is valid, load gives the defaults with ota_enabled = floor.ota and
 *     seq = floor.seq - 1 (a floor with seq 0 is ignored: nothing was signed, so OTA stays off): the Pi re-offers its current seq and the box takes it, while anything
 *     older than the floor is still refused and a kill switch survives a lost store.
 *   - The main copy is one k=v string, written in one NVS write. A load takes it only if
 *     all 13 keys are present, none clamps and the string is well formed; otherwise (also when the
 *     store is missing or torn) the defaults.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "keys_pub.h"
#include "sigverify.h"
#if __has_include(<Preferences.h>)
#include <Preferences.h>
#endif

static const size_t SETTINGS_BODY_MAX = 383;               // same cap as the reply parser's REPLY_BODY_MAX
static const int SHED_HYSTERESIS_MV = 200;
static const long long SHED_CEIL_MV = 14000;   // above any 12 V battery; 14000 - 3300 leaves room for 3 steps 200 mV apart

struct BoxSettings {
  uint16_t interval_s = 300, upload_s = 900;
  uint8_t batch = 12;
  uint16_t cam_min[4] = {630, 735, 840, 0};
  uint8_t cam_n = 3;
  int8_t cam_ev = 0;
  uint8_t cam_gain = 4;
  uint8_t heat_rh = 95, heat_min = 30;
  uint16_t shed1_mv = 12000, shed2_mv = 11800, shed3_mv = 11500;
  uint32_t seq = 0;
  uint8_t ota_enabled = 0;   // OFF until a signed body sets it (settings.json says 1; the Pi's per-device default is 0)
};

enum SetVerdict { SET_OK, SET_CLAMPED, SET_BADSIG, SET_OLD, SET_PARSE };

/* A plain decimal integer: optional '-', 1..18 digits, nothing else. */
inline bool settingsInt(const char *s, long long &v) {
  bool neg = *s == '-';
  if (neg) s++;
  size_t n = strlen(s);
  if (n < 1 || n > 18) return false;
  long long x = 0;
  for (size_t i = 0; i < n; i++) {
    if (s[i] < '0' || s[i] > '9') return false;
    x = x * 10 + (s[i] - '0');
  }
  v = neg ? -x : x;
  return true;
}

namespace settings_detail {
struct Parser {
  const char *body;
  char *val;                       // SETTINGS_BODY_MAX + 1 scratch
  bool clamped = false;
  /* 0 absent, 1 read (and clamped into lo..hi), -1 not a number. */
  int num(const char *key, long long lo, long long hi, long long &out) {
    if (!kvGet(body, key, val, SETTINGS_BODY_MAX + 1)) return 0;
    long long v;
    if (!settingsInt(val, v)) return -1;
    if (v < lo) { v = lo; clamped = true; }
    if (v > hi) { v = hi; clamped = true; }
    out = v;
    return 1;
  }
};

/* Parse `body` over `base` into `out`. requireAll: every one of the 13 keys must be present.
   seq is taken from the body when present (out.seq = base.seq otherwise). */
inline bool parse(const char *body, const BoxSettings &base, BoxSettings &out, bool *clampedOut, bool requireAll) {
  BoxSettings t = base;
  if (!body || strlen(body) > SETTINGS_BODY_MAX || !kvWellFormed(body)) return false;
  char val[SETTINGS_BODY_MAX + 1];
  Parser p{body, val};
  int seen = 0;
  long long v = 0;
  int r;
#define SET_NUM(key, lo, hi, dst)                         \
  r = p.num(key, lo, hi, v);                              \
  if (r < 0) return false;                                \
  if (r > 0) { dst = (decltype(dst))v; seen++; }
  if (kvGet(body, "seq", val, sizeof val)) {              // not clamped: a bad seq is an error
    long long s;
    if (!settingsInt(val, s) || s < 0 || s > 4294967295LL) return false;
    t.seq = (uint32_t)s; seen++;
  }
  SET_NUM("i", 60, 1800, t.interval_s)
  SET_NUM("u", 300, 3600, t.upload_s)
  SET_NUM("b", 1, 12, t.batch)
  SET_NUM("ce", -2, 2, t.cam_ev)
  SET_NUM("cg", 0, 6, t.cam_gain)
  SET_NUM("hr", 90, 99, t.heat_rh)
  SET_NUM("hm", 10, 120, t.heat_min)
  SET_NUM("s1", 11800, SHED_CEIL_MV, t.shed1_mv)
  SET_NUM("s2", 11600, SHED_CEIL_MV, t.shed2_mv)
  SET_NUM("s3", 11300, SHED_CEIL_MV, t.shed3_mv)
  SET_NUM("ota_enabled", 0, 1, t.ota_enabled)
#undef SET_NUM
  if (kvGet(body, "ct", val, sizeof val)) {               // minutes of day, comma separated
    uint16_t m[4] = {0, 0, 0, 0};
    int n = 0;
    const char *s = val;
    if (*s) for (;;) {
      const char *e = strchr(s, ',');
      size_t len = e ? (size_t)(e - s) : strlen(s);
      char item[20];
      long long x;
      if (len == 0 || len >= sizeof item) return false;   // empty item, or longer than any integer
      memcpy(item, s, len); item[len] = 0;
      if (!settingsInt(item, x)) return false;
      if (x < 0) { x = 0; p.clamped = true; }
      if (x > 1439) { x = 1439; p.clamped = true; }
      if (n < 4) m[n] = (uint16_t)x;
      n++;
      if (!e) break;
      s = e + 1;
    }
    if (n > 4) { n = 4; p.clamped = true; }
    memcpy(t.cam_min, m, sizeof m);
    t.cam_n = (uint8_t)n;
    seen++;
  }
  if (requireAll && seen != 13) return false;
  // s1 > s2 > s3, each at least a hysteresis apart; only later steps are lowered.
  if ((int)t.shed2_mv > (int)t.shed1_mv - SHED_HYSTERESIS_MV) { t.shed2_mv = (uint16_t)(t.shed1_mv - SHED_HYSTERESIS_MV); p.clamped = true; }
  if ((int)t.shed3_mv > (int)t.shed2_mv - SHED_HYSTERESIS_MV) { t.shed3_mv = (uint16_t)(t.shed2_mv - SHED_HYSTERESIS_MV); p.clamped = true; }
  out = t;
  if (clampedOut) *clampedOut = p.clamped;
  return true;
}
}  // namespace settings_detail

/* The body rules only (no signature, no seq rules): for the tests and the NVS copy. */
inline bool settingsParseBody(const char *body, const BoxSettings &base, BoxSettings &out, bool *clamped) {
  return settings_detail::parse(body, base, out, clamped, false);
}

/* The canonical body for s, in Rootstock's key order. Returns its length, 0 when it does not fit. */
inline size_t settingsEncode(const BoxSettings &s, char *out, size_t cap) {
  char ct[24] = "";
  size_t k = 0;
  for (int i = 0; i < s.cam_n && i < 4; i++) {
    int w = snprintf(ct + k, sizeof ct - k, i ? ",%u" : "%u", (unsigned)s.cam_min[i]);
    if (w < 0 || (size_t)w >= sizeof ct - k) return 0;
    k += (size_t)w;
  }
  int n = snprintf(out, cap, "seq=%lu;i=%u;u=%u;b=%u;ct=%s;ce=%d;cg=%u;hr=%u;hm=%u;s1=%u;s2=%u;s3=%u;ota_enabled=%u",
                   (unsigned long)s.seq, (unsigned)s.interval_s, (unsigned)s.upload_s, (unsigned)s.batch, ct, (int)s.cam_ev,
                   (unsigned)s.cam_gain, (unsigned)s.heat_rh, (unsigned)s.heat_min, (unsigned)s.shed1_mv,
                   (unsigned)s.shed2_mv, (unsigned)s.shed3_mv, (unsigned)s.ota_enabled);
  return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

inline SetVerdict settingsApply(const char *body, const char *sigHex, uint32_t seq, BoxSettings &cur, const uint8_t *pub) {
  if (!body || !sigHex) return SET_BADSIG;
  size_t len = strlen(body);
  if (len > SETTINGS_BODY_MAX) return SET_PARSE;
  if (!ecdsaP256Verify(pub, (const uint8_t *)body, len, sigHex)) return SET_BADSIG;
  char sv[16];
  long long bs;
  if (!kvWellFormed(body) || !kvGet(body, "seq", sv, sizeof sv) || !settingsInt(sv, bs)) return SET_PARSE;
  if (bs < 0 || bs > 4294967295LL || (uint32_t)bs != seq) return SET_PARSE;
  if (seq <= cur.seq) return SET_OLD;
  BoxSettings next;
  bool clamped = false;
  if (!settings_detail::parse(body, cur, next, &clamped, false)) return SET_PARSE;
  cur = next;
  return clamped ? SET_CLAMPED : SET_OK;
}

inline SetVerdict settingsApply(const char *body, const char *sigHex, uint32_t seq, BoxSettings &cur) {
  return settingsApply(body, sigHex, seq, cur, SETTINGS_PUB);
}

/* NVS ("ps17"): set_kv holds the settings, set_flr holds "seq,ota_enabled" (the replay / kill-switch floor). */
inline bool settingsParseFloor(const char *s, uint32_t &seq, uint8_t &ota) {
  const char *c = strchr(s, ',');
  if (!c || c - s > 18) return false;
  char a[20];
  memcpy(a, s, (size_t)(c - s)); a[c - s] = 0;
  long long q, o;
  if (!settingsInt(a, q) || !settingsInt(c + 1, o) || q < 0 || q > 4294967295LL || (o != 0 && o != 1)) return false;
  seq = (uint32_t)q; ota = (uint8_t)o;
  return true;
}

inline void settingsLoad(BoxSettings &out) {
  BoxSettings def, got;
  out = def;
  Preferences p;
  if (!p.begin("ps17", true)) return;
  String s = p.getString("set_kv", "");
  String f = p.getString("set_flr", "");
  p.end();
  bool clamped = true;
  if (s.length() > 0 && s.length() <= SETTINGS_BODY_MAX &&
      settings_detail::parse(s.c_str(), def, got, &clamped, true) && !clamped) { out = got; return; }
  uint32_t fs; uint8_t fo;
  if (f.length() > 0 && f.length() <= 24 && settingsParseFloor(f.c_str(), fs, fo) && fs > 0) {   // seq 0: nothing signed yet
    out.ota_enabled = fo;
    out.seq = fs > 0 ? fs - 1 : 0;
  }
}

/* False when NVS refused either write. The floor goes first: see the set_flr note above. */
inline bool settingsSave(const BoxSettings &s) {
  char buf[SETTINGS_BODY_MAX + 1], flr[32];
  if (!settingsEncode(s, buf, sizeof buf)) return false;
  snprintf(flr, sizeof flr, "%lu,%u", (unsigned long)s.seq, (unsigned)s.ota_enabled);
  Preferences p;
  if (!p.begin("ps17", false)) return false;
  bool ok = p.putString("set_flr", flr) != 0 && p.putString("set_kv", buf) != 0;
  p.end();
  return ok;
}
