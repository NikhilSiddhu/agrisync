/*
 * Host test for src/health.h: sensor health state machine, recovery ladder,
 * plausibility, median of 3, rain-plate mapping, pulse debounce and the SHT
 * heater policy. health.h is pure (no Arduino includes).
 *
 *   firmware/synthetic_wifi/test/run_all.sh health
 *
 * Cases: bme_garbage_rejected, two_fails_to_suspect, recovery_walks_steps_in_order,
 * dead_after_powercycle_fail, recovers_to_ok_resets_steps, reprobe_absent_hourly,
 * rh_100_is_plausible, median3_rejects_one_spike, health_across_millis_wrap,
 * plausible_ranges_and_jump, health_names, absent_stays_absent_until_success,
 * rain_wet_mapping, pulse_debounce, pulse_across_millis_wrap,
 * sht_heater_trigger, sht_heater_flags_and_ago, sht_heater_across_millis_wrap.
 * HEALTH_CANARY=1 adds one check that must fail.
 */
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "health.h"

static int g_pass = 0, g_fail = 0;
static const char *g_case = "";
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #c); } } while (0)
static void beginCase(const char *n) { g_case = n; printf("== %s\n", n); }

static const uint32_t MIN = 60000UL;

static void bme_garbage_rejected() {
  beginCase("bme_garbage_rejected");
  CHECK(!plausible(K_TEMP, 179.32f, NAN, 0));
  CHECK(!plausible(K_PRESS, -147.0f, NAN, 0));
  CHECK(plausible(K_TEMP, 24.5f, NAN, 0));
  CHECK(plausible(K_PRESS, 1013.0f, NAN, 0));
  CHECK(!plausible(K_TEMP, NAN, NAN, 0));
  CHECK(!plausible(K_PRESS, INFINITY, NAN, 0));
}

static void two_fails_to_suspect() {
  beginCase("two_fails_to_suspect");
  Health h; healthOnResult(h, true, 1000);
  CHECK(h.st == S_OK);
  healthOnResult(h, false, 2000);
  CHECK(h.st == S_OK && h.fails == 1);
  RStep s = healthOnResult(h, false, 3000);
  CHECK(h.st == S_SUSPECT && h.fails == 2);
  CHECK(s == R_RECONFIG && h.step == R_RECONFIG);
}

static void recovery_walks_steps_in_order() {
  beginCase("recovery_walks_steps_in_order");
  Health h; healthOnResult(h, true, 0);
  healthOnResult(h, false, 1); 
  CHECK(healthOnResult(h, false, 2) == R_RECONFIG);
  CHECK(healthOnResult(h, false, 3) == R_SOFTRESET && h.st == S_RECOVERING);
  CHECK(healthOnResult(h, false, 4) == R_BUSCLEAR && h.st == S_RECOVERING);
  CHECK(healthOnResult(h, false, 5) == R_POWERCYCLE && h.st == S_RECOVERING);
}

static void dead_after_powercycle_fail() {
  beginCase("dead_after_powercycle_fail");
  Health h; healthOnResult(h, true, 0);
  for (int i = 0; i < 5; i++) healthOnResult(h, false, 10 + i);   // fail 5 hands out POWERCYCLE
  CHECK(h.step == R_POWERCYCLE && h.st == S_RECOVERING);
  RStep s = healthOnResult(h, false, 100);
  CHECK(h.st == S_DEAD && s == R_GIVEUP && h.step == R_GIVEUP);
  CHECK(healthOnResult(h, false, 200) == R_GIVEUP && h.st == S_DEAD);   // stays dead
}

static void recovers_to_ok_resets_steps() {
  beginCase("recovers_to_ok_resets_steps");
  Health h; healthOnResult(h, true, 0);
  for (int i = 0; i < 4; i++) healthOnResult(h, false, 10 + i);
  CHECK(h.st == S_RECOVERING && h.step == R_BUSCLEAR);
  healthOnResult(h, true, 500);
  CHECK(h.st == S_OK && h.fails == 0 && h.step == R_RECONFIG && h.lastGoodMs == 500);
  // a fresh failure run starts the ladder from the beginning
  healthOnResult(h, false, 600);
  CHECK(healthOnResult(h, false, 700) == R_RECONFIG);
  // a success at SUSPECT, and from DEAD, also returns to OK
  healthOnResult(h, true, 800); CHECK(h.st == S_OK);
  for (int i = 0; i < 6; i++) healthOnResult(h, false, 900 + i);
  CHECK(h.st == S_DEAD);
  healthOnResult(h, true, 2000);
  CHECK(h.st == S_OK && h.fails == 0 && h.step == R_RECONFIG);
}

static void reprobe_absent_hourly() {
  beginCase("reprobe_absent_hourly");
  Health h;                                  // never probed
  CHECK(healthShouldReprobe(h, 12345));
  healthOnResult(h, false, 1000);            // probe fails: stays absent
  CHECK(h.st == S_ABSENT);
  CHECK(!healthShouldReprobe(h, 1000 + 3600000UL - 1));
  CHECK(healthShouldReprobe(h, 1000 + 3600000UL));
  healthOnResult(h, false, 1000 + 3600000UL);
  CHECK(!healthShouldReprobe(h, 1000 + 3600000UL + 5 * MIN));
  Health ok; healthOnResult(ok, true, 0);
  CHECK(!healthShouldReprobe(ok, 7200000UL));          // OK sensors are read every sample, not reprobed
  Health d; healthOnResult(d, true, 0);
  for (int i = 0; i < 6; i++) healthOnResult(d, false, 100 + i);
  CHECK(d.st == S_DEAD);
  CHECK(!healthShouldReprobe(d, 105 + 3599999UL));
  CHECK(healthShouldReprobe(d, 105 + 3600000UL));
}

static void rh_100_is_plausible() {
  beginCase("rh_100_is_plausible");
  CHECK(plausible(K_RH, 100.0f, NAN, 0));
  CHECK(plausible(K_RH, 100.5f, NAN, 0));
  CHECK(plausible(K_RH, 0.0f, NAN, 0));
  CHECK(!plausible(K_RH, 100.6f, NAN, 0));
  CHECK(!plausible(K_RH, -0.1f, NAN, 0));
}

static void median3_rejects_one_spike() {
  beginCase("median3_rejects_one_spike");
  CHECK(median3(100, 4000, 102) == 102);
  CHECK(median3(5, 1, 3) == 3);
  CHECK(median3(7, 7, 7) == 7);
  CHECK(median3(1.0f, 9.0f, 2.0f) == 2.0f);
  CHECK(median3(2, 2, 900) == 2);
}

static void health_across_millis_wrap() {
  beginCase("health_across_millis_wrap");
  uint32_t t = 0xFFFFFFFFu - 60000u;
  Health h; healthOnResult(h, true, t);
  CHECK(h.lastGoodMs == t);
  uint32_t t2 = t + 2 * MIN;                   // wrapped past 0
  CHECK(t2 < t);
  healthOnResult(h, false, t2); healthOnResult(h, false, t2 + MIN);
  CHECK(h.st == S_SUSPECT);
  CHECK((uint32_t)(t2 + MIN - h.lastGoodMs) == 3 * MIN);   // time since good survives the wrap
  // jump check scales with dt computed across the wrap
  CHECK(plausible(K_TEMP, 30.0f, 20.0f, (uint32_t)(t2 - t) + 20 * MIN));   // 10 C in 22 min is ok
  CHECK(!plausible(K_TEMP, 30.0f, 20.0f, (uint32_t)(t2 - t)));             // 10 C in 2 min is not
  // hourly reprobe of an absent sensor, probe time just before the wrap
  Health a; healthOnResult(a, false, t);
  CHECK(!healthShouldReprobe(a, t + 3600000UL - 1));
  CHECK(healthShouldReprobe(a, t + 3600000UL));
  // dead sensor likewise
  Health d; healthOnResult(d, true, t);
  for (int i = 0; i < 6; i++) healthOnResult(d, false, t + 1000 * (i + 1));
  CHECK(d.st == S_DEAD);
  CHECK(!healthShouldReprobe(d, t + 6000 + 3599999UL));
  CHECK(healthShouldReprobe(d, t + 6000 + 3600000UL));
}

static void plausible_ranges_and_jump() {
  beginCase("plausible_ranges_and_jump");
  CHECK(plausible(K_TEMP, -20.0f, NAN, 0) && plausible(K_TEMP, 60.0f, NAN, 0));
  CHECK(!plausible(K_TEMP, -20.1f, NAN, 0) && !plausible(K_TEMP, 60.1f, NAN, 0));
  CHECK(!plausible(K_TEMP, 85.0f, NAN, 0) && !plausible(K_TEMP, -127.0f, NAN, 0));   // DS18B20 power-on / error
  // first reading (last NAN) is not jump-checked
  CHECK(plausible(K_TEMP, 55.0f, NAN, 0));
  // 5 C per 5 min, scaled linearly with dt, never tighter than 2 C
  CHECK(plausible(K_TEMP, 25.0f, 20.0f, 300000));
  CHECK(!plausible(K_TEMP, 25.1f, 20.0f, 300000));
  CHECK(plausible(K_TEMP, 35.0f, 20.0f, 900000));
  CHECK(!plausible(K_TEMP, 35.1f, 20.0f, 900000));
  CHECK(plausible(K_TEMP, 22.0f, 20.0f, 1000));
  CHECK(!plausible(K_TEMP, 22.1f, 20.0f, 1000));
  CHECK(plausible(K_TEMP, 15.0f, 20.0f, 300000));
  CHECK(!plausible(K_TEMP, 14.9f, 20.0f, 300000));
  // other kinds have no jump rule
  CHECK(plausible(K_RH, 20.0f, 95.0f, 1000));
  CHECK(plausible(K_PRESS, 850.0f, NAN, 0) && plausible(K_PRESS, 1100.0f, NAN, 0));
  CHECK(!plausible(K_PRESS, 849.9f, NAN, 0) && !plausible(K_PRESS, 1100.1f, NAN, 0));
  CHECK(plausible(K_SKY, -60.0f, NAN, 0) && plausible(K_SKY, 60.0f, NAN, 0));
  CHECK(!plausible(K_SKY, -60.1f, NAN, 0) && !plausible(K_SKY, 60.1f, NAN, 0));
  CHECK(plausible(K_MV, 0.0f, NAN, 0) && plausible(K_MV, 4096.0f, NAN, 0));
  CHECK(!plausible(K_MV, -0.5f, NAN, 0) && !plausible(K_MV, 4096.5f, NAN, 0));
}

static void health_names() {
  beginCase("health_names");
  CHECK(!strcmp(healthName(S_ABSENT), "absent"));
  CHECK(!strcmp(healthName(S_OK), "ok"));
  CHECK(!strcmp(healthName(S_SUSPECT), "suspect"));
  CHECK(!strcmp(healthName(S_RECOVERING), "recovering"));
  CHECK(!strcmp(healthName(S_DEAD), "dead"));
}

static void absent_stays_absent_until_success() {
  beginCase("absent_stays_absent_until_success");
  Health h;
  CHECK(h.st == S_ABSENT);
  for (int i = 0; i < 10; i++) healthOnResult(h, false, 100 * i);
  CHECK(h.st == S_ABSENT && h.fails == 0);
  healthOnResult(h, true, 5000);
  CHECK(h.st == S_OK);
}

static void rain_wet_mapping() {
  beginCase("rain_wet_mapping");
  int dry[4] = {RAIN_DRY_RAW, RAIN_DRY_RAW, RAIN_DRY_RAW, RAIN_DRY_RAW};
  int wet[4] = {RAIN_WET_RAW, RAIN_WET_RAW, RAIN_WET_RAW, RAIN_WET_RAW};
  int mid[4] = {(RAIN_DRY_RAW + RAIN_WET_RAW) / 2, (RAIN_DRY_RAW + RAIN_WET_RAW) / 2,
                (RAIN_DRY_RAW + RAIN_WET_RAW) / 2, (RAIN_DRY_RAW + RAIN_WET_RAW) / 2};
  CHECK(rainWetFromRaw(dry) == 0.0f);
  CHECK(rainWetFromRaw(wet) == 1.0f);
  CHECK(fabsf(rainWetFromRaw(mid) - 0.5f) < 0.01f);
  int sat[4] = {4095, 4095, 4095, 4095}, zero[4] = {0, 0, 0, 0};
  CHECK(rainWetFromRaw(sat) == 0.0f);      // clamped
  CHECK(rainWetFromRaw(zero) == 1.0f);
  int mixed[4] = {RAIN_DRY_RAW, RAIN_DRY_RAW, RAIN_WET_RAW, RAIN_WET_RAW};
  CHECK(fabsf(rainWetFromRaw(mixed) - 0.5f) < 0.01f);   // mean of the 4
  int bad[4] = {RAIN_DRY_RAW, -1, RAIN_DRY_RAW, RAIN_DRY_RAW};
  CHECK(std::isnan(rainWetFromRaw(bad)));
  int bad2[4] = {RAIN_DRY_RAW, 4096, RAIN_DRY_RAW, RAIN_DRY_RAW};
  CHECK(std::isnan(rainWetFromRaw(bad2)));
}

static void pulse_debounce() {
  beginCase("pulse_debounce");
  PulseCounter p;
  CHECK(p.value() == HEALTH_NO_INT);               // null until the first tip
  p.onEdge(0);                                         // a first tip at millis()==0 still counts
  CHECK(p.value() == 1);
  p.onEdge(100);  CHECK(p.value() == 1);               // bounce
  p.onEdge(199);  CHECK(p.value() == 1);
  p.onEdge(200);  CHECK(p.value() == 2);               // exactly 200 ms after the tip at 0 counts
  p.onEdge(399);  CHECK(p.value() == 2);               // measured from the last COUNTED tip
  p.onEdge(400);  CHECK(p.value() == 3);
  p.onEdge(100000); CHECK(p.value() == 4);
}

static void pulse_across_millis_wrap() {
  beginCase("pulse_across_millis_wrap");
  PulseCounter p;
  uint32_t t = 0xFFFFFFFFu - 100u;
  p.onEdge(t);          CHECK(p.value() == 1);
  p.onEdge(t + 150);    CHECK(p.value() == 1);          // 150 ms later, wrapped past 0
  p.onEdge(t + 201);    CHECK(p.value() == 2);
}

static void sht_heater_trigger() {
  beginCase("sht_heater_trigger");
  ShtHeater s; uint32_t t = 1000;
  // RH >= 95 for 30 min -> pulse; checked every 5 min
  bool pulsed = false; int at = -1;
  for (int i = 0; i <= 8; i++) { if (s.update(96.0f, 95, 30, t + i * 5 * MIN)) { pulsed = true; at = i; break; } }
  CHECK(pulsed && at == 6);                              // 6 * 5 min = 30 min after the first high reading
  // not before 30 min
  ShtHeater b; CHECK(!b.update(95.0f, 95, 30, t)); CHECK(!b.update(95.0f, 95, 30, t + 30 * MIN - 1));
  CHECK(b.update(95.0f, 95, 30, t + 30 * MIN));          // >= hr counts (95 itself)
  // a dip below hr restarts the timer
  ShtHeater c; c.update(97.0f, 95, 30, t); c.update(94.9f, 95, 30, t + 20 * MIN);
  CHECK(!c.update(97.0f, 95, 30, t + 40 * MIN));
  CHECK(!c.update(97.0f, 95, 30, t + 69 * MIN));
  CHECK(c.update(97.0f, 95, 30, t + 70 * MIN));
  // a NaN (failed) reading restarts it as well
  ShtHeater n; n.update(97.0f, 95, 30, t); n.update(NAN, 95, 30, t + 20 * MIN);
  CHECK(!n.update(97.0f, 95, 30, t + 40 * MIN));
  // after a pulse, a second one needs another full hm of continuous high RH
  ShtHeater d; d.update(99.0f, 95, 10, t);
  CHECK(d.update(99.0f, 95, 10, t + 10 * MIN));
  CHECK(!d.update(99.0f, 95, 10, t + 15 * MIN));
  CHECK(!d.update(99.0f, 95, 10, t + 19 * MIN));
  CHECK(d.update(99.0f, 95, 10, t + 20 * MIN));
  // the settings' bounds are honoured: 120 min
  ShtHeater e; e.update(99.0f, 90, 120, t);
  CHECK(!e.update(99.0f, 90, 120, t + 119 * MIN));
  CHECK(e.update(99.0f, 90, 120, t + 120 * MIN));
}

static void sht_heater_flags_and_ago() {
  beginCase("sht_heater_flags_and_ago");
  ShtHeater s; uint32_t t = 5000;
  CHECK(s.sAgo(t) == HEALTH_NO_INT);                  // never pulsed: null
  CHECK(!s.heating(t));
  s.update(99.0f, 95, 10, t);
  CHECK(s.update(99.0f, 95, 10, t + 10 * MIN));
  uint32_t p = t + 10 * MIN;
  CHECK(s.sAgo(p) == 0 && s.heating(p));
  s.tick(p + 60000);
  CHECK(s.sAgo(p + 60000) == 60 && s.heating(p + 60000));
  s.tick(p + 119999);
  CHECK(s.heating(p + 119999));                          // still within 120 s
  s.tick(p + 120000);
  CHECK(!s.heating(p + 120000));                         // 120 s: no longer flagged
  CHECK(s.sAgo(p + 120000) == 120);
  s.tick(p + 3 * 3600000UL);
  CHECK(s.sAgo(p + 3 * 3600000UL) == 3 * 3600);
}

static void sht_heater_across_millis_wrap() {
  beginCase("sht_heater_across_millis_wrap");
  uint32_t t = 0xFFFFFFFFu - 60000u;
  ShtHeater s;
  bool fired = false; uint32_t pulseAt = 0;
  for (int i = 0; i < 12 && !fired; i++) { uint32_t now = t + i * 5 * MIN; if (s.update(98.0f, 95, 30, now)) { fired = true; pulseAt = now; } }
  CHECK(fired && pulseAt < t);                           // the pulse lands after the wrap
  CHECK(s.sAgo(pulseAt) == 0 && s.heating(pulseAt));
  s.tick(pulseAt + 90000);  CHECK(s.heating(pulseAt + 90000) && s.sAgo(pulseAt + 90000) == 90);
  s.tick(pulseAt + 150000); CHECK(!s.heating(pulseAt + 150000));
  // sht_heater_s_ago keeps counting through a SECOND wrap (49.7 days) as long as it is ticked
  uint32_t now = pulseAt; uint64_t total = 0;
  while (total < 60ULL * 86400 * 1000) { now += 30 * MIN; total += 30 * MIN; s.tick(now); }
  CHECK(s.sAgo(now) == (int32_t)(total / 1000));
}

int main() {
  bme_garbage_rejected();
  two_fails_to_suspect();
  recovery_walks_steps_in_order();
  dead_after_powercycle_fail();
  recovers_to_ok_resets_steps();
  reprobe_absent_hourly();
  rh_100_is_plausible();
  median3_rejects_one_spike();
  health_across_millis_wrap();
  plausible_ranges_and_jump();
  health_names();
  absent_stays_absent_until_success();
  rain_wet_mapping();
  pulse_debounce();
  pulse_across_millis_wrap();
  sht_heater_trigger();
  sht_heater_flags_and_ago();
  sht_heater_across_millis_wrap();
  if (getenv("HEALTH_CANARY")) { beginCase("canary"); CHECK(false); }
  printf("\nhealth_host_test: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
