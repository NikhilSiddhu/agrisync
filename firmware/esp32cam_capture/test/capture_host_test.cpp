// Host test for src/capture.h. A scripted FrameSource stands in for the camera
// and a recording SensorApi stands in for the sensor driver.
#include "capture.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

static int g_checks = 0, g_failed = 0;
#define CHECK(c) do { g_checks++; if (!(c)) { g_failed++; \
  std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

typedef std::vector<std::string> Calls;

struct FakeSensor : SensorApi {
  Calls calls;
  uint16_t aec = 321;
  uint8_t agc = 7;
  void rec(const char* n, int v) { char b[48]; std::snprintf(b, sizeof b, "%s %d", n, v); calls.push_back(b); }
  void set_exposure_ctrl(int v) override { rec("set_exposure_ctrl", v); }
  void set_aec2(int v) override           { rec("set_aec2", v); }
  void set_ae_level(int v) override       { rec("set_ae_level", v); }
  void set_aec_value(int v) override      { rec("set_aec_value", v); }
  void set_gain_ctrl(int v) override      { rec("set_gain_ctrl", v); }
  void set_gainceiling(int v) override    { rec("set_gainceiling", v); }
  void set_whitebal(int v) override       { rec("set_whitebal", v); }
  void set_awb_gain(int v) override       { rec("set_awb_gain", v); }
  void set_lenc(int v) override           { rec("set_lenc", v); }
  void set_bpc(int v) override            { rec("set_bpc", v); }
  void set_wpc(int v) override            { rec("set_wpc", v); }
  uint16_t aecValue() override            { return aec; }
  uint8_t  agcGain() override             { return agc; }
};

// Frames come from a script of means. When the script runs out, the last mean repeats.
struct FakeSource : FrameSource {
  FakeSensor sensor_;
  std::vector<int> means;      // -1 = grab fails
  size_t grabs = 0;
  uint32_t clock = 0, msPerGrab = 10;
  bool hasPsram = true;
  FrameKeeper<int> keep;
  int nextId = 1;
  ~FakeSource() { if (keep.cur) delete keep.cur; }
  SensorApi& sensor() override { return sensor_; }
  bool haveFrame() override { return keep.cur != nullptr; }
  bool grabMean(uint8_t& m) override {
    size_t i = grabs < means.size() ? grabs : means.size() - 1;
    grabs++;
    clock += msPerGrab;
    if (means[i] < 0) return keep.offer((int*)nullptr, [](int*) {});
    m = (uint8_t)means[i];
    return keep.offer(new int(nextId++), [](int* p) { delete p; });
  }
  uint32_t nowMs() override { return clock; }
  bool psram() override { return hasPsram; }
};

static std::vector<int> rep(int v, int n) { return std::vector<int>(n, v); }
static std::vector<int> cat(std::vector<int> a, const std::vector<int>& b) { a.insert(a.end(), b.begin(), b.end()); return a; }
static bool has(const Calls& c, const std::string& s) { for (auto& x : c) if (x == s) return true; return false; }
static int count(const Calls& c, const std::string& s) { int n = 0; for (auto& x : c) if (x == s) n++; return n; }

static const CamCfg kCfg = { 0, 2, 8 };

// ---------------------------------------------------------------- warm-up
static void stable_after_settling() {
  FakeSource f; f.means = {100, 150, 180, 190, 191, 192, 192, 50};
  uint8_t last = 0;
  bool ok = warmUpUntilStable(f, 20, 3000, &last);
  CHECK(ok);
  CHECK(f.grabs == 7);      // three consecutive small deltas: 1, 1, 0
  CHECK(last == 192);
}
static void stable_delta_boundary() {
  { FakeSource f; f.means = {100, 102, 104, 106};   // deltas of 2 are stable
    CHECK(warmUpUntilStable(f)); CHECK(f.grabs == 4); }
  { FakeSource f; f.means = {100, 103, 106, 109, 112, 115, 118, 121, 124};   // deltas of 3 are not
    CHECK(!warmUpUntilStable(f, 9)); CHECK(f.grabs == 9); }
  { FakeSource f; f.means = {100, 101, 102, 150, 151, 152, 153};   // a jump resets the run
    CHECK(warmUpUntilStable(f)); CHECK(f.grabs == 7); }
  { FakeSource f; f.means = {100, 101, 102, -1, 103, 104, 105, 106};   // a failed grab resets the run
    CHECK(warmUpUntilStable(f)); CHECK(f.grabs == 8); }
}
static void gives_up_at_max_frames() {
  FakeSource f; f.means = {100, 200};   // never settles (the last mean repeats, so build a long run)
  f.means.clear();
  for (int i = 0; i < 40; i++) f.means.push_back(i % 2 ? 200 : 100);
  uint8_t last = 0;
  CHECK(!warmUpUntilStable(f, 20, 3000, &last));
  CHECK(f.grabs == 20);
  CHECK(last == 200);
  FakeSource g; g.means = f.means;
  CHECK(!warmUpUntilStable(g, 5));
  CHECK(g.grabs == 5);
}
static void gives_up_at_max_ms() {
  FakeSource f; f.msPerGrab = 500;
  for (int i = 0; i < 40; i++) f.means.push_back(i % 2 ? 200 : 100);
  CHECK(!warmUpUntilStable(f, 20, 3000));
  CHECK(f.grabs == 6);      // 6 x 500 ms reaches the 3000 ms budget
}

// -------------------------------------------------------------- captureOne
static void initial_sensor_calls() {
  FakeSource f; f.means = rep(120, 10);
  CamCfg c = { -1, 3, 8 };
  captureOne(f, c);
  Calls want = {"set_exposure_ctrl 1", "set_aec2 1", "set_ae_level -1", "set_gain_ctrl 1",
                "set_gainceiling 3", "set_whitebal 1", "set_awb_gain 1",
                "set_lenc 1", "set_bpc 1", "set_wpc 1"};
  CHECK(f.sensor_.calls == want);
}
static void no_retry_in_range() {
  FakeSource f; f.means = rep(120, 10);
  CapMeta m = captureOne(f, kCfg);
  CHECK(m.tries == 1);
  CHECK(m.mean == 120);
  CHECK(f.grabs == 4);
  CHECK(f.sensor_.calls.size() == 10);   // only the initial settings
  CHECK(m.aec == 321); CHECK(m.agc == 7); CHECK(m.psram);
}
static void range_edges() {
  int in[] = {40, 215}, out[] = {39, 216};
  for (int v : in)  { FakeSource f; f.means = rep(v, 10); CHECK(captureOne(f, kCfg).tries == 1); }
  for (int v : out) { FakeSource f; f.means = rep(v, 10); CHECK(captureOne(f, kCfg).tries >= 2); }
}
static void retry_when_too_bright() {
  FakeSource f; f.means = cat(rep(230, 4), rep(180, 10));
  CapMeta m = captureOne(f, kCfg);
  CHECK(m.tries == 2);
  CHECK(m.mean == 180);
  CHECK(f.sensor_.calls.size() == 11);
  CHECK(f.sensor_.calls[10] == "set_ae_level -1");   // brighter than range: ev down
  CHECK(!has(f.sensor_.calls, "set_exposure_ctrl 0"));
}
static void retry_when_too_dark() {
  FakeSource f; f.means = cat(rep(20, 4), rep(100, 10));
  CapMeta m = captureOne(f, kCfg);
  CHECK(m.tries == 2);
  CHECK(m.mean == 100);
  CHECK(f.sensor_.calls.size() == 11);
  CHECK(f.sensor_.calls[10] == "set_ae_level 1");    // darker than range: ev up
}
static void retry_clamps_ev() {
  FakeSource f; f.means = cat(rep(230, 4), rep(180, 10));
  CamCfg c = { -2, 2, 8 };
  captureOne(f, c);
  CHECK(f.sensor_.calls.back() == "set_ae_level -2");
  FakeSource g; g.means = cat(rep(20, 4), rep(100, 10));
  CamCfg d = { 2, 2, 8 };
  captureOne(g, d);
  CHECK(g.sensor_.calls.back() == "set_ae_level 2");
}
static void manual_fallback_after_failed_retry_bright() {
  FakeSource f; f.means = cat(cat(rep(230, 4), rep(225, 4)), {160, 161, 162});
  CapMeta m = captureOne(f, kCfg);
  CHECK(m.tries == 3);
  CHECK(m.mean == 162);       // whatever the manual frame measured
  CHECK(f.grabs == 11);       // 4 + 4 + exactly 3 manual frames
  Calls tail(f.sensor_.calls.begin() + 11, f.sensor_.calls.end());
  Calls want = {"set_exposure_ctrl 0", "set_aec2 0", "set_aec_value 150"};
  CHECK(tail == want);
  CHECK(f.sensor_.calls[10] == "set_ae_level -1");
  CHECK(!has(f.sensor_.calls, "set_gainceiling 4"));
}
static void manual_fallback_after_failed_retry_dark() {
  FakeSource f; f.means = cat(cat(rep(10, 4), rep(25, 4)), {30, 31, 32});
  CapMeta m = captureOne(f, kCfg);
  CHECK(m.tries == 3);
  CHECK(m.mean == 32);
  CHECK(f.grabs == 11);
  Calls tail(f.sensor_.calls.begin() + 11, f.sensor_.calls.end());
  Calls want = {"set_exposure_ctrl 0", "set_aec2 0", "set_aec_value 800", "set_gainceiling 4"};  // 2 + 2
  CHECK(tail == want);
  CHECK(f.sensor_.calls[10] == "set_ae_level 1");
}
static void manual_dark_gain_is_capped() {
  FakeSource f; f.means = cat(cat(rep(10, 4), rep(25, 4)), {30, 31, 32});
  CamCfg c = { 0, 5, 8 };
  captureOne(f, c);
  CHECK(f.sensor_.calls.back() == "set_gainceiling 6");   // 5 + 2 capped at the maximum, 6
  FakeSource g; g.means = f.means;
  CamCfg d = { 0, 6, 8 };
  captureOne(g, d);
  CHECK(g.sensor_.calls.back() == "set_gainceiling 6");
}
static void manual_direction_uses_retry_mean() {
  // first pass too bright, retry overshoots to too dark: manual follows the LATEST mean
  FakeSource f; f.means = cat(cat(rep(230, 4), rep(20, 4)), {30, 31, 32});
  CapMeta m = captureOne(f, kCfg);
  CHECK(m.tries == 3);
  CHECK(has(f.sensor_.calls, "set_aec_value 800"));
  CHECK(!has(f.sensor_.calls, "set_aec_value 150"));
}
static void retry_in_range_stops_before_manual() {
  FakeSource f; f.means = cat(rep(230, 4), rep(215, 4));
  CapMeta m = captureOne(f, kCfg);
  CHECK(m.tries == 2);
  CHECK(!has(f.sensor_.calls, "set_exposure_ctrl 0"));
  CHECK(count(f.sensor_.calls, "set_ae_level -1") == 1);
}
static void unstable_but_in_range_is_accepted() {
  FakeSource f;
  for (int i = 0; i < 40; i++) f.means.push_back(i % 2 ? 160 : 100);
  CapMeta m = captureOne(f, kCfg);
  CHECK(m.tries == 1);
  CHECK(f.grabs == 20);
}
static void no_psram_reported() {
  FakeSource f; f.means = rep(120, 10); f.hasPsram = false;
  CHECK(!captureOne(f, kCfg).psram);
}

// ------------------------------------------------------------- flash LED
struct FakeGpio : GpioApi {
  std::vector<std::string> ev;
  void pinModeOutput(uint8_t p) override { ev.push_back("mode " + std::to_string(p)); }
  void write(uint8_t p, bool hi) override { ev.push_back("write " + std::to_string(p) + (hi ? " 1" : " 0")); }
};
static void flash_led_held_low() {
  FakeGpio g;
  holdFlashLedLow(g);
  CHECK(FLASH_LED_PIN == 4);
  CHECK(g.ev.size() == 2);
  CHECK(g.ev[0] == "write 4 0");   // level first, so the pin never glitches high when it becomes an output
  CHECK(g.ev[1] == "mode 4");
  for (auto& e : g.ev) CHECK(e != "write 4 1");
}

// -------------------------------------------------------- CAMCFG parsing
static void camcfg_parses_strictly() {
  CamCfg c;
  CHECK(parseCamCfg("CAMCFG ev=-1;g=3;f=10", c));
  CHECK(c.ev == -1 && c.gain == 3 && c.frame == 10);
  CHECK(parseCamCfg("CAMCFG ev=0;g=0;f=4\r\n", c));
  CHECK(c.ev == 0 && c.gain == 0 && c.frame == 4);
  CHECK(parseCamCfg("CAMCFG ev=2;g=6;f=12\n", c));
  CHECK(c.ev == 2 && c.gain == 6 && c.frame == 12);
  const char* bad[] = {
    "", "CAMCFG", "CAMCFG ", "CAMCFG ev=1;g=2", "CAMCFG ev=1;g=2;f=", "CAMCFG ev=;g=2;f=8",
    "CAMCFG ev=1;g=2;f=8;", "CAMCFG ev=1;g=2;f=8;x=1", "CAMCFG ev=1; g=2;f=8", "CAMCFG  ev=1;g=2;f=8",
    "camcfg ev=1;g=2;f=8", "CAMCFG g=2;ev=1;f=8", "CAMCFG ev=3;g=2;f=8", "CAMCFG ev=-3;g=2;f=8",
    "CAMCFG ev=1;g=7;f=8", "CAMCFG ev=1;g=2;f=3", "CAMCFG ev=1;g=2;f=13", "CAMCFG ev=+1;g=2;f=8",
    "CAMCFG ev=1x;g=2;f=8", "CAMCFG ev=1;g=-1;f=8", "CAMCFG ev=1;g=2;f=99999999999999999999",
    "CAMCFG ev=99999999999999999999;g=2;f=8", "CAMCFG ev=1;g=2;f=8 junk", "XCAMCFG ev=1;g=2;f=8",
    "CAMCFG ev=1;g=2;f=008", "CAMCFG ev=--1;g=2;f=8", "CAMCFG ev=-;g=2;f=8",
  };
  for (const char* s : bad) { CamCfg d = {9, 9, 9}; CHECK(!parseCamCfg(s, d)); }
  CHECK(!parseCamCfg(nullptr, c));
  std::string longline = "CAMCFG ev=1;g=2;f=8" + std::string(5000, '1');
  CHECK(!parseCamCfg(longline.c_str(), c));
}
static void camcfg_malformed_falls_back_to_defaults() {
  CamCfg d = camCfgOrDefault("CAMCFG ev=oops");
  CHECK(d.ev == 0 && d.gain == 2 && d.frame == 8);
  d = camCfgOrDefault(nullptr);
  CHECK(d.ev == 0 && d.gain == 2 && d.frame == 8);
  d = camCfgOrDefault("CAMCFG ev=1;g=4;f=9");
  CHECK(d.ev == 1 && d.gain == 4 && d.frame == 9);
}
static void camcfg_reader() {
  { CamCfgReader r;
    const char* s = "boot noise\nrst:0x1 (POWERON)\nCAMCFG ev=1;g=4;f=9\n";
    bool done = false; for (const char* p = s; *p; p++) done = r.feed(*p);
    CHECK(done); CHECK(r.cfg.ev == 1 && r.cfg.gain == 4 && r.cfg.frame == 9); CHECK(r.valid); }
  { CamCfgReader r;
    const char* s = "CAMCFG ev=9;g=4;f=9\n";
    bool done = false; for (const char* p = s; *p; p++) done = r.feed(*p);
    CHECK(done); CHECK(!r.valid); CHECK(r.cfg.ev == 0 && r.cfg.gain == 2 && r.cfg.frame == 8); }
  { CamCfgReader r;   // an endless garbage line must not overflow or crash
    bool any = false; for (int i = 0; i < 100000; i++) any = any || r.feed('A');
    CHECK(!any);
    for (const char* p = "\nCAMCFG ev=0;g=1;f=8\n"; *p; p++) any = r.feed(*p);
    CHECK(any); CHECK(r.valid && r.cfg.gain == 1); }
  { CamCfgReader r;   // an overlong line that starts like CAMCFG is a malformed CAMCFG
    for (const char* p = "CAMCFG ev=1;g=2;f=8"; *p; p++) r.feed(*p);
    bool done = false; for (int i = 0; i < 200; i++) done = r.feed('9') || done;
    done = r.feed('\n') || done;
    CHECK(done); CHECK(!r.valid); CHECK(r.cfg.gain == 2); }
}

// ------------------------------------------------------ meta on the wire
static void meta_query_format() {
  CapMeta m = {1200, 9, 128, 2, true};
  char q[96];
  CHECK(formatMetaQuery(m, q, sizeof q));
  CHECK(std::string(q) == "?aec=1200&agc=9&mean=128&tries=2&psram=1");
  CapMeta n = {0, 0, 0, 1, false};
  CHECK(formatMetaQuery(n, q, sizeof q));
  CHECK(std::string(q) == "?aec=0&agc=0&mean=0&tries=1&psram=0");
  char tiny[10];
  CHECK(!formatMetaQuery(m, tiny, sizeof tiny));
}
static void photo_name_carries_meta() {
  CapMeta m = {1200, 9, 128, 2, true};
  char name[PHOTOLINK_NAME_MAX + 1];
  CHECK(photoNameWithMeta("img_00012_000034.jpg", m, name, sizeof name));
  CHECK(std::string(name) == "img_00012_000034.jpg?aec=1200&agc=9&mean=128&tries=2&psram=1");
  CapMeta big = {65535, 255, 255, 3, true};
  CHECK(photoNameWithMeta("img_99999_999999.jpg", big, name, sizeof name));
  CHECK(strlen(name) <= PHOTOLINK_NAME_MAX);
  CHECK(!photoNameWithMeta("a_very_long_file_name_that_will_never_fit_in_the_frame_header.jpg", m, name, sizeof name));
}

static void mean_216_retries_215_does_not() {
  FakeSource a; a.means = rep(215, 10);
  CapMeta ma = captureOne(a, kCfg);
  CHECK(ma.tries == 1); CHECK(count(a.sensor_.calls, "set_ae_level 0") == 1);
  FakeSource b; b.means = cat(rep(216, 4), rep(150, 10));
  CapMeta mb = captureOne(b, kCfg);
  CHECK(mb.tries == 2); CHECK(b.sensor_.calls.back() == "set_ae_level -1");
}
static void every_manual_grab_fails_single_attempt() {
  FakeSource f; f.means = cat(cat(rep(230, 4), rep(225, 4)), rep(-1, 3));
  CapMeta m;
  CHECK(captureAttempt(f, kCfg, m));     // the last good frame is still held
  CHECK(m.tries == 3);
  CHECK(m.mean == 225);
  CHECK(f.grabs == 11);                  // one pass: 4 + 4 + 3, no loop
  CHECK(f.keep.cur != nullptr && *f.keep.cur == 8);   // frame #8, from the retry
}
static void failed_final_grab_keeps_last_good_frame() {
  FakeSource f; f.means = {100, 100, 100, 100, -1};
  uint8_t last = 0;
  CHECK(warmUpUntilStable(f, 5, 3000, &last));       // stable at 4, stops before the failure
  FakeSource g; g.means = {100, 101, 150, 100, 130, -1};
  warmUpUntilStable(g, 6, 3000, &last);
  CHECK(g.grabs == 6);
  CHECK(g.keep.cur != nullptr && *g.keep.cur == 5);  // the failed 6th grab did not drop frame 5
  CHECK(last == 130);
}
static void no_frame_at_all_is_one_bounded_attempt() {
  FakeSource f; f.means = rep(-1, 1);
  CapMeta m;
  CHECK(!captureAttempt(f, kCfg, m));
  CHECK(f.grabs <= 20 + 20 + 3);
  CHECK(!f.haveFrame());
}
static void camcfg_embedded_nul_defaults() {
  CamCfg c = {9, 9, 9};
  const char nul[] = "CAMCFG ev=1;g=2;f=8\0junk";
  CHECK(!parseCamCfgN(nul, sizeof nul - 1, c));
  const char nul2[] = "CAMCFG ev=1;g=2;f=8\0";
  CHECK(!parseCamCfgN(nul2, sizeof nul2 - 1, c));
  const char ctl[] = "CAMCFG ev=1;g=\x01" "2;f=8";
  CHECK(!parseCamCfgN(ctl, sizeof ctl - 1, c));
  const char hi[] = "CAMCFG ev=1;g=2;f=8\x7f";
  CHECK(!parseCamCfgN(hi, sizeof hi - 1, c));
  const char hi2[] = "CAMCFG ev=1;g=2;f=8\xff";
  CHECK(!parseCamCfgN(hi2, sizeof hi2 - 1, c));
  const char ok[] = "CAMCFG ev=1;g=2;f=8\r\n";
  CHECK(parseCamCfgN(ok, sizeof ok - 1, c));
  CamCfgReader r;
  for (size_t i = 0; i < sizeof nul - 1; i++) r.feed(nul[i]);
  CHECK(r.feed('\n'));
  CHECK(!r.valid); CHECK(r.cfg.ev == 0 && r.cfg.gain == 2 && r.cfg.frame == 8);
}

int main() {
  struct { const char* n; void (*f)(); } tests[] = {
    {"stable_after_settling", stable_after_settling},
    {"stable_delta_boundary", stable_delta_boundary},
    {"gives_up_at_max_frames", gives_up_at_max_frames},
    {"gives_up_at_max_ms", gives_up_at_max_ms},
    {"initial_sensor_calls", initial_sensor_calls},
    {"no_retry_in_range", no_retry_in_range},
    {"range_edges", range_edges},
    {"retry_when_too_bright", retry_when_too_bright},
    {"retry_when_too_dark", retry_when_too_dark},
    {"retry_clamps_ev", retry_clamps_ev},
    {"manual_fallback_after_failed_retry_bright", manual_fallback_after_failed_retry_bright},
    {"manual_fallback_after_failed_retry_dark", manual_fallback_after_failed_retry_dark},
    {"manual_dark_gain_is_capped", manual_dark_gain_is_capped},
    {"manual_direction_uses_retry_mean", manual_direction_uses_retry_mean},
    {"retry_in_range_stops_before_manual", retry_in_range_stops_before_manual},
    {"unstable_but_in_range_is_accepted", unstable_but_in_range_is_accepted},
    {"no_psram_reported", no_psram_reported},
    {"flash_led_held_low", flash_led_held_low},
    {"camcfg_parses_strictly", camcfg_parses_strictly},
    {"camcfg_malformed_falls_back_to_defaults", camcfg_malformed_falls_back_to_defaults},
    {"camcfg_reader", camcfg_reader},
    {"meta_query_format", meta_query_format},
    {"photo_name_carries_meta", photo_name_carries_meta},
    {"mean_216_retries_215_does_not", mean_216_retries_215_does_not},
    {"every_manual_grab_fails_single_attempt", every_manual_grab_fails_single_attempt},
    {"failed_final_grab_keeps_last_good_frame", failed_final_grab_keeps_last_good_frame},
    {"no_frame_at_all_is_one_bounded_attempt", no_frame_at_all_is_one_bounded_attempt},
    {"camcfg_embedded_nul_defaults", camcfg_embedded_nul_defaults},
  };
  int nt = (int)(sizeof tests / sizeof tests[0]);
  for (int i = 0; i < nt; i++) {
    int before = g_failed;
    tests[i].f();
    std::printf("%s %s\n", g_failed == before ? "ok  " : "FAIL", tests[i].n);
  }
  std::printf("%d tests, %d checks, %d failed\n", nt, g_checks, g_failed);
  return g_failed ? 1 : 0;
}
