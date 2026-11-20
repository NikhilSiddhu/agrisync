/*
 * Host test for the 1.7 flash queue (src/queue.h), on the in-memory LittleFS
 * and NVS in test/arduino_shim.h. No board, no serial port.
 *
 *   firmware/synthetic_wifi/test/run_all.sh queue
 *
 * Exits 1 if any check fails. QTEST_CANARY=1 adds one check that must fail,
 * to prove a broken assertion is not swallowed.
 *
 * The brief's cases, then the 1.6 queue and batch scenarios that still mean
 * something with an acked ring (sending, HTTP codes, the 90 s budget and the
 * link now live in the sketch, Task 13; ,"queued":1 and /legacy.jsonl are
 * gone with the 1.6 format):
 *   append_then_batch_order        oldest first, 12/5/1 per batch, unanswered
 *                                  batches repeat (link down, refused, no reply)
 *   ack_moves_window               ack persists, clamps, writes only on change
 *   acked_kept_until_space_needed  nothing deleted while there is room
 *   resend_from_reopens_acked      re-open from seq; below the oldest = oldest
 *   full_drops_acked_before_unacked  Review Focus 4: >14 days without a link
 *   torn_tail_skipped_and_counted  torn tails, flipped bits, blank, glued lines
 *   batch_respects_cap_3600        never over cap, exact fit, largest record
 *   power_cut_fuzz_no_loss         400 runs of cuts anywhere, flash pressure
 *   stale_ack_after_segment_reuse  F1: segment numbers never come back
 *   one_bad_record_never_wedges    F2: single sends isolate it, an ack frees it
 *   short_write_append_fails_cleanly, append_rejects_bad_input,
 *   ack_file_tolerant, rollover_600_readings, foreign_files_ignored, format,
 *   fs_lock_discipline (every LittleFS call made under fsLock, never nested)
 * Fix-loop:
 *   dump_emits_all_held_including_acked, dump_changes_nothing,
 *   dump_skips_torn_line           the serial D dump, as a queue function
 *   batch_starts_at_oldest_unacked the server voids any gap below a batch's
 *                                  lowest seq, so that seq must be the lowest
 *                                  unacked one held
 *   unheld_after_drop, unheld_reboot_gap, unheld_partial, unheld_interleaved,
 *   unheld_skips_corrupt, unheld_cap, unheld_none
 *                                  the box's lost-range report: what it no longer holds
 */
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "arduino_shim.h"
#include "record.h"
#include "queue.h"

// ------------------------------------------------------------ checks
static int g_pass = 0, g_fail = 0;
static const char *g_case = "";

static void failed(const char *file, int line, const std::string &what) {
  g_fail++;
  printf("  FAIL [%s] %s:%d: %s\n", g_case, file, line, what.c_str());
}
#define CHECK(c) do { if (c) g_pass++; else failed(__FILE__, __LINE__, #c); } while (0)
#define CHECK_EQ(a, b) do {                                                       \
    long long _a = (long long)(a), _b = (long long)(b);                           \
    if (_a == _b) g_pass++;                                                       \
    else failed(__FILE__, __LINE__, std::string(#a " == " #b "  (") +            \
                std::to_string(_a) + " vs " + std::to_string(_b) + ")");          \
  } while (0)
#define CHECK_STR(a, b) do {                                                      \
    std::string _a = (a), _b = (b);                                               \
    if (_a == _b) g_pass++;                                                       \
    else failed(__FILE__, __LINE__, std::string(#a " == " #b "\n      got:  ") +  \
                _a.substr(0, 300) + "\n      want: " + _b.substr(0, 300));        \
  } while (0)

static void beginCase(const char *name) { g_case = name; }

// ------------------------------------------------------------ helpers
static std::map<uint32_t, std::string> g_body;   // what each seq's record says

static std::string body(uint32_t seq, size_t pad = 40) {
  std::string b = "{\"seq\":" + std::to_string(seq) + ",\"t\":\"";
  for (size_t i = 0; i < pad; i++) b += (char)('a' + (seq + i) % 26);
  return b + "\"}";
}
static bool add(uint32_t seq, size_t pad = 40) {
  std::string b = body(seq, pad);
  g_body[seq] = b;
  return queueAppend(b.c_str(), seq);
}
static std::string line(const std::string &json) {
  std::vector<char> b(json.size() + 16);
  size_t n = recordLine(json.c_str(), b.data(), b.size());
  return std::string(b.data(), n);
}
static std::string lineOf(uint32_t seq, size_t pad = 40) { g_body[seq] = body(seq, pad); return line(g_body[seq]); }

static void wipe(size_t total = 0x160000) {
  g_fs = FsState();
  g_fs.total = total;
  g_nvs.clear();
  g_nvsFailWrites = false;
  g_nvsWrites = 0;
  g_fsCheckLock = true;
  g_fsLockDepth = 0;
  g_body.clear();
}
static void fresh(size_t total = 0x160000) { wipe(total); queueBegin(); }
static void reboot() { shimReboot(); queueBegin(); }

static std::vector<uint32_t> range(uint32_t a, uint32_t b) {
  std::vector<uint32_t> v;
  for (uint32_t s = a; s <= b; s++) v.push_back(s);
  return v;
}
static std::vector<std::string> segNames() {
  std::vector<std::string> v;
  for (auto &kv : g_fs.files)
    if (kv.first.compare(0, 3, "/q/") == 0 && kv.first.size() == 14 && kv.first.compare(11, 3, ".jl") == 0 &&
        kv.first.find_first_not_of("0123456789", 3) == 11)
      v.push_back(kv.first);
  return v;
}
static std::string fileOr(const char *p) { return g_fs.files.count(p) ? g_fs.files[p] : "<none>"; }
static std::vector<std::string> fileLines(const std::string &p) {
  std::vector<std::string> v;
  const std::string &d = g_fs.files[p];
  size_t i = 0;
  while (i < d.size()) {
    size_t e = d.find('\n', i);
    if (e == std::string::npos) { v.push_back(d.substr(i)); break; }
    v.push_back(d.substr(i, e - i + 1));
    i = e + 1;
  }
  return v;
}
static size_t freeBytes() {
  fsLock();
  size_t t = LittleFS.totalBytes(), u = LittleFS.usedBytes();
  fsUnlock();
  return t > u ? t - u : 0;
}

struct Batch {
  int n = 0;
  uint32_t first = 0, last = 0;
  std::string raw;
  std::vector<uint32_t> seqs;
  bool ok = true;              // a well-formed array of exactly the records stored
};
// The buffer is an exact-size heap block, so AddressSanitizer catches any overrun.
static Batch batch(uint8_t maxRec = 12, size_t cap = Q_BATCH_MAX_BYTES) {
  Batch b;
  std::vector<char> out(cap ? cap : 1, 'Z');
  b.first = b.last = 0xDEAD;
  b.n = queueBuildBatch(out.data(), cap, maxRec, &b.first, &b.last);
  if (!cap) { b.ok = b.n == 0 && out[0] == 'Z'; return b; }
  b.raw = std::string(out.data(), strnlen(out.data(), cap));
  if (b.raw.size() >= cap || b.raw.size() < 2 || b.raw.front() != '[' || b.raw.back() != ']') { b.ok = false; return b; }
  size_t i = 1;
  while (i + 1 < b.raw.size()) {
    if (!b.seqs.empty()) {
      if (b.raw[i] != ',') { b.ok = false; break; }
      i++;
    }
    size_t e = b.raw.find('}', i);
    if (e == std::string::npos) { b.ok = false; break; }
    std::string obj = b.raw.substr(i, e - i + 1);
    uint32_t s = (uint32_t)strtoul(obj.c_str() + (obj.size() > 7 ? 7 : 0), nullptr, 10);
    if (obj.compare(0, 7, "{\"seq\":") != 0 || !g_body.count(s) || g_body[s] != obj) { b.ok = false; break; }
    b.seqs.push_back(s);
    i = e + 1;
  }
  if (b.ok && (int)b.seqs.size() != b.n) b.ok = false;
  if (b.ok && b.n && (b.first != b.seqs.front() || b.last != b.seqs.back())) b.ok = false;
  if (b.ok && !b.n && (b.first || b.last || b.raw != "[]")) b.ok = false;
  return b;
}
// Send everything, acking each batch as the server would; returns what arrived.
static std::vector<uint32_t> drainAll(uint8_t maxRec = 12) {
  std::vector<uint32_t> got;
  bool ok = true;
  for (int guard = 0; guard < 100000; guard++) {
    Batch b = batch(maxRec);
    if (!b.ok) { ok = false; break; }
    if (!b.n) break;
    got.insert(got.end(), b.seqs.begin(), b.seqs.end());
    queueOnAck(b.last);
  }
  CHECK(ok);
  return got;
}

// ------------------------------------------------------------ the brief's cases
static void t_append_then_batch_order() {
  beginCase("append_then_batch_order");
  fresh();
  bool all = true;
  for (uint32_t s = 1; s <= 30; s++) all &= add(s);
  CHECK(all);
  QueueStats st = queueStats();
  CHECK_EQ(st.unacked, 30);
  CHECK_EQ(st.held, 30);
  CHECK_EQ(st.oldestSeq, 1);
  CHECK_EQ(st.newestSeq, 30);
  CHECK_EQ(st.skipped, 0);
  CHECK_EQ(st.dropped_acked, 0);
  CHECK_EQ(st.dropped_unacked, 0);

  // on flash: one record line each, oldest first, in one segment
  std::vector<std::string> segs = segNames();
  CHECK_EQ(segs.size(), 1);
  CHECK_STR(segs.empty() ? "" : segs[0], "/q/00000001.jl");
  std::vector<std::string> lines = segs.empty() ? std::vector<std::string>() : fileLines(segs[0]);
  CHECK_EQ(lines.size(), 30);
  bool same = lines.size() == 30;
  for (uint32_t s = 1; same && s <= 30; s++) same = lines[s - 1] == line(g_body[s]);
  CHECK(same);

  Batch b = batch(12);
  CHECK(b.ok);
  CHECK_EQ(b.n, 12);
  CHECK(b.seqs == range(1, 12));
  CHECK_EQ(b.first, 1);
  CHECK_EQ(b.last, 12);
  // no ack (link down, a refused batch, a lost reply): the same records again
  for (int i = 0; i < 3; i++) CHECK_STR(batch(12).raw, b.raw);
  CHECK(batch(5).seqs == range(1, 5));
  CHECK(batch(1).seqs == range(1, 1));
  Batch z = batch(0);
  CHECK(z.ok);
  CHECK_EQ(z.n, 0);
  CHECK_STR(z.raw, "[]");

  queueOnAck(12);
  CHECK(batch(12).seqs == range(13, 24));
  queueOnAck(24);
  Batch c = batch(12);
  CHECK(c.seqs == range(25, 30));
  CHECK_EQ(c.n, 6);
  queueOnAck(30);
  Batch e = batch(12);
  CHECK(e.ok);
  CHECK_EQ(e.n, 0);
  CHECK_STR(e.raw, "[]");
  CHECK_EQ(e.first, 0);
  CHECK_EQ(e.last, 0);
  CHECK(add(31));
  CHECK(batch(12).seqs == range(31, 31));

  // a buffer too small for even "[]", or none at all: nothing, no overrun
  CHECK(batch(12, 2).n == 0);
  CHECK(batch(12, 0).ok);
  CHECK_EQ(queueBuildBatch(nullptr, 0, 12, nullptr, nullptr), 0);
}

static void t_ack_moves_window() {
  beginCase("ack_moves_window");
  fresh();
  for (uint32_t s = 1; s <= 20; s++) add(s);
  CHECK_STR(fileOr("/q/ack"), "<none>");              // only an ack writes it
  queueOnAck(7);
  QueueStats st = queueStats();
  CHECK_EQ(st.unacked, 13);
  CHECK_EQ(st.held, 20);                              // acked records stay
  CHECK_EQ(st.oldestSeq, 1);
  CHECK_STR(fileOr("/q/ack"), "7\n");
  CHECK_STR(fileOr("/q/ack.tmp"), "<none>");
  CHECK(batch(12).seqs == range(8, 19));

  reboot();
  st = queueStats();
  CHECK_EQ(st.unacked, 13);
  CHECK_EQ(st.held, 20);
  CHECK(batch(12).seqs == range(8, 19));

  // the same ack again changes nothing on flash: a power cut armed on the next change never fires
  g_fs.cutAfterOps = 0;
  queueOnAck(7);
  CHECK_EQ(g_fs.cutAfterOps, 0);
  // and neither do appends or batches touch the ack
  g_fs.cutAfterOps = -1;
  add(21);
  batch(12);
  CHECK_STR(fileOr("/q/ack"), "7\n");

  // beyond what the box holds: clamped to the newest record
  queueOnAck(1000);
  CHECK_EQ(queueStats().unacked, 0);
  CHECK_STR(fileOr("/q/ack"), "21\n");
  CHECK(add(22));
  CHECK_EQ(queueStats().unacked, 1);
  CHECK(batch(12).seqs == range(22, 22));

  // a lower ack_through re-opens, the safe direction
  queueOnAck(10);
  CHECK_EQ(queueStats().unacked, 12);
  CHECK(batch(12).seqs == range(11, 22));
  queueOnAck(0);
  CHECK_EQ(queueStats().unacked, 22);
  CHECK_STR(fileOr("/q/ack"), "0\n");
  CHECK_EQ(batch(12).first, 1);
}

static void t_acked_kept_until_space_needed() {
  beginCase("acked_kept_until_space_needed");
  fresh();
  bool all = true;
  for (uint32_t s = 1; s <= 300; s++) all &= add(s, 1000);
  CHECK(all);
  queueOnAck(300);
  QueueStats st = queueStats();
  CHECK_EQ(st.held, 300);
  CHECK_EQ(st.unacked, 0);
  CHECK_EQ(st.dropped_acked, 0);
  CHECK(segNames().size() >= 4);
  reboot();
  CHECK_EQ(queueStats().held, 300);

  // a small partition: every record stays until the space is needed
  fresh(512 * 1024);
  uint32_t s = 0;
  bool heldAll = true;
  while (s < 5000) {
    add(++s, 1000);
    queueOnAck(s);
    if (queueStats().dropped_acked) break;
    heldAll &= queueStats().held == s;
  }
  CHECK(heldAll);
  CHECK(s < 5000);
  st = queueStats();
  CHECK(st.dropped_acked > 0);
  CHECK_EQ(st.dropped_unacked, 0);
  CHECK_EQ(st.oldestSeq, st.dropped_acked + 1);      // the oldest whole segment went
  CHECK_EQ(st.held + st.dropped_acked, s);
  CHECK(freeBytes() >= Q_MIN_FREE);
  CHECK(segNames().size() >= 2);
}

static void t_resend_from_reopens_acked() {
  beginCase("resend_from_reopens_acked");
  fresh();
  for (uint32_t s = 1; s <= 50; s++) add(s);
  queueOnAck(50);
  CHECK_EQ(queueStats().unacked, 0);
  queueResendFrom(20);
  CHECK_EQ(queueStats().unacked, 31);
  CHECK_STR(fileOr("/q/ack"), "19\n");
  CHECK(batch(12).seqs == range(20, 31));
  reboot();
  CHECK_EQ(queueStats().unacked, 31);
  CHECK_EQ(batch(12).first, 20);

  // from above the ack: nothing to re-open, nothing written
  g_fs.cutAfterOps = 0;
  queueResendFrom(30);
  CHECK_EQ(g_fs.cutAfterOps, 0);
  g_fs.cutAfterOps = -1;
  CHECK_EQ(queueStats().unacked, 31);
  queueResendFrom(0);                                 // 0 means everything
  CHECK_EQ(queueStats().unacked, 50);
  CHECK_EQ(batch(12).first, 1);
  CHECK(drainAll() == range(1, 50));

  // records no longer held: the resend starts at the oldest, and stats say where that is
  fresh(512 * 1024);
  uint32_t s = 0;
  while (s < 5000 && !queueStats().dropped_acked) { add(++s, 1000); queueOnAck(s); }
  QueueStats st = queueStats();
  CHECK(st.oldestSeq > 1);
  queueResendFrom(1);
  st = queueStats();
  CHECK_EQ(st.unacked, st.held);
  Batch b = batch(12);
  CHECK_EQ(b.first, st.oldestSeq);
  queueResendFrom(s + 5);
  CHECK_EQ(queueStats().unacked, st.held);
  std::vector<uint32_t> got = drainAll();
  CHECK(got == range(st.oldestSeq, s));
}

/* Review Focus 4: a week acked, then the link down for over 14 days at one
   reading every 5 minutes on a 1 MB partition. Acked segments go first, oldest
   first; then the oldest unacked, each counted; the newest is always kept. */
static void t_full_drops_acked_before_unacked() {
  beginCase("full_drops_acked_before_unacked");
  fresh(0x100000);
  uint32_t s = 0;
  while (s < 1000) { add(++s, 250); if (s % 12 == 0) queueOnAck(s); }
  queueOnAck(s);
  const uint32_t acked = s;
  CHECK_EQ(queueStats().dropped_acked, 0);

  bool allOk = true, newestOk = true, orderOk = true, accountOk = true, roomOk = true;
  uint32_t firstUnackedDrop = 0;
  for (int i = 0; i < 5000; i++) {                    // 17 days
    allOk &= add(++s, 250);
    QueueStats st = queueStats();
    newestOk &= st.newestSeq == s;
    accountOk &= st.held + st.dropped_acked + st.dropped_unacked == s;
    if (st.dropped_unacked && !firstUnackedDrop) {
      firstUnackedDrop = s;
      orderOk &= st.dropped_acked == acked && st.oldestSeq > acked;
    }
    if (!st.dropped_unacked) orderOk &= st.unacked == s - acked;
    roomOk &= freeBytes() >= Q_MIN_FREE;
  }
  CHECK(allOk);
  CHECK(newestOk);
  CHECK(orderOk);
  CHECK(accountOk);
  CHECK(roomOk);
  CHECK(firstUnackedDrop > 0);
  QueueStats st = queueStats();
  CHECK_EQ(st.dropped_acked, acked);
  CHECK(st.dropped_unacked > 0);
  CHECK_EQ(st.oldestSeq, acked + st.dropped_unacked + 1);
  CHECK_EQ(st.unacked, st.held);

  reboot();                                           // the counts survive a power cycle
  QueueStats st2 = queueStats();
  CHECK_EQ(st2.dropped_acked, st.dropped_acked);
  CHECK_EQ(st2.dropped_unacked, st.dropped_unacked);
  CHECK_EQ(st2.held, st.held);

  // the link is back: everything still held arrives, oldest first
  CHECK(drainAll() == range(st.oldestSeq, s));
  CHECK_EQ(queueStats().unacked, 0);
}

static void t_torn_tail_skipped_and_counted() {
  beginCase("torn_tail_skipped_and_counted");
  // a power cut mid-append left half a line at the end of the tail
  fresh();
  for (uint32_t s = 1; s <= 10; s++) add(s);
  std::string tail = segNames().back();
  std::string half = lineOf(11);
  half.resize(half.size() / 2);
  g_fs.files[tail] += half;
  std::string before = g_fs.files[tail];
  reboot();
  QueueStats st = queueStats();
  CHECK_EQ(st.held, 10);
  CHECK_EQ(st.skipped, 1);
  CHECK_EQ(st.unacked, 10);
  CHECK_EQ(st.newestSeq, 10);
  CHECK(add(12));
  CHECK_EQ(segNames().size(), 2);                     // never glued onto the torn bytes
  CHECK(g_fs.files[tail] == before);
  CHECK(batch(12).seqs == std::vector<uint32_t>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 12}));

  // damage inside a segment
  wipe();
  g_fs.dirs.insert("/q");
  std::string seg = lineOf(1);
  seg += "\n";                                        // blank line
  std::string flipped = lineOf(2);
  flipped[14] ^= 0x04;                                // one bit
  seg += flipped;
  seg += lineOf(3);
  std::string four = lineOf(4);
  four.pop_back();
  seg += four + lineOf(5);                            // two records glued together
  seg += line("{\"x\":1}");                           // a good CRC, but no seq
  seg += std::string(5000, 'q') + "\n";               // longer than any record
  seg += lineOf(6);
  seg += "0badc0de\t{\"seq\":7";                      // torn tail
  g_fs.files["/q/00000001.jl"] = seg;
  queueBegin();
  st = queueStats();
  CHECK_EQ(st.held, 3);
  CHECK_EQ(st.skipped, 6);
  CHECK_EQ(st.oldestSeq, 1);
  CHECK_EQ(st.newestSeq, 6);
  Batch b = batch(12);
  CHECK(b.ok);
  CHECK(b.seqs == std::vector<uint32_t>({1, 3, 6}));
  queueOnAck(6);
  CHECK(add(8));
  CHECK(batch(12).seqs == range(8, 8));

  // a record cut just before its newline is whole (its CRC says so); the next one starts a new segment
  fresh();
  add(1);
  add(2);
  g_fs.files["/q/00000001.jl"].pop_back();
  reboot();
  st = queueStats();
  CHECK_EQ(st.held, 2);
  CHECK_EQ(st.skipped, 0);
  CHECK(add(3));
  CHECK_EQ(segNames().size(), 2);
  CHECK(drainAll() == range(1, 3));
}

static void t_batch_respects_cap_3600() {
  beginCase("batch_respects_cap_3600");
  CHECK(Q_BATCH_MAX_BYTES == 3600);
  CHECK(Q_MAX_JSON + 3 <= Q_BATCH_MAX_BYTES);         // the largest record fits on its own
  fresh();
  for (uint32_t s = 1; s <= 40; s++) add(s, 300 + (s * 37) % 900);
  std::vector<uint32_t> got;
  bool capOk = true, fullOk = true, okAll = true;
  for (int guard = 0; guard < 100; guard++) {
    Batch b = batch(12, 3600);
    okAll &= b.ok;
    if (!b.n) break;
    capOk &= b.raw.size() + 1 <= 3600;
    if (b.n < 12 && b.last < 40) fullOk &= b.raw.size() + 1 + 1 + g_body[b.last + 1].size() > 3600;
    got.insert(got.end(), b.seqs.begin(), b.seqs.end());
    queueOnAck(b.last);
  }
  CHECK(okAll);
  CHECK(capOk);
  CHECK(fullOk);
  CHECK(got == range(1, 40));

  // exact fit, and one byte short
  queueOnAck(0);
  Batch b = batch(12, 3600);
  CHECK(b.n >= 2);
  Batch exact = batch(12, b.raw.size() + 1);
  CHECK_EQ(exact.n, b.n);
  CHECK_STR(exact.raw, b.raw);
  Batch shorter = batch(12, b.raw.size());
  CHECK(shorter.ok);
  CHECK_EQ(shorter.n, b.n - 1);

  // the largest record the queue takes goes out alone
  fresh();
  std::string big = body(1, 0);
  big = body(1, Q_MAX_JSON - big.size());
  CHECK_EQ(big.size(), Q_MAX_JSON);
  g_body[1] = big;
  CHECK(queueAppend(big.c_str(), 1));
  add(2);
  Batch one = batch(12, 3600);
  CHECK(one.ok);
  CHECK_EQ(one.n, 1);
  CHECK_EQ(one.raw.size(), Q_MAX_JSON + 2);
  queueOnAck(1);
  CHECK(batch(12, 3600).seqs == range(2, 2));
}

/*
 * The 1.6 proof (research/f-proofs/q_fuzz_test.cpp) on the 1.7 queue: 400
 * runs, a power cut every 0..N flash or NVS changes (N per run) landing in
 * appends, segment rollover, drops, ack writes and queueBegin itself, with
 * torn writes; a third of the runs on a partition small enough to fill. The
 * sketch's side is modelled: batches of 1..12, refused or lost replies, the
 * link coming and going, clean reboots with SeqAllocator gaps, and Pi
 * restores answered by resend_from (repeated by the server until the box has
 * gone back far enough, or reports its oldest record is past it). After a
 * final drain every reading queueAppend accepted must be on the server, bit
 * for bit; the only allowed shortfall is what dropped_unacked counted.
 */
static void t_power_cut_fuzz_no_loss() {
  beginCase("power_cut_fuzz_no_loss");
  std::mt19937 rng(12345);
  const int RUNS = 400, STEPS = 300;
  long cuts = 0;
  int pressured = 0;
  uint32_t worst = 0, countedTotal = 0, restoreLost = 0;
  bool contentOk = true, accountOk = true, roomyOk = true, drainOk = true, lockOk = true;

  for (int run = 0; run < RUNS; run++) {
    bool tight = rng() % 3 == 0;
    size_t total = tight ? (size_t)(256 + rng() % 160) * 1024 : 0x160000;
    wipe(total);
    unsigned gapMax = 2 + rng() % 400;
    unsigned pFail = rng() % 50, pFlip = rng() % 30;
    auto arm = [&] { g_fs.cutAfterOps = (long)(rng() % gapMax); };
    std::map<uint32_t, std::string> stored, server;
    std::set<uint32_t> everSent;
    uint32_t seq = 0, pending = 0;
    bool link = true;

    auto boot = [&] {
      for (;;) {
        shimReboot();
        try { queueBegin(); return; } catch (const PowerCut &) { cuts++; arm(); }
      }
    };
    // One request and its reply; false if there was nothing to say. While a
    // resend is pending the server repeats resend_from in every reply (a power
    // cut may have lost the box's copy) until a batch starts far enough back:
    // at the first accepted reading at or above max(pending, oldestSeq).
    auto exchange = [&](uint8_t maxRec, bool mayFail) {
      Batch b = batch(maxRec);
      if (!b.ok) contentOk = false;
      if (!b.n) {
        if (!pending) return false;
        queueResendFrom(pending);                           // the box checks in with nothing to send
        if (!batch(1).n) pending = 0;                       // nothing held at or above it
        return true;
      }
      if (mayFail && rng() % 100 < pFail) return true;      // refused, or the reply was lost
      for (uint32_t q : b.seqs) { server[q] = g_body[q]; everSent.insert(q); }
      if (pending) {
        auto m = stored.lower_bound(std::max(pending, queueStats().oldestSeq));
        if (m == stored.end() || b.first <= m->first) pending = 0;
      }
      queueOnAck(b.last);
      if (pending) queueResendFrom(pending);
      return true;
    };

    arm();
    boot();
    for (int step = 0; step < STEPS; step++) {
      try {
        unsigned r = rng() % 100;
        if (r < 45) {
          uint32_t s = ++seq;
          std::string b = body(s, tight ? 200 + rng() % 2400 : 20 + rng() % 400);
          g_body[s] = b;
          if (queueAppend(b.c_str(), s)) stored[s] = b;
        } else if (r < 85) {
          if (rng() % 100 < pFlip) link = !link;
          if (link) exchange((uint8_t)(1 + rng() % 12), true);
        } else if (r < 90) {
          boot();
          seq += rng() % 65;                                    // SeqAllocator gap after a reboot
        } else if (r < 93) {
          QueueStats st = queueStats();
          if (st.held) {                                        // the Pi restored an old backup
            uint32_t x = st.oldestSeq + rng() % (st.newestSeq - st.oldestSeq + 1);
            server.erase(server.lower_bound(x), server.end());
            pending = pending ? std::min(pending, x) : x;   // the earliest loss still owed
            queueResendFrom(pending);
          }
        }
      } catch (const PowerCut &) {
        cuts++;
        lockOk &= g_fsLockDepth == 0;
        arm();
        boot();
        seq += rng() % 65;
      }
    }

    g_fs.cutAfterOps = -1;                                      // the link comes back for good
    int guard = 0;
    while (guard++ < 100000 && exchange(12, false)) {}
    drainOk &= guard < 100000 && queueStats().unacked == 0 && !pending;

    // Missing = never reached the server (only dropped_unacked may explain it),
    // or reached it, was lost in a Pi restore, and the box no longer held it
    // when asked again (the "absent if no longer held" of resend_from).
    QueueStats st = queueStats();
    uint32_t missing = 0, lostToRestore = 0;
    for (auto &kv : stored) {
      auto it = server.find(kv.first);
      if (it != server.end()) { if (it->second != kv.second) contentOk = false; continue; }
      if (!everSent.count(kv.first)) missing++;
      else if (kv.first >= st.oldestSeq) accountOk = false;  // held, yet never resent
      else lostToRestore++;
    }
    if (missing > st.dropped_unacked) {
      accountOk = false;
      printf("  run %d: %u readings missing, %u counted\n", run, missing, st.dropped_unacked);
    }
    if (!tight) roomyOk &= missing == 0 && lostToRestore == 0 && st.dropped_unacked == 0 && st.dropped_acked == 0;
    restoreLost += lostToRestore;
    if (st.dropped_acked || st.dropped_unacked) pressured++;
    worst = std::max(worst, missing);
    countedTotal += st.dropped_unacked;
  }
  CHECK(contentOk);
  CHECK(accountOk);
  CHECK(roomyOk);
  CHECK(drainOk);
  CHECK(lockOk);
  CHECK(cuts > 1000);
  CHECK(pressured > 20);
  printf("power_cut_fuzz_no_loss: %d runs (%d under flash pressure), %ld power cuts, "
         "worst run lost %u readings, every one counted in dropped_unacked (%u in all); "
         "%u lost by a Pi restore after the box had dropped them\n",
         RUNS, pressured, cuts, worst, countedTotal, restoreLost);
}

/* F1: in 1.6 a stale cursor named a segment number that was later reused, so
   readings were skipped. Here no position is ever persisted, and a segment
   number, once used, never returns within a format. */
static void t_stale_ack_after_segment_reuse() {
  beginCase("stale_ack_after_segment_reuse");
  // every segment that ever exists is numbered above all before it: rollover, drops, reboots, cuts
  fresh(320 * 1024);
  std::set<std::string> seen;
  bool mono = true;
  auto look = [&] {
    for (auto &n : segNames())
      if (!seen.count(n)) {
        if (!seen.empty() && n <= *seen.rbegin()) mono = false;
        seen.insert(n);
      }
  };
  std::mt19937 rng(7);
  uint32_t s = 0;
  for (int i = 0; i < 3000; i++) {
    try {
      if (rng() % 40 == 0) g_fs.cutAfterOps = (long)(rng() % 6);
      add(++s, 900);
      if (rng() % 3 == 0) queueOnAck(s);
    } catch (const PowerCut &) {
      g_fs.cutAfterOps = -1;
      reboot();
    }
    look();
  }
  g_fs.cutAfterOps = -1;
  CHECK(mono);
  CHECK(seen.size() > 20);

  // the 1.6 trigger: every segment gone, the ack file left behind
  fresh();
  for (s = 1; s <= 40; s++) add(s, 400);
  queueOnAck(40);
  std::string last = segNames().back();
  for (auto &n : segNames()) g_fs.files.erase(n);
  reboot();
  QueueStats st = queueStats();
  CHECK_EQ(st.held, 0);
  CHECK_EQ(st.unacked, 0);
  CHECK(add(41));
  CHECK(segNames().back() > last);                    // from the NVS counter, never 00000001 again
  for (s = 42; s <= 45; s++) add(s);
  CHECK(batch(12).seqs == range(41, 45));             // the stale ack skips nothing

  // NVS lost as well (F14): the highest file left still sets the floor
  fresh();
  for (s = 1; s <= 200; s++) add(s, 900);
  last = segNames().back();
  g_nvs.clear();
  g_fs.files[last] += "0badc0de\t{\"se";             // torn tail: the next append opens a segment
  reboot();
  CHECK(add(201));
  CHECK(segNames().back() > last);

  // NVS refusing writes: appends go on, numbers still climb (from the files)
  g_nvsFailWrites = true;
  last = segNames().back();
  for (s = 202; s <= 400; s++) add(s, 900);
  CHECK(segNames().back() > last);
  g_nvsFailWrites = false;
  CHECK_EQ(queueStats().newestSeq, 400);
}

/* F2: in 1.6 one reading the server would not take stopped every batch behind
   it. The queue never skips a record on its own; the sketch falls back to
   single sends (maxRecords 1), which isolates it, and the 1.7 server
   quarantines it and acks past it. */
static void t_one_bad_record_never_wedges() {
  beginCase("one_bad_record_never_wedges");
  fresh();
  for (uint32_t s = 1; s <= 30; s++) add(s);
  const uint32_t poison = 7;
  for (int i = 0; i < 3; i++) {                       // every batch holding it is refused
    Batch b = batch(12);
    CHECK(b.first <= poison && b.last >= poison);
  }
  for (;;) {                                          // single sends
    Batch b = batch(1);
    if (b.first == poison) break;
    queueOnAck(b.last);
  }
  CHECK_EQ(queueStats().unacked, 24);
  CHECK_EQ(batch(1).first, poison);                   // refused again: still there, never skipped
  queueOnAck(poison);                                 // quarantined by the server, and acked
  CHECK(batch(12).seqs == range(8, 19));
}

// ------------------------------------------------------------ 1.6 scenarios, and the edges
static void t_short_write_append_fails_cleanly() {
  beginCase("short_write_append_fails_cleanly");
  fresh();
  for (uint32_t s = 1; s <= 4; s++) add(s);
  g_fs.failWritesAfter = 30;                          // the flash fills mid-line
  CHECK(!add(5));
  QueueStats st = queueStats();
  CHECK_EQ(st.held, 4);
  CHECK_EQ(st.unacked, 4);
  CHECK_EQ(st.newestSeq, 4);
  CHECK_EQ(st.skipped, 1);
  g_fs.failWritesAfter = -1;
  CHECK(add(6));
  CHECK_EQ(segNames().size(), 2);
  reboot();
  st = queueStats();
  CHECK_EQ(st.held, 5);
  CHECK_EQ(st.skipped, 1);
  CHECK(batch(12).seqs == std::vector<uint32_t>({1, 2, 3, 4, 6}));

  g_fs.failWritesAfter = 0;                           // nothing lands at all: no torn bytes
  CHECK(!add(7));
  g_fs.failWritesAfter = -1;
  CHECK(add(8));
  CHECK_EQ(segNames().size(), 2);
  CHECK_EQ(queueStats().skipped, 1);

  // an ack that cannot be written leaves the older one: after a reboot the box resends, never skips
  queueOnAck(4);
  CHECK_STR(fileOr("/q/ack"), "4\n");
  g_fs.failWritesAfter = 1;
  queueOnAck(8);
  g_fs.failWritesAfter = -1;
  CHECK_STR(fileOr("/q/ack"), "4\n");
  reboot();
  CHECK(batch(12).seqs == std::vector<uint32_t>({6, 8}));
}

static void t_append_rejects_bad_input() {
  beginCase("append_rejects_bad_input");
  fresh();
  CHECK(add(5));
  CHECK(!queueAppend(nullptr, 6));
  CHECK(!queueAppend("", 6));
  CHECK(!queueAppend(body(6).c_str(), 0));
  CHECK(!queueAppend("{\"seq\":6,\n\"t\":1}", 6));    // a raw newline would split the line
  CHECK(!queueAppend(body(7).c_str(), 6));            // the record names another seq
  CHECK(!queueAppend("{\"t\":1}", 6));                // no seq in it at all
  CHECK(!queueAppend(body(5).c_str(), 5));            // not above the newest held
  CHECK(!queueAppend(body(4).c_str(), 4));
  std::string tooBig = body(6, 0);
  tooBig = body(6, Q_MAX_JSON + 1 - tooBig.size());
  CHECK_EQ(tooBig.size(), Q_MAX_JSON + 1);
  CHECK(!queueAppend(tooBig.c_str(), 6));
  CHECK(add(6));
  QueueStats st = queueStats();
  CHECK_EQ(st.held, 2);
  CHECK_EQ(st.skipped, 0);
  CHECK_EQ(fileLines("/q/00000001.jl").size(), 2);
}

static void t_ack_file_tolerant() {
  beginCase("ack_file_tolerant");
  const char *bad[] = {"", "\n", "12", "12\n\n", "1x\n", "99999999999\n", "4294967296\n",
                       "-3\n", " 5\n", "5 \n", "0x10\n", "\xff\xff\n", "12\n7\n"};
  bool lessAcked = true;
  for (const char *b : bad) {                         // a torn or garbled ack means "nothing acked"
    fresh();
    for (uint32_t s = 1; s <= 20; s++) add(s);
    queueOnAck(20);
    g_fs.files["/q/ack"] = b;
    reboot();
    lessAcked &= queueStats().unacked == 20;
  }
  CHECK(lessAcked);

  fresh();
  for (uint32_t s = 1; s <= 20; s++) add(s);
  g_fs.files["/q/ack"] = "12\n";
  reboot();
  CHECK_EQ(queueStats().unacked, 8);
  g_fs.files["/q/ack.tmp"] = "20\n";                  // a cut before the rename: the tmp is not trusted
  reboot();
  CHECK_EQ(queueStats().unacked, 8);
  g_fs.files.erase("/q/ack");
  reboot();
  CHECK_EQ(queueStats().unacked, 20);
  g_fs.files["/q/ack"] = "4294967295\n";              // more than is held: clamped
  reboot();
  CHECK_EQ(queueStats().unacked, 0);

  // a power cut at each step of writing an ack: the old value or the new, nothing else
  bool oldOrNew = true;
  for (long k = 0; k < 8; k++) {
    fresh();
    for (uint32_t s = 1; s <= 20; s++) add(s);
    queueOnAck(5);
    g_fs.cutAfterOps = k;
    try { queueOnAck(15); } catch (const PowerCut &) {}
    g_fs.cutAfterOps = -1;
    reboot();
    uint32_t u = queueStats().unacked;
    oldOrNew &= u == 15 || u == 5;
  }
  CHECK(oldOrNew);
}

static void t_rollover_600_readings() {
  beginCase("rollover_600_readings");
  fresh();
  bool all = true;
  for (uint32_t s = 1; s <= 600; s++) all &= add(s, 300);
  CHECK(all);
  CHECK(segNames().size() >= 3);
  std::vector<uint32_t> got;
  bool okAll = true;
  for (int i = 0; i < 1000; i++) {
    if (i % 3 == 2) reboot();                         // a reboot between batches
    Batch b = batch(12);
    okAll &= b.ok;
    if (!b.n) break;
    if (i % 5 == 4) continue;                         // the link drops mid-drain: no reply
    got.insert(got.end(), b.seqs.begin(), b.seqs.end());
    queueOnAck(b.last);
  }
  CHECK(okAll);
  CHECK(got == range(1, 600));                        // each once, in order
  QueueStats st = queueStats();
  CHECK_EQ(st.held, 600);                             // acked, still kept
  CHECK_EQ(st.unacked, 0);
  CHECK(segNames().size() >= 3);
}

static void t_foreign_files_ignored() {
  beginCase("foreign_files_ignored");
  fresh();
  for (uint32_t s = 1; s <= 3; s++) add(s);
  const char *foreign[] = {"/q/cursor", "/q/1.jl", "/q/0000000x.jl", "/q/00000099.jl.bak", "/q/notes.txt"};
  for (const char *f : foreign) g_fs.files[f] = "0 0\n";
  reboot();
  QueueStats st = queueStats();
  CHECK_EQ(st.held, 3);
  CHECK_EQ(st.skipped, 0);
  CHECK(add(4));
  CHECK_EQ(segNames().size(), 1);
  bool kept = true;
  for (const char *f : foreign) kept &= fileOr(f) == "0 0\n";
  CHECK(kept);
  CHECK(drainAll() == range(1, 4));
}

static void t_format() {
  beginCase("format");
  fresh();
  for (uint32_t s = 1; s <= 200; s++) add(s, 900);
  queueOnAck(100);
  g_fs.files["/q/cursor"] = "x";
  CHECK(segNames().size() >= 2);
  queueFormat();
  bool empty = true;
  for (auto &kv : g_fs.files) if (kv.first.compare(0, 3, "/q/") == 0) empty = false;
  CHECK(empty);
  bool nvsClear = true;
  for (auto &kv : g_nvs) if (kv.first.compare(0, 7, "ps17/q_") == 0) nvsClear = false;
  CHECK(nvsClear);
  QueueStats st = queueStats();
  CHECK_EQ(st.held + st.unacked + st.dropped_acked + st.dropped_unacked + st.newestSeq + st.oldestSeq, 0);
  CHECK(add(1));                                      // numbering starts over only after a format
  CHECK_STR(segNames().empty() ? "" : segNames()[0], "/q/00000001.jl");
  reboot();
  CHECK_EQ(queueStats().held, 1);
}

// ------------------------------------------------------------ fix-loop: dump, batch start, unheld ranges
struct DumpOut { std::vector<std::string> lines; };
static void dumpEmit(const char *l, size_t n, void *ctx) {
  static_cast<DumpOut *>(ctx)->lines.push_back(std::string(l, n));
}
static DumpOut dump(size_t *count) {
  DumpOut d;
  *count = queueDump(dumpEmit, &d);
  return d;
}
static std::string stored(uint32_t seq) {           // the record line as written, without its LF
  std::string l = line(g_body[seq]);
  if (!l.empty() && l.back() == '\n') l.pop_back();
  return l;
}
static bool sameStats(const QueueStats &a, const QueueStats &b) {
  return a.unacked == b.unacked && a.held == b.held && a.oldestSeq == b.oldestSeq &&
         a.newestSeq == b.newestSeq && a.dropped_acked == b.dropped_acked &&
         a.dropped_unacked == b.dropped_unacked && a.skipped == b.skipped;
}
// A segment with records 1 and 3 whole, 2 with one bit flipped, and 4 torn.
static void corruptSegment() {
  wipe();
  g_fs.dirs.insert("/q");
  std::string seg = lineOf(1);
  std::string flipped = lineOf(2);
  flipped[14] ^= 0x04;
  seg += flipped + lineOf(3);
  std::string torn = lineOf(4);
  torn.resize(torn.size() / 2);
  g_fs.files["/q/00000001.jl"] = seg + torn;
  queueBegin();
}

static void t_dump_emits_all_held_including_acked() {
  beginCase("dump_emits_all_held_including_acked");
  fresh();
  size_t n = 99;
  CHECK(dump(&n).lines.empty());
  CHECK_EQ(n, 0);
  for (uint32_t s = 1; s <= 50; s++) add(s, 3000);   // ~21 to a segment: three segments
  CHECK_EQ(segNames().size(), 3);
  queueOnAck(30);
  DumpOut d = dump(&n);
  CHECK_EQ(n, 50);
  CHECK_EQ(d.lines.size(), 50);
  bool exact = d.lines.size() == 50;
  for (size_t i = 0; exact && i < 50; i++) exact = d.lines[i] == stored((uint32_t)i + 1);
  CHECK(exact);                                       // oldest first, acked too, byte for byte
  queueOnAck(50);
  CHECK_EQ(queueDump(dumpEmit, &d), 50);              // everything acked: all still held, all dumped
  reboot();
  CHECK_EQ(queueDump(dumpEmit, &d), 50);
}

static void t_dump_changes_nothing() {
  beginCase("dump_changes_nothing");
  fresh();
  for (uint32_t s = 1; s <= 50; s++) add(s, s % 2 ? 40 : 3000);   // small and large: two segments
  queueOnAck(12);
  QueueStats st = queueStats();
  std::map<std::string, std::string> files = g_fs.files;
  std::string ack = fileOr("/q/ack");
  auto nvs = g_nvs;
  int nvsWrites = g_nvsWrites;
  size_t n = 0;
  CHECK_EQ(segNames().size(), 2);
  dump(&n);
  dump(&n);
  CHECK_EQ(n, 50);
  CHECK(sameStats(queueStats(), st));
  CHECK(g_fs.files == files);                         // the file list and every byte
  CHECK_STR(fileOr("/q/ack"), ack);
  CHECK(g_nvs == nvs);
  CHECK_EQ(g_nvsWrites, nvsWrites);
  Batch b = batch(1);                                 // sending carries on where it was
  CHECK(b.ok);
  CHECK(b.seqs == range(13, 13));
}

static void t_dump_skips_torn_line() {
  beginCase("dump_skips_torn_line");
  corruptSegment();
  QueueStats st = queueStats();
  CHECK_EQ(st.skipped, 2);
  size_t n = 0;
  DumpOut d = dump(&n);
  CHECK_EQ(n, 2);
  CHECK(d.lines == std::vector<std::string>({stored(1), stored(3)}));
  CHECK(sameStats(queueStats(), st));                 // counted once, by the boot read, not again

  // a whole line whose seq does not rise (an old record copied in) is passed over, as the boot read does
  wipe();
  g_fs.dirs.insert("/q");
  std::string again = lineOf(2);
  g_fs.files["/q/00000001.jl"] = lineOf(1) + lineOf(3) + again + lineOf(4);
  queueBegin();
  CHECK_EQ(queueStats().skipped, 1);
  d = dump(&n);
  CHECK_EQ(n, 3);
  CHECK(d.lines == std::vector<std::string>({stored(1), stored(3), stored(4)}));
}

// The lowest unacked seq still held, from the files themselves (a valid line, seqs rising).
static uint32_t lowestUnackedOnFlash(uint32_t ack) {
  uint32_t prev = 0;
  for (const std::string &p : segNames())
    for (const std::string &l : fileLines(p)) {
      const char *j;
      size_t jl;
      if (!recordParse(l.c_str(), l.size(), &j, &jl)) continue;
      std::string js(j, jl);
      size_t k = js.find("\"seq\":");
      if (k == std::string::npos) continue;
      uint32_t q = (uint32_t)strtoul(js.c_str() + k + 6, nullptr, 10);
      if (!q || q <= prev) continue;
      prev = q;
      if (q > ack) return q;
    }
  return 0;
}

static void t_batch_starts_at_oldest_unacked() {
  beginCase("batch_starts_at_oldest_unacked");
  // after acks: the first record is the one just above the ack, at every batch size
  fresh();
  for (uint32_t s = 1; s <= 40; s++) add(s);
  queueOnAck(17);
  for (uint8_t m : {1, 5, 12}) {
    Batch b = batch(m);
    CHECK(b.ok);
    CHECK_EQ(b.first, 18);
  }
  reboot();
  CHECK_EQ(batch(12).first, 18);
  queueResendFrom(5);
  CHECK_EQ(batch(12).first, 5);

  // a drop of the oldest unacked segment: the first record is the new oldest
  fresh(0x40000);
  uint32_t s = 0;
  while (s < 5000 && !queueStats().dropped_unacked) add(++s, 250);
  QueueStats st = queueStats();
  CHECK(st.dropped_unacked > 0);
  Batch b = batch(12);
  CHECK(b.ok);
  CHECK_EQ(b.first, st.oldestSeq);
  CHECK_EQ(b.first, lowestUnackedOnFlash(0));
  queueOnAck(b.last);
  while (queueStats().dropped_unacked == st.dropped_unacked && s < 10000) add(++s, 250);
  st = queueStats();
  b = batch(12);                                      // dropped past the ack: starts at the oldest held
  CHECK_EQ(b.first, st.oldestSeq);
  CHECK_EQ(b.first, lowestUnackedOnFlash(0));

  // a corrupt line mid-queue: the first record is the next valid one, never past it
  fresh();
  for (s = 1; s <= 30; s++) add(s);
  queueOnAck(10);
  std::string seg = segNames().front();
  std::string good11 = lineOf(11), bad11 = good11;
  bad11[14] ^= 0x04;
  size_t at = g_fs.files[seg].find(good11);
  CHECK(at != std::string::npos);
  g_fs.files[seg].replace(at, good11.size(), bad11);
  reboot();
  b = batch(12);
  CHECK(b.ok);
  CHECK_EQ(b.first, 12);
  CHECK_EQ(b.first, lowestUnackedOnFlash(10));
  queueOnAck(b.last);
  CHECK_EQ(batch(12).first, b.last + 1);
}

typedef std::vector<std::pair<uint32_t, uint32_t>> Ranges;
// queueUnheld into an exact-size heap array, so AddressSanitizer catches a write past maxOut.
static Ranges unheld(uint32_t a, uint32_t b, int maxOut = 16, int *ret = nullptr) {
  uint32_t (*out)[2] = new uint32_t[maxOut > 0 ? maxOut : 1][2];
  int n = queueUnheld(a, b, out, maxOut);
  if (ret) *ret = n;
  Ranges r;
  for (int i = 0; i < n && i < maxOut; i++) r.push_back({out[i][0], out[i][1]});
  delete[] out;
  return r;
}

static void t_unheld_after_drop() {
  beginCase("unheld_after_drop");
  fresh(0x40000);
  uint32_t s = 0;
  while (s < 5000 && !queueStats().dropped_unacked) add(++s, 250);
  QueueStats st = queueStats();
  CHECK(st.dropped_unacked > 0);
  CHECK(st.oldestSeq > 1);
  CHECK(unheld(1, s) == Ranges({{1, st.oldestSeq - 1}}));   // the dropped range, whole
  CHECK(unheld(1, st.oldestSeq - 1) == Ranges({{1, st.oldestSeq - 1}}));
  CHECK(unheld(st.oldestSeq, s).empty());
  reboot();
  CHECK(unheld(1, s + 3) == Ranges({{1, st.oldestSeq - 1}, {s + 1, s + 3}}));
}

static void t_unheld_reboot_gap() {
  beginCase("unheld_reboot_gap");
  fresh();
  for (uint32_t s = 1; s <= 5; s++) add(s);
  reboot();
  for (uint32_t s = 20; s <= 25; s++) add(s);         // seqs jumped over the reboot
  for (int pass = 0; pass < 2; pass++) {
    CHECK_EQ(segNames().size(), 1);                   // the index spans 1..25: only a scan sees the gap
    CHECK(unheld(1, 25) == Ranges({{6, 19}}));
    CHECK(unheld(6, 19) == Ranges({{6, 19}}));
    CHECK(unheld(5, 20) == Ranges({{6, 19}}));
    reboot();
  }
}

static void t_unheld_partial() {
  beginCase("unheld_partial");
  fresh();
  for (uint32_t s = 150; s <= 183; s++) add(s);
  CHECK(unheld(120, 183) == Ranges({{120, 149}}));
  queueOnAck(183);                                    // acked records are still held
  CHECK(unheld(120, 183) == Ranges({{120, 149}}));
  CHECK(unheld(170, 190) == Ranges({{184, 190}}));
  CHECK(unheld(0, 0) == Ranges({{0, 0}}));
  CHECK(unheld(0xFFFFFFF0u, 0xFFFFFFFFu) == Ranges({{0xFFFFFFF0u, 0xFFFFFFFFu}}));
}

static void t_unheld_interleaved() {
  beginCase("unheld_interleaved");
  fresh();
  for (uint32_t s = 1; s <= 10; s++) add(s);
  for (uint32_t s = 15; s <= 20; s++) add(s);
  for (uint32_t s = 25; s <= 30; s++) add(s);
  CHECK(unheld(1, 30) == Ranges({{11, 14}, {21, 24}}));
  CHECK(unheld(12, 27) == Ranges({{12, 14}, {21, 24}}));
  CHECK(unheld(28, 35) == Ranges({{31, 35}}));
  CHECK(unheld(12, 22) == Ranges({{12, 14}, {21, 22}}));   // b inside a hole: clipped to b

  // a hole at a segment boundary, and one inside the second segment
  fresh();
  for (uint32_t s = 1; s <= 20; s++) add(s, 3000);
  for (uint32_t s = 25; s <= 40; s++) add(s, 3000);
  for (uint32_t s = 43; s <= 50; s++) add(s, 3000);
  CHECK_EQ(segNames().size(), 3);
  CHECK(unheld(1, 50) == Ranges({{21, 24}, {41, 42}}));
  reboot();
  CHECK(unheld(1, 50) == Ranges({{21, 24}, {41, 42}}));
}

static void t_unheld_skips_corrupt() {
  beginCase("unheld_skips_corrupt");
  corruptSegment();                                   // 1 whole, 2 CRC-bad, 3 whole, 4 torn
  CHECK(unheld(1, 4) == Ranges({{2, 2}, {4, 4}}));
  CHECK(unheld(2, 2) == Ranges({{2, 2}}));
}

static void t_unheld_cap() {
  beginCase("unheld_cap");
  fresh();
  for (uint32_t s = 1; s <= 21; s += 2) add(s);       // holes at 2, 4, .., 20: ten of them
  int n = 0;
  Ranges r = unheld(1, 21, 8, &n);
  CHECK_EQ(n, 8);
  Ranges want;
  for (uint32_t h = 2; h <= 16; h += 2) want.push_back({h, h});
  CHECK(r == want);                                   // the lowest eight
  r = unheld(1, 21, 10, &n);
  CHECK_EQ(n, 10);
  CHECK_EQ(r.back().first, 20);
  unheld(1, 21, 0, &n);
  CHECK_EQ(n, 0);
  CHECK_EQ(queueUnheld(1, 21, nullptr, 8), 0);
}

static void t_unheld_none() {
  beginCase("unheld_none");
  fresh();
  for (uint32_t s = 1; s <= 30; s++) add(s);
  queueOnAck(12);
  CHECK(unheld(1, 30).empty());
  CHECK(unheld(5, 5).empty());
  CHECK(unheld(30, 1).empty());                       // an empty range
  QueueStats st = queueStats();
  std::map<std::string, std::string> files = g_fs.files;
  unheld(1, 100);
  CHECK(sameStats(queueStats(), st));                 // read-only
  CHECK(g_fs.files == files);
}

static void t_fs_lock_discipline() {
  beginCase("fs_lock_discipline");
  CHECK_EQ(g_fsLockViolations, 0);                    // over every case above
  CHECK_EQ(g_fsLockDepth, 0);
  g_fsCheckLock = true;
  fsLock();
  fsUnlock();
  CHECK_EQ(g_fsLockViolations, 0);
  LittleFS.exists("/q");                              // the detector is live
  CHECK_EQ(g_fsLockViolations, 1);
  g_fsLockViolations = 0;
}

static void t_canary() {
  beginCase("canary (QTEST_CANARY set): this check must fail");
  CHECK_EQ(1, 2);
}

int main() {
  t_append_then_batch_order();
  t_ack_moves_window();
  t_acked_kept_until_space_needed();
  t_resend_from_reopens_acked();
  t_full_drops_acked_before_unacked();
  t_torn_tail_skipped_and_counted();
  t_batch_respects_cap_3600();
  t_power_cut_fuzz_no_loss();
  t_stale_ack_after_segment_reuse();
  t_one_bad_record_never_wedges();
  t_short_write_append_fails_cleanly();
  t_append_rejects_bad_input();
  t_ack_file_tolerant();
  t_rollover_600_readings();
  t_foreign_files_ignored();
  t_format();
  t_dump_emits_all_held_including_acked();
  t_dump_changes_nothing();
  t_dump_skips_torn_line();
  t_batch_starts_at_oldest_unacked();
  t_unheld_after_drop();
  t_unheld_reboot_gap();
  t_unheld_partial();
  t_unheld_interleaved();
  t_unheld_skips_corrupt();
  t_unheld_cap();
  t_unheld_none();
  t_fs_lock_discipline();
  if (getenv("QTEST_CANARY")) t_canary();
  printf("queue_host_test: %d checks passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
