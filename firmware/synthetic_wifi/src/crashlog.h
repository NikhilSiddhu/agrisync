#pragma once
/*
 * crashlog.h - crash breadcrumbs and the crash summary that goes home once (1.7, Task 11).
 *
 * Two parts:
 *   PURE (host-tested, test/crash_host_test.cpp): Breadcrumb, magic check, reset-reason strings,
 *     CrashInfo -> JSON, and the pending / ack state. No hardware. Needs ArduinoJson only.
 *   ESP-ONLY (#ifdef ARDUINO): esp_reset_reason(), the coredump summary, the panic handler.
 *
 * Breadcrumb lives in RTC_NOINIT memory, so it survives panic, watchdog and software resets but
 * holds garbage after a power cut: crumbValid() (magic) tells the two apart. crumb(stage) is cheap
 * and may be called from either task. Stage codes: 1 boot, 2 sample, 3 append, 4 modem-up,
 * 5 post, 6 ota-step, 7 cam. `sub` is a sensor sub-code for Task 12b's stageToGuard(stage, sub);
 * crumb(stage) clears it, so call crumbSub(code) AFTER crumb(2). `task`: 1 sampler, 2 comms.
 *
 * Panic handler (set_arduino_panic_handler) runs in panic context: it only copies the PC and up to
 * 8 backtrace words into the breadcrumb (plain stores: no allocation, no logging, no flash writes).
 * That record is also the fallback when there is no coredump.
 *
 * Pending = an unacked crash exists. crashBegin() (call once, FIRST thing in setup, before
 * crumb(1)) gathers the inputs and applies crashDecide() (pure, host-tested). A crash is pending
 * when the reset was panic|watchdog|other, when RTC holds an unacked record, or when a valid coredump
 * image is in flash (so a power cut before the ack still reports it). A reason-only crash is written
 * to RTC as a record with pc 0, so a restart before the ack does not lose it, and the record keeps the
 * ORIGINAL reason: `crash.reason` stays "panic"/"watchdog" on every re-report, while the payload's
 * top-level `reset` (crashReason()) is always THIS boot's reason, so Task 12b never double-counts.
 * stage 0 (nothing known) is emitted as null. If the coredump erase fails on ack it is retried on the
 * next ack; after 3 failures the crash is treated as acked and crashEraseFailed() stays true (desk
 * status), and the dump is never re-sent. crashToJson(JsonObject) fills the payload's
 * `crash` object while pending. Task 13 calls crashAcked() ONLY after the Pi acked the batch that
 * carried it: it erases the coredump, clears the RTC panic record and the pending flag, so the
 * crash is sent home once. Until then every boot reports it again.
 *
 * JSON: {stage, task, pc, bt:[<=8], reason}. Hex is lowercase "0x%08x" (e.g. "0x400d1a2b").
 * pc and task are null when unknown; bt is [] when unknown. `reason` is the reset string below.
 * Task 12b adds `crash.guard` beside it. Not-pending => the object is left empty.
 *
 * Reset strings (Rootstock contract, 25 Nov): poweron brownout panic watchdog software deepsleep
 * external other ota. `ota` = a software restart on the first boot of a newly applied image
 * (ESP_OTA_IMG_PENDING_VERIFY); a panic or watchdog is never relabelled ota.
 *
 * Debug: compile with -DPS17_DEBUG_PANIC and Task 13 wires crashDebugPanic() to serial 'P'.
 */
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <ArduinoJson.h>

#ifdef ARDUINO
#include <esp_system.h>
#include <esp_ota_ops.h>
#include <esp_attr.h>
#include <esp_core_dump.h>
#include <esp32-hal.h>
#define CRASH_RTC RTC_NOINIT_ATTR
#else
#define CRASH_RTC
#endif

static const uint32_t CRUMB_MAGIC = 0x50533137u;   // "PS17"
static const uint8_t CRASH_BT_MAX = 8;

enum : uint8_t { STG_BOOT = 1, STG_SAMPLE = 2, STG_APPEND = 3, STG_MODEM = 4, STG_POST = 5, STG_OTA = 6, STG_CAM = 7 };

struct Breadcrumb {
  uint32_t magic;
  uint8_t stage, task, sub, panicValid;
  uint32_t lastSeq;
  uint32_t counters[4];
  // The unacked crash record (panicValid): written by the panic handler or by crashDecide(),
  // kept across boots until crashAcked(). The stage/sub/task/reason are those of the CRASH, not of
  // the boot that reports it. panicPc 0 = no PC known (a reason-only crash).
  uint32_t panicPc;
  uint32_t panicBt[CRASH_BT_MAX];
  uint8_t panicBtLen, panicStage, panicSub, eraseFails;   // eraseFails: failed coredump erases (cap 3)
  char panicTask[17];
  char panicReason[12];   // empty until crashDecide() fills it from the reset string
};

inline bool crumbValid(const Breadcrumb &b) { return b.magic == CRUMB_MAGIC; }
inline void crumbReset(Breadcrumb &b) { memset(&b, 0, sizeof b); b.magic = CRUMB_MAGIC; }
inline void crumbArm(Breadcrumb &b) { if (!crumbValid(b)) crumbReset(b); }
inline void crumbSet(Breadcrumb &b, uint8_t stage) { crumbArm(b); b.stage = stage; b.sub = 0; }
inline void crumbSubSet(Breadcrumb &b, uint8_t sub) { crumbArm(b); b.sub = sub; }
inline void crumbTaskSet(Breadcrumb &b, uint8_t task) { crumbArm(b); b.task = task; }
inline void crumbClearPanic(Breadcrumb &b) {   // eraseFails is deliberately kept
  b.panicValid = 0; b.panicPc = 0; b.panicBtLen = 0; b.panicStage = 0; b.panicSub = 0;
  memset(b.panicBt, 0, sizeof b.panicBt); memset(b.panicTask, 0, sizeof b.panicTask); memset(b.panicReason, 0, sizeof b.panicReason);
}
inline bool crumbEraseFailed(const Breadcrumb &b) { return b.eraseFails > 0; }
inline const char *crumbTaskName(uint8_t t) { return t == 1 ? "sampler" : t == 2 ? "comms" : ""; }
// Panic-context safe: plain stores only.
inline void crumbRecordPanic(Breadcrumb &b, uint32_t pc, const uint32_t *bt, unsigned n) {
  if (n > CRASH_BT_MAX) n = CRASH_BT_MAX;
  if (!bt) n = 0;
  b.panicPc = pc;
  for (unsigned i = 0; i < n; i++) b.panicBt[i] = bt[i];
  b.panicBtLen = (uint8_t)n;
  b.panicStage = b.stage; b.panicSub = b.sub;
  memset(b.panicReason, 0, sizeof b.panicReason);   // no stale reason on a new report
  const char *t = crumbTaskName(b.task);
  unsigned i = 0;
  for (; t[i] && i < sizeof b.panicTask - 1; i++) b.panicTask[i] = t[i];
  b.panicTask[i] = 0;
  b.panicValid = 1;
}

// The one breadcrumb the firmware uses.
CRASH_RTC static Breadcrumb g_crumb;
inline void crumb(uint8_t stage) { crumbSet(g_crumb, stage); }
inline void crumbSub(uint8_t sub) { crumbSubSet(g_crumb, sub); }
inline void crumbTask(uint8_t task) { crumbTaskSet(g_crumb, task); }

// ---- reset reason -> contract string. `espReason` is the esp_reset_reason_t number. ----
inline const char *crashResetString(int espReason, bool otaPendingVerify) {
  switch (espReason) {
    case 1: return "poweron";
    case 2: return "external";
    case 3: return otaPendingVerify ? "ota" : "software";
    case 4: return "panic";
    case 5: case 6: case 7: return "watchdog";   // int, task, other wdt
    case 8: return "deepsleep";
    case 9: return "brownout";
    default: return "other";
  }
}
inline bool crashResetIsCrash(const char *r) {
  return !strcmp(r, "panic") || !strcmp(r, "watchdog") || !strcmp(r, "other");
}

// ---- the crash as a plain struct ----
struct CrashInfo {
  bool hasPc;
  uint8_t stage, sub;
  char task[17];
  uint32_t pc;
  uint32_t bt[CRASH_BT_MAX];
  uint8_t btLen;
  char reason[12];
};
inline void crashInfoSetBt(CrashInfo &ci, const uint32_t *bt, unsigned n) {
  if (n > CRASH_BT_MAX) n = CRASH_BT_MAX;
  if (!bt) n = 0;
  for (unsigned i = 0; i < n; i++) ci.bt[i] = bt[i];
  ci.btLen = (uint8_t)n;
}
inline void crashHex(char *out, uint32_t v) { snprintf(out, 11, "0x%08x", (unsigned)v); }
inline void crashInfoToJson(const CrashInfo &ci, JsonObject o) {
  char h[11];
  if (ci.stage) o["stage"] = ci.stage; else o["stage"] = nullptr;   // 0 = unknown
  if (ci.task[0]) o["task"] = (const char *)ci.task; else o["task"] = nullptr;
  if (ci.pc) { crashHex(h, ci.pc); o["pc"] = (const char *)h; } else o["pc"] = nullptr;   // ArduinoJson copies the char*
  JsonArray bt = o["bt"].to<JsonArray>();
  unsigned n = ci.btLen > CRASH_BT_MAX ? CRASH_BT_MAX : ci.btLen;
  for (unsigned i = 0; i < n; i++) { crashHex(h, ci.bt[i]); bt.add(String(h)); }
  o["reason"] = (const char *)ci.reason;
}

// ---- pending / ack state ----
struct CrashState { bool pending; bool dumpHeld; CrashInfo info; };   // dumpHeld: a coredump image must be erased on ack

inline void crashStateAck(CrashState &st) { memset(&st, 0, sizeof st); }
inline void crashStateToJson(const CrashState &st, JsonObject o) { if (st.pending) crashInfoToJson(st.info, o); }

struct DumpSummary { uint32_t pc; char task[17]; uint32_t bt[CRASH_BT_MAX]; uint8_t btLen; };

struct CrashBootDecision {
  char reset[12];        // this boot's reset string: the payload's top-level `reset`
  CrashState state;      // the crash to report (info.reason is the ORIGINAL crash reason)
  Breadcrumb crumb;      // what to put in RTC for this boot (unacked record carried over)
  uint8_t bootStage, bootSub;  // the dead boot's OWN breadcrumb stage/sub (0 = unknown), for Task 12b's guard
  bool dumpGivenUp;      // a coredump is present but its erase failed 3 times: ignored
};

inline void crashCopyStr(char *dst, size_t n, const char *src) {
  size_t i = 0; if (src) for (; src[i] && i < n - 1; i++) dst[i] = src[i];
  dst[i] = 0;
}

// The whole boot decision, pure. Inputs: esp_reset_reason_t number, OTA pending-verify, the RTC
// breadcrumb as found (any garbage), whether a valid coredump image exists and its summary (may be
// null when unreadable).
inline CrashBootDecision crashDecide(int resetCode, bool pendingVerify, const Breadcrumb &old,
                                     bool dumpPresent, const DumpSummary *dump) {
  CrashBootDecision d; memset(&d, 0, sizeof d);
  crashCopyStr(d.reset, sizeof d.reset, crashResetString(resetCode, pendingVerify));
  bool valid = crumbValid(old);
  if (valid) { d.bootStage = old.stage; d.bootSub = old.sub; }
  Breadcrumb &nb = d.crumb;
  crumbReset(nb);
  if (valid) { nb.lastSeq = old.lastSeq; nb.eraseFails = old.eraseFails; memcpy(nb.counters, old.counters, sizeof nb.counters); }
  bool giveUp = dumpPresent && nb.eraseFails >= 3;
  d.dumpGivenUp = giveUp;
  bool useDump = dumpPresent && !giveUp;

  if (valid && old.panicValid) {                       // an unacked record from an earlier boot or the handler
    nb.panicValid = 1; nb.panicPc = old.panicPc; nb.panicBtLen = old.panicBtLen > CRASH_BT_MAX ? CRASH_BT_MAX : old.panicBtLen;
    memcpy(nb.panicBt, old.panicBt, sizeof nb.panicBt);
    nb.panicStage = old.panicStage; nb.panicSub = old.panicSub;
    memcpy(nb.panicTask, old.panicTask, sizeof nb.panicTask); nb.panicTask[sizeof nb.panicTask - 1] = 0;
    memcpy(nb.panicReason, old.panicReason, sizeof nb.panicReason); nb.panicReason[sizeof nb.panicReason - 1] = 0;
    if (!nb.panicReason[0]) crashCopyStr(nb.panicReason, sizeof nb.panicReason, d.reset);
    if (!nb.panicTask[0] && old.task) crashCopyStr(nb.panicTask, sizeof nb.panicTask, crumbTaskName(old.task));
  } else if (crashResetIsCrash(d.reset) || useDump) {  // new crash: stamp what the dead boot was doing
    nb.panicValid = 1;
    if (valid) { nb.panicStage = old.stage; nb.panicSub = old.sub; crashCopyStr(nb.panicTask, sizeof nb.panicTask, crumbTaskName(old.task)); }
    crashCopyStr(nb.panicReason, sizeof nb.panicReason, d.reset);
  }
  if (useDump && dump) {                               // the dump beats the handler's PC / task / bt
    nb.panicValid = 1; nb.panicPc = dump->pc;
    unsigned n = dump->btLen > CRASH_BT_MAX ? CRASH_BT_MAX : dump->btLen;
    memset(nb.panicBt, 0, sizeof nb.panicBt);
    for (unsigned i = 0; i < n; i++) nb.panicBt[i] = dump->bt[i];
    nb.panicBtLen = (uint8_t)n;
    if (dump->task[0]) crashCopyStr(nb.panicTask, sizeof nb.panicTask, dump->task);
  }

  CrashState &st = d.state;
  st.pending = nb.panicValid != 0;
  st.dumpHeld = useDump;
  if (st.pending) {
    CrashInfo &ci = st.info;
    ci.stage = nb.panicStage; ci.sub = nb.panicSub; ci.pc = nb.panicPc; ci.hasPc = nb.panicPc != 0;
    crashCopyStr(ci.task, sizeof ci.task, nb.panicTask);
    crashCopyStr(ci.reason, sizeof ci.reason, nb.panicReason);
    crashInfoSetBt(ci, nb.panicBt, nb.panicBtLen);
  }
  return d;
}

// The ack. `eraseOk` is the coredump erase result (true when no dump is held). A failed erase keeps
// the crash pending to retry on the next ack, and after 3 failures treats it as acked so one crash is
// never re-sent for ever; eraseFails stays set (crashEraseFailed()) and crashDecide() then ignores
// the dump. A good erase clears the count.
inline void crashAckApply(Breadcrumb &crumb, CrashState &st, bool eraseOk) {
  if (!eraseOk && st.dumpHeld) {
    if (crumb.eraseFails < 255) crumb.eraseFails++;
    if (crumb.eraseFails < 3) return;
  } else if (st.dumpHeld) {
    crumb.eraseFails = 0;   // only a real erase clears it: a later reason-only ack must not forget a stuck dump
  }
  crumbClearPanic(crumb);
  crashStateAck(st);
}

static CrashState g_crash;
static char g_crashReason[12] = "poweron";
static uint8_t g_bootStage = 0, g_bootSub = 0;

inline void crashApply(const CrashBootDecision &d) {
  g_crash = d.state;
  crashCopyStr(g_crashReason, sizeof g_crashReason, d.reset);
  g_crumb = d.crumb;
  g_bootStage = d.bootStage; g_bootSub = d.bootSub;
}
inline bool crashPending() { return g_crash.pending; }
inline const char *crashReason() { return g_crashReason; }   // this boot's reset string: the `reset` payload field
inline void crashToJson(JsonObject crash) { crashStateToJson(g_crash, crash); }
inline const CrashInfo &crashInfo() { return g_crash.info; }  // stage + sub of the crash, for Task 12b's stageToGuard()
// The dead boot's own stage/sub (not the carried unacked record's): feed these to stageToGuard().
inline uint8_t crashBootStage() { return g_bootStage; }
inline uint8_t crashBootSub() { return g_bootSub; }
inline bool crashEraseFailed() { return crumbEraseFailed(g_crumb); }   // for the desk status

// ---- ESP-only ----
#ifdef ARDUINO
// Panic context: RTC stores only.
static void crashPanicHandler(arduino_panic_info_t *info, void *) {
  uint32_t bt[CRASH_BT_MAX];
  unsigned n = info->backtrace_len > CRASH_BT_MAX ? CRASH_BT_MAX : info->backtrace_len;
  for (unsigned i = 0; i < n; i++) bt[i] = info->backtrace[i];
  crumbArm(g_crumb);
  crumbRecordPanic(g_crumb, (uint32_t)(uintptr_t)info->pc, bt, n);
}

inline bool crashEraseDump() { return esp_core_dump_image_erase() == ESP_OK; }

// Gather the inputs, decide (pure), apply.
inline void crashBegin() {
  esp_ota_img_states_t ost;
  bool pv = false;
  const esp_partition_t *run = esp_ota_get_running_partition();
  if (run && esp_ota_get_state_partition(run, &ost) == ESP_OK) pv = (ost == ESP_OTA_IMG_PENDING_VERIFY);
  bool present = false;
  DumpSummary ds; memset(&ds, 0, sizeof ds);
  bool haveSummary = false;
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF
  if (esp_core_dump_image_check() == ESP_OK) {
    present = true;
    esp_core_dump_summary_t *s = (esp_core_dump_summary_t *)malloc(sizeof *s);   // boot time, not panic context
    if (s) {
      if (esp_core_dump_get_summary(s) == ESP_OK) {
        haveSummary = true;
        ds.pc = s->exc_pc;
        s->exc_task[sizeof s->exc_task - 1] = 0;
        crashCopyStr(ds.task, sizeof ds.task, s->exc_task);
#if CONFIG_IDF_TARGET_ARCH_XTENSA
        unsigned n = s->exc_bt_info.depth > CRASH_BT_MAX ? CRASH_BT_MAX : s->exc_bt_info.depth;
        for (unsigned i = 0; i < n; i++) ds.bt[i] = s->exc_bt_info.bt[i];
        ds.btLen = (uint8_t)n;
#endif
      }
      free(s);
    }
  }
#endif
  crashApply(crashDecide((int)esp_reset_reason(), pv, g_crumb, present, haveSummary ? &ds : nullptr));
  set_arduino_panic_handler(crashPanicHandler, nullptr);
  crumb(STG_BOOT);
}
#else
inline bool crashEraseDump() { return true; }
#endif

// Call ONLY after the Pi acked the batch that carried the crash. Sent home once.
inline void crashAcked() {
  bool ok = !g_crash.dumpHeld || crashEraseDump();
  crashAckApply(g_crumb, g_crash, ok);
}

#if defined(ARDUINO) && defined(PS17_DEBUG_PANIC)
// Task 13 wires this to serial 'P'. Deliberate crash to prove the path on the bench.
inline void crashDebugPanic() {
  volatile int *p = nullptr;
  *p = 1;
}
#endif
