/*
 * lost.h - the in-band lost-range declaration (wire rules agreed with Rootstock, 20 Nov).
 *
 * When the box can no longer send readings the Pi still wants (the Pi lists them in
 * "missing", or asks "resend_from" below what the queue still holds), the box says so
 * in the batch it POSTs next, so the Pi stops asking:
 *   plain array                         nothing to declare
 *   {"device_id":"<id>","readings":[...],"lost":[[a,b],...]}   at most 8 ranges, 1 <= a <= b
 * "readings" may be []: a batch that only declares.
 *
 * What is declared is only what the queue does not hold (queueUnheld), from
 *   (i)  the "missing" ranges of the last reply, and
 *   (ii) [resend_from, firstSeqOfBatch - 1] (a batch with no readings: up to highestIssued).
 * The box never declares b >= the lowest seq in the batch unless that range came from
 * "missing". Every query is narrowed to [1, highestIssued]: a seq the box never issued
 * cannot be lost, and the Pi answers 400 lost_above_high_water for one.
 *
 * A 400 means the next batch goes without "lost", the error is counted, and the same
 * declaration is never sent again (LostState.rejectedHash).
 *
 * Needs queue.h (queueUnheld). Host test: test/lost_host_test.cpp.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "queue.h"
#include "reply.h"

static const int LOST_MAX_RANGES = 8;
static const size_t BATCH_ID_MAX = 32;
/* The largest batch body: the largest array the queue builds (Q_BATCH_MAX_BYTES), a
   32-character id, 8 ranges of uint32 extremes ("[4294967295,4294967295]," x 8), the
   framing, and the NUL. */
static const size_t BATCH_BODY_CAP = Q_BATCH_MAX_BYTES + 14 + BATCH_ID_MAX + 13 + 9 + 8 * 24 + 2 + 1;

struct LostState {
  uint32_t rejectedHash;       // hash of the declaration the Pi refused; 0 = none
  uint32_t errors;             // declarations the Pi answered with a 400
  bool skipNext;               // the next batch is a plain array
  uint32_t suppressed;         // times a refused declaration was held back
};

inline uint32_t lostHash(const uint32_t r[][2], int n) {
  uint32_t h = 2166136261u;                             // FNV-1a over the count and the pairs, little-endian
  auto mix = [&](uint32_t v) { for (int i = 0; i < 4; i++) { h ^= (v >> (8 * i)) & 0xff; h *= 16777619u; } };
  mix((uint32_t)n);
  for (int i = 0; i < n; i++) { mix(r[i][0]); mix(r[i][1]); }
  return h ? h : 1;
}

/* The ranges to declare in the next batch (ascending, disjoint, at most 8), or 0.
   firstSeq: the lowest seq in the batch (ignored when batchEmpty).
   highestIssued: the highest seq this box has ever given a record. */
inline int lostCompose(const Reply &last, uint32_t firstSeq, bool batchEmpty, uint32_t highestIssued,
                       uint32_t out[LOST_MAX_RANGES][2], LostState &st) {
  if (st.skipNext || highestIssued == 0) return 0;
  uint32_t cand[(REPLY_MAX_RANGES + 1) * LOST_MAX_RANGES][2];
  int nc = 0;
  auto query = [&](uint64_t lo, uint64_t hi) {
    if (lo < 1) lo = 1;
    if (hi > highestIssued) hi = highestIssued;
    if (lo > hi) return;
    nc += queueUnheld((uint32_t)lo, (uint32_t)hi, cand + nc, LOST_MAX_RANGES);
  };
  for (int i = 0; i < last.nMissing && i < (int)REPLY_MAX_RANGES; i++) query(last.missing[i][0], last.missing[i][1]);
  if (last.resendFrom >= 1) {
    if (batchEmpty) query((uint64_t)last.resendFrom, highestIssued);
    else if (firstSeq > 1) query((uint64_t)last.resendFrom, (uint64_t)firstSeq - 1);   // never reaches the batch
  }
  for (int i = 1; i < nc; i++) {                        // insertion sort by start
    uint32_t a = cand[i][0], b = cand[i][1];
    int j = i - 1;
    while (j >= 0 && cand[j][0] > a) { cand[j + 1][0] = cand[j][0]; cand[j + 1][1] = cand[j][1]; j--; }
    cand[j + 1][0] = a; cand[j + 1][1] = b;
  }
  int n = 0;
  for (int i = 0; i < nc; i++) {                        // merge overlapping and adjacent, keep the lowest 8
    if (n && (uint64_t)cand[i][0] <= (uint64_t)out[n - 1][1] + 1) {
      if (cand[i][1] > out[n - 1][1]) out[n - 1][1] = cand[i][1];
    } else {
      if (n == LOST_MAX_RANGES) break;
      out[n][0] = cand[i][0];
      out[n][1] = cand[i][1];
      n++;
    }
  }
  if (n && st.rejectedHash && lostHash(out, n) == st.rejectedHash) { st.suppressed++; return 0; }
  return n;
}

/* What happened to the batch that carried `sent` (n ranges, 0 if none). */
inline void lostOnReply(LostState &st, ReplyClass c, const uint32_t sent[][2], int n) {
  if (c == ReplyClass::LostRejected) {
    st.errors++;
    if (n > 0 && sent) { st.rejectedHash = lostHash(sent, n); st.skipNext = true; }
  } else if (c == ReplyClass::Ok) {
    st.skipNext = false;                                // the plain batch (or the declaration) was stored
  }
}

/* The POST body. n == 0: the readings array as it is. n > 0: the object with the
   declaration. Returns its length, or 0 if the input is invalid or it does not fit cap
   (never a truncated body). */
inline size_t buildBatchBody(const char *deviceId, const char *readings, size_t rlen,
                             const uint32_t lost[][2], int n, char *out, size_t cap) {
  if (!out || cap == 0 || !readings || n < 0 || n > LOST_MAX_RANGES) return 0;
  if (rlen < 2 || readings[0] != '[' || readings[rlen - 1] != ']') return 0;
  size_t pos = 0;
  bool ok = true;
  auto put = [&](const char *s, size_t l) {
    if (!ok || pos + l + 1 > cap) { ok = false; return; }
    memcpy(out + pos, s, l);
    pos += l;
  };
  if (n == 0) {
    put(readings, rlen);
  } else {
    if (!lost || !deviceId) return 0;
    size_t il = strlen(deviceId);
    if (il < 1 || il > BATCH_ID_MAX) return 0;
    for (size_t i = 0; i < il; i++)
      if ((unsigned char)deviceId[i] < 0x20 || (unsigned char)deviceId[i] > 0x7e || deviceId[i] == '"' || deviceId[i] == '\\') return 0;
    for (int i = 0; i < n; i++)
      if (lost[i][0] < 1 || lost[i][0] > lost[i][1]) return 0;
    put("{\"device_id\":\"", 14);
    put(deviceId, il);
    put("\",\"readings\":", 13);
    put(readings, rlen);
    put(",\"lost\":[", 9);
    for (int i = 0; i < n; i++) {
      char t[32];
      int l = snprintf(t, sizeof t, "%s[%lu,%lu]", i ? "," : "", (unsigned long)lost[i][0], (unsigned long)lost[i][1]);
      put(t, (size_t)l);
    }
    put("]}", 2);
  }
  if (!ok) return 0;
  out[pos] = 0;
  return pos;
}
