#pragma once
/*
 * The 1.7 flash queue: every reading is written here first, and stays until
 * the space is needed, sent or not. The server says how far it has stored
 * (ack_through); the queue sends what lies above that, oldest first.
 *
 *   queueBegin()                    at boot, after LittleFS.begin(); rebuilds RAM from flash
 *   queueAppend(json, seq)          the reading, written before anything tries to send it
 *   queueBuildBatch(out, cap, n,..) "[json,json]": up to n of the oldest unacked records
 *   queueOnAck(ackThrough)          after a 2xx with ack_through
 *   queueResendFrom(seq)            the server lost readings (a Pi restore): send >= seq again
 *   queueStats()                    counts for the heartbeat; oldestSeq tells the server how far back
 *   queueUnheld(a, b, out, max)     the parts of [a,b] the box no longer holds (lost-range report)
 *   queueDump(emit, ctx)            every held record line, for the serial D dump; read-only
 *   queueFormat()                   the desk flash only: empties the queue and its counters
 *
 * On flash, all under /q:
 *   %08lu.jl   64 KB segments of record lines, "%08x\t<json>\n" (record.h). Seqs
 *              rise through a segment and from one segment to the next.
 *   ack        "<ackThrough>\n", written only by an ack or a resend.
 * In NVS ("ps17"): q_seg, the last segment number used; q_dra / q_dru, the
 * dropped_acked / dropped_unacked counts.
 *
 * Crash safety (littlefs commits a file on close and renames atomically; the
 * host shim tears writes harder than that, and the tests cut the power at
 * every step):
 *   - No position is ever persisted. Where to read from is worked out in RAM
 *     from the ack and the records themselves, so a stale ack can only re-send
 *     (the server drops duplicates on UNIQUE(device_id, seq)), never skip.
 *   - F1: a segment number is used once per format. The number is saved to NVS
 *     before its file is created, and boot takes the higher of NVS and the
 *     highest file left, so neither a lost NVS nor every segment deleted brings
 *     an old number back.
 *   - A torn or corrupt line fails its CRC and is skipped and counted
 *     (skipped); an append never goes after torn bytes (a new segment starts).
 *   - /q/ack is written to ack.tmp and renamed over. A cut leaves the old value
 *     (more is sent again); a damaged or odd file reads as 0 (all resent).
 *   - F2: the queue never skips a valid record by itself. A record the server
 *     refuses is isolated by the sketch sending singly (maxRecords 1); the
 *     server quarantines it and acks past it.
 *   - Free space is kept >= Q_MIN_FREE before each append by deleting whole
 *     segments, oldest first, never the newest. Seqs rise with the segments, so
 *     acked ones go first; an unacked record lost this way is counted in
 *     dropped_unacked, saved before the delete (a cut can only over-count).
 *
 * Every public function takes fsLock() once (the firmware's filesystem mutex,
 * not recursive); the helpers below run with it held. No heap, no String.
 */
#include <cstdint>
#include <cstdio>
#include <cstring>
#if __has_include(<LittleFS.h>)
#include <LittleFS.h>
#endif
#include "record.h"

void fsLock();
void fsUnlock();

static const uint32_t Q_SEG_BYTES = 64UL * 1024;
static const size_t Q_MIN_FREE = 96UL * 1024;
static const size_t Q_BLOCK = 4096;                         // littlefs block: a write can take one more
static const size_t Q_BATCH_MAX_BYTES = 3600;
static const size_t Q_MAX_JSON = Q_BATCH_MAX_BYTES - 3;     // the largest record still fits a batch alone
static const size_t Q_LINE_MAX = Q_MAX_JSON + 10;           // 8 hex, TAB, json, LF
static const int Q_MAX_SEGS = 128;                          // a full partition of 4 KB segments is ~330
static const char *const Q_DIR = "/q";
static const char *const Q_ACK = "/q/ack";
static const char *const Q_ACK_TMP = "/q/ack.tmp";
static const char *const Q_NVS = "ps17";

struct QueueStats {
  uint32_t unacked, held, dropped_acked, dropped_unacked;
  uint32_t oldestSeq, newestSeq;   // of the records held (newest: the highest ever taken)
  uint32_t skipped;                // torn or corrupt lines in the segments held
};

// ------------------------------------------------------------ RAM state
struct QSeg { uint32_t num, firstSeq, lastSeq, bytes, records, bad; };

static QSeg qSegs[Q_MAX_SEGS];       // oldest first
static int qNSeg = 0;
static uint32_t qAck = 0, qNewest = 0, qSegNext = 1, qUnacked = 0, qSkipped = 0;
static uint32_t qDropAcked = 0, qDropUnacked = 0;
static bool qTailTorn = false;       // the last segment ends in a torn line
static int qHintSeg = 0;             // where the first unacked record starts, or the end
static uint32_t qHintPos = 0;
static char qLine[Q_LINE_MAX + 1];
static uint8_t qChunk[256];

struct QLock {
  QLock() { fsLock(); }
  ~QLock() { fsUnlock(); }
  QLock(const QLock &) = delete;
  QLock &operator=(const QLock &) = delete;
};

// ------------------------------------------------------------ helpers (lock held)
static void qSegPath(char *out, size_t cap, uint32_t num) { snprintf(out, cap, "/q/%08lu.jl", (unsigned long)num); }

static const char *qBase(const char *name) {
  const char *s = strrchr(name, '/');
  return s ? s + 1 : name;
}

// "%08lu.jl" exactly.
static bool qSegName(const char *name, uint32_t *num) {
  const char *b = qBase(name);
  if (strlen(b) != 11 || strcmp(b + 8, ".jl") != 0) return false;
  uint32_t v = 0;
  for (int i = 0; i < 8; i++) {
    if (b[i] < '0' || b[i] > '9') return false;
    v = v * 10 + (uint32_t)(b[i] - '0');
  }
  *num = v;
  return true;
}

// The first "seq": in a record: 1 to 10 digits, 1..UINT32_MAX.
static bool qSeqOf(const char *json, size_t jlen, uint32_t *seq) {
  static const char key[] = "\"seq\":";
  const size_t kl = sizeof key - 1;
  for (size_t i = 0; i + kl < jlen; i++) {
    if (memcmp(json + i, key, kl) != 0) continue;
    uint64_t v = 0;
    size_t j = i + kl, d = 0;
    while (j < jlen && json[j] >= '0' && json[j] <= '9' && d <= 10) v = v * 10 + (uint64_t)(json[j++] - '0'), d++;
    if (!d || d > 10 || !v || v > UINT32_MAX) return false;
    *seq = (uint32_t)v;
    return true;
  }
  return false;
}

struct QReader { File *f; uint32_t off; size_t bpos, blen; char last; };

/* The next line of the file into qLine (with its '\n', if it has one). False
   at the end. *start: the line's offset; *fits false when it is longer than
   any record (then *len is 0). */
static bool qNextLine(QReader &r, uint32_t *start, size_t *len, bool *fits) {
  *start = r.off;
  *len = 0;
  *fits = true;
  bool any = false;
  for (;;) {
    if (r.bpos == r.blen) {
      int n = (int)r.f->read(qChunk, sizeof qChunk);
      if (n <= 0) break;
      r.bpos = 0;
      r.blen = (size_t)n;
    }
    char c = (char)qChunk[r.bpos++];
    r.off++;
    r.last = c;
    any = true;
    if (*fits) {
      if (*len < Q_LINE_MAX) qLine[(*len)++] = c;
      else *fits = false;
    }
    if (c == '\n') break;
  }
  if (!*fits) *len = 0;
  qLine[*len] = '\0';
  return any;
}

// Is the line in qLine a whole record? Its seq, and the json inside qLine.
static bool qRecord(size_t len, uint32_t *seq, const char **json, size_t *jlen) {
  const char *j;
  size_t jl;
  if (!len || !recordParse(qLine, len, &j, &jl) || !qSeqOf(j, jl, seq)) return false;
  if (json) *json = j;
  if (jlen) *jlen = jl;
  return true;
}

static uint32_t qPrevBefore(int i) {         // the last seq held before segment i
  for (int k = i - 1; k >= 0; k--)
    if (qSegs[k].records) return qSegs[k].lastSeq;
  return 0;
}

/* Walk segment i from byte `from`, counting its rising, valid records at or
   below ack (*le) and above it (*gt); *firstGt is where the first above starts. */
static void qWalk(int i, uint32_t from, uint32_t ack, uint32_t *le, uint32_t *gt, uint32_t *firstGt) {
  *le = *gt = 0;
  *firstGt = qSegs[i].bytes;
  char path[24];
  qSegPath(path, sizeof path, qSegs[i].num);
  File f = LittleFS.open(path, "r");
  if (!f) return;
  if (from) f.seek(from);
  QReader r = {&f, from, 0, 0, '\n'};
  uint32_t prev = qPrevBefore(i), start, q;
  size_t len;
  bool fits;
  while (qNextLine(r, &start, &len, &fits)) {
    if (!fits || !qRecord(len, &q, nullptr, nullptr) || q <= prev) continue;
    prev = q;
    if (q <= ack) (*le)++;
    else if (!(*gt)++) *firstGt = start;
  }
  f.close();
}

/* Unacked count and the read hint, from the ack. `forward`: the ack only rose,
   so the first unacked record is at or after the old hint. */
static void qRecount(bool forward) {
  int oldSeg = qHintSeg;
  uint32_t oldPos = qHintPos;
  qUnacked = 0;
  qHintSeg = -1;
  for (int i = 0; i < qNSeg; i++) {
    const QSeg &s = qSegs[i];
    if (!s.records || s.lastSeq <= qAck) continue;
    if (qHintSeg >= 0) { qUnacked += s.records; continue; }
    qHintSeg = i;
    if (s.firstSeq > qAck) {
      qHintPos = 0;
      qUnacked += s.records;
    } else {
      uint32_t le, gt;
      qWalk(i, forward && i == oldSeg ? oldPos : 0, qAck, &le, &gt, &qHintPos);
      qUnacked += gt;
    }
  }
  if (qHintSeg < 0) {                        // all acked: the end, where the next append lands
    qHintSeg = qNSeg ? qNSeg - 1 : 0;
    qHintPos = qNSeg ? qSegs[qNSeg - 1].bytes : 0;
  }
}

static void qPutDropped(uint32_t acked, uint32_t unacked) {
  Preferences p;
  if (!p.begin(Q_NVS, false)) return;
  p.putUInt("q_dru", unacked);
  p.putUInt("q_dra", acked);
  p.end();
}

// Delete the oldest segment, counting what it held. False if it could not be deleted.
static bool qDropOldest() {
  const QSeg &s = qSegs[0];
  uint32_t le = 0, gt = 0, pos;
  if (s.records) {
    if (s.lastSeq <= qAck) le = s.records;
    else if (s.firstSeq > qAck) gt = s.records;
    else qWalk(0, 0, qAck, &le, &gt, &pos);
  }
  if (le || gt) qPutDropped(qDropAcked + le, qDropUnacked + gt);   // before: a cut can only over-count
  char path[24];
  qSegPath(path, sizeof path, s.num);
  if (!LittleFS.remove(path) && LittleFS.exists(path)) {
    if (le || gt) qPutDropped(qDropAcked, qDropUnacked);
    return false;
  }
  qDropAcked += le;
  qDropUnacked += gt;
  qSkipped -= s.bad < qSkipped ? s.bad : qSkipped;
  memmove(qSegs, qSegs + 1, sizeof(QSeg) * (size_t)(qNSeg - 1));
  qNSeg--;
  qRecount(false);
  return true;
}

static size_t qFree() {
  size_t t = LittleFS.totalBytes(), u = LittleFS.usedBytes();
  return t > u ? t - u : 0;
}

// Room for a line of `len` bytes with Q_MIN_FREE still free after it.
static void qMakeRoom(size_t len) {
  while (qNSeg > 1 && qFree() < Q_MIN_FREE + len + Q_BLOCK)
    if (!qDropOldest()) break;
}

// A new last segment. Its number is saved first: never used twice (F1).
static bool qNewSeg() {
  if (qNSeg == Q_MAX_SEGS && !qDropOldest()) return false;
  uint32_t n = qSegNext++;
  Preferences p;
  if (p.begin(Q_NVS, false)) {               // if NVS fails, the files still set the floor at boot
    p.putUInt("q_seg", n);
    p.end();
  }
  qSegs[qNSeg++] = QSeg{n, 0, 0, 0, 0, 0};
  qTailTorn = false;
  return true;
}

static bool qWriteAck(uint32_t v) {
  char b[16];
  int n = snprintf(b, sizeof b, "%lu\n", (unsigned long)v);
  File f = LittleFS.open(Q_ACK_TMP, "w");
  if (!f) return false;
  size_t w = f.write((const uint8_t *)b, (size_t)n);
  f.close();
  return w == (size_t)n && LittleFS.rename(Q_ACK_TMP, Q_ACK);
}

// Strictly "<1 to 10 digits>\n"; anything else is torn or foreign and reads as 0.
static uint32_t qReadAck() {
  File f = LittleFS.open(Q_ACK, "r");
  if (!f) return 0;
  char b[16];
  int n = (int)f.read((uint8_t *)b, sizeof b);
  f.close();
  if (n < 2 || n > 11 || b[n - 1] != '\n') return 0;
  uint64_t v = 0;
  for (int i = 0; i < n - 1; i++) {
    if (b[i] < '0' || b[i] > '9') return 0;
    v = v * 10 + (uint64_t)(b[i] - '0');
  }
  return v > UINT32_MAX ? 0 : (uint32_t)v;
}

static void qReset() {
  qNSeg = 0;
  qAck = qNewest = qUnacked = qSkipped = qDropAcked = qDropUnacked = 0;
  qSegNext = 1;
  qTailTorn = false;
  qHintSeg = 0;
  qHintPos = 0;
}

// Keep the segment numbers sorted, and the newest Q_MAX_SEGS of them.
static void qIndexSeg(uint32_t num) {
  int at = qNSeg;
  while (at > 0 && qSegs[at - 1].num > num) at--;
  if (qNSeg == Q_MAX_SEGS) {
    if (at == 0) return;
    memmove(qSegs, qSegs + 1, sizeof(QSeg) * (size_t)(at - 1));
    at--;
  } else {
    memmove(qSegs + at + 1, qSegs + at, sizeof(QSeg) * (size_t)(qNSeg - at));
    qNSeg++;
  }
  qSegs[at] = QSeg{num, 0, 0, 0, 0, 0};
}

// ------------------------------------------------------------ the API
inline void queueBegin() {
  QLock lock;
  qReset();
  if (!LittleFS.exists(Q_DIR)) LittleFS.mkdir(Q_DIR);
  uint32_t maxNum = 0;
  File d = LittleFS.open(Q_DIR);
  if (d && d.isDirectory()) {
    for (File f = d.openNextFile(); f; f = d.openNextFile()) {
      uint32_t num;
      bool seg = qSegName(f.name(), &num);
      f.close();
      if (!seg) continue;                    // ack, ack.tmp, anything else: not ours to judge
      if (num > maxNum) maxNum = num;
      qIndexSeg(num);
    }
  }
  if (d) d.close();

  uint32_t prev = 0;
  for (int i = 0; i < qNSeg; i++) {
    QSeg &s = qSegs[i];
    char path[24];
    qSegPath(path, sizeof path, s.num);
    File f = LittleFS.open(path, "r");
    if (!f) continue;
    s.bytes = (uint32_t)f.size();
    QReader r = {&f, 0, 0, 0, '\n'};
    uint32_t start, q;
    size_t len;
    bool fits;
    while (qNextLine(r, &start, &len, &fits)) {
      if (fits && qRecord(len, &q, nullptr, nullptr) && q > prev) {
        if (!s.records++) s.firstSeq = q;
        s.lastSeq = prev = q;
      } else {
        s.bad++;
      }
    }
    f.close();
    qSkipped += s.bad;
    if (i == qNSeg - 1) qTailTorn = r.last != '\n';
  }
  qNewest = prev;

  uint32_t lastNum = 0;
  Preferences p;
  if (p.begin(Q_NVS, true)) {
    lastNum = p.getUInt("q_seg", 0);
    qDropAcked = p.getUInt("q_dra", 0);
    qDropUnacked = p.getUInt("q_dru", 0);
    p.end();
  }
  qSegNext = (lastNum > maxNum ? lastNum : maxNum) + 1;

  qAck = qReadAck();
  if (qAck > qNewest) qAck = qNewest;
  qRecount(false);
}

/* json must hold "seq":<seq>, above every seq the queue has taken, with no raw
   newline and at most Q_MAX_JSON bytes. False if refused or not written whole
   (a short write leaves a torn line, skipped; the next append starts a segment). */
inline bool queueAppend(const char *json, uint32_t seq) {
  QLock lock;
  if (!json || !seq || seq <= qNewest) return false;
  size_t jl = strnlen(json, Q_MAX_JSON + 1);
  uint32_t named;
  if (!jl || jl > Q_MAX_JSON || memchr(json, '\n', jl) || !qSeqOf(json, jl, &named) || named != seq) return false;
  size_t len = jl + 10;
  qMakeRoom(len);
  if ((!qNSeg || qTailTorn || qSegs[qNSeg - 1].bytes + len > Q_SEG_BYTES) && !qNewSeg()) return false;
  if (recordLine(json, qLine, sizeof qLine) != len) return false;
  QSeg &t = qSegs[qNSeg - 1];
  char path[24];
  qSegPath(path, sizeof path, t.num);
  File f = LittleFS.open(path, "a");
  if (!f) return false;
  size_t w = f.write((const uint8_t *)qLine, len);
  f.close();
  t.bytes += (uint32_t)w;
  if (w != len) {
    if (w) {
      qTailTorn = true;
      t.bad++;
      qSkipped++;
    }
    return false;
  }
  if (!t.records++) t.firstSeq = seq;
  t.lastSeq = qNewest = seq;
  qUnacked++;
  return true;
}

/* "[json,json,...]" of up to maxRecords of the oldest unacked records, in at
   most cap bytes with the NUL. Returns the count; 0 with "[]" when there is
   nothing to send (or cap cannot take the next record). firstSeq/lastSeq: the
   first and last seq in it, 0 if none. */
inline int queueBuildBatch(char *out, size_t cap, uint8_t maxRecords, uint32_t *firstSeq, uint32_t *lastSeq) {
  QLock lock;
  if (firstSeq) *firstSeq = 0;
  if (lastSeq) *lastSeq = 0;
  if (!out || !cap) return 0;
  out[0] = '\0';
  if (cap < 3) return 0;
  size_t n = 0;
  out[n++] = '[';
  int count = 0;
  uint32_t prev = qAck;
  bool full = false;
  for (int i = qHintSeg; qUnacked && i < qNSeg && count < maxRecords && !full; i++) {
    const QSeg &s = qSegs[i];
    if (!s.records || s.lastSeq <= prev) continue;
    char path[24];
    qSegPath(path, sizeof path, s.num);
    File f = LittleFS.open(path, "r");
    if (!f) continue;
    uint32_t from = i == qHintSeg ? qHintPos : 0;
    if (from) f.seek(from);
    QReader r = {&f, from, 0, 0, '\n'};
    uint32_t start, q;
    size_t len, jl;
    bool fits;
    const char *j;
    while (count < maxRecords && qNextLine(r, &start, &len, &fits)) {
      if (!fits || !qRecord(len, &q, &j, &jl) || q <= prev) continue;
      if (n + (count ? 1 : 0) + jl + 2 > cap) { full = true; break; }   // + ']' and the NUL
      if (count) out[n++] = ',';
      memcpy(out + n, j, jl);
      n += jl;
      prev = q;
      if (!count && firstSeq) *firstSeq = q;
      if (lastSeq) *lastSeq = q;
      count++;
    }
    f.close();
  }
  out[n++] = ']';
  out[n] = '\0';
  return count;
}

/* The server has stored everything up to ackThrough. Clamped to the newest
   record; written only when it changes. A lower value re-opens records (the
   safe direction). */
inline void queueOnAck(uint32_t ackThrough) {
  QLock lock;
  if (ackThrough > qNewest) ackThrough = qNewest;
  if (ackThrough == qAck) return;
  bool forward = ackThrough > qAck;
  qAck = ackThrough;
  qWriteAck(qAck);                           // if it fails, a reboot re-sends from the old ack
  qRecount(forward);
}

/* Records >= seq are unacked again, as far as they are still held (records
   older than queueStats().oldestSeq are gone). 0 re-opens everything. */
inline void queueResendFrom(uint32_t seq) {
  QLock lock;
  uint32_t to = seq ? seq - 1 : 0;
  if (to >= qAck) return;
  qAck = to;
  qWriteAck(qAck);
  qRecount(false);
}

inline QueueStats queueStats() {
  QLock lock;
  QueueStats st = {};
  st.unacked = qUnacked;
  for (int i = 0; i < qNSeg; i++) {
    st.held += qSegs[i].records;
    if (!st.oldestSeq && qSegs[i].records) st.oldestSeq = qSegs[i].firstSeq;
  }
  st.dropped_acked = qDropAcked;
  st.dropped_unacked = qDropUnacked;
  st.newestSeq = qNewest;
  st.skipped = qSkipped;
  return st;
}

/* The sub-ranges of [a,b] (inclusive) with no valid record on flash, acked or
   not, lowest first, as out[i][0]..out[i][1]. A torn or corrupt line is not a
   record, so its seq counts as not held. Returns how many were written; with
   more than maxOut, the lowest maxOut. For the link's lost-range report.
   Segments are skipped by their index (firstSeq/lastSeq); one that overlaps
   [a,b] is read, since a hole can sit anywhere inside it. Read-only. */
inline int queueUnheld(uint32_t a, uint32_t b, uint32_t out[][2], int maxOut) {
  QLock lock;
  if (!out || maxOut <= 0 || a > b) return 0;
  int n = 0;
  uint64_t next = a;                                   // lowest seq not yet known held; b + 1 when done
  for (int i = 0; i < qNSeg && n < maxOut && next <= b; i++) {
    const QSeg &s = qSegs[i];
    if (!s.records || s.lastSeq < next) continue;
    if (s.firstSeq > b) break;                         // seqs rise from segment to segment
    char path[24];
    qSegPath(path, sizeof path, s.num);
    File f = LittleFS.open(path, "r");
    if (!f) continue;
    QReader r = {&f, 0, 0, 0, '\n'};
    uint32_t prev = qPrevBefore(i), start, q;
    size_t len;
    bool fits;
    while (n < maxOut && qNextLine(r, &start, &len, &fits)) {
      if (!fits || !qRecord(len, &q, nullptr, nullptr) || q <= prev) continue;
      prev = q;
      if (q < next) continue;
      if (q > b) break;
      if (q > next) {
        out[n][0] = (uint32_t)next;
        out[n][1] = q - 1;
        n++;
      }
      next = (uint64_t)q + 1;
    }
    f.close();
  }
  if (n < maxOut && next <= b) {
    out[n][0] = (uint32_t)next;
    out[n][1] = b;
    n++;
  }
  return n;
}

/* The serial D dump: every record still on flash, oldest first, acked ones
   too, passed to emit exactly as stored ("%08x\t<json>", without the LF; the
   text is only valid during the call). Torn and corrupt lines are passed over
   by the same rule as the boot read; they are already in queueStats().skipped
   (counted when the boot read or a failed append met them), so they are not
   counted again. Returns the number emitted, for the caller's
   "[dump] end, N readings". Deletes nothing, writes nothing, changes no state.
   emit runs with fsLock held: it must not call the queue or the filesystem. */
inline size_t queueDump(void (*emit)(const char *line, size_t len, void *ctx), void *ctx) {
  QLock lock;
  size_t count = 0;
  uint32_t prev = 0;
  for (int i = 0; i < qNSeg; i++) {
    char path[24];
    qSegPath(path, sizeof path, qSegs[i].num);
    File f = LittleFS.open(path, "r");
    if (!f) continue;
    QReader r = {&f, 0, 0, 0, '\n'};
    uint32_t start, q;
    size_t len;
    bool fits;
    while (qNextLine(r, &start, &len, &fits)) {
      if (!fits || !qRecord(len, &q, nullptr, nullptr) || q <= prev) continue;
      prev = q;
      size_t n = qLine[len - 1] == '\n' ? len - 1 : len;
      if (emit) emit(qLine, n, ctx);
      count++;
    }
    f.close();
  }
  return count;
}

/* Everything in /q and the queue's NVS keys. For the desk flash, before the
   box goes out: segment numbers start again at 1 only here. */
inline void queueFormat() {
  QLock lock;
  static char names[16][32];
  for (int pass = 0; pass < 10000; pass++) {           // a pass removes up to 16 files
    int n = 0;
    File d = LittleFS.open(Q_DIR);
    if (!d || !d.isDirectory()) break;
    for (File f = d.openNextFile(); f; f = d.openNextFile()) {
      const char *b = qBase(f.name());
      if (n < 16 && strlen(b) < sizeof names[0] - 4) snprintf(names[n++], sizeof names[0], "%s/%s", Q_DIR, b);
      f.close();
      if (n == 16) break;
    }
    d.close();
    int removed = 0;
    for (int k = 0; k < n; k++) removed += LittleFS.remove(names[k]) ? 1 : 0;
    if (!removed) break;
  }
  Preferences p;
  if (p.begin(Q_NVS, false)) {
    p.remove("q_seg");
    p.remove("q_dra");
    p.remove("q_dru");
    p.end();
  }
  qReset();
}
