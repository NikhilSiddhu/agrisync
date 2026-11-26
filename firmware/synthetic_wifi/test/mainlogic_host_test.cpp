/*
 * Host test for src/mainlogic.h: the pure decisions main.cpp makes (load
 * interlock, wrap-safe deadlines, brownout boot gate, RTC heartbeat, upload
 * backoff, restart veto, OTA window, PROV_SEQ0 seeding, reset strings).
 *
 *   firmware/synthetic_wifi/test/run_all.sh mainlogic
 */
#include <cstdio>
#include <cstring>

#include "arduino_shim.h"
#include <ArduinoJson.h>
#include "crashlog.h"
#include "record.h"
#include "mainlogic.h"
#include "vectors.h"

static int g_pass = 0, g_fail = 0;
static const char *g_case = "";
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #c); } } while (0)
static void beginCase(const char *n) { g_case = n; printf("== %s\n", n); }

static const uint32_t MIN_MS = 60000, HOUR_MS = 3600000;

// main.cpp's photoService hooks around mlPhotoAttempt, faked: a persisted .n file that survives a
// reboot (RAM does not), an FS lock whose discipline is checked, and a POST that can crash the box.
struct Crash {};
struct PhotoDisk { bool present = true; PhotoTries file; bool failPut = false; int failPutAfter = -1; int puts = 0;
                   int finished = -1; int posts = 0; };
struct AttemptSim {
  PhotoDisk &d; int status = 201; bool crash = false, loadOk = true, locked = true, lockBad = false;
  PhotoTries ram; bool haveRam = false; PhotoNext settledNx = PHN_KEEP; int settledSt = 0;
  explicit AttemptSim(PhotoDisk &disk) : d(disk) {}
  void lock() { lockBad |= locked; locked = true; }
  void unlock() { lockBad |= !locked; locked = false; }
  PhotoTries tries() { lockBad |= !locked; return haveRam ? ram : d.file; }
  bool putTries(const PhotoTries &t) {
    lockBad |= !locked; ram = t; haveRam = true; d.puts++;
    if (d.failPut || d.failPutAfter == 0) return false;
    if (d.failPutAfter > 0) d.failPutAfter--;
    d.file = t; return true;
  }
  bool load() { lockBad |= !locked; return loadOk; }
  int post() { lockBad |= locked; d.posts++; if (crash) throw Crash(); return status; }
  void settled(int st, PhotoNext nx, const PhotoTries &, bool) { lockBad |= locked; settledSt = st; settledNx = nx; }
  void finish(PhotoNext nx, const PhotoTries &) { lockBad |= !locked; d.finished = nx; d.present = false; }
};
// One slot from boot: the head photo, the FS lock held (main.cpp picks the head under it).
static int attempt(PhotoDisk &d, int status, bool acked = true, bool crash = false, AttemptSim *out = nullptr) {
  AttemptSim h(d); h.status = status; h.crash = crash;
  int r;
  try { r = mlPhotoAttempt(h, acked); } catch (Crash &) { r = -100; }   // a reboot: RAM is gone
  if (r != -100) CHECK(!h.locked && !h.lockBad);
  if (out) { out->ram = h.ram; out->haveRam = h.haveRam; out->settledSt = h.settledSt; out->settledNx = h.settledNx; }
  return r;
}

int main() {
  beginCase("camera_and_modem_never_overlap");
  {
    CHECK(loadsAllowed(false, false));   // plan.md G3: the one decision
    CHECK(loadsAllowed(true, false));
    CHECK(loadsAllowed(false, true));
    CHECK(!loadsAllowed(true, true));
    Loads l;
    CHECK(loadsModemOn(l));
    CHECK(!loadsCamOn(l));               // modem powered: the camera may not start
    CHECK(l.modem && !l.cam);
    loadsModemOff(l);                    // G3 order: modem down, cam, cam cut, modem up
    CHECK(loadsCamOn(l));
    CHECK(!loadsModemOn(l));             // camera powered: the modem may not start
    CHECK(l.cam && !l.modem);
    loadsCamOff(l);
    CHECK(loadsModemOn(l));
    // every interleaving of requests keeps them apart
    for (unsigned m = 0; m < 256; m++) {
      Loads x;
      for (int i = 0; i < 8; i++) {
        switch ((m >> i) & 1 ? (i % 2) * 2 : (i % 2) * 2 + 1) {
          case 0: loadsCamOn(x); break;
          case 1: loadsCamOff(x); break;
          case 2: loadsModemOn(x); break;
          default: loadsModemOff(x); break;
        }
        CHECK(!(x.cam && x.modem));
      }
    }
  }

  beginCase("scheduler_across_millis_wrap");
  {
    Deadline d;
    CHECK(deadlineDue(d, 12345, 300000));          // never run: due at once
    uint32_t t = 0xFFFFFFFFu - 60000;
    deadlineMark(d, t);
    CHECK(!deadlineDue(d, t + 1, 300000));
    CHECK(!deadlineDue(d, t + 299999, 300000));     // wrapped past 0, not yet due
    CHECK(deadlineDue(d, t + 300000, 300000));      // == 239999 after the wrap
    CHECK(deadlineDue(d, t + 900000, 300000));
    deadlineMark(d, t + 300000);
    CHECK(!deadlineDue(d, t + 300001, 300000));
    CHECK(deadlineDue(d, t + 600000, 300000));
  }

  beginCase("modem_held_off_below_floor_at_boot");
  {
    BrownoutRtc rtc;
    memset(&rtc, 0xA5, sizeof rtc);                 // garbage: treated as empty
    BootGate g = bootGateBegin(rtc, false, 0, 11500);
    CHECK(g.gateMv == 11500 && g.holdMs == 0);
    CHECK(!bootGateOpen(g, 11400, 1000, 0));         // below the shedding floor
    CHECK(!bootGateOpen(g, 11500, 2000, 0));         // at the floor is not above it
    CHECK(!bootGateOpen(g, 0, 3000, 1000));          // unknown battery, not for long
    CHECK(bootGateOpen(g, 11501, 4000, 0));
    CHECK(bootGateOpen(g, 11000, 5000, 0));          // latched: later sags are power-state work
    BootGate u = bootGateBegin(rtc, false, 0, 11500);
    CHECK(bootGateOpen(u, 0, 7 * HOUR_MS, 6 * HOUR_MS));   // ADC dead for 6 h: do not go dark forever
  }

  beginCase("brownout_backoff_holds_modem");
  {
    BrownoutRtc rtc;
    memset(&rtc, 0, sizeof rtc);
    BootGate g = bootGateBegin(rtc, true, 0, 11500);   // first brownout
    CHECK(g.gateMv == 11900 && g.holdMs == 0);
    CHECK(!bootGateOpen(g, 11800, 1000, 0));
    CHECK(bootGateOpen(g, 11901, 2000, 0));
    // second brownout 20 min later: hold 60 min whatever the battery says
    g = bootGateBegin(rtc, true, 20 * 60, 11500);
    CHECK(g.gateMv == 11900 && g.holdMs == 60 * MIN_MS);
    CHECK(!bootGateOpen(g, 12800, 59 * MIN_MS, 0));
    CHECK(bootGateOpen(g, 12800, 60 * MIN_MS, 0));
    // a third boot that is not a brownout, still inside the hour: gate back at the floor
    g = bootGateBegin(rtc, false, 10 * 60, 11500);
    CHECK(g.gateMv == 11500);
    CHECK(g.holdMs == 60 * MIN_MS);                   // two brownouts in the hour still hold
    // an hour after the first, the counter clears
    BrownoutRtc r2;
    memset(&r2, 0, sizeof r2);
    bootGateBegin(r2, true, 0, 11500);
    BootGate h = bootGateBegin(r2, true, 3700, 11500);   // previous boot ran 61 min
    CHECK(h.holdMs == 0);
    CHECK(h.gateMv == 11900);
    // the boot-time edge: 3599 s after the first still counts, 3600 s does not
    BrownoutRtc r4;
    memset(&r4, 0, sizeof r4);
    bootGateBegin(r4, true, 0, 11500);
    CHECK(bootGateBegin(r4, true, 3599, 11500).holdMs == 60 * MIN_MS);
    memset(&r4, 0, sizeof r4);
    bootGateBegin(r4, true, 0, 11500);
    CHECK(bootGateBegin(r4, true, 3600, 11500).holdMs == 0);
    // cleared at run time too, so a long boot then one brownout does not hold
    BrownoutRtc r3;
    memset(&r3, 0, sizeof r3);
    bootGateBegin(r3, true, 0, 11500);
    brownoutTick(r3, 3599);
    CHECK(r3.count == 1);
    brownoutTick(r3, 3600);
    CHECK(r3.count == 0);
    BootGate k = bootGateBegin(r3, true, 3700, 11500);
    CHECK(k.holdMs == 0);
  }

  beginCase("heartbeat_survives_reset");
  {
    HeartbeatRtc hb;
    memset(&hb, 0x5A, sizeof hb);
    CHECK(hbRead(hb) == 0);
    hbWrite(hb, 86400 * 3 + 17);
    // a panic or watchdog reset keeps RTC_NOINIT as raw bytes: model that by copying them
    unsigned char raw[sizeof hb];
    memcpy(raw, &hb, sizeof hb);
    HeartbeatRtc after;
    memcpy(&after, raw, sizeof after);
    CHECK(hbRead(after) == 86400 * 3 + 17);
    hbWrite(after, 5);
    CHECK(hbRead(after) == 5);
  }

  beginCase("heartbeat_rejects_garbage");
  {
    HeartbeatRtc hb;
    hbWrite(hb, 1234);
    for (size_t byte = 0; byte < sizeof hb; byte++) {
      for (int bit = 0; bit < 8; bit++) {
        HeartbeatRtc x = hb;
        reinterpret_cast<unsigned char *>(&x)[byte] ^= (unsigned char)(1u << bit);
        CHECK(hbRead(x) == 0);
      }
    }
    HeartbeatRtc z;
    memset(&z, 0, sizeof z);
    CHECK(hbRead(z) == 0);
    memset(&z, 0xFF, sizeof z);
    CHECK(hbRead(z) == 0);
    unsigned s = 1;
    for (int i = 0; i < 1000; i++) {                 // power-on RTC contents
      for (size_t b = 0; b < sizeof z; b++) { s = s * 1103515245u + 12345u; reinterpret_cast<unsigned char *>(&z)[b] = (unsigned char)(s >> 16); }
      CHECK(hbRead(z) == 0);
    }
  }

  beginCase("prov_seq0_seeds_first_seq");
  {
    g_nvs.clear();
    {
      Preferences p; p.begin("ps17", true);
      CHECK(provSeqSeed(p.isKey("seq_hi"), p.getUInt("seq_hi", 0), 5000) == 5000);
      p.end();
    }
    SeqAllocator a;
    a.begin(provSeqSeed(false, 0, 5000));
    CHECK(a.next() == 5000);                          // the first seq this box ever sends
    CHECK(a.next() == 5001);
    {
      Preferences p; p.begin("ps17", true);
      CHECK(p.isKey("seq_hi"));
      uint32_t stored = p.getUInt("seq_hi", 0);
      CHECK(stored == 5064);
      // a reboot: the stored counter wins, PROV_SEQ0 is ignored from now on
      CHECK(provSeqSeed(true, stored, 5000) == 5064);
      p.end();
    }
    SeqAllocator b;
    b.begin(provSeqSeed(true, 5064, 5000));
    CHECK(b.next() == 5064);
    CHECK(provSeqSeed(false, 0, 0) == 0);             // 0 would mean "start at 1"; PROV_SEQ0 must be >= 1
  }

  beginCase("reset_strings_match_contract");
  {
    const char *want[] = {"poweron", "brownout", "panic", "watchdog", "software", "deepsleep", "external", "other", "ota"};
    for (const char *w : want) CHECK(resetStringValid(w));
    CHECK(!resetStringValid(""));
    CHECK(!resetStringValid(nullptr));
    CHECK(!resetStringValid("unknown"));
    CHECK(!resetStringValid("Panic"));
    CHECK(!resetStringValid("brownou"));
    bool seen[9] = {};
    for (int r = -1; r <= 20; r++) {
      for (int ota = 0; ota < 2; ota++) {
        const char *s = crashResetString(r, ota);
        CHECK(resetStringValid(s));
        for (int i = 0; i < 9; i++) if (!strcmp(s, want[i])) seen[i] = true;
      }
    }
    for (int i = 0; i < 9; i++) CHECK(seen[i]);       // every contract string is reachable
    // ...and the list is exactly fields.json's reset enum (Rootstock, read only)
    std::string text;
    JsonDocument f;
    CHECK(vecRead(vecDir() + "/fields.json", text) && !deserializeJson(f, text));
    JsonArrayConst en = f["fields"]["reset"]["enum"];
    CHECK(en.size() == 9);
    for (JsonVariantConst e : en) {
      const char *s = e.as<const char *>();
      CHECK(s && resetStringValid(s));
      bool listed = false;
      for (const char *w : want) if (s && !strcmp(s, w)) listed = true;
      CHECK(listed);
    }
  }

  beginCase("upload_backoff_never_tight");
  {
    CHECK(commsNextDelayMs(true, true, 900, 0) == 5000);       // more queued: drain soon
    CHECK(commsNextDelayMs(true, false, 900, 0) == 900000);
    CHECK(commsNextDelayMs(false, true, 900, 1) == 60000);     // EBIG / unparsed / transport
    CHECK(commsNextDelayMs(false, true, 900, 2) == 120000);
    CHECK(commsNextDelayMs(false, true, 900, 4) == 480000);
    CHECK(commsNextDelayMs(false, true, 900, 6) == 900000);    // capped at the upload period
    CHECK(commsNextDelayMs(false, true, 900, 60) == 900000);
    CHECK(commsNextDelayMs(false, false, 30, 1) == 30000);     // never below 30 s
    CHECK(commsNextDelayMs(false, false, 0, 1) == 30000);
    CHECK(commsNextDelayMs(true, false, 0, 0) == 30000);
    for (uint32_t n = 0; n < 100; n++) CHECK(commsNextDelayMs(false, true, 900, n) >= 30000);
  }

  beginCase("restart_vetoed_during_trial");
  {
    CHECK(!restartAllowed(true));
    CHECK(restartAllowed(false));
  }

  beginCase("fs_lock_wait_bounded");
  {
    CHECK(fsWaitFeed(0));
    CHECK(fsWaitFeed(9 * MIN_MS));
    CHECK(!fsWaitFeed(10 * MIN_MS));          // a stuck holder: stop feeding, let the TWDT act
  }

  beginCase("ota_window");
  {
    // 2027-01-15 04:30 UTC = 10:00 IST
    const int64_t morning = 1799987400;
    CHECK(otaWindowOpen(morning, true, 12600, 10));
    CHECK(!otaWindowOpen(morning, false, 12600, 10));          // clock not synced
    CHECK(!otaWindowOpen(morning, true, 12399, 10));           // battery under 12.4 V
    CHECK(otaWindowOpen(morning, true, 12400, 99));
    CHECK(!otaWindowOpen(morning, true, 12400, 100));          // queue backlog
    CHECK(!otaWindowOpen(morning - 3600 - 1, true, 12600, 0)); // 08:59:59 IST
    CHECK(otaWindowOpen(morning - 3600, true, 12600, 0));      // 09:00 IST
    CHECK(otaWindowOpen(morning + 6 * 3600 - 1, true, 12600, 0));   // 15:59:59
    CHECK(!otaWindowOpen(morning + 6 * 3600, true, 12600, 0));      // 16:00
    CHECK(!otaWindowOpen(morning + 12 * 3600, true, 12600, 0));     // 22:00
    CHECK(!otaWindowOpen(0, true, 12600, 0));
  }

  beginCase("power_unknown");
  {
    CHECK(powerUnknown(0, true, 0, 1000));                       // no resting reading
    CHECK(!powerUnknown(12500, true, 1000, 1000 + 6 * HOUR_MS - 1));
    CHECK(powerUnknown(12500, true, 1000, 1000 + 6 * HOUR_MS));  // stale for 6 h
    CHECK(powerUnknown(12500, false, 0, 10));                    // never accepted one
    uint32_t t = 0xFFFFFFFFu - 1000;
    CHECK(!powerUnknown(12500, true, t, t + 5 * HOUR_MS));       // across the wrap
    CHECK(powerUnknown(12500, true, t, t + 6 * HOUR_MS));
  }

  beginCase("get_path_device_last_exact");
  {
    // Rootstock 1.7 GET rule: &device=<id> is the LAST query parameter, inside the
    // signed path_and_query; the Pi verifies these exact bytes (no re-encoding).
    char out[160];
    int n = mlGetPath("/api/v1/firmware/chunk?v=1.7.1&off=5&len=9", "box-01", out, sizeof out);
    CHECK(strcmp(out, "/api/v1/firmware/chunk?v=1.7.1&off=5&len=9&device=box-01") == 0);
    CHECK(n == (int)strlen(out));
    n = mlGetPath("/api/v1/firmware/chunk?v=1.7.0&off=0&len=256", "PS_17", out, sizeof out);
    CHECK(strcmp(out, "/api/v1/firmware/chunk?v=1.7.0&off=0&len=256&device=PS_17") == 0);
    n = mlGetPath("/api/v1/ping", "a", out, sizeof out);     // a bare path gets '?'
    CHECK(strcmp(out, "/api/v1/ping?device=a") == 0 && n == 21);
    // exactly fits, and one byte short
    const char *want = "/x?device=ab";
    CHECK(mlGetPath("/x", "ab", out, strlen(want) + 1) == (int)strlen(want));
    CHECK(mlGetPath("/x", "ab", out, strlen(want)) == ML_ELONG && out[0] == 0);
    CHECK(ML_ELONG == -7 && ML_EARG == -10);                 // == MODEM_ELONG / MODEM_EARG
  }

  beginCase("get_path_rejects_unsafe_device");
  {
    char out[64];
    const char *bad[] = {"", "box 01", "a&b", "a/b", "a.b", "a?b", "a%20", "a=b", "\xc3\xa9", "a#"};
    for (const char *b : bad) {
      strcpy(out, "junk");
      CHECK(mlGetPath("/p?x=1", b, out, sizeof out) == ML_EARG);
      CHECK(out[0] == 0);
    }
    CHECK(mlGetPath("/p", nullptr, out, sizeof out) == ML_EARG);
    CHECK(mlGetPath(nullptr, "a", out, sizeof out) == ML_EARG);
    CHECK(mlGetPath("p", "a", out, sizeof out) == ML_EARG);           // not a path
    CHECK(mlDeviceIdOk("AZaz09_-"));
    char longId[66]; memset(longId, 'a', 65); longId[65] = 0;
    CHECK(!mlDeviceIdOk(longId));                                    // 64 at most
    longId[64] = 0;
    CHECK(mlDeviceIdOk(longId));
  }

  beginCase("get_retry_once_after_dated_401");
  {
    int calls = 0;
    int seq[4];
    bool dated = true;
    auto get = [&]() { return seq[calls++]; };
    auto hadDate = [&]() { return dated; };
    seq[0] = 401; seq[1] = 200;
    CHECK(mlGetRetry(get, hadDate) == 200 && calls == 2);           // the Date was adopted: once more
    calls = 0; seq[0] = 401; seq[1] = 401; seq[2] = 200;
    CHECK(mlGetRetry(get, hadDate) == 401 && calls == 2);           // never twice
    calls = 0; dated = false; seq[0] = 401;
    CHECK(mlGetRetry(get, hadDate) == 401 && calls == 1);           // no Date: no retry
    calls = 0; dated = true; seq[0] = 500;
    CHECK(mlGetRetry(get, hadDate) == 500 && calls == 1);
    calls = 0; seq[0] = -9;                                          // ENOCLOCK: nothing sent
    CHECK(mlGetRetry(get, hadDate) == -9 && calls == 1);
  }

  beginCase("link_verdict_from_status");
  {
    // trialLinkUp: any HTTP response from the Pi is link up; a transport failure is
    // down; a call that sent nothing (no key, too big, too long, no clock, bad arg) says nothing.
    CHECK(mlLinkVerdict(200) == 1);
    CHECK(mlLinkVerdict(401) == 1);
    CHECK(mlLinkVerdict(503) == 1);
    CHECK(mlLinkVerdict(100) == 1 && mlLinkVerdict(599) == 1);
    CHECK(mlLinkVerdict(-8) == 1);                                   // EBIG: a reply came, too big
    CHECK(mlLinkVerdict(713) == 0 && mlLinkVerdict(715) == 0);       // DNS, TLS
    CHECK(mlLinkVerdict(-1) == 0 && mlLinkVerdict(-5) == 0);         // EFAIL, EDNS
    CHECK(mlLinkVerdict(0) == 0);
    CHECK(mlLinkVerdict(-3) == -1 && mlLinkVerdict(-6) == -1 && mlLinkVerdict(-7) == -1);
    CHECK(mlLinkVerdict(-9) == -1 && mlLinkVerdict(-10) == -1);
  }

  beginCase("photo_query_exact");
  {
    char out[160];
    int n = mlPhotoQuery("box-01", "p_20271115_1030.jpg", "aec=300&agc=2&mean=118&tries=1&psram=0", out, sizeof out);
    CHECK(strcmp(out, "device=box-01&name=p_20271115_1030.jpg&enc=b64&aec=300&agc=2&mean=118&tries=1&psram=0") == 0);
    CHECK(n == (int)strlen(out));
    CHECK(mlPhotoQuery("box-01", "a.jpg", "", out, sizeof out) > 0);
    CHECK(strcmp(out, "device=box-01&name=a.jpg&enc=b64") == 0);
    CHECK(mlPhotoQuery("box 1", "a.jpg", "", out, sizeof out) == ML_EARG && out[0] == 0);
    CHECK(mlPhotoQuery("b", "a/b.jpg", "", out, sizeof out) == ML_EARG);
    CHECK(mlPhotoQuery("b", "", "", out, sizeof out) == ML_EARG);
    CHECK(mlPhotoQuery("b", "a.jpg", "x=1 2", out, sizeof out) == ML_EARG);
    CHECK(mlPhotoQuery("b", "a.jpg", "x=1#", out, sizeof out) == ML_EARG);
    CHECK(mlPhotoQuery("b", "a.jpg", "", out, 10) == ML_ELONG && out[0] == 0);
  }

  beginCase("desync_batch_matches_clock_skew_vector");
  {
    // protocol/1.7/vectors/clock-skew-401-then-ts0-accepted.json: setup body -> request body.
    static const char kSetup[] = "[{\"device_id\":\"TEST-BOX-1\",\"seq\":1,\"tq\":\"synced\",\"ts_src\":\"cntp\",\"sync_age_s\":120,\"boot\":7,\"up_s\":300,\"sampled_at\":1795584060,\"sht_temp_c\":28.4,\"sht_rh_pct\":61.2,\"sht_heater_s_ago\":3600,\"air_temp_c\":28.3,\"humidity_pct\":61.0,\"pressure_hpa\":1008.3,\"canopy_temp_c\":27.1,\"soil_temp_c\":24.6,\"soil_kpa\":31.5,\"leaf_wet_mv\":412,\"rain_tips\":0,\"rain_wet\":0.0,\"sky_temp_c\":12.5,\"ir_amb_c\":27.0,\"panel_v\":null,\"battery_v\":12.9,\"power_state\":0,\"sens\":{\"sht\":\"ok\",\"bme\":\"ok\",\"mlx\":\"ok\",\"soil\":\"ok\",\"leaf\":\"ok\",\"rain\":\"ok\"},\"modem_steps\":{\"attach\":1,\"pdp\":1,\"http\":1},\"crash\":null,\"reset\":null,\"core\":\"3.3.13\",\"idf\":\"5.5.6\",\"firmware\":\"1.7.0\",\"rssi\":-75,\"free_heap\":182340,\"min_heap\":150120,\"flash_free_kb\":1920,\"interval_s\":300,\"set_seq\":0,\"q_unacked\":0,\"ota_state\":null}]";
    static const char kRetry[] = "[{\"device_id\":\"TEST-BOX-1\",\"seq\":1,\"tq\":\"none\",\"ts_src\":\"none\",\"sync_age_s\":null,\"boot\":7,\"up_s\":300,\"sampled_at\":null,\"sht_temp_c\":28.4,\"sht_rh_pct\":61.2,\"sht_heater_s_ago\":3600,\"air_temp_c\":28.3,\"humidity_pct\":61.0,\"pressure_hpa\":1008.3,\"canopy_temp_c\":27.1,\"soil_temp_c\":24.6,\"soil_kpa\":31.5,\"leaf_wet_mv\":412,\"rain_tips\":0,\"rain_wet\":0.0,\"sky_temp_c\":12.5,\"ir_amb_c\":27.0,\"panel_v\":null,\"battery_v\":12.9,\"power_state\":0,\"sens\":{\"sht\":\"ok\",\"bme\":\"ok\",\"mlx\":\"ok\",\"soil\":\"ok\",\"leaf\":\"ok\",\"rain\":\"ok\"},\"modem_steps\":{\"attach\":1,\"pdp\":1,\"http\":1},\"crash\":null,\"reset\":null,\"core\":\"3.3.13\",\"idf\":\"5.5.6\",\"firmware\":\"1.7.0\",\"rssi\":-75,\"free_heap\":182340,\"min_heap\":150120,\"flash_free_kb\":1920,\"interval_s\":300,\"set_seq\":0,\"q_unacked\":0,\"ota_state\":null}]";
    static char buf[2048];
    strcpy(buf, kSetup);
    int n = mlDesyncBatch(buf, strlen(buf), sizeof buf);
    CHECK(n == (int)strlen(kRetry));
    CHECK(strcmp(buf, kRetry) == 0);
    CHECK(mlDesyncBatch(buf, strlen(buf), sizeof buf) == (int)strlen(kRetry));   // idempotent
    CHECK(strcmp(buf, kRetry) == 0);
  }

  beginCase("desync_batch_edges");
  {
    char buf[256];
    // Keys only: the same words inside string values are left alone; escapes respected.
    strcpy(buf, "[{\"note\":\"\\\"tq\\\":\\\"synced\\\"\",\"tq\":\"synced\",\"x\":\"sampled_at\"}]");
    char want[256];
    strcpy(want, "[{\"note\":\"\\\"tq\\\":\\\"synced\\\"\",\"tq\":\"none\",\"x\":\"sampled_at\"}]");
    CHECK(mlDesyncBatch(buf, strlen(buf), sizeof buf) == (int)strlen(want));
    CHECK(strcmp(buf, want) == 0);
    // Growth: short values get longer; two records, all four keys, whitespace after ':'.
    strcpy(buf, "[{\"tq\": \"x\",\"sync_age_s\":0,\"sampled_at\":5},{\"ts_src\":\"nitz\",\"sampled_at\":null}]");
    strcpy(want, "[{\"tq\": \"none\",\"sync_age_s\":null,\"sampled_at\":null},{\"ts_src\":\"none\",\"sampled_at\":null}]");
    size_t L = strlen(buf);
    CHECK(mlDesyncBatch(buf, L, strlen(want) + 1) == (int)strlen(want));
    CHECK(strcmp(buf, want) == 0);
    // One byte short: refused, buffer unchanged.
    strcpy(buf, "[{\"tq\":\"x\",\"sync_age_s\":0}]");
    char keep[256];
    strcpy(keep, buf);
    size_t need = strlen("[{\"tq\":\"none\",\"sync_age_s\":null}]") + 1;
    CHECK(mlDesyncBatch(buf, strlen(buf), need - 1) == -1);
    CHECK(strcmp(buf, keep) == 0);
    CHECK(mlDesyncBatch(buf, strlen(buf), need) == (int)need - 1);
    // Peak growth before a later shrink must also fit: grow 3 then shrink 6.
    strcpy(buf, "[{\"tq\":\"x\",\"sampled_at\":1795584060}]");
    strcpy(keep, buf);
    size_t L2 = strlen(buf);
    CHECK(mlDesyncBatch(buf, L2, L2 + 3) == -1);        // final fits, the peak does not
    CHECK(strcmp(buf, keep) == 0);
    CHECK(mlDesyncBatch(buf, L2, L2 + 4) == (int)L2 - 3);
    CHECK(strcmp(buf, "[{\"tq\":\"none\",\"sampled_at\":null}]") == 0);
    // Malformed: unterminated string, missing value; nothing to do; null and len >= cap.
    strcpy(buf, "[{\"tq\":\"synced}]");
    CHECK(mlDesyncBatch(buf, strlen(buf), sizeof buf) == -1);
    strcpy(buf, "[{\"tq\":}]");
    CHECK(mlDesyncBatch(buf, strlen(buf), sizeof buf) == -1);
    strcpy(buf, "[{\"a\":1}]");
    CHECK(mlDesyncBatch(buf, strlen(buf), sizeof buf) == (int)strlen("[{\"a\":1}]"));
    CHECK(strcmp(buf, "[{\"a\":1}]") == 0);
    CHECK(mlDesyncBatch(nullptr, 0, 10) == -1);
    CHECK(mlDesyncBatch(buf, 10, 10) == -1);
  }

  beginCase("carrier_seq_marked_only_after_append");
  {
    auto rec = [](uint32_t seq, bool appended, bool crash, bool ota, bool otaSame) {
      CarrierRecord r;
      r.seq = seq; r.appended = appended; r.crash = crash; r.ota = ota; r.otaSame = otaSame;
      return r;
    };
    Carriers c;
    mlMarkCarried(c, rec(10, false, true, true, true));   // append failed: nothing carries them
    CHECK(c.crashSeq == 0 && c.otaSeq == 0);
    mlMarkCarried(c, rec(11, true, true, true, true));
    CHECK(c.crashSeq == 11 && c.otaSeq == 11);
    mlMarkCarried(c, rec(12, true, true, true, true));    // the first carrier stays
    CHECK(c.crashSeq == 11 && c.otaSeq == 11);
    c = Carriers();
    mlMarkCarried(c, rec(13, true, false, true, false));  // ota string changed meanwhile: not carried
    CHECK(c.crashSeq == 0 && c.otaSeq == 0);
    mlMarkCarried(c, rec(14, true, true, false, true));   // carried only the crash
    CHECK(c.crashSeq == 14 && c.otaSeq == 0);
    mlMarkCarried(c, rec(15, true, false, true, true));   // only the ota_state: it lands in otaSeq
    CHECK(c.crashSeq == 14 && c.otaSeq == 15);
    c = Carriers();
    mlMarkCarried(c, rec(16, true, false, true, true));   // the ota_state alone never touches crashSeq
    CHECK(c.crashSeq == 0 && c.otaSeq == 16);
    mlMarkCarried(c, rec(17, true, true, true, false));   // otaSame gates only the ota mark
    CHECK(c.crashSeq == 17 && c.otaSeq == 16);
  }

  beginCase("ok_pending_survives_reboot_until_acked");
  {
    g_nvs.clear();
    {
      Preferences p;
      CHECK(!mlOkPendLoad(p, "1.7.0"));                  // nothing stored
      CHECK(mlOkPendSave(p, "1.7.0"));                   // the trial confirmed: ok:1.7.0 pending
    }
    {
      Preferences p;                                     // reboot before the ack
      CHECK(mlOkPendLoad(p, "1.7.0"));
      CHECK(mlOkPendLoad(p, "1.7.0"));                   // still there until acked
      CHECK(mlOkPendClear(p));                           // the carrying batch was acked
    }
    {
      Preferences p;                                     // reboot after the ack
      CHECK(!mlOkPendLoad(p, "1.7.0"));
      CHECK(mlOkPendClear(p));                           // nothing to clear is fine
      CHECK(mlOkPendSave(p, "1.7.0"));
      CHECK(!mlOkPendLoad(p, "1.7.1"));                  // another image runs: stale, removed
      CHECK(g_nvs.count("ps17/okpend") == 0);
      CHECK(!mlOkPendLoad(p, "1.7.0"));
      g_nvsFailWrites = true;
      CHECK(!mlOkPendSave(p, "1.7.0"));                  // a failed write is reported
      g_nvsFailWrites = false;
      CHECK(mlOkPendSave(p, "1.7.0"));
      g_nvsFailWrites = true;
      CHECK(!mlOkPendClear(p));                          // so is a failed clear; it stays pending
      g_nvsFailWrites = false;
      CHECK(mlOkPendLoad(p, "1.7.0"));
      CHECK(mlOkPendClear(p));
    }
    g_nvs.clear();
  }

  beginCase("photo_failure_paths");
  {
    auto run = [](int st, bool acked, PhotoTries &n) {
      PhotoTry t;
      t.status = st;
      t.readingsAcked = acked;
      return mlPhotoNext(t, n);
    };
    // Sent, or refused for good by the Pi: the files go.
    for (int st : {200, 201, 400, 413, 507}) {
      for (bool acked : {false, true}) {
        PhotoTries n; n.local = 1; n.pi = 4;
        CHECK(run(st, acked, n) == PHN_DELETE);
        CHECK(n.local == 1 && n.pi == 4);
      }
    }
    // Transport, 401, 404, 5xx with no readings acked this cycle: kept, nothing spent.
    for (int st : {-1, -5, -6, -9, 0, 401, 404, 500, 503, 599, 600, 714}) {
      PhotoTries n; n.local = 2; n.pi = 3;
      CHECK(run(st, false, n) == PHN_KEEP);
      CHECK(n.local == 2 && n.pi == 3);
    }
    // 401, 404 and 302 never count, even with the readings acked (the key or the route, not this
    // photo); nor does a transport or modem-side failure (no reply, 6xx/7xx): the Pi never answered.
    for (int st : {401, 404, 302, -1, -5, -6, -9, 0, 600, 601, 699, 700, 714}) {
      PhotoTries n;
      for (int i = 0; i < 50; i++) CHECK(run(st, true, n) == PHN_KEEP);
      CHECK(n.local == 0 && n.pi == 0);
    }
    // The Pi answered 5xx while the readings were acked: this photo's fault, counted.
    for (int st : {500, 502, 503, 599}) {
      PhotoTries n;
      CHECK(run(st, true, n) == PHN_KEEP && n.pi == 1 && n.local == 0);
    }
    CHECK(mlPhotoPiFail(500) && mlPhotoPiFail(503) && mlPhotoPiFail(599));
    CHECK(!mlPhotoPiFail(499) && !mlPhotoPiFail(401) && !mlPhotoPiFail(200));
    CHECK(!mlPhotoPiFail(0) && !mlPhotoPiFail(-1) && !mlPhotoPiFail(600) && !mlPhotoPiFail(700) &&
          !mlPhotoPiFail(714));
    CHECK(!mlPhotoPiFail(ML_EARG) && !mlPhotoPiFail(ML_ELONG) && !mlPhotoPiFail(ML_ETOOBIG));
    // A local failure (malloc, read, query, the modem refusing the size) is never final at once:
    // kept and retried in later slots, set aside after ML_PHOTO_TRIES, acked or not.
    for (int st : {ML_EARG, ML_ELONG, ML_ETOOBIG}) {
      for (bool acked : {false, true}) {
        PhotoTries n;
        CHECK(run(st, acked, n) == PHN_KEEP && n.local == 1);
        CHECK(run(st, acked, n) == PHN_KEEP && n.local == 2);
        CHECK(run(st, acked, n) == PHN_QUARANTINE && n.local == 3);
        CHECK(n.pi == 0);
      }
    }
    CHECK(ML_PHOTO_TRIES == 3);
    CHECK(ML_PHOTO_PI_TRIES == 10);
    // A transient failure between local ones does not reset or spend the count.
    PhotoTries n;
    run(ML_EARG, false, n);
    run(-1, false, n);
    CHECK(n.local == 1 && n.pi == 0);
    // A stored local count already at or past the limit quarantines at once, before any POST.
    n = PhotoTries(); n.local = 255;
    CHECK(run(ML_EARG, false, n) == PHN_QUARANTINE && n.local == 255);
    n = PhotoTries(); n.local = 7;
    CHECK(run(201, true, n) == PHN_QUARANTINE && n.local == 7);
    n = PhotoTries(); n.local = ML_PHOTO_TRIES;
    CHECK(run(201, true, n) == PHN_QUARANTINE && n.local == ML_PHOTO_TRIES);
    n = PhotoTries(); n.pi = 255;
    CHECK(run(500, true, n) == PHN_QUARANTINE && n.pi == 255);
    n = PhotoTries(); n.pi = 30;                           // stored past the limit, nothing new counted
    CHECK(run(500, false, n) == PHN_KEEP && n.pi == 30);
  }

  // A minimal /photo queue run as photoService does, one head photo per upload cycle: charge a
  // local try (persisted) before the POST, settle it after. crash(): the box dies during the POST.
  struct PhotoSim {
    struct P { int id; PhotoTries n; };
    P q[8];
    int len = 0, sent[8], nSent = 0, bad[8], nBad = 0, posts = 0;
    void add(int id) { q[len].id = id; q[len].n = PhotoTries(); len++; }
    void pop(PhotoNext nx) {
      if (nx == PHN_DELETE) sent[nSent++] = q[0].id;
      else bad[nBad++] = q[0].id;
      for (int i = 1; i < len; i++) q[i - 1] = q[i];
      len--;
    }
    bool charge() {   // false: set aside before the POST
      if (!len) return false;
      if (mlPhotoCharge(q[0].n) == PHN_QUARANTINE) { pop(PHN_QUARANTINE); return false; }
      posts++;
      return true;
    }
    void crash() { charge(); }
    void cycle(int st, bool readingsAcked) {
      if (!charge()) return;
      PhotoTry t;
      t.status = st;
      t.readingsAcked = readingsAcked;
      PhotoNext nx = mlPhotoSettle(t, q[0].n);
      if (nx != PHN_KEEP) pop(nx);
    }
  };

  beginCase("photo_pi_rejects_one_body_queue_moves_on");
  {
    // Photo 1's body always gets a 500, while the readings POST of the same cycle is acked: after
    // ML_PHOTO_PI_TRIES counted failures it is set aside and the photos behind it go.
    PhotoSim s;
    for (int id = 1; id <= 6; id++) s.add(id);
    int cycles = 0;
    while (s.len && cycles < 100) {
      s.cycle(s.q[0].id == 1 ? 500 : 201, true);
      cycles++;
      if (cycles < (int)ML_PHOTO_PI_TRIES) CHECK(s.len == 6 && s.q[0].n.pi == cycles);
    }
    CHECK(s.nBad == 1 && s.bad[0] == 1);
    CHECK(s.nSent == 5 && s.sent[0] == 2 && s.sent[4] == 6);
    CHECK(cycles == (int)ML_PHOTO_PI_TRIES + 5);
    // A transport or modem-side failure on the photo is never counted, even right after an acked
    // readings POST: the Pi never answered, so nothing says the photo is at fault.
    PhotoSim t;
    t.add(7); t.add(8);
    t.cycle(500, true);
    CHECK(t.q[0].n.pi == 1 && t.q[0].n.local == 0);
    for (int st : {-5, -1, 0, 600, 714}) {
      t.cycle(st, true);
      CHECK(t.len == 2 && t.q[0].n.pi == 1 && t.q[0].n.local == 0);
    }
    for (int i = 0; i < 200; i++) t.cycle(i % 2 ? -5 : 714, true);
    CHECK(t.len == 2 && t.nBad == 0 && t.q[0].n.pi == 1 && t.q[0].n.local == 0);
    t.cycle(200, true);
    t.cycle(200, true);
    CHECK(t.len == 0 && t.nSent == 2 && t.sent[0] == 7 && t.sent[1] == 8);
    // Counted failures only on cycles with acked readings: interleaved outages do not count.
    PhotoSim u;
    u.add(9);
    for (int i = 0; i < 40; i++) u.cycle(500, i % 4 == 0);   // 10 acked cycles out of 40
    CHECK(u.nBad == 1 && u.len == 0);
  }

  beginCase("photo_pi_outage_quarantines_nothing");
  {
    // The whole Pi answers 500 for 48 simulated hours (uploads every 15 min, plus the 2 min
    // backoff cadence): no readings POST is acked, so no photo is ever counted or set aside.
    PhotoSim s;
    for (int id = 1; id <= 6; id++) s.add(id);
    const int cycles = 48 * 60 / 2;                        // the fastest cadence, 1440 cycles
    for (int i = 0; i < cycles; i++) s.cycle(i % 3 ? 500 : (i % 2 ? 503 : -1), false);
    CHECK(s.len == 6 && s.nBad == 0 && s.nSent == 0);
    for (int i = 0; i < s.len; i++) CHECK(s.q[i].n.pi == 0 && s.q[i].n.local == 0);
    // The Pi comes back: everything goes, in order.
    for (int i = 0; i < 6; i++) s.cycle(201, true);
    CHECK(s.len == 0 && s.nSent == 6 && s.nBad == 0 && s.sent[0] == 1 && s.sent[5] == 6);
  }

  beginCase("photo_crash_during_post_set_aside_after_3");
  {
    // The charge is taken (and persisted) before the POST, so a body that takes the box down
    // during the POST each time (crash, brownout) uses up its local tries: after ML_PHOTO_TRIES
    // such POSTs it is set aside before a fourth, and the queue moves on.
    PhotoSim s;
    s.add(1); s.add(2);
    s.crash();
    CHECK(s.len == 2 && s.q[0].n.local == 1);
    s.crash();
    CHECK(s.len == 2 && s.q[0].n.local == 2);
    s.crash();
    CHECK(s.len == 2 && s.q[0].n.local == 3 && s.posts == 3);
    s.cycle(201, true);                                    // never POSTed a fourth time
    CHECK(s.posts == 3 && s.nBad == 1 && s.bad[0] == 1 && s.len == 1 && s.q[0].id == 2);
    s.cycle(201, true);
    CHECK(s.len == 0 && s.nSent == 1 && s.sent[0] == 2);
    // Results that must not count give the charge back: the next crash still has its tries.
    for (int st : {401, 404, 302, -1, -5, 0, 600, 714, 500}) {
      PhotoSim u;
      u.add(3);
      u.crash();
      CHECK(u.q[0].n.local == 1);
      for (int i = 0; i < 20; i++) u.cycle(st, false);
      CHECK(u.len == 1 && u.q[0].n.local == 1 && u.q[0].n.pi == 0);
      u.crash();
      u.crash();
      CHECK(u.len == 1 && u.q[0].n.local == 3);
      u.cycle(st, false);
      CHECK(u.len == 0 && u.nBad == 1);
    }
    // A counted Pi 5xx gives the local charge back and counts a Pi failure instead.
    PhotoTries n;
    CHECK(mlPhotoCharge(n) == PHN_KEEP && n.local == 1 && n.pi == 0);
    PhotoTry t;
    t.status = 503;
    t.readingsAcked = true;
    CHECK(mlPhotoSettle(t, n) == PHN_KEEP && n.local == 0 && n.pi == 1);
    // A local failure keeps its charge: that is the try.
    t.status = ML_EARG;
    CHECK(mlPhotoCharge(n) == PHN_KEEP && mlPhotoSettle(t, n) == PHN_KEEP && n.local == 1);
    // Sent: deleted, the counts no longer matter.
    t.status = 201;
    CHECK(mlPhotoCharge(n) == PHN_KEEP && mlPhotoSettle(t, n) == PHN_DELETE);
    // Settling an uncharged count never underflows.
    n = PhotoTries();
    t.status = 401;
    CHECK(mlPhotoSettle(t, n) == PHN_KEEP && n.local == 0);
  }

  beginCase("photo_attempt_glue");
  {
    // M11: the charge is persisted before the POST, so three POSTs that each take the box down
    // set the photo aside before a fourth.
    PhotoDisk d;
    for (int i = 1; i <= 3; i++) { CHECK(attempt(d, 201, true, true) == -100 && d.file.local == i && d.posts == i); }
    CHECK(attempt(d, 201) == PHN_QUARANTINE && d.posts == 3 && d.finished == PHN_QUARANTINE && !d.present);
    // Fix 5: the charge (.n) write fails: no POST, the photo is set aside.
    PhotoDisk w; w.failPut = true;
    CHECK(attempt(w, 201) == PHN_QUARANTINE && w.posts == 0 && w.finished == PHN_QUARANTINE && w.puts == 1);
    // A failed refund is ignored: kept, the charge stands on disk, the RAM copy has the refund.
    PhotoDisk r; r.failPutAfter = 1; AttemptSim h(r);
    CHECK(attempt(r, 401, true, false, &h) == PHN_KEEP && r.posts == 1 && r.puts == 2 && r.finished == -1);
    CHECK(r.file.local == 1 && h.ram.local == 0 && r.present);
    // Sent: DELETE through finish, after the POST, the counts not rewritten.
    PhotoDisk ok;
    CHECK(attempt(ok, 201, true, false, &h) == PHN_DELETE && ok.posts == 1 && ok.puts == 1 && ok.finished == PHN_DELETE);
    CHECK(h.settledSt == 201 && h.settledNx == PHN_DELETE);
    // readingsAcked reaches mlPhotoSettle: a Pi 5xx counts only with the readings acked (M12's input).
    PhotoDisk p5;
    CHECK(attempt(p5, 503, false) == PHN_KEEP && p5.file.pi == 0 && p5.file.local == 0 && p5.puts == 2);
    CHECK(attempt(p5, 503, true) == PHN_KEEP && p5.file.pi == 1 && p5.file.local == 0);
    // A local failure (load: malloc, read, query) never POSTs and keeps its charge.
    PhotoDisk lf;
    for (int i = 1; i <= 3; i++) {
      AttemptSim a(lf); a.loadOk = false;
      CHECK(mlPhotoAttempt(a, true) == (i < 3 ? PHN_KEEP : PHN_QUARANTINE) && !a.locked && !a.lockBad);
      CHECK(a.settledSt == ML_EARG);
    }
    CHECK(lf.posts == 0 && lf.finished == PHN_QUARANTINE);
    // No refund write when nothing changed (a local failure keeps the same count).
    PhotoDisk nc; { AttemptSim a(nc); a.loadOk = false; mlPhotoAttempt(a, true); }
    CHECK(nc.puts == 1 && nc.file.local == 1);
  }

  beginCase("photo_tries_file_bytes");
  {
    // /photo/<name>.n: [local, pi]. A 1.7.0-era one-byte file reads as local only.
    uint8_t b[2];
    PhotoTries n; n.local = 2; n.pi = 7;
    CHECK(mlPhotoTriesPack(n, b) == 2 && b[0] == 2 && b[1] == 7);
    PhotoTries r = mlPhotoTriesUnpack(b, 2);
    CHECK(r.local == 2 && r.pi == 7);
    r = mlPhotoTriesUnpack(b, 1);
    CHECK(r.local == 2 && r.pi == 0);
    r = mlPhotoTriesUnpack(b, 0);
    CHECK(r.local == 0 && r.pi == 0);
    r = mlPhotoTriesUnpack(nullptr, 2);
    CHECK(r.local == 0 && r.pi == 0);
  }

  beginCase("camera_gpio_needs_loads_cam");
  {
    // PIN_CAM_EN may go on only while Loads.cam is published (camPower's loadsCamOn succeeded).
    Loads l;
    CHECK(!mlCamGpioAllowed(16, true, 16, l));
    CHECK(mlCamGpioAllowed(16, false, 16, l));             // off is always allowed
    CHECK(mlCamGpioAllowed(17, true, 16, l));              // IO0 is not the supply
    l.modem = true;
    CHECK(!loadsCamOn(l) && !mlCamGpioAllowed(16, true, 16, l));
    l.modem = false;
    CHECK(loadsCamOn(l) && mlCamGpioAllowed(16, true, 16, l));
  }

  beginCase("camera_due_args_by_name");
  {
    // mlCamDue hands camDue each named field in its own place.
    struct Probe { static bool due(const int &s, int localMinutes, uint8_t powerState, uint32_t lastShotMin,
                                   bool timeKnown, int16_t panelMv) {
      return s == 77 && localMinutes == 123456 && powerState == 2 && lastShotMin == 98765u && timeKnown &&
             panelMv == 6543;
    } };
    CamDueIn in;
    in.localMin = 123456; in.powerState = 2; in.lastShotMin = 98765u; in.timeKnown = true; in.panelMv = 6543;
    int s = 77;
    CHECK(mlCamDue(Probe::due, s, in));
    in.timeKnown = false;
    CHECK(!mlCamDue(Probe::due, s, in));
    CamDueIn d;
    CHECK(d.localMin == -1 && d.powerState == 0 && d.lastShotMin == ML_CAM_NEVER && !d.timeKnown && d.panelMv == -1);
  }

  beginCase("camera_slot_local_minutes");
  {
    // Absolute IST minutes (days * 1440 + minute of day); -1 while the clock is unknown.
    CHECK(mlLocalMinutes(1795584060, false) == -1);
    CHECK(mlLocalMinutes(0, true) == -1);
    CHECK(mlLocalMinutes(-5, true) == -1);
    int m = mlLocalMinutes(1795584060, true);           // 2026-11-25 05:21:00 UTC = 10:51 IST
    CHECK(m == (int)((1795584060LL + 19800) / 60));
    CHECK(m % 1440 == 10 * 60 + 51);
    CHECK(mlLocalMinutes(1795584060 + 59, true) == m);  // whole minutes
    CHECK(mlLocalMinutes(1795584060 + 60, true) == m + 1);
    // 18:30 UTC is local midnight: the day rolls over there, not at UTC midnight.
    int mid = mlLocalMinutes(1795631400, true);         // 2026-11-25 18:30:00 UTC
    CHECK(mid % 1440 == 0);
    CHECK(mlLocalMinutes(1795631400 - 60, true) % 1440 == 1439);
    CHECK(ML_CAM_POLL_MS <= 60000);                     // camDue's window is +-5 min; interval_s reaches 1800 s
  }

  beginCase("camera_slot_last_shot_moves_on_every_result_but_guarded");
  {
    CHECK(mlCamLastShot(false, ML_CAM_NEVER, 1000) == 1000);   // OK, NO_REPLY, BAD_FRAME
    CHECK(mlCamLastShot(false, 990, 1000) == 1000);
    CHECK(mlCamLastShot(true, ML_CAM_NEVER, 1000) == ML_CAM_NEVER);   // GUARDED: the slot stays open
    CHECK(mlCamLastShot(true, 990, 1000) == 990);
    CHECK(mlCamLastShot(false, 990, -1) == 990);                // never with an unknown clock
  }

  beginCase("camera_store_file_name");
  {
    char n[48];
    CHECK(mlCamFileName(2992640, "20261125_1051.jpg", n, sizeof n) == (int)strlen(n));
    CHECK(!strcmp(n, "2992640-20261125_1051.jpg"));
    // Board B's longest legal name (47) still gives at most 47 chars: photoService's name[48].
    char b47[48];
    memset(b47, 'a', 47); b47[47] = 0;
    CHECK(mlCamFileName(2992640, b47, n, sizeof n) == 47 && strlen(n) == 47);
    CHECK(!strncmp(n, "2992640-aaa", 11));
    CHECK(mlQuerySafe(n, false));
    // Never trusts B's name: unsafe, empty, dot-first and null become "cam".
    CHECK(mlCamFileName(5, "a b", n, sizeof n) > 0 && !strcmp(n, "5-cam"));
    CHECK(mlCamFileName(5, "x&y=1", n, sizeof n) > 0 && !strcmp(n, "5-cam"));
    CHECK(mlCamFileName(5, "", n, sizeof n) > 0 && !strcmp(n, "5-cam"));
    CHECK(mlCamFileName(5, ".hidden", n, sizeof n) > 0 && !strcmp(n, "5-cam"));
    CHECK(mlCamFileName(5, nullptr, n, sizeof n) > 0 && !strcmp(n, "5-cam"));
    CHECK(mlCamFileName(-1, "p.jpg", n, sizeof n) > 0 && !strcmp(n, "0-p.jpg"));
    // A buffer under 48 is refused, never cut short silently.
    char small[20] = "x";
    CHECK(mlCamFileName(5, "p.jpg", small, sizeof small) == ML_EARG && small[0] == 0);
    // Two slots never share a name (the minute differs), even when B repeats its fallback name.
    char a[48], b[48];
    mlCamFileName(2992630, "unnamed.jpg", a, sizeof a);
    mlCamFileName(2992735, "unnamed.jpg", b, sizeof b);
    CHECK(strcmp(a, b) != 0);
  }

  beginCase("camera_store_meta_feeds_the_photo_query");
  {
    char m[96], q[256];
    CHECK(mlCamMeta(true, 300, 4, 112, 1, true, m, sizeof m) > 0);
    CHECK(!strcmp(m, "aec=300&agc=4&mean=112&tries=1&psram=1"));
    CHECK(mlPhotoQuery("TEST-BOX-1", "5-p.jpg", m, q, sizeof q) > 0);
    CHECK(!strcmp(q, "device=TEST-BOX-1&name=5-p.jpg&enc=b64&aec=300&agc=4&mean=112&tries=1&psram=1"));
    CHECK(mlCamMeta(false, 300, 4, 112, 1, true, m, sizeof m) == 0 && m[0] == 0);   // no meta: no fields
    CHECK(mlPhotoQuery("TEST-BOX-1", "5-p.jpg", m, q, sizeof q) > 0 && !strcmp(q, "device=TEST-BOX-1&name=5-p.jpg&enc=b64"));
    CHECK(mlCamMeta(true, 65535, 255, 255, 3, false, m, 10) == ML_ELONG && m[0] == 0);
    // The longest meta plus a 47-char name fits photoService's query buffer (256).
    char n47[48];
    memset(n47, 'n', 47); n47[47] = 0;
    CHECK(mlCamMeta(true, 65535, 255, 255, 3, true, m, sizeof m) > 0);
    char id64[65];
    memset(id64, 'D', 64); id64[64] = 0;
    CHECK(mlPhotoQuery(id64, n47, m, q, sizeof q) > 0);
  }

  beginCase("camera_store_is_capped");
  {
    CHECK(mlB64Len(0) == 0 && mlB64Len(1) == 4 && mlB64Len(3) == 4 && mlB64Len(4) == 8);
    CHECK(mlB64Len(45000) == 60000);                    // CAM_JPEG_MAX: exactly the link's body cap
    const size_t plenty = 1024 * 1024;
    CHECK(mlCamStoreOk(45000, plenty, 0));
    CHECK(!mlCamStoreOk(45001, plenty, 0));             // over 60000 base64 chars
    CHECK(!mlCamStoreOk(0, plenty, 0));
    // The queue's free space is never spent on photos.
    CHECK(mlCamStoreOk(3000, 4000 + ML_CAM_FS_RESERVE, 0));
    CHECK(!mlCamStoreOk(3000, 4000 + ML_CAM_FS_RESERVE - 1, 0));
    CHECK(ML_CAM_FS_RESERVE >= 96u * 1024);             // queue.h Q_MIN_FREE
    // At most ML_CAM_MAX_PENDING photos wait for the modem; B keeps the rest (NAK).
    CHECK(mlCamStoreOk(3000, plenty, ML_CAM_MAX_PENDING - 1));
    CHECK(!mlCamStoreOk(3000, plenty, ML_CAM_MAX_PENDING));
  }

  printf("\nmainlogic: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
