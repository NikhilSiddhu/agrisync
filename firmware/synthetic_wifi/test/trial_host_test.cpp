/*
 * Host test for src/trial.h: the rollback trial. A fake esp_ota_* / esp_partition_* (arduino_shim.h)
 * models two app slots and the IDF bootloader with rollback enabled (a reset while PENDING_VERIFY
 * aborts the image and boots the other slot).
 *
 *   firmware/synthetic_wifi/test/run_all.sh trial
 *
 * Cases: marks_valid_only_after_all_three, rolls_back_at_30min, inactive_when_not_pending,
 * events_before_begin_ignored, mark_valid_failure_handled, rollback_survives_nvs_failure,
 * rollback_refused_marks_valid (through the shim's refusing rollback, serial-flashed ota_0 too),
 * rollback_other_error_retries, crash_during_trial_reported_as_rollback_on_old_image (marker from the
 * old image and from the trial image; no marker = no report; a later failed install into the aborted
 * slot is not a rollback), rollback_report_sent_once, detection_survives_power_cut, no_false_rollback,
 * trial_across_millis_wrap, ota_path_compare, link_aware_deadline, unproven_rollback_counter,
 * rollback_power_cuts, expect_clear, long_version_refused, shim_faithful, comms_gate_ticks_first
 * (mainlogic.h mlCommsGate: the trial ticks before the want/modem gates, so a modem that never comes up
 * or comms that are never wanted still end in an unproven rollback at the 4 h cap).
 * TRIALTEST_CANARY=1 adds one check that must fail.
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "arduino_shim.h"
#include "linkcore.h"
#include "ota.h"
#include "trial.h"
#include "mainlogic.h"

// The install hooks ota.h declares; the trial never calls them.
int otaFetch(const String &, String &) { return 0; }
bool otaInstallBegin(size_t, int) { return false; }
bool otaInstallWrite(const uint8_t *, size_t) { return false; }
bool otaInstallEnd() { return false; }
bool otaInstallSigBad() { return false; }
void otaInstallAbort() {}

static int g_pass = 0, g_fail = 0;
static const char *g_case = "";
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #c); } } while (0)
static void beginCase(const char *n) { g_case = n; printf("== %s\n", n); }

static const uint32_t MIN30 = 30u * 60u * 1000u;

static std::string nvs(const char *k) { auto it = g_nvs.find(std::string("ps17/") + k); return it == g_nvs.end() ? "<none>" : it->second; }
static std::string badVer() { char b[16]; return otaBadVersion(b, sizeof b) ? b : "<none>"; }
static std::string report() { char b[48]; trialReportState(b, sizeof b); return b; }

// A clean field box: slot 0 runs 1.7.0 (valid), nothing in NVS.
static void world(bool serial = false) {
  shimOtaReset(); if (serial) shimOtaSerialFlashed("1.7.0"); g_nvs.clear(); g_nvsFailWrites = false; g_nvsFailAfter = -1; g_fs.cutAfterOps = -1;
  g_millis = 0; g_nvsWrites = 0; Serial.out.clear(); otaReset(); trial_detail::s = trial_detail::State();
}
// Old image 1.7.0 installs 1.7.1 and reboots into it; the trial image begins its trial.
static void toTrial(bool expect = true, bool link = true, bool serial = false) {
  world(serial);
  if (expect) trialExpect("1.7.1");
  shimOtaInstall("1.7.1", std::string(300, 'N'));
  shimOtaBootloaderReboot(); otaReset();
  trialBegin("1.7.1");
  if (link) trialLinkUp(true, 0);                                              // the Pi answers from the first second
}
// The old image rolled back and reported; the Pi offers the same version again.
static void retryInstall(const char *ver) {
  trialReportSent();
  trialExpect(ver);
  shimOtaInstall(ver, std::string(300, 'N'));
  shimOtaBootloaderReboot(); otaReset();
  trialBegin(ver);
}
static const uint32_t CAP = 4u * 3600u * 1000u;
// A reset the trial image did not choose: RAM is lost, NVS and the slots stay.
static void crashAndBootOld() {
  shimOtaBootloaderReboot(); otaReset();
  trialBegin("1.7.0");
}

// commsCycle's gates (mainlogic.h mlCommsGate) with main.cpp's hooks faked; modemDown notes the
// link down, as main.cpp's modemDown does.
struct GateSim {
  bool wantV = true, on = false, upOk = true;
  uint32_t t = 0; int ticks = 0, ups = 0, downs = 0;
  void trialTick(uint32_t ms) { ticks++; ::trialTick(ms); }
  bool want() { return wantV; }
  bool modemOn() { return on; }
  void modemDown() { on = false; downs++; trialLinkUp(false, t); }
  bool modemUp() { ups++; if (upOk) on = true; return upOk; }
  CommsGate cycle(uint32_t ms) { t = ms; return mlCommsGate(*this, ms); }
  // commsCycle's `if (!up)` branch after the gate (modemEnsureUp failed: no registration), as
  // main.cpp has it (test/glue_check.py not_up pins it): the link is down, then the tick.
  void notUp(uint32_t ms) { trialLinkUp(false, ms); ::trialTick(ms); }
};

int main() {
  beginCase("inactive_when_not_pending");
  { world(); trialBegin("1.7.0");                                              // slot VALID
    CHECK(!trialActive());
    trialNote(TRIAL_ACKED_UPLOAD, 0); trialNote(TRIAL_HEALTHY_SAMPLE, 0); trialNote(TRIAL_OTA_PATH_OK, 0);
    trialTick(MIN30 + 1);
    CHECK(g_ota.markValidCalls == 0 && g_ota.rollbackCalls == 0);
    g_ota.state[0] = ESP_OTA_IMG_UNDEFINED; trialBegin("1.7.0");               // factory / first flash: no state
    CHECK(!trialActive());
    g_ota.state[0] = ESP_OTA_IMG_ABORTED; trialBegin("1.7.0"); CHECK(!trialActive());
    g_ota.state[0] = ESP_OTA_IMG_NEW; trialBegin("1.7.0"); CHECK(!trialActive());
    g_ota.state[0] = ESP_OTA_IMG_VALID; g_ota.stateErr = ESP_FAIL; trialBegin("1.7.0");
    CHECK(!trialActive() && g_ota.rollbackCalls == 0);                         // cannot read the state: do nothing }
  }

  beginCase("events_before_begin_ignored");
  { world(); g_ota.state[0] = ESP_OTA_IMG_PENDING_VERIFY;
    trialNote(TRIAL_ACKED_UPLOAD, 0); trialNote(TRIAL_HEALTHY_SAMPLE, 0); trialNote(TRIAL_OTA_PATH_OK, 0);
    CHECK(g_ota.markValidCalls == 0 && !trialActive());
    trialBegin("1.7.1");                                                       // the early events did not count
    CHECK(trialActive() && trialMask() == 0);
    trialNote(TRIAL_ACKED_UPLOAD, 0); trialNote(TRIAL_HEALTHY_SAMPLE, 0);
    CHECK(g_ota.markValidCalls == 0 && trialActive());
    trialNote(TRIAL_OTA_PATH_OK, 0);
    CHECK(g_ota.markValidCalls == 1 && !trialActive()); }

  beginCase("marks_valid_only_after_all_three");
  { int orders[6][3] = {{1,2,4},{1,4,2},{2,1,4},{2,4,1},{4,1,2},{4,2,1}};
    for (auto &o : orders) {
      toTrial();
      CHECK(trialActive() && g_ota.state[g_ota.running] == ESP_OTA_IMG_PENDING_VERIFY);
      trialNote((TrialEvent)o[0], 0); trialNote((TrialEvent)o[0], 0);                // a repeat counts once
      CHECK(g_ota.markValidCalls == 0);
      trialNote((TrialEvent)o[1], 0);
      CHECK(g_ota.markValidCalls == 0 && g_ota.state[g_ota.running] == ESP_OTA_IMG_PENDING_VERIFY);
      trialNote((TrialEvent)o[2], 0);
      CHECK(g_ota.markValidCalls == 1 && g_ota.state[g_ota.running] == ESP_OTA_IMG_VALID && !trialActive());
      CHECK(nvs("trial_ver") == "<none>" && nvs("ota_bad") == "<none>" && g_ota.rollbackCalls == 0);
      trialTick(MIN30 + 5);                                                    // proved: the deadline is moot
      CHECK(g_ota.rollbackCalls == 0 && g_ota.markValidCalls == 1);
    } }

  beginCase("rolls_back_at_30min");
  { toTrial();
    trialNote(TRIAL_ACKED_UPLOAD, 0); trialNote(TRIAL_HEALTHY_SAMPLE, 0);     // two of three
    CHECK(nvs("trial_ver") == "1.7.1");
    trialTick(0); trialTick(MIN30 - 1);
    CHECK(g_ota.rollbackCalls == 0 && trialActive());
    trialTick(MIN30);
    CHECK(g_ota.rollbackCalls == 1 && g_ota.rebootRequested && g_ota.markValidCalls == 0);
    CHECK(badVer() == "1.7.1" && nvs("ota_bad") == "1.7.1");                  // recorded before the reboot
    CHECK(nvs("rb_rep") == "r,1.7.1");
    // the old image comes back and reports it
    crashAndBootOld();
    CHECK(g_ota.running == 0 && report() == "rolled_back:1.7.1" && badVer() == "1.7.1");
    CHECK(nvs("trial_ver") == "<none>");
    trialReportSent();
    CHECK(report().empty() && nvs("rb_rep") == "<none>"); }

  beginCase("rollback_survives_nvs_failure");
  { toTrial(); g_nvsFailWrites = true;                                         // every NVS write now fails
    trialTick(MIN30);
    CHECK(g_ota.rollbackCalls == 1 && g_ota.rebootRequested);                  // the rollback happened anyway
    CHECK(badVer() == "1.7.1");                                                // RAM copy of ota_bad
    CHECK(report() == "rolled_back:1.7.1");                                    // RAM copy of the report
    g_nvsFailWrites = false;
    // the old image still finds out, from the marker written when the trial began
    crashAndBootOld();
    CHECK(g_ota.running == 0 && report() == "rolled_back:1.7.1" && nvs("ota_bad") == "1.7.1"); }

  beginCase("rollback_refused_marks_valid");
  { // the shim's own refusal: this serial-flashed box has no other valid image (ota_0 state UNDEFINED)
    toTrial(true, true, true);
    CHECK(trialActive() && g_ota.running == 1 && g_ota.state[0] == ESP_OTA_IMG_UNDEFINED);
    trialTick(MIN30 - 1); CHECK(g_ota.rollbackCalls == 0);
    trialTick(MIN30);
    CHECK(g_ota.rollbackCalls == 1 && !g_ota.rebootRequested);
    CHECK(g_ota.markValidCalls == 1 && g_ota.state[1] == ESP_OTA_IMG_VALID && !trialActive());   // cancelled, not stranded
    CHECK(nvs("ota_bad") == "1.7.1" && nvs("rb_rep") == "r,1.7.1" && report() == "rolled_back:1.7.1");
    CHECK(nvs("trial_ver") == "<none>" && nvs("trial_up") == "<none>" && nvs("trial_un") == "<none>");
    trialTick(MIN30 + 10u * 60u * 1000u); CHECK(g_ota.rollbackCalls == 1);                       // over
    trialReportSent(); CHECK(report().empty());
    // a reset afterwards keeps the image (VALID), and reports nothing more
    shimOtaBootloaderReboot(); otaReset(); trialBegin("1.7.1");
    CHECK(g_ota.running == 1 && report().empty() && !trialActive());
    // every IDF reason for refusing: other slot not bootable, ABORTED, INVALID
    for (int why = 0; why < 3; why++) {
      toTrial();
      if (why == 0) g_ota.bootable[0] = false;
      if (why == 1) g_ota.state[0] = ESP_OTA_IMG_ABORTED;
      if (why == 2) g_ota.state[0] = ESP_OTA_IMG_INVALID;
      trialTick(MIN30);
      CHECK(g_ota.rollbackCalls == 1 && !g_ota.rebootRequested && !trialActive() && g_ota.markValidCalls == 1);
      CHECK(report() == "rolled_back:1.7.1");
    }
    // the unproven flavour of the refusal: cap, no link. Not blamed, counter not left behind
    toTrial(true, false, true); trialTick(CAP);
    CHECK(g_ota.rollbackCalls == 1 && !trialActive() && g_ota.state[1] == ESP_OTA_IMG_VALID);
    CHECK(nvs("ota_bad") == "<none>" && nvs("trial_un") == "<none>" && report() == "fail:fetch:1.7.1");
    // marking valid fails after a refusal: retried every 60 s (not every tick), never rolled back
    toTrial(true, true, true); g_ota.markValidErr = ESP_FAIL;
    trialTick(MIN30);
    CHECK(g_ota.markValidCalls == 1 && trialActive() && g_ota.rollbackCalls == 1);
    trialTick(MIN30 + 59000); CHECK(g_ota.markValidCalls == 1);
    trialTick(MIN30 + 60000); CHECK(g_ota.markValidCalls == 2 && trialActive() && g_ota.rollbackCalls == 1);
    g_ota.markValidErr = ESP_OK; trialTick(MIN30 + 120000);
    CHECK(!trialActive() && g_ota.state[1] == ESP_OTA_IMG_VALID && g_ota.rollbackCalls == 1); }

  beginCase("rollback_other_error_retries");
  { toTrial(); g_ota.rollbackErr = ESP_FAIL;                                   // not "no other image": a transient failure
    trialTick(MIN30);
    CHECK(g_ota.rollbackCalls == 1 && !g_ota.rebootRequested && trialActive() && g_ota.markValidCalls == 0);
    CHECK(report().empty() && nvs("rb_rep") == "<none>");                      // no false report while it is still running
    CHECK(nvs("ota_bad") == "1.7.1");
    trialTick(MIN30 + 1000); CHECK(g_ota.rollbackCalls == 1);                  // not every tick
    trialTick(MIN30 + 5u * 60u * 1000u); CHECK(g_ota.rollbackCalls == 2);
    g_ota.rollbackErr = ESP_OK; trialTick(MIN30 + 10u * 60u * 1000u);
    CHECK(g_ota.rollbackCalls == 3 && g_ota.rebootRequested && !trialActive() && nvs("rb_rep") == "r,1.7.1");
    // a late pass still wins over a failing rollback
    toTrial(); g_ota.rollbackErr = ESP_FAIL; trialTick(MIN30);
    trialNote(TRIAL_ACKED_UPLOAD, MIN30 + 1); trialNote(TRIAL_HEALTHY_SAMPLE, MIN30 + 1); trialNote(TRIAL_OTA_PATH_OK, MIN30 + 1);
    CHECK(!trialActive() && g_ota.state[g_ota.running] == ESP_OTA_IMG_VALID); }

  beginCase("mark_valid_failure_handled");
  { toTrial(); g_ota.markValidErr = ESP_FAIL;
    trialNote(TRIAL_ACKED_UPLOAD, 1000); trialNote(TRIAL_HEALTHY_SAMPLE, 2000); trialNote(TRIAL_OTA_PATH_OK, 3000);
    CHECK(g_ota.markValidCalls == 1 && trialActive());                         // still on trial, not rolled back
    CHECK(g_ota.rollbackCalls == 0 && nvs("ota_bad") == "<none>");
    trialNote(TRIAL_OTA_PATH_OK, 3500); trialNote(TRIAL_ACKED_UPLOAD, 4000); CHECK(g_ota.markValidCalls == 1);   // notes are gated too
    trialTick(3000 + 59000); CHECK(g_ota.markValidCalls == 1);                 // spaced
    trialTick(3000 + 60000); CHECK(g_ota.markValidCalls == 2 && trialActive());
    trialTick(MIN30 + 7000); trialTick(MIN30 + 200000);                        // past the deadline: proved, so never rolled back for this
    CHECK(g_ota.rollbackCalls == 0 && trialActive() && nvs("ota_bad") == "<none>" && nvs("rb_rep") == "<none>");
    g_ota.markValidErr = ESP_OK; trialTick(MIN30 + 300000);                    // flash recovers
    CHECK(!trialActive() && g_ota.state[g_ota.running] == ESP_OTA_IMG_VALID && g_ota.markValidCalls >= 3);
    CHECK(nvs("trial_ver") == "<none>");
    // a reset while the mark keeps failing: the bootloader rolls back, the old image reports
    toTrial(); g_ota.markValidErr = ESP_FAIL;
    trialNote(TRIAL_ACKED_UPLOAD, 0); trialNote(TRIAL_HEALTHY_SAMPLE, 0); trialNote(TRIAL_OTA_PATH_OK, 0);
    crashAndBootOld();
    CHECK(g_ota.running == 0 && report() == "rolled_back:1.7.1" && badVer() == "1.7.1"); }

  beginCase("crash_during_trial_reported_as_rollback_on_old_image");
  { // (a) marker written by the old image, trial image dies before trialBegin (panic in setup)
    world(); trialExpect("1.7.1");
    shimOtaInstall("1.7.1", std::string(300, 'N')); shimOtaBootloaderReboot();   // trial image running, PENDING_VERIFY
    CHECK(g_ota.running == 1 && g_ota.state[1] == ESP_OTA_IMG_PENDING_VERIFY);
    crashAndBootOld();                                                         // no trialBegin ran on 1.7.1
    CHECK(g_ota.running == 0 && g_ota.state[1] == ESP_OTA_IMG_ABORTED);
    CHECK(report() == "rolled_back:1.7.1" && badVer() == "1.7.1" && nvs("ota_bad") == "1.7.1");
    CHECK(nvs("trial_ver") == "<none>" && !trialActive());
    // (b) trial image began (wrote the marker itself), old image never wrote one, then a watchdog reset
    toTrial(false);
    CHECK(trialActive() && nvs("trial_ver") == "1.7.1");
    trialNote(TRIAL_ACKED_UPLOAD, 0);
    crashAndBootOld();
    CHECK(report() == "rolled_back:1.7.1" && badVer() == "1.7.1" && nvs("trial_ver") == "<none>");
    // (c) no marker at all (both NVS writes lost): the old image cannot tell, and does not guess.
    //     (The IDF's last-invalid-partition is not consulted: an ABORTED slot outlives the event.)
    world(); shimOtaInstall("1.7.1", std::string(300, 'N')); shimOtaBootloaderReboot();
    crashAndBootOld();
    CHECK(report().empty() && badVer() == "<none>" && g_ota.state[1] == ESP_OTA_IMG_ABORTED);
    // (d) after a real rollback, a later install fails part way into the aborted slot, no marker
    toTrial(); trialTick(MIN30); crashAndBootOld(); trialReportSent();
    CHECK(badVer() == "1.7.1" && (g_ota.state[1] == ESP_OTA_IMG_INVALID || g_ota.state[1] == ESP_OTA_IMG_ABORTED));
    g_ota.version[1] = "1.7.2"; g_ota.bytes[1] = std::string(40, 'P');          // half-written 1.7.2 in the aborted slot
    for (int i = 0; i < 2; i++) { crashAndBootOld(); CHECK(report().empty() && badVer() == "1.7.1" && nvs("ota_bad") == "1.7.1" && nvs("rb_rep") == "<none>"); }
    // (e) the trial image brownout/panic in the middle: crash after two events, then a SECOND trial
    //     of a higher version is not blocked by the first's bad mark, only by being <= it
    toTrial(); crashAndBootOld(); trialReportSent();
    char bad[16]; CHECK(otaBadVersion(bad, sizeof bad) && versionCmp("1.7.2", bad) > 0 && versionCmp("1.7.1", bad) <= 0); }

  beginCase("rollback_report_sent_once");
  { toTrial(); trialTick(MIN30);
    crashAndBootOld();
    CHECK(trialReportPending() && report() == "rolled_back:1.7.1");
    CHECK(report() == "rolled_back:1.7.1");                                    // not consumed by looking
    // the send failed: it is still there next boot, and detection does not double it
    crashAndBootOld();
    CHECK(report() == "rolled_back:1.7.1");
    trialReportSent();                                                         // the reply was acked
    CHECK(!trialReportPending());
    for (int i = 0; i < 3; i++) { crashAndBootOld(); CHECK(!trialReportPending() && report().empty()); }
    CHECK(nvs("rb_rep") == "<none>" && nvs("trial_ver") == "<none>" && badVer() == "1.7.1");
    // the self-rollback wrote both rb_rep and left trial_ver: detection must not report twice
    toTrial(); trialTick(MIN30); crashAndBootOld();
    int n = 0; char b[48]; if (trialReportState(b, sizeof b)) n++;
    trialReportSent(); if (trialReportState(b, sizeof b)) n++;
    CHECK(n == 1); }

  beginCase("detection_survives_power_cut");
  { for (long cut = 0; cut < 8; cut++) {
      toTrial(); shimOtaBootloaderReboot(); otaReset();                        // trial image crashed; old image boots
      g_fs.cutAfterOps = cut;
      try { trialBegin("1.7.0"); } catch (PowerCut &) {}
      g_fs.cutAfterOps = -1;
      otaReset(); trialBegin("1.7.0");                                         // power back: runs again
      CHECK(report() == "rolled_back:1.7.1");
      CHECK(nvs("ota_bad") == "1.7.1" && nvs("trial_ver") == "<none>");
    } }

  beginCase("no_false_rollback");
  { world(); trialExpect("1.7.1");                                             // marker names us: we are the trial image
    g_ota.state[0] = ESP_OTA_IMG_VALID; trialBegin("1.7.1");
    CHECK(report().empty() && badVer() == "<none>" && nvs("trial_ver") == "1.7.1");
    world(); trialExpect("1.7.0"); trialBegin("1.7.1");                        // marker older than us (serial-flashed newer)
    CHECK(report().empty() && badVer() == "<none>");
    world(); trialBegin("1.7.0");                                              // ordinary boot
    CHECK(report().empty() && badVer() == "<none>" && g_nvsWrites == 0);
    world(); CHECK(!trialExpect("bogus") && !trialExpect(nullptr)); }

  beginCase("trial_across_millis_wrap");
  { toTrial();
    uint32_t bootMs = 0xFFFFFFFFu - 60000u;
    trialTickAt(bootMs + 10000u, bootMs);
    trialTickAt((uint32_t)(bootMs + MIN30 - 1), bootMs);                       // the clock wrapped 60 s in
    CHECK(g_ota.rollbackCalls == 0);
    trialTickAt((uint32_t)(bootMs + MIN30), bootMs);
    CHECK(g_ota.rollbackCalls == 1 && g_ota.rebootRequested);
    // retry spacing across the wrap
    toTrial(); g_ota.rollbackErr = ESP_FAIL;
    trialTickAt((uint32_t)(bootMs + MIN30), bootMs);
    trialTickAt((uint32_t)(bootMs + MIN30 + 299999u), bootMs); CHECK(g_ota.rollbackCalls == 1);
    trialTickAt((uint32_t)(bootMs + MIN30 + 300000u), bootMs); CHECK(g_ota.rollbackCalls == 2);
    // a refusal that lasts until since-boot itself wraps (49.7 days): the latched deadline and the
    // unsigned spacing keep working
    uint32_t late = 0xFFFFFFFFu - 1000u;
    trialTick(late); CHECK(g_ota.rollbackCalls == 3);
    trialTick(2000u); CHECK(g_ota.rollbackCalls == 3);                          // 3 s after, across the wrap
    trialTick((uint32_t)(late + 300000u)); CHECK(g_ota.rollbackCalls == 4); }

  beginCase("link_aware_deadline");
  { // (a) a 40 min outage is not held against the image: link comes back, an acked upload passes
    toTrial(true, false);
    trialTick(MIN30 + 10u * 60u * 1000u);
    CHECK(g_ota.rollbackCalls == 0 && trialActive());
    uint32_t t0 = MIN30 + 11u * 60u * 1000u;
    trialLinkUp(true, t0);
    trialNote(TRIAL_HEALTHY_SAMPLE, t0 + 100); trialNote(TRIAL_OTA_PATH_OK, t0 + 200);
    trialTick(t0 + 5000); CHECK(g_ota.rollbackCalls == 0);
    trialNote(TRIAL_ACKED_UPLOAD, t0 + 6000);
    CHECK(!trialActive() && g_ota.state[g_ota.running] == ESP_OTA_IMG_VALID && g_ota.rollbackCalls == 0);
    // (b) the cap with no link: unproven rollback, version not blamed
    toTrial(true, false);
    trialTick(CAP - 1); CHECK(g_ota.rollbackCalls == 0);
    trialTick(CAP);
    CHECK(g_ota.rollbackCalls == 1 && g_ota.rebootRequested && nvs("ota_bad") == "<none>");
    CHECK(nvs("rb_rep") == "u,1.7.1" && nvs("trial_un") == "1.7.1,1" && nvs("trial_up") == "1.7.1");
    crashAndBootOld();
    CHECK(g_ota.running == 0 && report() == "fail:fetch:1.7.1" && badVer() == "<none>");
    CHECK(nvs("ota_bad") == "<none>" && nvs("trial_ver") == "<none>" && nvs("trial_up") == "<none>");
    trialReportSent(); CHECK(report().empty());
    // (c) 29 min of link then silence to the cap: still unproven
    toTrial(true, true);
    trialLinkUp(false, 29u * 60u * 1000u);
    trialTick(CAP); CHECK(g_ota.rollbackCalls == 1 && nvs("ota_bad") == "<none>" && nvs("rb_rep") == "u,1.7.1");
    // (d) link-up time in pieces adding to 30 min, no ack: a proven rollback
    toTrial(true, false);
    const uint32_t M = 60u * 1000u;
    trialLinkUp(true, 0); trialLinkUp(false, 10 * M);                           // 10 min
    trialTick(15 * M); trialLinkUp(true, 20 * M);
    trialLinkUp(false, 30 * M);                                                  // +10 = 20 min
    trialTick(35 * M); CHECK(g_ota.rollbackCalls == 0);
    trialLinkUp(true, 40 * M); trialTick(50 * M - 1);                            // 29:59.999
    CHECK(g_ota.rollbackCalls == 0);
    trialTick(50 * M);                                                           // 30:00
    CHECK(g_ota.rollbackCalls == 1 && nvs("ota_bad") == "1.7.1" && nvs("rb_rep") == "r,1.7.1");
    crashAndBootOld(); CHECK(report() == "rolled_back:1.7.1");
    // (e) link-up reports before the trial began / after it ended are ignored
    world(); trialBegin("1.7.0"); trialLinkUp(true, 0); trialTick(CAP); CHECK(g_ota.rollbackCalls == 0); }

  beginCase("unproven_rollback_counter");
  { // the 2nd unproven rollback of the same version marks it bad
    toTrial(true, false); trialTick(CAP);
    CHECK(nvs("trial_un") == "1.7.1,1" && nvs("ota_bad") == "<none>");
    crashAndBootOld();
    retryInstall("1.7.1"); g_ota.rollbackCalls = 0;
    CHECK(trialActive() && nvs("trial_un") == "1.7.1,1");                        // the count survives the re-expect
    trialTick(CAP);
    CHECK(g_ota.rollbackCalls == 1 && nvs("trial_un") == "1.7.1,2" && nvs("ota_bad") == "1.7.1");
    CHECK(nvs("rb_rep") == "r,1.7.1" && nvs("trial_up") == "<none>");          // blamed: the Pi must halt it
    crashAndBootOld();
    CHECK(report() == "rolled_back:1.7.1" && badVer() == "1.7.1");
    // a retry that does not time out clears the counter on mark-valid
    toTrial(true, false); trialTick(CAP); crashAndBootOld();
    retryInstall("1.7.1");
    trialLinkUp(true, 100);
    trialNote(TRIAL_ACKED_UPLOAD, 200); trialNote(TRIAL_HEALTHY_SAMPLE, 300); trialNote(TRIAL_OTA_PATH_OK, 400);
    CHECK(!trialActive() && nvs("trial_un") == "<none>" && nvs("trial_up") == "<none>" && nvs("ota_bad") == "<none>");
    // a different version expected clears the counter
    toTrial(true, false); trialTick(CAP); crashAndBootOld(); trialReportSent();
    CHECK(nvs("trial_un") == "1.7.1,1");
    CHECK(trialExpect("1.7.2") && nvs("trial_un") == "<none>" && nvs("trial_ver") == "1.7.2");
    // the version did not get blamed by the old image either way (a proven one still is)
    toTrial(); trialTick(MIN30); crashAndBootOld();
    CHECK(report() == "rolled_back:1.7.1" && nvs("trial_un") == "<none>"); }

  beginCase("unproven_detection_power_cut");
  { // the old image reads an unproven rollback: a cut at ANY op must never blame the version
    for (long cut = 0; cut < 8; cut++) {
      toTrial(true, false); trialTick(CAP);                                      // unproven rollback done properly
      CHECK(g_ota.rebootRequested && nvs("trial_up") == "1.7.1");
      shimOtaBootloaderReboot(); otaReset();
      g_fs.cutAfterOps = cut;
      try { trialBegin("1.7.0"); } catch (PowerCut &) {}
      g_fs.cutAfterOps = -1;
      otaReset(); trialBegin("1.7.0");                                           // power back
      CHECK(badVer() == "<none>" && nvs("ota_bad") == "<none>");
      CHECK(report() == "fail:fetch:1.7.1" && nvs("rb_rep") == "u,1.7.1");
      CHECK(nvs("trial_ver") == "<none>");
    } }

  beginCase("proven_after_failed_unproven_attempt");
  { // cap with too little link; the unproven rollback call fails (ESP_FAIL); link time then reaches 30 min
    const uint32_t M = 60u * 1000u;
    toTrial(true, true); trialLinkUp(false, 5 * M);                              // 5 min of link, then silence
    g_ota.rollbackErr = ESP_FAIL;
    trialTick(CAP);
    CHECK(g_ota.rollbackCalls == 1 && trialActive() && nvs("trial_un") == "1.7.1,1" && nvs("trial_up") == "1.7.1");
    trialTick(CAP + 5 * M); trialTick(CAP + 10 * M);                              // more failing retries: counted once
    CHECK(g_ota.rollbackCalls == 3 && nvs("trial_un") == "1.7.1,1" && nvs("ota_bad") == "<none>");
    uint32_t t0 = CAP + 11 * M;
    trialLinkUp(true, t0); g_ota.rollbackErr = ESP_OK;
    trialTick(t0 + 25 * M);                                                      // 5 + 25 = 30 min of link: proven, retry due
    CHECK(g_ota.rollbackCalls == 4 && g_ota.rebootRequested);
    CHECK(nvs("ota_bad") == "1.7.1" && nvs("rb_rep") == "r,1.7.1" && nvs("trial_up") == "<none>");
    crashAndBootOld();
    CHECK(report() == "rolled_back:1.7.1" && badVer() == "1.7.1"); }

  beginCase("rollback_power_cuts");
  { // proven rollback: a cut after each NVS write inside trialRollbackNow; the old image still reports and blames
    for (long cut = 0; cut < 6; cut++) {
      toTrial(); g_fs.cutAfterOps = cut;
      try { trialTick(MIN30); } catch (PowerCut &) {}
      g_fs.cutAfterOps = -1;
      crashAndBootOld();
      CHECK(report() == "rolled_back:1.7.1" && badVer() == "1.7.1" && nvs("trial_ver") == "<none>");
    }
    // unproven rollback: order is counter, report, trial_up, then the call.
    // A cut before trial_up lands is a crash to the old image (blamed: the conservative direction);
    // once all three are written the rollback is unproven.
    for (long cut = 0; cut < 5; cut++) {
      toTrial(true, false); g_fs.cutAfterOps = cut;
      try { trialTick(CAP); } catch (PowerCut &) {}
      g_fs.cutAfterOps = -1;
      bool wrote = g_nvs.count("ps17/trial_up") && g_nvs["ps17/trial_up"] == "1.7.1";
      crashAndBootOld();
      if (!wrote) CHECK(report() == "rolled_back:1.7.1" && badVer() == "1.7.1");
      else CHECK(report() == "fail:fetch:1.7.1" && badVer() == "<none>");
      CHECK(nvs("trial_ver") == "<none>");
      if (cut >= 3) CHECK(wrote);
    }
    // between mark-valid and the cleanup deletes: the image is VALID; a cut leaves only stale keys, harmless
    for (long cut = 0; cut < 4; cut++) {
      toTrial(); trialNote(TRIAL_ACKED_UPLOAD, 1); trialNote(TRIAL_HEALTHY_SAMPLE, 2);
      g_fs.cutAfterOps = cut;
      try { trialNote(TRIAL_OTA_PATH_OK, 3); } catch (PowerCut &) {}
      g_fs.cutAfterOps = -1;
      CHECK(g_ota.state[1] == ESP_OTA_IMG_VALID);
      shimOtaBootloaderReboot(); otaReset(); trialBegin("1.7.1");
      CHECK(g_ota.running == 1 && !trialActive() && report().empty() && badVer() == "<none>");
    } }

  beginCase("expect_clear");
  { world(); trialExpect("1.7.1");
    CHECK(nvs("trial_ver") == "1.7.1");
    trialExpectClear();                                                          // the install was abandoned before the reboot
    CHECK(nvs("trial_ver") == "<none>");
    crashAndBootOld();
    CHECK(report().empty() && badVer() == "<none>" && g_ota.running == 0);
    world(); trialExpectClear(); CHECK(g_nvsWrites == 0); }                      // nothing to clear: harmless

  beginCase("long_version_refused");
  { world();
    CHECK(trialExpect("1.7.12345678901") && nvs("trial_ver") == "1.7.12345678901");        // 15 chars: fits
    world();
    CHECK(!trialExpect("1.7.123456789012") && nvs("trial_ver") == "<none>");               // 16: refused, nothing written
    CHECK(!trialExpect("1.7.1234567890123456789012345678901234567890") && g_nvsWrites == 0);
    // a running version that long: the trial still guards the image but writes no marker, blames nothing
    toTrial(false);
    trialBegin("1.7.1234567890123456789");
    CHECK(trialActive() && nvs("trial_ver") == "1.7.1");                         // the marker toTrial wrote is untouched
    g_nvs.clear(); trialBegin("1.7.1234567890123456789");
    CHECK(trialActive() && nvs("trial_ver") == "<none>");
    trialLinkUp(true, 0); trialTick(MIN30);
    CHECK(g_ota.rollbackCalls == 1 && nvs("ota_bad") == "<none>" && nvs("rb_rep") == "<none>"); }

  beginCase("shim_faithful");
  { world();
    CHECK(esp_ota_mark_app_invalid_rollback_and_reboot() == ESP_ERR_OTA_ROLLBACK_FAILED && !g_ota.rebootRequested);   // fresh box: ota_1 holds nothing
    world(); shimOtaInstall("1.7.1", std::string(8, 'x')); shimOtaBootloaderReboot();   // running slot 1, pending
    g_ota.bootable[0] = false;                                                   // ota_0 is gone
    CHECK(esp_ota_mark_app_invalid_rollback_and_reboot() == ESP_ERR_OTA_ROLLBACK_FAILED);
    shimOtaBootloaderReboot(); CHECK(g_ota.running == 1);                       // never falls back to a non-bootable slot
    CHECK(g_ota.bootable[g_ota.running]);
    world(); shimOtaInstall("1.7.1", std::string(8, 'x')); shimOtaBootloaderReboot();
    g_ota.state[0] = ESP_OTA_IMG_UNDEFINED;
    CHECK(esp_ota_mark_app_invalid_rollback_and_reboot() == ESP_ERR_OTA_ROLLBACK_FAILED);
    g_ota.state[0] = ESP_OTA_IMG_VALID;
    CHECK(esp_ota_mark_app_invalid_rollback_and_reboot() == ESP_OK && g_ota.rebootRequested);
    // serial-flashed box: runtime rollback refused, but a reset of the pending image falls back to ota_0
    world(true); shimOtaInstall("1.7.1", std::string(8, 'x')); shimOtaBootloaderReboot();
    CHECK(g_ota.running == 1 && esp_ota_mark_app_invalid_rollback_and_reboot() == ESP_ERR_OTA_ROLLBACK_FAILED);
    shimOtaBootloaderReboot(); CHECK(g_ota.running == 0); }

  beginCase("ota_path_compare");
  { uint8_t ref[256]; for (int i = 0; i < 256; i++) ref[i] = (uint8_t)(i * 7 + 3);
    std::string img((const char *)ref, 256); img += std::string(500, 'z');
    world(); g_ota.bytes[0] = img;
    // base64 of ref
    static const char *T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    auto enc = [&](const uint8_t *p, size_t n) { std::string o; for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < n ? (uint32_t)p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
        o += T[v >> 18 & 63]; o += T[v >> 12 & 63]; o += i + 1 < n ? T[v >> 6 & 63] : '='; o += i + 2 < n ? T[v & 63] : '='; }
      return String(o); };
    String good = enc(ref, 256);
    CHECK(trialOtaPathMatches(200, good, ref) && trialOtaPathVerify(200, good));
    CHECK(!trialOtaPathMatches(404, good, ref) && !trialOtaPathVerify(500, good));   // not a 200
    uint8_t alt[256]; memcpy(alt, ref, 256); alt[255] ^= 1;
    CHECK(!trialOtaPathMatches(200, enc(alt, 256), ref) && !trialOtaPathVerify(200, enc(alt, 256)));   // one bit off
    CHECK(!trialOtaPathMatches(200, enc(ref, 255), ref) && !trialOtaPathVerify(200, enc(ref, 255)));   // short
    uint8_t longer[257]; memcpy(longer, ref, 256); longer[256] = 0;
    CHECK(!trialOtaPathMatches(200, enc(longer, 257), ref) && !trialOtaPathVerify(200, enc(longer, 257)));  // long
    CHECK(!trialOtaPathMatches(200, String("not base64!!"), ref) && !trialOtaPathMatches(200, String(), ref));
    g_ota.bytes[0] = std::string(100, 'x');                                     // partition shorter than 256: cannot read
    CHECK(!trialOtaPathVerify(200, good));
    CHECK(chunkPath("1.7.1", 0, 256).indexOf("off=0&len=256") > 0); }

  beginCase("comms_gate_ticks_first");
  { const uint32_t M = 60u * 1000u;
    // (a) comms never wanted (gate shut, power state 3, upload off or no key): unproven rollback at the cap
    toTrial(true, false);
    GateSim a; a.wantV = false; int n = 0; bool allOff = true;
    for (uint32_t t = M; t < CAP; t += M) { allOff &= a.cycle(t) == CG_OFF; n++; }
    CHECK(allOff && a.ticks == n && a.ups == 0 && g_ota.rollbackCalls == 0 && trialActive());
    CHECK(a.cycle(CAP) == CG_OFF && a.ticks == n + 1);
    CHECK(g_ota.rollbackCalls == 1 && g_ota.rebootRequested && nvs("ota_bad") == "<none>");
    CHECK(nvs("rb_rep") == "u,1.7.1" && nvs("trial_un") == "1.7.1,1" && nvs("trial_up") == "1.7.1");
    // (b) wanted, but the modem never comes up: the same rollback at the cap
    toTrial(true, false);
    GateSim b; b.upOk = false; n = 0; bool allNo = true;
    for (uint32_t t = M; t < CAP; t += M) { allNo &= b.cycle(t) == CG_NO_MODEM; n++; }
    CHECK(allNo && b.ticks == n && b.ups == n && g_ota.rollbackCalls == 0 && trialActive());
    CHECK(b.cycle(CAP) == CG_NO_MODEM);
    CHECK(g_ota.rollbackCalls == 1 && nvs("rb_rep") == "u,1.7.1" && nvs("trial_un") == "1.7.1,1");
    // (c) a tick every minute does not double-count link time: 20 min of link, then comms switched
    // off (modemDown notes the link down), counts exactly 20 min, and the cap rolls back unproven
    toTrial(true, true);
    GateSim c; CHECK(c.cycle(0) == CG_GO && c.on);
    for (uint32_t t = M; t <= 20 * M; t += M) CHECK(c.cycle(t) == CG_GO);
    CHECK(trial_detail::s.upAccumMs == 20 * M);
    c.wantV = false; CHECK(c.cycle(20 * M + 1) == CG_OFF && c.downs == 1 && !c.on);
    for (uint32_t t = 21 * M; t < CAP; t += M) c.cycle(t);
    CHECK(trial_detail::s.upAccumMs == 20 * M + 1 && g_ota.rollbackCalls == 0);
    c.cycle(CAP);
    CHECK(g_ota.rollbackCalls == 1 && nvs("ota_bad") == "<none>" && nvs("rb_rep") == "u,1.7.1");
    // (d) the gate passes only with comms wanted and the modem on; it powers the modem once
    toTrial(true, false);
    GateSim d; CHECK(d.cycle(M) == CG_GO && d.ups == 1 && d.cycle(2 * M) == CG_GO && d.ups == 1 && d.ticks == 2); }

  beginCase("registration_lost_is_not_link_time");
  { // round 4 fix 2: 5 min of link, then the modem stays on but loses registration for longer than
    // the 30 min deadline; that is no coverage, so no PROVEN-BAD, only the unproven cap rollback
    const uint32_t M = 60u * 1000u;
    toTrial(true, true);                                                         // a Pi answer at 0
    GateSim e; CHECK(e.cycle(0) == CG_GO && e.on);
    for (uint32_t t = M; t <= 5 * M; t += M) CHECK(e.cycle(t) == CG_GO);
    bool allGo = true;
    for (uint32_t t = 5 * M + 1; t < 5 * M + 1 + 2 * MIN30; t += M) { allGo &= e.cycle(t) == CG_GO; e.notUp(t); }
    CHECK(allGo && e.on && g_ota.rollbackCalls == 0 && trialActive());
    CHECK(trial_detail::s.upAccumMs == 5 * M + 1);
    e.cycle(CAP); e.notUp(CAP);
    CHECK(g_ota.rollbackCalls == 1 && nvs("ota_bad") == "<none>" && nvs("rb_rep") == "u,1.7.1"); }

  if (getenv("TRIALTEST_CANARY")) { beginCase("canary: must fail"); CHECK(1 == 2); }
  printf("\n%d checks passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
#include <type_traits>
static_assert(std::is_const<decltype(otaMinImage)>::value, "otaMinImage must be const outside OTA_HOST_TEST");
