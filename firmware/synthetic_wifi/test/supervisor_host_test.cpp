/*
 * Host test for src/supervisor.h: the pure supervisor core (SupCore).
 *
 *   firmware/synthetic_wifi/test/run_all.sh supervisor
 *
 * Cases: feeds_only_when_all_checked_in, never_checked_in_blocks_feed,
 * stale_checkin_blocks_feed, modem_cut_at_6h_once, modem_cut_repeats_each_6h,
 * restart_at_24h, ack_resets_timers, precedence_restart_over_cut_over_feed,
 * feed_follows_cut_on_next_tick, no_ack_ever_counts_from_boot,
 * liveness_across_millis_wrap, no_ack_49_days_across_wrap,
 * ack_slightly_in_future_is_not_a_restart.
 * SUPTEST_CANARY=1 adds one check that must fail.
 */
#include <cstdio>
#include <cstdlib>
#include <cstdint>

#include "supervisor.h"

static int g_pass = 0, g_fail = 0;
static const char *g_case = "";
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #c); } } while (0)
static void beginCase(const char *n) { g_case = n; printf("== %s\n", n); }

static const uint32_t MIN = 60000u, HOUR = 3600000u;

static void checkAll(SupCore &s, uint32_t now) { s.checkIn(T_SAMPLER, now); s.checkIn(T_COMMS, now); }

static void feeds_only_when_all_checked_in() {
  beginCase("feeds_only_when_all_checked_in");
  SupCore s; s.begin(1000);
  s.checkIn(T_SAMPLER, 2000);
  CHECK(s.tick(3000, 0) == SUP_NONE);        // comms never checked in
  s.checkIn(T_COMMS, 3500);
  CHECK(s.tick(4000, 0) == SUP_FEED_TPL);
}
static void never_checked_in_blocks_feed() {
  beginCase("never_checked_in_blocks_feed");
  SupCore s; s.begin(0);
  s.checkIn(T_SAMPLER, 10);
  for (uint32_t t = 1000; t < 5 * HOUR; t += 10 * MIN) {
    s.checkIn(T_SAMPLER, t);
    if (s.tick(t, t) == SUP_FEED_TPL) { CHECK(false); return; }
  }
  CHECK(true);
}
static void stale_checkin_blocks_feed() {
  beginCase("stale_checkin_blocks_feed");
  SupCore s; s.begin(0);
  checkAll(s, 1000);
  CHECK(s.tick(1000 + 120000, 0) == SUP_FEED_TPL);        // exactly 120 s: still fresh
  CHECK(s.tick(1000 + 120001, 0) == SUP_NONE);            // 120.001 s: stale
  s.checkIn(T_SAMPLER, 1000 + 120001);
  CHECK(s.tick(1000 + 120002, 0) == SUP_NONE);            // comms still stale
}
static void modem_cut_at_6h_once() {
  beginCase("modem_cut_at_6h_once");
  SupCore s; s.begin(0);
  uint32_t ack = 5000;
  s.checkIn(T_SAMPLER, ack); s.checkIn(T_COMMS, ack);
  checkAll(s, ack + 6 * HOUR - 1);
  CHECK(s.tick(ack + 6 * HOUR - 1, ack) == SUP_FEED_TPL);
  checkAll(s, ack + 6 * HOUR);
  CHECK(s.tick(ack + 6 * HOUR, ack) == SUP_MODEM_POWERCUT);
  checkAll(s, ack + 6 * HOUR + MIN);
  CHECK(s.tick(ack + 6 * HOUR + MIN, ack) != SUP_MODEM_POWERCUT);   // once per window
}
static void modem_cut_repeats_each_6h() {
  beginCase("modem_cut_repeats_each_6h");
  SupCore s; s.begin(0);
  uint32_t ack = 1000; int cuts = 0; bool restart = false; uint32_t cutAt[4] = {0};
  for (uint32_t t = ack; (uint32_t)(t - ack) <= 25 * HOUR; t += MIN) {
    checkAll(s, t);
    SupAction a = s.tick(t, ack);
    if (a == SUP_MODEM_POWERCUT) { if (cuts < 4) cutAt[cuts] = t - ack; cuts++; }
    if (a == SUP_RESTART) { restart = true; CHECK(t - ack == 24 * HOUR); break; }
  }
  CHECK(cuts == 3);
  CHECK(cutAt[0] == 6 * HOUR && cutAt[1] == 12 * HOUR && cutAt[2] == 18 * HOUR);
  CHECK(restart);
}
static void restart_at_24h() {
  beginCase("restart_at_24h");
  SupCore s; s.begin(0);
  uint32_t ack = 777;
  checkAll(s, ack + 24 * HOUR - 1);
  CHECK(s.tick(ack + 24 * HOUR - 1, ack) != SUP_RESTART);
  CHECK(s.tick(ack + 24 * HOUR, ack) == SUP_RESTART);     // even with stale check-ins
}
static void ack_resets_timers() {
  beginCase("ack_resets_timers");
  SupCore s; s.begin(0);
  uint32_t ack = 100;
  checkAll(s, ack + 6 * HOUR);
  CHECK(s.tick(ack + 6 * HOUR, ack) == SUP_MODEM_POWERCUT);
  uint32_t ack2 = ack + 7 * HOUR;                         // new ack
  checkAll(s, ack2 + 6 * HOUR - 1);
  CHECK(s.tick(ack2 + 6 * HOUR - 1, ack2) == SUP_FEED_TPL);
  checkAll(s, ack2 + 6 * HOUR);
  CHECK(s.tick(ack2 + 6 * HOUR, ack2) == SUP_MODEM_POWERCUT);   // fresh cut in new window
  uint32_t ack3 = ack2 + 20 * HOUR;
  checkAll(s, ack3 + 24 * HOUR - 1);
  CHECK(s.tick(ack3 + 24 * HOUR - 1, ack3) != SUP_RESTART);
}
static void cut_rearms_after_ack_close_to_cut() {
  beginCase("cut_rearms_after_ack_close_to_cut");
  SupCore s; s.begin(0);
  checkAll(s, 6 * HOUR);
  CHECK(s.tick(6 * HOUR, 0) == SUP_MODEM_POWERCUT);
  uint32_t ack2 = 6 * HOUR + MIN;                         // ack right after the cut
  checkAll(s, ack2 + 6 * HOUR - 1);
  CHECK(s.tick(ack2 + 6 * HOUR - 1, ack2) == SUP_FEED_TPL);
  checkAll(s, ack2 + 6 * HOUR);
  CHECK(s.tick(ack2 + 6 * HOUR, ack2) == SUP_MODEM_POWERCUT);
}
static void precedence_restart_over_cut_over_feed() {
  beginCase("precedence_restart_over_cut_over_feed");
  SupCore s; s.begin(0);
  checkAll(s, 24 * HOUR);                                 // feed due AND cut due AND restart due
  CHECK(s.tick(24 * HOUR, 0) == SUP_RESTART);
  SupCore c; c.begin(0);
  checkAll(c, 6 * HOUR + 1);
  CHECK(c.tick(6 * HOUR + 1, 0) == SUP_MODEM_POWERCUT);   // feed also due, cut wins
}
static void feed_follows_cut_on_next_tick() {
  beginCase("feed_follows_cut_on_next_tick");
  SupCore s; s.begin(0);
  checkAll(s, 6 * HOUR);
  CHECK(s.tick(6 * HOUR, 0) == SUP_MODEM_POWERCUT);
  CHECK(s.tick(6 * HOUR + 1, 0) == SUP_FEED_TPL);
}
static void no_ack_ever_counts_from_boot() {
  beginCase("no_ack_ever_counts_from_boot");
  SupCore s; s.begin(50000);                              // booted at 50 s, lastAckMs stays 0
  checkAll(s, 50000 + 6 * HOUR - 1);
  CHECK(s.tick(50000 + 6 * HOUR - 1, 0) == SUP_FEED_TPL);
  checkAll(s, 50000 + 6 * HOUR);
  CHECK(s.tick(50000 + 6 * HOUR, 0) == SUP_MODEM_POWERCUT);
  CHECK(s.tick(50000 + 24 * HOUR, 0) == SUP_RESTART);
}
static void liveness_across_millis_wrap() {
  beginCase("liveness_across_millis_wrap");
  SupCore s; s.begin(0xFFFFFFFFu - 2 * HOUR);
  uint32_t ack = 0xFFFFFFFFu - 60000;                     // ack 1 min before the wrap
  uint32_t t = ack;
  bool bad = false; int cuts = 0; bool restart = false;
  for (int i = 0; i < 6 * 60 - 2; i++) {                  // up to just under 6 h after the ack
    t += MIN; checkAll(s, t);
    SupAction a = s.tick(t, ack);
    if (a == SUP_MODEM_POWERCUT || a == SUP_RESTART) bad = true;
  }
  CHECK(!bad);                                            // crossed the wrap: no false action
  CHECK(t < ack);                                         // we really did wrap
  for (int i = 0; i < 3; i++) {                           // now reach 6 h
    t += MIN; checkAll(s, t);
    SupAction a = s.tick(t, ack);
    if (a == SUP_MODEM_POWERCUT) cuts++;
    if (a == SUP_RESTART) restart = true;
  }
  CHECK(cuts == 1 && !restart);
  // an ack stamped after the wrap resets cleanly
  uint32_t ack2 = t;
  checkAll(s, ack2 + 1000);
  CHECK(s.tick(ack2 + 1000, ack2) == SUP_FEED_TPL);
}
static void no_ack_49_days_across_wrap() {
  beginCase("no_ack_49_days_across_wrap");
  // Healthy box, acks every 15 min for 50 days (crossing the 49.7 d wrap).
  SupCore s; s.begin(0);
  uint32_t ack = 0, t = 0; bool bad = false; uint64_t steps = 50ull * 24 * 60;
  for (uint64_t i = 1; i <= steps; i++) {
    t += MIN; checkAll(s, t);
    if (i % 15 == 0) ack = t;
    SupAction a = s.tick(t, ack);
    if (a == SUP_MODEM_POWERCUT || a == SUP_RESTART) bad = true;
  }
  CHECK(!bad);
  CHECK(t < 24 * HOUR);                             // wrapped
  // Then 25 h with no ack: cuts at 6/12/18, restart at 24 h.
  int cuts = 0; bool restart = false; uint32_t since = 0;
  for (; since < 25 * 60 && !restart; ) {
    t += MIN; since++; checkAll(s, t);
    SupAction a = s.tick(t, ack);
    if (a == SUP_MODEM_POWERCUT) cuts++;
    if (a == SUP_RESTART) restart = true;
  }
  CHECK(cuts == 3 && restart);
  // And a box that has gone 49+ days with NO ack ever is not stuck: restart fires.
  SupCore n; n.begin(1000);
  uint32_t t2 = 1000 + 1193u * HOUR;                      // ~49.7 d since boot, no ack ever
  checkAll(n, t2);
  CHECK(n.tick(t2, 0) == SUP_RESTART);
}
static void ack_slightly_in_future_is_not_a_restart() {
  beginCase("ack_slightly_in_future_is_not_a_restart");
  SupCore s; s.begin(0);
  checkAll(s, 1000);
  // comms stamped the ack 5 ms after the supervisor sampled `now`.
  CHECK(s.tick(1000, 1005) == SUP_FEED_TPL);
  s.checkIn(T_SAMPLER, 1010);                             // check-in stamped after now
  CHECK(s.tick(1000, 1005) == SUP_FEED_TPL);
}

int main() {
  feeds_only_when_all_checked_in();
  never_checked_in_blocks_feed();
  stale_checkin_blocks_feed();
  modem_cut_at_6h_once();
  modem_cut_repeats_each_6h();
  restart_at_24h();
  ack_resets_timers();
  cut_rearms_after_ack_close_to_cut();
  precedence_restart_over_cut_over_feed();
  feed_follows_cut_on_next_tick();
  no_ack_ever_counts_from_boot();
  liveness_across_millis_wrap();
  no_ack_49_days_across_wrap();
  ack_slightly_in_future_is_not_a_restart();
  if (getenv("SUPTEST_CANARY")) { beginCase("canary"); CHECK(1 == 2); }
  printf("\nchecks passed: %d, failed: %d\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
