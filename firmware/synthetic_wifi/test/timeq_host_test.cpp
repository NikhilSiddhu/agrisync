/*
 * Host test for src/timeq.h: time quality (tq), time source (ts_src) and the
 * monotonic sampled_at of one boot.
 *
 *   firmware/synthetic_wifi/test/run_all.sh timeq
 *
 * Cases: clock_step_back_flagged, prefer_cntp_over_nitz, holdover_after_24h,
 * date_header_sets_time_when_none, below_floor_refused, clock_skew_drops_to_none,
 * clock_runs_on_uptime, ota_needs_network_time_this_boot, send_ts_only_when_synced,
 * names_match_contract.
 */
#include <cstdio>
#include <cstring>

#include "timeq.h"

static int g_pass = 0, g_fail = 0;
static const char *g_case = "";
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #c); } } while (0)
static void beginCase(const char *n) { g_case = n; printf("== %s\n", n); }

static const int64_t T0 = 1800000000;   // a 2027 epoch
static const uint64_t H = 3600000ULL;   // one hour of uptime, ms

int main() {
  beginCase("clock_step_back_flagged");
  {
    // NITZ lands 8 h ahead, readings are taken, then CNTP lands with the true time.
    TimeQ q;
    CHECK(timeOffer(q, T0 + 8 * 3600, TS_NITZ, tqNow(q, 0), 0));
    int64_t a = monotonicSampledAt(q, tqNow(q, 60000));
    CHECK(a == T0 + 8 * 3600 + 60);
    CHECK(strcmp(tqName(q, tqNow(q, 60000)), "synced") == 0);
    CHECK(timeOffer(q, T0 + 120, TS_CNTP, tqNow(q, 120000), 120000));   // better source wins
    int64_t now = tqNow(q, 180000);
    CHECK(now == T0 + 180);
    int64_t b = monotonicSampledAt(q, now);
    CHECK(b == a);                                        // never earlier within a boot
    CHECK(q.stepped);
    CHECK(strcmp(tqName(q, now), "stepped") == 0);
    // once the true clock passes the last stamp the flag clears
    now = tqNow(q, 180000 + 9 * H);
    CHECK(monotonicSampledAt(q, now) == now);
    CHECK(!q.stepped);
    CHECK(strcmp(tqName(q, now), "synced") == 0);
  }

  beginCase("prefer_cntp_over_nitz");
  {
    TimeQ q;
    CHECK(timeOffer(q, T0, TS_CNTP, 0, 0));
    CHECK(!timeOffer(q, T0 + 500, TS_NITZ, tqNow(q, 1000), 1000));   // worse source, fresh cntp
    CHECK(!timeOffer(q, T0 + 500, TS_DATE, tqNow(q, 1000), 1000));
    CHECK(q.src == TS_CNTP && q.lastSetEpoch == T0);
    CHECK(timeOffer(q, T0 + 2, TS_CNTP, tqNow(q, 2000), 2000));     // the same source refreshes
    CHECK(q.lastSetEpoch == T0 + 2);
    // a cntp time older than 24 h: a worse source may refresh it
    uint64_t up = 2000 + 24 * H;
    CHECK(timeOffer(q, tqNow(q, up) + 3, TS_NITZ, tqNow(q, up), up));
    CHECK(q.src == TS_NITZ);
    // nitz then cntp: cntp is taken at once
    TimeQ r;
    CHECK(timeOffer(r, T0, TS_NITZ, 0, 0));
    CHECK(timeOffer(r, T0 + 7, TS_CNTP, tqNow(r, 5000), 5000));
    CHECK(r.src == TS_CNTP);
    CHECK(strcmp(tsSrcName(r), "cntp") == 0);
    // nitz beats date
    TimeQ s;
    CHECK(timeOffer(s, T0, TS_DATE, 0, 0));
    CHECK(timeOffer(s, T0 + 1, TS_NITZ, tqNow(s, 1000), 1000));
    CHECK(!timeOffer(s, T0 + 9, TS_DATE, tqNow(s, 2000), 2000));
    CHECK(s.src == TS_NITZ);
  }

  beginCase("holdover_after_24h");
  {
    TimeQ q;
    CHECK(strcmp(tqName(q, 0), "none") == 0);
    CHECK(timeOffer(q, T0, TS_CNTP, 0, 0));
    CHECK(strcmp(tqName(q, tqNow(q, 0)), "synced") == 0);
    CHECK(strcmp(tqName(q, tqNow(q, 24 * H - 1000)), "synced") == 0);
    CHECK(strcmp(tqName(q, tqNow(q, 24 * H)), "holdover") == 0);
    CHECK(strcmp(tqName(q, tqNow(q, 100 * 24 * H)), "holdover") == 0);   // ~110 days on one boot
    CHECK(tqNow(q, 100 * 24 * H) == T0 + 100 * 86400);
    CHECK(tqSyncAgeS(q, tqNow(q, 2 * H)) == 7200);
    TimeQ none;
    CHECK(tqSyncAgeS(none, 0) == TQ_NO_AGE);
  }

  beginCase("date_header_sets_time_when_none");
  {
    TimeQ q;
    CHECK(tqNow(q, 5000) == 0);
    CHECK(timeOffer(q, T0, TS_DATE, tqNow(q, 5000), 5000));
    CHECK(q.src == TS_DATE);
    CHECK(strcmp(tsSrcName(q), "date") == 0);
    CHECK(strcmp(tqName(q, tqNow(q, 6000)), "synced") == 0);
    CHECK(tqNow(q, 6000) == T0 + 1);
  }

  beginCase("below_floor_refused");
  {
    TimeQ q;
    CHECK(!timeOffer(q, 1700000000, TS_CNTP, 0, 0));   // must be > 1,700,000,000
    CHECK(!timeOffer(q, 0, TS_DATE, 0, 0));
    CHECK(!timeOffer(q, -5, TS_DATE, 0, 0));
    CHECK(!timeOffer(q, T0, TS_NONE, 0, 0));
    CHECK(!timeOffer(q, T0, 9, 0, 0));
    CHECK(q.src == TS_NONE);
    CHECK(timeOffer(q, 1700000001, TS_CNTP, 0, 0));
  }

  beginCase("clock_skew_drops_to_none");
  {
    TimeQ q;
    CHECK(timeOffer(q, T0, TS_CNTP, 0, 0));
    int64_t s1 = monotonicSampledAt(q, tqNow(q, 1000));
    timeDrop(q);                                          // 401 clock_skew
    CHECK(strcmp(tqName(q, tqNow(q, 2000)), "none") == 0);
    CHECK(tqNow(q, 2000) == 0);
    CHECK(tqSendTs(q, tqNow(q, 2000)) == 0);
    CHECK(monotonicSampledAt(q, tqNow(q, 2000)) == 0);    // no time: null, not a guess
    CHECK(timeOffer(q, T0 - 600, TS_DATE, tqNow(q, 3000), 3000));   // the next 2xx Date corrects it
    CHECK(monotonicSampledAt(q, tqNow(q, 3000)) == s1);   // still never earlier this boot
    CHECK(q.stepped);
  }

  beginCase("step_back_of_one_second");
  {
    // The smallest step back is still held and flagged; an equal stamp is not a step.
    TimeQ q;
    CHECK(timeOffer(q, T0, TS_CNTP, 0, 0));
    CHECK(monotonicSampledAt(q, T0 + 1000) == T0 + 1000);
    CHECK(!q.stepped);
    CHECK(monotonicSampledAt(q, T0 + 999) == T0 + 1000);
    CHECK(q.stepped);
    CHECK(q.lastSampled == T0 + 1000);
    CHECK(monotonicSampledAt(q, T0 + 1000) == T0 + 1000);
    CHECK(!q.stepped);
    CHECK(monotonicSampledAt(q, T0 + 1001) == T0 + 1001);
    CHECK(!q.stepped && q.lastSampled == T0 + 1001);
  }

  beginCase("reply_date_then_clock_skew_drop");
  {
    // PROTOCOL 1.7: a 401 clock_skew carries a Date; the box drops to tq=none and retries with
    // ts=0. Date first, then the drop: the 401's own Date must not leave the clock set.
    TimeQ q;
    CHECK(timeOffer(q, T0, TS_CNTP, 0, 0));
    CHECK(tqSendTs(q, tqNow(q, 1000)) == (uint32_t)(T0 + 1));
    tqOnReply(q, T0 + 1200, true, 2000);                  // 401 clock_skew, Date 20 min ahead
    CHECK(q.src == TS_NONE);
    CHECK(!tqNetKnown(q));
    CHECK(strcmp(tqName(q, tqNow(q, 2000)), "none") == 0);
    CHECK(tqSendTs(q, tqNow(q, 2000)) == 0);              // the retry goes with ts=0
    tqOnReply(q, T0 + 1202, false, 4000);                 // the retry's 2xx Date sets it again
    CHECK(q.src == TS_DATE && tqNetKnown(q));
    CHECK(tqNow(q, 5000) == T0 + 1203);
    CHECK(tqSendTs(q, tqNow(q, 5000)) == (uint32_t)(T0 + 1203));
    // no Date on a skew still drops; no Date and no skew changes nothing
    tqOnReply(q, 0, false, 6000);
    CHECK(q.src == TS_DATE);
    tqOnReply(q, 0, true, 6000);
    CHECK(q.src == TS_NONE);
  }

  beginCase("clock_runs_on_uptime");
  {
    TimeQ q;
    CHECK(timeOffer(q, T0, TS_NITZ, 0, 10 * H));
    CHECK(tqNow(q, 10 * H) == T0);
    CHECK(tqNow(q, 10 * H + 1999) == T0 + 1);
    CHECK(tqNow(q, 60ULL * 24 * H) == T0 + 60LL * 86400 - 10 * 3600);   // past the 49.7-day millis wrap
  }

  beginCase("ota_needs_network_time_this_boot");
  {
    // OTA GETs are signed with ts and the Pi enforces +-900 s, so only a CNTP sync
    // or a batch-reply Date header this boot opens otaStep; NITZ alone does not.
    TimeQ q;
    CHECK(!tqNetKnown(q));
    CHECK(timeOffer(q, T0, TS_NITZ, 0, 0));
    CHECK(!tqNetKnown(q));
    CHECK(!timeOffer(q, T0 + 1, TS_DATE, tqNow(q, 1000), 1000));   // refused (nitz is better)...
    CHECK(tqNetKnown(q));                                           // ...but the Pi's clock agreed
    timeDrop(q);                                                    // 401 clock_skew
    CHECK(!tqNetKnown(q));
    CHECK(timeOffer(q, T0 + 5, TS_CNTP, 0, 5000));
    CHECK(tqNetKnown(q));
    // a Date that disagrees with a fresh NITZ clock by more than the Pi's 900 s
    // window is refused and does not open OTA (the next post's 401 fixes the clock)
    TimeQ w;
    CHECK(timeOffer(w, T0, TS_NITZ, 0, 0));
    CHECK(!timeOffer(w, T0 + 2000, TS_DATE, tqNow(w, 1000), 1000));
    CHECK(!tqNetKnown(w));
    CHECK(!timeOffer(w, T0 + 900, TS_DATE, tqNow(w, 1000), 1000));
    CHECK(tqNetKnown(w));
  }

  beginCase("send_ts_only_when_synced");
  {
    TimeQ q;
    CHECK(tqSendTs(q, 0) == 0);
    CHECK(timeOffer(q, T0, TS_CNTP, 0, 0));
    CHECK(tqSendTs(q, tqNow(q, 1000)) == (uint32_t)(T0 + 1));
    CHECK(tqSynced(q, tqNow(q, 1000)));
    CHECK(tqSendTs(q, tqNow(q, 25 * H)) == 0);            // holdover: ts=0, no window at the Pi
    CHECK(!tqSynced(q, tqNow(q, 25 * H)));
    // stepped is a property of the reading; the clock itself is synced
    TimeQ r;
    CHECK(timeOffer(r, T0 + 3600, TS_NITZ, 0, 0));
    monotonicSampledAt(r, tqNow(r, 0));
    CHECK(timeOffer(r, T0, TS_CNTP, tqNow(r, 1000), 1000));
    monotonicSampledAt(r, tqNow(r, 1000));
    CHECK(r.stepped);
    CHECK(tqSendTs(r, tqNow(r, 1000)) == (uint32_t)T0);
  }

  beginCase("names_match_contract");
  {
    TimeQ q;
    CHECK(strcmp(tsSrcName(q), "none") == 0);
    const uint8_t srcs[] = {TS_CNTP, TS_NITZ, TS_DATE};
    const char *want[] = {"cntp", "nitz", "date"};
    for (int i = 0; i < 3; i++) {
      TimeQ t;
      timeOffer(t, T0, srcs[i], 0, 0);
      CHECK(strcmp(tsSrcName(t), want[i]) == 0);
    }
  }

  printf("\ntimeq: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
