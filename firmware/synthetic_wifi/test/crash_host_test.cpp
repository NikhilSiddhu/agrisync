/*
 * Host test for src/crashlog.h (pure part): breadcrumb, reset-reason strings, the crash JSON
 * and the pending / ack lifecycle. The ESP-only part (esp_reset_reason, coredump, panic handler)
 * is behind #ifdef ARDUINO and is compile-checked on the board toolchain, not here.
 *
 *   firmware/synthetic_wifi/test/run_all.sh crash
 *
 * Cases: crash_json_shape, bt_capped_at_8, reset_strings_match_contract, magic_validation,
 * crumb_setters, panic_record_caps_and_stamps, pending_lifecycle_acked_once,
 * dump_overrides_breadcrumb, benign_resets_not_pending, unacked_crash_survives_second_boot, global_ack_clears_pending_and_rtc_record.
 * CRASHTEST_CANARY=1 adds one check that must fail.
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "arduino_shim.h"
#include <ArduinoJson.h>
#include "crashlog.h"

static int g_pass = 0, g_fail = 0;
static const char *g_case = "";
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #c); } } while (0)
static void beginCase(const char *n) { g_case = n; printf("== %s\n", n); }

static std::string dump(const CrashInfo &ci) {
  JsonDocument d; JsonObject o = d.to<JsonObject>(); crashInfoToJson(ci, o);
  std::string s; serializeJson(d, s); return s;
}

int main() {
  { beginCase("crash_json_shape");
    CrashInfo ci; memset(&ci, 0, sizeof ci);
    ci.stage = 5; ci.hasPc = true; ci.pc = 0x400D1A2Bu;
    strcpy(ci.task, "comms"); strcpy(ci.reason, "panic");
    ci.bt[0] = 0x400D1A2Bu; ci.bt[1] = 0x4008ABCDu; ci.bt[2] = 0x1u; ci.btLen = 3;
    JsonDocument d; JsonObject o = d.to<JsonObject>(); crashInfoToJson(ci, o);
    CHECK(o["stage"].as<int>() == 5);
    CHECK(std::string(o["task"] | "") == "comms");
    CHECK(std::string(o["pc"] | "") == "0x400d1a2b");          // lowercase, 0x + 8 digits
    CHECK(std::string(o["reason"] | "") == "panic");
    JsonArray bt = o["bt"].as<JsonArray>();
    CHECK(bt.size() == 3);
    CHECK(std::string(bt[0] | "") == "0x400d1a2b");
    CHECK(std::string(bt[2] | "") == "0x00000001");            // zero padded
    CHECK(o.size() == 5);                                      // exactly stage,task,pc,bt,reason
    CHECK(dump(ci) == "{\"stage\":5,\"task\":\"comms\",\"pc\":\"0x400d1a2b\",\"bt\":[\"0x400d1a2b\",\"0x4008abcd\",\"0x00000001\"],\"reason\":\"panic\"}");
    CrashInfo z0; memset(&z0, 0, sizeof z0); strcpy(z0.reason, "panic");
    JsonDocument dz; JsonObject oz = dz.to<JsonObject>(); crashInfoToJson(z0, oz);
    CHECK(oz["stage"].isNull() && oz.size() == 5);
    CrashInfo none; memset(&none, 0, sizeof none); none.stage = 2; strcpy(none.reason, "watchdog");
    JsonDocument d2; JsonObject o2 = d2.to<JsonObject>(); crashInfoToJson(none, o2);
    CHECK(o2["pc"].isNull() && o2["bt"].as<JsonArray>().size() == 0);   // no pc known: null, empty bt
    CHECK(o2["task"].isNull());                                          // no task known: null
  }
  { beginCase("bt_capped_at_8");
    CrashInfo ci; memset(&ci, 0, sizeof ci);
    uint32_t big[20]; for (int i = 0; i < 20; i++) big[i] = 0x40080000u + i;
    crashInfoSetBt(ci, big, 20);
    CHECK(ci.btLen == 8);
    JsonDocument d; JsonObject o = d.to<JsonObject>(); crashInfoToJson(ci, o);
    CHECK(o["bt"].as<JsonArray>().size() == 8);
    CHECK(std::string(o["bt"][7] | "") == "0x40080007");
    ci.btLen = 200;                                           // a corrupt count never overruns
    JsonDocument d2; JsonObject o2 = d2.to<JsonObject>(); crashInfoToJson(ci, o2);
    CHECK(o2["bt"].as<JsonArray>().size() == 8);
  }
  { beginCase("reset_strings_match_contract");
    CHECK(!strcmp(crashResetString(1, false), "poweron"));
    CHECK(!strcmp(crashResetString(2, false), "external"));
    CHECK(!strcmp(crashResetString(3, false), "software"));
    CHECK(!strcmp(crashResetString(4, false), "panic"));
    CHECK(!strcmp(crashResetString(5, false), "watchdog"));    // interrupt wdt
    CHECK(!strcmp(crashResetString(6, false), "watchdog"));    // task wdt
    CHECK(!strcmp(crashResetString(7, false), "watchdog"));    // other wdt
    CHECK(!strcmp(crashResetString(8, false), "deepsleep"));
    CHECK(!strcmp(crashResetString(9, false), "brownout"));
    CHECK(!strcmp(crashResetString(0, false), "other"));       // unknown
    CHECK(!strcmp(crashResetString(10, false), "other"));      // sdio
    CHECK(!strcmp(crashResetString(99, false), "other"));
    CHECK(!strcmp(crashResetString(-1, false), "other"));
    CHECK(!strcmp(crashResetString(3, true), "ota"));          // first boot of a new image after esp_restart
    CHECK(!strcmp(crashResetString(4, true), "panic"));        // a panic is never hidden as ota
    CHECK(!strcmp(crashResetString(6, true), "watchdog"));
    CHECK(!strcmp(crashResetString(1, true), "poweron"));
  }
  { beginCase("magic_validation");
    Breadcrumb b; memset(&b, 0xA5, sizeof b);                  // RTC_NOINIT garbage
    CHECK(!crumbValid(b));
    crumbReset(b);
    CHECK(crumbValid(b) && b.stage == 0 && b.task == 0 && b.sub == 0 && !b.panicValid);
    b.magic ^= 1; CHECK(!crumbValid(b));
    memset(&b, 0, sizeof b); CHECK(!crumbValid(b));
  }
  { beginCase("crumb_setters");
    Breadcrumb b; crumbReset(b);
    crumbSet(b, 2); crumbSubSet(b, 4); crumbTaskSet(b, 1);
    CHECK(b.stage == 2 && b.sub == 4 && b.task == 1);
    crumbSet(b, 5);                                            // a new stage clears the sensor sub-code
    CHECK(b.stage == 5 && b.sub == 0 && b.task == 1);
    memset(&b, 0xA5, sizeof b);                                // an invalid crumb is re-armed, not written through
    crumbSet(b, 3); CHECK(crumbValid(b) && b.stage == 3);
    // the global one used by firmware
    crumbReset(g_crumb); crumb(7); crumbSub(0); CHECK(g_crumb.stage == 7 && g_crumb.sub == 0);
  }
  { beginCase("panic_record_caps_and_stamps");
    Breadcrumb b; crumbReset(b); crumbSet(b, 6);
    uint32_t bt[12]; for (int i = 0; i < 12; i++) bt[i] = 0x400D0000u + i;
    crumbRecordPanic(b, 0x400D0123u, bt, 12);
    CHECK(b.panicValid && b.panicPc == 0x400D0123u && b.panicBtLen == 8 && b.panicBt[7] == 0x400D0007u);
    CHECK(b.stage == 6);                                       // the stage is untouched: that is what we report
    crumbRecordPanic(b, 0x1u, nullptr, 0);
    CHECK(b.panicPc == 1 && b.panicBtLen == 0);
  }
  // ---- boot decision: crashDecide(resetCode, pendingVerify, oldCrumb, dumpPresent, dump) ----
  { beginCase("decide_reason_only_crash_is_kept");
    Breadcrumb b; crumbReset(b); crumbSet(b, 5); crumbTaskSet(b, 2);
    CrashBootDecision d = crashDecide(6 /*task wdt*/, false, b, false, nullptr);
    CHECK(d.state.pending && !strcmp(d.reset, "watchdog") && !strcmp(d.state.info.reason, "watchdog"));
    CHECK(d.state.info.stage == 5 && !d.state.info.hasPc && d.state.info.pc == 0 && !strcmp(d.state.info.task, "comms"));
    CHECK(d.crumb.panicValid && d.crumb.panicPc == 0);          // written to RTC: survives a restart before the ack
    CrashBootDecision d2 = crashDecide(3 /*software*/, false, d.crumb, false, nullptr);   // restart before the ack
    CHECK(d2.state.pending && !strcmp(d2.state.info.reason, "watchdog") && d2.state.info.stage == 5);
    CHECK(!strcmp(d2.reset, "software"));                        // this boot's reset stays truthful
    CrashBootDecision d3 = crashDecide(8 /*deepsleep*/, false, d2.crumb, false, nullptr);
    CHECK(d3.state.pending && !strcmp(d3.state.info.reason, "watchdog") && !strcmp(d3.reset, "deepsleep"));
    CrashBootDecision o = crashDecide(0 /*unknown*/, false, b, false, nullptr);
    CHECK(o.state.pending && !strcmp(o.state.info.reason, "other"));
  }
  { beginCase("decide_panic_record_from_handler");
    Breadcrumb b; crumbReset(b); crumbSet(b, 6); crumbSubSet(b, 0); crumbTaskSet(b, 1);
    uint32_t bt[3] = { 0x400D0001u, 0x400D0002u, 0x400D0003u };
    crumbRecordPanic(b, 0x400D0001u, bt, 3);
    CrashBootDecision d = crashDecide(4, false, b, false, nullptr);
    CHECK(d.state.pending && d.state.info.hasPc && d.state.info.pc == 0x400D0001u && d.state.info.btLen == 3);
    CHECK(!strcmp(d.state.info.reason, "panic") && !strcmp(d.state.info.task, "sampler") && d.state.info.stage == 6);
    // task watchdog panics through the handler too: reason follows the reset, not a fixed "panic"
    CrashBootDecision w = crashDecide(6, false, b, false, nullptr);
    CHECK(!strcmp(w.state.info.reason, "watchdog"));
    // re-report on later boots keeps the stage of the crash, not the stage of the new boot
    CrashBootDecision r = crashDecide(3, false, d.crumb, false, nullptr);
    CHECK(r.state.info.stage == 6 && r.state.info.pc == 0x400D0001u && !strcmp(r.state.info.reason, "panic"));
    CHECK(r.crumb.stage == 0);                                   // the live breadcrumb itself starts clean
  }
  { beginCase("decide_panic_then_power_cut_then_dump_found");
    Breadcrumb garbage; memset(&garbage, 0xA5, sizeof garbage);  // RTC lost
    DumpSummary ds; memset(&ds, 0, sizeof ds); ds.pc = 0x42000010u; strcpy(ds.task, "comms");
    ds.bt[0] = 0x42000010u; ds.bt[1] = 0x42000020u; ds.btLen = 2;
    CrashBootDecision d = crashDecide(1 /*poweron*/, false, garbage, true, &ds);
    CHECK(d.state.pending && d.state.dumpHeld && !d.dumpGivenUp);
    CHECK(d.state.info.pc == 0x42000010u && d.state.info.hasPc && d.state.info.btLen == 2 && !strcmp(d.state.info.task, "comms"));
    CHECK(d.state.info.stage == 0 && !strcmp(d.state.info.reason, "poweron") && !strcmp(d.reset, "poweron"));
    JsonDocument j; JsonObject o = j.to<JsonObject>(); crashInfoToJson(d.state.info, o);
    CHECK(o["stage"].isNull());                                   // stage 0 is unknown: null
    CHECK(d.crumb.panicValid && d.crumb.panicPc == 0x42000010u);
    // the dump beats the handler's PC / task / bt, but stage + reason stay
    Breadcrumb b; crumbReset(b); crumbSet(b, 2); crumbSubSet(b, 3); crumbRecordPanic(b, 0x1111u, nullptr, 0);
    CrashBootDecision e = crashDecide(6, false, b, true, &ds);
    CHECK(e.state.info.pc == 0x42000010u && e.state.info.btLen == 2 && !strcmp(e.state.info.task, "comms"));
    CHECK(e.state.info.stage == 2 && e.state.info.sub == 3 && !strcmp(e.state.info.reason, "watchdog"));
    // dump without a summary (unreadable image): still reported
    CrashBootDecision u = crashDecide(1, false, garbage, true, nullptr);
    CHECK(u.state.pending && u.state.dumpHeld && !u.state.info.hasPc);
  }
  { beginCase("decide_acked_then_software_restart_not_pending");
    Breadcrumb b; crumbReset(b); crumbSet(b, 5);
    CrashBootDecision d = crashDecide(4, false, b, false, nullptr);
    CHECK(d.state.pending);
    Breadcrumb live = d.crumb; CrashState st = d.state;
    crashAckApply(live, st, true);
    CHECK(!st.pending && !live.panicValid);
    CrashBootDecision r = crashDecide(3, false, live, false, nullptr);
    CHECK(!r.state.pending);
    JsonDocument j; JsonObject o = j.to<JsonObject>(); crashStateToJson(r.state, o); CHECK(o.size() == 0);
    crashAckApply(live, st, true); CHECK(!st.pending);           // idempotent
  }
  { beginCase("decide_cold_garbage_rtc");
    Breadcrumb g; memset(&g, 0xA5, sizeof g);
    CrashBootDecision d = crashDecide(1, false, g, false, nullptr);
    CHECK(!d.state.pending && crumbValid(d.crumb) && d.crumb.stage == 0 && !d.crumb.panicValid && d.crumb.eraseFails == 0);
    CrashBootDecision p = crashDecide(4, false, g, false, nullptr);   // panic with RTC lost: still reported
    CHECK(p.state.pending && p.state.info.stage == 0 && !p.state.info.hasPc && !strcmp(p.state.info.reason, "panic"));
    Breadcrumb z; memset(&z, 0, sizeof z);
    CrashBootDecision q = crashDecide(1, false, z, false, nullptr);
    CHECK(!q.state.pending && crumbValid(q.crumb));
  }
  { beginCase("decide_ota_pending_verify");
    Breadcrumb b; crumbReset(b); crumbSet(b, 6);
    CrashBootDecision d = crashDecide(3, true, b, false, nullptr);
    CHECK(!strcmp(d.reset, "ota") && !d.state.pending);
    CrashBootDecision p = crashDecide(4, true, b, false, nullptr);   // new image panics on first boot
    CHECK(!strcmp(p.reset, "panic") && p.state.pending);
  }
  { beginCase("decide_brownout_poweron_alone_not_pending");
    Breadcrumb b; crumbReset(b); crumbSet(b, 4);
    CHECK(!crashDecide(9, false, b, false, nullptr).state.pending);
    CHECK(!crashDecide(1, false, b, false, nullptr).state.pending);
    CHECK(!crashDecide(2, false, b, false, nullptr).state.pending);
    CHECK(!strcmp(crashDecide(9, false, b, false, nullptr).reset, "brownout"));
  }
  { beginCase("erase_failure_cap");
    DumpSummary ds; memset(&ds, 0, sizeof ds); ds.pc = 0x42000010u;
    Breadcrumb b; crumbReset(b); crumbSet(b, 5);
    CrashBootDecision d = crashDecide(4, false, b, true, &ds);
    Breadcrumb live = d.crumb; CrashState st = d.state;
    CHECK(st.dumpHeld);
    crashAckApply(live, st, false);                               // erase failed #1: still pending, retry next ack
    CHECK(st.pending && live.panicValid && live.eraseFails == 1);
    crashAckApply(live, st, false);                               // #2
    CHECK(st.pending && live.eraseFails == 2);
    CrashBootDecision r = crashDecide(3, false, live, true, &ds); // restart between: re-reported, count kept
    CHECK(r.state.pending && r.crumb.eraseFails == 2 && !r.dumpGivenUp);
    live = r.crumb; st = r.state;
    crashAckApply(live, st, false);                               // #3: give up, treated as acked
    CHECK(!st.pending && !live.panicValid && live.eraseFails == 3);
    CHECK(crumbEraseFailed(live));
    CrashBootDecision g = crashDecide(3, false, live, true, &ds); // the dump is still there: never re-sent
    CHECK(!g.state.pending && g.dumpGivenUp && g.crumb.eraseFails == 3 && !g.state.dumpHeld);
    // a successful erase resets the count
    Breadcrumb l2; crumbReset(l2); l2.eraseFails = 2; l2.panicValid = 1; CrashState s2; memset(&s2, 0, sizeof s2); s2.pending = true; s2.dumpHeld = true;
    crashAckApply(l2, s2, true);
    CHECK(!s2.pending && l2.eraseFails == 0 && !crumbEraseFailed(l2));
    // no dump held: erase result is irrelevant
    Breadcrumb l3; crumbReset(l3); CrashState s3; memset(&s3, 0, sizeof s3); s3.pending = true; l3.panicValid = 1;
    crashAckApply(l3, s3, true); CHECK(!s3.pending && l3.eraseFails == 0);
  }
  { beginCase("give_up_survives_later_reason_only_ack");
    DumpSummary ds; memset(&ds, 0, sizeof ds); ds.pc = 0x42000010u;
    Breadcrumb b; crumbReset(b); b.eraseFails = 2; crumbSet(b, 5);
    CrashBootDecision d = crashDecide(4, false, b, true, &ds);
    Breadcrumb live = d.crumb; CrashState st = d.state;
    crashAckApply(live, st, false);                               // #3: give up
    CHECK(!st.pending && live.eraseFails == 3);
    CrashBootDecision w = crashDecide(6, false, live, true, &ds); // a new reason-only crash, stuck dump still in flash
    CHECK(w.dumpGivenUp && w.state.pending && !w.state.dumpHeld && w.state.info.pc == 0);
    live = w.crumb; st = w.state;
    crashAckApply(live, st, true);                                // acking it must not forget the stuck dump
    CHECK(!st.pending && live.eraseFails == 3);
    CrashBootDecision r = crashDecide(3, false, live, true, &ds);
    CHECK(!r.state.pending && r.dumpGivenUp);
  }
  { beginCase("record_panic_clears_stale_reason");
    Breadcrumb b; crumbReset(b); crumbSet(b, 4);
    strcpy(b.panicReason, "watchdog");
    crumbRecordPanic(b, 0x400D0001u, nullptr, 0);
    CHECK(b.panicReason[0] == 0);
    CrashBootDecision d = crashDecide(4, false, b, false, nullptr);
    CHECK(!strcmp(d.state.info.reason, "panic"));
  }
  { beginCase("boot_stage_is_the_dead_boots_own");
    Breadcrumb a; crumbReset(a); crumbSet(a, 5); crumbTaskSet(a, 2);              // crash A, left unacked
    CrashBootDecision da = crashDecide(4, false, a, false, nullptr);
    CHECK(da.bootStage == 5 && da.bootSub == 0);
    Breadcrumb live = da.crumb; crumbSet(live, 2); crumbSubSet(live, 3);          // next boot dies in the sampler, sensor 3
    CrashBootDecision db = crashDecide(6, false, live, false, nullptr);
    CHECK(db.state.pending && db.state.info.stage == 5);                          // report keeps A's stage
    CHECK(db.bootStage == 2 && db.bootSub == 3);                                  // guard gets the new crash's stage
    crashApply(db);
    CHECK(crashBootStage() == 2 && crashBootSub() == 3 && crashInfo().stage == 5);
    Breadcrumb g; memset(&g, 0xA5, sizeof g);
    CrashBootDecision dg = crashDecide(4, false, g, false, nullptr);
    CHECK(dg.bootStage == 0 && dg.bootSub == 0);                                  // garbage RTC: unknown
  }
  { beginCase("global_ack_clears_pending_and_rtc_record");
    crumbReset(g_crumb); crumbSet(g_crumb, 5); crumbRecordPanic(g_crumb, 0x400D0555u, nullptr, 0);
    CrashBootDecision d = crashDecide(4, false, g_crumb, false, nullptr);
    crashApply(d);
    CHECK(crashPending() && !strcmp(crashReason(), "panic"));
    JsonDocument j; JsonObject o = j.to<JsonObject>(); crashToJson(o);
    CHECK(std::string(o["pc"] | "") == "0x400d0555");
    crashAcked();
    CHECK(!crashPending() && !g_crumb.panicValid && g_crumb.panicPc == 0);
    JsonDocument j2; JsonObject o2 = j2.to<JsonObject>(); crashToJson(o2); CHECK(o2.size() == 0);
  }

  if (getenv("CRASHTEST_CANARY")) { beginCase("canary"); CHECK(false); }
  printf("\ncrash_host_test: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
