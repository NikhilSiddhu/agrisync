/*
 * Host test for src/lost.h: the lost-range declaration the box makes in-band
 * (wire rules agreed with Rootstock, 20 Nov), over the real queue (src/queue.h)
 * on the in-memory LittleFS in test/arduino_shim.h. No board, no HTTP.
 *
 *   firmware/synthetic_wifi/test/run_all.sh lost
 *
 * Cases: lost_from_missing, lost_from_resend_from, lost_only_batch,
 * lost_400_falls_back, lost_never_above_batch_unless_missing,
 * lost_capped_at_8, lost_query_narrowed_to_highest_issued,
 * lost_ranges_sorted_and_merged, body_never_truncated, body_rejects_bad_input,
 * lost_state_transitions, lost_with_real_batch.
 * LOSTTEST_CANARY=1 adds one check that must fail.
 */
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "arduino_shim.h"
#include "record.h"
#include "queue.h"
#include "reply.h"
#include "lost.h"
#include "vectors.h"

static int g_pass = 0, g_fail = 0;
static const char *g_case = "";
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #c); } } while (0)
#define CHECK_STR(a, b) do { std::string _a = (a), _b = (b); if (_a == _b) g_pass++; else { g_fail++; printf("  FAIL [%s] %s:%d: %s\n      got:  %s\n      want: %s\n", g_case, __FILE__, __LINE__, #a, _a.c_str(), _b.c_str()); } } while (0)
static void beginCase(const char *n) { g_case = n; printf("== %s\n", n); }

typedef std::vector<std::pair<uint32_t, uint32_t>> Ranges;

static void fresh() {
  g_fs = FsState();
  g_nvs.clear();
  g_nvsFailWrites = false;
  g_nvsWrites = 0;
  g_fsCheckLock = true;
  g_fsLockDepth = 0;
  queueBegin();
}
static bool add(uint32_t seq) {
  std::string b = "{\"seq\":" + std::to_string(seq) + ",\"t\":\"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\"}";
  return queueAppend(b.c_str(), seq);
}
static void addAll(std::initializer_list<uint32_t> seqs) { for (uint32_t s : seqs) CHECK(add(s)); }

static Reply reply(std::initializer_list<std::pair<uint32_t, uint32_t>> missing, int64_t resendFrom = -1) {
  Reply r;
  r.ackThrough = 0;
  r.resendFrom = resendFrom;
  for (auto &m : missing) { r.missing[r.nMissing][0] = m.first; r.missing[r.nMissing][1] = m.second; r.nMissing++; }
  return r;
}
static Ranges compose(const Reply &r, uint32_t firstSeq, bool batchEmpty, uint32_t highest, LostState &st) {
  uint32_t out[8][2];
  int n = lostCompose(r, firstSeq, batchEmpty, highest, out, st);
  Ranges v;
  CHECK(n >= 0 && n <= 8);
  for (int i = 0; i < n && i < 8; i++) v.push_back({out[i][0], out[i][1]});
  return v;
}
static std::string str(const Ranges &r) {
  std::string s;
  for (auto &x : r) s += "[" + std::to_string(x.first) + "," + std::to_string(x.second) + "]";
  return s;
}
#define CHECK_RANGES(got, ...) do { Ranges _g = (got), _w = Ranges(__VA_ARGS__); if (_g == _w) g_pass++; else { g_fail++; printf("  FAIL [%s] %s:%d: ranges %s, want %s\n", g_case, __FILE__, __LINE__, str(_g).c_str(), str(_w).c_str()); } } while (0)

static std::string bodyOf(const char *id, const std::string &readings, const Ranges &r) {
  uint32_t l[8][2];
  for (size_t i = 0; i < r.size(); i++) { l[i][0] = r[i].first; l[i][1] = r[i].second; }
  std::vector<char> out(BATCH_BODY_CAP + 64);
  size_t n = buildBatchBody(id, readings.c_str(), readings.size(), l, (int)r.size(), out.data(), out.size());
  return std::string(out.data(), n);
}

int main() {
  beginCase("lost_from_missing");
  { fresh();
    addAll({4, 5});                                   // the box holds 4 and 5, never had 1..3 on flash
    LostState st = {};
    CHECK_RANGES(compose(reply({{3, 4}}), 4, false, 5, st), {{3, 3}});          // 4 is held: only 3 is declared
    CHECK_RANGES(compose(reply({{3, 3}}), 4, false, 5, st), {{3, 3}});
    CHECK_RANGES(compose(reply({{4, 5}}), 4, false, 5, st), {});                // everything held: nothing to declare
    CHECK_RANGES(compose(reply({}), 4, false, 5, st), {});                      // no missing, no resend_from
    CHECK_RANGES(compose(reply({{1, 2}, {3, 3}}), 4, false, 5, st), {{1, 3}});  // adjacent unheld parts merge
    CHECK(st.errors == 0 && !st.skipNext); }

  beginCase("lost_from_resend_from");
  { fresh();
    addAll({15, 16, 17, 18, 19, 20});
    LostState st = {};
    CHECK_RANGES(compose(reply({}, 10), 15, false, 20, st), {{10, 14}});
    fresh();
    addAll({12, 15, 16, 17});
    CHECK_RANGES(compose(reply({}, 10), 15, false, 17, st), {{10, 11}, {13, 14}});   // the batch starts at 15
    // as the real queue behaves: resend_from reopens 12, so the batch starts at 12
    queueResendFrom(10);
    char buf[BATCH_ARRAY_CAP]; uint32_t first = 0, last = 0;
    CHECK(queueBuildBatch(buf, sizeof buf, 12, &first, &last) == 4 && first == 12);
    CHECK_RANGES(compose(reply({}, 10), first, false, 17, st), {{10, 11}});
    // resend_from at or above the batch start: nothing below it to declare
    CHECK_RANGES(compose(reply({}, 12), 12, false, 17, st), {});
    CHECK_RANGES(compose(reply({}, 16), 12, false, 17, st), {});
    // resend_from whose gap the box does hold
    fresh(); addAll({10, 11, 12, 13, 14, 15});
    CHECK_RANGES(compose(reply({}, 10), 10, false, 15, st), {}); }

  beginCase("lost_only_batch");
  { fresh();
    addAll({1, 2, 3, 4, 5});
    queueOnAck(5);                                    // nothing unacked left to send
    LostState st = {};
    char buf[BATCH_ARRAY_CAP]; uint32_t first = 9, last = 9;
    CHECK(queueBuildBatch(buf, sizeof buf, 12, &first, &last) == 0 && first == 0);
    CHECK_STR(buf, "[]");
    Ranges d = compose(reply({{6, 8}}), first, true, 12, st);                  // 6..8 never held, 9..12 never issued to flash either
    CHECK_RANGES(d, {{6, 8}});
    CHECK_STR(bodyOf("TEST-BOX-1", buf, d), "{\"device_id\":\"TEST-BOX-1\",\"readings\":[],\"lost\":[[6,8]]}");
    // the bytes Rootstock's vector sends for the same declaration
    bool dirOk = false; int n = 0;
    for (auto &v : vecLoad("lost-only-batch-empty-readings", &dirOk)) {
      CHECK_STR(bodyOf("TEST-BOX-1", "[]", {{6, 8}}), std::string((const char *)v["request"]["body"]));
      n++;
    }
    CHECK(dirOk && n == 1);
    // lost-only with resend_from and no missing: the upper bound is what the box ever issued
    CHECK_RANGES(compose(reply({}, 6), first, true, 12, st), {{6, 12}});
    CHECK_RANGES(compose(reply({{7, 7}}, 6), first, true, 12, st), {{6, 12}});  // merged with the missing part
    CHECK_RANGES(compose(reply({}, 6), first, true, 5, st), {}); }                // resend_from above everything issued

  beginCase("lost_400_falls_back");
  { fresh();
    addAll({4, 5});
    LostState st = {};
    Reply r = reply({{1, 3}});
    uint32_t out[8][2];
    int n = lostCompose(r, 4, false, 5, out, st);
    CHECK(n == 1 && out[0][0] == 1 && out[0][1] == 3);
    char tiny[8];
    CHECK(buildBatchBody("TEST-BOX-1", "[]", 2, out, n, tiny, 0) == 0 && buildBatchBody("TEST-BOX-1", "[]", 2, out, n, tiny, sizeof tiny) == 0);   // no room: nothing
    // the Pi answers 400 lost_above_high_water
    lostOnReply(st, classifyReply(400, "lost_above_high_water", true), out, n, 5);
    CHECK(st.errors == 1 && st.skipNext);
    CHECK(lostCompose(r, 4, false, 5, out, st) == 0);                          // the next batch is a plain array
    CHECK(lostCompose(r, 4, false, 5, out, st) == 0);                          // and stays one until a reply
    lostOnReply(st, ReplyClass::Retry, nullptr, 0, 0);                            // no answer: still plain
    CHECK(st.skipNext && lostCompose(r, 4, false, 5, out, st) == 0);
    lostOnReply(st, ReplyClass::Ok, nullptr, 0, 2);                            // the plain batch was stored (its last seq is below b = 3)
    CHECK(!st.skipNext && st.errors == 1);
    uint32_t sup = st.suppressed;
    CHECK(lostCompose(r, 4, false, 5, out, st) == 0);                          // the same declaration is dropped, not sent
    CHECK(st.suppressed == sup + 1 && st.errors == 1);
    CHECK_RANGES(compose(reply({{1, 3}, {6, 6}}), 4, false, 6, st), {{1, 3}, {6, 6}});   // a different declaration goes through
    // a malformed-range 400 (any 400 to a body that carried lost) is handled the same way
    LostState s2 = {};
    n = lostCompose(r, 4, false, 5, out, s2);
    lostOnReply(s2, classifyReply(400, "", true), out, n, 5);
    CHECK(s2.errors == 1 && s2.skipNext && lostCompose(r, 4, false, 5, out, s2) == 0);
    // a LostRejected for a body that carried nothing is counted but sets nothing to skip
    LostState s3 = {};
    lostOnReply(s3, ReplyClass::LostRejected, nullptr, 0, 0);
    CHECK(s3.errors == 1 && !s3.skipNext); }

  beginCase("lost_never_above_batch_unless_missing");
  { fresh();
    addAll({15, 16, 17});                                                      // 18..30 are not held
    LostState st = {};
    CHECK_RANGES(compose(reply({}, 10), 15, false, 30, st), {{10, 14}});       // from resend_from: below the batch only
    CHECK_RANGES(compose(reply({}, 14), 15, false, 30, st), {{14, 14}});
    CHECK_RANGES(compose(reply({{20, 25}}, 10), 15, false, 30, st), {{10, 14}, {20, 25}});   // a missing range may lie above
    CHECK_RANGES(compose(reply({{12, 25}}), 15, false, 30, st), {{12, 14}, {18, 25}});
    CHECK_RANGES(compose(reply({}, 18), 15, false, 30, st), {});               // resend_from above the batch start: nothing
    for (uint32_t first = 1; first <= 20; first++) {                           // for any batch start, (ii) never reaches it
      Ranges d = compose(reply({}, 1), first, false, 40, st);
      for (auto &x : d) CHECK(x.second < first);
    } }

  beginCase("lost_capped_at_8");
  { fresh();
    for (uint32_t s = 2; s <= 40; s += 2) add(s);                              // evens held: every odd seq is a hole
    LostState st = {};
    Reply r = reply({{1, 1}, {3, 3}, {5, 5}, {7, 7}, {9, 9}, {11, 11}, {13, 13}, {15, 15}});
    CHECK_RANGES(compose(r, 2, false, 40, st), {{1, 1}, {3, 3}, {5, 5}, {7, 7}, {9, 9}, {11, 11}, {13, 13}, {15, 15}});
    // one more candidate from resend_from: the 8 lowest of nine, in order
    uint32_t out[8][2];
    Reply r2 = r; r2.resendFrom = 17;
    r2.missing[0][0] = r2.missing[0][1] = 19;                                  // missing now 19,3,5,...: unsorted input
    int n = lostCompose(r2, 2, false, 40, out, st);
    CHECK(n == 8);
    for (int i = 1; i < n; i++) CHECK(out[i][0] > out[i - 1][1]);              // ascending, disjoint
    // a single missing range that holds many holes still yields at most 8
    CHECK(lostCompose(reply({{1, 40}}), 2, false, 40, out, st) == 8 && out[0][0] == 1 && out[7][0] == 15);
    // 10 candidate ranges in one reply is impossible (parse caps it) but compose still bounds its output
    Reply wide; wide.nMissing = 8; for (int i = 0; i < 8; i++) wide.missing[i][0] = wide.missing[i][1] = 2 * i + 1;
    wide.resendFrom = 17;
    CHECK(lostCompose(wide, 18, false, 40, out, st) <= 8); }

  beginCase("lost_query_narrowed_to_highest_issued");
  { fresh();
    LostState st = {};
    CHECK_RANGES(compose(reply({{1, 4294967295u}}), 1, true, 50, st), {{1, 50}});    // empty queue: the whole issued span, no more
    CHECK_RANGES(compose(reply({{60, 70}}), 1, true, 50, st), {});                    // wholly above anything issued
    CHECK_RANGES(compose(reply({{50, 70}}), 1, true, 50, st), {{50, 50}});
    CHECK_RANGES(compose(reply({{1, 4294967295u}}), 1, true, 0, st), {});             // nothing issued yet
    CHECK_RANGES(compose(reply({{0, 3}}), 1, true, 5, st), {{1, 3}});                 // a range starting at 0 is clipped to 1
    CHECK_RANGES(compose(reply({{4294967290u, 4294967295u}}), 1, true, 4294967295u, st), {{4294967290u, 4294967295u}});
    CHECK_RANGES(compose(reply({}, 4294967295LL), 1, true, 4294967295u, st), {{4294967295u, 4294967295u}});
    CHECK_RANGES(compose(reply({}, 4294967295LL), 1, true, 7, st), {});
    // with records on flash the absurd range still stops at highestIssued
    addAll({3, 4});
    CHECK_RANGES(compose(reply({{1, 4294967295u}}), 3, false, 9, st), {{1, 2}, {5, 9}}); }

  beginCase("lost_ranges_sorted_and_merged");
  { fresh();
    addAll({5, 10});
    LostState st = {};
    CHECK_RANGES(compose(reply({{6, 9}, {1, 4}}), 5, false, 10, st), {{1, 4}, {6, 9}});          // sorted
    CHECK_RANGES(compose(reply({{1, 4}, {2, 6}}), 5, false, 10, st), {{1, 4}, {6, 6}});         // overlap merged; 5 is held, 6 is not
    CHECK_RANGES(compose(reply({{1, 3}, {2, 4}}), 5, false, 10, st), {{1, 4}});
    CHECK_RANGES(compose(reply({{1, 4}, {1, 4}}), 5, false, 10, st), {{1, 4}});                 // duplicate
    CHECK_RANGES(compose(reply({{6, 9}, {8, 9}}, 1), 5, false, 10, st), {{1, 4}, {6, 9}}); }

  beginCase("body_never_truncated");
  { std::string arr = "[{\"seq\":1},{\"seq\":2}]";
    Ranges one = {{3, 4}};
    std::string want = "{\"device_id\":\"TEST-BOX-1\",\"readings\":" + arr + ",\"lost\":[[3,4]]}";
    CHECK_STR(bodyOf("TEST-BOX-1", arr, one), want);
    // every cap below the size needed refuses and writes no partial body; the exact size fits
    for (size_t cap = 0; cap <= want.size() + 1; cap++) {
      std::vector<char> out(cap + 8, 'Z');
      uint32_t l[1][2] = {{3, 4}};
      size_t n = buildBatchBody("TEST-BOX-1", arr.c_str(), arr.size(), l, 1, out.data(), cap);
      if (cap < want.size() + 1) { CHECK(n == 0); }
      else { CHECK(n == want.size() && std::string(out.data(), n) == want && out[n] == 0); }
      for (size_t i = cap; i < out.size(); i++) CHECK(out[i] == 'Z');          // never past cap
    }
    // plain array: copied as is, same rule
    for (size_t cap = 0; cap <= arr.size() + 1; cap++) {
      std::vector<char> out(cap + 8, 'Z');
      size_t n = buildBatchBody("TEST-BOX-1", arr.c_str(), arr.size(), nullptr, 0, out.data(), cap);
      if (cap < arr.size() + 1) CHECK(n == 0); else CHECK(n == arr.size() && std::string(out.data(), n) == arr);
      for (size_t i = cap; i < out.size(); i++) CHECK(out[i] == 'Z');
    }
    // worst case: the largest batch, a 32-character id, 8 ranges of uint32 extremes: BATCH_BODY_CAP holds it
    std::string big = "[" + std::string(Q_BATCH_MAX_BYTES - 2, 'x') + "]";
    std::string id(32, 'D');
    uint32_t l[8][2];
    for (int i = 0; i < 8; i++) { l[i][0] = 4294967286u + i; l[i][1] = 4294967295u; }
    l[0][0] = 1;
    std::vector<char> out(BATCH_BODY_CAP);
    size_t n = buildBatchBody(id.c_str(), big.c_str(), big.size(), l, 8, out.data(), out.size());
    CHECK(n > big.size() && n + 1 <= BATCH_BODY_CAP && strlen(out.data()) == n);
    printf("  worst case body %zu of BATCH_BODY_CAP %zu\n", n, (size_t)BATCH_BODY_CAP); }

  beginCase("body_rejects_bad_input");
  { char out[256];
    uint32_t ok[1][2] = {{1, 2}}, zero[1][2] = {{0, 2}}, inv[1][2] = {{5, 4}}, nine[9][2];
    for (int i = 0; i < 9; i++) { nine[i][0] = nine[i][1] = i + 1; }
    CHECK(buildBatchBody("A", "[]", 2, ok, 1, out, sizeof out) > 0);
    CHECK(buildBatchBody("A", "[]", 2, zero, 1, out, sizeof out) == 0);       // 1 <= a
    CHECK(buildBatchBody("A", "[]", 2, inv, 1, out, sizeof out) == 0);        // a <= b
    CHECK(buildBatchBody("A", "[]", 2, nine, 9, out, sizeof out) == 0);       // at most 8
    CHECK(buildBatchBody("A", "[]", 2, nine, 8, out, sizeof out) > 0);
    CHECK(buildBatchBody("A", "[]", 2, ok, -1, out, sizeof out) == 0);
    CHECK(buildBatchBody("A", "[]", 2, nullptr, 1, out, sizeof out) == 0);
    CHECK(buildBatchBody("A\"B", "[]", 2, ok, 1, out, sizeof out) == 0);       // the id is written into JSON: no quote, backslash or control char
    CHECK(buildBatchBody("A\\B", "[]", 2, ok, 1, out, sizeof out) == 0);
    CHECK(buildBatchBody("A\nB", "[]", 2, ok, 1, out, sizeof out) == 0);
    CHECK(buildBatchBody("", "[]", 2, ok, 1, out, sizeof out) == 0 && buildBatchBody(nullptr, "[]", 2, ok, 1, out, sizeof out) == 0);
    CHECK(buildBatchBody(std::string(33, 'D').c_str(), "[]", 2, ok, 1, out, sizeof out) == 0);   // longer than 32
    CHECK(buildBatchBody(std::string(32, 'D').c_str(), "[]", 2, ok, 1, out, sizeof out) > 0);
    CHECK(buildBatchBody("A", "{}", 2, ok, 1, out, sizeof out) == 0 && buildBatchBody("A", "[", 1, ok, 1, out, sizeof out) == 0 && buildBatchBody("A", nullptr, 0, ok, 1, out, sizeof out) == 0);
    CHECK(buildBatchBody("A", "[]", 2, ok, 1, nullptr, 100) == 0); }

  beginCase("lost_state_transitions");
  { LostState st = {};
    uint32_t d[2][2] = {{1, 3}, {7, 7}}, d2[1][2] = {{9, 9}};
    lostOnReply(st, ReplyClass::Ok, d, 2, 0);
    CHECK(!st.skipNext && st.errors == 0);
    for (ReplyClass c : {ReplyClass::ClockSkew, ReplyClass::AuthFail, ReplyClass::Retry}) {
      lostOnReply(st, c, d, 2, 0);
      CHECK(!st.skipNext && st.errors == 0);                                  // only a LostRejected counts
    }
    lostOnReply(st, ReplyClass::LostRejected, d, 2, 0);
    CHECK(st.skipNext && st.errors == 1);
    uint32_t h1 = st.rejectedHash;
    lostOnReply(st, ReplyClass::Ok, d, 0, 0);
    CHECK(!st.skipNext);
    lostOnReply(st, ReplyClass::LostRejected, d2, 1, 0);                         // a different declaration rejected later
    CHECK(st.errors == 2 && st.skipNext && st.rejectedHash != h1);
    // the same pairs in the same order hash the same; a different one does not
    LostState a = {}, b = {};
    uint32_t x[2][2] = {{1, 3}, {7, 7}}, y[2][2] = {{1, 3}, {7, 8}};
    lostOnReply(a, ReplyClass::LostRejected, d, 2, 0); lostOnReply(b, ReplyClass::LostRejected, x, 2, 0);
    CHECK(a.rejectedHash == b.rejectedHash);
    lostOnReply(b, ReplyClass::LostRejected, y, 2, 0);
    CHECK(a.rejectedHash != b.rejectedHash); }

  beginCase("lost_with_real_batch");
  { fresh();
    LostState st = {};
    // 1..3 acked, 4..5 dropped on the box, 6..14 held and unacked; the Pi lists 4..5 missing
    for (uint32_t s = 6; s <= 14; s++) add(s);
    uint32_t first = 0, last = 0;
    std::vector<char> buf(BATCH_ARRAY_CAP), body(BATCH_BODY_CAP);
    int cnt = queueBuildBatch(buf.data(), buf.size(), 12, &first, &last);
    CHECK(cnt == 9 && first == 6 && last == 14);
    uint32_t out[8][2];
    int n = lostCompose(reply({{4, 5}}), first, false, last, out, st);
    CHECK(n == 1 && out[0][0] == 4 && out[0][1] == 5);
    size_t len = buildBatchBody("TEST-BOX-1", buf.data(), strlen(buf.data()), out, n, body.data(), body.size());
    CHECK(len > 0);
    std::string bs(body.data(), len);
    CHECK(bs.find("{\"device_id\":\"TEST-BOX-1\",\"readings\":[{\"seq\":6,") == 0);
    CHECK(bs.size() > 4 && bs.compare(bs.size() - 18, 18, "}],\"lost\":[[4,5]]}") == 0);
    // without a declaration the body is the queue's array, byte for byte
    CHECK(buildBatchBody("TEST-BOX-1", buf.data(), strlen(buf.data()), nullptr, 0, body.data(), body.size()) == strlen(buf.data()) && strcmp(body.data(), buf.data()) == 0); }

  beginCase("lost_rejected_retried_once_after_high_water_passes");
  { fresh();
    addAll({20, 21});
    LostState st = {};
    Reply r = reply({{10, 12}});
    uint32_t out[8][2];
    int n = lostCompose(r, 20, false, 21, out, st);
    CHECK(n == 1 && out[0][0] == 10 && out[0][1] == 12);
    lostOnReply(st, ReplyClass::LostRejected, out, n, 21);
    CHECK(st.rejectedMaxB == 12 && st.skipNext && st.errors == 1);
    lostOnReply(st, ReplyClass::Ok, nullptr, 0, 11);                            // Ok below b: the server has not passed it
    CHECK(!st.skipNext && st.rejectedHash != 0);
    CHECK(lostCompose(r, 20, false, 21, out, st) == 0 && st.suppressed == 1);   // still held back
    lostOnReply(st, ReplyClass::Ok, nullptr, 0, 12);                            // last >= b: tried once more
    CHECK(st.rejectedHash == 0);
    n = lostCompose(r, 20, false, 21, out, st);
    CHECK(n == 1 && out[0][0] == 10 && out[0][1] == 12);
    lostOnReply(st, ReplyClass::LostRejected, out, n, 21);                      // refused again: suppressed again
    CHECK(st.errors == 2 && st.skipNext && st.rejectedHash != 0);
    lostOnReply(st, ReplyClass::Ok, nullptr, 0, 11);
    CHECK(lostCompose(r, 20, false, 21, out, st) == 0);
    lostOnReply(st, ReplyClass::Ok, nullptr, 0, 40);
    CHECK(lostCompose(r, 20, false, 21, out, st) == 1);                         // once per change of server state
    // after the retry is allowed, further Ok replies change nothing: only a new 400 re-arms the hold
    lostOnReply(st, ReplyClass::Ok, out, 1, 21);
    CHECK(lostCompose(r, 20, false, 21, out, st) == 1); }

  beginCase("batch_array_cap_worst_case");
  { fresh();
    // fill a batch to the byte limit with large records, then wrap it with the worst declaration
    std::string pad(Q_MAX_JSON - 40, 'p');
    for (uint32_t s = 100; s < 104; s++) {
      std::string j = "{\"seq\":" + std::to_string(s) + ",\"x\":\"" + pad + "\"}";
      CHECK(queueAppend(j.c_str(), s));
    }
    std::vector<char> arr(BATCH_ARRAY_CAP), body(BATCH_BODY_CAP);
    uint32_t first = 0, last = 0;
    int cnt = queueBuildBatch(arr.data(), arr.size(), 12, &first, &last);
    CHECK(cnt >= 1 && strlen(arr.data()) <= Q_BATCH_MAX_BYTES);
    uint32_t l[8][2];
    for (int i = 0; i < 8; i++) { l[i][0] = 4294967286u + i; l[i][1] = 4294967295u; }
    l[0][0] = 1;
    std::string id(32, 'D');
    CHECK(buildBatchBody(id.c_str(), arr.data(), strlen(arr.data()), l, 8, body.data(), body.size()) > 0);
    // an exactly full array (Q_BATCH_MAX_BYTES characters) still fits
    std::string full = "[" + std::string(Q_BATCH_MAX_BYTES - 2, 'x') + "]";
    CHECK(buildBatchBody(id.c_str(), full.c_str(), full.size(), l, 8, body.data(), body.size()) > 0);
    printf("  array cap %zu, wrapper max %zu, body cap %zu\n", (size_t)BATCH_ARRAY_CAP, (size_t)BATCH_WRAPPER_MAX, (size_t)BATCH_BODY_CAP); }

  if (getenv("LOSTTEST_CANARY")) { beginCase("canary: must fail"); CHECK(1 == 2); }
  printf("\n%d checks passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
