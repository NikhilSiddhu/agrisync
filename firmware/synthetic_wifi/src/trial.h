#pragma once
/*
 * trial.h - the rollback trial (1.7): a freshly installed image is not trusted until it has
 * proved itself, and a bad one falls back to the last good image, is reported, and is never
 * taken again. Pure apart from NVS (namespace "ps17") and the esp_ota_* / esp_partition_*
 * calls, which test/arduino_shim.h fakes. Host test: test/trial_host_test.cpp.
 *
 * THE FRAMEWORK (Arduino-ESP32 3.3.13 / pioarduino 55.03.313): CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y,
 * so the first boot of an installed image is ESP_OTA_IMG_PENDING_VERIFY, and a reset of any kind
 * before it is marked valid makes the bootloader mark it ABORTED and boot the previous image.
 * initArduino() marks a pending image valid at boot unless the weak verifyRollbackLater() returns
 * true, so main.cpp defines `bool verifyRollbackLater() { return true; }` (Task 13).
 *
 * NO PLANNED RESTART WHILE trialActive(): a reset of a PENDING_VERIFY image is a rollback. The
 * caller (settings reboot, scheduled restart, modem-ladder restart) must wait until
 * trialActive() is false, or knowingly accept the rollback.
 *
 * ON THE TRIAL IMAGE (the new one), all times are ms since boot (trialTickAt/trialLinkUpAt do
 * the wrap-safe subtraction from millis() for you):
 *   trialBegin(ver)       active when the running slot is PENDING_VERIFY; writes NVS trial_ver.
 *   trialLinkUp(up, ms)   Task 13 feeds true on ANY HTTP response from the Pi (whatever the status),
 *                         false on a transport failure. Link-up time is accumulated (wrap-safe).
 *   trialNote(ev, ms)     ACKED_UPLOAD | HEALTHY_SAMPLE | OTA_PATH_OK. Only when all three are
 *                         noted does it call esp_ota_mark_app_valid_cancel_rollback().
 *   trialTick(ms)         the deadline: see below.
 *
 * TASK 13 MUST FEED trialLinkUp(): if it is never called, no link time is ever counted and every
 * trial ends in an UNPROVEN rollback at the 4 h cap (the 2nd of them marks the version bad).
 *
 * THE DEADLINE. 30 minutes counted only while the link is up. A box that spent the half hour
 * with no coverage has not been given a chance to prove itself. A hard cap of 4 h since boot
 * applies regardless.
 *   - link-up time reaches 30 min with the three not all noted: PROVEN-BAD rollback.
 *   - the cap passes with less than 30 min of link: UNPROVEN rollback, the version is not blamed.
 * PROVEN-BAD rollback, in this order (the box is never cabled again; there is no spare board):
 *   1. otaMarkBad(ver)   never downloaded again; 2. NVS rb_rep "r,<ver>"; 3. the rollback call.
 * UNPROVEN rollback: 1. NVS trial_un "<ver>,<n>" (n = unproven rollbacks of this version; on the
 *   second one the version IS marked bad, which bounds the download-trial-rollback loop);
 *   2. rb_rep "u,<ver>"; 3. NVS trial_up = ver (tells the old image this was unproven, so it does
 *   not blame the version); 4. the rollback call. trial_un is cleared on mark-valid and by
 *   trialExpect() for a different version. A power cut between 2 and 3 makes the old image treat
 *   it as a crash (version marked bad): the conservative direction.
 * A failed NVS write never stops the rollback (otaMarkBad also keeps a RAM copy).
 *
 * THE ROLLBACK CALL REFUSES (esp_ota_mark_app_invalid_rollback_and_reboot returns
 * ESP_ERR_OTA_ROLLBACK_FAILED: the IDF sees no other valid image). Then this image is the only
 * one the box has, and it is left PENDING_VERIFY, any reset would strand it: it is marked valid
 * (esp_ota_mark_app_valid_cancel_rollback; retried every 60 s if that fails), the trial ends, ota_bad
 * stays as it was, and the report keeps its kind (r for a blamed version: the Pi halts rolled_back; u for a first unproven one). Any OTHER error (ESP_FAIL...) is retried every
 * 5 min with the report withdrawn, and the box stays on trial. Never esp_restart().
 *
 * THE REPORT. The ota_state list agreed with the Pi has no slot for "refused" or "unproven", so
 * the fail: family is used, with stages that already exist (the Pi flags, never halts, on them):
 *   r,<ver> -> rolled_back:<ver>        (the Pi halts that release; also a refused or 2nd-unproven rollback)
 *   u,<ver> -> fail:fetch:<ver>         (never got a link to prove itself; not blamed)
 *
 * ON THE OLD IMAGE (the one rolled back to), from trialBegin(): a crash, panic, brownout or
 * watchdog reset of the trial image before it is valid is rolled back by the bootloader alone.
 * The old image finds out ONLY from NVS trial_ver naming a version NEWER than the one running
 * (no esp_ota_get_last_invalid_partition(): an ABORTED slot outlives the event, and a later
 * install that fails part way into it would look like a rollback). Then, once: otaMarkBad,
 * rb_rep "r,<ver>", and trial_ver is cleared LAST, so a power cut part way repeats idempotent
 * steps and loses nothing. If trial_up names the same version it was an unproven rollback:
 * nothing is blamed and rb_rep stays "u,<ver>".
 * trial_ver is written by trialExpect() (old image, just before the reboot into an update) and
 * again by trialBegin() (trial image). trialExpect() is called ONLY after otaStep() returned 1;
 * an install that is then abandoned before the reboot calls trialExpectClear().
 *
 * The report is trialReportState(): peeked until trialReportSent() (called after the reply that
 * carried it was acked) clears it: sent until acked, never after.
 *
 * mark-valid failure (the otadata write failed): the image has proved itself, so it is NOT rolled
 * back for this. It stays active and retries every 60 s; a reset meanwhile makes the bootloader
 * roll back (the safe direction) and the old image reports it.
 *
 * TRIAL_OTA_PATH_OK: GET chunkPath(running, 0, 256) returned 200 and its decoded bytes equal the
 * first 256 bytes of the running partition. The network is the sketch's; trialOtaPathMatches()
 * and trialOtaPathVerify() are the pure compare.
 */
#include "linkcore.h"
#include "ota.h"
#if __has_include(<esp_ota_ops.h>)
#include <esp_ota_ops.h>
#include <esp_partition.h>
#endif

enum TrialEvent { TRIAL_ACKED_UPLOAD = 1, TRIAL_HEALTHY_SAMPLE = 2, TRIAL_OTA_PATH_OK = 4 };

static const uint32_t TRIAL_LIMIT_MS = 30UL * 60UL * 1000UL;        // of link-up time
static const uint32_t TRIAL_CAP_MS = 4UL * 3600UL * 1000UL;         // since boot, whatever the link did
static const uint32_t TRIAL_MARK_RETRY_MS = 60UL * 1000UL;
static const uint32_t TRIAL_ROLLBACK_RETRY_MS = 5UL * 60UL * 1000UL;
static const size_t TRIAL_PATH_BYTES = 256;
static const uint8_t TRIAL_ALL = TRIAL_ACKED_UPLOAD | TRIAL_HEALTHY_SAMPLE | TRIAL_OTA_PATH_OK;

namespace trial_detail {
enum RepKind : char { REP_ROLLED = 'r', REP_UNPROVEN = 'u' };

struct State {
  bool active = false;
  uint8_t mask = 0;
  char ver[16] = "";
  bool linkUp = false;
  uint32_t upSinceMs = 0, upAccumMs = 0;     // link-up time so far (saturating)
  bool due = false;                          // latched: the link limit or the cap was reached
  bool counted = false;                      // this trial's unproven rollback is already counted
  bool blamed = false;                       // the version is marked bad: proven failure, or the 2nd unproven
  bool haveMark = false, haveRb = false;
  uint32_t lastMarkMs = 0, lastRbMs = 0;
  char repKind = 0;                          // RAM copy of the pending report (NVS rb_rep)
  char repVer[16] = "";
};
static State s;

inline void copyVer(char *dst, const char *src) {            // dst has 16 bytes; src is cut, never overrun
  size_t n = src ? strnlen(src, 15) : 0;
  if (n) memcpy(dst, src, n);
  dst[n] = 0;
}

inline bool nvsGetStr(const char *key, String &out) {
  Preferences p;
  if (!p.begin("ps17", true)) return false;
  out = p.getString(key, "");
  p.end();
  return out.length() > 0;
}
inline bool nvsGetVer(const char *key, char out[16]) {
  out[0] = 0;
  String v;
  if (!nvsGetStr(key, v) || v.length() > 15 || !isVersion(v)) return false;
  copyVer(out, v.c_str());
  return true;
}
inline bool nvsPutStr(const char *key, const char *val) {
  Preferences p;
  if (!p.begin("ps17", false)) return false;
  bool ok = p.putString(key, val) != 0;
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
/* NVS rb_rep is "<k>,<ver>". */
inline bool nvsGetRep(char &kind, char ver[16]) {
  String v;
  ver[0] = 0;
  if (!nvsGetStr("rb_rep", v) || v.length() < 5 || v.length() > 17 || v[1] != ',') return false;
  char k = v[0];
  if (k != REP_ROLLED && k != REP_UNPROVEN) return false;
  String rest = v.substring(2);
  if (!isVersion(rest)) return false;
  kind = k;
  copyVer(ver, rest.c_str());
  return true;
}
inline void setReport(char kind, const char *ver) {
  s.repKind = kind;
  copyVer(s.repVer, ver);
  char buf[20];
  snprintf(buf, sizeof buf, "%c,%s", kind, s.repVer);
  nvsPutStr("rb_rep", buf);          // best effort: the RAM copy still reports this boot
}
inline void dropReport() {
  s.repKind = 0;
  s.repVer[0] = 0;
  nvsDel("rb_rep");
}
inline void putUnprovenCount(const char *ver, unsigned n) {
  char buf[24];
  snprintf(buf, sizeof buf, "%s,%u", ver, n);
  nvsPutStr("trial_un", buf);
}
/* trial_un = "<ver>,<n>": n for ver, 0 when absent or for another version. */
inline unsigned unprovenCount(const char *ver) {
  String v;
  if (!ver || !nvsGetStr("trial_un", v)) return 0;
  int c = v.indexOf(',');
  if (c < 1 || strncmp(v.c_str(), ver, (size_t)c) != 0 || ver[c] != 0) return 0;
  return (unsigned)atoi(v.c_str() + c + 1);
}
}  // namespace trial_detail

/* The old image: did a trial image roll back to us? Reports it once (pending), marks it bad
   (unless it was an unproven rollback), clears the marker. True when one was found. */
inline bool trialDetectRollback(const char *runningVer) {
  using namespace trial_detail;
  char v[16];
  if (!nvsGetVer("trial_ver", v)) return false;
  if (!runningVer || versionCmp(v, runningVer) <= 0) return false;      // it is us, or older: no rollback
  char up[16];
  bool unproven = nvsGetVer("trial_up", up) && strcmp(up, v) == 0;
  if (unproven) {
    setReport(REP_UNPROVEN, v);          // idempotent: normally already written before the rollback call
    nvsDel("trial_ver");                 // marker FIRST: a cut between the deletes leaves only a stale trial_up
    nvsDel("trial_up");                  // (harmless; never the reverse, which would blame a good version)
  } else {
    otaMarkBad(v);                       // a failed write is not fatal: RAM copy keeps this boot safe
    setReport(REP_ROLLED, v);
    nvsDel("trial_ver");                 // last: a cut before this repeats the steps above
  }
  Serial.printf("[trial] %s did not survive its trial (%s): rolled back to %s\n", v, unproven ? "unproven" : "bad", runningVer);
  return true;
}

/* Written by the OLD image after otaStep() returned 1 (and only then), just before the reboot into
   the update: names the version about to be tried, so a trial that dies before its own
   trialBegin() is still caught. A different version than the unproven counter's resets it.
   False when the NVS write failed (the marker written by trialBegin() remains). */
inline bool trialExpect(const char *newVer) {
  using namespace trial_detail;
  if (!newVer || !isVersion(String(newVer)) || strlen(newVer) > 15) return false;
  if (unprovenCount(newVer) == 0) nvsDel("trial_un");                  // counter for another version (or none)
  nvsDel("trial_up");
  return nvsPutStr("trial_ver", newVer);
}
/* An install that was abandoned between trialExpect() and the reboot: no trial will happen. */
inline void trialExpectClear() { trial_detail::nvsDel("trial_ver"); }

/* Call once at boot (after Serial and NVS are up). runningVer is FIRMWARE_VERSION. */
inline void trialBegin(const char *runningVer) {
  using namespace trial_detail;
  s = State();
  char k, rv[16];
  if (nvsGetRep(k, rv)) { s.repKind = k; copyVer(s.repVer, rv); }
  trialDetectRollback(runningVer);
  const esp_partition_t *run = esp_ota_get_running_partition();
  esp_ota_img_states_t st;
  if (!run || esp_ota_get_state_partition(run, &st) != ESP_OK || st != ESP_OTA_IMG_PENDING_VERIFY) return;
  s.active = true;
  if (!runningVer || !isVersion(String(runningVer)) || strlen(runningVer) > 15) return;   // unnamed: no marker, no report
  copyVer(s.ver, runningVer);
  nvsDel("trial_up");
  nvsPutStr("trial_ver", s.ver);
  Serial.printf("[trial] %s on trial: ack + healthy sample + OTA path, 30 min of link, cap 4 h\n", s.ver);
}

inline bool trialActive() { return trial_detail::s.active; }
inline uint8_t trialMask() { return trial_detail::s.mask; }

namespace trial_detail {
inline bool due(bool have, uint32_t last, uint32_t nowMs, uint32_t gapMs) { return !have || (uint32_t)(nowMs - last) >= gapMs; }
inline void foldLink(uint32_t nowMs) {
  if (!s.linkUp) return;
  uint32_t d = (uint32_t)(nowMs - s.upSinceMs);
  s.upAccumMs = d > 0xFFFFFFFFu - s.upAccumMs ? 0xFFFFFFFFu : s.upAccumMs + d;
  s.upSinceMs = nowMs;
}
inline void tryMarkValid(uint32_t nowMs) {
  s.haveMark = true;
  s.lastMarkMs = nowMs;
  if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
    s.active = false;
    nvsDel("trial_un");
    nvsDel("trial_up");
    nvsDel("trial_ver");                 // best effort: a stale marker equal to the running version is harmless
    Serial.println("[trial] passed: image marked valid");
  } else {
    Serial.println("[trial] mark-valid failed: staying on trial, retrying");
  }
}
}  // namespace trial_detail

inline void trialLinkUp(bool up, uint32_t msSinceBoot) {
  using namespace trial_detail;
  if (!s.active) return;
  foldLink(msSinceBoot);
  if (up && !s.linkUp) { s.linkUp = true; s.upSinceMs = msSinceBoot; }
  else if (!up) s.linkUp = false;
}
inline void trialLinkUpAt(bool up, uint32_t nowMs, uint32_t bootMs) { trialLinkUp(up, (uint32_t)(nowMs - bootMs)); }

inline void trialNote(TrialEvent e, uint32_t msSinceBoot) {
  using namespace trial_detail;
  if (!s.active) return;                                  // not begun, not pending, or already decided
  s.mask |= (uint8_t)e;
  if (s.mask == TRIAL_ALL && due(s.haveMark, s.lastMarkMs, msSinceBoot, TRIAL_MARK_RETRY_MS)) tryMarkValid(msSinceBoot);
}

inline void trialRollbackNow(uint32_t msSinceBoot, bool proven) {
  using namespace trial_detail;
  s.haveRb = true;
  s.lastRbMs = msSinceBoot;
  if (s.ver[0]) {
    if (proven) {
      s.blamed = true;
      nvsDel("trial_up");                                 // 0. an earlier unproven attempt may have left it: this one is blamed
      otaMarkBad(s.ver);                                  // 1. never retried
      setReport(REP_ROLLED, s.ver);                       // 2. the old image reports rolled_back:<ver>
    } else {
      if (!s.counted) {
        unsigned n = unprovenCount(s.ver) + 1;
        putUnprovenCount(s.ver, n);                       // 1. counter
        if (n >= 2) { otaMarkBad(s.ver); s.blamed = true; }   // the second unproven rollback: blame it
        s.counted = true;
      }
      setReport(s.blamed ? REP_ROLLED : REP_UNPROVEN, s.ver);   // 2. report (blamed: the Pi must halt it)
      if (!s.blamed) nvsPutStr("trial_up", s.ver);        // 3. "unproven" flag for the old image; absent = blamed
    }
  }
  Serial.printf("[trial] %s: rolling back to the previous image\n", proven ? "30 min of link without proof" : "cap reached, unproven");
  esp_err_t e = esp_ota_mark_app_invalid_rollback_and_reboot();   // does not return on the board
  if (e == ESP_OK) { s.active = false; return; }
  if (e == ESP_ERR_OTA_ROLLBACK_FAILED) {
    // No other valid image: this one is all there is, and while it is PENDING_VERIFY any reset
    // strands it. Make it permanent; ota_bad stays as it is. The report keeps its kind: a version
    // that failed its trial (blamed) is still "rolled_back:<ver>", because the Pi halts a release on
    // fail:sig, fail:sha and rolled_back (plan.md:97) and a failed trial must halt it, even though
    // this box could not leave it (the payload's firmware field shows that it still runs it).
    // A first unproven refusal stays fail:fetch:<ver> (nothing is blamed).
    if (s.ver[0]) setReport(s.blamed ? REP_ROLLED : REP_UNPROVEN, s.ver);
    nvsDel("trial_up");
    s.mask = TRIAL_ALL;                                   // the trial is over; the mark-valid retry loop takes it from here
    tryMarkValid(msSinceBoot);
    return;
  }
  dropReport();                                           // some other error: stay on trial, try again later
  Serial.println("[trial] rollback failed: staying on trial, retrying");
}

inline void trialTick(uint32_t msSinceBoot) {
  using namespace trial_detail;
  if (!s.active) return;
  if (s.mask == TRIAL_ALL) {                              // proved itself; the mark failed: retry, never roll back
    if (due(s.haveMark, s.lastMarkMs, msSinceBoot, TRIAL_MARK_RETRY_MS)) tryMarkValid(msSinceBoot);
    return;
  }
  foldLink(msSinceBoot);
  if (!s.due && (s.upAccumMs >= TRIAL_LIMIT_MS || msSinceBoot >= TRIAL_CAP_MS)) s.due = true;   // latched
  if (s.due && due(s.haveRb, s.lastRbMs, msSinceBoot, TRIAL_ROLLBACK_RETRY_MS))
    trialRollbackNow(msSinceBoot, s.upAccumMs >= TRIAL_LIMIT_MS);
}

/* Wrap-safe form for the sketch: bootMs = millis() captured at boot. */
inline void trialTickAt(uint32_t nowMs, uint32_t bootMs) { trialTick((uint32_t)(nowMs - bootMs)); }

/* ---------------------------------------------------------------- the report */

/* The pending ota_state ("rolled_back:<ver>", or "fail:fetch:<ver>") into out.
   Returns its length, or 0 (out emptied) when there is nothing to say. Keeps returning it until
   trialReportSent(). */
inline size_t trialReportState(char *out, size_t cap) {
  using namespace trial_detail;
  if (out && cap) out[0] = 0;
  char kind = s.repKind, ver[16];
  copyVer(ver, s.repVer);
  if (!kind && !nvsGetRep(kind, ver)) return 0;
  switch (kind) {
    case REP_ROLLED: return otaStateFormat(out, cap, OTA_ST_ROLLED_BACK, OTA_STG_FETCH, ver);
    case REP_UNPROVEN: return otaStateFormat(out, cap, OTA_ST_FAIL, OTA_STG_FETCH, ver);
  }
  return 0;
}
inline bool trialReportPending() {
  char b[40];
  return trialReportState(b, sizeof b) != 0;
}
/* The reply that carried the report was acked: it is never sent again. */
inline void trialReportSent() { trial_detail::dropReport(); }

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
