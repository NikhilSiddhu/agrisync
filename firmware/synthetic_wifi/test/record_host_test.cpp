/*
 * Host test for the 1.7 reading record (src/record.h): the Reading struct and
 * its JSON, CRC-32 record lines, and the seq allocator that never reuses a
 * number after a power cut. Preferences is the in-memory one in arduino_shim.h.
 *
 *   firmware/synthetic_wifi/test/run_all.sh record
 *
 * Exits 1 if any check fails.
 */
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

#include "arduino_shim.h"
#include "record.h"

// ------------------------------------------------------------ checks
static int g_pass = 0, g_fail = 0;
static const char *g_case = "";

#define CHECK(c) do { if (c) g_pass++; else { g_fail++; \
  printf("  FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #c); } } while (0)

// ------------------------------------------------------------ a small JSON reader
// Enough to prove the output is one well-formed JSON object and to pull out the
// raw text of a top-level value by key ("null", "12", "\"x\"", "{...}").
struct Json {
  const char *p, *end;
  bool err = false;
  void ws() { while (p < end && (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r')) p++; }
  bool lit(const char *s) { size_t n = strlen(s); if ((size_t)(end - p) >= n && !strncmp(p, s, n)) { p += n; return true; } return false; }
  void str(std::string *out = nullptr) {
    if (p >= end || *p != '"') { err = true; return; }
    p++;
    while (p < end && *p != '"') {
      if ((unsigned char)*p < 0x20) { err = true; return; }          // raw control character
      if (*p == '\\') {
        p++;
        if (p >= end) { err = true; return; }
        if (*p == 'u') { p += 4; if (p >= end) { err = true; return; } }
        else if (!strchr("\"\\/bfnrt", *p)) { err = true; return; }
      }
      if (out) out->push_back(*p);
      p++;
    }
    if (p >= end) { err = true; return; }
    p++;
  }
  void value(std::string *raw = nullptr) {
    ws();
    const char *a = p;
    if (p >= end) { err = true; return; }
    if (*p == '"') str();
    else if (*p == '{') object();
    else if (lit("null") || lit("true") || lit("false")) {}
    else {                                                            // number
      const char *q = p;
      if (p < end && *p == '-') p++;
      if (p >= end || !isdigit((unsigned char)*p)) { err = true; return; }
      while (p < end && (isdigit((unsigned char)*p) || *p == '.' || *p == 'e' || *p == 'E' || *p == '+' || *p == '-')) p++;
      (void)q;
    }
    if (raw && !err) raw->assign(a, p - a);
  }
  // keys/values of the top-level object, in order
  std::vector<std::pair<std::string, std::string>> kv;
  void object() {
    bool top = kv.empty() && depth == 0;
    depth++;
    p++;                                                              // {
    ws();
    if (p < end && *p == '}') { p++; depth--; return; }
    for (;;) {
      ws();
      std::string k, v;
      str(&k);
      if (err) return;
      ws();
      if (p >= end || *p != ':') { err = true; return; }
      p++;
      value(&v);
      if (err) return;
      if (top) kv.push_back({k, v});
      ws();
      if (p < end && *p == ',') { p++; continue; }
      if (p < end && *p == '}') { p++; depth--; return; }
      err = true; return;
    }
  }
  int depth = 0;
};

// Parses `s` as one JSON object with nothing after it.
static bool parseObject(const std::string &s, Json &j) {
  j.p = s.data(); j.end = s.data() + s.size();
  j.ws();
  if (j.p >= j.end || *j.p != '{') return false;
  j.object();
  j.ws();
  return !j.err && j.p == j.end;
}
static const std::string *field(const Json &j, const char *key) {
  for (auto &e : j.kv) if (e.first == key) return &e.second;
  return nullptr;
}

static const char *SENSOR_KEYS[] = {"air_temp_c", "humidity_pct", "pressure_hpa", "sht_temp_c", "sht_rh_pct",
  "sht_heater_s_ago", "canopy_temp_c", "soil_temp_c", "soil_kpa", "leaf_wet_mv", "rain_tips", "rain_wet",
  "sky_temp_c", "ir_amb_c", "battery_v", "panel_v"};
static const char *META_KEYS[] = {"device_id", "firmware", "core", "idf", "boot", "up_s", "seq", "tq", "ts_src",
  "sync_age_s", "power_state", "rssi", "free_heap", "min_heap", "flash_free_kb", "interval_s"};

static std::string toJson(const Reading &r) {
  char buf[kReadingJsonMax];
  size_t n = readingToJson(r, buf, sizeof(buf));
  CHECK(n > 0);
  CHECK(n == strlen(buf));
  return std::string(buf, n);
}

// ------------------------------------------------------------ tests: JSON
static void json_nulls_for_absent() {
  g_case = "json_nulls_for_absent";
  Reading r;
  r.air_temp_c = 24.5f;
  std::string s = toJson(r);
  Json j;
  CHECK(parseObject(s, j));
  CHECK(s.find("\"sht_rh_pct\":null") != std::string::npos);
  for (const char *k : SENSOR_KEYS) CHECK(field(j, k) != nullptr);
  for (const char *k : META_KEYS) CHECK(field(j, k) != nullptr);
  CHECK(*field(j, "air_temp_c") == "24.50");
  for (const char *k : SENSOR_KEYS)
    if (strcmp(k, "air_temp_c")) CHECK(*field(j, k) == "null");
  // no time and no reset reason: the keys are still there, null
  CHECK(field(j, "sampled_at") != nullptr && *field(j, "sampled_at") == "null");
  CHECK(field(j, "reset") != nullptr && *field(j, "reset") == "null");
  // the nested objects belong to later tasks
  CHECK(field(j, "sens") == nullptr && field(j, "modem_steps") == nullptr && field(j, "crash") == nullptr);
}

static void json_values_and_types() {
  g_case = "json_values_and_types";
  Reading r;
  r.device_id = "phytoplex-a"; r.firmware = "1.7.0"; r.core = "3.3.13"; r.idf = "v5.5.6";
  r.boot = 12; r.up_s = 3600; r.seq = 4000000000u; r.sampled_at = 1763456789u;
  r.tq = "synced"; r.ts_src = "nitz"; r.sync_age_s = 42; r.power_state = 1;
  r.air_temp_c = 21.256f; r.humidity_pct = 88.04f; r.pressure_hpa = 1013.25f;
  r.sht_temp_c = -3.5f; r.sht_rh_pct = 99.5f; r.sht_heater_s_ago = 1200;
  r.canopy_temp_c = 18.0f; r.soil_temp_c = 16.75f; r.soil_kpa = -12.5f; r.leaf_wet_mv = 1234.5f;
  r.rain_tips = 3; r.rain_wet = 12.5f; r.sky_temp_c = -40.0f; r.ir_amb_c = 20.0f;
  r.battery_v = 12.6543f; r.panel_v = 0.0f;
  r.rssi = -71; r.free_heap = 180000; r.min_heap = 150000; r.flash_free_kb = 900; r.interval_s = 300;
  r.reset = "brownout";
  std::string s = toJson(r);
  Json j;
  CHECK(parseObject(s, j));
  CHECK(*field(j, "device_id") == "\"phytoplex-a\"");
  CHECK(*field(j, "firmware") == "\"1.7.0\"");
  CHECK(*field(j, "boot") == "12");                       // integers carry no decimal point
  CHECK(*field(j, "up_s") == "3600");
  CHECK(*field(j, "seq") == "4000000000");                // full uint32 range
  CHECK(*field(j, "sampled_at") == "1763456789");
  CHECK(*field(j, "tq") == "\"synced\"");
  CHECK(*field(j, "ts_src") == "\"nitz\"");
  CHECK(*field(j, "sync_age_s") == "42");
  CHECK(*field(j, "power_state") == "1");
  CHECK(*field(j, "air_temp_c") == "21.26");
  CHECK(*field(j, "humidity_pct") == "88.04");
  CHECK(*field(j, "pressure_hpa") == "1013.25");
  CHECK(*field(j, "sht_temp_c") == "-3.50");
  CHECK(*field(j, "sht_heater_s_ago") == "1200");
  CHECK(*field(j, "soil_kpa") == "-12.50");
  CHECK(*field(j, "leaf_wet_mv") == "1234.50");
  CHECK(*field(j, "rain_tips") == "3");                   // a count, not 3.0
  CHECK(*field(j, "rain_wet") == "12.50");
  CHECK(*field(j, "battery_v") == "12.654");
  CHECK(*field(j, "panel_v") == "0.000");                 // zero is a reading, not "absent"
  CHECK(*field(j, "rssi") == "-71");
  CHECK(*field(j, "free_heap") == "180000");
  CHECK(*field(j, "flash_free_kb") == "900");
  CHECK(*field(j, "interval_s") == "300");
  CHECK(*field(j, "reset") == "\"brownout\"");
  // no key twice
  std::set<std::string> seen;
  for (auto &e : j.kv) CHECK(seen.insert(e.first).second);
}

static void json_nonfinite_and_absent_ints() {
  g_case = "json_nonfinite_and_absent_ints";
  Reading r;
  r.air_temp_c = INFINITY;
  r.humidity_pct = -INFINITY;
  r.pressure_hpa = NAN;
  std::string s = toJson(r);
  Json j;
  CHECK(parseObject(s, j));                               // "inf" or "nan" would not parse
  CHECK(*field(j, "air_temp_c") == "null" && *field(j, "humidity_pct") == "null" && *field(j, "pressure_hpa") == "null");
  CHECK(*field(j, "rain_tips") == "null");                // never fitted -> null, not 0
  CHECK(*field(j, "sht_heater_s_ago") == "null");
  CHECK(*field(j, "sync_age_s") == "null");
  CHECK(*field(j, "rssi") == "null");
  CHECK(*field(j, "flash_free_kb") == "null");
  CHECK(*field(j, "power_state") == "null");
  CHECK(*field(j, "tq") == "null");                       // no string given
  r.rain_tips = 0;
  s = toJson(r);
  Json j2;
  CHECK(parseObject(s, j2));
  CHECK(*field(j2, "rain_tips") == "0");                   // zero tips is a count
  r.reset = "";                                           // empty means not set: null, key still present
  s = toJson(r);
  Json j3;
  CHECK(parseObject(s, j3));
  CHECK(*field(j3, "reset") == "null");
  CHECK(*field(j3, "sampled_at") == "null");              // 0 means no time yet
  r.sampled_at = 1;
  s = toJson(r);
  Json j4;
  CHECK(parseObject(s, j4));
  CHECK(*field(j4, "sampled_at") == "1");
}

static void json_escapes_strings() {
  g_case = "json_escapes_strings";
  Reading r;
  r.device_id = "a\"b\\c\nd\te\x01" "f";
  std::string s = toJson(r);
  Json j;
  CHECK(parseObject(s, j));
  CHECK(s.find('\n') == std::string::npos);               // a record line must stay one line
  CHECK(s.find('\t') == std::string::npos);
  CHECK(*field(j, "device_id") == "\"a\\\"b\\\\c\\nd\\te\\u0001f\"");
}

static void json_absurd_floats() {
  g_case = "json_absurd_floats";
  Reading r;
  r.device_id = "phytoplex-a"; r.seq = 9; r.air_temp_c = 21.5f; r.battery_v = 12.5f;
  r.soil_kpa = 3e38f;                                     // a garbage reading prints ~40 digits as a plain %f
  r.sky_temp_c = -3e38f;
  r.panel_v = 1e9f;                                       // the limit itself is a number
  r.leaf_wet_mv = 1.0000001e9f;
  char buf[kReadingJsonMax];
  size_t n = readingToJson(r, buf, sizeof(buf));
  CHECK(n > 0);                                           // the reading is not lost
  Json j;
  CHECK(parseObject(std::string(buf, n), j));
  CHECK(*field(j, "soil_kpa") == "null");
  CHECK(*field(j, "sky_temp_c") == "null");
  CHECK(*field(j, "leaf_wet_mv") == "null");
  CHECK(*field(j, "panel_v") == "1000000000.000");
  CHECK(*field(j, "air_temp_c") == "21.50");              // the others are intact
  CHECK(*field(j, "battery_v") == "12.500");
  CHECK(*field(j, "seq") == "9");
  CHECK(*field(j, "device_id") == "\"phytoplex-a\"");
  // every float field absurd at once, and at the limit
  for (float v : {FLT_MAX, -FLT_MAX, 1e9f, -1e9f}) {
    Reading w;
    w.air_temp_c = w.humidity_pct = w.pressure_hpa = w.sht_temp_c = w.sht_rh_pct = v;
    w.canopy_temp_c = w.soil_temp_c = w.soil_kpa = w.leaf_wet_mv = w.rain_wet = v;
    w.sky_temp_c = w.ir_amb_c = w.battery_v = w.panel_v = v;
    w.device_id = "phytoplex-a"; w.firmware = "1.7.0"; w.core = "3.3.13"; w.idf = "v5.5.6";
    w.tq = "synced"; w.ts_src = "nitz"; w.reset = "brownout";
    w.boot = w.up_s = w.seq = w.sampled_at = 4294967295u;
    w.free_heap = w.min_heap = w.interval_s = 4294967295u;
    w.sync_age_s = w.rssi = w.flash_free_kb = w.power_state = w.sht_heater_s_ago = w.rain_tips = INT32_MIN + 1;
    size_t m = readingToJson(w, buf, sizeof(buf));
    CHECK(m > 0);
    Json k;
    CHECK(parseObject(std::string(buf, m), k));
    for (const char *key : SENSOR_KEYS) CHECK(field(k, key) != nullptr);
  }
}

static void json_does_not_fit() {
  g_case = "json_does_not_fit";
  Reading r;
  r.device_id = "phytoplex-a"; r.firmware = "1.7.0"; r.tq = "synced"; r.reset = "poweron"; r.sampled_at = 1;
  r.air_temp_c = 1; r.battery_v = 12;
  char big[kReadingJsonMax];
  size_t n = readingToJson(r, big, sizeof(big));
  CHECK(n > 0 && n < sizeof(big));
  // an exact-size heap block, so a one-byte overrun is caught by the address sanitizer
  for (size_t cap = 0; cap <= n; cap++) {
    char *b = (char *)malloc(cap ? cap : 1);
    CHECK(readingToJson(r, b, cap) == 0);                 // no room for the object plus its NUL
    if (cap) CHECK(b[0] == '\0');                         // and what is left is an empty string
    free(b);
  }
  char *b = (char *)malloc(n + 1);
  CHECK(readingToJson(r, b, n + 1) == n);                 // exactly enough
  free(b);
  CHECK(readingToJson(r, nullptr, 0) == 0);
  // the worst case with 15..40-char strings and 7-digit floats fits kReadingJsonMax
  Reading w;
  static char id[40], fw[16], cr[16], idf[24], tq[16], src[16], rs[24];
  memset(id, 'x', sizeof id - 1); memset(fw, 'x', sizeof fw - 1); memset(cr, 'x', sizeof cr - 1);
  memset(idf, 'x', sizeof idf - 1); memset(tq, 'x', sizeof tq - 1); memset(src, 'x', sizeof src - 1);
  memset(rs, 'x', sizeof rs - 1);
  w.device_id = id; w.firmware = fw; w.core = cr; w.idf = idf; w.tq = tq; w.ts_src = src; w.reset = rs;
  w.boot = w.up_s = w.seq = w.sampled_at = 4294967295u;
  w.sync_age_s = w.rssi = w.flash_free_kb = w.power_state = INT32_MIN + 1;
  w.sht_heater_s_ago = w.rain_tips = INT32_MIN + 1;
  w.free_heap = w.min_heap = w.interval_s = 4294967295u;
  w.air_temp_c = w.humidity_pct = w.pressure_hpa = w.sht_temp_c = w.sht_rh_pct = w.canopy_temp_c = -1234567.0f;
  w.soil_temp_c = w.soil_kpa = w.leaf_wet_mv = w.rain_wet = w.sky_temp_c = w.ir_amb_c = -1234567.0f;
  w.battery_v = w.panel_v = -1234567.0f;
  CHECK(readingToJson(w, big, sizeof(big)) > 0);
}

static void json_open_for_appending() {
  g_case = "json_open_for_appending";
  Reading r;
  r.seq = 7;
  char whole[kReadingJsonMax], open[kReadingJsonMax];
  size_t nw = readingToJson(r, whole, sizeof(whole));
  size_t no = readingToJsonOpen(r, open, sizeof(open));
  CHECK(nw > 0 && no == nw - 1);
  CHECK(open[no] == '\0');                                // terminated, ready for strcat/snprintf at open+no
  CHECK(strncmp(whole, open, no) == 0 && whole[nw - 1] == '}');
  std::string s(open, no);
  CHECK(s.back() != '}' && s.back() != ',');              // caller adds ",\"sens\":{...}}"
  s += ",\"sens\":{\"cam\":\"ok\"}}";
  Json j;
  CHECK(parseObject(s, j));
  CHECK(field(j, "sens") != nullptr && *field(j, "sens") == "{\"cam\":\"ok\"}");
  CHECK(*field(j, "seq") == "7");
  CHECK(readingToJsonOpen(r, open, no) == 0);             // needs the NUL
  CHECK(readingToJsonOpen(r, open, no + 1) == no);
}

// ------------------------------------------------------------ tests: CRC and lines
static uint32_t crcOf(const char *s) { return crc32((const uint8_t *)s, strlen(s)); }

static void crc_known_values() {
  g_case = "crc_known_values";
  CHECK(crcOf("123456789") == 0xCBF43926u);               // the IEEE 802.3 check value
  CHECK(crcOf("") == 0u);
  CHECK(crcOf("a") == 0xE8B7BE43u);
  CHECK(crcOf("The quick brown fox jumps over the lazy dog") == 0x414FA339u);
  // agrees with zlib's polynomial on binary data: all 256 byte values
  uint8_t all[256];
  for (int i = 0; i < 256; i++) all[i] = (uint8_t)i;
  CHECK(crc32(all, 256) == 0x29058C73u);
}

static void crc_roundtrip() {
  g_case = "crc_roundtrip";
  Reading r;
  r.device_id = "phytoplex-a"; r.seq = 99; r.air_temp_c = 20.0f;
  std::string json = toJson(r);
  char line[kReadingJsonMax + 16];
  size_t n = recordLine(json.c_str(), line, sizeof(line));
  CHECK(n == json.size() + 10);                           // 8 hex + TAB + json + LF
  CHECK(n == strlen(line));
  CHECK(line[8] == '\t' && line[n - 1] == '\n');
  char want[9];
  snprintf(want, sizeof want, "%08x", (unsigned)crcOf(json.c_str()));
  CHECK(strncmp(line, want, 8) == 0);
  const char *jp = nullptr; size_t jl = 0;
  CHECK(recordParse(line, n, &jp, &jl));
  CHECK(jl == json.size() && jp == line + 9 && memcmp(jp, json.data(), jl) == 0);
  // without the newline (a queue that strips it) parses the same
  jp = nullptr; jl = 0;
  CHECK(recordParse(line, n - 1, &jp, &jl));
  CHECK(jl == json.size() && memcmp(jp, json.data(), jl) == 0);
  // the CRC is lower-case hex, exactly as written; upper case is not a record
  CHECK(recordParse("cbf43926\t123456789\n", 19, &jp, &jl));
  CHECK(!recordParse("CBF43926\t123456789\n", 19, &jp, &jl));
  // recordLine: capacity is checked, and NUL fits
  for (size_t cap = 0; cap <= n; cap++) {
    char *b = (char *)malloc(cap ? cap : 1);
    CHECK(recordLine(json.c_str(), b, cap) == 0);
    free(b);
  }
  char *b = (char *)malloc(n + 1);
  CHECK(recordLine(json.c_str(), b, n + 1) == n);
  free(b);
  // a json holding a raw newline would split the line; refuse it
  CHECK(recordLine("{\"a\":\n1}", line, sizeof line) == 0);
  CHECK(recordLine(nullptr, line, sizeof line) == 0);
}

static void crc_detects_flip() {
  g_case = "crc_detects_flip";
  Reading r;
  r.device_id = "phytoplex-a"; r.seq = 5; r.air_temp_c = 20.0f;
  std::string json = toJson(r);
  char line[kReadingJsonMax + 16];
  size_t n = recordLine(json.c_str(), line, sizeof(line));
  const char *jp; size_t jl;
  int accepted = 0;
  for (size_t i = 0; i < n - 1; i++) {                    // every bit of the line except the LF
    for (int bit = 0; bit < 8; bit++) {
      std::string t(line, n);
      t[i] = (char)(t[i] ^ (1 << bit));
      if (recordParse(t.data(), t.size(), &jp, &jl)) accepted++;
    }
  }
  CHECK(accepted == 0);
  // a swapped pair of bytes and a changed digit
  std::string t(line, n);
  t[20] = (char)(t[20] + 1);
  CHECK(!recordParse(t.data(), t.size(), &jp, &jl));
}

static void torn_line_rejected() {
  g_case = "torn_line_rejected";
  Reading r;
  r.device_id = "phytoplex-a"; r.seq = 5; r.air_temp_c = 20.0f; r.reset = "panic";
  std::string json = toJson(r);
  char line[kReadingJsonMax + 16];
  size_t n = recordLine(json.c_str(), line, sizeof(line));
  const char *jp; size_t jl;
  // a power cut leaves any prefix; only the whole line (with or without its LF) is a record
  for (size_t len = 0; len + 1 < n; len++) CHECK(!recordParse(line, len, &jp, &jl));
  CHECK(recordParse(line, n - 1, &jp, &jl));
  CHECK(recordParse(line, n, &jp, &jl));
  // empty json with the CRC of nothing is not a record
  CHECK(!recordParse("00000000\t\n", 10, &jp, &jl));
  CHECK(!recordParse("00000000\t", 9, &jp, &jl));
  // malformed headers
  CHECK(!recordParse("zzzzzzzz\t{}\n", 12, &jp, &jl));
  std::string nospace(line, n);
  nospace[8] = ' ';
  CHECK(!recordParse(nospace.data(), nospace.size(), &jp, &jl));
  // extra bytes after the newline are not part of a record
  std::string two(line, n);
  two += "0000";
  CHECK(!recordParse(two.data(), two.size(), &jp, &jl));
  CHECK(!recordParse(nullptr, 0, &jp, &jl));
}

// ------------------------------------------------------------ tests: seq
static uint32_t nvsSeqHi() {
  Preferences p;
  p.begin("ps17", true);
  uint32_t v = p.getUInt("seq_hi", 0);
  p.end();
  return v;
}

static void seq_starts_and_counts() {
  g_case = "seq_starts_and_counts";
  g_nvs.clear(); g_nvsWrites = 0; g_nvsFailWrites = false;
  SeqAllocator a;
  a.begin();                                              // first boot: nothing stored
  CHECK(a.next() == 1);                                   // 0 is never issued: ack_through 0 means "nothing"
  CHECK(a.next() == 2);
  CHECK(a.next() == 3);
  CHECK(nvsSeqHi() == 65);                                // 1..64 reserved
  SeqAllocator b;
  b.begin(1000);                                          // begin(persisted) needs no NVS read
  CHECK(b.next() == 1000);
  CHECK(b.next() == 1001);
}

static void seq_first_is_one() {
  g_case = "seq_first_is_one";
  g_nvs.clear(); g_nvsWrites = 0; g_nvsFailWrites = false;
  SeqAllocator a;
  a.begin();                                              // fresh NVS: no ps17/seq_hi at all
  CHECK(a.next() == 1);
  // cut after the first reading, before any later save: the block 1..64 is already stored
  shimReboot();
  SeqAllocator b;
  b.begin();
  uint32_t v = b.next();
  CHECK(v != 0 && v > 1);                                 // never 0, never the 1 already handed out
  // begin(0), as a caller that read a missing key would pass it, is the same
  SeqAllocator c;
  c.begin(0);
  CHECK(c.next() == 1);
  // a failed first save still starts at 1, and keeps retrying
  g_nvs.clear(); g_nvsFailWrites = true;
  SeqAllocator d;
  d.begin();
  CHECK(d.next() == 1 && d.lastSaveFailed());
  g_nvsFailWrites = false;
  CHECK(d.next() == 2 && !d.lastSaveFailed());
  CHECK(nvsSeqHi() == 66);
}

static void seq_persists_every_64() {
  g_case = "seq_persists_every_64";
  g_nvs.clear(); g_nvsWrites = 0; g_nvsFailWrites = false;
  SeqAllocator a;
  a.begin();
  for (int i = 0; i < 64; i++) { CHECK(a.next() == (uint32_t)i + 1); CHECK(nvsSeqHi() == 65); }
  CHECK(g_nvsWrites == 1);                                // 64 numbers, one flash write
  CHECK(a.next() == 65);                                  // the 65th takes the next block
  CHECK(nvsSeqHi() == 129);
  CHECK(g_nvsWrites == 2);
  for (int i = 65; i < 1000; i++) a.next();
  CHECK(g_nvsWrites == 16);                               // 1000 numbers -> 16 blocks of 64
  CHECK(nvsSeqHi() == 1025);
}

static void seq_never_reused_after_cut() {
  g_case = "seq_never_reused_after_cut";
  g_nvs.clear(); g_nvsWrites = 0; g_nvsFailWrites = false;
  SeqAllocator a;
  a.begin();
  uint32_t last = 0;
  for (int i = 0; i < 100; i++) last = a.next();
  CHECK(last == 100);
  // power cut: nothing is written at that moment; the RAM object just vanishes
  shimReboot();
  SeqAllocator b;
  b.begin();                                              // reads ps17/seq_hi
  uint32_t first = b.next();
  CHECK(first > 100);                                     // "next() > 100" from the plan
  CHECK(first > last);
  CHECK(first == 129);                                    // the block that was already reserved

  // Cut at every count from 0 to 300, many times over: the next boot always starts
  // above everything handed out so far, and a cut right after a block boundary too.
  g_nvs.clear();
  uint32_t maxSeen = 0; bool any = false;                 // seq 0 must never appear
  for (int cycle = 0; cycle < 300; cycle++) {
    SeqAllocator s;
    s.begin();
    for (int i = 0; i < cycle; i++) {
      uint32_t v = s.next();
      CHECK(v != 0);
      if (any) CHECK(v > maxSeen);
      maxSeen = v; any = true;
    }
    shimReboot();
  }
}

static void seq_write_failure_retries() {
  g_case = "seq_write_failure_retries";
  g_nvs.clear(); g_nvsWrites = 0; g_nvsFailWrites = false;
  SeqAllocator a;
  a.begin();
  for (int i = 0; i < 64; i++) a.next();                  // block 1..64 reserved and saved
  CHECK(nvsSeqHi() == 65);
  g_nvsFailWrites = true;                                 // NVS refuses the next block
  CHECK(a.next() == 65);                                  // still hands a number out (the box keeps sampling)
  CHECK(nvsSeqHi() == 65);
  CHECK(a.lastSaveFailed());
  CHECK(a.next() == 66);
  g_nvsFailWrites = false;
  CHECK(a.next() == 67);                                  // retried on the next call, and it took
  CHECK(nvsSeqHi() == 131);                               // block taken from where the counter now stands
  CHECK(!a.lastSaveFailed());
  // a cut now still leaves nothing reused
  shimReboot();
  SeqAllocator b;
  b.begin();
  CHECK(b.next() > 67);
}

static void seq_corrupt_seq_hi_clamped() {
  g_case = "seq_corrupt_seq_hi_clamped";
  const uint32_t ceil = UINT32_MAX - 2 * SeqAllocator::kBlock;
  for (uint32_t bad : {UINT32_MAX, UINT32_MAX - 1, UINT32_MAX - 64, ceil + 1}) {
    g_nvs.clear(); g_nvsWrites = 0; g_nvsFailWrites = false;
    SeqAllocator a;
    a.begin(bad);                                         // a seq_hi that cannot be right
    CHECK(a.corruptSeen());
    unsigned w0 = g_nvsWrites;
    uint32_t prev = 0;
    for (int i = 0; i < 1000; i++) {
      uint32_t v = a.next();
      CHECK(v != 0);                                      // never 0, never wrapped
      CHECK(v >= ceil);                                   // never restarts low: the server already holds those
      CHECK(v >= prev);
      prev = v;
    }
    CHECK(g_nvsWrites <= w0 + 1);                         // bounded: not one flash write per call
    CHECK(g_nvsWrites == 0);
  }
  // the value just under the ceiling is a normal start; counting up to it, then stuck at it
  {
    g_nvs.clear(); g_nvsWrites = 0; g_nvsFailWrites = false;
    SeqAllocator a;
    a.begin(ceil - 10);
    CHECK(!a.corruptSeen());
    uint32_t prev = 0;
    for (int i = 0; i < 500; i++) {
      uint32_t v = a.next();
      CHECK(v != 0 && v >= prev && v <= ceil);
      if (i < 10) CHECK(v == ceil - 10 + (uint32_t)i);    // strictly increasing until the ceiling
      prev = v;
    }
    CHECK(prev == ceil);
    CHECK(a.corruptSeen());                               // reaching the ceiling sets the flag
    CHECK(g_nvsWrites <= 2);
    CHECK(nvsSeqHi() < UINT32_MAX);                       // no wrapped value ever written
  }
  // an ordinary start does not set the flag
  g_nvs.clear();
  SeqAllocator b;
  b.begin();
  b.next();
  CHECK(!b.corruptSeen());
}

static void seq_first_boot_readonly_namespace_absent() {
  g_case = "seq_first_boot_readonly_namespace_absent";
  g_nvs.clear(); g_nvsWrites = 0; g_nvsFailWrites = false;
  {
    Preferences p;
    CHECK(!p.begin("ps17", true));                        // real NVS: read-only open of a missing namespace fails
    CHECK(p.begin("ps17", false));                        // read-write creates it
    p.end();
    Preferences q;
    CHECK(!q.begin("ps17", true));                        // still no keys, still false
  }
  SeqAllocator a;
  a.begin();                                              // goes through that failing open
  CHECK(a.next() == 1);
  CHECK(!a.lastSaveFailed());
  Preferences p;
  CHECK(p.begin("ps17", true));                           // now it has a key
  CHECK(p.getUInt("seq_hi", 0) == 65);
  p.end();
}

static void seq_cut_right_after_save() {
  g_case = "seq_cut_right_after_save";
  g_nvs.clear(); g_nvsWrites = 0; g_nvsFailWrites = false;
  // The save of a new block succeeds inside next(); the box is cut before the caller
  // does anything with the number. After the reboot nothing handed out is repeated.
  // Count 1 is a block's first call, 64 its last, 65 the next block's first.
  for (int count = 1; count <= 400; count++) {
    g_nvs.clear();
    SeqAllocator a;
    a.begin();
    uint32_t last = 0;
    for (int i = 0; i < count; i++) last = a.next();
    unsigned writesBefore = g_nvsWrites;
    CHECK(nvsSeqHi() > last);                             // what is stored already covers the number handed out
    shimReboot();                                         // power cut; the RAM object is gone
    CHECK(g_nvsWrites == writesBefore);                   // and the cut itself wrote nothing
    SeqAllocator b;
    b.begin();
    uint32_t first = b.next();
    CHECK(first > last);
    CHECK(first != 0);
  }
}

int main() {
  json_nulls_for_absent();
  json_values_and_types();
  json_nonfinite_and_absent_ints();
  json_escapes_strings();
  json_absurd_floats();
  json_does_not_fit();
  json_open_for_appending();
  crc_known_values();
  crc_roundtrip();
  crc_detects_flip();
  torn_line_rejected();
  seq_starts_and_counts();
  seq_first_is_one();
  seq_persists_every_64();
  seq_never_reused_after_cut();
  seq_write_failure_retries();
  seq_corrupt_seq_hi_clamped();
  seq_first_boot_readonly_namespace_absent();
  seq_cut_right_after_save();
  printf("record_host_test: %d checks passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
