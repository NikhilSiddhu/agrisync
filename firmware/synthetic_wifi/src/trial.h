#pragma once
/*
 * trial.h - the rollback trial (1.7): a freshly installed image is not trusted until it has
 * proved itself, and a bad one always falls back to the last good image, is reported, and is
 * never taken again. Pure apart from NVS (namespace "ps17") and the esp_ota_* / esp_partition_*
 * calls, which test/arduino_shim.h fakes. Host test: test/trial_host_test.cpp.
 *
 * THE FRAMEWORK (checked on Arduino-ESP32 3.3.13 / pioarduino 55.03.313, see the Task 7 report):
 * CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y (so the first boot of an installed image is
 * ESP_OTA_IMG_PENDING_VERIFY, and a reset of any kind before it is marked valid makes the
 * bootloader mark it ABORTED and boot the previous image). The core's initArduino() marks a
 * pending image valid at boot unless the weak verifyRollbackLater() returns true, so main.cpp
 * defines `bool verifyRollbackLater() { return true; }` (Task 13) and this header does the rest.
 *
 * ON THE TRIAL IMAGE (the new one):
 *   trialBegin(ver)   active when the running slot is PENDING_VERIFY; writes NVS trial_ver = ver.
 *   trialNote(ev)     ACKED_UPLOAD | HEALTHY_SAMPLE | OTA_PATH_OK. Only when all three are noted
 *                     does it call esp_ota_mark_app_valid_cancel_rollback().
 *   trialTick(ms)     ms since boot. At >= 30 min with the three not all noted: rollback.
 *
 * ROLLBACK, IN THIS ORDER (the box is never cabled again; there is no spare board):
 *   1. otaMarkBad(ver)   ota_bad = the trial version (Task 6), so it is never downloaded again;
 *   2. NVS rb_rep = ver  a pending report: the old image will send ota_state "rolled_back:<ver>";
 *   3. esp_ota_mark_app_invalid_rollback_and_reboot().
 *   A failed NVS write in 1 or 2 never stops 3 (otaMarkBad also keeps a RAM copy). If 3 returns an
 *   error the IDF found no other valid image to fall back to: there is nowhere to go, so the box
 *   stays up on this image (NEVER esp_restart(): the bootloader would abort the only image and
 *   could leave nothing to boot), withdraws the pending report, and tries again every 5 min.
 *
 * ON THE OLD IMAGE (the one that rolled back to), also from trialBegin():
 *   A crash, panic, brownout, task or TPL5010 watchdog reset of the trial image before it is
 *   marked valid is rolled back by the bootloader alone, with no code of ours running. The old
 *   image finds out by NVS trial_ver (written by the old image just before the reboot into the
 *   update, trialExpect(), and again by the trial image itself in trialBegin()) naming a version
 *   NEWER than the one running. Then, once: otaMarkBad(trial_ver), NVS rb_rep = trial_ver, and
 *   trial_ver is cleared LAST, so a power cut part way repeats the (idempotent) steps and loses
 *   nothing. If there is no marker, esp_ota_get_last_invalid_partition() (an INVALID/ABORTED
 *   slot other than the running one) is the second signal, naming the version in its app
 *   description when that is a plain x.y.z newer than the running one and not already bad (this
 *   needs the app description version to equal FIRMWARE_VERSION: set PROJECT_VER, or the
 *   fallback finds nothing and the marker alone is used).
 *   The report is trialReportState(): peeked until trialReportSent() (called after the reply
 *   that carried it was acked) clears it, so it is sent until acked and never after.
 *
 * mark-valid failure (esp_ota_mark_app_valid_cancel_rollback returns an error, i.e. the otadata
 * write failed): the image has proved itself, so it is NOT rolled back for this. The box stays
 * active and retries every 60 s. Any reset meanwhile makes the bootloader roll back (the safe
 * direction) and the old image reports it from trial_ver. No deadline applies once all three
 * are noted.
 *
 * TIME. trialTick takes ms since boot; trialTickAt(nowMs, bootMs) does the wrap-safe
 * subtraction itself. The 30-min deadline latches once seen, and retry spacing uses unsigned
 * subtraction, so nothing here depends on millis() not wrapping.
 *
 * TRIAL_OTA_PATH_OK: GET chunkPath(running, 0, 256) returned 200 and its decoded bytes equal the
 * first 256 bytes of the running partition. The network is the sketch's; trialOtaPathMatches()
 * (decoded bytes vs a buffer) and trialOtaPathVerify() (vs esp_partition_read of the running
 * slot) are the pure compare.
 */
#include "linkcore.h"
#include "ota.h"
#if __has_include(<esp_ota_ops.h>)
#include <esp_ota_ops.h>
#include <esp_partition.h>
#endif

enum TrialEvent { TRIAL_ACKED_UPLOAD = 1, TRIAL_HEALTHY_SAMPLE = 2, TRIAL_OTA_PATH_OK = 4 };

static const uint32_t TRIAL_LIMIT_MS = 30UL * 60UL * 1000UL;
static const uint32_t TRIAL_MARK_RETRY_MS = 60UL * 1000UL;
static const uint32_t TRIAL_ROLLBACK_RETRY_MS = 5UL * 60UL * 1000UL;
static const size_t TRIAL_PATH_BYTES = 256;

namespace trial_detail {
struct State {
  bool active = false;
  uint8_t mask = 0;
  char ver[16] = "";
  bool deadlinePassed = false;       // latched: 30 min of boot seen
  bool haveTry = false;              // a mark-valid or rollback attempt has been made
  uint32_t lastTryMs = 0;
  char reportRam[16] = "";           // pending rolled_back report (copy of NVS rb_rep)
};
static State s;

inline bool nvsGetVer(const char *key, char out[16]) {
  out[0] = 0;
  Preferences p;
  if (!p.begin("ps17", true)) return false;
  String v = p.getString(key, "");
  p.end();
  if (v.length() == 0 || v.length() > 15 || !isVersion(v)) return false;
  memcpy(out, v.c_str(), v.length() + 1);
  return true;
}
inline bool nvsPutVer(const char *key, const char *ver) {
  Preferences p;
  if (!p.begin("ps17", false)) return false;
  bool ok = p.putString(key, ver) != 0;
  p.end();
  return ok;
}
inline bool nvsDel(const char *key) {
  Preferences p;
  if (!p.begin("ps17", false)) return false;
  bool ok = p.remove(key);
  p.end();
  return ok;
}
inline void setReport(const char *ver) {
  strncpy(s.reportRam, ver, 15);
  s.reportRam[15] = 0;
  nvsPutVer("rb_rep", ver);          // best effort: the RAM copy still reports this boot
}
/* The version named by an INVALID/ABORTED slot that is not the running one, if usable. */
inline bool lastInvalidVersion(char out[16]) {
  out[0] = 0;
  const esp_partition_t *bad = esp_ota_get_last_invalid_partition();
  if (!bad || bad == esp_ota_get_running_partition()) return false;
  esp_app_desc_t d;
  if (esp_ota_get_partition_description(bad, &d) != ESP_OK) return false;
  d.version[sizeof d.version - 1] = 0;
  if (strlen(d.version) > 15 || !isVersion(String(d.version))) return false;
  memcpy(out, d.version, strlen(d.version) + 1);
  return true;
}
}  // namespace trial_detail

/* The old image: did a trial image roll back to us? Reports it once (pending), marks it bad,
   clears the marker. True when a rollback was found this call. */
inline bool trialDetectRollback(const char *runningVer) {
  using namespace trial_detail;
  char v[16];
  bool marker = nvsGetVer("trial_ver", v);
  if (marker) {
    if (!runningVer || versionCmp(v, runningVer) <= 0) return false;     // it is us, or older: no rollback
  } else {
    char bad[16];
    if (!runningVer || !lastInvalidVersion(v) || versionCmp(v, runningVer) <= 0) return false;
    if (otaBadVersion(bad, sizeof bad) && versionCmp(v, bad) <= 0) return false;   // already dealt with
  }
  otaMarkBad(v);                         // a failed write is not fatal: RAM copy keeps this boot safe
  setReport(v);
  if (marker) nvsDel("trial_ver");       // last: a cut before this repeats the steps above
  Serial.printf("[trial] %s did not survive its trial: rolled back to %s\n", v, runningVer);
  return true;
}

/* Written by the OLD image after otaStep() returned 1, just before the reboot into the update:
   names the version about to be tried, so a trial that dies before its own trialBegin() is
   still caught. False when the NVS write failed (the other signals remain). */
inline bool trialExpect(const char *newVer) {
  if (!newVer || !isVersion(String(newVer))) return false;
  return trial_detail::nvsPutVer("trial_ver", newVer);
}

/* Call once at boot (after Serial and NVS are up). runningVer is FIRMWARE_VERSION. */
inline void trialBegin(const char *runningVer) {
  using namespace trial_detail;
  s = State();
  char rep[16];
  if (nvsGetVer("rb_rep", rep)) strncpy(s.reportRam, rep, 15);
  trialDetectRollback(runningVer);
  const esp_partition_t *run = esp_ota_get_running_partition();
  esp_ota_img_states_t st;
  if (!run || esp_ota_get_state_partition(run, &st) != ESP_OK || st != ESP_OTA_IMG_PENDING_VERIFY) return;
  if (!runningVer || !isVersion(String(runningVer))) {
    // Pending but unnamed: still run the trial (the deadline and the three events apply); only
    // the marker and the report need a name.
    s.active = true;
    return;
  }
  strncpy(s.ver, runningVer, 15);
  s.active = true;
  nvsPutVer("trial_ver", runningVer);
  Serial.printf("[trial] %s on trial: needs ack + healthy sample + OTA path within 30 min\n", runningVer);
}

inline bool trialActive() { return trial_detail::s.active; }
inline uint8_t trialMask() { return trial_detail::s.mask; }

namespace trial_detail {
inline bool retryDue(uint32_t nowMs, uint32_t gapMs) {
  return !s.haveTry || (uint32_t)(nowMs - s.lastTryMs) >= gapMs;
}
inline void tryMarkValid(uint32_t nowMs) {
  s.haveTry = true;
  s.lastTryMs = nowMs;
  if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
    s.active = false;
    if (s.ver[0]) nvsDel("trial_ver");   // best effort; a stale marker equal to the running version is harmless
    Serial.println("[trial] passed: image marked valid");
  } else {
    Serial.println("[trial] mark-valid failed: staying on trial, retrying");
  }
}
}  // namespace trial_detail

inline void trialNote(TrialEvent e, uint32_t msSinceBoot = 0) {
  using namespace trial_detail;
  if (!s.active) return;                                  // not begun, not pending, or already decided
  s.mask |= (uint8_t)e;
  if (s.mask == (TRIAL_ACKED_UPLOAD | TRIAL_HEALTHY_SAMPLE | TRIAL_OTA_PATH_OK)) tryMarkValid(msSinceBoot);
}

inline void trialRollbackNow(uint32_t msSinceBoot) {
  using namespace trial_detail;
  s.haveTry = true;
  s.lastTryMs = msSinceBoot;
  if (s.ver[0]) {
    otaMarkBad(s.ver);                    // 1. never retried (failure: RAM copy still protects this boot)
    setReport(s.ver);                     // 2. the old image reports rolled_back:<ver>
  }
  Serial.println("[trial] deadline passed: rolling back to the previous image");
  if (esp_ota_mark_app_invalid_rollback_and_reboot() == ESP_OK) {   // 3. does not return on the board
    s.active = false;
    return;
  }
  // No other valid image to go to. Stay up (a restart would let the bootloader abort the only
  // image), take the report back, try again later.
  s.reportRam[0] = 0;
  nvsDel("rb_rep");
  Serial.println("[trial] rollback refused (no valid fallback): staying up, retrying");
}

inline void trialTick(uint32_t msSinceBoot) {
  using namespace trial_detail;
  if (!s.active) return;
  const uint8_t all = TRIAL_ACKED_UPLOAD | TRIAL_HEALTHY_SAMPLE | TRIAL_OTA_PATH_OK;
  if (s.mask == all) {                                    // proved itself; the mark failed: retry, never roll back
    if (retryDue(msSinceBoot, TRIAL_MARK_RETRY_MS)) tryMarkValid(msSinceBoot);
    return;
  }
  if (!s.deadlinePassed && msSinceBoot >= TRIAL_LIMIT_MS) s.deadlinePassed = true;   // latched
  if (s.deadlinePassed && retryDue(msSinceBoot, TRIAL_ROLLBACK_RETRY_MS)) trialRollbackNow(msSinceBoot);
}

/* Wrap-safe form for the sketch: bootMs = millis() captured at boot. */
inline void trialTickAt(uint32_t nowMs, uint32_t bootMs) { trialTick((uint32_t)(nowMs - bootMs)); }

/* ---------------------------------------------------------------- the report */

/* "rolled_back:<ver>" into out when a rollback is waiting to be reported. Returns its length, or
   0 (out emptied) when there is nothing to say. Keeps returning it until trialReportSent(). */
inline size_t trialReportState(char *out, size_t cap) {
  using namespace trial_detail;
  if (out && cap) out[0] = 0;
  const char *v = s.reportRam[0] ? s.reportRam : nullptr;
  char nv[16];
  if (!v && nvsGetVer("rb_rep", nv)) v = nv;
  if (!v) return 0;
  return otaStateFormat(out, cap, OTA_ST_ROLLED_BACK, OTA_STG_FETCH, v);
}
inline bool trialReportPending() {
  char b[40];
  return trialReportState(b, sizeof b) != 0;
}
/* The reply that carried the report was acked: it is never sent again. */
inline void trialReportSent() {
  trial_detail::s.reportRam[0] = 0;
  trial_detail::nvsDel("rb_rep");
}

/* ---------------------------------------------------------------- TRIAL_OTA_PATH_OK (pure compare) */

/* httpCode == 200 and the base64 reply decodes to exactly n bytes equal to ref[0..n). */
inline bool trialOtaPathMatches(int httpCode, const String &b64, const uint8_t *ref, size_t n = TRIAL_PATH_BYTES) {
  if (httpCode != 200 || !ref || n == 0 || n > TRIAL_PATH_BYTES) return false;
  uint8_t buf[TRIAL_PATH_BYTES];
  long got = b64decode(b64.c_str(), b64.length(), buf, sizeof buf);
  return got == (long)n && memcmp(buf, ref, n) == 0;
}
/* The same against the first 256 bytes of the running partition. */
inline bool trialOtaPathVerify(int httpCode, const String &b64) {
  uint8_t ref[TRIAL_PATH_BYTES];
  if (httpCode != 200 || esp_partition_read(esp_ota_get_running_partition(), 0, ref, sizeof ref) != ESP_OK) return false;
  return trialOtaPathMatches(httpCode, b64, ref, sizeof ref);
}
