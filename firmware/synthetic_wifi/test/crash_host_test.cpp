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
  { beginCase("pending_lifecycle_acked_once");
    Breadcrumb b; crumbReset(b); crumbSet(b, 5); crumbTaskSet(b, 2);
    uint32_t bt[2] = { 0x400D0001u, 0x400D0002u };
    crumbRecordPanic(b, 0x400D0001u, bt, 2);
    CrashState st; memset(&st, 0, sizeof st);
    crashStateFromBoot(st, "panic", b);
    CHECK(st.pending);
    CHECK(st.info.stage == 5 && st.info.hasPc && st.info.pc == 0x400D0001u && st.info.btLen == 2);
    CHECK(!strcmp(st.info.task, "comms") && !strcmp(st.info.reason, "panic"));
    JsonDocument d; JsonObject o = d.to<JsonObject>(); crashStateToJson(st, o);
    CHECK(o["stage"].as<int>() == 5 && std::string(o["reason"] | "") == "panic");
    crashStateAck(st);
    CHECK(!st.pending);
    JsonDocument d2; JsonObject o2 = d2.to<JsonObject>(); crashStateToJson(st, o2);
    CHECK(o2.size() == 0);                                     // nothing is sent a second time
    crashStateAck(st); CHECK(!st.pending);                     // idempotent
  }
  { beginCase("dump_overrides_breadcrumb");
    Breadcrumb b; crumbReset(b); crumbSet(b, 2); crumbSubSet(b, 3);
    crumbRecordPanic(b, 0x1111u, nullptr, 0);
    CrashState st; memset(&st, 0, sizeof st);
    crashStateFromBoot(st, "watchdog", b);
    uint32_t bt[3] = { 0x42000010u, 0x42000020u, 0x42000030u };
    crashStateApplyDump(st, 0x42000010u, "sampler", bt, 3);
    CHECK(st.pending && st.info.pc == 0x42000010u && st.info.btLen == 3 && !strcmp(st.info.task, "sampler"));
    CHECK(st.info.stage == 2 && st.info.sub == 3);             // stage + sub still from the breadcrumb
    CHECK(!strcmp(st.info.reason, "watchdog"));
    // a dump with no preceding crash reset (e.g. power cut before the ack) is still pending
    CrashState s2; memset(&s2, 0, sizeof s2);
    Breadcrumb inv; memset(&inv, 0xA5, sizeof inv);
    crashStateFromBoot(s2, "poweron", inv);
    CHECK(!s2.pending);
    crashStateApplyDump(s2, 0x42000099u, "comms", nullptr, 0);
    CHECK(s2.pending && s2.info.pc == 0x42000099u && !strcmp(s2.info.reason, "poweron") && s2.info.stage == 0);
  }
  { beginCase("benign_resets_not_pending");
    const char *ok[] = { "poweron", "software", "deepsleep", "external", "ota", "brownout" };
    for (const char *r : ok) {
      Breadcrumb b; crumbReset(b); crumbSet(b, 4);
      CrashState st; memset(&st, 0, sizeof st);
      crashStateFromBoot(st, r, b);
      if (st.pending) printf("  %s wrongly pending\n", r);
      CHECK(!st.pending);
    }
    const char *bad[] = { "panic", "watchdog", "other" };
    for (const char *r : bad) {
      Breadcrumb b; crumbReset(b); crumbSet(b, 4);
      CrashState st; memset(&st, 0, sizeof st);
      crashStateFromBoot(st, r, b);
      CHECK(st.pending && st.info.stage == 4);
    }
    // a crash reset with an invalid (never armed) breadcrumb is still reported, stage 0
    Breadcrumb inv; memset(&inv, 0xA5, sizeof inv);
    CrashState st; memset(&st, 0, sizeof st);
    crashStateFromBoot(st, "panic", inv);
    CHECK(st.pending && st.info.stage == 0 && !st.info.hasPc);
  }
  { beginCase("unacked_crash_survives_second_boot");
    // boot 1 crashes; boot 2 (software restart) has not been acked yet: the RTC panic record is kept
    // until crashAcked(), so the same crash is reported again from the breadcrumb alone.
    Breadcrumb b; crumbReset(b); crumbSet(b, 3);
    crumbRecordPanic(b, 0x400D0777u, nullptr, 0);
    CrashState st; memset(&st, 0, sizeof st);
    crashStateFromBoot(st, "software", b);
    CHECK(st.pending && st.info.pc == 0x400D0777u);            // panic record present => still unacked
    crashStateAck(st);
    crumbClearPanic(b);                                        // what crashAcked() also does to the RTC record
    CrashState st2; memset(&st2, 0, sizeof st2);
    crashStateFromBoot(st2, "software", b);
    CHECK(!st2.pending);
  }

  { beginCase("global_ack_clears_pending_and_rtc_record");
    crumbReset(g_crumb); crumbSet(g_crumb, 5); crumbRecordPanic(g_crumb, 0x400D0555u, nullptr, 0);
    crashStateFromBoot(g_crash, "panic", g_crumb);
    CHECK(crashPending());
    JsonDocument d; JsonObject o = d.to<JsonObject>(); crashToJson(o);
    CHECK(std::string(o["pc"] | "") == "0x400d0555");
    crashAcked();
    CHECK(!crashPending() && !g_crumb.panicValid && g_crumb.panicPc == 0);
    JsonDocument d2; JsonObject o2 = d2.to<JsonObject>(); crashToJson(o2); CHECK(o2.size() == 0);
  }

  if (getenv("CRASHTEST_CANARY")) { beginCase("canary"); CHECK(false); }
  printf("\ncrash_host_test: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
