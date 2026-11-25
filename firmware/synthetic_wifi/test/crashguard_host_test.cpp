/*
 * Host test for src/crashguard.h (Task 12b, gap G2): the crash-loop guard.
 *
 *   firmware/synthetic_wifi/test/run_all.sh crashguard
 *
 * Cases: three_cam_panics_in_6h_guard_cam, mixed_stages_never_guard, poweron_and_brownout_dont_count,
 * ota_trial_reset_doesnt_count, guard_expires_after_24h_and_rearms, sampler_core_never_guarded,
 * guard_survives_power_cut, rereport_does_not_double_count, rtc_invalid_falls_back_to_nvs,
 * crc_corruption_rejected, accumulated_uptime_clock, clock_survives_u32_wrap, guard_ids_match,
 *  * hooks_and_payload, uptime_is_64bit_monotonic, bad_prev_uptime_cannot_blind_the_box, exact_boundaries, crash_under_the_guard_does_not_extend, ring_keeps_times_when_shifting, blob_range_checks, save_writes_rtc_even_if_nvs_fails, nvs_writes_are_throttled, tick_checkpoints_hourly_and_only_when_needed, power_cuts_cannot_stretch_the_guard.   CRASHGUARDTEST_CANARY=1 adds one check that must fail.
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
static void setUp(uint32_t s) { g_guardMonoUs = (uint64_t)s * 1000000ull; }   // this boot's up_s (host fake of esp_timer)
// A whole boot through crashlog + guardBegin. esp reset code: 4 panic, 1 poweron, 3 software.
static void bootReal(int code, uint8_t stage, uint32_t prevUp, uint8_t sub = 0) {
  Breadcrumb dead; crumbReset(dead); dead.stage = stage; dead.sub = sub;
  crashApply(crashDecide(code, false, dead, false, nullptr));
  setUp(0);
  guardBegin(prevUp);
}
static void powerCut() { rtcLose(); g_guardLastCkptUp = 0; }   // RTC gone; the caller then boots with prev 0
static void patchCrc(GuardBlob &b) { guardPut32(b.b + 38, guardCrc32(b.b, 38)); }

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
    CHECK(g.n == 0);                                   // arming empties the ring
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
    CHECK(g.n == 0);                                   // re-arming empties the ring too
    CHECK(guardBlocks(g, G_CAM, 24 * H - 70));
    CHECK(!guardBlocks(g, G_CAM, 24 * H + 10));
    // a DIFFERENT stage after expiry does not re-arm cam (needs its own 3)
    boot(g, "software", STG_CAM, 0, 25 * H);
    boot(g, "panic", SENS, GD_MLX, 10);
    CHECK(!guardBlocks(g, G_CAM, 0) && !guardBlocks(g, G_SENS_MLX, 0));
    // after a long healthy spell (past the 6 h re-arm window) one crash is just one crash
    CrashGuard h = fresh();
    for (int i = 0; i < 3; i++) boot(h, "panic", STG_CAM);
    boot(h, "software", STG_CAM, 0, 16 * H); boot(h, "software", STG_CAM, 0, 16 * H);   // expired 7 h ago (prev is capped at 25 h per boot)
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
    CHECK(l.active == G_SENS_SHT && l.untilUpS == g.untilUpS && l.accumS == g.accumS + GUARD_CKPT_S && l.n == g.n);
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
    CHECK(l.n == 2 && l.accumS == g.accumS + GUARD_CKPT_S);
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
    clearNvs(); guardBootReset();
    for (int i = 0; i < 3; i++) bootReal(4, STG_CAM, 30);
    CHECK(g_cg.accumS == 93);                          // guardBegin passes prevBootUpS through: 3 x (30 + 1)
    CHECK(guardCamBlocked());
    CHECK(guardBlockHook(G_CAM) && !guardBlockHook(GD_BME) && !guardBlockHook(0) && !guardBlockHook(200));
    JsonDocument d; JsonObject o = d.to<JsonObject>(); guardToJson(o);
    CHECK(std::string(o["guard"] | "") == "cam");
    CHECK(std::string(guardPayloadName()) == "cam");
    uint32_t last = g_cg.untilUpS - g_cg.accumS;       // this boot's up_s at which the guard ends
    setUp(last - 1);
    CHECK(guardCamBlocked() && guardPayloadName() != nullptr);
    setUp(last);                                       // accum + up == until: expired, on the second
    CHECK(!guardCamBlocked() && guardPayloadName() == nullptr);
    JsonDocument e; JsonObject p = e.to<JsonObject>(); guardToJson(p);
    CHECK(p["guard"].isNull());
    // guardBegin adds the caller's prevBootUpS plus 1
    uint32_t a = g_cg.accumS; bootReal(3, STG_BOOT, 500);
    CHECK(g_cg.accumS == a + 501);
    // the boot stage and sub come from crashlog's dead-boot accessors (stage 0 -> never guarded)
    clearNvs(); guardBootReset();
    for (int i = 0; i < 3; i++) bootReal(4, SENS, 30, GD_ADS);
    CHECK(g_cg.active == G_SENS_ADS);
    clearNvs(); guardBootReset();
    for (int i = 0; i < 5; i++) bootReal(4, 0, 30);
    CHECK(g_cg.active == G_NONE);
  }
  { beginCase("uptime_is_64bit_monotonic");
    g_guardMonoUs = 5ull * 3600 * 24 * 365 * 1000000ull;   // years of uptime: no wrap, no state
    CHECK(guardUpS() == 5u * 3600 * 24 * 365);
    g_guardMonoUs = 4294967295ull * 1000000ull + 999999ull;
    CHECK(guardUpS() == 4294967295u);
  }
  { beginCase("bad_prev_uptime_cannot_blind_the_box");
    CrashGuard g = fresh();
    uint32_t a0 = g.accumS;
    boot(g, "software", 0, 0, 0xC0000000u);
    CHECK(g.accumS - a0 == GUARD_PREV_MAX_S + 1);       // clamped to 25 h
    CrashGuard h = fresh();
    for (int i = 0; i < 3; i++) boot(h, "panic", STG_CAM, 0, 60);
    CHECK(guardBlocks(h, G_CAM, 0));
    boot(h, "software", STG_CAM, 0, 0xC0000000u);       // a huge bogus prev: clamped, so the guard still ends in 24 h + 1 boot
    CHECK(!guardBlocks(h, G_CAM, 0));
    for (int i = 0; i < 4; i++) boot(h, "panic", STG_CAM, 0, 0xC0000000u);
    CHECK(!guardBlocks(h, G_CAM, 0) && h.active == G_NONE);   // 25 h apart: never three in 6 h
    // a state whose end is more than 24 h ahead is expired, whatever wrote it
    CrashGuard b = fresh(); b.active = G_CAM; b.accumS = 1000;
    b.untilUpS = 1000 + GUARD_HOLD_S;     CHECK(guardBlocks(b, G_CAM, 0));
    b.untilUpS = 1000 + GUARD_HOLD_S + 1; CHECK(!guardBlocks(b, G_CAM, 0));
    b.untilUpS = 1000 + 0x7FFFFFFFu;      CHECK(!guardBlocks(b, G_CAM, 0));
    b.untilUpS = 1000 + 0x80000001u;      CHECK(!guardBlocks(b, G_CAM, 0));   // "in the past" by wrap: expired too
    // garbage with a valid CRC (RTC lost, NVS holds it): load leaves nothing blocked
    clearNvs(); guardBootReset();
    CrashGuard bad = fresh(); bad.active = G_CAM; bad.accumS = 5000; bad.untilUpS = 5000 + 0x7FFFFFFFu;
    GuardBlob bb = guardPack(bad);
    char hex[GUARD_BLOB * 2 + 1]; for (size_t i = 0; i < GUARD_BLOB; i++) snprintf(hex + 2 * i, 3, "%02x", bb.b[i]);
    g_nvs["ps17/cg"] = hex; rtcLose();
    CrashGuard l; guardLoad(l);
    CHECK(l.active == G_NONE && !guardBlocks(l, G_CAM, 0));
    bootReal(1, STG_CAM, 0);                            // and a boot on top of it
    CHECK(!guardCamBlocked());
    // the same garbage in RTC
    memcpy(g_guardRtc, bb.b, GUARD_BLOB);
    CrashGuard r; guardLoad(r);
    CHECK(r.active == G_NONE);
    // ring entries from the future are dropped (on load and at the boot)
    CrashGuard fr = fresh(); fr.accumS = 5000; fr.n = 3;
    for (int i = 0; i < 3; i++) { fr.ring[i] = G_CAM; fr.ringUpS[i] = 5000 + 100 * (i + 1); }
    GuardBlob fb = guardPack(fr); CrashGuard fl; CHECK(guardUnpack(fb.b, fl)); CHECK(fl.n == 0);
    boot(fr, "panic", STG_CAM, 0, 0);                  // direct: three future CAM entries must not arm with this one
    CHECK(fr.active == G_NONE && fr.n == 1);
    // a mixed ring keeps the valid entries
    CrashGuard mx = fresh(); mx.accumS = 5000; mx.n = 3;
    mx.ring[0] = G_CAM; mx.ringUpS[0] = 4000; mx.ring[1] = G_CAM; mx.ringUpS[1] = 9000; mx.ring[2] = G_SENS_BME; mx.ringUpS[2] = 4500;
    GuardBlob mb = guardPack(mx); CrashGuard ml; CHECK(guardUnpack(mb.b, ml));
    CHECK(ml.n == 2 && ml.ring[0] == G_CAM && ml.ringUpS[0] == 4000 && ml.ring[1] == G_SENS_BME && ml.ringUpS[1] == 4500);
  }
  { beginCase("exact_boundaries");
    // guardBlocks: ends AT until
    CrashGuard g = fresh(); g.active = G_CAM; g.accumS = 1000; g.untilUpS = 1500;
    CHECK(guardBlocks(g, G_CAM, 499) && !guardBlocks(g, G_CAM, 500) && !guardBlocks(g, G_CAM, 501));
    // the re-arm window closes exactly GUARD_REARM_S after the end
    CrashGuard a = fresh(); a.active = G_CAM; a.untilUpS = 1000; a.accumS = 1000 + GUARD_REARM_S - 2;
    boot(a, "software", 0, 0, 0);                      // now - until == REARM - 1: still remembered
    CHECK(a.active == G_CAM);
    CrashGuard b = fresh(); b.active = G_CAM; b.untilUpS = 1000; b.accumS = 1000 + GUARD_REARM_S - 1;
    boot(b, "software", 0, 0, 0);                      // now - until == REARM: forgotten
    CHECK(b.active == G_NONE);
    // the 6 h arming window: a span of exactly 6 h does not arm, one second less does
    CrashGuard w = fresh(); w.n = 2; w.ring[0] = w.ring[1] = G_CAM; w.ringUpS[0] = 1000; w.ringUpS[1] = 2000; w.accumS = 999 + GUARD_WINDOW_S;
    boot(w, "panic", STG_CAM, 0, 0);
    CHECK(w.active == G_NONE);
    CrashGuard v = fresh(); v.n = 2; v.ring[0] = v.ring[1] = G_CAM; v.ringUpS[0] = 1000; v.ringUpS[1] = 2000; v.accumS = 998 + GUARD_WINDOW_S;
    boot(v, "panic", STG_CAM, 0, 0);
    CHECK(v.active == G_CAM && v.untilUpS == v.accumS + GUARD_HOLD_S);
  }
  { beginCase("crash_under_the_guard_does_not_extend");
    CrashGuard g = fresh();
    for (int i = 0; i < 3; i++) boot(g, "panic", STG_CAM);
    uint32_t until = g.untilUpS;
    boot(g, "panic", STG_CAM, 0, 1000);
    CHECK(g.untilUpS == until && g.active == G_CAM);
    boot(g, "watchdog", STG_CAM, 0, 1000);
    CHECK(g.untilUpS == until);
  }
  { beginCase("ring_keeps_times_when_shifting");
    CrashGuard g = fresh();
    Guardable seq[5] = {G_CAM, G_SENS_BME, G_CAM, G_SENS_BME, G_CAM};
    for (int i = 0; i < 5; i++) boot(g, "panic", seq[i] == G_CAM ? STG_CAM : SENS, seq[i] == G_CAM ? 0 : GD_BME, 60);
    CHECK(g.active == G_NONE && g.n == 4);
    const uint8_t wantId[4] = {G_SENS_BME, G_CAM, G_SENS_BME, G_CAM};
    const uint32_t wantT[4] = {122, 183, 244, 305};    // crashes k = 2..5, 61 s apart
    for (int i = 0; i < 4; i++) { CHECK(g.ring[i] == wantId[i]); CHECK(g.ringUpS[i] == wantT[i]); }
  }
  { beginCase("blob_range_checks");
    CrashGuard g = fresh(); CrashGuard x;
    GuardBlob ok = guardPack(g); CHECK(guardUnpack(ok.b, x));
    GuardBlob a = ok; a.b[5] = 8; patchCrc(a); CHECK(!guardUnpack(a.b, x));      // active out of range
    GuardBlob r = ok; r.b[9] = 9; patchCrc(r); CHECK(!guardUnpack(r.b, x));      // last ring slot out of range
    GuardBlob r0 = ok; r0.b[6] = 9; patchCrc(r0); CHECK(!guardUnpack(r0.b, x));
    GuardBlob n = ok; n.b[4] = 5; patchCrc(n); CHECK(!guardUnpack(n.b, x));
    GuardBlob a7 = ok; a7.b[5] = 7; patchCrc(a7); CHECK(guardUnpack(a7.b, x));   // the top value is fine
  }
  { beginCase("save_writes_rtc_even_if_nvs_fails");
    clearNvs(); guardBootReset();
    CrashGuard g = fresh();
    for (int i = 0; i < 3; i++) boot(g, "panic", STG_CAM);
    g_nvsFailWrites = true;
    CHECK(!guardSave(g));
    g_nvsFailWrites = false;
    CrashGuard l; guardLoad(l);
    CHECK(l.active == G_CAM && l.accumS == g.accumS);                 // from RTC: no checkpoint bonus
    CHECK(g_nvs.count("ps17/cg") == 0);
  }
  { beginCase("nvs_writes_are_throttled");
    clearNvs(); guardBootReset();
    unsigned w0 = g_nvsWrites;
    for (int i = 0; i < 100; i++) bootReal(4, STG_BOOT, 60);          // a core crash loop, 61 s apart
    CHECK(g_nvsWrites - w0 <= 5);
    CHECK(g_nvsWrites - w0 >= 1);
    CHECK(g_cg.n == 4 && g_cg.active == G_NONE);
    // RTC kept the real state throughout
    CrashGuard l; CHECK(guardUnpack(g_guardRtc, l) && l.n == 4);
    // arming is always written at once
    clearNvs(); guardBootReset();
    for (int i = 0; i < 3; i++) bootReal(4, STG_CAM, 60);
    CHECK(g_nvs.count("ps17/cg") == 1);
    rtcLose(); setUp(0);
    CrashGuard m; guardLoad(m); CHECK(guardBlocks(m, G_CAM, 0));
    // a boot that changes only accumS does not touch NVS
    bootReal(3, STG_CAM, 60);                                         // first boot after the cut restores from NVS and writes the bonus back
    unsigned w1 = g_nvsWrites;
    for (int i = 0; i < 10; i++) bootReal(3, STG_CAM, 60);
    CHECK(g_nvsWrites == w1);
  }
  { beginCase("tick_checkpoints_hourly_and_only_when_needed");
    clearNvs(); guardBootReset();
    bootReal(1, STG_CAM, 0);
    unsigned w0 = g_nvsWrites;
    for (uint32_t t = 0; t <= 30 * H; t += 60) { setUp(t); guardTick(); }
    CHECK(g_nvsWrites == w0);                                         // nothing armed, ring empty: silent
    for (int i = 0; i < 3; i++) bootReal(4, STG_CAM, 60);
    unsigned w1 = g_nvsWrites;
    for (uint32_t t = 0; t <= 10 * H; t += 60) { setUp(t); guardTick(); }
    CHECK(g_nvsWrites - w1 >= 9 && g_nvsWrites - w1 <= 11);           // ~once per hour of uptime
    // a lone old crash in the ring (older than 6 h) does not keep it writing
    clearNvs(); guardBootReset();
    bootReal(4, STG_BOOT, 60);
    setUp(0); guardTick();
    unsigned w2 = g_nvsWrites;
    for (uint32_t t = 0; t <= 20 * H; t += 60) { setUp(t); guardTick(); }
    CHECK(g_nvsWrites - w2 <= 7);                                     // only while the entry is inside the 6 h window
  }
  { beginCase("power_cuts_cannot_stretch_the_guard");
    // five power cuts, each after ~23 h of ticking uptime: the guard armed in boot 1 is gone
    clearNvs(); guardBootReset();
    for (int i = 0; i < 3; i++) bootReal(4, STG_CAM, 60);
    CHECK(guardCamBlocked());
    for (int cut = 0; cut < 5; cut++) {
      for (uint32_t t = 0; t <= 23 * H; t += 600) { setUp(t); guardTick(); }
      powerCut(); bootReal(1, STG_CAM, 0);
    }
    CHECK(!guardCamBlocked());
    // one cut at 10 h: the guard is still on 12 h after that
    clearNvs(); guardBootReset();
    for (int i = 0; i < 3; i++) bootReal(4, STG_CAM, 60);
    for (uint32_t t = 0; t <= 10 * H; t += 600) { setUp(t); guardTick(); }
    powerCut(); bootReal(1, STG_CAM, 0);
    setUp(12 * H); CHECK(guardCamBlocked());
    // any mix of ticks and cuts: never held past 24 h + 1 h of real uptime
    uint32_t seed = 12345;
    for (int trial = 0; trial < 40; trial++) {
      clearNvs(); guardBootReset();
      for (int i = 0; i < 3; i++) bootReal(4, STG_CAM, 60);
      uint32_t real = 0, up = 0;                                       // real uptime since arming; this boot's up_s
      bool bad = false;
      for (int step = 0; step < 2000 && !bad; step++) {
        seed = seed * 1664525u + 1013904223u;
        uint32_t dt = 60 + (seed >> 8) % 540;                  // the sampler ticks at least every 10 min
        up += dt; real += dt; setUp(up); guardTick();
        if (real >= GUARD_HOLD_S + 3600 && guardCamBlocked()) bad = true;
        seed = seed * 1664525u + 1013904223u;
        if ((seed >> 12) % 100 < 6) { powerCut(); bootReal(1, STG_CAM, 0); up = 0; }
        else if ((seed >> 12) % 100 < 10) { bootReal(4, STG_BOOT, up); up = 0; }   // a core panic keeps RTC
        if (real >= GUARD_HOLD_S + 3600 && guardCamBlocked()) bad = true;
      }
      CHECK(!bad);
    }
  }
  if (getenv("CRASHGUARDTEST_CANARY")) { beginCase("canary"); CHECK(1 == 2); }
  printf("\ncrashguard_host_test: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
