/*
 * reply.h - the Pi's reply to a batch POST, read once into plain fields.
 *
 * Pure: no WiFi, no flash. Host test: test/reply_host_test.cpp.
 *
 * Reply JSON (a 2xx; the Date header is separate, see parseHttpDate):
 *   {"ack_through":40,"missing":[[41,42]],"resend_from":41,
 *    "settings":{"body":"seq=6;...","sig":"<128 hex>","seq":6},
 *    "ota":{"body":"fw=...","sig":"<128 hex>","key":"k1"}}
 * ack_through is required: a body that lacks it, or is cut anywhere, does not parse,
 * so it can never be taken for an ack. A body or sig that does not fit its buffer is
 * an error, never a truncation. The signatures are NOT checked here (sigverify.h).
 *
 * Errors (not 2xx) carry {"error":"clock_skew"} or {"error":"lost_above_high_water"};
 * classifyReply turns status + code into what the link does next.
 */
#pragma once
#include <ArduinoJson.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static const size_t REPLY_BODY_MAX = 383;               // a settings or OTA body, without its NUL
static const size_t REPLY_SIG_MAX = 128;                // raw r||s as hex
static const size_t REPLY_MAX_RANGES = 8;
static const size_t REPLY_MAX_INPUT = 4096;             // far above the largest real reply
static const int REPLY_NESTING = 6;

struct Reply {
  int64_t ackThrough = -1;                              // -1: none; else 0..u32
  int64_t resendFrom = -1;                              // -1: absent or null; else 1..u32
  uint8_t nMissing = 0;
  uint32_t missing[REPLY_MAX_RANGES][2] = {};
  char setBody[REPLY_BODY_MAX + 1] = {0};
  char setSig[REPLY_SIG_MAX + 1] = {0};
  uint32_t setSeq = 0;
  char otaBody[REPLY_BODY_MAX + 1] = {0};
  char otaSig[REPLY_SIG_MAX + 1] = {0};
  int64_t dateEpoch = -1;                               // set by the caller from the Date header
};

/* Copies the signed {body,sig} string pair out of obj; body fits 383, sig fits 128. */
inline bool replyStrPair(JsonObjectConst obj, char *body, char *sig) {
  JsonVariantConst b = obj["body"], s = obj["sig"];
  if (!b.is<const char *>() || !s.is<const char *>()) return false;
  const char *bs = b.as<const char *>(), *ss = s.as<const char *>();
  if (!bs || !ss || strlen(bs) > REPLY_BODY_MAX || strlen(ss) > REPLY_SIG_MAX) return false;
  strcpy(body, bs);
  strcpy(sig, ss);
  return true;
}

inline bool parseReply(const char *json, size_t len, Reply &out) {
  out = Reply();
  if (!json || len == 0 || len > REPLY_MAX_INPUT) return false;
  JsonDocument doc;
  if (deserializeJson(doc, json, len, DeserializationOption::NestingLimit(REPLY_NESTING))) return false;
  if (!doc.is<JsonObjectConst>()) return false;
  JsonObjectConst root = doc.as<JsonObjectConst>();
  Reply r;

  JsonVariantConst ack = root["ack_through"];
  if (!ack.is<uint32_t>()) return false;
  r.ackThrough = ack.as<uint32_t>();

  JsonVariantConst miss = root["missing"];
  if (!miss.isNull()) {
    if (!miss.is<JsonArrayConst>()) return false;
    JsonArrayConst arr = miss.as<JsonArrayConst>();
    if (arr.size() > REPLY_MAX_RANGES) return false;
    for (JsonVariantConst e : arr) {
      if (!e.is<JsonArrayConst>()) return false;
      JsonArrayConst p = e.as<JsonArrayConst>();
      if (p.size() != 2 || !p[0].is<uint32_t>() || !p[1].is<uint32_t>()) return false;
      uint32_t a = p[0], b = p[1];
      if (a < 1 || a > b) return false;
      r.missing[r.nMissing][0] = a;
      r.missing[r.nMissing][1] = b;
      r.nMissing++;
    }
  }

  JsonVariantConst rf = root["resend_from"];
  if (!rf.isNull()) {
    if (!rf.is<uint32_t>() || rf.as<uint32_t>() < 1) return false;
    r.resendFrom = rf.as<uint32_t>();
  }

  JsonVariantConst set = root["settings"];
  if (!set.isNull()) {
    if (!set.is<JsonObjectConst>()) return false;
    JsonObjectConst o = set.as<JsonObjectConst>();
    if (!replyStrPair(o, r.setBody, r.setSig) || !o["seq"].is<uint32_t>()) return false;
    r.setSeq = o["seq"].as<uint32_t>();
  }

  JsonVariantConst ota = root["ota"];
  if (!ota.isNull()) {
    if (!ota.is<JsonObjectConst>()) return false;
    if (!replyStrPair(ota.as<JsonObjectConst>(), r.otaBody, r.otaSig)) return false;   // "key" is only a hint: verifyAny tries every key
  }

  out = r;
  return true;
}

/* "Wed, 25 Nov 2026 06:00:00 GMT" -> seconds since 1970, or -1 for anything else.
   Exactly that shape (RFC 9110 IMF-fixdate), a real weekday and calendar date, year >= 1970. */
inline int64_t parseHttpDate(const char *s) {
  if (!s || strlen(s) != 29) return -1;
  static const char *const WD[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  static const char *const MO[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  static const int MDAYS[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (s[3] != ',' || s[4] != ' ' || s[7] != ' ' || s[11] != ' ' || s[16] != ' ' || s[19] != ':' || s[22] != ':' || s[25] != ' ' || strcmp(s + 26, "GMT")) return -1;
  auto num = [&](int at, int digits) -> int {
    int v = 0;
    for (int i = 0; i < digits; i++) {
      char c = s[at + i];
      if (c < '0' || c > '9') return -1;
      v = v * 10 + (c - '0');
    }
    return v;
  };
  int wd = -1, mo = -1;
  for (int i = 0; i < 7; i++) if (!strncmp(s, WD[i], 3)) wd = i;
  for (int i = 0; i < 12; i++) if (!strncmp(s + 8, MO[i], 3)) mo = i;
  int day = num(5, 2), year = num(12, 4), hh = num(17, 2), mm = num(20, 2), ss = num(23, 2);
  if (wd < 0 || mo < 0 || day < 1 || year < 1970 || hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59) return -1;
  bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
  if (day > MDAYS[mo] + (mo == 1 && leap ? 1 : 0)) return -1;
  int64_t y = year - (mo < 2 ? 1 : 0);                  // days from the civil date (Hinnant)
  int64_t era = y / 400, yoe = y - era * 400;
  int64_t doy = (153 * (mo + (mo > 1 ? -2 : 10)) + 2) / 5 + day - 1;
  int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  int64_t days = era * 146097 + doe - 719468;
  if ((int)((days % 7 + 11) % 7) != wd) return -1;      // 1970-01-01 was a Thursday (4)
  return days * 86400 + hh * 3600 + mm * 60 + ss;
}

/* {"error":"<code>"} -> code. False if it is not that, is cut, or the code does not fit cap. */
inline bool parseErrorCode(const char *json, size_t len, char *code, size_t cap) {
  if (!json || len == 0 || len > REPLY_MAX_INPUT || !code || cap == 0) return false;
  JsonDocument doc;
  if (deserializeJson(doc, json, len, DeserializationOption::NestingLimit(REPLY_NESTING))) return false;
  if (!doc.is<JsonObjectConst>() || !doc["error"].is<const char *>()) return false;
  const char *e = doc["error"].as<const char *>();
  if (!e || strlen(e) + 1 > cap) return false;
  strcpy(code, e);
  return true;
}

enum class ReplyClass { Ok, ClockSkew, AuthFail, LostRejected, Retry };

/* What a reply means. The status decides first. carriedLost: the request body held a
   lost declaration, so any 400 is taken to be about it (a malformed range, or
   lost_above_high_water) and the next batch goes without. */
inline ReplyClass classifyReply(int status, const char *errorCode, bool carriedLost = false) {
  if (status >= 200 && status < 300) return ReplyClass::Ok;
  if (status == 401) return (errorCode && !strcmp(errorCode, "clock_skew")) ? ReplyClass::ClockSkew : ReplyClass::AuthFail;
  if (status == 400 && (carriedLost || (errorCode && !strcmp(errorCode, "lost_above_high_water")))) return ReplyClass::LostRejected;
  return ReplyClass::Retry;
}
