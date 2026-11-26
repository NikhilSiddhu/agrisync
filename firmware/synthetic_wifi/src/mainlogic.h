#pragma once
/*
 * The pure decisions behind main.cpp (Task 13). No Arduino, no RTOS: main.cpp
 * owns the pins, tasks and RTC_NOINIT placement, and asks these functions.
 *
 *   Loads            camera (Board B, PIN_CAM_EN) and modem are never powered together (G3)
 *   Deadline         wrap-safe periodic timers: (uint32_t)(now - last) >= period, plus armed (G1)
 *   BrownoutRtc/BootGate  the modem waits at boot until the battery is above the shedding
 *                    floor; after a brownout floor + 0.4 V; two brownouts within an hour
 *                    hold the modem off 60 min (G4)
 *   HeartbeatRtc     up_s of this boot kept in RTC_NOINIT with magic + CRC, so the next
 *                    boot knows how long the last one ran (crash guard, brownout window)
 *   commsNextDelayMs upload pacing and failure backoff (never a tight loop)
 *   otaWindowOpen    updates only 09:00-16:00 IST, battery >= 12.4 V, queue < 100
 *   provSeqSeed      PROV_SEQ0 seeds the seq counter only on a box with no stored seq_hi
 *   resetStringValid the reset-reason contract strings
 *   mlGetPath        the signed GET path: &device=<id> appended last, inside the signed bytes
 *   mlPhotoQuery     the photo POST query; mlGetRetry: one retry after a dated 401
 *   mlLinkVerdict    what an HTTP result says about the link (trialLinkUp feed)
 *   mlPhotoCharge    charge a photo's local try before its POST (set aside after 3)
 *   mlPhotoSettle    a photo POST's result: delete, keep, or set aside; refunds uncounted tries
 *                    (10 Pi 5xx counted only while the readings are acked)
 *   mlMarkCarried    the seq that carries a crash report / ota_state, set only after its append
 *   mlOkPend*        ok:<ver> kept in NVS (ps17/okpend) until acked; templated on Preferences so
 *                    this header still needs no Arduino
 */
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdio>

// ------------------------------------------------------------------ CRC32
inline uint32_t mlCrc32(const void *data, size_t n) {
  const uint8_t *p = static_cast<const uint8_t *>(data);
  uint32_t c = 0xFFFFFFFFu;
  while (n--) {
    c ^= *p++;
    for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
  }
  return ~c;
}

// ------------------------------------------------------------------ Loads (G3)
struct Loads {
  bool cam = false;
  bool modem = false;
};
// The one decision (plan.md G3): never both.
inline bool loadsAllowed(bool cam, bool modem) { return !(cam && modem); }
inline bool loadsCamOn(Loads &l) { if (!loadsAllowed(true, l.modem)) return false; l.cam = true; return true; }
inline void loadsCamOff(Loads &l) { l.cam = false; }
inline bool loadsModemOn(Loads &l) { if (!loadsAllowed(l.cam, true)) return false; l.modem = true; return true; }
inline void loadsModemOff(Loads &l) { l.modem = false; }

// ------------------------------------------------------------------ Deadline (G1)
struct Deadline {
  uint32_t last = 0;
  bool armed = false;
};
inline bool deadlineDue(const Deadline &d, uint32_t now, uint32_t period) {
  return !d.armed || (uint32_t)(now - d.last) >= period;
}
inline void deadlineMark(Deadline &d, uint32_t now) { d.last = now; d.armed = true; }

// ------------------------------------------------------------------ boot gate (G4)
static const uint32_t ML_BROWNOUT_MAGIC = 0xB0A7C0DEu;
static const uint32_t ML_BROWNOUT_WINDOW_S = 3600;
static const uint16_t ML_BROWNOUT_LIFT_MV = 400;
static const uint32_t ML_BROWNOUT_HOLD_MS = 60u * 60u * 1000u;
static const uint32_t ML_UNKNOWN_MS = 6u * 3600u * 1000u;   // == POWER_UNKNOWN_LIMIT_MS

struct BrownoutRtc {          // lives in RTC_NOINIT
  uint32_t magic;
  uint32_t count;             // brownouts in the current window
  uint32_t ageS;              // seconds since the first of them (summed over boots)
  uint32_t crc;
};
inline void brownoutSeal(BrownoutRtc &r) { r.magic = ML_BROWNOUT_MAGIC; r.crc = mlCrc32(&r, offsetof(BrownoutRtc, crc)); }
inline bool brownoutValid(const BrownoutRtc &r) {
  return r.magic == ML_BROWNOUT_MAGIC && r.crc == mlCrc32(&r, offsetof(BrownoutRtc, crc));
}

struct BootGate {
  uint16_t gateMv = 0;        // the resting battery must be above this
  uint32_t holdMs = 0;        // and the boot at least this old
  bool open = false;          // latched once both hold
};

// At boot. prevBootUpS: how long the previous boot ran (the heartbeat; 0 if unknown).
// floorMv: the power-state-3 threshold (the shedding floor).
inline BootGate bootGateBegin(BrownoutRtc &r, bool isBrownout, uint32_t prevBootUpS, uint16_t floorMv) {
  if (!brownoutValid(r)) { r.count = 0; r.ageS = 0; }
  if (r.count) {
    uint64_t a = (uint64_t)r.ageS + prevBootUpS;
    r.ageS = a > UINT32_MAX ? UINT32_MAX : (uint32_t)a;
    if (r.ageS >= ML_BROWNOUT_WINDOW_S) { r.count = 0; r.ageS = 0; }
  }
  if (isBrownout) {
    if (r.count == 0) r.ageS = 0;
    if (r.count < 255) r.count++;
  }
  brownoutSeal(r);
  BootGate g;
  g.gateMv = (uint16_t)(floorMv + (isBrownout ? ML_BROWNOUT_LIFT_MV : 0));
  g.holdMs = r.count >= 2 ? ML_BROWNOUT_HOLD_MS : 0;
  return g;
}

// While running: clears the brownout count once the hour has passed.
inline void brownoutTick(BrownoutRtc &r, uint32_t upS) {
  if (!brownoutValid(r) || r.count == 0) return;
  if ((uint64_t)r.ageS + upS >= ML_BROWNOUT_WINDOW_S) { r.count = 0; r.ageS = 0; brownoutSeal(r); }
}

// restMv: the resting battery (0 = unknown); unknownMs: how long it has been unknown.
inline bool bootGateOpen(BootGate &g, uint16_t restMv, uint32_t sinceBootMs, uint32_t unknownMs) {
  if (g.open) return true;
  if (sinceBootMs < g.holdMs) return false;
  if ((restMv != 0 && restMv > g.gateMv) || (restMv == 0 && unknownMs >= ML_UNKNOWN_MS)) g.open = true;
  return g.open;
}

// ------------------------------------------------------------------ heartbeat
static const uint32_t ML_HB_MAGIC = 0x48B7EA75u;
struct HeartbeatRtc {         // lives in RTC_NOINIT
  uint32_t magic;
  uint32_t upS;
  uint32_t crc;
};
inline void hbWrite(HeartbeatRtc &h, uint32_t upS) {
  h.magic = ML_HB_MAGIC;
  h.upS = upS;
  h.crc = mlCrc32(&h, offsetof(HeartbeatRtc, crc));
}
// The up_s last written, or 0 when the record is not valid (power-on garbage).
inline uint32_t hbRead(const HeartbeatRtc &h) {
  if (h.magic != ML_HB_MAGIC || h.crc != mlCrc32(&h, offsetof(HeartbeatRtc, crc))) return 0;
  return h.upS;
}

// ------------------------------------------------------------------ pacing
// sentOk: the last batch was acked. moreQueued: records are still waiting.
// failStreak: failed cycles in a row (EBIG, unparsed or empty reply, transport, 5xx).
inline uint32_t commsNextDelayMs(bool sentOk, bool moreQueued, uint32_t uploadS, uint32_t failStreak) {
  const uint32_t minMs = 30000;
  uint32_t upMs = uploadS * 1000u;
  if (upMs < minMs) upMs = minMs;
  if (sentOk) return moreQueued ? 5000 : upMs;
  uint32_t sh = failStreak ? failStreak - 1 : 0;
  if (sh > 5) sh = 5;
  uint32_t d = 60000u << sh;
  if (d > upMs) d = upMs;
  return d < minMs ? minMs : d;
}

inline bool restartAllowed(bool trialActive) { return !trialActive; }

// commsCycle's gates. The trial ticks first, before either gate: restartAllowed holds every restart
// during a trial, so a trial image whose comms are never wanted, or whose modem never comes up, must
// still reach its 4 h cap and roll back (unproven) here, or only a cable could recover the box.
// H: trialTick(ms), want(), modemOn(), modemDown() (notes the link down), modemUp().
enum CommsGate : uint8_t { CG_OFF, CG_NO_MODEM, CG_GO };
template <class H> CommsGate mlCommsGate(H &h, uint32_t nowMs) {
  h.trialTick(nowMs);
  if (!h.want()) {
    if (h.modemOn()) h.modemDown();
    return CG_OFF;
  }
  if (!h.modemOn() && !h.modemUp()) return CG_NO_MODEM;
  return CG_GO;
}

// The fs lock waiter keeps checking in while it waits, but not forever: a holder
// stuck for 10 min is a real hang the watchdog should see.
inline bool fsWaitFeed(uint32_t waitedMs) { return waitedMs < 10u * 60u * 1000u; }

inline bool otaWindowOpen(int64_t nowEpoch, bool synced, uint16_t battMv, uint32_t qUnacked) {
  if (!synced || nowEpoch <= 1700000000) return false;
  int64_t local = nowEpoch + 19800;          // IST, UTC+05:30
  int hour = (int)((local % 86400) / 3600);
  return hour >= 9 && hour < 16 && battMv >= 12400 && qUnacked < 100;
}

// The battery reading is unknown: no resting value, none ever accepted, or the
// last accepted one is 6 h old.
inline bool powerUnknown(uint16_t restMv, bool armed, uint32_t lastValidMs, uint32_t nowMs) {
  return restMv == 0 || !armed || (uint32_t)(nowMs - lastValidMs) >= ML_UNKNOWN_MS;
}

inline uint32_t provSeqSeed(bool haveStored, uint32_t stored, uint32_t prov) {
  return haveStored ? stored : prov;
}

inline bool resetStringValid(const char *s) {
  static const char *const ok[] = {"poweron", "brownout", "panic", "watchdog", "software",
                                   "deepsleep", "external", "other", "ota"};
  if (!s) return false;
  for (const char *o : ok) if (!strcmp(s, o)) return true;
  return false;
}

// ------------------------------------------------------------------ the 1.7 link
// Error codes match modemctl.h (main.cpp static_asserts them): nothing was sent.
static const int ML_ELONG = -7;
static const int ML_EARG = -10;
static const int ML_ETOOBIG = -3;

// A device id goes into URLs raw, so only [A-Za-z0-9_-], 1..64 characters.
inline bool mlDeviceIdOk(const char *id) {
  if (!id || !*id) return false;
  size_t n = 0;
  for (const char *p = id; *p; p++, n++) {
    char c = *p;
    bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    if (!ok || n >= 64) return false;
  }
  return true;
}

inline bool mlQuerySafe(const char *s, bool allowSep) {
  for (const char *p = s; *p; p++) {
    char c = *p;
    bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
              c == '-' || c == '.' || (allowSep && (c == '=' || c == '&'));
    if (!ok) return false;
  }
  return true;
}

// Every 1.7 GET: base ("/path" or "/path?q") + "&device=<id>" LAST, inside the signed
// path_and_query. The Pi verifies these exact bytes, so build once and sign/send the same.
// Returns the length, ML_EARG (bad path or device id) or ML_ELONG (does not fit); out "" on error.
inline int mlGetPath(const char *base, const char *deviceId, char *out, size_t cap) {
  if (out && cap) out[0] = 0;
  if (!out || !cap || !base || base[0] != '/' || !mlDeviceIdOk(deviceId)) return ML_EARG;
  const char *sep = strchr(base, '?') ? "&" : "?";
  size_t need = strlen(base) + 1 + 7 + strlen(deviceId);   // sep + "device=" + id
  if (need + 1 > cap) return ML_ELONG;
  strcpy(out, base);
  strcat(out, sep);
  strcat(out, "device=");
  strcat(out, deviceId);
  return (int)need;
}

// The photo query for postPhoto17: "device=<id>&name=<name>&enc=b64" then "&<meta>" (Board B's
// aec/agc/mean/tries/psram) when there is any. Same codes as mlGetPath.
inline int mlPhotoQuery(const char *deviceId, const char *name, const char *meta, char *out, size_t cap) {
  if (out && cap) out[0] = 0;
  if (!out || !cap || !mlDeviceIdOk(deviceId) || !name || !*name || !mlQuerySafe(name, false) ||
      (meta && !mlQuerySafe(meta, true)))
    return ML_EARG;
  bool hasMeta = meta && *meta;
  size_t need = 7 + strlen(deviceId) + 6 + strlen(name) + 8 + (hasMeta ? 1 + strlen(meta) : 0);
  if (need + 1 > cap) return ML_ELONG;
  snprintf(out, cap, "device=%s&name=%s&enc=b64%s%s", deviceId, name, hasMeta ? "&" : "", hasMeta ? meta : "");
  return (int)need;
}

// One GET, retried at most once, and only after a 401 that carried a Date (getSigned17 has
// adopted it, so the retry is signed with the Pi's clock).
template <class Get, class HadDate>
inline int mlGetRetry(Get get, HadDate hadDate) {
  int st = get();
  if (st == 401 && hadDate()) st = get();
  return st;
}

// For trialLinkUp: 1 an HTTP response came back (EBIG too), 0 a transport failure,
// -1 nothing was sent (EKEY -6, ETOOBIG -3, ELONG -7, ENOCLOCK -9, EARG -10).
inline int mlLinkVerdict(int status) {
  if (status == -6 || status == -3 || status == -7 || status == -9 || status == -10) return -1;
  if ((status >= 100 && status <= 599) || status == -8) return 1;
  return 0;
}

// After a 401 clock_skew the box drops to tq none and resends the same records signed with ts 0
// (vector clock-skew-401-then-ts0-accepted): every "tq" and "ts_src" becomes "none", every
// "sync_age_s" and "sampled_at" becomes null, all else byte-identical. Keys only: text inside
// strings is never touched. In place; returns the new length, or -1 (malformed, or the result
// would not fit cap including the NUL) with buf unchanged.
inline int mlDesyncBatch(char *buf, size_t len, size_t cap) {
  if (!buf || len >= cap) return -1;
  // Pass 1 finds the values; pass 2 slides the text to the end of buf and copies it forward,
  // so the write point never passes the read point (checked: the peak growth fits the slack).
  struct Edit { uint32_t at; uint16_t oldLen; uint16_t none; };   // none: "\"none\"", else null
  static const size_t MAXE = 4 * 32 + 8;               // 4 keys x the 32-record batch cap
  Edit ed[MAXE];
  size_t ne = 0;
  long grow = 0, peak = 0;
  bool inStr = false;
  size_t strStart = 0;
  for (size_t i = 0; i < len; i++) {
    char c = buf[i];
    if (inStr) {
      if (c == '\\') { i++; continue; }
      if (c != '"') continue;
      inStr = false;
      size_t keyLen = i - strStart - 1;
      const char *key = buf + strStart + 1;
      size_t j = i + 1;
      while (j < len && (buf[j] == ' ' || buf[j] == '\t' || buf[j] == '\n' || buf[j] == '\r')) j++;
      if (j >= len || buf[j] != ':') continue;          // a value string, not a key
      const char *rep = nullptr;
      if ((keyLen == 2 && !memcmp(key, "tq", 2)) || (keyLen == 6 && !memcmp(key, "ts_src", 6))) rep = "\"none\"";
      else if ((keyLen == 10 && !memcmp(key, "sync_age_s", 10)) || (keyLen == 10 && !memcmp(key, "sampled_at", 10))) rep = "null";
      if (!rep) continue;
      j++;
      while (j < len && (buf[j] == ' ' || buf[j] == '\t' || buf[j] == '\n' || buf[j] == '\r')) j++;
      if (j >= len) return -1;
      size_t v = j;
      if (buf[v] == '"') {
        size_t k = v + 1;
        while (k < len && buf[k] != '"') k += buf[k] == '\\' ? 2 : 1;
        if (k >= len) return -1;
        j = k + 1;
      } else {
        while (j < len && buf[j] != ',' && buf[j] != '}' && buf[j] != ']' && buf[j] != ' ' && buf[j] != '\n') j++;
        if (j == v) return -1;
      }
      if (ne >= MAXE || j - v > 0xFFFF) return -1;
      ed[ne++] = {(uint32_t)v, (uint16_t)(j - v), (uint16_t)(rep[0] == '"')};
      grow += (long)strlen(rep) - (long)(j - v);
      if (grow > peak) peak = grow;
      i = j - 1;
    } else if (c == '"') {
      inStr = true;
      strStart = i;
    }
  }
  if (inStr) return -1;
  long newLen = (long)len + grow;
  size_t slack = cap - 1 - len;
  if ((size_t)newLen + 1 > cap || (size_t)peak > slack) return -1;
  if (ne == 0) return (int)len;
  memmove(buf + slack, buf, len);
  size_t w = 0, r = 0;
  for (size_t e = 0; e < ne; e++) {
    size_t n = ed[e].at - r;
    memmove(buf + w, buf + slack + r, n);
    w += n;
    const char *rep = ed[e].none ? "\"none\"" : "null";
    size_t repLen = strlen(rep);
    memcpy(buf + w, rep, repLen);
    w += repLen;
    r = ed[e].at + ed[e].oldLen;
  }
  memmove(buf + w, buf + slack + r, len - r);
  buf[newLen] = 0;
  return (int)newLen;
}

// ------------------------------------------------------------------ carriers
// The first record that carries the pending crash / the ota_state string is the one whose ack
// clears it. Marked only once that record is in the queue (appended), and only if not already
// marked. otaSame: g_otaPub still holds the string this record carried (a change resets the mark).
// Named fields, not a row of bools, so the glue cannot swap them.
struct Carriers { uint32_t crashSeq = 0, otaSeq = 0; };
struct CarrierRecord {
  uint32_t seq = 0;
  bool appended = false, crash = false, ota = false, otaSame = false;
};
inline void mlMarkCarried(Carriers &c, const CarrierRecord &r) {
  if (!r.appended) return;
  if (r.crash && !c.crashSeq) c.crashSeq = r.seq;
  if (r.ota && r.otaSame && !c.otaSeq) c.otaSeq = r.seq;
}

// ------------------------------------------------------------------ ok:<ver>
// After a trial is confirmed, ok:<ver> is reported until a batch carrying it is acked. Like the
// trial's rolled_back and fail it waits in NVS, so a reboot before the ack still reports it.
static const char ML_OKPEND_KEY[] = "okpend";

template <class P> bool mlOkPendSave(P &p, const char *ver) {
  if (!ver || !*ver || !p.begin("ps17", false)) return false;
  bool ok = p.putString(ML_OKPEND_KEY, ver) == strlen(ver);
  p.end();
  return ok;
}

// False when nothing is stored or the write to drop it failed.
template <class P> bool mlOkPendClear(P &p) {
  if (!p.begin("ps17", true)) return true;               // empty namespace: nothing stored
  bool have = p.isKey(ML_OKPEND_KEY);
  p.end();
  if (!have) return true;
  if (!p.begin("ps17", false)) return false;
  bool ok = p.remove(ML_OKPEND_KEY);
  p.end();
  return ok;
}

// True when ok:<running> is still owed. An entry for another version (a rollback, a newer
// image) is stale and removed.
template <class P> bool mlOkPendLoad(P &p, const char *running) {
  if (!running || !p.begin("ps17", true)) return false;
  bool have = p.isKey(ML_OKPEND_KEY);
  bool same = have && strcmp(p.getString(ML_OKPEND_KEY).c_str(), running) == 0;
  p.end();
  if (have && !same) mlOkPendClear(p);
  return same;
}

// ------------------------------------------------------------------ photos
// What to do with a queued photo after one attempt (one slot). Only the Pi's answer is final:
// 200/201 sent, 400/413/507 refused for good. Each attempt is charged to the photo's local count
// before its POST (mlPhotoCharge; the caller persists it), so a body that crashes or browns the
// box out during the POST uses up its tries too. mlPhotoSettle then keeps the charge for a local
// failure (malloc, file read, query build: ML_EARG; the modem refusing the size: ML_ETOOBIG/
// ML_ELONG) and gives it back for anything else. After ML_PHOTO_TRIES charges the photo is set
// aside, before a further POST, so it cannot block the queue.
// A Pi 5xx counts against this photo only when a readings POST of the same upload cycle was acked
// (the link and the Pi are proven healthy, so the failure is the photo's); after
// ML_PHOTO_PI_TRIES of those it is set aside too. A whole-Pi outage acks no readings, so it never
// counts; nor does a transport or modem-side failure (no reply, 6xx/7xx), since the Pi never
// answered. 401, 404, 302 and the rest keep the photo without spending anything.
static const uint8_t ML_PHOTO_TRIES = 3;
static const uint8_t ML_PHOTO_PI_TRIES = 10;
enum PhotoNext : uint8_t { PHN_DELETE, PHN_KEEP, PHN_QUARANTINE };
struct PhotoTries { uint8_t local = 0, pi = 0; };            // kept in /photo/<name>.n as [local, pi]
struct PhotoTry { int status = 0; bool readingsAcked = false; };

inline bool mlPhotoLocalFail(int st) { return st == ML_EARG || st == ML_ELONG || st == ML_ETOOBIG; }
// The Pi itself answered 5xx.
inline bool mlPhotoPiFail(int st) { return st >= 500 && st <= 599; }

// Before the POST: QUARANTINE (no POST) once the local tries are used up, else charge one.
inline PhotoNext mlPhotoCharge(PhotoTries &n) {
  if (n.local >= ML_PHOTO_TRIES) return PHN_QUARANTINE;
  n.local++;
  return PHN_KEEP;
}

// After the POST, on the charged count.
inline PhotoNext mlPhotoSettle(const PhotoTry &t, PhotoTries &n) {
  const int st = t.status;
  if (mlPhotoLocalFail(st)) return n.local >= ML_PHOTO_TRIES ? PHN_QUARANTINE : PHN_KEEP;
  if (n.local) n.local--;
  if (st == 200 || st == 201 || st == 400 || st == 413 || st == 507) return PHN_DELETE;
  if (mlPhotoPiFail(st) && t.readingsAcked) {
    if (n.pi < 255) n.pi++;
    return n.pi >= ML_PHOTO_PI_TRIES ? PHN_QUARANTINE : PHN_KEEP;
  }
  return PHN_KEEP;
}

// One whole attempt with nothing persisted in between (host tests).
inline PhotoNext mlPhotoNext(const PhotoTry &t, PhotoTries &n) {
  PhotoNext c = mlPhotoCharge(n);
  return c == PHN_KEEP ? mlPhotoSettle(t, n) : c;
}

// One slot's attempt on the head photo, as main.cpp's photoService runs it. Called with the FS lock
// held (the caller picked the head under it); returns with it released. The charge is persisted
// before the POST (a body that takes the box down during its POST still uses a try); if that write
// fails there is no POST and the photo is set aside, since an unpersisted charge could let a
// crashing body POST forever. The POST runs unlocked. A failed refund write is ignored: the charge
// stands on disk. H: lock(), unlock(), tries(), putTries(t) -> bool, load() -> bool (meta, body,
// query; false = a local failure), post() -> status, settled(st, nx, after, acked) (log),
// finish(nx, t) (delete or set aside, and drop the .n).
template <class H> PhotoNext mlPhotoAttempt(H &h, bool readingsAcked) {
  PhotoTries charged = h.tries();
  if (mlPhotoCharge(charged) == PHN_QUARANTINE || !h.putTries(charged)) {
    h.finish(PHN_QUARANTINE, charged);
    h.unlock();
    return PHN_QUARANTINE;
  }
  bool loaded = h.load();
  h.unlock();
  PhotoTry pt;
  pt.status = loaded ? h.post() : ML_EARG;   // a local failure: the charge stands (mlPhotoSettle)
  pt.readingsAcked = readingsAcked;
  PhotoTries after = charged;
  PhotoNext nx = mlPhotoSettle(pt, after);
  h.settled(pt.status, nx, after, readingsAcked);
  h.lock();
  if (nx != PHN_KEEP) h.finish(nx, after);
  else if (after.local != charged.local || after.pi != charged.pi) h.putTries(after);
  h.unlock();
  return nx;
}

inline int mlPhotoTriesPack(const PhotoTries &n, uint8_t out[2]) {
  out[0] = n.local;
  out[1] = n.pi;
  return 2;
}
inline PhotoTries mlPhotoTriesUnpack(const uint8_t *b, size_t len) {
  PhotoTries n;
  if (b && len >= 1) n.local = b[0];
  if (b && len >= 2) n.pi = b[1];
  return n;
}

// ------------------------------------------------------------------ camera slot (camctl.h)
// camDue is polled every minute: its window is +-5 min and interval_s can reach 1800 s.
static const uint32_t ML_CAM_POLL_MS = 60000;
static const uint32_t ML_CAM_NEVER = 0xFFFFFFFFu;            // == camctl.h CAM_NEVER
static const size_t ML_CAM_NAME_MAX = 47;                     // photoService's name[48]
static const uint32_t ML_CAM_B64_MAX = 60000;                 // == PHOTORX_B64_MAX, the link's photo body cap
static const size_t ML_CAM_FS_RESERVE = 96u * 1024 + 8192;    // queue.h Q_MIN_FREE + the .m file and a block
static const uint32_t ML_CAM_MAX_PENDING = 6;                 // photos waiting for the modem (6 x 60 KB)

// Absolute local (IST, UTC+05:30 as otaWindowOpen) minutes for camDue: days * 1440 + minute of day.
// -1 while the clock is unknown (tq none).
inline int mlLocalMinutes(int64_t epoch, bool known) {
  if (!known || epoch <= 0) return -1;
  return (int)((epoch + 19800) / 60);
}

// camDue's lastShotMin after a camRun: every result but CAM_GUARDED closes the slot.
inline uint32_t mlCamLastShot(bool guarded, uint32_t last, int nowMin) {
  return (guarded || nowMin < 0) ? last : (uint32_t)nowMin;
}

// The buffer's own name for a shot, "<local minute>-<B's name>", cut to 47 chars. B's name is only
// a hint: anything outside [A-Za-z0-9_.-], empty or dot-first becomes "cam". cap must be >= 48.
inline int mlCamFileName(int localMin, const char *bName, char *out, size_t cap) {
  if (!out || cap < ML_CAM_NAME_MAX + 1) {
    if (out && cap) out[0] = 0;
    return ML_EARG;
  }
  const char *b = (bName && *bName && bName[0] != '.' && mlQuerySafe(bName, false)) ? bName : "cam";
  char tmp[16 + 64];
  snprintf(tmp, sizeof tmp, "%ld-%.63s", (long)(localMin < 0 ? 0 : localMin), b);
  size_t n = strlen(tmp);
  if (n > ML_CAM_NAME_MAX) n = ML_CAM_NAME_MAX;
  memcpy(out, tmp, n);
  out[n] = 0;
  return (int)n;
}

// The .m file beside it: Board B's meta as mlPhotoQuery appends it, or "" when there is none.
inline int mlCamMeta(bool has, unsigned aec, unsigned agc, unsigned mean, unsigned tries, bool psram, char *out,
                     size_t cap) {
  if (!out || !cap) return ML_EARG;
  out[0] = 0;
  if (!has) return 0;
  int n = snprintf(out, cap, "aec=%u&agc=%u&mean=%u&tries=%u&psram=%u", aec, agc, mean, tries, psram ? 1u : 0u);
  if (n < 0 || (size_t)n >= cap) { out[0] = 0; return ML_ELONG; }
  return n;
}

constexpr uint64_t mlB64Len(uint64_t n) { return (n + 2) / 3 * 4; }

// May a JPEG of jpegLen bytes go into /photo? Within the link's cap, never into the queue's free
// space, and at most ML_CAM_MAX_PENDING waiting. A refusal NAKs it: Board B keeps the file.
inline bool mlCamStoreOk(uint32_t jpegLen, size_t fsFree, uint32_t pending) {
  if (!jpegLen || pending >= ML_CAM_MAX_PENDING) return false;
  uint64_t b = mlB64Len(jpegLen);
  return b <= ML_CAM_B64_MAX && (uint64_t)fsFree >= b + ML_CAM_FS_RESERVE;
}

// PIN_CAM_EN may be driven on only while Loads.cam is published: camctl's camPower(true) runs
// first and is refused with the modem on, so the supply pin itself checks that it took.
inline bool mlCamGpioAllowed(int pin, bool on, int camEnPin, const Loads &l) {
  return !(pin == camEnPin && on && !l.cam);
}

// camDue's inputs by name, so the glue cannot swap two of its integer arguments.
struct CamDueIn {
  int localMin = -1;
  uint8_t powerState = 0;
  uint32_t lastShotMin = ML_CAM_NEVER;
  bool timeKnown = false;
  int16_t panelMv = -1;
};
template <class Due, class S> bool mlCamDue(Due due, const S &s, const CamDueIn &in) {
  return due(s, in.localMin, in.powerState, in.lastShotMin, in.timeKnown, in.panelMv);
}
