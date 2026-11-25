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
 *   A version that fails at "sig" (the image signature, at Update end), "sha" (hash mismatch) or
 *   a rollback (the boot path calls otaMarkBad, Task 7) is never downloaded again while it is
 *   offered, nor anything lower; only a strictly higher version is taken. A manifest that fails
 *   its own signature never marks anything: its text is not trusted, so a forger could use it
 *   to lock a real release out.
 *
 *   Transient failures, fetch (HTTP/link), chunk (a reply that does not decode to the length
 *   asked), and also begin/write/end (flash trouble; 1.6 marked these bad, but a version is not
 *   at fault for a worn partition), are NOT marked bad. They arm a backoff, RAM only (a reboot
 *   starts at the first rung): 15 min after the first failure, doubling each time, capped at
 *   6 h; a successful install resets it. At most about 4 tries a day at the cap. The gate is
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

/* What the sketch gives it (ota_glue.h for the install ones on the board; the test fakes all). */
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
inline bool keyPresent(const char *body, const char *key) {
  size_t kl = strlen(key);
  for (const char *s = body; *s;) {
    const char *e = s;
    while (*e && *e != ';') e++;
    if ((size_t)(e - s) > kl && s[kl] == '=' && !memcmp(s, key, kl)) return true;
    s = *e ? e + 1 : e;
  }
  return false;
}
/* A value known by two names (the plan: v, sha; Rootstock: fw, sha256). Exactly one may be present. */
inline bool pick(const char *body, const char *a, const char *b, char *out, size_t cap) {
  bool pa = keyPresent(body, a), pb = keyPresent(body, b);
  if (pa == pb) return false;
  return kvGet(body, pa ? a : b, out, cap);
}
inline bool u32(const char *body, const char *key, uint32_t &out) {
  char b[24];
  long long v;
  if (!kvGet(body, key, b, sizeof b) || !settingsInt(b, v) || v < 1 || v > 0xFFFFFFFFLL) return false;
  out = (uint32_t)v;
  return true;
}
}  // namespace ota_detail

/* Strict parse. All seven values are needed: fw (or v) and min are versions; size, seq, exp are
   plain decimals 1..2^32-1; sha256 (or sha) is 64 lower-case hex; hw is 1..31 characters.
   A duplicate key, a segment without '=', both names of one value: refused. Unknown keys are
   ignored (they are signed). One trailing ';' is tolerated. `out` is written only on success. */
inline bool manifestParseBody(const char *body, Manifest &out) {
  using namespace ota_detail;
  if (!body || strlen(body) > MANIFEST_BODY_MAX || !kvWellFormed(body)) return false;
  Manifest m;
  char t[80];
  if (!pick(body, "fw", "v", m.ver, sizeof m.ver) || !isVersion(String(m.ver))) return false;
  if (!kvGet(body, "min", m.min, sizeof m.min) || !isVersion(String(m.min))) return false;
  if (!kvGet(body, "hw", m.hw, sizeof m.hw) || !m.hw[0]) return false;
  if (!pick(body, "sha256", "sha", t, sizeof t) || !isHex(String(t), 64)) return false;
  for (int i = 0; i < 32; i++) m.sha[i] = (uint8_t)(sigHexVal(t[2 * i]) << 4 | sigHexVal(t[2 * i + 1]));
  if (!u32(body, "size", m.size) || !u32(body, "seq", m.seq) || !u32(body, "exp", m.expires)) return false;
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

/* Failed: tell the Pi (otaReport), then either blame the version (sig, sha) or wait (backoff). */
inline int otaFail(OtaStage stage, bool blameVersion) {
  if (otaJob.begun) otaInstallAbort();
  char buf[48];
  if (otaStateFormat(buf, sizeof buf, OTA_ST_FAIL, stage, otaJob.man.ver)) otaReport = String(buf);
  Serial.printf("[ota] %s\n", buf);
  if (blameVersion) otaMarkBad(otaJob.man.ver);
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
    if (!otaInstallBegin((size_t)otaJob.size, otaJob.key)) return otaFail(OTA_STG_BEGIN, false);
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
      if (++otaJob.strikes >= OTA_MAX_STRIKES) return otaFail(code == 200 ? OTA_STG_CHUNK : OTA_STG_FETCH, false);
      return 0;                               // try again next loop
    }
    otaJob.strikes = 0;
    otaJob.hash.update(bin, (size_t)len);
    if (!otaInstallWrite(bin, (size_t)len)) return otaFail(OTA_STG_WRITE, false);
    otaJob.off += len;
  }
  if (otaJob.off < otaJob.size) return 0;
  char hex[65], want[65];
  otaJob.hash.hex(hex);
  for (int i = 0; i < 32; i++) snprintf(want + 2 * i, 3, "%02x", otaJob.man.sha[i]);
  if (!ctEqual(String(hex), String(want))) return otaFail(OTA_STG_SHA, true);
  if (!otaInstallEnd()) {
    bool sigBad = otaInstallSigBad();
    return otaFail(sigBad ? OTA_STG_SIG : OTA_STG_END, sigBad);
  }
  otaJob.active = false;
  otaBo = OtaBackoff();
  Preferences p;
  bool ok = p.begin("ps17", false) && p.putUInt("man_seq", otaJob.man.seq) != 0 &&
            p.putString("ver_floor", otaJob.man.min) != 0;
  p.end();
  otaFloorFail = !ok;
  if (!ok) Serial.println("[ota] installed, but NVS refused man_seq/ver_floor: replay floor not saved");
  Serial.printf("[ota] %s checked and installed: rebooting into it on trial\n", otaJob.man.ver);
  return 1;
}
