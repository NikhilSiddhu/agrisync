/*
 * Supervisor: task-watchdog users, external (TPL5010) watchdog feed and the
 * liveness rules (plan Task 12, design "Liveness rules" / "Watchdogs").
 *
 * Two layers:
 *   SupCore  - pure decision logic, host-tested, no Arduino/IDF includes.
 *   supBegin / supCheckIn / supTick / supPulseTpl - ESP glue, #ifdef ARDUINO.
 *
 * One action per tick. If several are due the precedence is
 *     SUP_RESTART > SUP_MODEM_POWERCUT > SUP_FEED_TPL > SUP_NONE.
 * (Chosen over a bitmask: the caller stays a plain switch, a due restart can
 * never be lost, and a feed deferred by a cut is delivered on the very next
 * tick; the TPL5010 period is ~2 h so a one-tick delay is harmless.)
 *
 * Liveness: "ack window" starts at the last acked upload. No ack for 6 h ->
 * modem power cut, repeated once per further 6 h (6, 12, 18 h), restart at
 * 24 h. A new ack (lastAckMs value changes) resets everything.
 * A box that has never had an ack passes lastAckMs = 0 and is counted from
 * boot (begin(nowMs)).
 *
 * Never feed the TPL while any task is stuck: a task that has never checked
 * in, or whose last check-in is older than 120 s, blocks SUP_FEED_TPL so the
 * external watchdog resets the box.
 *
 * Wrap safety: every comparison is (uint32_t)(now - t) >= dur. A stamp that is
 * a few ms *ahead* of `now` (another task stamped after the caller sampled
 * millis) gives a huge unsigned difference; supElapsed() treats a stamp up to 60 s ahead as 0.
 */
#pragma once
#include <stdint.h>

enum TaskId { T_SAMPLER, T_COMMS, T_COUNT };
enum SupAction { SUP_NONE, SUP_FEED_TPL, SUP_MODEM_POWERCUT, SUP_RESTART };

static const uint32_t SUP_CHECKIN_MAX_MS = 120000u;           // 120 s
static const uint32_t SUP_CUT_PERIOD_MS  = 6u * 3600000u;     // 6 h
static const uint32_t SUP_RESTART_MS     = 24u * 3600000u;    // 24 h
static const uint32_t SUP_TWDT_MS        = 60000u;            // task watchdog

// ms since `then`, wrap-safe; a `then` slightly in the future reads as 0.
// "Slightly" = up to 60 s ahead; anything older than that is genuinely elapsed,
// so windows stay correct all the way to the 49.7 d wrap.
static inline uint32_t supElapsed(uint32_t now, uint32_t then) {
  uint32_t ahead = (uint32_t)(then - now);
  if (ahead != 0 && ahead <= 60000u) return 0u;
  return (uint32_t)(now - then);
}

struct SupCore {
  volatile uint32_t lastCheckIn[T_COUNT];   // written by tasks, read by loop()
  volatile bool     checkedIn[T_COUNT];     // armed flag: never use 0 as "never"
  uint32_t anchorMs;               // start of the ack window (last ack, or boot)
  uint32_t seenAckMs;              // last lastAckMs value observed
  uint32_t lastCutMs;
  bool     cutDone;                // a cut has fired in this ack window

  void begin(uint32_t nowMs) {
    for (int i = 0; i < T_COUNT; i++) { lastCheckIn[i] = 0; checkedIn[i] = false; }
    anchorMs = nowMs; seenAckMs = 0; lastCutMs = 0; cutDone = false;
  }
  void checkIn(TaskId id, uint32_t nowMs) {
    if ((int)id < 0 || id >= T_COUNT) return;
    lastCheckIn[id] = nowMs; checkedIn[id] = true;
  }
  bool allFresh(uint32_t nowMs) const {
    for (int i = 0; i < T_COUNT; i++)
      if (!checkedIn[i] || supElapsed(nowMs, lastCheckIn[i]) > SUP_CHECKIN_MAX_MS) return false;
    return true;
  }
  SupAction tick(uint32_t nowMs, uint32_t lastAckMs) {
    if (lastAckMs != seenAckMs) {            // a new ack: restart the window
      seenAckMs = lastAckMs; anchorMs = lastAckMs; cutDone = false;
    }
    uint32_t since = supElapsed(nowMs, anchorMs);
    if (since >= SUP_RESTART_MS) return SUP_RESTART;
    if (since >= SUP_CUT_PERIOD_MS &&
        (!cutDone || supElapsed(nowMs, lastCutMs) >= SUP_CUT_PERIOD_MS)) {
      cutDone = true; lastCutMs = nowMs;
      return SUP_MODEM_POWERCUT;
    }
    return allFresh(nowMs) ? SUP_FEED_TPL : SUP_NONE;
  }
};

#ifdef ARDUINO
#include <Arduino.h>
#include <esp_task_wdt.h>
#include "config.h"

static SupCore g_sup;
static esp_task_wdt_user_handle_t g_supUser[T_COUNT];
static bool g_supTwdtOk = true;
// False when the task watchdog could not be set up (Task 13: desk status).
static inline bool supTwdtOk() { return g_supTwdtOk; }

// Call once from setup(), before the tasks start. The TWDT is already running
// under Arduino-ESP32; reconfigure it (or init it if it is not).
static inline void supBegin() {
  g_sup.begin(millis());
  esp_task_wdt_config_t cfg = {};
  cfg.timeout_ms = SUP_TWDT_MS;
  cfg.idle_core_mask = 0;
  cfg.trigger_panic = true;
  esp_err_t e = esp_task_wdt_reconfigure(&cfg);
  if (e != ESP_OK) e = esp_task_wdt_init(&cfg);
  if (e != ESP_OK) {
    g_supTwdtOk = false;
    Serial.printf("SUP: TWDT init failed (%d); task watchdog off\n", (int)e);
  } else {
    static const char *names[T_COUNT] = {"sampler", "comms"};
    for (int i = 0; i < T_COUNT; i++) esp_task_wdt_add_user(names[i], &g_supUser[i]);
  }
  pinMode(PIN_TPL_DONE, OUTPUT);
  digitalWrite(PIN_TPL_DONE, LOW);
}
static inline void supCheckIn(TaskId id) {
  if ((int)id < 0 || id >= T_COUNT) return;
  g_sup.checkIn(id, millis());
  if (g_supTwdtOk) esp_task_wdt_reset_user(g_supUser[id]);
}
static inline SupAction supTick(uint32_t nowMs, uint32_t lastAckMs) {
  return g_sup.tick(nowMs, lastAckMs);
}
// TPL5010 DONE: 1 ms high pulse.
static inline void supPulseTpl() {
  digitalWrite(PIN_TPL_DONE, HIGH);
  delay(1);
  digitalWrite(PIN_TPL_DONE, LOW);
}
#endif  // ARDUINO
