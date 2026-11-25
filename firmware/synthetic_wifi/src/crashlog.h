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
 * crumb(1)) snapshots the crash, so it becomes pending when the reset was panic|watchdog|other,
 * when the breadcrumb holds an unacked panic record, or when a valid coredump image is in flash
 * (so a power cut before the ack still reports it). crashToJson(JsonObject) fills the payload's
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
  uint32_t panicPc;
  uint32_t panicBt[CRASH_BT_MAX];
  uint8_t panicBtLen;
};

inline bool crumbValid(const Breadcrumb &b) { return b.magic == CRUMB_MAGIC; }
inline void crumbReset(Breadcrumb &b) { memset(&b, 0, sizeof b); b.magic = CRUMB_MAGIC; }
inline void crumbArm(Breadcrumb &b) { if (!crumbValid(b)) crumbReset(b); }
inline void crumbSet(Breadcrumb &b, uint8_t stage) { crumbArm(b); b.stage = stage; b.sub = 0; }
inline void crumbSubSet(Breadcrumb &b, uint8_t sub) { crumbArm(b); b.sub = sub; }
inline void crumbTaskSet(Breadcrumb &b, uint8_t task) { crumbArm(b); b.task = task; }
inline void crumbClearPanic(Breadcrumb &b) {
  b.panicValid = 0; b.panicPc = 0; b.panicBtLen = 0; memset(b.panicBt, 0, sizeof b.panicBt);
}
// Panic-context safe: plain stores only.
inline void crumbRecordPanic(Breadcrumb &b, uint32_t pc, const uint32_t *bt, unsigned n) {
  if (n > CRASH_BT_MAX) n = CRASH_BT_MAX;
  if (!bt) n = 0;
  b.panicPc = pc;
  for (unsigned i = 0; i < n; i++) b.panicBt[i] = bt[i];
  b.panicBtLen = (uint8_t)n;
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
  o["stage"] = ci.stage;
  if (ci.task[0]) o["task"] = (const char *)ci.task; else o["task"] = nullptr;
  if (ci.hasPc) { crashHex(h, ci.pc); o["pc"] = (const char *)h; } else o["pc"] = nullptr;   // ArduinoJson copies the char*
  JsonArray bt = o["bt"].to<JsonArray>();
  unsigned n = ci.btLen > CRASH_BT_MAX ? CRASH_BT_MAX : ci.btLen;
  for (unsigned i = 0; i < n; i++) { crashHex(h, ci.bt[i]); bt.add(String(h)); }
  o["reason"] = (const char *)ci.reason;
}

// ---- pending / ack state ----
struct CrashState { bool pending; CrashInfo info; };

inline const char *crumbTaskName(uint8_t t) { return t == 1 ? "sampler" : t == 2 ? "comms" : ""; }

inline void crashStateFromBoot(CrashState &st, const char *reason, const Breadcrumb &b) {
  memset(&st, 0, sizeof st);
  bool valid = crumbValid(b);
  strncpy(st.info.reason, reason, sizeof st.info.reason - 1);
  if (valid) {
    st.info.stage = b.stage; st.info.sub = b.sub;
    strncpy(st.info.task, crumbTaskName(b.task), sizeof st.info.task - 1);
    if (b.panicValid) {
      st.info.hasPc = true; st.info.pc = b.panicPc;
      crashInfoSetBt(st.info, b.panicBt, b.panicBtLen);
    }
  }
  st.pending = crashResetIsCrash(reason) || (valid && b.panicValid);
}
// A valid coredump image: its summary beats the breadcrumb's PC / task / bt, and marks pending.
inline void crashStateApplyDump(CrashState &st, uint32_t pc, const char *task, const uint32_t *bt, unsigned n) {
  st.pending = true;
  st.info.hasPc = true; st.info.pc = pc;
  if (task && task[0]) { strncpy(st.info.task, task, sizeof st.info.task - 1); st.info.task[sizeof st.info.task - 1] = 0; }
  crashInfoSetBt(st.info, bt, n);
}
inline void crashStateAck(CrashState &st) { memset(&st, 0, sizeof st); }
inline void crashStateToJson(const CrashState &st, JsonObject o) { if (st.pending) crashInfoToJson(st.info, o); }

static CrashState g_crash;
static char g_crashReason[12] = "poweron";

inline bool crashPending() { return g_crash.pending; }
inline const char *crashReason() { return g_crashReason; }   // the `reset` payload field
inline void crashToJson(JsonObject crash) { crashStateToJson(g_crash, crash); }
inline const CrashInfo &crashInfo() { return g_crash.info; }  // stage + sub for Task 12b's stageToGuard()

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

inline void crashEraseDump() { esp_core_dump_image_erase(); }

inline void crashBegin() {
  esp_reset_reason_t rr = esp_reset_reason();
  esp_ota_img_states_t ost;
  bool pv = false;
  const esp_partition_t *run = esp_ota_get_running_partition();
  if (run && esp_ota_get_state_partition(run, &ost) == ESP_OK) pv = (ost == ESP_OTA_IMG_PENDING_VERIFY);
  const char *reason = crashResetString((int)rr, pv);
  strncpy(g_crashReason, reason, sizeof g_crashReason - 1);
  crashStateFromBoot(g_crash, reason, g_crumb);
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF
  if (esp_core_dump_image_check() == ESP_OK) {
    esp_core_dump_summary_t *s = (esp_core_dump_summary_t *)malloc(sizeof *s);   // boot time, not panic context
    if (s) {
      if (esp_core_dump_get_summary(s) == ESP_OK) {
        uint32_t bt[CRASH_BT_MAX]; unsigned n = 0;
#if CONFIG_IDF_TARGET_ARCH_XTENSA
        n = s->exc_bt_info.depth > CRASH_BT_MAX ? CRASH_BT_MAX : s->exc_bt_info.depth;
        for (unsigned i = 0; i < n; i++) bt[i] = s->exc_bt_info.bt[i];
#endif
        s->exc_task[sizeof s->exc_task - 1] = 0;
        crashStateApplyDump(g_crash, s->exc_pc, s->exc_task, bt, n);
      } else {
        g_crash.pending = true;   // an image exists but is unreadable: still report the crash
      }
      free(s);
    }
  }
#endif
  // Fresh breadcrumb for this boot, but keep an unacked panic record (cleared by crashAcked()).
  Breadcrumb keep = g_crumb; bool had = crumbValid(keep) && keep.panicValid;
  crumbReset(g_crumb);
  if (had && g_crash.pending) {
    g_crumb.panicValid = keep.panicValid; g_crumb.panicPc = keep.panicPc;
    g_crumb.panicBtLen = keep.panicBtLen; memcpy(g_crumb.panicBt, keep.panicBt, sizeof keep.panicBt);
  }
  g_crumb.lastSeq = crumbValid(keep) ? keep.lastSeq : 0;
  set_arduino_panic_handler(crashPanicHandler, nullptr);
  crumb(STG_BOOT);
}
#else
inline void crashEraseDump() {}
// Host: same entry point, fed explicitly by tests via crashStateFromBoot.
#endif

// Call ONLY after the Pi acked the batch that carried the crash. Sent home once.
inline void crashAcked() {
  crashEraseDump();
  crumbClearPanic(g_crumb);
  crashStateAck(g_crash);
}

#if defined(ARDUINO) && defined(PS17_DEBUG_PANIC)
// Task 13 wires this to serial 'P'. Deliberate crash to prove the path on the bench.
inline void crashDebugPanic() {
  volatile int *p = nullptr;
  *p = 1;
}
#endif
