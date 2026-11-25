#pragma once
/*
 * Time quality for one boot (Task 13, gap G1). Pure logic: no Arduino, no RTOS.
 *
 * The box has no RTC. Wall time is an epoch taken from one of three sources and
 * carried forward on the 64-bit uptime (esp_timer), so it survives the 49.7-day
 * millis() wrap:
 *   TS_CNTP  the modem's NTP sync          (best)
 *   TS_NITZ  the network's time-zone push
 *   TS_DATE  the Date header of a Pi reply (worst, but always available)
 *
 * timeOffer() takes a new time when the clock has none, when the source is at
 * least as good as the current one, or when the current time is 24 h old.
 * Anything at or below 1,700,000,000 is refused (a modem with no time says 1980
 * or 2000).
 *
 *   tq       "none" (no time) | "synced" (< 24 h) | "holdover" (>= 24 h)
 *            | "stepped" (the clock went back; sampled_at is held at the last
 *              stamp so it never goes backwards within a boot)
 *   ts_src   "none" | "cntp" | "nitz" | "date"
 *
 * The X-Sig ts of a batch is the clock only while synced; otherwise 0, so the
 * Pi does not apply its +-900 s window to a guess. A 401 clock_skew calls
 * timeDrop(): tq goes to none and the next batch is signed with ts=0; the
 * reply's Date then sets the clock again.
 *
 * tqNetKnown(): OTA GETs are signed with a real ts and the Pi enforces +-900 s,
 * so otaStep() runs only after a CNTP sync or a Pi Date (accepted, or within
 * 900 s of the clock) this boot. NITZ alone does not count.
 */
#include <cstdint>

static const uint8_t TS_NONE = 0, TS_CNTP = 1, TS_NITZ = 2, TS_DATE = 3;
static const int64_t TQ_EPOCH_MIN = 1700000000;   // must be above this
static const int64_t TQ_HOLDOVER_S = 86400;
static const int64_t TQ_AGREE_S = 900;            // the Pi's signature window
static const int32_t TQ_NO_AGE = INT32_MIN;       // sync_age_s when there is no time: null

struct TimeQ {
  int64_t lastSetEpoch = 0;   // the epoch when the clock was last set
  uint64_t setUpMs = 0;       // the uptime then
  uint8_t src = TS_NONE;
  bool stepped = false;       // the clock is behind the last sampled_at
  int64_t lastSampled = 0;    // the latest sampled_at handed out this boot
  bool netSeen = false;       // CNTP or a Pi Date has confirmed the clock this boot
};

inline int tqRank(uint8_t src) { return src == TS_CNTP ? 3 : src == TS_NITZ ? 2 : src == TS_DATE ? 1 : 0; }

// The epoch now, or 0 when there is no time.
inline int64_t tqNow(const TimeQ &q, uint64_t upMs) {
  if (q.src == TS_NONE) return 0;
  return q.lastSetEpoch + (int64_t)((upMs - q.setUpMs) / 1000);
}

// Offer a time. nowEpoch is tqNow() at upMs. True when the clock was set.
inline bool timeOffer(TimeQ &q, int64_t epoch, uint8_t src, int64_t nowEpoch, uint64_t upMs) {
  if (epoch <= TQ_EPOCH_MIN || tqRank(src) == 0) return false;
  bool take = q.src == TS_NONE || tqRank(src) >= tqRank(q.src) ||
              upMs - q.setUpMs >= (uint64_t)TQ_HOLDOVER_S * 1000;
  if (src != TS_NITZ) {
    int64_t d = epoch - nowEpoch;
    if (take || (q.src != TS_NONE && d <= TQ_AGREE_S && d >= -TQ_AGREE_S)) q.netSeen = true;
  }
  if (!take) return false;
  q.lastSetEpoch = epoch;
  q.setUpMs = upMs;
  q.src = src;
  return true;
}

inline void timeDrop(TimeQ &q) { q.src = TS_NONE; q.netSeen = false; }

// A Pi reply's effect on the clock, in this order: its Date (epoch, 0 if none) is offered, then a
// 401 clock_skew drops the clock, so the 401's own Date never leaves it set and the retry goes
// with ts=0. The next 2xx Date sets it again.
inline void tqOnReply(TimeQ &q, int64_t dateEpoch, bool clockSkew, uint64_t upMs) {
  if (dateEpoch > 0) timeOffer(q, dateEpoch, TS_DATE, tqNow(q, upMs), upMs);
  if (clockSkew) timeDrop(q);
}

inline bool tqNetKnown(const TimeQ &q) { return q.netSeen; }

inline bool tqSynced(const TimeQ &q, int64_t nowEpoch) {
  return q.src != TS_NONE && nowEpoch - q.lastSetEpoch < TQ_HOLDOVER_S;
}

inline const char *tqName(const TimeQ &q, int64_t nowEpoch) {
  if (q.src == TS_NONE) return "none";
  if (q.stepped) return "stepped";
  return tqSynced(q, nowEpoch) ? "synced" : "holdover";
}

inline const char *tsSrcName(const TimeQ &q) {
  switch (q.src) {
    case TS_CNTP: return "cntp";
    case TS_NITZ: return "nitz";
    case TS_DATE: return "date";
    default: return "none";
  }
}

inline int32_t tqSyncAgeS(const TimeQ &q, int64_t nowEpoch) {
  if (q.src == TS_NONE) return TQ_NO_AGE;
  int64_t a = nowEpoch - q.lastSetEpoch;
  return a < 0 ? 0 : a > INT32_MAX ? INT32_MAX : (int32_t)a;
}

// The ts to sign a batch with: the clock while synced, else 0.
inline uint32_t tqSendTs(const TimeQ &q, int64_t nowEpoch) {
  return tqSynced(q, nowEpoch) ? (uint32_t)nowEpoch : 0;
}

// sampled_at for a reading taken at `candidate` (tqNow()); 0 (null) with no time.
// Never earlier than an earlier reading this boot: a step back is held and flagged.
inline int64_t monotonicSampledAt(TimeQ &q, int64_t candidate) {
  if (candidate <= 0) return 0;
  if (candidate < q.lastSampled) { q.stepped = true; return q.lastSampled; }
  q.stepped = false;
  q.lastSampled = candidate;
  return candidate;
}
