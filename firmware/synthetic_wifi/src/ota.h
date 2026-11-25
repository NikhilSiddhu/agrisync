#pragma once
/*
 * ota.h - signed over-the-air updates over 4G (1.7). Pure apart from NVS (namespace "ps17")
 * and the install hooks the sketch gives it, so it runs in test/ota_host_test.cpp.
 *
 * THE OFFER. The Pi offers a release as a signed manifest, a k=v body and a signature:
 *
 *     fw=1.7.1;min=1.7.0;size=1310720;sha256=<64 hex>;seq=7;exp=1798178400;hw=phytoplex-a-wroom32d
 *
 * The signature is ECDSA P-256 over SHA-256 of the exact body bytes, raw r||s as 128 lower-case
 * hex (never DER), made with release key K1 or its backup K2. This is NOT the image signature:
 * the image carries its own (DER, zero-padded to 512 bytes, appended by sign_release.py) which
 * Update verifies with UpdaterECDSAVerifier (ota_glue.h). Two signatures, one key.
 *
 * KEY NAMES are Rootstock's contract and only these: fw, min, size, sha256, seq, exp, hw. The
 * plan's shorter v and sha are NOT read (a body that has only those fails the parse).
 *
 * MINIMUM SIZE. A served image is an app binary plus the 512-byte signature trailer, so a
 * manifest size of 512 or less is refused at the parse (MAN_PARSE). The floor is otaMinImage
 * (513). Only the host tests lower it, because Rootstock's vectors serve 25-byte stand-ins.
 *
 * nowEpoch CONTRACT. It is UTC seconds since 1970 from a clock the box has actually set (the Pi's
 * time in a reply, or the modem's network time once it has synced), and 0 when there is none. It
 * is never a boot-relative count and never a guess: expiry is the box's only defence against a
 * replayed old manifest whose seq the box has not seen, so a wrong clock lets one through.
 * Every caller passes 0 until it has a real time.
 *
 * manifestCheck(body, sig, running, seqFloor, verFloor, nowEpoch, slotSize, out) answers, in
 * this order, and the first failure wins (a body that fails an earlier step is never looked at
 * by a later one):
 *   1. body or sig null: MAN_BADSIG. Body over 383 bytes: MAN_PARSE (settings.h does the same).
 *   2. the signature, against K1 then K2: MAN_BADSIG.
 *   3. strict parse: MAN_PARSE. See manifestParseBody.
 *   4. hw != HW_ID: MAN_WRONG_HW.
 *   5. nowEpoch == 0 (no clock yet) or nowEpoch > exp: MAN_EXPIRED. Fails closed: with no clock
 *      the box cannot tell a fresh manifest from a replay of an old one.
 *   6. seq <= seqFloor (NVS man_seq, last installed): MAN_OLD_SEQ.
 *   7. fw < verFloor (NVS ver_floor, the min of the last install; "" = none), or the running
 *      version < min: MAN_BELOW_FLOOR.
 *   8. fw <= running: MAN_NOT_NEWER.
 *   9. size > slotSize: MAN_TOO_BIG.
 * `out` is written only when the verdict is MAN_OK. Two overloads: the default uses the
 * compiled-in RELEASE_PUB_K1/K2; the other takes the two keys, for tests (Rootstock's TEST-key
 * vectors; keys_pub.h is not touched).
 *
 * Decision, size and the trailer: manifest size and sha256 describe EVERY byte the Pi serves,
 * the 512-byte signature trailer included (the vectors: size = len(decoded image_b64), sha256
 * over those bytes). Update.begin() is given that same total, and size <= slotSize is checked
 * on it. The box hashes what it downloads and compares before it asks Update to finish.
 * The image is taken to be signed by the key that verified the manifest, so the install hook is
 * told which of K1/K2 that was (1 or 2).
 *
 * THE ENGINE.
 *   otaStart(settings, body, sig, running, nowEpoch, nowMs, ...) -> OtaStart. Checks in order:
 *   ota_enabled (0: nothing is looked at, nothing is downloaded), a job already running,
 *   the failure backoff, manifestCheck, then the ota_bad record. otaStep(settings) does one
 *   slice of the download, as 1.6 did (3 KB chunks, 60 s budget a loop, 6 failed fetches in a
 *   row give up); at ota_enabled == 0 it drops the job (aborting a begun install) and says
 *   nothing: the version is not blamed.
 *
 *   ota_bad (NVS ps17/ota_bad, highest bad version, RAM copy as well in case the write fails).
 *   A version recorded bad (a rollback: the boot path calls otaMarkBad, Task 7; or the failure
 *   cap below) is never downloaded again while it is offered, nor anything lower; only a
 *   strictly higher version is taken. A manifest that fails its own signature never marks
 *   anything: its text is not trusted, so a forger could use it to lock a real release out.
 *
 *   FAILURE CAP, per version (NVS ps17/ota_fc = "<ver>,<n>", RAM copy as well). A failure that
 *   could be the version's own, or the install's, is counted against the version offered:
 *       sig 1 (the image signature is wrong: certain), sha 2, end 2, begin 3, write 3.
 *   n counts every such failure of that version, whichever stage; at the stage's cap the version
 *   is recorded bad. Below the cap the failure arms the backoff and the same version is tried
 *   again. 1.6 marked sha/sig bad at once and begin/write/end never; a one-off bad copy or a
 *   flaky partition should not lock a release out, and a version that keeps failing must not be
 *   downloaded forever. The count is cleared by a successful install, and when a different
 *   version is offered (a re-offer of the same version keeps it). fetch (HTTP/link) and chunk (a
 *   reply that does not decode to the length asked) failures are the network's, never counted
 *   and never marked bad. If the NVS write of the count fails the RAM copy still counts, so the
 *   cap holds for this boot.
 *
 *   Every failure arms a backoff (below the cap, and for fetch/chunk), RAM only (a reboot starts
 *   at the first rung): 15 min after the first failure, doubling each time, capped at 6 h; a
 *   successful install resets it. At most about 4 tries a day at the cap. The gate is
 *   wrap-safe: armed && (uint32_t)(nowMs - startMs) < durMs, never now >= deadline.
 *
 *   ota_state (sent in the next request body) is exactly one of: null, ok:<ver>,
 *   fail:<stage>:<ver>, rolled_back:<ver>; stage is fetch|sig|sha|begin|chunk|write|end.
 *   otaStateFormat builds them; otaReport holds the fail: string after a failed job.
 *
 *   On a successful Update end the job writes NVS man_seq (the manifest seq) and ver_floor (its
 *   min), both checked. If NVS refuses, the image is still installed, so it still returns 1; the
 *   caller sees otaFloorSaveFailed() and a replay of this manifest is then possible until the
 *   next successful save.
 */
#include "keys_pub.h"
#include "linkcore.h"
#include "settings.h"
#include "sigverify.h"

#ifndef HW_ID
#define HW_ID "phytoplex-a-wroom32d"
#endif

/* What the sketch gives it (ota_glue.h for the install ones on the board; the test fakes all).
   otaInstallBegin returns false when the verifier cannot be installed or Update.begin refuses;
   the engine then calls otaInstallAbort, so a half-set-up Update is always torn down. */
int  otaFetch(const String &path, String &out);        // signed GET; HTTP status, or <= 0 for no reply
bool otaInstallBegin(size_t size, int key);            // size incl. trailer; key 1 = K1, 2 = K2
bool otaInstallWrite(const uint8_t *p, size_t n);
bool otaInstallEnd();                                  // finished, signature checked, set to boot next
bool otaInstallSigBad();                               // after a failed End: was it the image signature?
void otaInstallAbort();

static const long OTA_CHUNK = 3072;                    // 4096 characters of base64
static const unsigned long OTA_BUDGET_MS = 60UL * 1000UL;
static const int OTA_MAX_STRIKES = 6;                  // failed fetches in a row before giving up this boot
static const uint32_t OTA_BACKOFF_BASE_MS = 15UL * 60UL * 1000UL;
static const uint32_t OTA_BACKOFF_MAX_MS = 6UL * 3600UL * 1000UL;
static const size_t MANIFEST_BODY_MAX = 383;

/* ---------------------------------------------------------------- the manifest */

struct Manifest {
  char ver[16] = {0}, min[16] = {0}, hw[32] = {0};
  uint32_t size = 0, seq = 0, expires = 0;
  uint8_t sha[32] = {0};
};

enum ManVerdict { MAN_OK, MAN_BADSIG, MAN_EXPIRED, MAN_WRONG_HW, MAN_OLD_SEQ, MAN_BELOW_FLOOR, MAN_NOT_NEWER, MAN_TOO_BIG, MAN_PARSE };

namespace ota_detail {
inline bool u32(const char *body, const char *key, uint32_t &out) {
  char b[24];
  long long v;
  if (!kvGet(body, key, b, sizeof b) || !settingsInt(b, v) || v < 1 || v > 0xFFFFFFFFLL) return false;
  out = (uint32_t)v;
  return true;
}
}  // namespace ota_detail

/* The smallest manifest size taken: an app binary plus the 512-byte trailer. A test seam, as
   nothing on the board changes it (Rootstock's vectors serve 25-byte stand-ins). */
static uint32_t otaMinImage = 513;

/* Strict parse. All seven values are needed: fw and min are versions; size (at least otaMinImage),
   seq, exp are plain decimals 1..2^32-1; sha256 is 64 lower-case hex; hw is 1..31 characters.
   A duplicate key or a segment without '=' is refused. Unknown keys (v and sha among them) are
   ignored (they are signed). One trailing ';' is tolerated. `out` is written only on success. */
inline bool manifestParseBody(const char *body, Manifest &out) {
  using namespace ota_detail;
  if (!body || strlen(body) > MANIFEST_BODY_MAX || !kvWellFormed(body)) return false;
  Manifest m;
  char t[80];
  if (!kvGet(body, "fw", m.ver, sizeof m.ver) || !isVersion(String(m.ver))) return false;
  if (!kvGet(body, "min", m.min, sizeof m.min) || !isVersion(String(m.min))) return false;
  if (!kvGet(body, "hw", m.hw, sizeof m.hw) || !m.hw[0]) return false;
  if (!kvGet(body, "sha256", t, sizeof t) || !isHex(String(t), 64)) return false;
  for (int i = 0; i < 32; i++) m.sha[i] = (uint8_t)(sigHexVal(t[2 * i]) << 4 | sigHexVal(t[2 * i + 1]));
  if (!u32(body, "size", m.size) || !u32(body, "seq", m.seq) || !u32(body, "exp", m.expires)) return false;
  if (m.size < otaMinImage) return false;
  out = m;
  return true;
}

/* As manifestCheck, and says which key verified it (1 or 2) in *key. */
inline ManVerdict manifestCheckKey(const char *body, const char *sig, const char *running, uint32_t seqFloor,
                                   const char *verFloor, uint32_t nowEpoch, size_t slotSize, Manifest &out,
                                   const uint8_t *pubA, const uint8_t *pubB, int *key) {
  if (!body || !sig) return MAN_BADSIG;
  size_t n = strlen(body);
  if (n > MANIFEST_BODY_MAX) return MAN_PARSE;
  int k = 0;
  if (pubA && ecdsaP256Verify(pubA, (const uint8_t *)body, n, sig)) k = 1;
  else if (pubB && ecdsaP256Verify(pubB, (const uint8_t *)body, n, sig)) k = 2;
  if (!k) return MAN_BADSIG;
  Manifest m;
  if (!manifestParseBody(body, m)) return MAN_PARSE;
  if (strcmp(m.hw, HW_ID) != 0) return MAN_WRONG_HW;
  if (nowEpoch == 0 || nowEpoch > m.expires) return MAN_EXPIRED;
  if (m.seq <= seqFloor) return MAN_OLD_SEQ;
  if (verFloor && *verFloor && versionCmp(m.ver, verFloor) < 0) return MAN_BELOW_FLOOR;
  if (versionCmp(running, m.min) < 0) return MAN_BELOW_FLOOR;
  if (versionCmp(m.ver, running) <= 0) return MAN_NOT_NEWER;
  if ((size_t)m.size > slotSize) return MAN_TOO_BIG;
  out = m;
  if (key) *key = k;
  return MAN_OK;
}

inline ManVerdict manifestCheck(const char *body, const char *sig, const char *running, uint32_t seqFloor,
                                const char *verFloor, uint32_t nowEpoch, size_t slotSize, Manifest &out,
                                const uint8_t *pubA, const uint8_t *pubB) {
  return manifestCheckKey(body, sig, running, seqFloor, verFloor, nowEpoch, slotSize, out, pubA, pubB, nullptr);
}

inline ManVerdict manifestCheck(const char *body, const char *sig, const char *running, uint32_t seqFloor,
                                const char *verFloor, uint32_t nowEpoch, size_t slotSize, Manifest &out) {
  return manifestCheckKey(body, sig, running, seqFloor, verFloor, nowEpoch, slotSize, out, RELEASE_PUB_K1,
                          RELEASE_PUB_K2, nullptr);
}

/* ---------------------------------------------------------------- ota_state strings */

enum OtaStateKind : uint8_t { OTA_ST_NONE, OTA_ST_OK, OTA_ST_FAIL, OTA_ST_ROLLED_BACK };
enum OtaStage : uint8_t { OTA_STG_FETCH, OTA_STG_SIG, OTA_STG_SHA, OTA_STG_BEGIN, OTA_STG_CHUNK, OTA_STG_WRITE, OTA_STG_END };

/* "null", "ok:<ver>", "fail:<stage>:<ver>" or "rolled_back:<ver>" into out. Returns the length,
   or 0 (out emptied) when it does not fit, ver is not a version, or the stage is unknown. */
inline size_t otaStateFormat(char *out, size_t cap, OtaStateKind kind, OtaStage stage, const char *ver) {
  static const char *const names[] = {"fetch", "sig", "sha", "begin", "chunk", "write", "end"};
  if (!out || cap == 0) return 0;
  out[0] = 0;
  if (kind == OTA_ST_NONE) {
    if (cap < 5) return 0;
    memcpy(out, "null", 5);
    return 4;
  }
  if (!ver || !isVersion(String(ver))) return 0;
  int n;
  switch (kind) {
    case OTA_ST_OK: n = snprintf(out, cap, "ok:%s", ver); break;
    case OTA_ST_ROLLED_BACK: n = snprintf(out, cap, "rolled_back:%s", ver); break;
    case OTA_ST_FAIL:
      if ((unsigned)stage > 6) return 0;
      n = snprintf(out, cap, "fail:%s:%s", names[stage], ver);
      break;
    default: return 0;
  }
  if (n < 0 || (size_t)n >= cap) { out[0] = 0; return 0; }
  return (size_t)n;
}

/* ---------------------------------------------------------------- NVS: floors and ota_bad */

static bool otaFloorFail = false;
static char otaBadRam[16] = "";

/* man_seq and ver_floor, as the last successful install left them (0 and "" if none). True when
   a man_seq is stored. */
inline bool otaFloors(uint32_t &seq, char *ver, size_t cap) {
  seq = 0;
  if (ver && cap) ver[0] = 0;
  Preferences p;
  if (!p.begin("ps17", true)) return false;
  bool have = p.isKey("man_seq");
  if (have) seq = p.getUInt("man_seq", 0);
  String v = p.getString("ver_floor", "");
  p.end();
  if (ver && cap && v.length() > 0 && v.length() < cap && isVersion(v)) { memcpy(ver, v.c_str(), v.length() + 1); }
  return have;
}

inline bool otaFloorSaveFailed() { return otaFloorFail; }

inline bool otaBadNvs(char out[16]) {
  out[0] = 0;
  Preferences p;
  if (!p.begin("ps17", true)) return false;
  String v = p.getString("ota_bad", "");
  p.end();
  if (v.length() == 0 || v.length() > 15 || !isVersion(v)) return false;
  memcpy(out, v.c_str(), v.length() + 1);
  return true;
}

/* The highest version recorded bad (NVS or this boot's RAM copy). False when none. */
inline bool otaBadVersion(char *out, size_t cap) {
  char nv[16];
  bool hn = otaBadNvs(nv), hr = otaBadRam[0] != 0;
  const char *best = hn && hr ? (versionCmp(nv, otaBadRam) >= 0 ? nv : otaBadRam) : hn ? nv : hr ? otaBadRam : nullptr;
  if (!out || !cap) return best != nullptr;
  out[0] = 0;
  if (!best || strlen(best) >= cap) return false;
  memcpy(out, best, strlen(best) + 1);
  return true;
}

/* Record `ver` as bad (for Task 7's rollback path, and the engine's sig/sha failures). The
   highest one is kept. False when ver is not a version or the NVS write failed (the RAM copy is
   updated either way, so this boot will not retry it). */
inline bool otaMarkBad(const char *ver) {
  if (!ver || !isVersion(String(ver))) return false;
  char nv[16];
  if (otaBadNvs(nv) && versionCmp(ver, nv) <= 0) return true;        // already covered on flash
  if (!otaBadRam[0] || versionCmp(ver, otaBadRam) > 0) { strncpy(otaBadRam, ver, 15); otaBadRam[15] = 0; }
  Preferences p;
  if (!p.begin("ps17", false)) return false;
  bool ok = p.putString("ota_bad", ver) != 0;
  p.end();
  return ok;
}

/* ---------------------------------------------------------------- failure count */

static char otaFcRamVer[16] = "";
static uint8_t otaFcRamN = 0;

/* "<ver>,<n>" from NVS ps17/ota_fc. False when absent or malformed. */
inline bool otaFcNvs(char ver[16], uint8_t &n) {
  ver[0] = 0;
  n = 0;
  Preferences p;
  if (!p.begin("ps17", true)) return false;
  String v = p.getString("ota_fc", "");
  p.end();
  int c = v.indexOf(',');
  if (c <= 0 || c > 15 || (int)v.length() - c - 1 < 1 || (int)v.length() - c - 1 > 3) return false;
  String ver_s = v.substring(0, c), num = v.substring(c + 1);
  long long k;
  if (!isVersion(ver_s) || !settingsInt(num.c_str(), k) || k < 1 || k > 250) return false;
  memcpy(ver, ver_s.c_str(), ver_s.length() + 1);
  n = (uint8_t)k;
  return true;
}

/* Failures counted so far against `ver`: the larger of the NVS count and this boot's RAM count. */
inline uint8_t otaFailCount(const char *ver) {
  uint8_t best = 0, n;
  char nv[16];
  if (otaFcNvs(nv, n) && !strcmp(nv, ver)) best = n;
  if (otaFcRamN && !strcmp(otaFcRamVer, ver) && otaFcRamN > best) best = otaFcRamN;
  return best;
}

/* One more failure for `ver` (a different version's count is dropped first). Returns the new
   count. The RAM copy is kept whether or not the NVS write works. */
inline uint8_t otaFailBump(const char *ver) {
  uint8_t n = otaFailCount(ver);
  if (n < 250) n++;
  strncpy(otaFcRamVer, ver, 15);
  otaFcRamVer[15] = 0;
  otaFcRamN = n;
  char v[24];
  snprintf(v, sizeof v, "%s,%u", ver, (unsigned)n);
  Preferences p;
  if (p.begin("ps17", false)) {
    p.putString("ota_fc", v);
    p.end();
  }
  return n;
}

/* Forget the count (an install worked, or another version is on offer). */
inline void otaFailClear() {
  otaFcRamVer[0] = 0;
  otaFcRamN = 0;
  char nv[16];
  uint8_t n;
  if (!otaFcNvs(nv, n)) {
    Preferences q;
    if (!q.begin("ps17", true)) return;                      // nothing in the namespace: nothing to clear
    bool has = q.isKey("ota_fc");
    q.end();
    if (!has) return;
  }
  Preferences p;
  if (p.begin("ps17", false)) {
    p.remove("ota_fc");
    p.end();
  }
}

/* ---------------------------------------------------------------- backoff */

struct OtaBackoff {
  bool armed = false;
  uint32_t startMs = 0, durMs = 0;
  uint8_t level = 0;
};
static OtaBackoff otaBo;

inline void otaBackoffArm() {
  uint32_t d = OTA_BACKOFF_BASE_MS;
  for (uint8_t i = 0; i < otaBo.level && d < OTA_BACKOFF_MAX_MS; i++) d *= 2;
  if (d > OTA_BACKOFF_MAX_MS) d = OTA_BACKOFF_MAX_MS;
  if (otaBo.level < 250) otaBo.level++;
  otaBo.armed = true;
  otaBo.startMs = (uint32_t)millis();
  otaBo.durMs = d;
}
inline bool otaBackoffActive(uint32_t nowMs) { return otaBo.armed && (uint32_t)(nowMs - otaBo.startMs) < otaBo.durMs; }
/* The wait now in force, ms (0 when none). */
inline uint32_t otaBackoffMs() { return otaBo.armed ? otaBo.durMs : 0; }

/* ---------------------------------------------------------------- the job */

struct OtaJob {
  bool active = false;
  bool begun = false;
  Manifest man;
  int key = 1;
  long size = 0;
  long off = 0;
  int strikes = 0;
  Sha256 hash;
};
static OtaJob otaJob;
static String otaReport;          // for the next reading: "fail:sha:1.7.1" etc.; empty when nothing to say

enum OtaStart { OTA_START_OK, OTA_START_DISABLED, OTA_START_BUSY, OTA_START_BACKOFF, OTA_START_REFUSED, OTA_START_BAD };

/* RAM state back to a fresh boot (NVS untouched). Tests, and nothing else, call this. */
inline void otaReset() {
  otaJob = OtaJob();
  otaReport = String();
  otaBo = OtaBackoff();
  otaBadRam[0] = 0;
  otaFcRamVer[0] = 0;
  otaFcRamN = 0;
  otaFloorFail = false;
}
/* Drops a job, keeps the backoff. Tests. */
inline void otaDropJob() { otaJob = OtaJob(); }

inline OtaStart otaStartWith(const BoxSettings &st, const char *body, const char *sig, const char *running,
                             uint32_t nowEpoch, uint32_t nowMs, size_t slotSize, const uint8_t *pubA,
                             const uint8_t *pubB, ManVerdict *mv = nullptr) {
  if (!st.ota_enabled) return OTA_START_DISABLED;
  if (otaJob.active) return OTA_START_BUSY;
  if (otaBackoffActive(nowMs)) return OTA_START_BACKOFF;
  uint32_t seqFloor;
  char verFloor[16];
  otaFloors(seqFloor, verFloor, sizeof verFloor);
  Manifest m;
  int key = 0;
  ManVerdict v = manifestCheckKey(body, sig, running, seqFloor, verFloor, nowEpoch, slotSize, m, pubA, pubB, &key);
  if (mv) *mv = v;
  if (v != MAN_OK) return OTA_START_REFUSED;
  char bad[16];
  if (otaBadVersion(bad, sizeof bad) && versionCmp(m.ver, bad) <= 0) return OTA_START_BAD;
  char fcv[16];
  uint8_t fcn;
  if (otaFcRamVer[0] && strcmp(otaFcRamVer, m.ver)) otaFailClear();           // another version: start from none
  else if (otaFcNvs(fcv, fcn) && strcmp(fcv, m.ver)) otaFailClear();
  otaJob = OtaJob();
  otaJob.active = true;
  otaJob.man = m;
  otaJob.key = key;
  otaJob.size = (long)m.size;
  Serial.printf("[ota] %s offered, %lu bytes: downloading between readings\n", m.ver, (unsigned long)m.size);
  return OTA_START_OK;
}

inline OtaStart otaStart(const BoxSettings &st, const char *body, const char *sig, const char *running,
                         uint32_t nowEpoch, uint32_t nowMs, ManVerdict *mv = nullptr) {
  return otaStartWith(st, body, sig, running, nowEpoch, nowMs, (size_t)OTA_SLOT_BYTES, RELEASE_PUB_K1,
                      RELEASE_PUB_K2, mv);
}

/* The most failures of the version offered, at this stage, before it is recorded bad. 0: never
   (the network's failures). */
inline uint8_t otaFailCap(OtaStage stage) {
  switch (stage) {
    case OTA_STG_SIG: return 1;
    case OTA_STG_SHA: return 2;
    case OTA_STG_END: return 2;
    case OTA_STG_BEGIN: return 3;
    case OTA_STG_WRITE: return 3;
    default: return 0;
  }
}

/* Failed: tell the Pi (otaReport), always tear down the Update (begin may have half set it up),
   then count it against the version: at the stage's cap the version is recorded bad, otherwise
   (and for fetch/chunk) the backoff is armed. */
inline int otaFail(OtaStage stage) {
  otaInstallAbort();
  char buf[48];
  if (otaStateFormat(buf, sizeof buf, OTA_ST_FAIL, stage, otaJob.man.ver)) otaReport = String(buf);
  Serial.printf("[ota] %s\n", buf);
  uint8_t cap = otaFailCap(stage);
  if (cap && otaFailBump(otaJob.man.ver) >= cap) otaMarkBad(otaJob.man.ver);
  else otaBackoffArm();
  otaJob.active = false;
  otaJob.begun = false;
  return -1;
}

/* Percent fetched, for the readings while it runs. -1 when idle. */
inline int otaPercent() {
  if (!otaJob.active || otaJob.size <= 0) return -1;
  return (int)(otaJob.off * 100 / otaJob.size);
}

/* One slice of work. 0: idle or still going; 1: installed, reboot now; -1: given up (otaReport
   says why). Switched off (ota_enabled 0) mid-job: the job is dropped quietly, returns 0. */
inline int otaStep(const BoxSettings &st, unsigned long budgetMs = OTA_BUDGET_MS) {
  if (!otaJob.active) return 0;
  if (!st.ota_enabled) {
    if (otaJob.begun) otaInstallAbort();
    otaJob = OtaJob();
    Serial.println("[ota] switched off: download dropped");
    return 0;
  }
  if (!otaJob.begun) {
    if (!otaInstallBegin((size_t)otaJob.size, otaJob.key)) return otaFail(OTA_STG_BEGIN);
    otaJob.begun = true;
  }
  uint32_t start = (uint32_t)millis();
  static uint8_t bin[OTA_CHUNK];
  while (otaJob.off < otaJob.size && (uint32_t)((uint32_t)millis() - start) < (uint32_t)budgetMs) {
    long len = otaJob.size - otaJob.off < OTA_CHUNK ? otaJob.size - otaJob.off : OTA_CHUNK;
    String b64;
    int code = otaFetch(chunkPath(String(otaJob.man.ver), otaJob.off, len), b64);
    long got = code == 200 ? b64decode(b64.c_str(), b64.length(), bin, sizeof(bin)) : -1;
    if (got != len) {
      if (++otaJob.strikes >= OTA_MAX_STRIKES) return otaFail(code == 200 ? OTA_STG_CHUNK : OTA_STG_FETCH);
      return 0;                               // try again next loop
    }
    otaJob.strikes = 0;
    otaJob.hash.update(bin, (size_t)len);
    if (!otaInstallWrite(bin, (size_t)len)) return otaFail(OTA_STG_WRITE);
    otaJob.off += len;
  }
  if (otaJob.off < otaJob.size) return 0;
  char hex[65], want[65];
  otaJob.hash.hex(hex);
  for (int i = 0; i < 32; i++) snprintf(want + 2 * i, 3, "%02x", otaJob.man.sha[i]);
  if (!ctEqual(String(hex), String(want))) return otaFail(OTA_STG_SHA);
  if (!otaInstallEnd()) {
    bool sigBad = otaInstallSigBad();
    return otaFail(sigBad ? OTA_STG_SIG : OTA_STG_END);
  }
  otaJob.active = false;
  otaBo = OtaBackoff();
  otaFailClear();
  Preferences p;
  bool ok = p.begin("ps17", false) && p.putUInt("man_seq", otaJob.man.seq) != 0 &&
            p.putString("ver_floor", otaJob.man.min) != 0;
  p.end();
  otaFloorFail = !ok;
  if (!ok) Serial.println("[ota] installed, but NVS refused man_seq/ver_floor: replay floor not saved");
  Serial.printf("[ota] %s checked and installed: rebooting into it on trial\n", otaJob.man.ver);
  return 1;
}
