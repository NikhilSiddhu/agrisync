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
    if (high) { F.enOn++; F.en = true; F.enAt = F.t; F.next = 0; F.rx.clear(); } else { F.enOff++; F.en = false; }
  }
}
static bool hGuard(void *) { return F.guard; }
static bool hModem(void *) { return F.modem; }
static CamShot LASTSHOT;
static bool hStore(void *, const CamShot &s) { F.stores++; F.storedName = s.name; F.storedLen = s.len; LASTSHOT = s; return F.storeOk; }
static int LOGS = 0;
static void hLog(void *, const char *) { LOGS++; }

static CamHw HW = {nullptr, {nullptr, hAvail, hRd, hWr, hNow, hIdle, hCheckIn}, hGpio, hGuard, hModem, hStore, hLog};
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
static uint32_t maxGap() { uint32_t g = 0; for (size_t i = 1; i < F.checkIns.size(); i++) { uint32_t d = F.checkIns[i] - F.checkIns[i - 1]; if (d > g) g = d; } return g; }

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
  CHECK(camRun(F.t) == CAM_OK);
  CHECK(F.stores == 1 && F.storedName == "canopy_1.jpg" && F.storedLen == 3000);
  std::vector<std::string> want = {"IO0=1", "EN=1", "TX:CAMCFG ev=-1;g=5;f=12", "TX:AGSOK", "EN=0"};
  CHECK(F.log == want);
  CHECK(!F.io0Low);
}

static void silent() {
  beginCase("cam_silent_timeout_and_cut");
  fresh();
  uint32_t t0 = F.t;
  CHECK(camRun(F.t) == CAM_NO_REPLY);
  uint32_t el = F.t - t0;
  CHECK(el >= CAM_SILENCE_MS && el <= CAM_SETTLE_MS + CAM_SILENCE_MS + 100);   // 10 s of silence, no more
  CHECK(enOffLast() && F.enOn == 1 && F.enOff == 1);
  CHECK(F.stores == 0);
  CHECK(maxGap() <= 600 && F.checkIns.size() > 15);                         // the supervisor never starves
  // Bytes at 6 s count as life: the 10 s of silence restart from there.
  fresh(); t0 = F.t;
  at(1500 + 6000, "boot noise\r\n");
  CHECK(camRun(F.t) == CAM_NO_REPLY);
  el = F.t - t0;
  CHECK(el >= CAM_SETTLE_MS + 6000 + CAM_SILENCE_MS - 50 && el <= CAM_SETTLE_MS + 6000 + CAM_SILENCE_MS + 100);
  CHECK(enOffLast());
}

static void babble() {
  beginCase("babble_bounded");
  fresh(); uint32_t t0 = F.t;
  F.babbleEvery = 0;                                                         // an unbounded burst
  CHECK(camRun(F.t) == CAM_NO_REPLY);
  CHECK(F.t - t0 <= CAM_SETTLE_MS + 600);                                    // the byte cap ends it at once
  CHECK(enOffLast());
  // A trickle that keeps the silence timer alive: the scan's time cap ends it.
  fresh(); t0 = F.t;
  F.babbleEvery = 20;
  CHECK(camRun(F.t) == CAM_NO_REPLY);
  CHECK(F.t - t0 <= CAM_SETTLE_MS + CAM_SCAN_MS + 100);
  CHECK(F.t - t0 >= CAM_SCAN_MS - 100);
  CHECK(enOffLast() && maxGap() <= 600);
  // Debug text then a real frame still works (the camera's console shares the wire).
  fresh();
  at(2000, std::string(900, 'k') + frame("a.jpg", 100));
  CHECK(camRun(F.t) == CAM_OK);
  // Garbage that contains the magic but is not a frame
  fresh();
  at(2000, std::string(PHOTOLINK_MAGIC) + std::string("\x00\x00", 2));
  CHECK(camRun(F.t) == CAM_BAD_FRAME);
  CHECK(enOffLast());
}

static void dead3() {
  beginCase("dead_after_three");
  fresh(); uint32_t t0 = F.t;
  for (int i = 0; i < 2; i++) { CHECK(camRun(F.t) == CAM_NO_REPLY); CHECK(!camDead()); CHECK(camStateName() == nullptr); }
  CHECK(camRun(F.t) == CAM_NO_REPLY);
  CHECK(camDead()); CHECK(strcmp(camStateName(), "dead") == 0);
  // Inside the day off nothing is powered.
  int on = F.enOn; uint32_t t1 = F.t;
  CHECK(camRun(F.t) == CAM_NO_REPLY);
  CHECK(F.enOn == on && F.t == t1);
  F.t += CAM_DEAD_RETRY_MS - 40000;
  CHECK(camDeadHold(F.t)); CHECK(camRun(F.t) == CAM_NO_REPLY); CHECK(F.enOn == on);
  // A day on, one more try; still silent: dead stays and the day restarts.
  F.t += 41000;
  CHECK(!camDeadHold(F.t));
  CHECK(camRun(F.t) == CAM_NO_REPLY); CHECK(F.enOn == on + 1); CHECK(camDead()); CHECK(camDeadHold(F.t));
  // A day later it answers: dead clears.
  F.t += CAM_DEAD_RETRY_MS + 1;
  at(3000, frame("x.jpg", 50));
  F.script.clear(); F.next = 0; at(3000, frame("x.jpg", 50));
  CHECK(camRun(F.t) == CAM_OK); CHECK(!camDead()); CHECK(camStateName() == nullptr);
  (void)t0;
  // A broken run in between resets the streak: NO, NO, BAD (a frame is life), NO, NO is not dead.
  fresh();
  camRun(F.t); camRun(F.t);
  F.script.clear(); at(2000, frame("y.jpg", 60, true));
  CHECK(camRun(F.t) == CAM_BAD_FRAME);
  F.script.clear(); camRun(F.t); camRun(F.t);
  CHECK(!camDead());
}

static void guarded() {
  beginCase("guarded_returns_immediately");
  fresh(); F.guard = true; uint32_t t0 = F.t;
  CHECK(camRun(F.t) == CAM_GUARDED);
  CHECK(F.log.empty() && F.t == t0 && F.enOn == 0);                          // not a pin, not a millisecond
  F.guard = false; F.modem = true;                                           // G3: never with the modem awake
  CHECK(camRun(F.t) == CAM_GUARDED);
  CHECK(F.log.empty() && F.t == t0);
  CHECK(!camDead());                                                         // a refusal is not a NO_REPLY
  F.modem = false; at(2000, frame("g.jpg", 10));
  CHECK(camRun(F.t) == CAM_OK);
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
    CamResult r = camRun(F.t);
    printf("   %s\n", c.n);
    CHECK(r == c.want);
    CHECK(enOffLast() && F.enOn == 1 && F.enOff == 1);
    CHECK(!F.io0Low && F.log.front() == "IO0=1");
    CHECK(F.log.back() == "EN=0");
  }
  // The refusal paths never raise PIN_CAM_EN.
  fresh(); F.guard = true; camRun(F.t); CHECK(F.enOn == 0 && F.enOff == 0);
  // A NAK, not an ACK, when the photo could not be kept.
  fresh(); F.storeOk = false; at(2000, frame("a.jpg", 20)); camRun(F.t); CHECK(has("TX:AGSNO") && !has("TX:AGSOK"));
}

static void frameBound() {
  beginCase("frame_time_is_bounded");
  // A camera that drips one byte per 5 ms: the frame budget ends it at 10 s even though the idle gap never trips.
  fresh();
  std::string f = frame("slow.jpg", 4000);
  for (size_t i = 0; i < f.size(); i++) at(2000 + (uint32_t)i * 5, std::string(1, f[i]));
  uint32_t t0 = F.t;
  CHECK(camRun(F.t) == CAM_BAD_FRAME);
  CHECK(F.t - t0 <= CAM_SETTLE_MS + 2000 + PHOTORX_FRAME_MS + 300);
  CHECK(enOffLast() && maxGap() <= 600);
  // Stalls mid-frame: the idle gap (8 s) ends it, never more.
  fresh(); t0 = F.t;
  at(2000, frame("stall.jpg", 4000).substr(0, 1000));
  CHECK(camRun(F.t) == CAM_BAD_FRAME);
  CHECK(F.t - t0 <= CAM_SETTLE_MS + 2000 + PHOTOLINK_RX_IDLE_MS + 1500);      // refusal drain adds at most 1 s
  CHECK(maxGap() <= 600);
  CHECK(PHOTOLINK_RX_IDLE_MS <= 10000 && PHOTORX_FRAME_MS <= 10000);
  // Big frame on a slow wire (8 bytes/ms): the 10 s frame budget cuts it though data never stops flowing.
  fresh(); F.byteDiv = 8; at(2000, frame("big.jpg", 105000)); t0 = F.t;
  CHECK(camRun(F.t) == CAM_BAD_FRAME);
  CHECK(F.t - t0 <= CAM_SETTLE_MS + 2000 + PHOTORX_FRAME_MS + 1300);
  CHECK(enOffLast() && maxGap() <= 600);
  // A refusal then endless babble: the drain stops at its byte cap, well before its 1 s time cap.
  fresh(); F.babbleEvery = 0; F.babbleFrom = 2000; t0 = F.t;
  at(2000, std::string(PHOTOLINK_MAGIC) + (char)1 + "a" + std::string("\xff\xff\xff\x7f", 4) + std::string(4, 'c'));
  CHECK(camRun(F.t) == CAM_BAD_FRAME);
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
  CHECK(camRun(F.t) == CAM_OK);
  CHECK(F.t < 100000);                                                       // really wrapped
  CHECK(F.stores == 1 && enOffLast());
  // Silence that straddles the wrap is still 10 s, not 4 billion ms and not 0.
  fresh(0xFFFFFFFFu - 5000); uint32_t t0 = F.t;
  CHECK(camRun(F.t) == CAM_NO_REPLY);
  CHECK((uint32_t)(F.t - t0) >= CAM_SILENCE_MS && (uint32_t)(F.t - t0) <= CAM_SETTLE_MS + CAM_SILENCE_MS + 100);
  CHECK(maxGap() <= 600);
  // A trickle across the wrap still ends on the scan cap.
  fresh(0xFFFFFFFFu - 8000); t0 = F.t; F.babbleEvery = 20;
  CHECK(camRun(F.t) == CAM_NO_REPLY);
  CHECK((uint32_t)(F.t - t0) <= CAM_SETTLE_MS + CAM_SCAN_MS + 100);
  // The dead day off spans the wrap: marked 1 h before the wrap, held for 24 h, free after.
  fresh(0xFFFFFFFFu - 3600000u);
  uint32_t mark = F.t;
  camRun(mark); camRun(F.t); camRun(F.t);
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
  std::string longName(64, 'a'); camParseName(longName.c_str(), s); CHECK(s.malformed);
  longName.resize(63); camParseName(longName.c_str(), s); CHECK(!s.malformed && strlen(s.name) == 63);
  char tiny[8]; camParseName("img_00012_000034.jpg", s); CHECK(camPostQuery(s, tiny, sizeof tiny) < 0);   // never overruns
  // Through camRun: the image is still stored and ACKed, the log fires, and a good frame is not BAD_FRAME.
  fresh(); at(2000, frame("x.jpg?aec=999999&agc=1&mean=1&tries=1&psram=1", 100));
  CHECK(camRun(F.t) == CAM_OK && LOGS == 1 && !LASTSHOT.hasMeta && strcmp(LASTSHOT.name, "x.jpg") == 0 && has("TX:AGSOK"));
  fresh(); at(2000, frame("../../x.jpg?aec=1&agc=2&mean=3&tries=1&psram=0", 100));
  CHECK(camRun(F.t) == CAM_OK && LOGS == 1 && strcmp(LASTSHOT.name, CAM_FALLBACK_NAME) == 0 && LASTSHOT.meta.agc == 2);
  fresh(); at(2000, frame("ok.jpg?aec=1&agc=2&mean=3&tries=1&psram=0", 100));
  CHECK(camRun(F.t) == CAM_OK && LOGS == 0 && LASTSHOT.hasMeta);
  fresh(); at(2000, frame("../x.jpg?junk", 100, true));
  CHECK(camRun(F.t) == CAM_BAD_FRAME && F.stores == 0);                                  // a bad image is still BAD_FRAME

  beginCase("camcfg_is_clamped");
  fresh(); SET.cam_ev = 9; SET.cam_gain = 200; camRun(F.t); CHECK(has("TX:CAMCFG ev=2;g=6;f=12"));
  fresh(); SET.cam_ev = -9; SET.cam_gain = 0; camRun(F.t); CHECK(has("TX:CAMCFG ev=-2;g=0;f=12"));
}

int main() {
  hostile(); due(); okSeq(); silent(); babble(); dead3(); guarded(); everyExit(); frameBound(); wrap();
  if (getenv("CAMCTLTEST_CANARY")) { beginCase("canary"); CHECK(1 == 2); }
  printf("\ncamctl_host_test: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
