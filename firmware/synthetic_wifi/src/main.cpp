/*
 * Board A, Phytoplex 1.7 (Task 13): two tasks and a supervisor.
 *
 *   sampler  priority 3, core 1, 8 KB   every interval_s: sensors -> Reading -> queue
 *   comms    priority 2, core 0, 12 KB  every upload_s: modem up -> batch -> POST -> reply ->
 *                                       settings / OTA / time / acks -> photo -> modem sleep
 *   loop()   the supervisor at 1 Hz (TPL5010 feed, 6 h modem cut, 24 h restart) and the desk
 *            serial commands (? D K M B P W C).
 *
 * Locks. fsLock (a FreeRTOS mutex, not recursive) guards LittleFS; every queue.h call takes it.
 * g_shMutex guards the state the two tasks share: the clock (TimeQ), the settings, the power
 * calibration, the load interlock, the crash record, the ota_state string and the modem steps.
 * Neither is held while the other is taken, except fsLock inside g_shMutex never (keep it so).
 *
 * Secrets. The device key is read from NVS ps17/hkey (64 hex, written by provisioning). It is
 * never printed: `?` says "stored" or "MISSING".
 *
 * Transport. TRANSPORT=2 is the field: the A7670C (modem.h) under the modemctl.h ladder.
 * TRANSPORT=1 is the bench (env bench_wifi): the same 1.7 calls over WiFi to mock_server.py
 * (wifilink.h). Both links share link17.h (signing, checks, the Date rule); everything above the
 * link is the same code, and only the power-up, cut and ladder steps differ (#if TRANSPORT below).
 */
#include <Arduino.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <esp_bt.h>
#include <esp_idf_version.h>
#include <esp_pm.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <math.h>

#include "sdkconfig.h"

#include "config.h"
#include "crashguard.h"
#include "crashlog.h"
#include "lost.h"
#include "mainlogic.h"
#include "modem.h"
#include "modemctl.h"
#include "power.h"
#include "queue.h"
#include "record.h"
#include "reply.h"
#include "sensors.h"
#include "settings.h"
#include "supervisor.h"
#include "timeq.h"
#include "trial.h"
#include "ota.h"
#include "ota_glue.h"
#include "keys_pub.h"   // AGRISYNC_KEYS_TEST, for the #error below

#ifndef PROV_SEQ0
#error "PROV_SEQ0 is required (no default): export PROV_SEQ0=<next_seq from box_status.py> before pio run"
#endif
static_assert((PROV_SEQ0 + 0) >= 1, "PROV_SEQ0 must be set to the Pi's next_seq (>= 1)");

/*
 * Bench fault images (T18 bench, T19 R5-R7 gate). tools/build_env.py defines at most one
 * BENCH_FAULT_<NAME> from BENCH_FAULT=..., and only for env bench_wifi or cell_bench; a field env
 * refuses it, so none of the fault code below is compiled into a field image
 * (test/fault_guard_check.py proves every use sits inside a positive #if defined(BENCH_...) guard
 * with no #else / #elif). A fault image says so loudly in the boot banner and in `?`.
 *   ctor_abort  a global constructor calls abort() before setup() (B2)
 *   setup_hang  setup() hangs before the tasks start; the task watchdog resets it (B3)
 *   bad_host    every link call goes to invalid.invalid, a reserved name that never resolves (B4)
 *   bad_chunk   every OTA chunk GET path is mangled, so each fetch fails and the trial's path check
 *               (TRIAL_OTA_PATH_OK) is never met (B5)
 */
#if (defined(BENCH_FAULT_CTOR_ABORT) + defined(BENCH_FAULT_SETUP_HANG) + defined(BENCH_FAULT_BAD_HOST) + \
     defined(BENCH_FAULT_BAD_CHUNK)) > 1
#error "at most one bench fault per image (build_env.py sets one)"
#endif
// One positive #if per name, no #elif / #else (fault_guard_check.py refuses them in a bench group).
#if defined(BENCH_FAULT_CTOR_ABORT)
#define BENCH_FAULT_NAME "ctor_abort"
#endif
#if defined(BENCH_FAULT_SETUP_HANG)
#define BENCH_FAULT_NAME "setup_hang"
#endif
#if defined(BENCH_FAULT_BAD_HOST)
#define BENCH_FAULT_NAME "bad_host"
#endif
#if defined(BENCH_FAULT_BAD_CHUNK)
#define BENCH_FAULT_NAME "bad_chunk"
#endif
// A cellular image with a fault or a bench host must be a cell_bench image (BENCH_IMAGE, its banner
// and `?` line): build_env.py only sets them there; this stops a hand-made -D reaching a field image.
#if TRANSPORT == 2 && (defined(BENCH_FAULT_CTOR_ABORT) || defined(BENCH_FAULT_SETUP_HANG) || \
     defined(BENCH_FAULT_BAD_HOST) || defined(BENCH_FAULT_BAD_CHUNK) || defined(BENCH_CELL_HOST)) && \
     !defined(BENCH_IMAGE)
#error "a cellular bench fault or bench host is for -e cell_bench only (its bench image banner)"
#endif
// A cellular image built with the TEST keys must be a bench image (BENCH_IMAGE: banner, `?` line,
// sign_release.py refuses it). build_env.py stops such a field build first; this is the backstop.
#if TRANSPORT == 2 && defined(AGRISYNC_KEYS_TEST) && !defined(BENCH_IMAGE)
#error "the TEST keys (keys_pub.h) are for bench images only: make the field header (INSTALL.md 19.3-19.5)"
#endif
#if !defined(FIRMWARE_VERSION) || !defined(DEVICE_ID) || !defined(CELL_HOST)
#error "FIRMWARE_VERSION, DEVICE_ID and CELL_HOST come from tools/build_env.py (extra_scripts): it did not run"
#endif
#if defined(BENCH_FAULT_NAME)
#define BENCH_FAULT_BANNER "*** BENCH FAULT " BENCH_FAULT_NAME ": bench test image, never for the field ***"
#endif
// envs cell_bench and bench_fs_selftest (build_env.py): always BENCH_IMAGE; BENCH_CELL_HOST (also
// CELL_HOST) when a bench host is named. Both say so in the boot banner and in `?`, as the faults do.
#if defined(BENCH_IMAGE)
#if defined(BENCH_FS_SELFTEST)
#define BENCH_IMAGE_BANNER "*** BENCH IMAGE bench_fs_selftest: bench test image, never for the field ***"
#else
#define BENCH_IMAGE_BANNER "*** BENCH IMAGE cell_bench: bench test image, never for the field ***"
#endif
#endif
#if defined(BENCH_CELL_HOST)
#define BENCH_CELL_HOST_BANNER "*** BENCH HOST " BENCH_CELL_HOST ": bench test image, never for the field ***"
#endif

#if defined(BENCH_FAULT_CTOR_ABORT)
#include <esp_rom_sys.h>
// Runs during C++ static init, before setup() and before Serial: the ROM printf still reaches UART0.
struct BenchFaultCtorAbort {
  BenchFaultCtorAbort() {
    esp_rom_printf("\n" BENCH_FAULT_BANNER "\nabort() in a global constructor\n");
    abort();
  }
};
static BenchFaultCtorAbort s_benchFaultCtorAbort;
#endif

#if !defined(TRANSPORT) || (TRANSPORT != 1 && TRANSPORT != 2)
#error "TRANSPORT must be 2 (the field, cellular) or 1 (bench WiFi, env bench_wifi)"
#endif
#if TRANSPORT == 1
#if !defined(WIFI_SSID) || !defined(WIFI_PASSWORD) || !defined(PI_HOST)
#error "bench_wifi needs WIFI_SSID, WIFI_PASSWORD and PI_HOST (Mac IP:port) in the environment"
#endif
/* Included through a macro so PlatformIO's LDF (chain mode reads #includes past #if) does not
   pull WiFi/HTTPClient into the field image; bench_wifi names them in lib_deps instead. */
#define BENCH_LINK_H "wifilink.h"
#include BENCH_LINK_H
#endif

static_assert(ML_ELONG == MODEM_ELONG, "mainlogic.h and modemctl.h disagree on ELONG");
static_assert(ML_EARG == MODEM_EARG, "mainlogic.h and modemctl.h disagree on EARG");
static_assert(ML_ETOOBIG == MODEM_ETOOBIG, "mainlogic.h and modemctl.h disagree on ETOOBIG");

#ifndef CAM_EN_ON
#define CAM_EN_ON HIGH   // Board B supply switch ON level; the bench confirms (Task 17)
#endif
#include "camctl.h"   // after CAM_EN_ON: its chGpio reads the same level
static_assert(ML_CAM_NEVER == CAM_NEVER, "mainlogic.h and camctl.h disagree on NEVER");
static_assert(ML_CAM_NAME_MAX == CAM_NAME_MAX, "the /photo name must fit photoService's name[48]");
static_assert(ML_CAM_B64_MAX == PHOTORX_B64_MAX, "the /photo cap must be the link's photo body cap");
static_assert(ML_CAM_FS_RESERVE >= Q_MIN_FREE, "a photo must never eat the queue's free space");
static_assert(mlB64Len(CAM_JPEG_MAX) <= ML_CAM_B64_MAX, "camctl's JPEG cap must fit the /photo cap");

// initArduino() marks a pending image valid at boot unless this returns true: trial.h decides.
extern "C" bool verifyRollbackLater() { return true; }

// ------------------------------------------------------------------ locks
static SemaphoreHandle_t g_fsMutex = nullptr;
static SemaphoreHandle_t g_shMutex = nullptr;
static TaskHandle_t g_samplerTask = nullptr;
static TaskHandle_t g_commsTask = nullptr;
static volatile bool g_stallSampler = false;   // desk W: the sampler stops checking in

void fsLock() {
  if (!g_fsMutex) return;
  uint32_t start = millis();
  while (xSemaphoreTake(g_fsMutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
    if (!fsWaitFeed((uint32_t)(millis() - start))) continue;   // a 10 min holder is a real hang
    TaskHandle_t me = xTaskGetCurrentTaskHandle();
    if (me == g_samplerTask && !g_stallSampler) supCheckIn(T_SAMPLER);
    else if (me == g_commsTask) supCheckIn(T_COMMS);
  }
}
void fsUnlock() {
  if (g_fsMutex) xSemaphoreGive(g_fsMutex);
}

struct Sh {
  Sh() { if (g_shMutex) xSemaphoreTake(g_shMutex, portMAX_DELAY); }
  ~Sh() { if (g_shMutex) xSemaphoreGive(g_shMutex); }
};

// ------------------------------------------------------------------ time bases (G1)
static inline uint64_t upMs() { return (uint64_t)esp_timer_get_time() / 1000ull; }
static inline uint32_t upS() { return (uint32_t)((uint64_t)esp_timer_get_time() / 1000000ull); }
static inline uint32_t sinceBootMs() { uint64_t m = upMs(); return m > UINT32_MAX ? UINT32_MAX : (uint32_t)m; }

// ------------------------------------------------------------------ modem
#if TRANSPORT == 1
static WifiLink g_modem(WIFI_SSID, WIFI_PASSWORD);   // bench: the same 1.7 calls over WiFi
#define TRANSPORT_HOST PI_HOST
#else
struct GuardedOps : ModemLinkOps {
  explicit GuardedOps(Modem &mm) : ModemLinkOps(mm) {}
  void restart() override {
    if (restartAllowed(trialActive())) { Serial.println("[modem] restart rung"); delay(100); ESP.restart(); }
    else Serial.println("[modem] restart rung held: trial running");
  }
};
static Modem g_modem(Serial2, PIN_MODEM_RX, PIN_MODEM_TX, CELL_APN);
static GuardedOps g_ops(g_modem);
#define TRANSPORT_HOST CELL_HOST
#endif
// LINK_HOST is TRANSPORT_HOST in every image but bad_host: one #if, so the fault host cannot leak
// out of its guard (test/glue_check.py preprocesses this and proves it for both transports).
#if defined(BENCH_FAULT_BAD_HOST)
#define LINK_HOST "invalid.invalid"   // RFC 6761: .invalid never resolves
#else
#define LINK_HOST TRANSPORT_HOST
#endif
RTC_NOINIT_ATTR static ModemCtl g_mctl;
RTC_NOINIT_ATTR static BrownoutRtc g_brown;
RTC_NOINIT_ATTR static HeartbeatRtc g_hb;

// ------------------------------------------------------------------ shared state
static TimeQ g_tq;                       // sh
static BoxSettings g_set, g_eff;         // sh
static BoxSettings s_camSet;             // comms only: camBind's copy of g_set, rebound on every apply
static CamHw s_camHw;                    // comms only: camctl keeps a pointer to it
static PowerCal g_pcal;                  // sh
static Loads g_loads;                    // sh
static char g_steps[MODEM_STEPS_JSON_MAX] = "{}";   // sh
static char g_otaPub[48] = "";           // sh: the ota_state to report ("" = null)
static uint8_t g_otaKind = 0;            // sh: 1 trial report, 2 otaReport, 3 ok after trial
static Carriers g_carry;                 // sh: first seqs that carried g_otaPub / the pending crash

static SeqAllocator g_seq;
static volatile uint32_t g_lastSeq = 0;
static uint32_t g_boots = 0;
static char g_key[65] = "";
static bool g_keyOk = false;
static char g_core[16] = "";
static char g_idf[24] = "";
static char g_imei[24] = "", g_iccid[32] = "", g_mfw[48] = "";

static volatile uint8_t g_pstate = 0;
static volatile int16_t g_panelMv = -1;          // calibrated panel for camDue; -1: absent
static volatile uint16_t g_restMv = 0;           // 0: unknown
static volatile uint32_t g_lastValidMs = 0;      // last accepted resting sample (boot time until one)
static volatile bool g_validArmed = false;
static volatile uint32_t g_lastTxMs = 0;
static volatile bool g_txSeen = false;
static volatile int32_t g_rssi = READING_NO_INT;
static volatile bool g_healthy = false;
static volatile uint32_t g_lastAckMs = 0;        // 0: never
static volatile bool g_cutReq = false;
static volatile bool g_rebootPending = false;
static volatile bool g_pauseReq = false, g_paused = false;
static volatile uint32_t g_deskHoldMs = 0;       // desk M/B: comms leaves the switches alone 10 min
static volatile bool g_deskHold = false;
static BootGate g_gate;
static RestRing g_ring;                          // sampler only

static void publishSteps() {
  char tmp[MODEM_STEPS_JSON_MAX];
  if (!modemStepsJson(g_mctl, tmp, sizeof tmp)) return;
  Sh l;
  strlcpy(g_steps, tmp, sizeof g_steps);
}

static void offerDate(const char *d) {
  if (!d || !*d) return;
  int64_t e = parseHttpDate(d);
  if (e <= 0) return;
  uint64_t um = upMs();
  Sh l;
  timeOffer(g_tq, e, TS_DATE, tqNow(g_tq, um), um);
}

// ================================================================== sampler
static void appendf(char *buf, size_t cap, size_t &n, bool &ok, const char *fmt, ...) {
  if (!ok) return;
  va_list ap;
  va_start(ap, fmt);
  int w = vsnprintf(buf + n, cap - n, fmt, ap);
  va_end(ap);
  if (w < 0 || (size_t)w >= cap - n) { ok = false; return; }
  n += (size_t)w;
}

static void sampleOnce() {
  static char buf[Q_MAX_JSON + 1];
  uint32_t now = millis();
  crumbTask(1);
  crumb(STG_SAMPLE);

  BoxSettings set;
  PowerCal cal;
  {
    Sh l;
    set = g_set;
    cal = g_pcal;
  }
  Reading r;
  sensorsSample(r, set, now);

  // Calibrated battery and panel (Task 10).
  const SensorsRaw &raw = sensorsRaw();
  uint16_t battMv = 0;
  if (!isnan(raw.batt_mv) && raw.batt_mv > 0 && raw.batt_mv < 65535.0f) {
    battMv = calMv((uint16_t)lroundf(raw.batt_mv), cal.battGain);
    r.battery_v = battMv / 1000.0f;
  }
  int16_t panelMv = -1;
  if (!isnan(raw.panel_mv) && raw.panel_mv >= 0 && raw.panel_mv < 65535.0f) {
    uint16_t pm = calMv((uint16_t)lroundf(raw.panel_mv), cal.panelGain);
    r.panel_v = pm / 1000.0f;
    panelMv = pm > 32767 ? 32767 : (int16_t)pm;
  }
  g_panelMv = panelMv;

  // Resting battery and power state.
  uint8_t h0 = g_ring.head;
  g_ring.push(battMv, now, g_lastTxMs, g_txSeen);
  if (g_ring.head != h0) { g_lastValidMs = now; g_validArmed = true; }
  uint16_t rest = g_ring.resting();
  uint8_t st;
  if (powerUnknown(rest, g_validArmed, g_lastValidMs, now)) {
    g_restMv = 0;
    st = powerStateUnknown(g_pstate, (uint32_t)(now - g_lastValidMs));
  } else {
    g_restMv = rest;
    st = powerState(rest, g_pstate, set);
  }
  if (st != g_pstate) Serial.printf("[power] state %u -> %u (rest %u mV)\n", g_pstate, st, rest);
  g_pstate = st;
  BoxSettings eff;
  {
    Sh l;
    powerApply(st, g_set, g_eff);
    eff = g_eff;
  }

  uint32_t seq = g_seq.next();
  if (g_seq.lastSaveFailed()) Serial.println("[seq] seq_hi save failed: retried on the next reading");
  if (g_seq.corruptSeen()) Serial.println("[seq] seq ceiling or corrupt seq_hi");
  g_lastSeq = seq;

  r.device_id = DEVICE_ID;
  r.firmware = FIRMWARE_VERSION;
  r.core = g_core;
  r.idf = g_idf;
  r.boot = g_boots;
  r.up_s = upS();
  r.seq = seq;
  r.power_state = st;
  {
    Sh l;
    int64_t nowE = tqNow(g_tq, upMs());
    int64_t sa = monotonicSampledAt(g_tq, nowE);
    r.sampled_at = sa > 0 ? (uint32_t)sa : 0;
    r.tq = tqName(g_tq, nowE);
    r.ts_src = tsSrcName(g_tq);
    int32_t age = tqSyncAgeS(g_tq, nowE);
    r.sync_age_s = age == TQ_NO_AGE ? READING_NO_INT : age;
  }
  r.rssi = g_rssi;
  r.free_heap = ESP.getFreeHeap();
  r.min_heap = ESP.getMinFreeHeap();
  fsLock();
  size_t tot = LittleFS.totalBytes(), used = LittleFS.usedBytes();
  fsUnlock();
  r.flash_free_kb = (int32_t)((tot > used ? tot - used : 0) / 1024);
  r.interval_s = eff.interval_s;
  r.reset = resetStringValid(crashReason()) ? crashReason() : "other";

  size_t n = readingToJsonOpen(r, buf, sizeof buf);
  if (!n) { Serial.println("[sample] reading does not fit: dropped"); return; }
  bool ok = true;

  {  // sens
    JsonDocument d;
    sensorsStates(d.to<JsonObject>());
    appendf(buf, sizeof buf, n, ok, ",\"sens\":");
    if (ok) {
      size_t w = serializeJson(d, buf + n, sizeof buf - n);
      if (w == 0 || w >= sizeof buf - n) ok = false; else n += w;
    }
  }
  uint32_t qUnacked = queueStats().unacked;
  bool carriedCrash = false, carriedOta = false;
  char otaSnap[sizeof g_otaPub] = "";
  {
    Sh l;
    appendf(buf, sizeof buf, n, ok, ",\"modem_steps\":%s,\"crash\":", g_steps);
    bool pend = crashPending();
    if (pend || guardPayloadName()) {
      JsonDocument cd;
      JsonObject o = cd.to<JsonObject>();
      if (pend) crashToJson(o);
      guardToJson(o);
      if (ok) {
        size_t w = serializeJson(cd, buf + n, sizeof buf - n);
        if (w == 0 || w >= sizeof buf - n) ok = false; else n += w;
      }
      carriedCrash = pend;
    } else {
      appendf(buf, sizeof buf, n, ok, "null");
    }
    appendf(buf, sizeof buf, n, ok, ",\"set_seq\":%lu,\"q_unacked\":%lu,\"ota_state\":", (unsigned long)set.seq,
            (unsigned long)qUnacked);
    if (g_otaPub[0]) {
      appendf(buf, sizeof buf, n, ok, "\"%s\"", g_otaPub);   // contract strings: no quotes or backslashes
      carriedOta = true;
      strlcpy(otaSnap, g_otaPub, sizeof otaSnap);
    } else {
      appendf(buf, sizeof buf, n, ok, "null");
    }
  }
  appendf(buf, sizeof buf, n, ok, "}");
  if (!ok) { Serial.printf("[sample] seq %lu does not fit: dropped\n", (unsigned long)seq); return; }

  crumb(STG_APPEND);
  bool appended = queueAppend(buf, seq);
  if (!appended) Serial.printf("[queue] append failed, seq %lu\n", (unsigned long)seq);
  else g_healthy = true;
  Sh l;   // the crash / ota_state is carried only once this record is in the queue
  CarrierRecord cr;
  cr.seq = seq;
  cr.appended = appended;
  cr.crash = carriedCrash;
  cr.ota = carriedOta;
  cr.otaSame = !strcmp(otaSnap, g_otaPub);
  mlMarkCarried(g_carry, cr);
}

static void samplerTask(void *) {
  Deadline dl;
  for (;;) {
    if (g_stallSampler) {             // desk W: stop checking in; the task watchdog fires in 60 s
      for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    supCheckIn(T_SAMPLER);
    guardTick();
    uint32_t us = upS();
    hbWrite(g_hb, us);
    brownoutTick(g_brown, us);
    if (g_pauseReq) {
      g_paused = true;
      while (g_pauseReq) {
        if (!g_stallSampler) supCheckIn(T_SAMPLER);
        vTaskDelay(pdMS_TO_TICKS(200));
      }
      g_paused = false;
      continue;
    }
    uint32_t now = millis();
    uint32_t period;
    {
      Sh l;
      period = (uint32_t)g_eff.interval_s * 1000u;
    }
    if (deadlineDue(dl, now, period)) {
      deadlineMark(dl, now);
      sampleOnce();
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

// ================================================================== comms
static bool g_modemOn = false;      // comms (and desk M) only
static bool g_linkReady = false;
static bool g_lastUp = false;
static uint32_t g_stepSum = 0;
static uint32_t g_failStreak = 0;
static uint32_t g_lastCntpMs = 0;
static bool g_okPending = false;
static bool g_wasTrial = false;
static bool g_setDirty = false;
static Reply g_lastReply;
static LostState g_lostSt;

#if TRANSPORT == 2
static void readIdentity() {
  char out[96];
  auto grab = [&](const char *cmd, const char *pfx, char *dst, size_t cap) {
    out[0] = 0;
    if (g_modem.command(cmd, 3000, out, sizeof out) != MODEM_AT_OK) return;
    char *p = out;
    if (pfx && !strncmp(p, pfx, strlen(pfx))) p += strlen(pfx);
    while (*p == ' ') p++;
    char *e = strchr(p, '\n');
    if (e) *e = 0;
    strlcpy(dst, p, cap);
  };
  if (!g_imei[0]) grab("AT+CGSN", nullptr, g_imei, sizeof g_imei);
  if (!g_iccid[0]) grab("AT+CICCID", "+ICCID:", g_iccid, sizeof g_iccid);
  if (!g_mfw[0]) grab("AT+CGMR", "+CGMR:", g_mfw, sizeof g_mfw);
  Serial.printf("[modem] IMEI %s  ICCID %s  fw %s\n", g_imei[0] ? g_imei : "?", g_iccid[0] ? g_iccid : "?",
                g_mfw[0] ? g_mfw : "?");
}
#endif

static bool modemUp() {
  {
    Sh l;
    if (!loadsModemOn(g_loads)) { Serial.println("[modem] held off: Board B is powered (G3)"); return false; }
  }
#if TRANSPORT == 2
  pinMode(PIN_MODEM_EN, OUTPUT);
  digitalWrite(PIN_MODEM_EN, MODEM_EN_ON);
#endif
  g_modemOn = true;
  g_linkReady = false;
#if TRANSPORT == 2
  modemDelay(3000);
  if (!g_modem.sync(15)) { g_ops.pwrkey(); g_modem.sync(15); }
  readIdentity();
#else
  g_modem.connect(20000);   // commsCycle checks it again before any send
#endif
  return true;
}

static void modemDown() {
#if TRANSPORT == 2
  g_modem.sleepAllowed(false);            // DTR wake so CPOF is heard
  if (g_modem.answersAt()) g_modem.cpof();
  digitalWrite(PIN_MODEM_EN, !MODEM_EN_ON);
#else
  g_modem.disconnect();
#endif
  g_modem.forgetClock();
  g_modemOn = false;
  g_linkReady = false;
  trialLinkUp(false, millis());           // modem off = no link: trial link time stops here
  Sh l;
  loadsModemOff(g_loads);
}

static void syncClock() {
  long t = g_modem.syncTime();
  g_lastCntpMs = millis();
  uint64_t um = upMs();
  Sh l;
  int64_t nowE = tqNow(g_tq, um);
  if (t > 0) timeOffer(g_tq, t, g_modem.timeSynced() ? TS_CNTP : TS_NITZ, nowE, um);
}

static void relink() {
  if (!g_modem.configureLink(true)) Serial.println("[modem] configureLink: a setting was refused");
  if (!g_modem.setLink17(LINK_HOST, g_key)) Serial.println("[modem] setLink17 refused");
  syncClock();
  g_linkReady = true;
}

static uint32_t stepSum() {
  uint32_t s = 0;
  for (int i = 0; i < MS_COUNT; i++) s += g_mctl.steps[i];
  return s;
}

static void noteLink(int st) {
  modemNoteHttp(g_mctl, st);
  int v = mlLinkVerdict(st);
  if (v >= 0) trialLinkUp(v == 1, millis());
  if (v != -1) { g_lastTxMs = millis(); g_txSeen = true; }
}

// The signed GET for ota.h and the trial's path check. <= 0: no reply (7xx modem codes too).
int otaFetch(const String &path, String &out) {
  static char buf[4608];
  out = String();
  char pq[256];
  const char *get = path.c_str();
#if defined(BENCH_FAULT_BAD_CHUNK)
  static const char kChunk[] = "/api/v1/firmware/chunk?";
  String bad;
  if (path.startsWith(kChunk)) {   // the Pi answers 404, so every chunk and the trial path check fail
    bad = String("/api/v1/firmware/chunk-bench-fault?") + path.substring(sizeof kChunk - 1);
    get = bad.c_str();
    Serial.println("[ota] BENCH FAULT bad_chunk: chunk path mangled");
  }
#endif
  if (mlGetPath(get, DEVICE_ID, pq, sizeof pq) < 0) return -1;
  crumb(STG_OTA);
  int st = mlGetRetry([&] { return g_modem.getSigned17(pq, buf, sizeof buf); },
                      [&] { return g_modem.lastDate()[0] != 0; });
  noteLink(st);
  offerDate(g_modem.lastDate());
  if (st <= 0 || st >= 600) return -1;
  out = buf;
  return st;
}

static void onAcked(uint32_t a) {
  uint8_t kind = 0;
  {
    Sh l;
    if (g_carry.crashSeq && a >= g_carry.crashSeq) {
      if (crashPending()) crashAcked();
      g_carry.crashSeq = 0;
    }
    if (g_carry.otaSeq && a >= g_carry.otaSeq) {
      kind = g_otaKind;
      g_otaPub[0] = 0;
      g_carry.otaSeq = 0;
      g_otaKind = 0;
    }
  }
  if (kind == 1) trialReportSent();
  else if (kind == 2) otaReport = String();
  else if (kind == 3) {
    g_okPending = false;
    Preferences p;
    if (!mlOkPendClear(p)) Serial.println("[ota] okpend clear failed: ok reported again next boot");
  }
}

static void refreshOtaPub() {
  char s[48] = "";
  uint8_t kind = 0;
  if (trialReportState(s, sizeof s) > 0) kind = 1;
  else if (otaReport.length()) { strlcpy(s, otaReport.c_str(), sizeof s); kind = 2; }
  else if (g_okPending && otaStateFormat(s, sizeof s, OTA_ST_OK, OTA_STG_FETCH, FIRMWARE_VERSION)) kind = 3;
  if (!kind) s[0] = 0;
  Sh l;
  if (strcmp(s, g_otaPub)) { strlcpy(g_otaPub, s, sizeof g_otaPub); g_carry.otaSeq = 0; }
  g_otaKind = kind;
}

static void saveSettingsIfDirty() {
  if (!g_setDirty) return;
  BoxSettings s;
  {
    Sh l;
    s = g_set;
  }
  if (settingsSave(s)) g_setDirty = false;
  else Serial.println("[set] settingsSave failed: retried next cycle");
}

static void applySettings(const Reply &R) {
  BoxSettings cur;
  {
    Sh l;
    cur = g_set;
  }
  SetVerdict v = settingsApply(R.setBody, R.setSig, R.setSeq, cur);
  static const char *const names[] = {"ok", "clamped", "badsig", "old", "parse"};
  Serial.printf("[set] seq %lu: %s\n", (unsigned long)R.setSeq, names[v]);
  if (v == SET_OK || v == SET_CLAMPED) {
    {
      Sh l;
      g_set = cur;
      powerApply(g_pstate, g_set, g_eff);
    }
    s_camSet = cur;                 // comms is the only reader: camRun runs on this task
    camBind(s_camHw, s_camSet);
    g_setDirty = true;
  }
  saveSettingsIfDirty();
}

static void maybeStartOta(const Reply &R) {
  BoxSettings set;
  int64_t nowE;
  bool synced, net;
  {
    Sh l;
    set = g_set;
    nowE = tqNow(g_tq, upMs());
    synced = tqSynced(g_tq, nowE);
    net = tqNetKnown(g_tq);
  }
  if (!set.ota_enabled) return;   // off until signed settings switch it on (settings.h default 0)
  if (!net) return;
  if (!otaWindowOpen(nowE, synced, g_restMv, queueStats().unacked)) return;
  crumb(STG_OTA);
  ManVerdict mv = MAN_OK;
  OtaStart s = otaStart(set, R.otaBody, R.otaSig, FIRMWARE_VERSION, synced ? (uint32_t)nowE : 0, millis(), &mv);
  Serial.printf("[ota] offer: start %d, manifest %d\n", (int)s, (int)mv);
  if (otaFloorSaveFailed()) Serial.println("[ota] manifest floor save failed");
}

static void otaService() {
  bool net;
  BoxSettings set;
  {
    Sh l;
    net = tqNetKnown(g_tq);
    set = g_set;
  }
  if (!net) return;
  if (otaJob.active) {
    char ver[sizeof otaJob.man.ver];
    strlcpy(ver, otaJob.man.ver, sizeof ver);
    crumb(STG_OTA);
    int r = otaStep(set);
    if (r == 1) {
      if (!trialExpect(ver)) Serial.println("[ota] trialExpect save failed");
      if (restartAllowed(trialActive())) {
        Serial.printf("[ota] %s installed: restarting\n", ver);
        delay(200);
        ESP.restart();
      }
      g_rebootPending = true;
      Serial.printf("[ota] %s installed: restart held until the trial ends\n", ver);
    } else if (r == -1) {
      trialExpectClear();
    }
  }
  if (trialActive() && !(trialMask() & TRIAL_OTA_PATH_OK)) {
    String b64;
    int code = otaFetch(chunkPath(String(FIRMWARE_VERSION), 0, (long)TRIAL_PATH_BYTES), b64);
    if (trialOtaPathVerify(code, b64)) trialNote(TRIAL_OTA_PATH_OK, millis());
  }
}

// ------------------------------------------------------------------ camera slot
// camRun runs here, on comms: comms owns the modem that must be off for the shot, and every wait
// in camctl/photoreceiver checks in for T_COMMS (<= 500 ms; worst case ~33 s against the 60 s
// TWDT). The sampler (core 1, higher priority) keeps sampling and appending meanwhile: it shares
// only short Sh sections and fsLock, whose waiters check in.
static int s_shotMin = -1;               // the local minute of the slot being shot (names the file)
static uint32_t s_lastShotMin = ML_CAM_NEVER;

static bool camModemOn(void *) {
  Sh l;
  return g_loads.modem;
}
// Published before B's supply goes on and after it goes off: modemUp and desk M refuse meanwhile.
static void camPowerHook(void *, bool on) {
  Sh l;
  if (!on) loadsCamOff(g_loads);
  else if (!loadsCamOn(g_loads)) Serial.println("[cam] power-on refused: the modem is on (G3)");
}
// The supply pin itself refuses to go on unless Loads.cam was published: camPower(true) above is
// refused with the modem on, and camctl must never power B past that (mlCamGpioAllowed).
static void (*s_camGpioReal)(void *, int, bool) = nullptr;
static void camGpio(void *ctx, int pin, bool on) {
  bool ok;
  {
    Sh l;
    ok = mlCamGpioAllowed(pin, on, PIN_CAM_EN, g_loads);
  }
  if (!ok) { Serial.println("[cam] PIN_CAM_EN on refused: Loads.cam is not set (G3)"); return; }
  s_camGpioReal(ctx, pin, on);
}
static void camLog(void *, const char *s) { Serial.printf("[cam] %s\n", s); }

static uint32_t camPending() {   // under fsLock
  uint32_t n = 0;
  File d = LittleFS.open("/photo");
  if (d && d.isDirectory()) {
    for (File f = d.openNextFile(); f; f = d.openNextFile()) {
      const char *nm = f.name();
      size_t l = strlen(nm);
      if (!f.isDirectory() && l > 4 && !strcmp(nm + l - 4, ".b64")) n++;
      f.close();
    }
  }
  if (d) d.close();
  return n;
}

/* camctl's store: the JPEG as /photo/<name>.b64 (+ .m meta) for photoService. Size-capped
   (mlCamStoreOk), all under fsLock, no modem call; the base64 goes out in 4 KB chunks with a
   check-in each, via a temp file renamed last so photoService never sees half a photo. */
static bool camStore(void *, const CamShot &s) {
  static unsigned char enc[4100];
  char name[ML_CAM_NAME_MAX + 1], meta[96], pB64[80], pMeta[80];
  static const char *const pTmp = "/photo/cam.tmp";
  if (mlCamFileName(s_shotMin, s.name, name, sizeof name) <= 0) return false;
  if (mlCamMeta(s.hasMeta, s.meta.aec, s.meta.agc, s.meta.mean, s.meta.tries, s.meta.psram, meta, sizeof meta) < 0)
    meta[0] = 0;
  snprintf(pB64, sizeof pB64, "/photo/%s.b64", name);
  snprintf(pMeta, sizeof pMeta, "/photo/%s.m", name);
  bool ok = false;
  fsLock();
  if (!LittleFS.exists("/photo")) LittleFS.mkdir("/photo");
  uint32_t pending = camPending();
  size_t freeB = qFree();
  if (!mlCamStoreOk(s.len, freeB, pending)) {
    fsUnlock();
    Serial.printf("[cam] %lu B not kept: %lu waiting, %lu B free\n", (unsigned long)s.len, (unsigned long)pending,
                  (unsigned long)freeB);
    return false;
  }
  File f = LittleFS.open(pTmp, "w");
  if (f) {
    ok = true;
    for (uint32_t off = 0; ok && off < s.len; off += 3072) {
      size_t n = s.len - off < 3072 ? s.len - off : 3072, olen = 0;
      ok = mbedtls_base64_encode(enc, sizeof enc, &olen, s.jpeg + off, n) == 0 && f.write(enc, olen) == olen;
      supCheckIn(T_COMMS);
    }
    f.close();
  }
  if (ok && meta[0]) {
    File m = LittleFS.open(pMeta, "w");
    ok = m && m.print(meta) == strlen(meta);
    if (m) m.close();
  } else if (ok) {
    LittleFS.remove(pMeta);         // no meta: no stale .m from an earlier file of this name
  }
  if (ok) {
    LittleFS.remove(pB64);
    ok = LittleFS.rename(pTmp, pB64);
  }
  if (!ok) {
    LittleFS.remove(pTmp);
    LittleFS.remove(pMeta);
  }
  fsUnlock();
  Serial.printf("[cam] %s: %lu B jpeg %s\n", name, (unsigned long)s.len, ok ? "kept" : "NOT kept (write failed)");
  return ok;
}

static void camSetup() {
  photoReceiverBegin();
  s_camHw = camHwDefault();
  s_camGpioReal = s_camHw.gpio;
  s_camHw.gpio = camGpio;
  s_camHw.modemOn = camModemOn;
  s_camHw.store = camStore;
  s_camHw.log = camLog;
  s_camHw.camPower = camPowerHook;
  {
    Sh l;
    s_camSet = g_set;
  }
  camBind(s_camHw, s_camSet);
}

// Polled every comms tick, acting once a minute (camDue's window is +-5 min; interval_s can be
// 1800 s). A due slot powers the modem down first (G3); the next commsCycle wakes it.
static void doCameraSlot() {
  static uint32_t lastPoll = 0;
  static bool polled = false;
  uint32_t now = millis();
  if (polled && (uint32_t)(now - lastPoll) < ML_CAM_POLL_MS) return;
  polled = true;
  lastPoll = now;
  int64_t nowE;
  bool known;
  {
    Sh l;
    nowE = tqNow(g_tq, upMs());
    known = g_tq.src != TS_NONE;
  }
  int localMin = mlLocalMinutes(nowE, known);
  CamDueIn in;
  in.localMin = localMin;
  in.powerState = g_pstate;
  in.lastShotMin = s_lastShotMin;
  in.timeKnown = known;
  in.panelMv = g_panelMv;
  if (!mlCamDue(camDue, s_camSet, in)) return;
  CamResult r;
  if (camDeadHold(now)) {
    r = CAM_NO_REPLY;               // dead: no power-up, and the modem stays as it is
  } else {
    if (g_modemOn) { Serial.println("[modem] off for the camera slot (G3)"); modemDown(); }
    s_shotMin = localMin;
    crumbTask(2);
    crumb(STG_CAM);
    r = camRun(millis());
  }
  s_lastShotMin = mlCamLastShot(r == CAM_GUARDED, s_lastShotMin, localMin);
  static const char *const rn[] = {"ok", "no reply", "bad frame", "guarded"};
  const char *st = camStateName();
  Serial.printf("[cam] slot %d: %s, state %s, f=%u%s\n", localMin, rn[r], st ? st : "ok", (unsigned)camFrame(),
                camFrameFloorHit() ? " (floor hit)" : "");
}

// One stored photo per cycle: /photo/<name>.b64 with its meta in /photo/<name>.m.
// The tries of the photo at the head of /photo (local, charged before each POST: mlPhotoCharge,
// and Pi 5xx counted while the readings are acked: mlPhotoSettle), kept in /photo/<name>.n as two
// bytes so they count across slots, crashes and reboots; a RAM copy covers a failed write and is
// the latest value while it names this photo. Called under fsLock.
static uint32_t g_photoBad = 0;   // photos set aside this boot (logged; shown by '?')
static char s_ptName[48] = "";
static PhotoTries s_ptRam;

static PhotoTries photoTriesGet(const char *pN, const char *name) {
  if (!strcmp(s_ptName, name)) return s_ptRam;
  uint8_t b[2];
  size_t n = 0;
  if (LittleFS.exists(pN)) {
    File f = LittleFS.open(pN, "r");
    if (f) {
      n = f.read(b, sizeof b);
      f.close();
    }
  }
  return mlPhotoTriesUnpack(b, n);
}

// false: the file write failed (the RAM copy still has t, for this boot).
static bool photoTriesPut(const char *pN, const char *name, const PhotoTries &t) {
  strlcpy(s_ptName, name, sizeof s_ptName);
  s_ptRam = t;
  uint8_t b[2];
  int n = mlPhotoTriesPack(t, b);
  File f = LittleFS.open(pN, "w");
  bool ok = f && f.write(b, n) == (size_t)n;
  if (f) f.close();
  if (!ok) Serial.printf("[photo] %s: try count write failed\n", name);
  return ok;
}

// The head photo is done (PHN_DELETE) or set aside (PHN_QUARANTINE). Called under fsLock.
static void photoFinish(PhotoNext nx, const char *name, const char *pB64, const char *pMeta, const char *pN,
                        const PhotoTries &t) {
  if (nx == PHN_QUARANTINE) {
    // Only the latest one is kept, as /photo/bad.q (+ bad.qm), for the desk; it is not a .b64
    // so the queue never picks it again.
    g_photoBad++;
    LittleFS.remove("/photo/bad.q");
    LittleFS.remove("/photo/bad.qm");
    if (!LittleFS.rename(pB64, "/photo/bad.q")) LittleFS.remove(pB64);
    if (!LittleFS.rename(pMeta, "/photo/bad.qm")) LittleFS.remove(pMeta);
    Serial.printf("[photo] %s set aside after %u local tries, %u Pi failures (%lu this boot)\n", name,
                  (unsigned)t.local, (unsigned)t.pi, (unsigned long)g_photoBad);
  } else {
    LittleFS.remove(pB64);
    LittleFS.remove(pMeta);
  }
  if (LittleFS.exists(pN)) LittleFS.remove(pN);
  if (!strcmp(s_ptName, name)) s_ptName[0] = 0;
}

static void photoService(bool readingsAcked) {
  char name[48] = "";
  fsLock();
  File d = LittleFS.open("/photo");
  if (d && d.isDirectory()) {
    for (File f = d.openNextFile(); f; f = d.openNextFile()) {
      const char *nm = f.name();
      const char *slash = strrchr(nm, '/');
      if (slash) nm = slash + 1;
      size_t l = strlen(nm);
      bool hit = !f.isDirectory() && l > 4 && l - 4 < sizeof name && !strcmp(nm + l - 4, ".b64");
      if (hit) { memcpy(name, nm, l - 4); name[l - 4] = 0; }
      f.close();
      if (hit) break;
    }
  }
  if (d) d.close();
  if (!name[0]) { fsUnlock(); return; }
  // One attempt (mlPhotoAttempt): charge and persist before the POST (a body that crashes or browns
  // the box out during its POST still uses a try; no persisted charge, no POST: set aside), POST
  // unlocked, settle. Entered with fsLock held; returns with it released.
  struct Hooks {
    const char *name;
    char pB64[80], pMeta[80], pN[80], meta[160] = "", q[256];
    uint8_t *body = nullptr;
    size_t size = 0;
    ~Hooks() { free(body); }
    void lock() { fsLock(); }
    void unlock() { fsUnlock(); }
    PhotoTries tries() { return photoTriesGet(pN, name); }
    bool putTries(const PhotoTries &t) { return photoTriesPut(pN, name, t); }
    bool load() {
      File m = LittleFS.open(pMeta, "r");
      if (m) {
        size_t n = m.readBytes(meta, sizeof meta - 1);
        meta[n] = 0;
        while (n && (meta[n - 1] == '\n' || meta[n - 1] == '\r')) meta[--n] = 0;
        m.close();
      }
      File b = LittleFS.open(pB64, "r");
      size = b ? b.size() : 0;
      body = (size && size <= 60000) ? (uint8_t *)malloc(size) : nullptr;
      bool readOk = body && b.read(body, size) == size;
      if (b) b.close();
      return readOk && mlPhotoQuery(DEVICE_ID, name, meta, q, sizeof q) >= 0;
    }
    int post() {
      static char rep[256];
      crumb(STG_POST);
      int st = g_modem.postPhoto17(q, body, size, rep, sizeof rep);
      noteLink(st);
      return st;
    }
    void settled(int st, PhotoNext nx, const PhotoTries &after, bool acked) {
      static const char *const what[] = {"done", "kept", "set aside"};
      Serial.printf("[photo] %s: %d, %s (local tries %u/%u, Pi failures %u/%u%s)\n", name, st, what[nx],
                    (unsigned)after.local, (unsigned)ML_PHOTO_TRIES, (unsigned)after.pi,
                    (unsigned)ML_PHOTO_PI_TRIES, acked ? "" : ", readings not acked: not counted");
    }
    void finish(PhotoNext nx, const PhotoTries &t) { photoFinish(nx, name, pB64, pMeta, pN, t); }
  } h;
  h.name = name;
  snprintf(h.pB64, sizeof h.pB64, "/photo/%s.b64", name);
  snprintf(h.pMeta, sizeof h.pMeta, "/photo/%s.m", name);
  snprintf(h.pN, sizeof h.pN, "/photo/%s.n", name);
  mlPhotoAttempt(h, readingsAcked);
}

// One POST of the current batch. Returns the HTTP status; reply and dateHdr filled.
static char s_arr[BATCH_ARRAY_CAP];
static char s_body[BATCH_BODY_CAP];
static char s_reply[REPLY_MAX_INPUT + 512];
static char s_date[48];
static Reply s_R;

// Builds, posts and handles one batch. sentOk: acked, or nothing to send. acked: a POST was
// answered with an ack (the link and the Pi are proven healthy this cycle: mlPhotoSettle).
static void batchCycle(const BoxSettings &eff, bool &sentOk, bool &acked) {
  sentOk = false;
  acked = false;
  uint32_t first = 0, last = 0;
  int n = queueBuildBatch(s_arr, sizeof s_arr, eff.batch, &first, &last);
  if (n < 0) n = 0;
  uint32_t lost[LOST_MAX_RANGES][2];
  int nl = lostCompose(g_lastReply, first, n == 0, g_lastSeq, lost, g_lostSt);
  size_t alen = strlen(s_arr);
  size_t blen = buildBatchBody(DEVICE_ID, s_arr, alen, lost, nl, s_body, sizeof s_body);
  if (!blen && nl) { nl = 0; blen = buildBatchBody(DEVICE_ID, s_arr, alen, lost, 0, s_body, sizeof s_body); }
  if (n == 0 && nl == 0) { sentOk = true; return; }   // an empty array answers 401: send nothing
  if (!blen) { Serial.println("[batch] body does not fit"); g_failStreak++; return; }

  uint32_t ts;
  {
    Sh l;
    ts = tqSendTs(g_tq, tqNow(g_tq, upMs()));
  }
  for (int attempt = 0; attempt < 2; attempt++) {
    crumb(STG_POST);
    int st = g_modem.postBatch(LINK_HOST, s_body, blen, g_key, ts, s_reply, sizeof s_reply, s_date, sizeof s_date);
    noteLink(st);
    size_t rl = strlen(s_reply);
    char code[40] = "";
    if (st >= 400 && rl) parseErrorCode(s_reply, rl, code, sizeof code);
    ReplyClass rc = classifyReply(st, code, nl > 0);
    bool skew = rc == ReplyClass::ClockSkew && attempt == 0;
    {
      int64_t de = s_date[0] ? parseHttpDate(s_date) : 0;
      uint64_t um = upMs();
      Sh l;
      tqOnReply(g_tq, de, skew, um);   // the Date first, then a clock_skew drops it (tq none)
    }
    lostOnReply(g_lostSt, rc, nl ? lost : nullptr, nl, n ? last : 0);
    Serial.printf("[batch] %d records, %d lost ranges, ts %lu: %d %s\n", n, nl, (unsigned long)ts, st, code);

    if (skew) {
      int nb = mlDesyncBatch(s_body, blen, sizeof s_body);
      if (nb < 0) { g_failStreak++; return; }
      blen = (size_t)nb;
      ts = 0;
      continue;
    }
    if (rc != ReplyClass::Ok) { g_failStreak++; return; }

    s_R = Reply();
    if (!rl || !parseReply(s_reply, rl, s_R)) { g_failStreak++; return; }   // resent next cycle
    if (s_R.ackThrough >= 0) {
      uint32_t a = (uint32_t)s_R.ackThrough;
      queueOnAck(a);
      onAcked(a);
      g_lastAckMs = millis() | 1u;
      trialNote(TRIAL_ACKED_UPLOAD, millis());
      sentOk = true;
      acked = true;
    }
    if (s_R.resendFrom >= 1) queueResendFrom((uint32_t)s_R.resendFrom);
    if (s_R.setBody[0]) applySettings(s_R);
    if (s_R.otaBody[0]) maybeStartOta(s_R);
    g_lastReply = s_R;
    g_failStreak = 0;
    return;
  }
}

static uint32_t commsCycle() {
  uint32_t now = millis();
  BoxSettings eff;
  {
    Sh l;
    eff = g_eff;
  }
  bool gate = bootGateOpen(g_gate, g_restMv, sinceBootMs(), (uint32_t)(now - g_lastValidMs));
  bool want = gate && !powerModemOff(g_pstate) && eff.upload_s != POWER_UPLOAD_NEVER && g_keyOk;
  // The trial ticks before either gate (mlCommsGate): restarts are held during a trial, so an image
  // whose comms are never wanted or whose modem never comes up must still roll back at the cap.
  struct Gate {
    bool w;
    void trialTick(uint32_t ms) { ::trialTick(ms); }
    bool want() { return w; }
    bool modemOn() { return g_modemOn; }
    void modemDown() { Serial.println("[modem] off (boot gate, power state 3, upload off or no key)"); ::modemDown(); }
    bool modemUp() { return ::modemUp(); }
  } gh{want};
  if (mlCommsGate(gh, now) != CG_GO) return 60000;

  g_modem.sleepAllowed(false);
  crumbTask(2);
  crumb(STG_MODEM);
#if TRANSPORT == 2
  bool up = modemEnsureUp(g_mctl, millis());
#else
  bool up = g_modem.connect(20000);
#endif
  publishSteps();
  if (!up) {
    g_lastUp = false;
    g_failStreak++;
    trialLinkUp(false, millis());         // no registration: no link time
    trialTick(millis());
    g_modem.sleepAllowed(true);
    return commsNextDelayMs(false, true, eff.upload_s, g_failStreak);
  }
  uint32_t ss = stepSum();
  if (!g_linkReady || ss != g_stepSum || !g_lastUp) relink();
  else if (!g_modem.timeSynced() && (uint32_t)(millis() - g_lastCntpMs) >= 3600000u) syncClock();
  g_stepSum = ss;
  g_lastUp = true;
  int csq = g_modem.signal();
  g_rssi = (csq >= 0 && csq <= 31) ? -113 + 2 * csq : READING_NO_INT;

  saveSettingsIfDirty();
  bool sentOk = false, acked = false;
  batchCycle(eff, sentOk, acked);
  otaService();

  if (g_healthy) trialNote(TRIAL_HEALTHY_SAMPLE, millis());
  trialTick(millis());
  bool ta = trialActive();
  if (g_wasTrial && !ta) {   // the trial passed this boot: report ok:<ver> until acked, across reboots
    g_okPending = true;
    Preferences p;
    if (!mlOkPendSave(p, FIRMWARE_VERSION)) Serial.println("[ota] okpend save failed: ok kept in RAM only");
  }
  g_wasTrial = ta;
  refreshOtaPub();

  photoService(acked);
  publishSteps();
  g_modem.sleepAllowed(true);
  bool more = queueStats().unacked > 0;
  return commsNextDelayMs(sentOk, more, eff.upload_s, g_failStreak);
}

static void doCut() {
  if (!g_modemOn) return;
  crumbTask(2);
  crumb(STG_MODEM);
  Serial.println("[sup] modem clean cut");
#if TRANSPORT == 2
  g_modem.sleepAllowed(false);    // DTR wake before CPOF
  modemCleanCut(g_ops);
#else
  g_modem.disconnect();
#endif
  g_linkReady = false;
  publishSteps();
}

static void commsTask(void *) {
  uint32_t last = millis();
  uint32_t wait = 15000;
  g_wasTrial = trialActive();
  for (;;) {
    supCheckIn(T_COMMS);
    if (g_cutReq) { g_cutReq = false; doCut(); }
    if (g_deskHold && (uint32_t)(millis() - g_deskHoldMs) >= 600000u) g_deskHold = false;
    if (g_deskHold) { vTaskDelay(pdMS_TO_TICKS(500)); continue; }
    doCameraSlot();                 // acts at most once a minute
    if ((uint32_t)(millis() - last) < wait) { vTaskDelay(pdMS_TO_TICKS(500)); continue; }
    wait = commsCycle();
    last = millis();
  }
}

// ================================================================== supervisor and desk
static void superviseOnce() {
  static uint32_t last = 0;
  uint32_t now = millis();
  if ((uint32_t)(now - last) < 1000) return;
  last = now;
  switch (supTick(now, g_lastAckMs)) {
    case SUP_FEED_TPL: supPulseTpl(); break;
    case SUP_MODEM_POWERCUT: g_cutReq = true; break;
    case SUP_RESTART:
      if (restartAllowed(trialActive())) { Serial.println("[sup] restart"); delay(100); ESP.restart(); }
      break;
    default: break;
  }
  if (g_rebootPending && restartAllowed(trialActive())) {
    Serial.println("[sup] trial over: restarting into the new image");
    delay(100);
    ESP.restart();
  }
}

static bool waitY(uint32_t ms) {
  Serial.println("  Y to confirm");
  uint32_t t0 = millis();
  while ((uint32_t)(millis() - t0) < ms) {
    superviseOnce();
    if (Serial.available()) {
      int c = Serial.read();
      if (c == '\r' || c == '\n' || c == ' ') continue;
      return c == 'Y';
    }
    delay(10);
  }
  return false;
}

static bool readLine(char *buf, size_t cap, uint32_t ms) {
  size_t n = 0;
  uint32_t t0 = millis();
  while ((uint32_t)(millis() - t0) < ms) {
    superviseOnce();
    while (Serial.available()) {
      int c = Serial.read();
      if (c == '\r' || c == '\n') {
        if (n) { buf[n] = 0; return true; }
        continue;
      }
      if (n + 1 < cap) buf[n++] = (char)c;
    }
    delay(10);
  }
  buf[n] = 0;
  return false;
}

static bool pauseSampler() {
  g_pauseReq = true;
  uint32_t t0 = millis();
  while (!g_paused && (uint32_t)(millis() - t0) < 120000u) { superviseOnce(); delay(20); }
  if (!g_paused) { g_pauseReq = false; Serial.println("sampler did not pause"); return false; }
  return true;
}
static void resumeSampler() { g_pauseReq = false; }

static void dumpEmit(const char *line, size_t len, void *ctx) {
  Serial.write((const uint8_t *)line, len);
  Serial.write('\n');
  uint32_t *lastPulse = (uint32_t *)ctx;
  uint32_t now = millis();
  if ((uint32_t)(now - *lastPulse) >= 1000) {   // the loop is busy here: keep the TPL5010 fed
    *lastPulse = now;
    if (g_sup.allFresh(now)) supPulseTpl();
  }
}

static void cmdStatus() {
  int64_t nowE;
  const char *tq, *src;
  int32_t age;
  bool net;
  BoxSettings set, eff;
  PowerCal cal;
  Loads loads;
  char steps[MODEM_STEPS_JSON_MAX], ota[48];
  {
    Sh l;
    nowE = tqNow(g_tq, upMs());
    tq = tqName(g_tq, nowE);
    src = tsSrcName(g_tq);
    age = tqSyncAgeS(g_tq, nowE);
    net = tqNetKnown(g_tq);
    set = g_set;
    eff = g_eff;
    cal = g_pcal;
    loads = g_loads;
    strlcpy(steps, g_steps, sizeof steps);
    strlcpy(ota, g_otaPub, sizeof ota);
  }
  QueueStats qs = queueStats();
  const SensorsRaw &raw = sensorsRaw();
  Serial.printf("%s  fw %s  core %s  idf %s  boot %lu  up_s %lu  reset %s\n", DEVICE_ID, FIRMWARE_VERSION, g_core,
                g_idf, (unsigned long)g_boots, (unsigned long)upS(), crashReason());
#if defined(BENCH_IMAGE)
  Serial.println(BENCH_IMAGE_BANNER);
#endif
#if defined(BENCH_CELL_HOST)
  Serial.println(BENCH_CELL_HOST_BANNER);
#endif
#if defined(BENCH_FAULT_NAME)
  Serial.println(BENCH_FAULT_BANNER);
#endif
  Serial.printf("modem: %s  IMEI %s  ICCID %s  fw %s  rssi %ld  steps %s\n", g_modemOn ? "on" : "off",
                g_imei[0] ? g_imei : "?", g_iccid[0] ? g_iccid : "?", g_mfw[0] ? g_mfw : "?", (long)g_rssi, steps);
  Serial.printf("time: tq %s  src %s  age %ld  epoch %lld  net %d\n", tq, src, age == TQ_NO_AGE ? -1L : (long)age,
                (long long)nowE, net);
  Serial.printf("power: state %u  rest %u mV  raw batt %.0f panel %.0f mV  gains %.4f %.4f  gate %s (%u mV)\n",
                g_pstate, g_restMv, raw.batt_mv, raw.panel_mv, cal.battGain, cal.panelGain,
                g_gate.open ? "open" : "closed", g_gate.gateMv);
  Serial.printf("settings: seq %lu interval %u upload %u (eff %u/%u) batch %u ota %u\n", (unsigned long)set.seq,
                set.interval_s, set.upload_s, eff.interval_s, eff.upload_s, set.batch, set.ota_enabled);
  Serial.printf("queue: unacked %lu held %lu dropped %lu/%lu seq %lu..%lu skipped %lu  last seq %lu\n",
                (unsigned long)qs.unacked, (unsigned long)qs.held, (unsigned long)qs.dropped_acked,
                (unsigned long)qs.dropped_unacked, (unsigned long)qs.oldestSeq, (unsigned long)qs.newestSeq,
                (unsigned long)qs.skipped, (unsigned long)g_lastSeq);
  Serial.printf("photo: set aside this boot %lu (latest in /photo/bad.q)\n", (unsigned long)g_photoBad);
  {
    const char *cs = camStateName();   // PROTOCOL's sens has no camera slot: reported here and in [cam] lines
    Serial.printf("cam: state %s  frame f=%u  floor %s  last shot min %ld\n", cs ? cs : "ok", (unsigned)camFrame(),
                  camFrameFloorHit() ? "hit" : "no", s_lastShotMin == ML_CAM_NEVER ? -1L : (long)s_lastShotMin);
  }
  Serial.printf("health: twdt %s  crash %s  dump-erase %s  guard %s  trial %s mask %u  ota_state %s  ota %s\n",
                supTwdtOk() ? "ok" : "OFF", crashPending() ? "pending" : "none", crashEraseFailed() ? "FAILED" : "ok",
                guardPayloadName() ? guardPayloadName() : "none", trialActive() ? "active" : "no", trialMask(),
                ota[0] ? ota : "null", otaDetail[0] ? otaDetail : "-");
  Serial.printf("loads: cam %d modem %d  key %s  heap %lu min %lu\n", loads.cam, loads.modem,
                g_keyOk ? "stored" : "MISSING", (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getMinFreeHeap());
}

static void cmdCalibrate() {
  const SensorsRaw &raw = sensorsRaw();
  Serial.printf("K: raw now batt %.0f panel %.0f mV. Type: b|p rawA meterA rawB meterB (mV)\n", raw.batt_mv,
                raw.panel_mv);
  char line[64];
  if (!readLine(line, sizeof line, 120000)) { Serial.println("K: timed out"); return; }
  char which = 0;
  unsigned ra, ma, rb, mb;
  if (sscanf(line, " %c %u %u %u %u", &which, &ra, &ma, &rb, &mb) != 5 || (which != 'b' && which != 'p') ||
      ra > 65535 || ma > 65535 || rb > 65535 || mb > 65535) {
    Serial.println("K: bad input");
    return;
  }
  float gain;
  if (!pcalFromTwoPoints((uint16_t)ra, (uint16_t)ma, (uint16_t)rb, (uint16_t)mb, gain)) {
    Serial.println("K: points refused");
    return;
  }
  PowerCal c;
  {
    Sh l;
    if (which == 'b') g_pcal.battGain = gain; else g_pcal.panelGain = gain;
    c = g_pcal;
  }
  Serial.printf("K: %s gain %.4f %s\n", which == 'b' ? "battery" : "panel", gain, pcalSave(c) ? "saved" : "SAVE FAILED");
}

static void cmdModemSwitch() {
  bool on;
  {
    Sh l;
    on = g_loads.modem;
    if (on) loadsModemOff(g_loads);
    else if (!loadsModemOn(g_loads)) { Serial.println("M: refused, Board B is on (G3)"); return; }
  }
#if TRANSPORT == 2
  digitalWrite(PIN_MODEM_EN, on ? !MODEM_EN_ON : MODEM_EN_ON);
#else
  if (on) g_modem.disconnect(); else g_modem.connect(0);   // no wait: loop() feeds the TPL5010
#endif
  g_modemOn = !on;
  g_linkReady = false;
  g_deskHoldMs = millis();
  g_deskHold = true;
  Serial.printf("M: modem supply %s (comms held 10 min)\n", on ? "OFF" : "ON");
}

static void cmdCamSwitch() {
  // Off: the supply pin goes low before Loads.cam is cleared, so the modem (G3) can never be let
  // on while B is still powered. On: Loads.cam is published first (refused with the modem on).
  bool on;
  {
    Sh l;
    on = g_loads.cam;
    if (on) {
      digitalWrite(PIN_CAM_EN, !CAM_EN_ON);
      loadsCamOff(g_loads);
    } else if (!loadsCamOn(g_loads)) {
      Serial.println("B: refused, the modem is on (G3)");
      return;
    }
  }
  if (!on) digitalWrite(PIN_CAM_EN, CAM_EN_ON);
  g_deskHoldMs = millis();
  g_deskHold = true;
  Serial.printf("B: Board B supply %s (comms held 10 min)\n", on ? "OFF" : "ON");
}

static void desk() {
  if (!Serial.available()) return;
  int c = Serial.read();
  switch (c) {
    case '?': cmdStatus(); break;
    case 'D': {
      if (!pauseSampler()) break;
      uint32_t lastPulse = millis();
      Serial.println("--- queue dump ---");
      size_t n = queueDump(dumpEmit, &lastPulse);
      Serial.printf("--- %u records ---\n", (unsigned)n);
      resumeSampler();
      break;
    }
    case 'K': cmdCalibrate(); break;
    case 'M': cmdModemSwitch(); break;
    case 'B': cmdCamSwitch(); break;
    case 'P':
      Serial.println("P: panic now?");
      if (waitY(5000)) { Serial.flush(); volatile int *p = nullptr; *p = 1; }
      Serial.println("P: cancelled");
      break;
    case 'W':
      Serial.println("W: stall the sampler (task watchdog in 60 s)?");
      if (waitY(5000)) { g_stallSampler = true; Serial.println("W: sampler stalled"); }
      else Serial.println("W: cancelled");
      break;
    case 'C': {
      Serial.println("C: format the queue (every unsent reading is lost)?");
      if (!waitY(5000)) { Serial.println("C: cancelled"); break; }
      Serial.println("C: type the device id");
      char id[72];
      if (!readLine(id, sizeof id, 30000) || strcmp(id, DEVICE_ID)) { Serial.println("C: cancelled"); break; }
      if (!pauseSampler()) break;
      queueFormat();
      resumeSampler();
      Serial.println("C: queue formatted");
      break;
    }
    default: break;
  }
}

// ================================================================== setup
#ifdef BENCH_FS_SELFTEST
// B16: LittleFS rename over an existing file must replace it atomically (the queue's ack file).
static void fsSelfTest() {
  LittleFS.mkdir("/st");
  int bad = 0;
  for (int i = 0; i < 50; i++) {
    File a = LittleFS.open("/st/a", "w");
    if (a) { a.printf("old%d", i); a.close(); }
    File b = LittleFS.open("/st/b", "w");
    if (b) { b.printf("new%d", i); b.close(); }
    if (!LittleFS.rename("/st/b", "/st/a")) { bad++; continue; }
    File r = LittleFS.open("/st/a", "r");
    String s = r ? r.readString() : String();
    if (r) r.close();
    if (s != String("new") + i || LittleFS.exists("/st/b")) bad++;
  }
  LittleFS.remove("/st/a");
  LittleFS.remove("/st/b");
  LittleFS.rmdir("/st");
  Serial.printf("[fs-selftest] rename-replace x50: %s (%d bad)\n", bad ? "FAIL" : "PASS", bad);
}
#endif

static int countSegments() {
  int n = 0;
  File d = LittleFS.open(Q_DIR);
  if (d && d.isDirectory()) {
    for (File f = d.openNextFile(); f; f = d.openNextFile()) {
      const char *nm = f.name();
      const char *slash = strrchr(nm, '/');
      if (slash) nm = slash + 1;
      if (!f.isDirectory() && strcmp(nm, "ack") && strcmp(nm, "ack.tmp")) n++;
      f.close();
    }
  }
  if (d) d.close();
  return n;
}

static bool hex64(const String &k) {
  if (k.length() != 64) return false;
  for (size_t i = 0; i < 64; i++)
    if (!isxdigit((unsigned char)k[i])) return false;
  return true;
}

void setup() {
  Serial.begin(115200);
  g_shMutex = xSemaphoreCreateMutex();
  g_fsMutex = xSemaphoreCreateMutex();
  g_lastValidMs = millis();

  crashBegin();
  uint32_t prevUp = hbRead(g_hb);
  guardBegin(prevUp);
  crumb(STG_BOOT);

  // G8: radios off. WiFi is never started on this build.
  uint32_t h0 = ESP.getFreeHeap();
  esp_bt_controller_mem_release(ESP_BT_MODE_BTDM);
  Serial.printf("\n[boot] heap %lu -> %lu after BT release\n", (unsigned long)h0, (unsigned long)ESP.getFreeHeap());
  setCpuFrequencyMhz(80);
#if CONFIG_PM_ENABLE
  esp_pm_config_t pm = {};
  pm.max_freq_mhz = 80;
  pm.min_freq_mhz = 40;
  pm.light_sleep_enable = true;
  esp_err_t pe = esp_pm_configure(&pm);
  Serial.printf("[boot] light sleep %s (%d)\n", pe == ESP_OK ? "on" : "refused", (int)pe);
#else
  Serial.println("[boot] light sleep: CONFIG_PM_ENABLE off in this core; tasks idle in vTaskDelay");
#endif

  snprintf(g_core, sizeof g_core, "%d.%d.%d", ESP_ARDUINO_VERSION_MAJOR, ESP_ARDUINO_VERSION_MINOR,
           ESP_ARDUINO_VERSION_PATCH);
  {
    const char *v = esp_get_idf_version();
    if (*v == 'v') v++;
    size_t i = 0;
    while (v[i] && v[i] != '-' && i + 1 < sizeof g_idf) { g_idf[i] = v[i]; i++; }
    g_idf[i] = 0;
  }

  if (!LittleFS.begin(true)) Serial.println("[fs] mount failed");
#ifdef BENCH_FS_SELFTEST
  fsSelfTest();
#endif
  queueBegin();
  int segs = countSegments();
  if (segs > Q_MAX_SEGS) Serial.printf("[fs] note: %d queue segments, over %d not reclaimed\n", segs, Q_MAX_SEGS);

  {
    Preferences p;
    if (p.begin("ps17", false)) {
      g_boots = p.getUInt("boots", 0) + 1;
      p.putUInt("boots", g_boots);
      p.end();
    }
  }
  settingsLoad(g_set);
  pcalLoad(g_pcal);
  powerApply(0, g_set, g_eff);

  {
    bool have = false;
    uint32_t stored = 0;
    Preferences p;
    if (p.begin("ps17", true)) {
      have = p.isKey("seq_hi");
      if (have) stored = p.getUInt("seq_hi", 0);
      p.end();
    }
    uint32_t seed = provSeqSeed(have, stored, (uint32_t)PROV_SEQ0);
    g_seq.begin(seed);
    if (!have) Serial.printf("[seq] first boot: seq starts at PROV_SEQ0 %lu\n", (unsigned long)seed);
  }

  trialBegin(FIRMWARE_VERSION);
  {
    Preferences p;
    if (p.begin("ps17", true)) {
      if (p.isKey("hkey")) {
        String k = p.getString("hkey", "");
        if (hex64(k)) { strlcpy(g_key, k.c_str(), sizeof g_key); g_keyOk = true; }
        k = String();
      }
      p.end();
    }
    if (!g_keyOk) Serial.println("[key] NO DEVICE KEY in ps17: provision it at the desk (the modem stays off)");
  }

  sensorsSetCrumbHook(crumbSub);
  sensorsSetBlockHook(guardBlockHook);
  sensorsBegin();

  pinMode(PIN_CAM_EN, OUTPUT);
  digitalWrite(PIN_CAM_EN, !CAM_EN_ON);
  pinMode(PIN_MODEM_EN, OUTPUT);
  digitalWrite(PIN_MODEM_EN, !MODEM_EN_ON);
  pinMode(PIN_MODEM_DTR, OUTPUT);
  digitalWrite(PIN_MODEM_DTR, LOW);
  g_modem.begin(115200);
#if TRANSPORT == 2
  modemCtlResume(g_mctl, &g_ops, PIN_MODEM_PWRKEY);
#else
  modemCtlResume(g_mctl, nullptr, -1);   // no ladder over WiFi; its counters stay readable in `?`
#endif
  publishSteps();

  {
    Preferences p;
    g_okPending = mlOkPendLoad(p, FIRMWARE_VERSION);   // ok:<ver> not yet acked before the reboot
  }

  bool brown = !strcmp(crashReason(), "brownout");
  g_gate = bootGateBegin(g_brown, brown, prevUp, power_detail::thr(3, g_set));

#if defined(BENCH_IMAGE)
  Serial.println("[boot] " BENCH_IMAGE_BANNER);
#endif
#if defined(BENCH_CELL_HOST)
  Serial.println("[boot] " BENCH_CELL_HOST_BANNER);
#endif
#if defined(BENCH_FAULT_NAME)
  Serial.println("[boot] " BENCH_FAULT_BANNER);
#endif
  Serial.printf("[boot] %s fw %s hw %s core %s idf %s boot %lu reset %s prev up_s %lu\n", DEVICE_ID, FIRMWARE_VERSION,
                HW_ID, g_core, g_idf, (unsigned long)g_boots, crashReason(), (unsigned long)prevUp);
  Serial.printf("[boot] modem gate %u mV, hold %lu ms; trial %s; key %s; modem identity printed at first power-up\n",
                g_gate.gateMv, (unsigned long)g_gate.holdMs, trialActive() ? "active" : "no",
                g_keyOk ? "stored" : "MISSING");

  camSetup();                       // after settingsLoad, before the tasks
  supBegin();
#if defined(BENCH_FAULT_SETUP_HANG)
  // B3: hang here, before the tasks start, and end in a task watchdog reset well inside 60 s.
  // supBegin() just armed the TWDT (panic on timeout, 60 s); shorten it to 20 s and subscribe this
  // task (loopTask, which runs setup()) to it. The loop below never calls esp_task_wdt_reset(), so
  // 20 s on the TWDT interrupt reports loopTask (and the not-yet-started sampler/comms users) as
  // starved and, with trigger_panic, panics: the reset reason reads TASK_WDT. vTaskDelay keeps
  // interrupts and the idle tasks running, so it is the TWDT (not the interrupt WDT) that fires.
  {
    esp_task_wdt_config_t c = {};
    c.timeout_ms = 20000;
    c.idle_core_mask = 0;
    c.trigger_panic = true;
    if (esp_task_wdt_reconfigure(&c) != ESP_OK) esp_task_wdt_init(&c);
    esp_task_wdt_add(nullptr);
    Serial.println("[boot] BENCH FAULT setup_hang: hanging before the tasks; TWDT reset in 20 s");
    for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
  }
#endif
  modemSetFeedHook([] { supCheckIn(T_COMMS); });
  xTaskCreatePinnedToCore(samplerTask, "sampler", 8192, nullptr, 3, &g_samplerTask, 1);
  xTaskCreatePinnedToCore(commsTask, "comms", 12288, nullptr, 2, &g_commsTask, 0);
}

void loop() {
  superviseOnce();
  desk();
  delay(20);
}
