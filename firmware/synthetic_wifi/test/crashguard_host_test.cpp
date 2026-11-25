/*
 * Host test for src/crashguard.h (Task 12b, gap G2): the crash-loop guard.
 *
 *   firmware/synthetic_wifi/test/run_all.sh crashguard
 *
 * Cases: three_cam_panics_in_6h_guard_cam, mixed_stages_never_guard, poweron_and_brownout_dont_count,
 * ota_trial_reset_doesnt_count, guard_expires_after_24h_and_rearms, sampler_core_never_guarded,
 * guard_survives_power_cut, rereport_does_not_double_count, rtc_invalid_falls_back_to_nvs,
 * crc_corruption_rejected, accumulated_uptime_clock, clock_survives_u32_wrap, guard_ids_match,
 * hooks_and_payload.   CRASHGUARDTEST_CANARY=1 adds one check that must fail.
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "arduino_shim.h"
#include <ArduinoJson.h>
#include "crashlog.h"
#include "crashguard.h"

static int g_pass = 0, g_fail = 0;
static const char *g_case = "";
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #c); } } while (0)
static void beginCase(const char *n) { g_case = n; printf("== %s\n", n); }

static const uint32_t H = 3600;
static const uint8_t SENS = 2;   // STG_SAMPLE

static void boot(CrashGuard &g, const char *reset, uint8_t stage, uint8_t sub = 0, uint32_t prevUp = 60) {
  guardOnBoot(g, reset, stage, sub, prevUp);
}
static CrashGuard fresh() { CrashGuard g; guardInit(g); return g; }
static void clearNvs() { g_nvs.clear(); }
static void rtcLose() { memset(g_guardRtc, 0xA5, sizeof g_guardRtc); }

int main() {
  { beginCase("three_cam_panics_in_6h_guard_cam");
    CrashGuard g = fresh();
    boot(g, "panic", STG_CAM); boot(g, "watchdog", STG_CAM);
    CHECK(!guardBlocks(g, G_CAM, 0));
    boot(g, "panic", STG_CAM);
    CHECK(guardBlocks(g, G_CAM, 0));
    CHECK(!guardBlocks(g, G_SENS_BME, 0));
    CHECK(!guardBlocks(g, G_NONE, 0));
    CHECK(std::string(guardName(g.active)) == "cam");
  }
  { beginCase("mixed_stages_never_guard");
    CrashGuard g = fresh();
    for (int i = 0; i < 6; i++) { boot(g, "panic", STG_CAM); boot(g, "panic", SENS, GD_BME); boot(g, "watchdog", SENS, GD_SHT); }
    CHECK(g.active == G_NONE);
    CHECK(!guardBlocks(g, G_CAM, 0) && !guardBlocks(g, G_SENS_BME, 0) && !guardBlocks(g, G_SENS_SHT, 0));
    // an intervening other-stage crash breaks the streak: A A B A is not three in a row
    CrashGuard h = fresh();
    boot(h, "panic", STG_CAM); boot(h, "panic", STG_CAM); boot(h, "panic", SENS, GD_DS); boot(h, "panic", STG_CAM);
    CHECK(h.active == G_NONE);
    boot(h, "panic", STG_CAM); boot(h, "panic", STG_CAM);   // now three CAM in a row
    CHECK(guardBlocks(h, G_CAM, 0));
  }
  { beginCase("poweron_and_brownout_dont_count");
    CrashGuard g = fresh();
    const char *rs[] = {"poweron", "brownout", "software", "deepsleep", "external", "other"};
    for (int i = 0; i < 3; i++) for (const char *r : rs) boot(g, r, STG_CAM);
    CHECK(g.active == G_NONE && g.n == 0);
    boot(g, "panic", STG_CAM); boot(g, "panic", STG_CAM);
    for (const char *r : rs) boot(g, r, STG_CAM);
    CHECK(g.active == G_NONE && g.n == 2);
    boot(g, "panic", STG_CAM);
    CHECK(guardBlocks(g, G_CAM, 0));
  }
  { beginCase("ota_trial_reset_doesnt_count");
    CrashGuard g = fresh();
    for (int i = 0; i < 6; i++) boot(g, "ota", STG_CAM);
    CHECK(g.active == G_NONE && g.n == 0);
    for (int i = 0; i < 6; i++) boot(g, "ota", SENS, GD_ADS);
    CHECK(g.active == G_NONE && g.n == 0);
  }
  { beginCase("guard_expires_after_24h_and_rearms");
    CrashGuard g = fresh();
    for (int i = 0; i < 3; i++) boot(g, "panic", STG_CAM);
    CHECK(guardBlocks(g, G_CAM, 0));
    CHECK(guardBlocks(g, G_CAM, 24 * H - 70));        // armed 1 boot-gap before the boot ends
    CHECK(!guardBlocks(g, G_CAM, 24 * H + 10));
    // next boot, 25 h of uptime later: guard clear, a single crash at the same stage re-arms
    boot(g, "software", STG_CAM, 0, 25 * H);
    CHECK(!guardBlocks(g, G_CAM, 0));
    boot(g, "panic", STG_CAM, 0, 10);
    CHECK(guardBlocks(g, G_CAM, 0));
    CHECK(guardBlocks(g, G_CAM, 24 * H - 70));
    CHECK(!guardBlocks(g, G_CAM, 24 * H + 10));
    // a DIFFERENT stage after expiry does not re-arm cam (needs its own 3)
    boot(g, "software", STG_CAM, 0, 25 * H);
    boot(g, "panic", SENS, GD_MLX, 10);
    CHECK(!guardBlocks(g, G_CAM, 0) && !guardBlocks(g, G_SENS_MLX, 0));
    // after a long healthy spell (past the 6 h re-arm window) one crash is just one crash
    CrashGuard h = fresh();
    for (int i = 0; i < 3; i++) boot(h, "panic", STG_CAM);
    boot(h, "software", STG_CAM, 0, 24 * H + 7 * H);   // expired 7 h ago
    boot(h, "panic", STG_CAM, 0, 10);
    CHECK(!guardBlocks(h, G_CAM, 0));
    boot(h, "panic", STG_CAM); boot(h, "panic", STG_CAM);
    CHECK(guardBlocks(h, G_CAM, 0));
  }
  { beginCase("sampler_core_never_guarded");
    CrashGuard g = fresh();
    for (int i = 0; i < 20; i++) { boot(g, "panic", 1); boot(g, "watchdog", 3); boot(g, "panic", 4); boot(g, "panic", 5); boot(g, "panic", 6); boot(g, "panic", 0); boot(g, "panic", SENS, 0); boot(g, "panic", SENS, 1); boot(g, "panic", SENS, 8); }
    CHECK(g.active == G_NONE);
    for (uint8_t s = 0; s < 9; s++) CHECK(!guardBlocks(g, (Guardable)s, 0));
    CrashGuard h = fresh();
    for (int i = 0; i < 5; i++) boot(h, "panic", SENS, 0);
    CHECK(h.active == G_NONE);
    CHECK(stageToGuard(1, 0) == G_NONE && stageToGuard(2, 0) == G_NONE && stageToGuard(2, 1) == G_NONE && stageToGuard(2, 8) == G_NONE);
    CHECK(stageToGuard(3, GD_BME) == G_NONE && stageToGuard(7, 0) == G_CAM && stageToGuard(2, GD_RAIN) == G_SENS_RAIN);
    CHECK(guardName(G_NONE) == nullptr && guardName((Guardable)9) == nullptr);
  }
  { beginCase("guard_survives_power_cut");
    clearNvs();
    guardBootReset();
    CrashGuard g = fresh();
    for (int i = 0; i < 3; i++) { boot(g, "panic", SENS, GD_SHT); CHECK(guardSave(g)); }
    CHECK(guardBlocks(g, G_SENS_SHT, 0));
    rtcLose();                                         // power cut: RTC holds garbage, NVS keeps the mirror
    CrashGuard l; guardLoad(l);
    CHECK(guardBlocks(l, G_SENS_SHT, 0));
    CHECK(l.active == G_SENS_SHT && l.untilUpS == g.untilUpS && l.accumS == g.accumS && l.n == g.n);
    CHECK(g_nvs.count("ps17/cg") == 1);
  }
  { beginCase("rereport_does_not_double_count");
    CrashGuard g = fresh();
    boot(g, "panic", STG_CAM);                         // the real crash boot: counts once
    CHECK(g.n == 1);
    for (int i = 0; i < 5; i++) boot(g, "poweron", STG_CAM);   // unacked record re-reported at stage 7
    for (int i = 0; i < 5; i++) boot(g, "software", STG_CAM);
    CHECK(g.n == 1 && g.active == G_NONE);
    // through the real crashlog: crash boot, then a poweron boot that re-reports the same record
    clearNvs(); guardBootReset();
    Breadcrumb dead; crumbReset(dead); dead.stage = STG_CAM;
    crashApply(crashDecide(4 /*panic*/, false, dead, false, nullptr));
    CHECK(crashPending() && crashInfo().stage == STG_CAM && !strcmp(crashReason(), "panic"));
    guardBegin(100);
    CHECK(g_cg.n == 1);
    Breadcrumb mid = g_crumb;                          // what RTC holds for the next boot
    for (int i = 0; i < 4; i++) {
      crashApply(crashDecide(1 /*poweron*/, false, mid, false, nullptr));
      CHECK(crashPending() && crashInfo().stage == STG_CAM && !strcmp(crashReason(), "poweron"));
      guardBegin(100);
    }
    CHECK(g_cg.n == 1 && g_cg.active == G_NONE);
  }
  { beginCase("rtc_invalid_falls_back_to_nvs");
    clearNvs(); guardBootReset();
    CrashGuard e; guardLoad(e);                        // nothing anywhere: empty
    CHECK(e.n == 0 && e.active == G_NONE && e.accumS == 0);
    CrashGuard g = fresh();
    boot(g, "panic", STG_CAM); boot(g, "panic", STG_CAM);
    guardSave(g);
    rtcLose();
    CrashGuard l; guardLoad(l);
    CHECK(l.n == 2 && l.accumS == g.accumS);
    // RTC valid but newer than NVS: RTC wins
    boot(g, "panic", STG_CAM);
    memcpy(g_guardRtc, guardPack(g).b, sizeof g_guardRtc);
    CrashGuard r; guardLoad(r);
    CHECK(r.active == G_CAM);
  }
  { beginCase("crc_corruption_rejected");
    clearNvs(); guardBootReset();
    CrashGuard g = fresh();
    for (int i = 0; i < 3; i++) boot(g, "panic", STG_CAM);
    guardSave(g);
    g_guardRtc[9] ^= 0x01;                             // flip one bit in RTC
    CrashGuard a; guardLoad(a);
    CHECK(a.active == G_CAM);                          // RTC rejected, NVS is good
    std::string s = g_nvs["ps17/cg"];
    g_nvs["ps17/cg"] = s.substr(0, 20) + (s[20] == '0' ? "1" : "0") + s.substr(21);   // and one nibble in NVS
    CrashGuard b; guardLoad(b);
    CHECK(b.n == 0 && b.active == G_NONE);             // both bad: empty, no guard
    g_nvs["ps17/cg"] = "zz";                            // garbage / wrong length
    CrashGuard c; guardLoad(c);
    CHECK(c.n == 0 && c.active == G_NONE);
    g_nvs["ps17/cg"] = s.substr(0, s.size() - 2);
    CrashGuard d; guardLoad(d);
    CHECK(d.n == 0 && d.active == G_NONE);
    // a CRC-valid blob with out-of-range fields is refused too
    CrashGuard bad = fresh(); bad.n = 9;
    GuardBlob bb = guardPack(bad);
    CrashGuard x; CHECK(!guardUnpack(bb.b, x));
  }
  { beginCase("accumulated_uptime_clock");
    // 3 panics 2 h of uptime apart: span 4 h -> arms
    CrashGuard g = fresh();
    boot(g, "panic", STG_CAM, 0, 2 * H); boot(g, "panic", STG_CAM, 0, 2 * H); boot(g, "panic", STG_CAM, 0, 2 * H);
    CHECK(guardBlocks(g, G_CAM, 0));
    // 3 h apart: span 6 h + gaps > 6 h -> never arms, however long it goes on
    CrashGuard h = fresh();
    for (int i = 0; i < 8; i++) boot(h, "panic", STG_CAM, 0, 3 * H);
    CHECK(h.active == G_NONE);
    // 2.9 h apart: span 5.8 h + 2 gaps -> arms; 3.05 h apart: span > 6 h
    CrashGuard k = fresh();
    for (int i = 0; i < 3; i++) boot(k, "panic", STG_CAM, 0, 10440);
    CHECK(guardBlocks(k, G_CAM, 0));
    CrashGuard m = fresh();
    for (int i = 0; i < 3; i++) boot(m, "panic", STG_CAM, 0, 10980);
    CHECK(m.active == G_NONE);
    // the guard counts uptime across reboots: armed, 23 h up, reboot, still blocked, 2 h more: clear
    CrashGuard q = fresh();
    for (int i = 0; i < 3; i++) boot(q, "panic", STG_CAM);
    boot(q, "software", STG_CAM, 0, 23 * H);
    CHECK(guardBlocks(q, G_CAM, 0) && guardBlocks(q, G_CAM, 30 * 60));
    CHECK(!guardBlocks(q, G_CAM, 2 * H));
    // a crash loop with zero uptime still moves the clock (boot gap), so it cannot stand still
    CrashGuard z = fresh();
    uint32_t a0 = z.accumS; boot(z, "panic", STG_CAM, 0, 0); CHECK(z.accumS > a0);
  }
  { beginCase("clock_survives_u32_wrap");
    CrashGuard g = fresh();
    g.accumS = 0xFFFFFFFFu - 100;                      // about to wrap
    boot(g, "panic", STG_CAM, 0, 50); boot(g, "panic", STG_CAM, 0, 50); boot(g, "panic", STG_CAM, 0, 50);
    CHECK(g.accumS < 1000);                            // wrapped
    CHECK(guardBlocks(g, G_CAM, 0));
    CHECK(guardBlocks(g, G_CAM, 24 * H - 100));
    CHECK(!guardBlocks(g, G_CAM, 24 * H + 100));
    // old ring entries from before the wrap are aged correctly: a crash 7 h later does not join them
    CrashGuard h = fresh();
    h.accumS = 0xFFFFFFFFu - 10;
    boot(h, "panic", STG_CAM, 0, 0); boot(h, "panic", STG_CAM, 0, 0);
    boot(h, "panic", STG_CAM, 0, 7 * H);
    CHECK(h.active == G_NONE);
  }
  { beginCase("guard_ids_match");
    CHECK(G_NONE == 0 && G_CAM == 1);
    CHECK(G_SENS_BME == GD_BME && G_SENS_SHT == GD_SHT && G_SENS_ADS == GD_ADS);
    CHECK(G_SENS_MLX == GD_MLX && G_SENS_DS == GD_DS && G_SENS_RAIN == GD_RAIN);
    const char *want[] = {nullptr, "cam", "bme", "sht", "ads", "mlx", "ds", "rain"};
    for (int i = 0; i < 8; i++) {
      const char *n = guardName((Guardable)i);
      CHECK((n == nullptr) == (want[i] == nullptr));
      if (n && want[i]) CHECK(!strcmp(n, want[i]));
    }
  }
  { beginCase("hooks_and_payload");
    clearNvs(); guardBootReset(); g_millis = 0;
    Breadcrumb dead; crumbReset(dead); dead.stage = STG_CAM;
    for (int i = 0; i < 3; i++) {
      crashApply(crashDecide(4, false, dead, false, nullptr));
      guardBegin(30);
    }
    CHECK(guardCamBlocked());
    CHECK(guardBlockHook(G_CAM) && !guardBlockHook(GD_BME) && !guardBlockHook(0) && !guardBlockHook(200));
    JsonDocument d; JsonObject o = d.to<JsonObject>(); guardToJson(o);
    CHECK(std::string(o["guard"] | "") == "cam");
    CHECK(std::string(guardPayloadName()) == "cam");
    // time passes in this boot: millis wraps; the guard still expires on uptime, not on millis
    g_millis = 0xFFFFFFF0ul - 1000;   // fake: boot began 1000 ms before the wrap point... re-begin to anchor
    guardBegin(0);
    CHECK(guardCamBlocked());
    g_millis += 1000 + 40;            // across the wrap (u32)
    CHECK(guardUpS() < 5);
    CHECK(guardCamBlocked());
    for (int i = 0; i < 25; i++) { g_millis += 3600ul * 1000; guardUpS(); }   // 25 h in 1 h steps
    CHECK(!guardCamBlocked());
    JsonDocument e; JsonObject p = e.to<JsonObject>(); guardToJson(p);
    CHECK(p["guard"].isNull() && guardPayloadName() == nullptr);
  }
  if (getenv("CRASHGUARDTEST_CANARY")) { beginCase("canary"); CHECK(1 == 2); }
  printf("\ncrashguard_host_test: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
