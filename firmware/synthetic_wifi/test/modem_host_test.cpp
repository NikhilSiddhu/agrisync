/*
 * Host tests for the modem recovery ladder (src/modemctl.h) and the A7670C driver (src/modem.h),
 * against a scripted fake modem (test/modem_shim.h). Fake time: nothing here really waits.
 *
 *   ladder_order_and_counters, ladder_one_step_per_15min, ladder_resets_after_success,
 *   pwrkey_skipped_when_unwired, ladder_across_millis_wrap, backoff_doubles_after_full_ladder_caps_60,
 *   cpof_before_powercut, denied_skips_resets_hourly, nopdp_counted_and_ladder_walks,
 *   dns_fallback_after_two_713, dns_fallback_error_ignored, ctl_resume_keeps_backoff,
 *   modem_steps_json_format, error_reply_returns_fast, settle_bounded_under_babble,
 *   configure_link_sni_utc, sleep_allowed_dtr, post_signs_send_time,
 *   cf_access_headers_only_with_cfid, denied_cut_once_per_episode, link_up_transport_failures_feed_ladder,
 *   watchdog_fed_during_long_waits
 *
 * Run: firmware/synthetic_wifi/test/run_all.sh modem
 * post_signs_send_time reads $PROTOCOL_DIR (vectors + TEST-ONLY device key) and FAILS without it.
 */
#include "modem_shim.h"
#include "modem.h"
#include "modemctl.h"
#include "vectors.h"

#include <cstdio>
#include <string>
#include <vector>

static int g_pass = 0, g_fail = 0;
static const char *g_case = "";
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #c); } } while (0)
static void beginCase(const char *n) { g_case = n; printf("== %s\n", n); }

static const uint32_t MIN = 60000u;
static const uint32_t STEP = 15u * MIN;

// ---------------------------------------------------------------------------------------------
// A fake link for the pure ladder: it reports a state and logs every action.
// ---------------------------------------------------------------------------------------------
struct FakeOps : ModemOps {
  LinkState st = LINK_SEARCHING;
  bool atAnswers = true;
  std::vector<std::string> log;
  LinkState check() override { return st; }
  void resync() override { log.push_back("resync"); }
  void cfunCycle() override { log.push_back("cfun"); }
  void pwrkey() override { log.push_back("pwrkey"); }
  bool answersAt() override { log.push_back("at"); return atAnswers; }
  void cpof() override { log.push_back("cpof"); }
  void powerCut(uint32_t offMs) override { log.push_back("cut:" + std::to_string(offMs)); }
  void restart() override { log.push_back("restart"); }
  void dnsFallback() override { log.push_back("dnsfb"); }
  std::string joined() const { std::string s; for (auto &x : log) { if (!s.empty()) s += ","; s += x; } return s; }
};

static int total(const ModemCtl &c) { int n = 0; for (int i = 0; i < MS_COUNT; i++) n += c.steps[i]; return n; }

static void ladder_order_and_counters() {
  beginCase("ladder_order_and_counters");
  FakeOps ops; ModemCtl c; modemCtlInit(c, &ops, 4);
  uint32_t t = 1000;
  CHECK(!modemEnsureUp(c, t));                       // first failure steps at once
  for (int i = 0; i < 4; i++) { t += STEP; CHECK(!modemEnsureUp(c, t)); }
  CHECK(ops.joined() == "resync,cfun,pwrkey,at,cpof,cut:5000,restart");
  for (int i = 0; i < MS_COUNT; i++) CHECK(c.steps[i] == 1);
  CHECK(c.next == MS_RESYNC);                         // the ladder starts over after the restart
}

static void ladder_one_step_per_15min() {
  beginCase("ladder_one_step_per_15min");
  FakeOps ops; ModemCtl c; modemCtlInit(c, &ops, 4);
  uint32_t t0 = 5000;
  modemEnsureUp(c, t0);
  CHECK(total(c) == 1);
  modemEnsureUp(c, t0 + STEP - 1);
  CHECK(total(c) == 1);
  modemEnsureUp(c, t0 + STEP);
  CHECK(total(c) == 2);
  for (uint32_t m = 1; m <= 44; m++) modemEnsureUp(c, t0 + STEP + m * MIN);   // every minute to +59 min
  CHECK(total(c) == 4);                               // steps at +15, +30, +45 only
}

static void ladder_resets_after_success() {
  beginCase("ladder_resets_after_success");
  FakeOps ops; ModemCtl c; modemCtlInit(c, &ops, 4);
  uint32_t t = 0;
  modemEnsureUp(c, t); t += STEP; modemEnsureUp(c, t);
  CHECK(c.next == MS_PWRKEY);
  ops.st = LINK_UP;
  t += MIN;
  CHECK(modemEnsureUp(c, t));
  CHECK(c.next == MS_PWRKEY);                         // registration alone is not success
  modemNoteHttp(c, 200);                              // an HTTP answer is
  CHECK(c.next == MS_RESYNC);
  ops.st = LINK_SEARCHING; ops.log.clear();
  t += MIN;                                           // only 2 min after the last step
  modemEnsureUp(c, t);
  CHECK(ops.joined() == "resync");                    // a fresh failure starts at the bottom, at once
  modemEnsureUp(c, t + STEP - 1);
  CHECK(ops.joined() == "resync");
  modemEnsureUp(c, t + STEP);
  CHECK(ops.joined() == "resync,cfun");
}

static void pwrkey_skipped_when_unwired() {
  beginCase("pwrkey_skipped_when_unwired");
  FakeOps ops; ModemCtl c; modemCtlInit(c, &ops, -1);
  uint32_t t = 0;
  for (int i = 0; i < 4; i++) { modemEnsureUp(c, t); t += STEP; }
  CHECK(ops.joined() == "resync,cfun,at,cpof,cut:5000,restart");
  CHECK(c.steps[MS_PWRKEY] == 0);
  CHECK(c.steps[MS_POWERCUT] == 1 && c.steps[MS_RESTART] == 1);
}

static void ladder_across_millis_wrap() {
  beginCase("ladder_across_millis_wrap");
  FakeOps ops; ModemCtl c; modemCtlInit(c, &ops, 4);
  uint32_t t0 = 0xFFFFFFFFu - 5u * MIN;               // 5 min before millis() wraps
  modemEnsureUp(c, t0);
  CHECK(total(c) == 1);
  modemEnsureUp(c, t0 + 10u * MIN);                   // wrapped, only 10 min later
  CHECK(total(c) == 1);
  modemEnsureUp(c, t0 + STEP - 1);
  CHECK(total(c) == 1);
  modemEnsureUp(c, t0 + STEP);
  CHECK(total(c) == 2);
  CHECK(ops.joined() == "resync,cfun");
  // last + spacing lands exactly on 2^32: before the wrap, at the last tick, and on the wrap itself.
  FakeOps o2; ModemCtl d; modemCtlInit(d, &o2, 4);
  uint32_t last = 0u - STEP;
  modemEnsureUp(d, last);
  CHECK(total(d) == 1);
  modemEnsureUp(d, last + MIN);                        // not wrapped yet, 1 min later
  CHECK(total(d) == 1);
  modemEnsureUp(d, 0xFFFFFFFFu);                      // 1 ms short
  CHECK(total(d) == 1);
  modemEnsureUp(d, 0u);                               // exactly one spacing later
  CHECK(total(d) == 2);
}

static void backoff_doubles_after_full_ladder_caps_60() {
  beginCase("backoff_doubles_after_full_ladder_caps_60");
  FakeOps ops; ModemCtl c; modemCtlInit(c, &ops, 4);
  uint32_t t = 0;
  modemEnsureUp(c, t);
  for (int i = 0; i < 4; i++) { t += STEP; modemEnsureUp(c, t); }
  CHECK(c.steps[MS_RESTART] == 1);
  uint32_t expect[] = {30 * MIN, 60 * MIN, 60 * MIN};
  for (int lap = 0; lap < 3; lap++) {
    uint32_t sp = expect[lap];
    int before = total(c);
    modemEnsureUp(c, t + sp - 1);
    CHECK(total(c) == before);                        // not yet
    for (int i = 0; i < 5; i++) { t += sp; modemEnsureUp(c, t); }   // a whole lap at this spacing
    CHECK(total(c) == before + 5);
    CHECK(c.steps[MS_RESTART] == lap + 2);
  }
  CHECK(c.spacingMs == 60 * MIN);
  ops.st = LINK_UP;
  CHECK(modemEnsureUp(c, t + MIN));
  CHECK(c.spacingMs == 60 * MIN);                     // attached, but nothing proven yet
  modemNoteHttp(c, 201);
  CHECK(c.spacingMs == STEP && c.next == MS_RESYNC);
  ops.st = LINK_SEARCHING;
  int before = total(c);
  modemEnsureUp(c, t + 2 * MIN);
  modemEnsureUp(c, t + 2 * MIN + STEP);
  CHECK(total(c) == before + 2);                      // back to 15 min spacing
}

static void cpof_before_powercut() {
  beginCase("cpof_before_powercut");
  {
    FakeOps ops; ModemCtl c; modemCtlInit(c, &ops, 4);
    c.next = MS_POWERCUT;
    modemEnsureUp(c, 0);
    CHECK(ops.joined() == "at,cpof,cut:5000");
  }
  {
    FakeOps ops; ModemCtl c; modemCtlInit(c, &ops, 4);
    ops.atAnswers = false;                            // a modem that does not answer AT gets no CPOF
    c.next = MS_POWERCUT;
    modemEnsureUp(c, 0);
    CHECK(ops.joined() == "at,cut:5000");
    CHECK(c.steps[MS_POWERCUT] == 1);
  }
  {
    FakeOps ops;                                       // the supervisor's 6 h cut uses the same path
    modemCleanCut(ops, 7000);
    CHECK(ops.joined() == "at,cpof,cut:7000");
  }
  {
    // The real driver: CPOF is bounded to 2 s even when the modem never answers it.
    HardwareSerial port; Modem m(port, PIN_MODEM_RX, PIN_MODEM_TX, "apn");
    g_ms = 1000; g_tick = nullptr;
    port.onLine = [&](const std::string &l) { if (l == "AT") port.reply("\r\nOK\r\n"); };
    CHECK(m.answersAt());
    unsigned long t0 = g_ms;
    m.cpof();
    CHECK(g_ms - t0 <= 2000);
    CHECK(!port.sent.empty() && port.sent.back() == "AT+CPOF");
    // A silent modem: the AT probe is short.
    port.onLine = nullptr;
    t0 = g_ms;
    CHECK(!m.answersAt());
    CHECK(g_ms - t0 <= 1500);
    // The cut drives EN off, waits, and drives it on again.
    g_pins.clear();
    t0 = g_ms;
    modemPowerCut(5000);
    CHECK(g_pins.size() == 2);
    if (g_pins.size() == 2) {
      CHECK(g_pins[0].pin == PIN_MODEM_EN && g_pins[0].level == !MODEM_EN_ON);
      CHECK(g_pins[1].pin == PIN_MODEM_EN && g_pins[1].level == MODEM_EN_ON);
      CHECK(g_pins[1].t - g_pins[0].t >= 5000);
    }
  }
}

static void denied_skips_resets_hourly() {
  beginCase("denied_skips_resets_hourly");
  FakeOps ops; ModemCtl c; modemCtlInit(c, &ops, 4);
  ops.st = LINK_DENIED;
  uint32_t t = 0;
  modemEnsureUp(c, t);                                // one denied check is not yet an episode
  CHECK(c.denied == 0);
  CHECK(ops.joined() == "resync");
  for (int q = 1; q <= 12; q++) { t += STEP; modemEnsureUp(c, t); }   // 3 h of checks, every 15 min
  CHECK(c.denied == 1);                               // once per episode, not per check
  CHECK(c.steps[MS_CFUN] == 0 && c.steps[MS_PWRKEY] == 0 && c.steps[MS_RESTART] == 0);
  CHECK(c.steps[MS_POWERCUT] == 1);                   // one clean cut, after the first retry fails
  CHECK(c.steps[MS_RESYNC] == 4);                     // at 0, 60, 120, 180 min
  CHECK(ops.joined() == "resync,resync,at,cpof,cut:5000,resync,resync");
  // Searching, or a dead modem, inside the episode does not end it: still no other rung.
  ops.st = LINK_SEARCHING; t += STEP; modemEnsureUp(c, t);
  ops.st = LINK_DEAD; t += STEP; modemEnsureUp(c, t);
  CHECK(c.steps[MS_CFUN] == 0 && c.steps[MS_POWERCUT] == 1 && c.denied == 1);
  // Registration ends it.
  ops.st = LINK_UP; t += MIN; CHECK(modemEnsureUp(c, t));
  // Two denied checks in a row start a new episode; one between searches does not.
  ops.st = LINK_DENIED; t += MIN; modemEnsureUp(c, t);
  ops.st = LINK_SEARCHING; t += MIN; modemEnsureUp(c, t);
  ops.st = LINK_DENIED; t += MIN; modemEnsureUp(c, t);
  CHECK(c.denied == 1);
  t += MIN; modemEnsureUp(c, t);
  CHECK(c.denied == 2);
  // Success ends an episode too.
  ops.st = LINK_UP; t += MIN; CHECK(modemEnsureUp(c, t));
  ops.st = LINK_DENIED; t += MIN; modemEnsureUp(c, t); t += MIN; modemEnsureUp(c, t);
  CHECK(c.denied == 3);
  // The driver reads the stat out of +CEREG.
  HardwareSerial port; Modem m(port, PIN_MODEM_RX, PIN_MODEM_TX, "apn");
  g_tick = nullptr;
  const char *ans = "+CEREG: 0,3";
  port.onLine = [&](const std::string &l) { if (l == "AT+CEREG?") port.reply(std::string("\r\n") + ans + "\r\n\r\nOK\r\n"); };
  CHECK(m.regStat() == 3);
  ans = "+CEREG: 2,5,\"1A2B\",\"01C3D4E5\",7";
  CHECK(m.regStat() == 5);
  port.onLine = nullptr;
  CHECK(m.regStat() == -1);
}

static void nopdp_counted_and_ladder_walks() {
  beginCase("nopdp_counted_and_ladder_walks");
  FakeOps ops; ModemCtl c; modemCtlInit(c, &ops, 4);
  ops.st = LINK_NOPDP;
  uint32_t t = 0;
  modemEnsureUp(c, t);
  for (int i = 0; i < 3; i++) { t += STEP; modemEnsureUp(c, t); }
  CHECK(ops.joined() == "resync,cfun,pwrkey,at,cpof,cut:5000");
  CHECK(c.nopdp == 1);                                // one lapsed-pack episode
  ops.st = LINK_UP; t += MIN; CHECK(modemEnsureUp(c, t));
  ops.st = LINK_NOPDP; t += MIN; modemEnsureUp(c, t);
  CHECK(c.nopdp == 2);
  CHECK(c.denied == 0);
  // The driver: registered (CEREG 0,1) but the PDP context will not come up.
  HardwareSerial port; Modem m(port, PIN_MODEM_RX, PIN_MODEM_TX, "apn");
  ModemLinkOps hw(m);
  g_tick = nullptr;
  port.onLine = [&](const std::string &l) {
    if (l == "AT") port.reply("\r\nOK\r\n");
    else if (l == "AT+CEREG?") port.reply("\r\n+CEREG: 0,1\r\n\r\nOK\r\n");
    else if (l == "AT+CGACT?") port.reply("\r\n+CGACT: 1,0\r\n\r\nOK\r\n");
    else port.reply("\r\n+CME ERROR: unknown error\r\n");
  };
  unsigned long t0 = g_ms;
  CHECK(hw.check() == LINK_NOPDP);
  CHECK(g_ms - t0 < 2000);                            // every ERROR ends its wait at once
  port.onLine = [&](const std::string &l) {
    if (l == "AT+CGACT?") port.reply("\r\n+CGACT: 1,1\r\n\r\nOK\r\n");
    else if (l == "AT+CEREG?") port.reply("\r\n+CEREG: 0,5\r\n\r\nOK\r\n");
    else port.reply("\r\nOK\r\n");
  };
  CHECK(hw.check() == LINK_UP);
  port.onLine = [&](const std::string &l) {
    if (l == "AT+CEREG?") port.reply("\r\n+CEREG: 0,3\r\n\r\nOK\r\n");
    else port.reply("\r\nOK\r\n");
  };
  CHECK(hw.check() == LINK_DENIED);
  port.onLine = nullptr;
  CHECK(hw.check() == LINK_DEAD);
}

static void dns_fallback_after_two_713() {
  beginCase("dns_fallback_after_two_713");
  FakeOps ops; ModemCtl c; modemCtlInit(c, &ops, 4);
  ops.st = LINK_UP;
  CHECK(modemEnsureUp(c, 0));
  modemNoteHttp(c, 713);
  modemNoteHttp(c, 200);                              // not a DNS error, not counted
  CHECK(c.dnsfb == 0 && ops.joined() == "");
  modemNoteHttp(c, 714);
  CHECK(c.dnsfb == 1 && ops.joined() == "dnsfb");
  modemNoteHttp(c, 713); modemNoteHttp(c, MODEM_EDNS);
  CHECK(c.dnsfb == 1);                                // once per attach
  CHECK(modemEnsureUp(c, MIN));                       // still the same attach
  modemNoteHttp(c, 713); modemNoteHttp(c, 713);
  CHECK(c.dnsfb == 1);
  ops.st = LINK_SEARCHING; modemEnsureUp(c, 2 * MIN);
  ops.st = LINK_UP; CHECK(modemEnsureUp(c, 3 * MIN));  // a new attach
  modemNoteHttp(c, MODEM_EDNS);
  CHECK(c.dnsfb == 1);
  modemNoteHttp(c, 713);
  CHECK(c.dnsfb == 2 && ops.joined() == "dnsfb,resync,dnsfb");
  CHECK(modemIsDnsError(713) && modemIsDnsError(714) && modemIsDnsError(MODEM_EDNS));
  CHECK(!modemIsDnsError(200) && !modemIsDnsError(715) && !modemIsDnsError(-1));
  // The driver maps +HTTPACTION: 1,713,0 to 713 and a DNS +CME ERROR to MODEM_EDNS.
  HardwareSerial port; Modem m(port, PIN_MODEM_RX, PIN_MODEM_TX, "apn");
  g_tick = nullptr;
  std::string action = "\r\nOK\r\n\r\n+HTTPACTION: 1,713,0\r\n";
  port.onLine = [&](const std::string &l) {
    if (l.rfind("AT+HTTPDATA=", 0) == 0) {
      port.reply("\r\nDOWNLOAD\r\n");
      port.dataLeft = (size_t)atoi(l.c_str() + 12);
      port.onDataDone = [&] { port.reply("\r\nOK\r\n"); };
    } else if (l == "AT+HTTPACTION=1") port.reply(action);
    else port.reply("\r\nOK\r\n");
  };
  char key[65]; memset(key, 'a', 64); key[64] = 0;
  char reply[64], date[48];
  CHECK(m.postBatch("h.example", "[]", 2, key, 0, reply, sizeof reply, date, sizeof date) == 713);
  action = "\r\n+CME ERROR: DNS parse failed\r\n";
  CHECK(m.postBatch("h.example", "[]", 2, key, 0, reply, sizeof reply, date, sizeof date) == MODEM_EDNS);
  port.sent.clear();
  port.onLine = [&](const std::string &) { port.reply("\r\nOK\r\n"); };
  ModemLinkOps hw(m);
  hw.dnsFallback();
  CHECK(port.sent.size() == 1 && port.sent[0] == "AT+CDNSCFG=\"1.1.1.1\",\"8.8.8.8\"");
}

static void dns_fallback_error_ignored() {
  beginCase("dns_fallback_error_ignored");
  HardwareSerial port; Modem m(port, PIN_MODEM_RX, PIN_MODEM_TX, "apn");
  ModemLinkOps hw(m);
  g_tick = nullptr;
  port.onLine = [&](const std::string &l) {
    if (l.rfind("AT+CDNSCFG", 0) == 0) port.reply("\r\nERROR\r\n");
    else port.reply("\r\nOK\r\n");
  };
  unsigned long t0 = g_ms;
  hw.dnsFallback();
  CHECK(g_ms - t0 < 50);                              // an ERROR costs nothing
  // In the ladder: the ERROR is not retried, does not end the attach, and takes no step.
  struct DnsOps : FakeOps { ModemLinkOps *hw; void dnsFallback() override { FakeOps::dnsFallback(); hw->dnsFallback(); } } ops;
  ops.hw = &hw; ops.st = LINK_UP;
  ModemCtl c; modemCtlInit(c, &ops, 4);
  CHECK(modemEnsureUp(c, 0));
  modemNoteHttp(c, 713); modemNoteHttp(c, 713);
  modemNoteHttp(c, 200);                              // (3 in a row with no HTTP status would be a NOPDP episode)
  modemNoteHttp(c, 713); modemNoteHttp(c, 713);
  CHECK(c.dnsfb == 1);
  CHECK(modemEnsureUp(c, MIN));
  CHECK(total(c) == 0);
  int sentCdns = 0;
  for (auto &l : port.sent) if (l.rfind("AT+CDNSCFG", 0) == 0) sentCdns++;
  CHECK(sentCdns == 2);                               // the direct call above, and the ladder's one
}

static void ctl_resume_keeps_backoff() {
  beginCase("ctl_resume_keeps_backoff");
  FakeOps ops; ModemCtl c; modemCtlInit(c, &ops, 4);
  uint32_t t = 0;
  modemEnsureUp(c, t);
  for (int i = 0; i < 4; i++) { t += STEP; modemEnsureUp(c, t); }   // ends in MS_RESTART
  CHECK(c.steps[MS_RESTART] == 1 && c.spacingMs == 30 * MIN);
  // The ESP restarts; RTC_NOINIT memory still holds the controller. millis() starts again at 0.
  FakeOps ops2;
  modemCtlResume(c, &ops2, 4);
  CHECK(c.steps[MS_RESTART] == 1 && c.steps[MS_RESYNC] == 1 && c.spacingMs == 30 * MIN);
  modemEnsureUp(c, 100);                              // first check of the new boot steps at once
  CHECK(ops2.joined() == "resync");
  modemEnsureUp(c, 100 + 30 * MIN - 1);
  CHECK(ops2.joined() == "resync");
  // Garbage (a cold power-up) is reset to a fresh controller.
  ModemCtl g; memset(&g, 0xA5, sizeof g);
  modemCtlResume(g, &ops2, -1);
  CHECK(total(g) == 0 && g.denied == 0 && g.next == MS_RESYNC && g.spacingMs == STEP && g.pwrkeyPin == -1);
}

static void modem_steps_json_format() {
  beginCase("modem_steps_json_format");
  FakeOps ops; ModemCtl c; modemCtlInit(c, &ops, 4);
  char buf[160];
  size_t n = modemStepsJson(c, buf, sizeof buf);
  const char *zero = "{\"resync\":0,\"cfun\":0,\"pwrkey\":0,\"powercut\":0,\"restart\":0,\"denied\":0,\"nopdp\":0,\"dnsfb\":0}";
  CHECK(std::string(buf) == zero && n == strlen(zero));
  c.steps[MS_RESYNC] = 1; c.steps[MS_CFUN] = 2; c.steps[MS_PWRKEY] = 3; c.steps[MS_POWERCUT] = 4;
  c.steps[MS_RESTART] = 5; c.denied = 6; c.nopdp = 7; c.dnsfb = 65535;
  n = modemStepsJson(c, buf, sizeof buf);
  CHECK(std::string(buf) == "{\"resync\":1,\"cfun\":2,\"pwrkey\":3,\"powercut\":4,\"restart\":5,\"denied\":6,\"nopdp\":7,\"dnsfb\":65535}");
  JsonDocument d;
  CHECK(!deserializeJson(d, buf) && d["dnsfb"].as<int>() == 65535 && d.size() == 8);
  // Worst case fits MODEM_STEPS_JSON_MAX.
  for (int i = 0; i < MS_COUNT; i++) c.steps[i] = 65535;
  c.denied = c.nopdp = 65535;
  n = modemStepsJson(c, buf, sizeof buf);
  CHECK(n > 0 && n + 1 <= MODEM_STEPS_JSON_MAX);
  // Too small: nothing half-written, an empty string, 0 back; never past the end (ASan watches).
  for (size_t cap = 1; cap <= n; cap++) {
    char *small = (char *)malloc(cap);
    memset(small, 'z', cap);
    CHECK(modemStepsJson(c, small, cap) == 0 && small[0] == 0);
    free(small);
  }
  CHECK(modemStepsJson(c, nullptr, 0) == 0);
  // Counters saturate instead of wrapping.
  c.steps[MS_RESYNC] = 65535; c.next = MS_RESYNC;
  modemEnsureUp(c, 0);
  CHECK(c.steps[MS_RESYNC] == 65535);
  ops.st = LINK_DENIED;
  ModemCtl e; modemCtlInit(e, &ops, 4); e.denied = 65535;
  modemEnsureUp(e, 0); modemEnsureUp(e, MIN);
  CHECK(e.denied == 65535);
}

static void error_reply_returns_fast() {
  beginCase("error_reply_returns_fast");
  HardwareSerial port; Modem m(port, PIN_MODEM_RX, PIN_MODEM_TX, "apn");
  g_tick = nullptr; g_ms = 50000;
  const char *ans = "\r\nERROR\r\n";
  port.onLine = [&](const std::string &) { port.reply(ans, 10); };
  unsigned long t0 = g_ms;
  CHECK(m.command("AT+FOO", 60000) == MODEM_AT_ERROR);
  CHECK(g_ms - t0 < 50);
  ans = "\r\n+CME ERROR: operation not allowed\r\n";
  t0 = g_ms;
  CHECK(m.command("AT+FOO", 60000) == MODEM_AT_ERROR);
  CHECK(g_ms - t0 < 50);
  ans = "\r\n+CMS ERROR: 500\r\n";
  t0 = g_ms;
  CHECK(m.command("AT+FOO", 60000) == MODEM_AT_ERROR);
  CHECK(g_ms - t0 < 50);
  ans = "\r\nOK\r\n";
  t0 = g_ms;
  CHECK(m.command("AT", 60000) == MODEM_AT_OK);
  CHECK(g_ms - t0 < 50);
  // The HTTP waits end on ERROR too: HTTPACTION refused costs ms, not its 90 s bound.
  port.onLine = [&](const std::string &l) {
    if (l.rfind("AT+HTTPDATA=", 0) == 0) {
      port.reply("\r\nDOWNLOAD\r\n");
      port.dataLeft = (size_t)atoi(l.c_str() + 12);
      port.onDataDone = [&] { port.reply("\r\nOK\r\n"); };
    } else if (l == "AT+HTTPACTION=1") port.reply("\r\nERROR\r\n");
    else port.reply("\r\nOK\r\n");
  };
  char key[65]; memset(key, '0', 64); key[64] = 0;
  char reply[32], date[32];
  t0 = g_ms;
  CHECK(m.postBatch("h.example", "[]", 2, key, 0, reply, sizeof reply, date, sizeof date) == MODEM_EFAIL);
  CHECK(g_ms - t0 < 1000);
  // A DOWNLOAD that is refused ends at once too.
  port.onLine = [&](const std::string &l) {
    if (l.rfind("AT+HTTPDATA=", 0) == 0) port.reply("\r\n+CME ERROR: busy\r\n");
    else port.reply("\r\nOK\r\n");
  };
  t0 = g_ms;
  CHECK(m.postBatch("h.example", "[]", 2, key, 0, reply, sizeof reply, date, sizeof date) == MODEM_EFAIL);
  CHECK(g_ms - t0 < 1000);
}

static void settle_bounded_under_babble() {
  beginCase("settle_bounded_under_babble");
  HardwareSerial port; Modem m(port, PIN_MODEM_RX, PIN_MODEM_TX, "apn");
  g_ms = 100000;
  bool babble = false;
  g_tick = [&] { if (babble) port.rx.push_back({g_ms, 'x'}); };   // a byte every tick, forever
  port.onLine = [&](const std::string &) { port.reply("\r\nOK\r\n"); babble = true; };
  unsigned long t0 = g_ms;
  CHECK(m.command("AT", 1000) == MODEM_AT_OK);
  CHECK(g_ms - t0 <= 2100);
  // No answer at all, only noise: the timeout plus at most 2 s of settling.
  port.onLine = nullptr;
  t0 = g_ms;
  CHECK(m.command("AT", 1000) == MODEM_AT_TIMEOUT);
  CHECK(g_ms - t0 <= 3100);
  // Noise in whole lines does not extend the wait either.
  g_tick = [&] { if (babble) port.reply("RDY\r\n", 0); };
  t0 = g_ms;
  CHECK(m.command("AT", 1000) == MODEM_AT_TIMEOUT);
  CHECK(g_ms - t0 <= 3100);
  g_tick = nullptr;
}

static void configure_link_sni_utc() {
  beginCase("configure_link_sni_utc");
  HardwareSerial port; Modem m(port, PIN_MODEM_RX, PIN_MODEM_TX, "apn");
  g_tick = nullptr; g_nvs.clear();
  port.onLine = [&](const std::string &l) {
    if (l.rfind("AT+HTTPDATA=", 0) == 0) {
      port.reply("\r\nDOWNLOAD\r\n");
      port.dataLeft = (size_t)atoi(l.c_str() + 12);
      port.onDataDone = [&] { port.reply("\r\nOK\r\n"); };
    } else if (l == "AT+HTTPACTION=1") port.reply("\r\nOK\r\n\r\n+HTTPACTION: 1,200,0\r\n");
    else port.reply("\r\nOK\r\n");
  };
  CHECK(m.configureLink(true));
  std::vector<std::string> want = {"AT+CSSLCFG=\"enableSNI\",0,1", "AT+CSSLCFG=\"sslversion\",0,4", "AT+CTZU=1"};
  CHECK(port.sent == want);
  char key[65]; memset(key, 'f', 64); key[64] = 0;
  port.sent.clear();
  CHECK(m.postBatch("ingest.example", "[]", 2, key, 0, nullptr, 0, nullptr, 0) == 200);
  int init = -1, ssl = -1, url = -1;
  for (size_t i = 0; i < port.sent.size(); i++) {
    if (port.sent[i] == "AT+HTTPINIT") init = (int)i;
    if (port.sent[i] == "AT+HTTPPARA=\"SSLCFG\",0") ssl = (int)i;
    if (port.sent[i] == "AT+HTTPPARA=\"URL\",\"https://ingest.example/api/v1/sensors/readings/batch\"") url = (int)i;
  }
  CHECK(init >= 0 && ssl > init && url > init);       // SSLCFG belongs to the HTTP session
  // Plain HTTP: no TLS settings, still UTC from the network.
  port.sent.clear();
  CHECK(m.configureLink(false));
  CHECK(port.sent == std::vector<std::string>{"AT+CTZU=1"});
  port.sent.clear();
  CHECK(m.postBatch("ingest.example", "[]", 2, key, 0, nullptr, 0, nullptr, 0) == 200);
  bool anySsl = false, plainUrl = false;
  for (auto &l : port.sent) {
    if (l.find("SSLCFG") != std::string::npos) anySsl = true;
    if (l == "AT+HTTPPARA=\"URL\",\"http://ingest.example/api/v1/sensors/readings/batch\"") plainUrl = true;
  }
  CHECK(!anySsl && plainUrl);
  // A modem that refuses SNI fails the call.
  port.onLine = [&](const std::string &l) { port.reply(l.find("enableSNI") != std::string::npos ? "\r\nERROR\r\n" : "\r\nOK\r\n"); };
  CHECK(!m.configureLink(true));
}

static void sleep_allowed_dtr() {
  beginCase("sleep_allowed_dtr");
  HardwareSerial port; Modem m(port, PIN_MODEM_RX, PIN_MODEM_TX, "apn");
  g_tick = nullptr;
  port.onLine = [&](const std::string &) { port.reply("\r\nOK\r\n"); };
  g_pins.clear();
  m.sleepAllowed(true);
  CHECK(!g_pins.empty() && g_pins.back().pin == PIN_MODEM_DTR && g_pins.back().level == HIGH);
  CHECK(port.sent.size() == 1 && port.sent[0] == "AT+CSCLK=1");
  port.sent.clear(); g_pins.clear();
  m.sleepAllowed(false);
  CHECK(!g_pins.empty() && g_pins[0].pin == PIN_MODEM_DTR && g_pins[0].level == LOW);   // wake first
  CHECK(port.sent.size() == 1 && port.sent[0] == "AT+CSCLK=0");
}

/* A fake modem that answers a whole POST: DOWNLOAD, the body, HTTPACTION, HEAD and READ. */
struct HttpModem {
  HardwareSerial &port;
  int status = 200;
  std::string body = "{\"status\":\"ok\"}";
  std::string head = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\ndate: Wed, 25 Nov 2026 06:00:00 GMT\r\nServer: x\r\n\r\n";
  size_t block = 1000;                                 // HTTPREAD splits the body into blocks of this size
  explicit HttpModem(HardwareSerial &p) : port(p) {
    port.onLine = [this](const std::string &l) { on(l); };
  }
  void on(const std::string &l) {
    if (l.rfind("AT+HTTPDATA=", 0) == 0) {
      port.reply("\r\nDOWNLOAD\r\n");
      port.dataLeft = (size_t)atoi(l.c_str() + 12);
      port.onDataDone = [this] { port.reply("\r\nOK\r\n"); };
    } else if (l == "AT+HTTPACTION=1") {
      port.reply("\r\nOK\r\n\r\n+HTTPACTION: 1," + std::to_string(status) + "," + std::to_string(body.size()) + "\r\n", 30);
    } else if (l == "AT+HTTPHEAD") {
      port.reply("\r\n+HTTPHEAD: " + std::to_string(head.size()) + "\r\n" + head + "\r\nOK\r\n");
    } else if (l.rfind("AT+HTTPREAD=", 0) == 0) {
      int off = 0, n = 0;
      sscanf(l.c_str() + 12, "%d,%d", &off, &n);
      std::string part = body.substr(off, n), r = "\r\nOK\r\n";
      for (size_t i = 0; i < part.size(); i += block) {
        std::string b = part.substr(i, block);
        r += "\r\n+HTTPREAD: " + std::to_string(b.size()) + "\r\n" + b;
      }
      r += "\r\n+HTTPREAD: 0\r\n";
      port.reply(r);
    } else port.reply("\r\nOK\r\n");
  }
};

static bool testKeyHex(std::string &hex) {
  std::string text;
  JsonDocument d;
  if (!vecRead(vecDir() + "/keys/TEST-ONLY/device-keys.json", text) || deserializeJson(d, text)) return false;
  hex = d["TEST-BOX-1"]["key_hex"].as<std::string>();
  return hex.size() == 64;
}

static std::string userdataOf(const HardwareSerial &port) {
  for (auto &l : port.sent) if (l.rfind("AT+HTTPPARA=\"USERDATA\",", 0) == 0) return l;
  return "";
}

static void post_signs_send_time() {
  beginCase("post_signs_send_time");
  g_tick = nullptr; g_nvs.clear();
  std::string keyHex;
  CHECK(testKeyHex(keyHex));
  bool dirOk = false;
  std::vector<JsonDocument> vs;
  for (const char *id : {"auth-unsynced-ts-zero-accepted", "auth-valid-single"}) {
    auto v = vecLoad(id, &dirOk);
    for (auto &d : v) if (d["id"] == id) vs.push_back(std::move(d));
  }
  CHECK(dirOk && vs.size() == 2);
  for (auto &v : vs) {
    std::string body = v["request"]["body"].as<std::string>();
    std::string xsig = v["request"]["headers"]["X-Sig"].as<std::string>();
    std::string path = v["request"]["path"].as<std::string>();
    uint32_t ts = (uint32_t)strtoul(xsig.c_str(), nullptr, 10);
    HardwareSerial port; Modem m(port, PIN_MODEM_RX, PIN_MODEM_TX, "apn");
    HttpModem fake(port);
    m.configureLink(true);
    port.sent.clear();
    char reply[128], date[48];
    int st = m.postBatch("ingest.example", body.c_str(), body.size(), keyHex.c_str(), ts, reply, sizeof reply, date, sizeof date);
    printf("   %s ts=%u -> %d\n", v["id"].as<const char *>(), ts, st);
    CHECK(st == 200);
    CHECK(userdataOf(port) == "AT+HTTPPARA=\"USERDATA\",\"X-Sig: " + xsig + "\"");   // byte-exact, and no CF headers
    CHECK(port.data == body);
    bool urlOk = false;
    for (auto &l : port.sent) if (l == "AT+HTTPPARA=\"URL\",\"https://ingest.example" + path + "\"") urlOk = true;
    CHECK(urlOk);
    CHECK(std::string(reply) == "{\"status\":\"ok\"}");
    CHECK(std::string(date) == "Wed, 25 Nov 2026 06:00:00 GMT");
    CHECK(!port.sent.empty() && port.sent.back() == "AT+HTTPTERM");
  }
  // A reply in several HTTPREAD blocks is joined; one bigger than the buffer comes back empty.
  {
    HardwareSerial port; Modem m(port, PIN_MODEM_RX, PIN_MODEM_TX, "apn");
    HttpModem fake(port);
    fake.body = std::string(300, 'r');
    fake.block = 70;
    char reply[400], date[48];
    CHECK(m.postBatch("h", "[]", 2, keyHex.c_str(), 1, reply, sizeof reply, date, sizeof date) == 200);
    CHECK(std::string(reply) == fake.body);
    char tiny[100];
    port.sent.clear();
    CHECK(m.postBatch("h", "[]", 2, keyHex.c_str(), 1, tiny, sizeof tiny, date, sizeof date) == MODEM_EBIG);
    CHECK(tiny[0] == 0);
    CHECK(!port.sent.empty() && port.sent.back() == "AT+HTTPTERM");
    char exact[300];                                   // 300 bytes need 301 with the NUL
    CHECK(m.postBatch("h", "[]", 2, keyHex.c_str(), 1, exact, sizeof exact, date, sizeof date) == MODEM_EBIG);
    // A refusal still carries the server's Date (the box uses it to see its own clock is off).
    fake.status = 403; fake.body = "{\"error\":\"stale\"}";
    date[0] = 'z';
    CHECK(m.postBatch("h", "[]", 2, keyHex.c_str(), 1, reply, sizeof reply, date, sizeof date) == 403);
    CHECK(std::string(date) == "Wed, 25 Nov 2026 06:00:00 GMT");
    CHECK(std::string(reply) == fake.body);
    fake.status = 500;
    CHECK(m.postBatch("h", "[]", 2, keyHex.c_str(), 1, reply, sizeof reply, date, sizeof date) == 500);
    CHECK(std::string(date) == "Wed, 25 Nov 2026 06:00:00 GMT");
    fake.status = 200; fake.body = std::string(300, 'r');
    char shortDate[8];
    CHECK(m.postBatch("h", "[]", 2, keyHex.c_str(), 1, reply, sizeof reply, shortDate, sizeof shortDate) == 200);
    CHECK(strlen(shortDate) < sizeof shortDate);
  }
  // A key that is not 64 hex digits is refused before anything is sent.
  {
    HardwareSerial port; Modem m(port, PIN_MODEM_RX, PIN_MODEM_TX, "apn");
    HttpModem fake(port);
    char reply[32], date[32];
    std::string bad = keyHex; bad[10] = 'g';
    CHECK(m.postBatch("h", "[]", 2, bad.c_str(), 1, reply, sizeof reply, date, sizeof date) == MODEM_EKEY);
    CHECK(m.postBatch("h", "[]", 2, "abcd", 1, reply, sizeof reply, date, sizeof date) == MODEM_EKEY);
    CHECK(m.postBatch("h", "[]", 2, nullptr, 1, reply, sizeof reply, date, sizeof date) == MODEM_EKEY);
    CHECK(port.sent.empty());
  }
}

static void cf_access_headers_only_with_cfid() {
  beginCase("cf_access_headers_only_with_cfid");
  g_tick = nullptr;
  char key[65]; memset(key, 'b', 64); key[64] = 0;
  char reply[32], date[48];
  auto run = [&](std::string &ud) {
    HardwareSerial port; Modem m(port, PIN_MODEM_RX, PIN_MODEM_TX, "apn");
    HttpModem fake(port);
    m.configureLink(true);
    int st = m.postBatch("h", "[]", 2, key, 1795586400u, reply, sizeof reply, date, sizeof date);
    ud = userdataOf(port);
    return st;
  };
  std::string ud;
  g_nvs.clear();
  CHECK(run(ud) == 200);
  CHECK(ud.find("CF-Access") == std::string::npos && ud.rfind("AT+HTTPPARA=\"USERDATA\",\"X-Sig: 1795586400.", 0) == 0);
  g_nvs["ps17/cfsec"] = "fake-secret-0123";            // a secret alone is not enough
  CHECK(run(ud) == 200);
  CHECK(ud.find("CF-Access") == std::string::npos);
  g_nvs["ps17/cfid"] = "fake-id.access";
  CHECK(run(ud) == 200);
  size_t x = ud.find("X-Sig: 1795586400.");
  CHECK(x != std::string::npos);
  std::string tail = ud.substr(x + 18 + 64);
  CHECK(tail == "\\r\\nCF-Access-Client-Id: fake-id.access\\r\\nCF-Access-Client-Secret: fake-secret-0123\"");
  g_nvs.erase("ps17/cfsec");                           // an id without its secret is not sent either
  CHECK(run(ud) == 200);
  CHECK(ud.find("CF-Access") == std::string::npos);
  g_nvs["ps17/cfsec"] = "fake\"secret";                // a value that would break the AT string is refused
  CHECK(run(ud) == 200);
  CHECK(ud.find("CF-Access") == std::string::npos);
  g_nvs["ps17/cfsec"] = "fake\\secret";               // so is a backslash
  CHECK(run(ud) == 200);
  CHECK(ud.find("CF-Access") == std::string::npos);
  g_nvs["ps17/cfsec"] = "fake-secret-0123";
  CHECK(run(ud) == 200);
  CHECK(ud.find("CF-Access-Client-Secret: fake-secret-0123") != std::string::npos);
  // Plain HTTP never carries the Access token, even with both keys in NVS.
  {
    HardwareSerial port; Modem m(port, PIN_MODEM_RX, PIN_MODEM_TX, "apn");
    HttpModem fake(port);
    m.configureLink(false);
    CHECK(m.postBatch("h", "[]", 2, key, 1795586400u, reply, sizeof reply, date, sizeof date) == 200);
    std::string plain = userdataOf(port);
    CHECK(plain.rfind("AT+HTTPPARA=\"USERDATA\",\"X-Sig: 1795586400.", 0) == 0);
    CHECK(plain.find("CF-Access") == std::string::npos);
    bool leaked = false;
    for (auto &l : port.sent) if (l.find("fake-secret") != std::string::npos || l.find("fake-id") != std::string::npos) leaked = true;
    CHECK(!leaked && port.data.find("fake-secret") == std::string::npos);
    m.configureLink(true);                              // back on TLS, the token returns
    port.sent.clear();
    CHECK(m.postBatch("h", "[]", 2, key, 1795586400u, reply, sizeof reply, date, sizeof date) == 200);
    CHECK(userdataOf(port).find("CF-Access-Client-Id: fake-id.access") != std::string::npos);
  }
  g_nvs.clear();
}

static void denied_cut_once_per_episode() {
  beginCase("denied_cut_once_per_episode");
  FakeOps ops; ModemCtl c; modemCtlInit(c, &ops, 4);
  ops.st = LINK_DENIED;
  uint32_t t = 0;
  auto cuts = [&] { int n = 0; for (auto &x : ops.log) if (x.rfind("cut:", 0) == 0) n++; return n; };
  modemEnsureUp(c, t);
  for (int q = 1; q <= 4; q++) { t += STEP; modemEnsureUp(c, t); }   // up to the first retry (60 min)
  CHECK(cuts() == 0);                                 // no cut before a retry has failed
  for (int q = 0; q < 24; q++) { t += STEP; modemEnsureUp(c, t); }   // 6 more hours denied
  CHECK(cuts() == 1 && c.steps[MS_POWERCUT] == 1);
  CHECK(c.steps[MS_RESYNC] == 8);                     // the hourly cadence is unchanged by the cut
  CHECK(c.steps[MS_CFUN] == 0 && c.steps[MS_PWRKEY] == 0 && c.steps[MS_RESTART] == 0);
  CHECK(c.next == MS_CFUN);                           // the ladder's place is kept
  // A modem that no longer answers AT still gets the supply cut, without CPOF.
  ops.st = LINK_UP; t += MIN; CHECK(modemEnsureUp(c, t));
  ops.st = LINK_DENIED; ops.atAnswers = false; ops.log.clear();
  for (int q = 0; q < 24; q++) { t += STEP; modemEnsureUp(c, t); }
  CHECK(c.denied == 2 && cuts() == 1 && c.steps[MS_POWERCUT] == 2);
  CHECK(ops.joined().find("cpof") == std::string::npos);
  // A search does not break the episode: no second cut, no second count.
  ops.st = LINK_SEARCHING; t += STEP; modemEnsureUp(c, t);
  ops.st = LINK_DENIED; ops.log.clear();
  for (int q = 0; q < 24; q++) { t += STEP; modemEnsureUp(c, t); }
  CHECK(c.denied == 2 && cuts() == 0);
  // Only registration does; the next episode has its own one cut.
  ops.st = LINK_UP; t += MIN; CHECK(modemEnsureUp(c, t));
  ops.st = LINK_DENIED; ops.log.clear();
  for (int q = 0; q < 24; q++) { t += STEP; modemEnsureUp(c, t); }
  CHECK(c.denied == 3 && cuts() == 1);
}

static void denied_episode_spans_searching() {
  beginCase("denied_episode_spans_searching");
  FakeOps ops; ModemCtl c; modemCtlInit(c, &ops, 4);
  uint32_t t = 0;
  auto cuts = [&] { int n = 0; for (auto &x : ops.log) if (x.rfind("cut:", 0) == 0) n++; return n; };
  ops.st = LINK_DENIED; modemEnsureUp(c, t);
  t += 5 * MIN; modemEnsureUp(c, t);                 // the episode starts
  // 5 h: the modem comes back from each reset searching, then is refused again; now and then it is dead.
  const LinkState cycle[] = {LINK_DENIED, LINK_SEARCHING, LINK_DENIED, LINK_DEAD, LINK_SEARCHING};
  for (int q = 0; q < 60; q++) { t += 5 * MIN; ops.st = cycle[q % 5]; modemEnsureUp(c, t); }
  CHECK(c.denied == 1);
  CHECK(cuts() <= 1 && c.steps[MS_POWERCUT] == cuts());
  CHECK(cuts() == 1);                                 // and the one cut did happen
  CHECK(c.steps[MS_CFUN] == 0 && c.steps[MS_PWRKEY] == 0 && c.steps[MS_RESTART] == 0);
  CHECK(c.steps[MS_RESYNC] >= 5 && c.steps[MS_RESYNC] <= 7);   // hourly, plus the first ladder rung
  // The episode survives an ESP restart as well (RTC_NOINIT), so the restart brings no second cut.
  modemCtlResume(c, &ops, 4);
  t = 1000;
  for (int q = 0; q < 24; q++) { t += 5 * MIN; ops.st = cycle[q % 5]; modemEnsureUp(c, t); }
  CHECK(c.denied == 1 && cuts() == 1);
}

static void link_up_transport_failures_feed_ladder() {
  beginCase("link_up_transport_failures_feed_ladder");
  FakeOps ops; ModemCtl c; modemCtlInit(c, &ops, 4);
  ops.st = LINK_UP;
  uint32_t t = 0;
  CHECK(modemEnsureUp(c, t));
  modemNoteHttp(c, MODEM_EFAIL); modemNoteHttp(c, 715);
  t += MIN; CHECK(modemEnsureUp(c, t));
  CHECK(total(c) == 0);                               // two failures are not yet a fault
  modemNoteHttp(c, 200);                              // an HTTP status: the path works, the streak resets
  modemNoteHttp(c, MODEM_EFAIL); modemNoteHttp(c, 715);
  t += MIN; CHECK(modemEnsureUp(c, t));
  CHECK(total(c) == 0);
  modemNoteHttp(c, MODEM_EFAIL);                      // the third in a row
  t += MIN; uint32_t t3 = t;
  CHECK(modemEnsureUp(c, t));                         // still true: the next post is the proof of recovery
  CHECK(ops.joined() == "resync" && c.nopdp == 1);
  modemNoteHttp(c, 715);
  t += MIN; modemEnsureUp(c, t);
  CHECK(total(c) == 1);                               // one rung per spacing, as for any fault
  modemNoteHttp(c, MODEM_EFAIL);
  modemEnsureUp(c, t3 + STEP);
  CHECK(ops.joined() == "resync,cfun" && c.nopdp == 1);
  modemNoteHttp(c, 503);                              // any HTTP status ends it
  CHECK(modemEnsureUp(c, t3 + STEP + MIN));
  CHECK(c.next == MS_RESYNC && c.spacingMs == STEP);
  modemEnsureUp(c, t3 + 3 * STEP);
  CHECK(total(c) == 2);
  // A reply too big for the buffer is still an HTTP answer. Local refusals (nothing was sent) neither
  // count nor reset.
  for (int i = 0; i < 3; i++) modemNoteHttp(c, MODEM_EFAIL);
  modemNoteHttp(c, MODEM_EBIG);
  modemNoteHttp(c, MODEM_EFAIL); modemNoteHttp(c, 715);
  for (int s : {MODEM_EKEY, MODEM_ETOOBIG, MODEM_ELONG}) modemNoteHttp(c, s);
  CHECK(modemEnsureUp(c, t3 + 4 * STEP));
  CHECK(total(c) == 2);
  // A stuck PDP shows first as DNS failures: they count (after their own fallback at 2).
  modemNoteHttp(c, 713);
  CHECK(modemEnsureUp(c, t3 + 4 * STEP + MIN));
  CHECK(total(c) == 3 && c.nopdp == 2 && c.dnsfb == 0);   // one DNS error: its fallback is not due yet
  CHECK(ops.log.back() == "resync");
  // A reattach between rungs keeps the streak and the ladder's place: no recount, no restart from
  // the bottom, the next rung on its spacing.
  ops.st = LINK_SEARCHING; modemEnsureUp(c, t3 + 4 * STEP + 3 * MIN);
  ops.st = LINK_UP; CHECK(modemEnsureUp(c, t3 + 4 * STEP + 5 * MIN));
  CHECK(total(c) == 3 && c.nopdp == 2);
  modemNoteHttp(c, MODEM_EFAIL);
  CHECK(modemEnsureUp(c, t3 + 5 * STEP + MIN));
  CHECK(total(c) == 4 && ops.log.back() == "cfun" && c.nopdp == 2);
  // So does an ESP restart: the first check of the new boot takes the next rung at once.
  modemCtlResume(c, &ops, 4);
  CHECK(modemEnsureUp(c, 5000));
  CHECK(total(c) == 5 && ops.log.back() == "pwrkey" && c.nopdp == 2);
  // Only an HTTP answer ends it all.
  modemNoteHttp(c, 200);
  CHECK(c.xportFails == 0 && c.next == MS_RESYNC && c.spacingMs == STEP);
  CHECK(modemEnsureUp(c, 6000));
  CHECK(total(c) == 5);
}

/* 24 h with the link up and no HTTP status ever: the ladder must climb in order, the modem re-registers
   after each reset, the ESP restarts (millis() from 0, RTC_NOINIT controller resumed), and restarts come
   no more often than the ladder's design allows: the first after 4 rungs at 15 min, then 4 at 30, then
   every 4 at 60. */
static void stuck_link_day_climbs_and_bounds_restarts() {
  beginCase("stuck_link_day_climbs_and_bounds_restarts");
  FakeOps ops; ModemCtl c; modemCtlInit(c, &ops, 4);
  const uint32_t TICK = 5 * MIN, DAY = 24 * 60 * MIN;
  uint32_t wall = 0, bootAt = 0;
  std::vector<std::string> rungs;
  std::vector<uint32_t> restarts;
  bool reattach = false;
  for (; wall <= DAY; wall += TICK) {
    ops.st = reattach ? LINK_SEARCHING : LINK_UP;   // after each reset the modem is briefly unregistered
    reattach = false;
    size_t had = ops.log.size();
    bool up = modemEnsureUp(c, wall - bootAt);
    for (size_t i = had; i < ops.log.size(); i++) {
      const std::string &a = ops.log[i];
      if (a == "at" || a == "cpof") continue;
      rungs.push_back(a.rfind("cut:", 0) == 0 ? "cut" : a);
      reattach = true;
      if (a == "restart") { restarts.push_back(wall); bootAt = wall; modemCtlResume(c, &ops, 4); }
    }
    if (up) modemNoteHttp(c, (wall / TICK) % 2 ? MODEM_EFAIL : 715);
  }
  const char *order[] = {"resync", "cfun", "pwrkey", "cut", "restart"};
  bool inOrder = !rungs.empty();
  for (size_t i = 0; i < rungs.size(); i++) if (rungs[i] != order[i % 5]) inOrder = false;
  CHECK(inOrder);
  CHECK(restarts.size() >= 5 && restarts.size() <= 7);
  for (size_t i = 1; i < restarts.size(); i++) {
    uint32_t gap = restarts[i] - restarts[i - 1];
    uint32_t floor = i == 1 ? 4 * 30 * MIN : 4 * MODEM_SPACING_MAX_MS;
    CHECK(gap >= floor);
  }
  CHECK(c.spacingMs == MODEM_SPACING_MAX_MS);
  CHECK(c.nopdp == 1);                                // one long episode, not one per boot or attach
}

static std::vector<unsigned long> g_feeds;
static void feedRec() { g_feeds.push_back(g_ms); }
/* The longest stretch in [t0, t1] with no hook call. */
static unsigned long feedGap(unsigned long t0, unsigned long t1) {
  unsigned long prev = t0, gap = 0;
  for (unsigned long f : g_feeds) if (f >= t0 && f <= t1) { if (f - prev > gap) gap = f - prev; prev = f; }
  if (t1 - prev > gap) gap = t1 - prev;
  return gap;
}

static void watchdog_fed_during_long_waits() {
  beginCase("watchdog_fed_during_long_waits");
  g_tick = nullptr; g_nvs.clear(); g_feeds.clear(); g_ms = 200000;
  modemSetFeedHook(feedRec);
  HardwareSerial port; Modem m(port, PIN_MODEM_RX, PIN_MODEM_TX, "apn");
  ModemLinkOps hw(m);
  char key[65]; memset(key, 'c', 64); key[64] = 0;
  char reply[32], date[32];
  // HTTPACTION accepted, its result never comes: the full 90 s wait.
  port.onLine = [&](const std::string &l) {
    if (l.rfind("AT+HTTPDATA=", 0) == 0) {
      port.reply("\r\nDOWNLOAD\r\n");
      port.dataLeft = (size_t)atoi(l.c_str() + 12);
      port.onDataDone = [&] { port.reply("\r\nOK\r\n"); };
    } else port.reply("\r\nOK\r\n");
  };
  unsigned long t0 = g_ms;
  CHECK(m.postBatch("h", "[]", 2, key, 1, reply, sizeof reply, date, sizeof date) == MODEM_EFAIL);
  CHECK(g_ms - t0 >= 90000);                          // the timeout itself is kept
  CHECK(feedGap(t0, g_ms) <= 2000);
  // AT+COPS=0 that never answers: 60 s.
  port.onLine = [&](const std::string &l) { if (l != "AT+COPS=0") port.reply("\r\nOK\r\n"); };
  t0 = g_ms;
  hw.resync();
  CHECK(g_ms - t0 >= 60000);
  CHECK(feedGap(t0, g_ms) <= 2000);
  // Registered, no PDP, CGATT and CGACT both silent: the whole NOPDP path.
  port.onLine = [&](const std::string &l) {
    if (l == "AT+CEREG?") port.reply("\r\n+CEREG: 0,1\r\n\r\nOK\r\n");
    else if (l == "AT+CGACT?") port.reply("\r\n+CGACT: 1,0\r\n\r\nOK\r\n");
    else if (l == "AT+CGATT=1" || l == "AT+CGACT=1,1") {}
    else port.reply("\r\nOK\r\n");
  };
  t0 = g_ms;
  CHECK(hw.check() == LINK_NOPDP);
  CHECK(g_ms - t0 >= 50000);
  CHECK(feedGap(t0, g_ms) <= 2000);
  // Every other rung, against a silent modem.
  port.onLine = nullptr;
  t0 = g_ms;
  hw.cfunCycle();
  hw.pwrkey();
  hw.powerCut(5000);
  hw.cpof();
  modemCleanCut(hw, 5000);
  hw.restart();
  m.sync(3);
  CHECK(g_ms - t0 >= 40000);
  CHECK(feedGap(t0, g_ms) <= 2000);
  // No hook: nothing is called and nothing breaks.
  modemSetFeedHook(nullptr);
  size_t before = g_feeds.size();
  t0 = g_ms;
  CHECK(m.command("AT", 3000) == MODEM_AT_TIMEOUT);
  hw.pwrkey();
  CHECK(g_feeds.size() == before && g_ms - t0 >= 3000);
}

int main() {
  ladder_order_and_counters();
  ladder_one_step_per_15min();
  ladder_resets_after_success();
  pwrkey_skipped_when_unwired();
  ladder_across_millis_wrap();
  backoff_doubles_after_full_ladder_caps_60();
  cpof_before_powercut();
  denied_skips_resets_hourly();
  nopdp_counted_and_ladder_walks();
  dns_fallback_after_two_713();
  dns_fallback_error_ignored();
  ctl_resume_keeps_backoff();
  modem_steps_json_format();
  error_reply_returns_fast();
  settle_bounded_under_babble();
  configure_link_sni_utc();
  sleep_allowed_dtr();
  post_signs_send_time();
  cf_access_headers_only_with_cfid();
  denied_cut_once_per_episode();
  link_up_transport_failures_feed_ladder();
  denied_episode_spans_searching();
  stuck_link_day_climbs_and_bounds_restarts();
  watchdog_fed_during_long_waits();
  printf("\nmodem: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
