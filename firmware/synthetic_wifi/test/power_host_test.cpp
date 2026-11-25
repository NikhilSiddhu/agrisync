/*
 * Host test for src/power.h: calibrated battery/panel mV, resting voltage,
 * staged load shedding with 200 mV hysteresis, and the floors.
 *
 *   firmware/synthetic_wifi/test/run_all.sh power
 *
 * Cases: state_drops_at_thresholds, hysteresis_200mv_up, tx_dips_ignored,
 * tx_exclusion_across_millis_wrap, resting_median, resting_no_data_holds,
 * unknown_resting_holds_state, effective_schedule_per_state,
 * floors_hold_whatever_settings, effective_never_more_aggressive,
 * cal_mv, cal_clamp, cal_two_points, cal_save_load, cal_garbled_loads_unity.
 */
#include <cstdio>
#include <cstring>

#include "arduino_shim.h"
#include "power.h"

static int g_pass = 0, g_fail = 0;
static const char *g_case = "";
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #c); } } while (0)
static void beginCase(const char *n) { g_case = n; printf("== %s\n", n); }

int main() {
  BoxSettings def;  // s1 12000, s2 11800, s3 11500

  beginCase("state_drops_at_thresholds");
  {
    // from state 0, each threshold at -1, 0, +1 mV. "<" means 12000 itself is still ok.
    CHECK(powerState(12001, 0, def) == 0);
    CHECK(powerState(12000, 0, def) == 0);
    CHECK(powerState(11999, 0, def) == 1);
    CHECK(powerState(11801, 0, def) == 1);
    CHECK(powerState(11800, 0, def) == 1);
    CHECK(powerState(11799, 0, def) == 2);
    CHECK(powerState(11501, 0, def) == 2);
    CHECK(powerState(11500, 0, def) == 2);
    CHECK(powerState(11499, 0, def) == 3);
    CHECK(powerState(9000, 0, def) == 3);
    CHECK(powerState(11499, 1, def) == 3);   // drops skip states
    CHECK(powerState(11799, 2, def) == 2);
  }

  beginCase("hysteresis_200mv_up");
  {
    CHECK(powerState(12199, 1, def) == 1);
    CHECK(powerState(12200, 1, def) == 0);
    CHECK(powerState(12201, 1, def) == 0);
    CHECK(powerState(11999, 2, def) == 2);   // leaving 2 needs 11800 + 200
    CHECK(powerState(12000, 2, def) == 1);   // 12000 < 12200: lands in 1, not 0
    CHECK(powerState(12199, 2, def) == 1);
    CHECK(powerState(12200, 2, def) == 0);   // far enough to leave both
    CHECK(powerState(11699, 3, def) == 3);
    CHECK(powerState(11700, 3, def) == 2);
    CHECK(powerState(11701, 3, def) == 2);
    CHECK(powerState(12000, 3, def) == 1);
    CHECK(powerState(12200, 3, def) == 0);
    CHECK(powerState(11700, 2, def) == 2);   // still below 11800+200
  }

  beginCase("unknown_resting_holds_state");
  {
    for (uint8_t s = 0; s < 4; s++) CHECK(powerState(0, s, def) == s);
  }

  beginCase("resting_median");
  {
    uint16_t a[5] = {12500, 12000, 12400, 12100, 12300};
    CHECK(restingMv(a, 5) == 12300);
    uint16_t b[4] = {12000, 12100, 12200, 12300};
    CHECK(restingMv(b, 4) == 12150);
    uint16_t c[1] = {12345};
    CHECK(restingMv(c, 1) == 12345);
    CHECK(restingMv(c, 0) == 0);
    uint16_t d[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    CHECK(restingMv(d, 10) == 5);            // (5+6)/2 rounded down
    uint16_t e[12] = {9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 60000, 60000};
    CHECK(restingMv(e, 12) == 9);            // only the first 10 count
  }

  beginCase("tx_dips_ignored");
  {
    RestRing r;
    // 10 s apart, modem transmitted at t=100000; readings within 60 s after sag to 10800.
    for (int i = 0; i < 10; i++) r.push(12400, 10000 + i * 5000, 0, false);
    CHECK(r.count() == 10 && r.resting() == 12400);
    uint32_t tx = 100000;
    r.push(10800, tx + 1, tx, true);
    r.push(10900, tx + 30000, tx, true);
    r.push(11000, tx + 59999, tx, true);
    CHECK(r.count() == 10 && r.resting() == 12400);   // all three dropped
    r.push(12350, tx + 60000, tx, true);              // exactly 60 s: kept
    CHECK(r.resting() == 12400);                      // median still 12400
    CHECK(r.count() == 10);
    // txSeen=false: lastTx value is meaningless (never happened)
    RestRing q;
    q.push(12000, 5, 0, false);
    CHECK(q.count() == 1 && q.resting() == 12000);
    // state is driven by resting, so a TX sag does not shed
    CHECK(powerState(r.resting(), 0, def) == 0);
  }

  beginCase("tx_exclusion_across_millis_wrap");
  {
    RestRing r;
    uint32_t tx = 0xFFFFFFFFu - 30000u;
    r.push(11000, tx + 59999u, tx, true);             // wrapped past 0, still < 60 s
    CHECK(r.count() == 0);
    r.push(12000, tx + 60000u, tx, true);
    CHECK(r.count() == 1 && r.resting() == 12000);
    r.push(11000, tx + 10u, tx, true);
    CHECK(r.count() == 1);
    uint32_t t0 = 0xFFFFFFFFu - 60000u, k = t0;       // sampling across the wrap, tx long ago
    for (int i = 0; i < 20; i++) { r.push(12500, k, t0 - 120000u, true); k += 10000u; }
    CHECK(r.count() == 10 && r.resting() == 12500);
  }

  beginCase("resting_no_data_holds");
  {
    RestRing r;
    CHECK(r.count() == 0 && r.resting() == 0);        // nothing yet: 0 = unknown
    r.push(12300, 0, 0, false);
    CHECK(r.resting() == 12300);
    r.push(9000, 1000, 0, true);                      // excluded; ring keeps what it has
    CHECK(r.resting() == 12300);
  }

  beginCase("effective_schedule_per_state");
  {
    BoxSettings in;                                   // i 300, u 900, 3 camera times
    BoxSettings e;
    powerApply(0, in, e);
    CHECK(e.interval_s == 300 && e.upload_s == 900 && e.cam_n == 3);
    CHECK(!powerModemOff(0));
    powerApply(1, in, e);
    CHECK(e.interval_s == 300 && e.upload_s == 3600 && e.cam_n == 0);
    CHECK(!powerModemOff(1));
    powerApply(2, in, e);
    CHECK(e.interval_s == 900 && e.upload_s == 10800 && e.cam_n == 0);
    CHECK(!powerModemOff(2));
    powerApply(3, in, e);
    CHECK(e.interval_s == 1800 && e.upload_s == POWER_UPLOAD_NEVER && e.cam_n == 0);
    CHECK(powerModemOff(3));
    // other fields pass through
    in.batch = 7; in.heat_rh = 92; in.seq = 42;
    powerApply(3, in, e);
    CHECK(e.batch == 7 && e.heat_rh == 92 && e.seq == 42);
  }

  beginCase("effective_never_more_aggressive");
  {
    BoxSettings in;
    in.interval_s = 1800; in.upload_s = 3600;         // already slower than states 1-2
    BoxSettings e;
    powerApply(1, in, e);
    CHECK(e.interval_s == 1800 && e.upload_s == 3600);
    powerApply(2, in, e);
    CHECK(e.interval_s == 1800 && e.upload_s == 10800);
    powerApply(3, in, e);
    CHECK(e.interval_s == 1800);
    in.interval_s = 1000;
    powerApply(2, in, e);
    CHECK(e.interval_s == 1000);                      // 1000 > 900 already
    in.interval_s = 899;
    powerApply(2, in, e);
    CHECK(e.interval_s == 900);
    in.interval_s = 60;
    powerApply(3, in, e);
    CHECK(e.interval_s == 1800);
  }

  beginCase("floors_hold_whatever_settings");
  {
    BoxSettings s;
    s.shed1_mv = 0; s.shed2_mv = 0; s.shed3_mv = 0;   // hostile / corrupted
    CHECK(powerState(11800, 0, s) == 0);              // s1 floor 11800
    CHECK(powerState(11799, 0, s) == 1);
    CHECK(powerState(11600, 0, s) == 1);              // s2 floor 11600: not yet state 2
    CHECK(powerState(11599, 0, s) == 2);
    CHECK(powerState(11300, 0, s) == 2);              // s3 floor 11300: not yet state 3
    CHECK(powerState(11299, 0, s) == 3);
    BoxSettings e;
    powerApply(1, s, e);
    CHECK(e.shed1_mv == 11800 && e.shed2_mv == 11600 && e.shed3_mv == 11300);
  }

  beginCase("implausible_readings_rejected");
  {
    RestRing r;
    r.push(0, 1000, 0, false);
    r.push(11000, 2000, 0, false);
    CHECK(r.count() == 1 && r.resting() == 11000);    // not (0+11000)/2
    RestRing z;
    for (int i = 0; i < 20; i++) z.push(0, 1000 + i, 0, false);
    CHECK(z.count() == 0 && z.resting() == 0);        // all-0 feed is unknown
    RestRing h;
    for (int i = 0; i < 10; i++) h.push(11000, 1000 + i, 0, false);
    for (int i = 0; i < 10; i++) h.push(65535, 2000 + i, 0, false);
    CHECK(h.resting() == 11000 && powerState(h.resting(), 3, def) == 3);   // no release
    RestRing e;
    e.push(8999, 1, 0, false); e.push(16001, 2, 0, false);
    CHECK(e.count() == 0);
    e.push(9000, 3, 0, false); e.push(16000, 4, 0, false);
    CHECK(e.count() == 2);
  }

  beginCase("unknown_battery_policy");
  {
    const uint32_t H6 = 6u * 3600u * 1000u;
    for (uint8_t s = 0; s < 4; s++) CHECK(powerStateUnknown(s, 0) == s);
    CHECK(powerStateUnknown(0, H6 - 1) == 0);
    CHECK(powerStateUnknown(0, H6) == 1);
    CHECK(powerStateUnknown(1, H6) == 1);
    CHECK(powerStateUnknown(2, H6 - 1) == 2);
    CHECK(powerStateUnknown(2, H6) == 2);             // never relaxes
    CHECK(powerStateUnknown(3, H6 + 100000) == 3);
    // Task 13 passes (uint32_t)(now - lastValid): wrap-safe by construction
    uint32_t lastValid = 0xFFFFFFFFu - 60000u;
    CHECK(powerStateUnknown(0, (uint32_t)((lastValid + H6 - 1) - lastValid)) == 0);
    CHECK(powerStateUnknown(0, (uint32_t)((lastValid + H6) - lastValid)) == 1);
    CHECK(powerStateUnknown(9, 0) == 3);              // prev > 3 clamps
  }

  beginCase("prev_above_3_clamps");
  {
    CHECK(powerState(12500, 9, def) == 0);            // acts as state 3, rises fully
    CHECK(powerState(11499, 200, def) == 3);
    CHECK(powerState(0, 9, def) == 3);
  }

  beginCase("cal_mv");
  {
    CHECK(calMv(12000, 1.0f) == 12000);
    CHECK(calMv(12000, 1.05f) == 12600);
    CHECK(calMv(12000, 0.95f) == 11400);
    CHECK(calMv(1, 0.8f) == 1);                       // rounds to nearest
    CHECK(calMv(60000, 1.2f) == 65535);               // saturates, never wraps
    CHECK(calMv(0, 1.2f) == 0);
  }

  beginCase("cal_clamp");
  {
    CHECK(pcalClampGain(1.0f) == 1.0f);
    CHECK(pcalClampGain(0.79f) == 0.8f);
    CHECK(pcalClampGain(1.21f) == 1.2f);
    CHECK(pcalClampGain(0.8f) == 0.8f);
    CHECK(pcalClampGain(1.2f) == 1.2f);
    CHECK(pcalClampGain(-3.0f) == 0.8f);
    CHECK(pcalClampGain(1e9f) == 1.2f);
    CHECK(pcalClampGain(0.0f / 0.0f) == 1.0f);        // NaN
    CHECK(calMv(12000, 5.0f) == calMv(12000, 1.2f));  // calMv clamps too
  }

  beginCase("cal_two_points");
  {
    float g = 1.0f;
    // meter reads 5% above raw at both points
    CHECK(pcalFromTwoPoints(10000, 10500, 12000, 12600, g));
    CHECK(g > 1.0499f && g < 1.0501f);
    float g2 = 1.07f;
    CHECK(!pcalFromTwoPoints(10000, 13000, 12000, 15600, g2));   // gain 1.3 > 1.2
    CHECK(g2 == 1.07f);                                          // untouched on refusal
    CHECK(!pcalFromTwoPoints(10000, 7000, 12000, 8400, g2));     // 0.7
    CHECK(!pcalFromTwoPoints(0, 100, 12000, 12000, g2));         // zero raw
    CHECK(pcalFromTwoPoints(10000, 10000, 12000, 13200, g2));    // A ratio 1.0, B ratio 1.1
    CHECK(g2 > 1.0545f && g2 < 1.0546f);                         // 23200/22000, not B alone (1.1) or A alone (1.0)
    CHECK(pcalFromTwoPoints(12000, 13200, 10000, 10000, g2) && g2 > 1.0545f && g2 < 1.0546f);
    CHECK(pcalFromTwoPoints(12000, 12000, 12000, 12000, g2) && g2 == 1.0f);
    CHECK(pcalFromTwoPoints(10000, 8000, 12000, 9600, g2) && g2 == 0.8f);   // exactly the lower clamp
  }

  beginCase("cal_save_load");
  {
    g_nvs.clear();
    PowerCal c; c.battGain = 1.035f; c.panelGain = 0.971f;  // stored to 0.001
    CHECK(pcalSave(c));
    CHECK(g_nvs.size() == 1 && g_nvs.begin()->first == "ps17/pcal");
    PowerCal b;
    pcalLoad(b);
    CHECK(b.battGain > 1.0349f && b.battGain < 1.0351f);
    CHECK(b.panelGain > 0.9709f && b.panelGain < 0.9711f);
    PowerCal x; x.battGain = 5; x.panelGain = -1;
    CHECK(pcalSave(x));                               // saved clamped
    pcalLoad(b);
    CHECK(b.battGain == 1.2f && b.panelGain == 0.8f);
  }

  beginCase("cal_garbled_loads_unity");
  {
    PowerCal b; b.battGain = 1.1f; b.panelGain = 1.1f;
    g_nvs.clear();
    pcalLoad(b);                                      // missing
    CHECK(b.battGain == 1.0f && b.panelGain == 1.0f);
    const char *bad[] = {"", "garbage", "1000", "1000,", ",1000", "1000,abc", "1000,1000,1000", "10 00,1000", "-5,1000"};
    for (const char *v : bad) {
      g_nvs.clear();
      Preferences p; p.begin("ps17", false); p.putString("pcal", v); p.end();
      PowerCal t; t.battGain = 1.1f; t.panelGain = 1.1f;
      pcalLoad(t);
      CHECK(t.battGain == 1.0f && t.panelGain == 1.0f);
    }
    g_nvs.clear();                                    // one good, one bad: bad side alone falls back
    { Preferences p; p.begin("ps17", false); p.putString("pcal", "1100,zz"); p.end(); }
    PowerCal t; pcalLoad(t);
    CHECK(t.battGain > 1.0999f && t.battGain < 1.1001f && t.panelGain == 1.0f);
    g_nvs.clear();                                    // out of range number clamps
    { Preferences p; p.begin("ps17", false); p.putString("pcal", "2000,500"); p.end(); }
    pcalLoad(t);
    CHECK(t.battGain == 1.2f && t.panelGain == 0.8f);
  }

  printf("\npower: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
