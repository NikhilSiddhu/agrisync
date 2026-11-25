/*
 * Host test for src/camctl.h and the bounded receiver core in src/photoreceiver.h (Task 15).
 *
 *   firmware/synthetic_wifi/test/run_all.sh camctl
 *
 * Cases: due_at_slots_only_state0, no_shot_without_time, no_shot_when_panel_dark, shot_when_panel_absent,
 * no_second_shot_in_a_slot, due_across_midnight, cam_ok_sequence, cam_silent_timeout_and_cut, babble_bounded,
 * dead_after_three, guarded_returns_immediately, cam_en_off_on_every_exit, frame_time_is_bounded,
 * camctl_across_millis_wrap, hostile_name_and_meta, camcfg_is_clamped.   CAMCTLTEST_CANARY=1 adds one check that must fail.
 */
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "arduino_shim.h"
#include "camctl.h"

static int g_pass = 0, g_fail = 0;
static const char *g_case = "";
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #c); } } while (0)
static void beginCase(const char *n) { g_case = n; printf("== %s\n", n); }

// ---------------------------------------------------------------- the scripted Board B + pins
struct Ev { uint32_t at; std::string bytes; };      // `at` = ms after PIN_CAM_EN went on
struct Fake {
  uint32_t t = 0;                                    // fake millis(), 32 bits: set it near 2^32 to wrap
  std::vector<Ev> script; size_t next = 0;
  std::deque<uint8_t> rx;
  bool en = false; uint32_t enAt = 0;
  int babbleEvery = -1;                              // >=0: an endless 'x' stream, one byte per N ms (0 = unbounded burst)
  uint32_t lastBabble = 0;
  bool guard = false, modem = false, storeOk = true;
  std::vector<std::string> log;                      // "IO0=1" "EN=1" "TX:..." "EN=0"
  std::vector<uint32_t> checkIns;
  std::string storedName; uint32_t storedLen = 0; int stores = 0;
  int enOn = 0, enOff = 0; bool io0Low = false;
  uint32_t babbleFrom = 0, byteDiv = 12;             // babble starts this long after power-on; bytes per ms of wire time
  uint32_t modemOnAtT = 0; bool modemTimed = false;  // the modem wakes at this fake time (a mid-slot start)
  int modemCalls = 0, modemTrueFromCall = -1;        // or from the Nth modemOn() call on
  uint32_t storeMs = 0, storeStart = 0, storeEnd = 0; int cpOn = 0, cpOff = 0;
  uint32_t t0 = 0, t1 = 0;                           // camRun start and end, for the head and tail check-in gaps
  uint32_t rdCount = 0;                              // a byte costs ~87 us on the wire: 12 bytes ~ 1 ms
};
static Fake F;

static void pump() {
  if (F.en) while (F.next < F.script.size() && (uint32_t)(F.t - F.enAt) >= F.script[F.next].at) {
    for (unsigned char ch : F.script[F.next].bytes) F.rx.push_back(ch);
    F.next++;
  }
}
static int hAvail(void *) {
  pump();
  if (F.babbleEvery == 0 && F.en && (uint32_t)(F.t - F.enAt) >= F.babbleFrom) return 1;
  if (F.babbleEvery > 0 && F.en && (uint32_t)(F.t - F.lastBabble) >= (uint32_t)F.babbleEvery) { F.lastBabble = F.t; F.rx.push_back('x'); }
  return (int)F.rx.size();
}
static int hRd(void *) {
  if (F.rx.empty()) { if (++F.rdCount % F.byteDiv == 0) F.t += 1; return 'x'; }   // unbounded babble
  if (++F.rdCount % F.byteDiv == 0) F.t += 1;
  uint8_t b = F.rx.front(); F.rx.pop_front(); return b;
}
static void hWr(void *, const char *s) {
  std::string x = s; if (!x.empty() && x.back() == '\n') x.pop_back();
  F.log.push_back("TX:" + x);
}
static uint32_t hNow(void *) { return F.t; }
static void hIdle(void *) { F.t += 1; }
static void hCheckIn(void *) { F.checkIns.push_back(F.t); }
static void hGpio(void *, int pin, bool high) {
  if (pin == PIN_CAM_IO0) { F.log.push_back(high ? "IO0=1" : "IO0=0"); if (!high) F.io0Low = true; }
  else if (pin == PIN_CAM_EN) {
    F.log.push_back(high ? "EN=1" : "EN=0");
    if (high) { F.enOn++; F.en = true; F.enAt = F.t; F.next = 0; } else { F.enOff++; F.en = false; if (F.rx.size() > 8192) F.rx.resize(8192); }   // B stops sending; the UART ring keeps <= 8 KB
  }
}
static bool hGuard(void *) { return F.guard; }
static bool hModem(void *) {
  F.modemCalls++;
  if (F.modemTrueFromCall >= 0 && F.modemCalls >= F.modemTrueFromCall) return true;
  return F.modem || (F.modemTimed && (int32_t)(F.t - F.modemOnAtT) >= 0);
}
static void hCamPower(void *, bool on) { F.log.push_back(on ? "CP=1" : "CP=0"); if (on) F.cpOn++; else F.cpOff++; }
static CamShot LASTSHOT;
static bool hStore(void *, const CamShot &s) { F.stores++; F.storeStart = F.t; F.t += F.storeMs; F.storeEnd = F.t; F.storedName = s.name; F.storedLen = s.len; LASTSHOT = s; return F.storeOk; }
static int LOGS = 0;
static void hLog(void *, const char *) { LOGS++; }

static CamHw HW = {nullptr, {nullptr, hAvail, hRd, hWr, hNow, hIdle, hCheckIn}, hGpio, hGuard, hModem, hStore, hLog, hCamPower};
static BoxSettings SET;

static void fresh(uint32_t t0 = 1000) {
  F = Fake(); LOGS = 0; F.t = t0; camReset(); SET = BoxSettings(); camBind(HW, SET);
}
static std::string frame(const char *name, size_t n, bool badCrc = false) {
  std::string d(n, 0); for (size_t i = 0; i < n; i++) d[i] = (char)(i * 7 + 3);
  uint32_t crc = photolinkCrc32Final(photolinkCrc32((const uint8_t *)d.data(), n));
  if (badCrc) crc ^= 1;
  std::string f = PHOTOLINK_MAGIC; f += (char)strlen(name); f += name;
  for (int i = 0; i < 4; i++) f += (char)((n >> (8 * i)) & 0xFF);
  for (int i = 0; i < 4; i++) f += (char)((crc >> (8 * i)) & 0xFF);
  return f + d;
}
static void at(uint32_t ms, const std::string &b) { F.script.push_back({ms, b}); }
static bool has(const char *s) { for (auto &l : F.log) if (l == s) return true; return false; }
static bool enOffLast() { for (int i = (int)F.log.size() - 1; i >= 0; i--) if (F.log[i].compare(0, 3, "EN=") == 0) return F.log[i] == "EN=0"; return false; }
static CamResult run() { F.t0 = F.t; CamResult r = camRun(F.t); F.t1 = F.t; return r; }
/* The longest the supervisor is left unfed during one run(): the head (start to first check-in), every gap, and
   the TAIL (last check-in to the return). A wait that forgets to check in shows up as a gap, whatever its position. */
static uint32_t maxGap() {
  std::vector<uint32_t> p; p.push_back(F.t0); for (uint32_t c : F.checkIns) p.push_back(c); p.push_back(F.t1);
  uint32_t g = 0; for (size_t i = 1; i < p.size(); i++) { uint32_t d = p[i] - p[i - 1]; if (d > g) g = d; } return g;
}

// ---------------------------------------------------------------- camDue
static const int DAY = 1440 * 100;   // an absolute local day, so lastShotMin is meaningful
static void due() {
  BoxSettings s;                       // cam_min 630, 735, 840; cam_n 3
  beginCase("due_at_slots_only_state0");
  for (int slot : {630, 735, 840}) {
    for (int d = -5; d <= 5; d++) CHECK(camDue(s, DAY + slot + d, 0, CAM_NEVER, true, 9000));
    CHECK(!camDue(s, DAY + slot + 6, 0, CAM_NEVER, true, 9000));
    CHECK(!camDue(s, DAY + slot - 6, 0, CAM_NEVER, true, 9000));
    for (uint8_t st = 1; st <= 3; st++) CHECK(!camDue(s, DAY + slot, st, CAM_NEVER, true, 9000));
  }
  CHECK(!camDue(s, DAY + 700, 0, CAM_NEVER, true, 9000));
  CHECK(!camDue(s, DAY + 0, 0, CAM_NEVER, true, 9000));
  s.cam_n = 2; CHECK(!camDue(s, DAY + 840, 0, CAM_NEVER, true, 9000)); CHECK(camDue(s, DAY + 735, 0, CAM_NEVER, true, 9000));
  s.cam_n = 4; s.cam_min[3] = 1500; CHECK(!camDue(s, DAY + 60, 0, CAM_NEVER, true, 9000));     // slot >= 1440 ignored
  s.cam_n = 0; CHECK(!camDue(s, DAY + 630, 0, CAM_NEVER, true, 9000));
  CHECK(!camDue(BoxSettings(), -1, 0, CAM_NEVER, true, 9000));

  beginCase("no_shot_without_time");
  CHECK(!camDue(BoxSettings(), DAY + 630, 0, CAM_NEVER, false, 9000));
  CHECK(!camDue(BoxSettings(), DAY + 630, 0, CAM_NEVER, false, -1));

  beginCase("no_shot_when_panel_dark");
  CHECK(!camDue(BoxSettings(), DAY + 630, 0, CAM_NEVER, true, 0));
  CHECK(!camDue(BoxSettings(), DAY + 630, 0, CAM_NEVER, true, 5999));
  CHECK(camDue(BoxSettings(), DAY + 630, 0, CAM_NEVER, true, 6000));

  beginCase("shot_when_panel_absent");
  CHECK(camDue(BoxSettings(), DAY + 630, 0, CAM_NEVER, true, -1));
  CHECK(!camDue(BoxSettings(), DAY + 631, 1, CAM_NEVER, true, -1));

  beginCase("no_second_shot_in_a_slot");
  s = BoxSettings();
  CHECK(!camDue(s, DAY + 632, 0, DAY + 630, true, 9000));              // already shot in this slot
  CHECK(!camDue(s, DAY + 635, 0, DAY + 625, true, 9000));              // same slot, window edges
  CHECK(camDue(s, DAY + 630, 0, DAY + 735, true, 9000));               // the last shot was another slot
  CHECK(camDue(s, DAY + 630, 0, DAY - 1440 + 630, true, 9000));        // yesterday's same slot is not today's
  CHECK(camDue(s, DAY + 735, 0, DAY + 630, true, 9000));               // next slot is still due

  beginCase("due_across_midnight");
  s = BoxSettings(); s.cam_n = 2; s.cam_min[0] = 0; s.cam_min[1] = 1439;
  CHECK(camDue(s, DAY + 1439, 0, CAM_NEVER, true, 9000));
  CHECK(camDue(s, DAY + 1440 + 3, 0, CAM_NEVER, true, 9000));          // slot 1439 of yesterday, 4 min late
  CHECK(camDue(s, DAY + 1440 + 0, 0, CAM_NEVER, true, 9000));
  CHECK(camDue(s, DAY - 3, 0, CAM_NEVER, true, 9000));                 // slot 0 of tomorrow, 3 min early
  CHECK(!camDue(s, DAY + 1440 + 3, 0, DAY + 1439, true, 9000));        // shot at 23:59, not again at 00:03
}

// ---------------------------------------------------------------- camRun
static void okSeq() {
  beginCase("cam_ok_sequence");
  fresh(); SET.cam_ev = -1; SET.cam_gain = 5;
  at(4000, frame("canopy_1.jpg", 3000));
  CHECK(run() == CAM_OK);
  CHECK(F.stores == 1 && F.storedName == "canopy_1.jpg" && F.storedLen == 3000);
  std::vector<std::string> want = {"IO0=1", "CP=1", "EN=1", "TX:CAMCFG ev=-1;g=5;f=8", "TX:AGSOK", "EN=0", "CP=0"};
  CHECK(F.log == want);
  CHECK(!F.io0Low);
}

static void silent() {
  beginCase("cam_silent_timeout_and_cut");
  fresh();
  uint32_t t0 = F.t;
  CHECK(run() == CAM_NO_REPLY);
  uint32_t el = F.t - t0;
  CHECK(el >= CAM_SILENCE_MS && el <= CAM_SETTLE_MS + CAM_SILENCE_MS + 100);   // 10 s of silence, no more
  CHECK(enOffLast() && F.enOn == 1 && F.enOff == 1);
  CHECK(F.stores == 0);
  CHECK(maxGap() <= 600 && F.checkIns.size() > 15);                         // the supervisor never starves
  // Bytes at 6 s count as life: the 10 s of silence restart from there.
  fresh(); t0 = F.t;
  at(1500 + 6000, "boot noise\r\n");
  CHECK(run() == CAM_NO_REPLY);
  el = F.t - t0;
  CHECK(el >= CAM_SETTLE_MS + 6000 + CAM_SILENCE_MS - 50 && el <= CAM_SETTLE_MS + 6000 + CAM_SILENCE_MS + 100);
  CHECK(enOffLast());
}

static void babble() {
  beginCase("babble_bounded");
  fresh(); uint32_t t0 = F.t;
  F.babbleEvery = 0;                                                         // an unbounded burst
  CHECK(run() == CAM_NO_REPLY);
  CHECK(F.t - t0 <= CAM_SETTLE_MS + 600);                                    // the byte cap ends it at once
  CHECK(enOffLast());
  // A trickle that keeps the silence timer alive: the scan's time cap ends it.
  fresh(); t0 = F.t;
  F.babbleEvery = 20;
  CHECK(run() == CAM_NO_REPLY);
  CHECK(F.t - t0 <= CAM_SETTLE_MS + CAM_SCAN_MS + 100);
  CHECK(F.t - t0 >= CAM_SCAN_MS - 100);
  CHECK(enOffLast() && maxGap() <= 600);
  // Debug text then a real frame still works (the camera's console shares the wire).
  fresh();
  at(2000, std::string(900, 'k') + frame("a.jpg", 100));
  CHECK(run() == CAM_OK);
  // Garbage that contains the magic but is not a frame
  fresh();
  at(2000, std::string(PHOTOLINK_MAGIC) + std::string("\x00\x00", 2));
  CHECK(run() == CAM_BAD_FRAME);
  CHECK(enOffLast());
}

static void dead3() {
  beginCase("dead_after_three");
  fresh(); uint32_t t0 = F.t;
  for (int i = 0; i < 2; i++) { CHECK(run() == CAM_NO_REPLY); CHECK(!camDead()); CHECK(camStateName() == nullptr); }
  CHECK(run() == CAM_NO_REPLY);
  CHECK(camDead()); CHECK(strcmp(camStateName(), "dead") == 0);
  // Inside the day off nothing is powered.
  int on = F.enOn; uint32_t t1 = F.t;
  CHECK(run() == CAM_NO_REPLY);
  CHECK(F.enOn == on && F.t == t1);
  F.t += CAM_DEAD_RETRY_MS - 40000;
  CHECK(camDeadHold(F.t)); CHECK(run() == CAM_NO_REPLY); CHECK(F.enOn == on);
  // A day on, one more try; still silent: dead stays and the day restarts.
  F.t += 41000;
  CHECK(!camDeadHold(F.t));
  CHECK(run() == CAM_NO_REPLY); CHECK(F.enOn == on + 1); CHECK(camDead()); CHECK(camDeadHold(F.t));
  // A day later it answers: dead clears.
  F.t += CAM_DEAD_RETRY_MS + 1;
  at(3000, frame("x.jpg", 50));
  F.script.clear(); F.next = 0; at(3000, frame("x.jpg", 50));
  CHECK(run() == CAM_OK); CHECK(!camDead()); CHECK(camStateName() == nullptr);
  (void)t0;
  // A broken run in between resets the streak: NO, NO, BAD (a frame is life), NO, NO is not dead.
  fresh();
  run(); run();
  F.script.clear(); at(2000, frame("y.jpg", 60, true));
  CHECK(run() == CAM_BAD_FRAME);
  F.script.clear(); run(); run();
  CHECK(!camDead());
}

static void guarded() {
  beginCase("guarded_returns_immediately");
  fresh(); F.guard = true; uint32_t t0 = F.t;
  CHECK(run() == CAM_GUARDED);
  CHECK(F.log.empty() && F.t == t0 && F.enOn == 0);                          // not a pin, not a millisecond
  F.guard = false; F.modem = true;                                           // G3: never with the modem awake
  CHECK(run() == CAM_GUARDED);
  CHECK(F.log.empty() && F.t == t0);
  CHECK(!camDead());                                                         // a refusal is not a NO_REPLY
  F.modem = false; at(2000, frame("g.jpg", 10));
  CHECK(run() == CAM_OK);
  // Unbound
  g_camHw = nullptr; CHECK(camRun(0) == CAM_GUARDED);
}

static void everyExit() {
  beginCase("cam_en_off_on_every_exit");
  struct Case { const char *n; CamResult want; std::string bytes; bool storeOk; } cs[] = {
    {"ok", CAM_OK, frame("a.jpg", 500), true},
    {"silent", CAM_NO_REPLY, "", true},
    {"bad crc", CAM_BAD_FRAME, frame("a.jpg", 500, true), true},
    {"truncated", CAM_BAD_FRAME, frame("a.jpg", 500).substr(0, 200), true},
    {"too long", CAM_BAD_FRAME, std::string(PHOTOLINK_MAGIC) + (char)1 + "a" + std::string("\xff\xff\xff\x7f", 4) + std::string(4, 'c'), true},
    {"zero name", CAM_BAD_FRAME, std::string(PHOTOLINK_MAGIC) + std::string(1, '\0'), true},
    {"store fails", CAM_BAD_FRAME, frame("a.jpg", 500), false},
  };
  for (auto &c : cs) {
    fresh(); F.storeOk = c.storeOk;
    if (!c.bytes.empty()) at(2000, c.bytes);
    CamResult r = run();
    printf("   %s\n", c.n);
    CHECK(r == c.want);
    CHECK(enOffLast() && F.enOn == 1 && F.enOff == 1);
    CHECK(!F.io0Low && F.log.front() == "IO0=1");
    CHECK(F.log.back() == "CP=0" && F.cpOn == 1 && F.cpOff == 1);
    // Board B is told the outcome: ACK only for a kept photo, NAK for every refusal, nothing when no frame began.
    CHECK(has("TX:AGSOK") == (r == CAM_OK));
    CHECK(has("TX:AGSNO") == (r == CAM_BAD_FRAME));
  }
  // The refusal paths never raise PIN_CAM_EN.
  fresh(); F.guard = true; run(); CHECK(F.enOn == 0 && F.enOff == 0);
  // A NAK, not an ACK, when the photo could not be kept.
  fresh(); F.storeOk = false; at(2000, frame("a.jpg", 20)); run(); CHECK(has("TX:AGSNO") && !has("TX:AGSOK"));
}

static void frameBound() {
  beginCase("frame_time_is_bounded");
  // A camera that drips one byte per 5 ms: the frame budget ends it at 10 s even though the idle gap never trips.
  fresh();
  std::string f = frame("slow.jpg", 4000);
  for (size_t i = 0; i < f.size(); i++) at(2000 + (uint32_t)i * 5, std::string(1, f[i]));
  uint32_t t0 = F.t;
  CHECK(run() == CAM_BAD_FRAME);
  CHECK(F.t - t0 <= CAM_SETTLE_MS + 2000 + PHOTORX_FRAME_MS + 300);
  CHECK(enOffLast() && maxGap() <= 600);
  // Stalls mid-frame: the idle gap (8 s) ends it, never more.
  fresh(); t0 = F.t;
  at(2000, frame("stall.jpg", 4000).substr(0, 1000));
  CHECK(run() == CAM_BAD_FRAME);
  CHECK(F.t - t0 <= CAM_SETTLE_MS + 2000 + PHOTOLINK_RX_IDLE_MS + 1500);      // refusal drain adds at most 1 s
  CHECK(maxGap() <= 600);
  CHECK(PHOTOLINK_RX_IDLE_MS <= 10000 && PHOTORX_FRAME_MS <= 10000);
  // Big frame on a slow wire (8 bytes/ms): the 10 s frame budget cuts it though data never stops flowing.
  fresh(); F.byteDiv = 8; at(2000, frame("big.jpg", 105000)); t0 = F.t;
  CHECK(run() == CAM_BAD_FRAME);
  CHECK(F.t - t0 <= CAM_SETTLE_MS + 2000 + PHOTORX_FRAME_MS + 1300);
  CHECK(enOffLast() && maxGap() <= 600);
  // A refusal then endless babble: the drain stops at its byte cap, well before its 1 s time cap.
  fresh(); F.babbleEvery = 0; F.babbleFrom = 2000; t0 = F.t;
  at(2000, std::string(PHOTOLINK_MAGIC) + (char)1 + "a" + std::string("\xff\xff\xff\x7f", 4) + std::string(4, 'c'));
  CHECK(run() == CAM_BAD_FRAME);
  CHECK(F.t - t0 <= CAM_SETTLE_MS + 2000 + 600);
  // Poll mode (loop()): nothing queued returns at once.
  fresh(); PhotoRxState st; memset(&st, 0, sizeof st); PhotoRxCfg poll = {0, 0, PHOTORX_POLL_BYTES, PHOTORX_FRAME_MS, PHOTOLINK_RX_IDLE_MS};
  PhotoFrame pf; uint32_t t1 = F.t;
  CHECK(photoRxFrame(HW.io, poll, st, pf) == PRX_NONE && F.t == t1);
  // Unbounded babble in poll mode is cut by the byte cap.
  F.en = true; F.babbleEvery = 0;
  CHECK(photoRxFrame(HW.io, poll, st, pf) == PRX_BABBLE);
}

static void wrap() {
  beginCase("camctl_across_millis_wrap");
  // A frame that arrives after the 32-bit millis() wrapped.
  fresh(0xFFFFFFFFu - 3000);
  at(5000, frame("w.jpg", 2000));
  CHECK(run() == CAM_OK);
  CHECK(F.t < 100000);                                                       // really wrapped
  CHECK(F.stores == 1 && enOffLast());
  // Silence that straddles the wrap is still 10 s, not 4 billion ms and not 0.
  fresh(0xFFFFFFFFu - 5000); uint32_t t0 = F.t;
  CHECK(run() == CAM_NO_REPLY);
  CHECK((uint32_t)(F.t - t0) >= CAM_SILENCE_MS && (uint32_t)(F.t - t0) <= CAM_SETTLE_MS + CAM_SILENCE_MS + 100);
  CHECK(maxGap() <= 600);
  // A trickle across the wrap still ends on the scan cap.
  fresh(0xFFFFFFFFu - 8000); t0 = F.t; F.babbleEvery = 20;
  CHECK(run() == CAM_NO_REPLY);
  CHECK((uint32_t)(F.t - t0) <= CAM_SETTLE_MS + CAM_SCAN_MS + 100);
  // The dead day off spans the wrap: marked 1 h before the wrap, held for 24 h, free after.
  fresh(0xFFFFFFFFu - 3600000u);
  uint32_t mark = F.t;
  camRun(mark); run(); run();
  CHECK(camDead());
  uint32_t deadAt = g_camctl.deadAtMs;
  uint32_t later = deadAt + CAM_DEAD_RETRY_MS - 1;                           // just inside the day, wrapped
  CHECK(later < deadAt);
  CHECK(camDeadHold(later)); CHECK(!camDeadHold(later + 1));
  CHECK(camDeadHold(deadAt + 1) && camDeadHold(deadAt + 3600000u));         // before the wrap, deadline after it
  int on = F.enOn; F.t = later; CHECK(camRun(later) == CAM_NO_REPLY); CHECK(F.enOn == on);
  F.t = later + 1; camRun(later + 1); CHECK(F.enOn == on + 1);
}

static void hostile() {
  beginCase("hostile_name_and_meta");
  CamShot s; char q[200];
  camParseName("img_00012_000034.jpg?aec=1200&agc=9&mean=128&tries=2&psram=1", s);
  CHECK(!s.malformed && s.hasMeta && strcmp(s.name, "img_00012_000034.jpg") == 0);
  CHECK(s.meta.aec == 1200 && s.meta.agc == 9 && s.meta.mean == 128 && s.meta.tries == 2 && s.meta.psram);
  CHECK(camPostQuery(s, q, sizeof q) > 0 && strcmp(q, "name=img_00012_000034.jpg&aec=1200&agc=9&mean=128&tries=2&psram=1") == 0);
  camParseName("img_1.jpg", s); CHECK(!s.malformed && !s.hasMeta);                       // catch-up image
  camPostQuery(s, q, sizeof q); CHECK(strcmp(q, "name=img_1.jpg") == 0);
  camParseName("img.jpg?aec=65535&agc=255&mean=255&tries=3&psram=0", s); CHECK(s.hasMeta && s.meta.aec == 65535 && !s.meta.psram);
  const char *badMeta[] = {
    "a.jpg?aec=65536&agc=1&mean=1&tries=1&psram=1", "a.jpg?aec=1&agc=256&mean=1&tries=1&psram=1", "a.jpg?aec=1&agc=1&mean=256&tries=1&psram=1",
    "a.jpg?aec=1&agc=1&mean=1&tries=4&psram=1", "a.jpg?aec=1&agc=1&mean=1&tries=1&psram=2", "a.jpg?aec=-1&agc=1&mean=1&tries=1&psram=1",
    "a.jpg?aec=1&agc=1&mean=1&tries=1&psram=1&evil=1", "a.jpg?aec=1&agc=1&mean=1&tries=1&psram=1&name=../../etc",
    "a.jpg?aec=1&agc=1&mean=1&tries=1&psram=1 HTTP/1.1", "a.jpg?aec=1&agc=1&mean=1&tries=1&psram=1\r\nX-Sig: 0",
    "a.jpg?agc=1&aec=1&mean=1&tries=1&psram=1", "a.jpg?aec=&agc=1&mean=1&tries=1&psram=1", "a.jpg?aec=000001&agc=1&mean=1&tries=1&psram=1",
    "a.jpg?aec=1&agc=1&mean=1&tries=1&psram=1?x", "a.jpg?", "a.jpg?aec=0x10&agc=1&mean=1&tries=1&psram=1", "a.jpg?aec=1%26agc=1",
    "a.jpg?aec=99999999999999999999&agc=1&mean=1&tries=1&psram=1", "a.jpg?aec=1;agc=1"};
  for (const char *b : badMeta) {
    camParseName(b, s);
    CHECK(s.malformed && !s.hasMeta && strcmp(s.name, "a.jpg") == 0 && s.meta.aec == 0 && s.meta.mean == 0);
    camPostQuery(s, q, sizeof q); CHECK(strcmp(q, "name=a.jpg") == 0);                   // meta fields left out entirely
  }
  const char *badName[] = {"../etc/passwd?aec=1&agc=1&mean=1&tries=1&psram=1", "a b.jpg", "a&b=1.jpg", "?aec=1", "", ".hidden.jpg",
    "a\"b.jpg", "a%2e.jpg", "a/b.jpg", "a\\b.jpg", "caf\xc3\xa9.jpg", "a\nb.jpg", "a=b.jpg", "a;b.jpg", "a,b", "a+b.jpg", "a#b", "a<b"};
  for (const char *b : badName) {
    camParseName(b, s);
    CHECK(s.malformed && strcmp(s.name, CAM_FALLBACK_NAME) == 0);
    camPostQuery(s, q, sizeof q);
    CHECK(strspn(q, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-=&") == strlen(q));
  }
  camParseName("../etc/passwd?aec=1&agc=1&mean=1&tries=1&psram=1", s);
  CHECK(s.malformed && s.hasMeta);                                                       // bad name does not poison good meta
  // photoService keeps name[48]: 47 characters fit, 48 do not (the whole name field, with meta, may still be 63).
  std::string longName(48, 'a'); camParseName(longName.c_str(), s); CHECK(s.malformed && strcmp(s.name, CAM_FALLBACK_NAME) == 0);
  longName.resize(47); camParseName(longName.c_str(), s); CHECK(!s.malformed && strlen(s.name) == 47);
  camParseName((longName + "?aec=1&agc=2&mean=3&tries=1&psram=1").c_str(), s); CHECK(!s.malformed && s.hasMeta && strlen(s.name) == 47);
  camParseName((std::string(48, 'a') + "?aec=1&agc=2&mean=3&tries=1&psram=1").c_str(), s); CHECK(s.malformed && s.hasMeta);
  CHECK(sizeof(CamShot::name) == 48);
  char tiny[8]; camParseName("img_00012_000034.jpg", s); CHECK(camPostQuery(s, tiny, sizeof tiny) < 0);   // never overruns
  // Through camRun: the image is still stored and ACKed, the log fires, and a good frame is not BAD_FRAME.
  fresh(); at(2000, frame("x.jpg?aec=999999&agc=1&mean=1&tries=1&psram=1", 100));
  CHECK(run() == CAM_OK && LOGS == 1 && !LASTSHOT.hasMeta && strcmp(LASTSHOT.name, "x.jpg") == 0 && has("TX:AGSOK"));
  fresh(); at(2000, frame("../../x.jpg?aec=1&agc=2&mean=3&tries=1&psram=0", 100));
  CHECK(run() == CAM_OK && LOGS == 1 && strcmp(LASTSHOT.name, CAM_FALLBACK_NAME) == 0 && LASTSHOT.meta.agc == 2);
  fresh(); at(2000, frame("ok.jpg?aec=1&agc=2&mean=3&tries=1&psram=0", 100));
  CHECK(run() == CAM_OK && LOGS == 0 && LASTSHOT.hasMeta);
  fresh(); at(2000, frame("../x.jpg?junk", 100, true));
  CHECK(run() == CAM_BAD_FRAME && F.stores == 0);                                  // a bad image is still BAD_FRAME

  beginCase("camcfg_is_clamped");
  fresh(); SET.cam_ev = 9; SET.cam_gain = 200; run(); CHECK(has("TX:CAMCFG ev=2;g=6;f=8"));
  fresh(); SET.cam_ev = -9; SET.cam_gain = 0; run(); CHECK(has("TX:CAMCFG ev=-2;g=0;f=8"));
}


// ---------------------------------------------------------------- review round: interlock, polarity, flush, size chain
static void interlock() {
  beginCase("cam_power_hook_and_modem_interlock");
  // camPower(true) goes out before the pin, camPower(false) after it, on a good run and on a failed one.
  fresh(); at(2000, frame("a.jpg", 100)); CHECK(run() == CAM_OK);
  CHECK(F.cpOn == 1 && F.cpOff == 1 && F.log.front() == "IO0=1" && F.log[1] == "CP=1" && F.log[2] == "EN=1");
  fresh(); CHECK(run() == CAM_NO_REPLY); CHECK(F.cpOn == 1 && F.cpOff == 1 && F.log.back() == "CP=0");
  // Refusals never publish power.
  fresh(); F.guard = true; run(); CHECK(F.cpOn == 0 && F.cpOff == 0);
  fresh(); F.modem = true; run(); CHECK(F.cpOn == 0 && F.cpOff == 0);
  // The modem starts between the first check and the power hook (main published cam power meanwhile): never powers B.
  fresh(); F.modemTrueFromCall = 2; CHECK(run() == CAM_GUARDED);
  CHECK(F.cpOn == 1 && F.cpOff == 1 && F.enOn == 0 && !has("EN=1"));
  CHECK(!camDead());
  // The modem wakes during the settle wait: cut at once, no CAMCFG, GUARDED, not a NO_REPLY.
  fresh(); F.modemTimed = true; F.modemOnAtT = F.t + 700; uint32_t t0 = F.t;
  CHECK(run() == CAM_GUARDED);
  CHECK(F.t - t0 <= 700 + PHOTORX_CHECKIN_MS + 50 && enOffLast() && F.log.back() == "CP=0" && !has("TX:CAMCFG ev=0;g=4;f=8"));
  // ... while waiting for the camera's reply.
  fresh(); F.modemTimed = true; F.modemOnAtT = F.t + 4000; t0 = F.t;
  CHECK(run() == CAM_GUARDED);
  CHECK(F.t - t0 <= 4000 + PHOTORX_CHECKIN_MS + 50 && enOffLast() && F.stores == 0 && F.cpOff == 1);
  CHECK(!camDead() && g_camctl.noReply == 0);
  // ... in the middle of a frame (a 40 KB image takes ~3.4 s on the fake wire).
  fresh(); at(2000, frame("big.jpg", 40000)); F.modemTimed = true; F.modemOnAtT = F.t + CAM_SETTLE_MS + 2000 + 1200; t0 = F.t;
  CHECK(run() == CAM_GUARDED);
  CHECK(F.t - t0 <= CAM_SETTLE_MS + 2000 + 1200 + PHOTORX_CHECKIN_MS + 50 && enOffLast() && F.stores == 0);
  CHECK(!has("TX:AGSOK"));
  // ... after a complete frame, before it is stored: not stored, B is told no and keeps it.
  fresh(); at(2000, frame("late.jpg", 100));
  F.modemTimed = true; F.modemOnAtT = F.t + 2000 + 5;                 // the frame (100 B) has just finished
  CamResult r = run();
  CHECK(r == CAM_GUARDED && F.stores == 0 && enOffLast() && has("TX:AGSNO") && !has("TX:AGSOK"));
}

static void polarity() {
  beginCase("cam_en_polarity");
  // Active-high supply switch: on = HIGH.
  CHECK(camPinLevel(PIN_CAM_EN, true, true) == true);
  CHECK(camPinLevel(PIN_CAM_EN, false, true) == false);
  // Active-low switch (a P-FET high-side): on = LOW, off = HIGH. Off must never be the powered level.
  CHECK(camPinLevel(PIN_CAM_EN, true, false) == false);
  CHECK(camPinLevel(PIN_CAM_EN, false, false) == true);
  // IO0 is not a supply: it follows the logical level in both polarities (high = normal boot).
  CHECK(camPinLevel(PIN_CAM_IO0, true, true) == true && camPinLevel(PIN_CAM_IO0, true, false) == true);
  CHECK(camPinLevel(PIN_CAM_IO0, false, true) == false && camPinLevel(PIN_CAM_IO0, false, false) == false);
}

static void staleRx() {
  beginCase("stale_rx_flushed_before_power_on");
  // 5000 bytes left from a refused frame (over the 4096 babble cap) sit in the UART buffer. A new shot must not trip on them.
  fresh(); for (int i = 0; i < 5000; i++) F.rx.push_back('x');
  at(2000, frame("fresh.jpg", 300));
  CHECK(run() == CAM_OK && F.stores == 1 && F.storedName == "fresh.jpg");
  CHECK(maxGap() <= 600);
  // A leftover that holds the magic is dropped with the rest, not read as this shot's frame.
  fresh(); { std::string st = frame("stale.jpg", 200); for (unsigned char ch : st) F.rx.push_back(ch); }
  at(2000, frame("new.jpg", 200));
  CHECK(run() == CAM_OK && F.storedName == "new.jpg");
  // A wire that never stops talking before power-on cannot hold the flush (8 KB, <= 1 s), and the run still ends.
  fresh(); for (int i = 0; i < 200000; i++) F.rx.push_back('x'); uint32_t t0 = F.t;
  CHECK(run() == CAM_NO_REPLY);
  CHECK(F.t - t0 <= 1000 + CAM_SETTLE_MS + 700 && enOffLast() && maxGap() <= 600);
}

static void sizeChain() {
  beginCase("oversize_refused_and_f_steps_down");
  CHECK(CAM_JPEG_MAX == 45000 && PHOTORX_B64_MAX == 60000);                 // 60000 base64 chars = 45000 bytes
  CHECK((CAM_JPEG_MAX + 2) / 3 * 4 <= PHOTORX_B64_MAX && (CAM_JPEG_MAX + 1 + 2) / 3 * 4 > PHOTORX_B64_MAX);
  CHECK(CAM_NAME_MAX == 47);
  // The cap edge: exactly 45000 B goes through, 45001 is refused with a NAK and never stored.
  fresh(); at(2000, frame("edge.jpg", CAM_JPEG_MAX)); CHECK(run() == CAM_OK && F.stores == 1 && F.storedLen == CAM_JPEG_MAX);
  fresh(); at(2000, frame("edge.jpg", CAM_JPEG_MAX + 1)); CHECK(run() == CAM_BAD_FRAME && F.stores == 0 && has("TX:AGSNO") && enOffLast());
  CHECK(maxGap() <= 600 && !camDead());
  // The default is B's own SVGA (f=8). An oversize frame lowers f one step for the next slot, down to 4, in RAM only.
  fresh(); CHECK(camFrame() == 8 && !camFrameFloorHit());
  for (int want = 7; want >= 4; want--) {
    F.log.clear(); F.script.clear(); F.next = 0; at(2000, frame("big.jpg", CAM_JPEG_MAX + 500));
    CHECK(run() == CAM_BAD_FRAME);
    CHECK(camFrame() == want && !camFrameFloorHit() == (want > 3));
  }
  CHECK(camFrame() == 4);
  // Floor: already the smallest and still too big. It stays 4 and says so (a framesize decision for the owner).
  F.log.clear(); F.script.clear(); F.next = 0; at(2000, frame("big.jpg", CAM_JPEG_MAX + 500));
  CHECK(run() == CAM_BAD_FRAME && camFrame() == 4 && camFrameFloorHit());
  // The next CAMCFG carries the lowered f.
  F.log.clear(); F.script.clear(); F.next = 0; at(2000, frame("ok.jpg", 800));
  CHECK(run() == CAM_OK && has("TX:CAMCFG ev=0;g=4;f=4"));
  CHECK(camFrame() == 4);                                                    // a good shot does not raise it again
  CHECK(!camFrameFloorHit());                                                // ... but it does clear the "still too big" flag
  // Reset restores the default (a reboot: RAM only).
  camReset(); CHECK(camFrame() == 8 && !camFrameFloorHit());
  // A step is only taken for size; a bad CRC or a stall leaves f alone.
  fresh(); at(2000, frame("c.jpg", 500, true)); run(); CHECK(camFrame() == 8);
  fresh(); run(); CHECK(camFrame() == 8);
  // The CAMCFG line carries the stepped f for the next slot.
  fresh(); at(2000, frame("big.jpg", CAM_JPEG_MAX + 1)); run();
  F.log.clear(); F.script.clear(); F.next = 0; run(); CHECK(has("TX:CAMCFG ev=0;g=4;f=7"));
}

static void checkIns() {
  beginCase("checkins_head_tail_settle_store");
  // The settle wait (1.5 s) alone must feed the supervisor: a modem-on at once would end the run, so use silence and look at the head.
  fresh(); run();
  CHECK(!F.checkIns.empty() && F.checkIns.front() - F.t0 <= 600);
  // Tail: a frame that stalls mid-way waits 8 s with no data; the idle wait still checks in, up to the very end.
  fresh(); at(2000, frame("stall.jpg", 4000).substr(0, 1000));
  CHECK(run() == CAM_BAD_FRAME);
  CHECK(F.t1 - F.checkIns.back() <= 600 && maxGap() <= 600);
  // The store hook is on the supervisor's clock too: camRun checks in right before and right after it.
  fresh(); F.storeMs = 400; at(2000, frame("slow.jpg", 2000));
  CHECK(run() == CAM_OK);
  CHECK(std::count(F.checkIns.begin(), F.checkIns.end(), F.storeStart) >= 1);   // a check-in right before it ...
  CHECK(std::count(F.checkIns.begin(), F.checkIns.end(), F.storeEnd) >= 1);     // ... and right after it
  fresh(); F.storeMs = 900; at(2000, frame("slower.jpg", 2000));
  CHECK(run() == CAM_OK);
  CHECK(F.t1 - F.checkIns.back() <= 50);                                     // the last thing before return is a check-in
}

static void queryEdge() {
  beginCase("query_capacity_boundary");
  CamShot s; char q[200]; camParseName("a.jpg", s);
  CHECK(camPostQuery(s, q, sizeof q) == 10);                                 // "name=a.jpg"
  CHECK(camPostQuery(s, q, 11) == 10);                                       // exactly fits with the NUL
  CHECK(camPostQuery(s, q, 10) < 0);
  CHECK(camPostQuery(s, q, 1) < 0 && camPostQuery(s, q, 0) < 0);
  camParseName("a.jpg?aec=1&agc=2&mean=3&tries=1&psram=1", s);
  const char *want = "name=a.jpg&aec=1&agc=2&mean=3&tries=1&psram=1"; size_t L = strlen(want);
  CHECK(camPostQuery(s, q, L + 1) == (int)L && strcmp(q, want) == 0);        // the meta edge: exactly fits
  CHECK(camPostQuery(s, q, L) < 0);                                          // one short: refused, not truncated
  CHECK(camPostQuery(s, q, L - 1) < 0);
  char guard[64]; memset(guard, 0x5A, sizeof guard);                         // never writes past cap
  camPostQuery(s, guard, 20); CHECK((unsigned char)guard[20] == 0x5A && (unsigned char)guard[21] == 0x5A);
}

static void shot(size_t n) { F.log.clear(); F.script.clear(); F.next = 0; at(2000, frame("s.jpg", n)); }
static void stepUp() {
  beginCase("f_steps_back_up_bounded");
  const size_t small = CAM_JPEG_MAX / 2 - 1, half = CAM_JPEG_MAX / 2;
  // Climbs back: one oversize drops f to 7; three small OK frames in a row raise it to 8.
  fresh(); shot(CAM_JPEG_MAX + 1); run(); CHECK(camFrame() == 7);
  shot(small); CHECK(run() == CAM_OK); shot(small); run(); CHECK(camFrame() == 7);
  shot(small); run(); CHECK(camFrame() == 8);
  // Never above the default 8, however many small frames follow.
  for (int i = 0; i < 12; i++) { shot(small); CHECK(run() == CAM_OK); }
  CHECK(camFrame() == 8);
  shot(small); run(); CHECK(has("TX:CAMCFG ev=0;g=4;f=8"));
  // Climbs from the floor one step per three small frames: 4 -> 8 takes 12.
  fresh(); for (int i = 0; i < 4; i++) { shot(CAM_JPEG_MAX + 1); run(); } CHECK(camFrame() == 4);
  for (int i = 0; i < 12; i++) { shot(1000); run(); CHECK(camFrame() == 4 + (i + 1) / 3); }
  // No oscillation on a size that hovers near the cap: half the cap or more is not "small", f never moves.
  fresh(); shot(CAM_JPEG_MAX + 1); run(); CHECK(camFrame() == 7);
  for (int i = 0; i < 12; i++) { shot(half + (i % 3) * 5000); CHECK(run() == CAM_OK); CHECK(camFrame() == 7); }
  shot(half - 1); run(); shot(half - 1); run(); shot(half); run(); shot(half - 1); run(); shot(half - 1); run(); CHECK(camFrame() == 7);   // the edge: 50% is not under 50%
  // The streak must be consecutive: a big OK, a bad frame or an oversize in between starts it again.
  fresh(); shot(CAM_JPEG_MAX + 1); run();
  shot(small); run(); shot(small); run(); shot(half + 100); run(); shot(small); run(); CHECK(camFrame() == 7);
  shot(small); run(); shot(small); run(); CHECK(camFrame() == 8);
  fresh(); shot(CAM_JPEG_MAX + 1); run();
  shot(small); run(); shot(small); run(); F.log.clear(); F.script.clear(); F.next = 0; at(2000, frame("b.jpg", 500, true)); CHECK(run() == CAM_BAD_FRAME);
  shot(small); run(); CHECK(camFrame() == 7);
  fresh(); shot(CAM_JPEG_MAX + 1); run(); shot(CAM_JPEG_MAX + 1); run(); CHECK(camFrame() == 6);
  shot(small); run(); shot(small); run(); shot(CAM_JPEG_MAX + 1); run(); CHECK(camFrame() == 5);   // oversize resets the count
  shot(small); run(); shot(small); run(); CHECK(camFrame() == 5);
  shot(small); run(); CHECK(camFrame() == 6);
}

int main() {
  hostile(); due(); okSeq(); silent(); babble(); dead3(); guarded(); everyExit(); frameBound(); wrap(); interlock(); polarity(); staleRx(); sizeChain(); checkIns(); queryEdge(); stepUp();
  if (getenv("CAMCTLTEST_CANARY")) { beginCase("canary"); CHECK(1 == 2); }
  printf("\ncamctl_host_test: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
