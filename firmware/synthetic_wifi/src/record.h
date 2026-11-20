#pragma once
/*
 * The 1.7 reading record: one sample as a struct, as JSON, and as a line in the
 * queue file; and the sequence number that names it.
 *
 *   Reading            every payload field (design: Global Constraints)
 *   readingToJson      the complete JSON object
 *   readingToJsonOpen  the same, left open so the caller can append the nested
 *                      objects (sens{}, modem_steps{}, crash{}) and close it
 *   crc32              CRC-32/IEEE, table-free
 *   recordLine         "%08x\t<json>\n"      what goes in the queue file
 *   recordParse        checks a line read back; false if torn or corrupt
 *   SeqAllocator       seq numbers that are never reused, even after a power cut
 *
 * No String, no heap: everything is snprintf into a buffer the caller owns.
 * Needs <Preferences.h> on the board; test/arduino_shim.h supplies one on a
 * computer (include it first).
 */
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#if __has_include(<Preferences.h>)
#include <Preferences.h>
#endif

// ------------------------------------------------------------------ Reading
/*
 * "Absent" is spelled one way per type, and always serialises as JSON null:
 *   float            NAN (infinities are treated the same: JSON has no inf/nan)
 *   int32_t          READING_NO_INT
 *   const char*      nullptr
 * so a sensor that is not fitted or did not answer is never mistaken for zero.
 */
static const int32_t READING_NO_INT = INT32_MIN;

struct Reading {
  // --- identity and time ------------------------------------------------
  const char *device_id = nullptr;     // string, JSON-escaped; "device_id"
  const char *firmware = nullptr;      // "1.7.0"
  const char *core = nullptr;          // Arduino core version
  const char *idf = nullptr;           // ESP-IDF version
  uint32_t boot = 0;                   // boot counter
  uint32_t up_s = 0;                   // seconds since this boot
  uint32_t seq = 0;                    // from SeqAllocator; whole uint32 range
  uint32_t sampled_at = 0;             // epoch seconds; 0 = no time yet, serialised as null
  const char *tq = nullptr;            // time quality: "synced", "stepped", ...
  const char *ts_src = nullptr;        // time source: "cntp", "nitz", "date"
  int32_t sync_age_s = READING_NO_INT; // seconds since the last time sync
  int32_t power_state = READING_NO_INT;// load-shedding state 0..3

  // --- sensors: every one is always in the JSON, null when absent ---------
  float air_temp_c = NAN;              // BME280
  float humidity_pct = NAN;
  float pressure_hpa = NAN;
  float sht_temp_c = NAN;              // SHT45
  float sht_rh_pct = NAN;
  int32_t sht_heater_s_ago = READING_NO_INT;   // seconds since the SHT heater last ran
  float canopy_temp_c = NAN;
  float soil_temp_c = NAN;
  float soil_kpa = NAN;
  float leaf_wet_mv = NAN;
  int32_t rain_tips = READING_NO_INT;  // a count (integer), not a float
  float rain_wet = NAN;                // rain-plate wet fraction, percent
  float sky_temp_c = NAN;
  float ir_amb_c = NAN;
  float battery_v = NAN;
  float panel_v = NAN;

  // --- link and health ---------------------------------------------------
  int32_t rssi = READING_NO_INT;       // dBm
  uint32_t free_heap = 0;
  uint32_t min_heap = 0;
  int32_t flash_free_kb = READING_NO_INT;
  uint32_t interval_s = 0;             // the sampling interval in force
  const char *reset = nullptr;         // reset reason; nullptr or "" serialises as null
};

/*
 * Number formats, one per field (fixed point, so a value never turns into 1e+03
 * and the lines stay readable):
 *   %.2f   air_temp_c humidity_pct pressure_hpa sht_temp_c sht_rh_pct canopy_temp_c
 *          soil_temp_c soil_kpa leaf_wet_mv rain_wet sky_temp_c ir_amb_c
 *          A float beyond +-1e9 (or NaN/inf) is null, so a float is at most 15 characters.
 *   %.3f   battery_v panel_v
 *   integers (%d / %lu, no decimal point): everything else
 * Key order is fixed: identity and time, the 16 sensors, then link and health.
 */

// Big enough for any Reading with strings up to ~40 characters: every float is at
// most 15 characters (see above), so only enormous or heavily escaped strings can
// overflow it, and then readingToJson returns 0 rather than truncating.
static const size_t kReadingJsonMax = 1280;

namespace record_detail {

struct Out {
  char *b; size_t cap; size_t n; bool ok;
  Out(char *buf, size_t c) : b(buf), cap(c), n(0), ok(buf && c > 0) { if (ok) b[0] = '\0'; }
  void put(const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
    if (!ok) return;
    va_list ap; va_start(ap, fmt);
    int w = vsnprintf(b + n, cap - n, fmt, ap);
    va_end(ap);
    if (w < 0 || (size_t)w >= cap - n) { ok = false; return; }    // would not fit with its NUL
    n += (size_t)w;
  }
  void key(const char *k) { put("%s\"%s\":", n > 1 ? "," : "", k); }
  void str(const char *k, const char *v) {
    key(k);
    if (!v) { put("null"); return; }
    put("\"");
    for (; *v && ok; v++) {
      unsigned char c = (unsigned char)*v;
      if (c == '"' || c == '\\') put("\\%c", c);
      else if (c == '\n') put("\\n");
      else if (c == '\r') put("\\r");
      else if (c == '\t') put("\\t");
      else if (c < 0x20) put("\\u%04x", c);
      else put("%c", c);
    }
    put("\"");
  }
  void flt(const char *k, float v, int decimals) {
    key(k);
    // Anything beyond +-1e9 is garbage for every sensor here, and as a plain %f it would
    // print up to 40 digits and could cost the whole reading; null it like NaN.
    if (std::isfinite(v) && std::fabs(v) <= 1e9f) put("%.*f", decimals, (double)v); else put("null");
  }
  void i32(const char *k, int32_t v) { key(k); if (v == READING_NO_INT) put("null"); else put("%ld", (long)v); }
  void u32(const char *k, uint32_t v) { key(k); put("%lu", (unsigned long)v); }
  void u32OrNull(const char *k, uint32_t v) { key(k); if (v) put("%lu", (unsigned long)v); else put("null"); }
};

}  // namespace record_detail

/*
 * The JSON object for `r`, left open: it ends after the last value, with no
 * closing brace, and is NUL-terminated. The caller appends more members, each
 * starting with a comma, then the closing brace:
 *
 *   size_t n = readingToJsonOpen(r, buf, cap);
 *   n += snprintf(buf + n, cap - n, ",\"sens\":{...}}");
 *
 * Returns the length (without the NUL), or 0 if it does not fit in `cap`, in
 * which case out[0] is '\0'. The caller still has to check its own appends.
 */
inline size_t readingToJsonOpen(const Reading &r, char *out, size_t cap) {
  using namespace record_detail;
  Out o(out, cap);
  o.put("{");
  o.str("device_id", r.device_id);
  o.str("firmware", r.firmware);
  o.str("core", r.core);
  o.str("idf", r.idf);
  o.u32("boot", r.boot);
  o.u32("up_s", r.up_s);
  o.u32("seq", r.seq);
  o.u32OrNull("sampled_at", r.sampled_at);
  o.str("tq", r.tq);
  o.str("ts_src", r.ts_src);
  o.i32("sync_age_s", r.sync_age_s);
  o.i32("power_state", r.power_state);

  o.flt("air_temp_c", r.air_temp_c, 2);
  o.flt("humidity_pct", r.humidity_pct, 2);
  o.flt("pressure_hpa", r.pressure_hpa, 2);
  o.flt("sht_temp_c", r.sht_temp_c, 2);
  o.flt("sht_rh_pct", r.sht_rh_pct, 2);
  o.i32("sht_heater_s_ago", r.sht_heater_s_ago);
  o.flt("canopy_temp_c", r.canopy_temp_c, 2);
  o.flt("soil_temp_c", r.soil_temp_c, 2);
  o.flt("soil_kpa", r.soil_kpa, 2);
  o.flt("leaf_wet_mv", r.leaf_wet_mv, 2);
  o.i32("rain_tips", r.rain_tips);
  o.flt("rain_wet", r.rain_wet, 2);
  o.flt("sky_temp_c", r.sky_temp_c, 2);
  o.flt("ir_amb_c", r.ir_amb_c, 2);
  o.flt("battery_v", r.battery_v, 3);
  o.flt("panel_v", r.panel_v, 3);

  o.i32("rssi", r.rssi);
  o.u32("free_heap", r.free_heap);
  o.u32("min_heap", r.min_heap);
  o.i32("flash_free_kb", r.flash_free_kb);
  o.u32("interval_s", r.interval_s);
  o.str("reset", (r.reset && *r.reset) ? r.reset : nullptr);
  if (!o.ok) { if (out && cap) out[0] = '\0'; return 0; }
  return o.n;
}

// The complete JSON object. Returns its length (without the NUL), or 0 if it
// does not fit in `cap`.
inline size_t readingToJson(const Reading &r, char *out, size_t cap) {
  size_t n = readingToJsonOpen(r, out, cap);
  if (!n || n + 2 > cap) { if (out && cap) out[0] = '\0'; return 0; }
  out[n] = '}';
  out[n + 1] = '\0';
  return n + 1;
}

// ------------------------------------------------------------------ CRC-32
// IEEE 802.3, reflected, polynomial 0xEDB88320, init and final xor 0xFFFFFFFF.
// Bitwise, no table: a few cycles per byte matter less than 1 KB of flash.
inline uint32_t crc32(const uint8_t *data, size_t len) {
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; i++) {
    c ^= data[i];
    for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
  }
  return ~c;
}

// ------------------------------------------------------------------ record lines
/*
 * "%08x\t<json>\n": the CRC-32 of the json bytes in lower-case hex, a TAB, the
 * json, a newline. Returns the length written (without the NUL), or 0 if it
 * does not fit in `cap` or the json is empty or has a raw newline in it (which
 * would split the line; readingToJson never produces one).
 */
inline size_t recordLine(const char *json, char *out, size_t cap) {
  if (!json || !out || !cap) return 0;
  size_t jl = strlen(json);
  if (!jl || strchr(json, '\n')) return 0;
  if (jl + 11 > cap) return 0;                       // 8 hex + TAB + json + LF + NUL
  int w = snprintf(out, cap, "%08x\t", (unsigned)crc32((const uint8_t *)json, jl));
  if (w != 9) { out[0] = '\0'; return 0; }
  memcpy(out + 9, json, jl);
  out[9 + jl] = '\n';
  out[10 + jl] = '\0';
  return 10 + jl;
}

/*
 * Checks one line as read back from the queue file. `line`/`len` may end with
 * the "\n" or not (a reader that strips it is fine); nothing may follow it.
 * On success sets *json / *jlen to the json inside `line` (not NUL-terminated:
 * use the length) and returns true. False for a torn line (power cut mid-write),
 * a CRC mismatch, a malformed header or an empty json. The CRC must be lower-case hex,
 * as recordLine writes it, so a single flipped bit can never leave a line valid.
 */
inline bool recordParse(const char *line, size_t len, const char **json, size_t *jlen) {
  if (!line) return false;
  if (len && line[len - 1] == '\n') len--;
  if (len < 10 || line[8] != '\t') return false;     // 8 hex + TAB + at least one byte
  uint32_t want = 0;
  for (int i = 0; i < 8; i++) {
    char ch = line[i];
    uint32_t d;
    if (ch >= '0' && ch <= '9') d = (uint32_t)(ch - '0');
    else if (ch >= 'a' && ch <= 'f') d = (uint32_t)(ch - 'a' + 10);
    else return false;
    want = (want << 4) | d;
  }
  const char *j = line + 9;
  size_t jl = len - 9;
  if (memchr(j, '\n', jl)) return false;             // two records run together, or junk
  if (crc32((const uint8_t *)j, jl) != want) return false;
  if (json) *json = j;
  if (jlen) *jlen = jl;
  return true;
}

// ------------------------------------------------------------------ SeqAllocator
/*
 * Sequence numbers for readings, never reused, even if the power goes between
 * writing a record and saving a counter. The counter is saved ahead of use, in
 * blocks: NVS namespace "ps17", key "seq_hi" always holds a number above every
 * seq handed out so far. After a reboot the next seq is that number, so numbers
 * are skipped (a gap of up to 64) but never repeated.
 *
 *   SeqAllocator seq;
 *   seq.begin();          // at boot: reads ps17/seq_hi (absent on a first boot; first seq is 1)
 *   uint32_t s = seq.next();
 *
 * Flash is written once per 64 numbers, not once per reading. The first seq of
 * a fresh box is 1: seq 0 is never issued, because the server reads
 * ack_through 0 as "nothing acked". (A fresh box saves seq_hi = 65 on its first
 * next(), covering 1..64.)
 *
 * A stored seq_hi above UINT32_MAX - 128 cannot be real (that is 4 billion readings).
 * It is not trusted and not reset to 1, which could reuse numbers the server holds:
 * begin() clamps it to that ceiling and sets corruptSeen(). At the ceiling next()
 * keeps returning it, writes NVS no more, and never returns 0 or wraps.
 *
 * If NVS refuses a write, next() still returns a number (the box keeps
 * sampling), keeps the stored value as it was and tries again on the next call;
 * lastSaveFailed() says so. Until a save succeeds a power cut could repeat
 * numbers; the queue's CRC lines and the server's seq handling are what contain
 * that.
 */
class SeqAllocator {
 public:
  static const uint32_t kBlock = 64;
  static const uint32_t kCeiling = UINT32_MAX - 2 * kBlock;   // the largest seq ever handed out

  // Start from what NVS holds.
  void begin() {
    uint32_t v = 0;
    Preferences p;
    if (p.begin("ps17", true)) { v = p.getUInt("seq_hi", 0); p.end(); }
    begin(v);
  }
  // Start from a value the caller already read (the stored seq_hi). Does not touch NVS.
  // seq 0 is never issued (the server reads ack_through 0 as "nothing acked"), so a
  // fresh box (persisted 0) starts at 1; hi_ stays 0 so the first next() reserves 1..64.
  void begin(uint32_t persisted) {
    failed_ = false;
    corrupt_ = persisted > kCeiling;
    if (corrupt_) persisted = kCeiling;
    hi_ = persisted;
    cur_ = persisted ? persisted : 1;
  }

  uint32_t next() {
    if (cur_ >= kCeiling) { corrupt_ = true; return kCeiling; }   // no further writes, no wrap
    if (cur_ >= hi_) {                               // the reserved block is used up (or first call)
      uint32_t want = cur_ + kBlock;
      Preferences p;
      bool ok = p.begin("ps17", false) && p.putUInt("seq_hi", want) == sizeof(uint32_t);
      p.end();
      failed_ = !ok;
      if (ok) hi_ = want;                            // on failure hi_ stays put and the next call retries
    }
    return cur_++;
  }

  bool lastSaveFailed() const { return failed_; }
  // The stored seq_hi was impossible, or the counter reached the ceiling.
  bool corruptSeen() const { return corrupt_; }

 private:
  uint32_t cur_ = 0;    // the next number to hand out
  uint32_t hi_ = 0;     // what NVS holds: every number below it may have been used
  bool failed_ = false;
  bool corrupt_ = false;
};
