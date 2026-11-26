/*
 * box_sim.cpp - the 1.7 box on a computer, talking real HTTP to a Pi server (tools/mock_server.py,
 * or Rootstock's server once it exists).
 *
 * What is REAL here: every header under src/ that holds protocol logic (record, queue, reply,
 * sigverify, settings, ota, trial, timeq, crashlog, health, power, link17, mainlogic, lost). The box
 * glue below (sampleOnce, batchCycle, commsCycle, otaService, ...) follows src/main.cpp step by step,
 * minus the sensors, the RTOS tasks and the radio. What is FAKE: the clock (discrete events, no
 * sleeping; 120 days run in minutes), the sensors (plausible constants), the socket (libcurl), the
 * partition table and flash (test/arduino_shim.h).
 *
 * Usage: box_sim --base http://127.0.0.1:PORT --key-file hmac.txt --settings-pub P --release-pub P
 *                --state-dir DIR --scenario NAME [--device ID] [--no-ctl]
 *        box_sim --vectors DIR/1.7        (agree/disagree against the protocol vectors, no server)
 * Scenarios: steady outage settings ota ota_bad ota_enable ota_rollback ota_bad_image
 *            ota_trust_field ota_trust_release ota_trust_settings (the box trusts a field key set) resend crash soak
 * Exit 0 only when every assertion held and the server's ack_through equals the last allocated seq.
 */
#define OTA_HOST_TEST 1
#include "simshim.h"

#include <ArduinoJson.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <sys/stat.h>

#include <cstdarg>
#include <array>
#include <functional>
#include <map>
#include <vector>

#include "record.h"
#include "queue.h"
#include "reply.h"
#include "sigverify.h"
#include "settings.h"
#include "ota.h"
#include "trial.h"
#include "timeq.h"
#include "crashlog.h"
#include "guard_ids.h"
#include "health.h"
#include "power.h"
#include "lost.h"
#include "mainlogic.h"
#include "simlink.h"
#include "vectors.h"

// ================================================================== configuration and globals
static char DEVICE_ID[48] = "esp32-smoke-01";
static uint32_t g_prov0 = 0;                       // PROV_SEQ0: the server's next_seq for this box (a real server keeps state)
static std::string g_keyHex, g_hostPort, g_stateDir, g_scn;
static uint8_t g_pubSet[65], g_pubRel[65];
static EVP_PKEY *g_relEvp = nullptr;
#define FW (g_ota.version[g_ota.running].c_str())

static SimLink g_modem;
static TimeQ g_tq;
static SeqAllocator g_seq;
static Carriers g_carry;
static BoxSettings g_set, g_eff;
static char g_otaPub[48] = "";
static uint8_t g_otaKind = 0;
static Reply g_lastReply;
static LostState g_lostSt;
static uint32_t g_failStreak = 0, g_boots = 0, g_lastSeq = 0, g_lastTxMs = 0;
static bool g_linkReady = false, g_lastUp = false, g_okPending = false, g_wasTrial = false, g_healthy = false;
static bool g_setDirty = false, g_txSeen = false, g_rebootReq = false, g_sampling = true;
static RestRing g_ring;
static uint8_t g_pstate = 0;
static uint16_t g_restMv = 13000;
static uint64_t g_lastSyncTry = 0;

static const uint64_t H = 3600000ull, D = 24 * H;
static uint64_t g_nextSample = 0, g_nextComms = 0;

struct Stats {
  long samples = 0, appendFail = 0, posts = 0, okPosts = 0, failPosts = 0, skew401 = 0, resendReplies = 0, reposted = 0, serverDups = 0;
  long settingsApplied = 0, otaOffers = 0, otaStarted = 0, reboots = 0, crashCarried = 0, wraps = 0;
  long ackRegress = 0, seqRegress = 0, maxFail = 0, lostDeclared = 0, lostRangesSent = 0;
  long verdict[16] = {0}, startRes[8] = {0}, setVerdict[8] = {0};
  uint32_t maxUnacked = 0;
  int64_t maxAck = 0;
  uint64_t lastAdvance = 0;
  uint32_t lastDroppedA = 0, lastDroppedU = 0;
  long dropRegress = 0;
};
static Stats g_st;
static uint32_t g_lastMillis = 0;
static uint32_t g_injectResend = 0;                // resend scenario: make the next reply (ack_through >= this) also carry resend_from = this
static uint32_t g_resendWatch = 0;                 // resend scenario: seqs <= this were acked, then forgotten by the server
static uint64_t g_rawWraps = 0;                    // 2^32 ms wraps of the raw (64-bit) sim clock
static char g_otaBody[REPLY_BODY_MAX + 1], g_otaSig[REPLY_SIG_MAX + 1];   // the last offer seen, for the replay check
static ManVerdict g_lastMv = MAN_OK;

// ================================================================== check / report
static int g_fails = 0, g_checks = 0;
static void chk(bool ok, const char *what, const char *fmt = nullptr, ...) {
  g_checks++;
  if (!ok) g_fails++;
  printf("  [%s] %s", ok ? "ok" : "FAIL", what);
  if (fmt) {
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    printf(" (%s)", b);
  }
  printf("\n");
}
#define CHECK(c, ...) chk((c), #c, ##__VA_ARGS__)

// ================================================================== keys
static EVP_PKEY *loadPub(const std::string &path) {
  FILE *f = fopen(path.c_str(), "r");
  if (!f) return nullptr;
  EVP_PKEY *k = PEM_read_PUBKEY(f, nullptr, nullptr, nullptr);
  fclose(f);
  return k;
}
static bool pubPoint(EVP_PKEY *k, uint8_t out[65]) {
  unsigned char *der = nullptr;
  int n = i2d_PUBKEY(k, &der);
  bool ok = n == 91 && der[26] == 0x04;
  if (ok) memcpy(out, der + 26, 65);
  if (der) OPENSSL_free(der);
  return ok;
}
static std::string slurp(const std::string &p) {
  std::string s;
  vecRead(p, s);
  while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
  return s;
}

// ================================================================== OTA hooks (ota.h declares them)
static std::string g_img;
static size_t g_imgSize = 0;
static bool g_sigBad = false;

int otaFetch(const String &path, String &out);   // defined with the box glue below
bool otaInstallBegin(size_t size, int) {
  g_img.clear();
  g_img.reserve(size);
  g_imgSize = size;
  g_sigBad = false;
  return size > 512 && size <= (size_t)OTA_SLOT_BYTES;
}
bool otaInstallWrite(const uint8_t *p, size_t n) {
  g_img.append((const char *)p, n);
  return g_img.size() <= g_imgSize;
}
/* The image is firmware bytes + a 512-byte trailer: a DER ECDSA signature (zero padded) over the
   SHA-256 of the firmware bytes. Verified here with the release key, as the board does with mbedtls. */
bool otaInstallEnd() {
  if (g_img.size() != g_imgSize || g_imgSize <= 512) return false;
  size_t fw = g_imgSize - 512;
  const uint8_t *t = (const uint8_t *)g_img.data() + fw;
  size_t derLen = 0;
  if (t[0] == 0x30) derLen = t[1] < 0x80 ? 2u + t[1] : (t[1] == 0x81 ? 3u + t[2] : 0);
  bool ok = derLen > 8 && derLen <= 512;
  if (ok) {
    EVP_MD_CTX *c = EVP_MD_CTX_new();
    ok = EVP_DigestVerifyInit(c, nullptr, EVP_sha256(), nullptr, g_relEvp) == 1 &&
         EVP_DigestVerify(c, t, derLen, (const uint8_t *)g_img.data(), fw) == 1;
    EVP_MD_CTX_free(c);
  }
  if (!ok) { g_sigBad = true; return false; }
  shimOtaInstall(otaJob.man.ver, g_img);
  return true;
}
bool otaInstallSigBad() { return g_sigBad; }
void otaInstallAbort() { g_img.clear(); }

// ================================================================== the box, after main.cpp
struct Dump { DumpSummary d; bool present = false; };

static void bootBox(int resetCode, const DumpSummary *dump, bool dumpPresent) {
  g_bootMs0 = g_millis;
  g_lastMillis = millis();
  g_tq = TimeQ();
  g_set = BoxSettings();
  g_eff = BoxSettings();
  g_carry = Carriers();
  g_otaPub[0] = 0;
  g_otaKind = 0;
  g_lastReply = Reply();
  g_lostSt = LostState();
  g_failStreak = 0;
  g_linkReady = g_lastUp = g_okPending = g_wasTrial = g_healthy = g_setDirty = g_txSeen = false;
  g_lastTxMs = 0;
  g_ring = RestRing();
  g_pstate = 0;
  g_lastSyncTry = 0;
  otaReset();
  g_modem.forgetClock();
  queueBegin();
  {
    Preferences p;
    if (p.begin("ps17", false)) {
      uint32_t b = p.getUInt("boots", 0);
      if (b < UINT32_MAX) b++;                      // the sim counts saturating: it must never wrap
      g_boots = b;
      p.putUInt("boots", b);
      p.end();
    }
  }
  settingsLoad(g_set);
  powerApply(0, g_set, g_eff);
  {
    Preferences p;
    bool have = false;
    uint32_t stored = 0;
    if (p.begin("ps17", true)) { have = p.isKey("seq_hi"); stored = p.getUInt("seq_hi", 0); p.end(); }
    g_seq.begin(provSeqSeed(have, stored, g_prov0));
  }
  trialBegin(FW);
  { Preferences p; g_okPending = mlOkPendLoad(p, FW); }
  g_wasTrial = trialActive();   // as commsTask does at its start: the trial passing later sets ok-pending
  bool pv = g_ota.state[g_ota.running] == ESP_OTA_IMG_PENDING_VERIFY;
  crashApply(crashDecide(resetCode, pv, g_crumb, dumpPresent, dump));
}

static void freshBox(uint64_t millis0) {
  g_nvs.clear();
  g_fs.files.clear();
  g_fs.dirs.clear();
  shimOtaSerialFlashed("1.7.0");
  memset(&g_crumb, 0, sizeof g_crumb);
  g_millis = millis0;
  g_st = Stats();
  g_lastSeq = 0;
  g_nextSample = g_nextComms = g_wallMs;
  bootBox(1, nullptr, false);
  g_nextComms = g_wallMs + 45000;
}

static void noteLink(int st) {
  int v = mlLinkVerdict(st);
  if (v >= 0) trialLinkUp(v == 1, (uint32_t)upMs());
  if (v != -1) { g_lastTxMs = millis(); g_txSeen = true; }
}

static void syncClock() {
  g_lastSyncTry = upMs();
  uint64_t um = upMs();
  long t = g_modem.syncTime();
  if (t > 0) timeOffer(g_tq, t, g_modem.timeSynced() ? TS_CNTP : TS_NITZ, tqNow(g_tq, um), um);
}
static void offerDate(const char *d) {
  int64_t e = parseHttpDate(d);
  uint64_t um = upMs();
  if (e > 0) timeOffer(g_tq, e, TS_DATE, tqNow(g_tq, um), um);
}

int otaFetch(const String &path, String &out) {
  static char buf[4608];
  out = String();
  char pq[256];
  if (mlGetPath(path.c_str(), DEVICE_ID, pq, sizeof pq) < 0) return -1;
  int st = mlGetRetry([&] { return g_modem.getSigned17(pq, buf, sizeof buf); }, [&] { return g_modem.lastDate()[0] != 0; });
  noteLink(st);
  offerDate(g_modem.lastDate());
  if (st <= 0 || st >= 600) return -1;
  out = String(buf);
  return st;
}

static void onAcked(int64_t a) {
  uint8_t kind = 0;
  if (g_carry.crashSeq && a >= (int64_t)g_carry.crashSeq) {
    if (crashPending()) crashAcked();
    g_carry.crashSeq = 0;
  }
  if (g_carry.otaSeq && a >= (int64_t)g_carry.otaSeq) {
    kind = g_otaKind;
    g_otaPub[0] = 0;
    g_carry.otaSeq = 0;
    g_otaKind = 0;
  }
  if (kind == 1) trialReportSent();
  else if (kind == 2) otaReport = String();
  else if (kind == 3) { g_okPending = false; Preferences p; mlOkPendClear(p); }
}

static void refreshOtaPub() {
  char s[48] = "";
  uint8_t kind = 0;
  if (trialReportState(s, sizeof s) > 0) kind = 1;
  else if (otaReport.length()) { strlcpy(s, otaReport.c_str(), sizeof s); kind = 2; }
  else if (g_okPending && otaStateFormat(s, sizeof s, OTA_ST_OK, OTA_STG_FETCH, FW)) kind = 3;
  else s[0] = 0;
  if (strcmp(s, g_otaPub)) {
    strlcpy(g_otaPub, s, sizeof g_otaPub);
    g_carry.otaSeq = 0;
  }
  g_otaKind = g_otaPub[0] ? kind : 0;
}

static void applySettings(const Reply &R) {
  BoxSettings cur = g_set;
  SetVerdict v = settingsApply(R.setBody, R.setSig, R.setSeq, cur, g_pubSet);
  g_st.setVerdict[v]++;
  if (v == SET_OK || v == SET_CLAMPED) {
    g_set = cur;
    powerApply(g_pstate, g_set, g_eff);
    g_setDirty = true;
    g_st.settingsApplied++;
  }
}
static void saveSettingsIfDirty() {
  if (g_setDirty && settingsSave(g_set)) g_setDirty = false;
}

static void maybeStartOta(const Reply &R) {
  g_st.otaOffers++;
  strlcpy(g_otaBody, R.otaBody, sizeof g_otaBody);
  strlcpy(g_otaSig, R.otaSig, sizeof g_otaSig);
  uint64_t um = upMs();
  int64_t nowE = tqNow(g_tq, um);
  bool synced = tqSynced(g_tq, nowE);
  if (!g_set.ota_enabled) return;
  if (!tqNetKnown(g_tq)) return;
  if (!otaWindowOpen(nowE, synced, g_restMv, queueStats().unacked)) return;
  ManVerdict mv = MAN_OK;
  OtaStart s = otaStartWith(g_set, R.otaBody, R.otaSig, FW, synced ? (uint32_t)nowE : 0, millis(), OTA_SLOT_BYTES,
                            g_pubRel, g_pubRel, &mv);
  g_lastMv = mv;
  if (s == OTA_START_REFUSED) g_st.verdict[mv]++;
  g_st.startRes[s]++;
  if (s == OTA_START_OK) g_st.otaStarted++;
}

static void otaService() {
  if (!tqNetKnown(g_tq)) return;
  if (otaJob.active) {
    char ver[sizeof otaJob.man.ver];
    strlcpy(ver, otaJob.man.ver, sizeof ver);
    int r = otaStep(g_set);
    if (r == 1) {
      trialExpect(ver);
      if (restartAllowed(trialActive())) g_rebootReq = true;
    } else if (r == -1) {
      trialExpectClear();
    }
  }
  if (trialActive() && !(trialMask() & TRIAL_OTA_PATH_OK)) {
    String b64;
    int code = otaFetch(chunkPath(String(FW), 0, TRIAL_PATH_BYTES), b64);
    if (trialOtaPathVerify(code, b64)) trialNote(TRIAL_OTA_PATH_OK, (uint32_t)upMs());
  }
}

static void sampleOnce() {
  static char buf[Q_MAX_JSON + 1];
  uint64_t um = upMs();
  uint32_t now = millis();
  int64_t te = tqNow(g_tq, um);
  Reading r;
  r.device_id = DEVICE_ID;
  r.firmware = FW;
  r.core = "sim";
  r.idf = "sim";
  r.boot = g_boots;
  r.up_s = (uint32_t)(um / 1000);
  uint32_t seq = g_seq.next();
  if (g_lastSeq && seq <= g_lastSeq && g_lastSeq < SeqAllocator::kCeiling) g_st.seqRegress++;
  g_lastSeq = seq;
  r.seq = seq;
  g_ring.push((uint16_t)(13000 + (int)(seq % 7) * 5), now, g_lastTxMs, g_txSeen);
  g_restMv = g_ring.resting() ? g_ring.resting() : 13000;
  g_pstate = powerState(g_ring.resting(), g_pstate, g_set);
  powerApply(g_pstate, g_set, g_eff);
  r.power_state = g_pstate;
  r.sampled_at = (uint32_t)monotonicSampledAt(g_tq, te);
  r.tq = tqName(g_tq, te);
  r.ts_src = tsSrcName(g_tq);
  r.sync_age_s = tqSyncAgeS(g_tq, te);
  float ph = (float)((seq % 288) / 288.0 * 6.2831853);
  r.air_temp_c = 22.0f + 6.0f * sinf(ph);
  r.humidity_pct = 55.0f;
  r.pressure_hpa = 1005.0f;
  r.sht_temp_c = r.air_temp_c + 0.1f;
  r.sht_rh_pct = 55.5f;
  r.canopy_temp_c = r.air_temp_c - 1.0f;
  r.soil_temp_c = 19.0f;
  r.soil_kpa = 12.0f;
  r.leaf_wet_mv = 300.0f;
  r.rain_tips = 0;
  r.rain_wet = 0.0f;
  r.sky_temp_c = -10.0f;
  r.ir_amb_c = r.air_temp_c;
  r.battery_v = 13.0f;
  r.panel_v = 18.5f;
  r.rssi = -71;
  r.free_heap = ESP.getFreeHeap();
  r.min_heap = ESP.getMinFreeHeap();
  size_t used = LittleFS.usedBytes();
  r.flash_free_kb = (int32_t)((g_fs.total - (used < g_fs.total ? used : g_fs.total)) / 1024);
  r.interval_s = g_eff.interval_s;
  r.reset = resetStringValid(crashReason()) ? crashReason() : "other";
  size_t n = readingToJsonOpen(r, buf, sizeof buf);
  bool ok = n > 0 && n < sizeof buf;
  auto app = [&](const char *fmt, ...) {
    if (!ok) return;
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(buf + n, sizeof buf - n, fmt, ap);
    va_end(ap);
    if (w < 0 || (size_t)w >= sizeof buf - n) ok = false; else n += (size_t)w;
  };
  const char *so = healthName(S_OK);
  app(",\"sens\":{\"bme\":\"%s\",\"sht\":\"%s\",\"ads\":\"%s\",\"mlx\":\"%s\",\"ds_canopy\":\"%s\",\"ds_soil\":\"%s\",\"rain\":\"%s\"}",
      so, so, so, so, so, so, so);
  app(",\"modem_steps\":{},\"crash\":");
  bool carriedCrash = false;
  if (crashPending()) {
    JsonDocument cd;
    crashToJson(cd.to<JsonObject>());
    if (ok) {
      size_t w = serializeJson(cd, buf + n, sizeof buf - n);
      if (w == 0 || w >= sizeof buf - n) ok = false; else n += w;
    }
    carriedCrash = true;
    g_st.crashCarried++;
  } else {
    app("null");
  }
  uint32_t qU = queueStats().unacked;
  app(",\"set_seq\":%lu,\"q_unacked\":%lu,\"ota_state\":", (unsigned long)g_set.seq, (unsigned long)qU);
  char otaSnap[sizeof g_otaPub] = "";
  bool carriedOta = false;
  if (g_otaPub[0]) {
    app("\"%s\"", g_otaPub);
    carriedOta = true;
    strlcpy(otaSnap, g_otaPub, sizeof otaSnap);
  } else {
    app("null");
  }
  app("}");
  g_st.samples++;
  if (!ok) { g_st.appendFail++; return; }
  bool appended = queueAppend(buf, seq);
  if (!appended) g_st.appendFail++; else g_healthy = true;
  CarrierRecord cr;
  cr.seq = seq;
  cr.appended = appended;
  cr.crash = carriedCrash;
  cr.ota = carriedOta;
  cr.otaSame = !strcmp(otaSnap, g_otaPub);
  mlMarkCarried(g_carry, cr);
}

static bool windowExcuses(uint64_t from, uint64_t to);   // soak: a fault window overlaps [from, to]

/* One batch exchange. Returns true when it ended in an ack (sentOk). */
static bool batchCycle() {
  static char arr[BATCH_ARRAY_CAP], body[BATCH_BODY_CAP], reply[4096];
  uint32_t first = 0, last = 0;
  int n = queueBuildBatch(arr, sizeof arr, g_eff.batch, &first, &last);
  uint32_t lost[LOST_MAX_RANGES][2];
  int nl = lostCompose(g_lastReply, first, n == 0, g_lastSeq, lost, g_lostSt);
  size_t blen = buildBatchBody(DEVICE_ID, arr, strlen(arr), lost, nl, body, sizeof body);
  if (blen == 0 && nl) {
    nl = 0;
    blen = buildBatchBody(DEVICE_ID, arr, strlen(arr), lost, 0, body, sizeof body);
  }
  if (n == 0 && nl == 0) return true;
  if (blen == 0) { g_failStreak++; return false; }
  if (nl) { g_st.lostDeclared++; g_st.lostRangesSent += nl; }
  uint64_t um = upMs();
  uint32_t ts = tqSendTs(g_tq, tqNow(g_tq, um));
  Reply R;
  for (int attempt = 0; attempt < 2; attempt++) {
    char date[48];
    g_st.posts++;
    int st = g_modem.postBatch(g_hostPort.c_str(), body, blen, g_keyHex.c_str(), ts, reply, sizeof reply, date, sizeof date);
    noteLink(st);
    char code[40] = "";
    if (st >= 400) parseErrorCode(reply, strlen(reply), code, sizeof code);
    ReplyClass rc = classifyReply(st, code, nl > 0);
    bool skew = rc == ReplyClass::ClockSkew && attempt == 0;
    int64_t de = parseHttpDate(date);
    um = upMs();
    tqOnReply(g_tq, de > 0 ? de : 0, skew, um);
    lostOnReply(g_lostSt, rc, nl ? lost : nullptr, nl, n ? last : 0);
    if (skew) {
      g_st.skew401++;
      int nb = mlDesyncBatch(body, blen, sizeof body);
      if (nb < 0) { g_failStreak++; g_st.failPosts++; return false; }
      blen = (size_t)nb;
      ts = 0;
      continue;
    }
    if (rc != ReplyClass::Ok) { g_failStreak++; g_st.failPosts++; return false; }
    if (!parseReply(reply, strlen(reply), R)) { g_failStreak++; g_st.failPosts++; return false; }
    R.dateEpoch = de;
    { JsonDocument rj; if (!deserializeJson(rj, reply)) g_st.serverDups += rj["duplicate"] | 0; }   // the server's own count of seqs it already had
    break;
  }
  if (g_injectResend && R.ackThrough >= (long)g_injectResend) { R.resendFrom = g_injectResend; g_injectResend = 0; }   // a restored Pi: resend_from at or below ack_through
  g_st.okPosts++;
  if (g_resendWatch && n && first <= g_resendWatch) g_st.reposted += (long)(std::min<uint32_t>(last, g_resendWatch) - first + 1);   // records the server had lost, sent again
  bool sentOk = false;
  if (R.ackThrough >= 0) {
    if (R.ackThrough < g_st.maxAck) g_st.ackRegress++;
    if (R.ackThrough > g_st.maxAck) { g_st.maxAck = R.ackThrough; g_st.lastAdvance = g_wallMs; }
    queueOnAck((uint32_t)R.ackThrough);
    onAcked(R.ackThrough);
    trialNote(TRIAL_ACKED_UPLOAD, (uint32_t)upMs());
    sentOk = true;
  }
  if (R.resendFrom >= 1) { queueResendFrom((uint32_t)R.resendFrom); g_st.resendReplies++; }
  if (R.setBody[0]) applySettings(R);
  if (R.otaBody[0]) maybeStartOta(R);
  g_lastReply = R;
  g_failStreak = 0;
  return sentOk;
}

/* One comms cycle: the delay to the next one, in ms. */
static uint32_t commsCycle() {
  bool sentOk = false;
  if (!g_modem.connect(0)) {
    g_lastUp = false;
    g_modem.disconnect();
    g_failStreak++;
    trialTick((uint32_t)upMs());
    if (g_failStreak > g_st.maxFail) g_st.maxFail = g_failStreak;
    return commsNextDelayMs(false, true, g_eff.upload_s, g_failStreak);
  }
  if (!g_linkReady || !g_lastUp) {
    g_modem.configureLink(true);
    g_modem.setLink17(g_hostPort.c_str(), g_keyHex.c_str());
    syncClock();
    g_linkReady = true;
  } else if (!g_modem.timeSynced() && upMs() - g_lastSyncTry >= H) {
    syncClock();
  }
  g_lastUp = true;
  saveSettingsIfDirty();
  sentOk = batchCycle();
  otaService();
  if (g_healthy) trialNote(TRIAL_HEALTHY_SAMPLE, (uint32_t)upMs());
  trialTick((uint32_t)upMs());
  bool ta = trialActive();
  if (g_wasTrial && !ta) { g_okPending = true; Preferences p; mlOkPendSave(p, FW); }
  g_wasTrial = ta;
  refreshOtaPub();
  if (g_failStreak > g_st.maxFail) g_st.maxFail = g_failStreak;
  QueueStats q = queueStats();
  if (q.unacked > g_st.maxUnacked) g_st.maxUnacked = q.unacked;
  if (q.dropped_acked < g_st.lastDroppedA || q.dropped_unacked < g_st.lastDroppedU) g_st.dropRegress++;
  g_st.lastDroppedA = q.dropped_acked;
  g_st.lastDroppedU = q.dropped_unacked;
  return commsNextDelayMs(sentOk, q.unacked > 0, g_eff.upload_s, g_failStreak);
}

// ================================================================== the event loop
struct Ev { uint64_t t; std::function<void()> fn; };
static std::vector<Ev> g_tl;      // timeline events (faults, settings changes, checks), by time
static size_t g_tlPos = 0;
static std::function<void()> g_tick;   // called after every event

static void advanceTo(uint64_t w) {
  if (w <= g_wallMs) return;
  uint64_t d = w - g_wallMs;
  g_wallMs = w;
  g_millis += d;
  static_assert(sizeof(millis()) == 4, "millis() must be 32 bit, like the board's, or its wrap is never exercised");
  uint32_t m = millis();
  // d is far below 2^32 ms for every step the loop takes, so a smaller reading means a wrap
  if (m < g_lastMillis) g_st.wraps++;
  g_rawWraps = g_millis >> 32;                     // what millis() must have wrapped, counted on the raw clock
  g_lastMillis = m;
  if (Serial.out.size() > (1u << 20)) Serial.out.clear();
}

static void runUntil(uint64_t endWall, const std::function<bool()> &stop = nullptr) {
  for (;;) {
    uint64_t nx = g_sampling ? std::min(g_nextSample, g_nextComms) : g_nextComms;
    if (g_tlPos < g_tl.size()) nx = std::min(nx, g_tl[g_tlPos].t);
    if (nx < g_wallMs) nx = g_wallMs;
    if (nx > endWall) { advanceTo(endWall); return; }
    advanceTo(nx);
    while (g_tlPos < g_tl.size() && g_tl[g_tlPos].t <= g_wallMs) g_tl[g_tlPos++].fn();
    if (g_sampling && g_nextSample <= g_wallMs) {
      sampleOnce();
      g_nextSample = g_wallMs + (uint64_t)g_eff.interval_s * 1000;
    }
    if (g_nextComms <= g_wallMs) {
      uint32_t dl = commsCycle();
      g_nextComms = g_wallMs + dl;
      if (g_ota.rebootRequested) g_rebootReq = true;      // esp_ota_mark_app_invalid_rollback_and_reboot succeeded
      if (g_rebootReq) {
        g_rebootReq = false;
        g_st.reboots++;
        shimOtaBootloaderReboot();
        bootBox(3, nullptr, false);
        g_nextSample = g_wallMs;
        g_nextComms = g_wallMs + 45000;
      }
    }
    if (g_tick) g_tick();
    if (stop && stop()) return;
  }
}

// ================================================================== mock helpers
struct Srv {
  bool ok = false;
  int64_t ack = -1, lost = 0, stored = 0, chunkGets = 0, setSeq = 0, quarantined = 0, setApplied = 0;
  std::string otaLog;     // every ota_state the server saw change, space separated
};
static Srv srvState() {
  Srv s;
  if (!g_net.useCtl) return s;
  JsonDocument filter;
  filter["settings_seq"] = true;
  JsonObject f = filter["devices"][DEVICE_ID].to<JsonObject>();
  f["ack_through"] = true;
  f["lost_count"] = true;
  f["stored"] = true;
  f["quarantined"] = true;
  f["chunk_gets"] = true;
  f["ota_log"] = true;
  f["last"]["set_seq"] = true;
  JsonDocument d;
  std::string t = ctlCall("/_state");
  if (deserializeJson(d, t, DeserializationOption::Filter(filter))) return s;
  JsonVariant dv = d["devices"][DEVICE_ID];
  if (dv.isNull()) { s.ok = true; return s; }
  s.ok = true;
  s.ack = dv["ack_through"] | -1;
  s.lost = dv["lost_count"] | 0;
  s.stored = dv["stored"].is<JsonArray>() ? (long long)dv["stored"].size() : (long long)(dv["stored"] | 0);
  s.quarantined = dv["quarantined"].is<JsonArray>() ? (long long)dv["quarantined"].size() : (long long)(dv["quarantined"] | 0);
  s.chunkGets = dv["chunk_gets"]["count"] | 0;
  s.setSeq = d["settings_seq"] | 0;
  s.setApplied = dv["last"]["set_seq"] | 0;
  for (JsonVariant e : dv["ota_log"].as<JsonArray>()) { s.otaLog += e[1] | "?"; s.otaLog += ' '; }
  return s;
}
/* A control the server under test cannot do (the Rootstock stand-in answers 501): say exactly which, and stop with a
   distinct exit code. Never a skip, never a pass. */
static void ctlChecked(const std::string &pathq, std::string *body = nullptr) {
  int st = 0;
  std::string t = ctlCall(pathq, &st);
  if (st == 501) {
    printf("SCENARIO %s UNSUPPORTED control %s\n", g_scn.c_str(), pathq.c_str());
    fflush(stdout);
    exit(78);
  }
  if (body) *body = t;
}
static void fault(const std::string &m) { ctlChecked("/_fault?mode=" + m); }
static void ctlRelease(const char *v) { ctlChecked(std::string("/_release?v=") + v); }
static bool otaLogHas(const char *w) { return srvState().otaLog.find(w) != std::string::npos; }
static long ctlSettings(const std::string &q) {
  std::string t;
  ctlChecked("/_settings?" + q, &t);
  JsonDocument d;
  if (deserializeJson(d, t)) return -1;
  return d["seq"] | -1;
}

/* Fault-free, no new samples: run comms until the server holds everything the box allocated. */
static bool drain(uint64_t maxMs = 6 * H) {
  g_net = SimNet(g_net);
  g_net.linkDown = g_net.dns = g_net.denied = g_net.noNtp = g_net.chunkFlip = g_net.chunkTrunc = false;
  fault("ok");
  g_sampling = false;
  g_nextComms = g_wallMs;
  g_failStreak = 0;
  uint64_t end = g_wallMs + maxMs;
  bool done = false;
  auto fin = [&]() -> bool {
    if (g_net.useCtl) { Srv s = srvState(); done = s.ok && s.ack == (int64_t)g_lastSeq; }
    else done = g_st.maxAck == (int64_t)g_lastSeq;
    return done;
  };
  while (g_wallMs < end && !fin()) runUntil(std::min(end, g_wallMs + 20 * 60 * 1000ull), [&] { return false; });
  g_sampling = true;
  return done;
}

static void report(const char *name, const char *extra = "") {
  Srv s = srvState();
  printf("SCENARIO %s %s alloc=%lu srv_ack=%lld lost=%lld posts=%ld ok=%ld fail=%ld sim_h=%.1f %s\n", name,
         g_fails ? "FAIL" : "PASS", (unsigned long)g_lastSeq, (long long)(s.ok ? s.ack : g_st.maxAck), (long long)s.lost,
         g_st.posts, g_st.okPosts, g_st.failPosts, g_wallMs / (double)H, extra);
}

static void writeResult(const char *name, const char *extra) {
  if (g_stateDir.empty()) return;
  mkdir(g_stateDir.c_str(), 0755);
  Srv s = srvState();
  std::string p = g_stateDir + "/result-" + name + ".json";
  FILE *f = fopen(p.c_str(), "w");
  if (!f) return;
  fprintf(f,
          "{\"scenario\":\"%s\",\"pass\":%s,\"allocated\":%lu,\"server_ack\":%lld,\"server_lost\":%lld,"
          "\"server_stored\":%lld,\"box_max_ack\":%lld,\"posts\":%ld,\"ok_posts\":%ld,\"fail_posts\":%ld,"
          "\"skew401\":%ld,\"resend_replies\":%ld,\"settings_applied\":%ld,\"millis_wraps\":%ld,\"reboots\":%ld,"
          "\"checks\":%d,\"failed_checks\":%d,\"sim_hours\":%.1f%s}\n",
          name, g_fails ? "false" : "true", (unsigned long)g_lastSeq, (long long)s.ack, (long long)s.lost,
          (long long)s.stored, (long long)g_st.maxAck, g_st.posts, g_st.okPosts, g_st.failPosts, g_st.skew401,
          g_st.resendReplies, g_st.settingsApplied, g_st.wraps, g_st.reboots, g_checks, g_fails, g_wallMs / (double)H,
          extra);
  fclose(f);
  p = g_stateDir + "/fs-" + name + ".txt";
  f = fopen(p.c_str(), "w");
  if (!f) return;
  for (auto &kv : g_fs.files) fprintf(f, "%s %zu\n", kv.first.c_str(), kv.second.size());
  fclose(f);
}

/* After a reboot the allocator resumes from the persisted block ceiling, so up to kBlock-1 seqs per
   reboot were never issued; the box declares them lost and the server counts them. maxLost < 0 means
   exactly that bound (zero when the box never rebooted). */
static void finalChecks(long maxLost = -1) {
  bool d = drain();
  Srv s = srvState();
  if (maxLost < 0) maxLost = 64 * g_st.reboots;
  if (g_net.useCtl) {
    CHECK(d && s.ack == (int64_t)g_lastSeq, "server ack_through == last allocated seq", "ack=%lld alloc=%lu lost=%lld",
          (long long)s.ack, (unsigned long)g_lastSeq, (long long)s.lost);
    CHECK(s.lost <= maxLost, "lost seqs within the allowed bound", "lost=%lld bound=%ld", (long long)s.lost, maxLost);
  } else {
    CHECK(d, "box-side ack == last allocated seq", "ack=%lld alloc=%lu", (long long)g_st.maxAck, (unsigned long)g_lastSeq);
  }
  CHECK(g_st.ackRegress == 0, "ack_through never went backwards");
  CHECK(g_st.seqRegress == 0, "seq strictly increasing");
}

static void startMock() {
  if (!g_net.useCtl) return;
  ctlCall("/_reset");
  ctlCall("/_time?now=" + std::to_string(simEpoch()));
  fault("ok");
}

// ================================================================== scenarios
static int scnSteady() {
  freshBox(0);
  const uint64_t end = g_wallMs + 2 * H;
  // Right after the first accepted post, before simulated time can run ahead of a real server's clock:
  // the box signed that post with its CNTP time and the server took it (no clock_skew 401 on the way).
  runUntil(end, [] { return g_st.okPosts >= 1; });
  CHECK(g_tq.src == TS_CNTP, "clock from CNTP", "src=%d", g_tq.src);
  CHECK(g_st.skew401 == 0, "the CNTP time was inside the server's skew window", "skews=%ld", g_st.skew401);
  runUntil(end);
  CHECK(g_st.samples >= 24 && g_st.samples <= 26, "2 h of 5-min readings", "samples=%ld", g_st.samples);
  CHECK(g_st.okPosts >= 7, "a post every ~15 min", "ok=%ld", g_st.okPosts);
  CHECK(g_st.appendFail == 0, "no append failed");
  finalChecks();
  if (g_net.useCtl) { Srv s = srvState(); CHECK(g_set.seq == (uint32_t)s.setSeq, "box settings seq follows the server", "box=%lu srv=%lld", (unsigned long)g_set.seq, (long long)s.setSeq); }
  report("steady");
  writeResult("steady", "");
  return g_fails;
}

static int scnOutage() {
  freshBox(0);
  runUntil(g_wallMs + 30 * 60 * 1000ull);
  g_net.linkDown = true;
  runUntil(g_wallMs + 3 * H);
  CHECK(g_st.maxFail >= 3, "failures backed off", "maxFail=%ld", g_st.maxFail);
  CHECK(queueStats().unacked >= 30, "queue held the outage", "unacked=%lu", (unsigned long)queueStats().unacked);
  long okBefore = g_st.okPosts;
  g_net.linkDown = false;
  runUntil(g_wallMs + 2 * H);
  CHECK(g_st.okPosts > okBefore + 2, "drained in several batches", "posts=%ld", g_st.okPosts - okBefore);
  finalChecks();
  char x[64];
  snprintf(x, sizeof x, "maxUnacked=%lu maxFail=%ld", (unsigned long)g_st.maxUnacked, g_st.maxFail);
  report("outage", x);
  writeResult("outage", "");
  return g_fails;
}

static int scnSettings() {
  freshBox(0);
  startMock();
  long s1 = ctlSettings("i=600&u=1200&b=10");
  runUntil(g_wallMs + 40 * 60 * 1000ull);
  CHECK(s1 > 0 && g_set.seq == (uint32_t)s1, "signed setting applied", "seq=%lu srv=%ld", (unsigned long)g_set.seq, s1);
  CHECK(g_set.interval_s == 600 && g_set.upload_s == 1200 && g_set.batch == 10, "values in force", "i=%u u=%u b=%u", g_set.interval_s, g_set.upload_s, g_set.batch);
  CHECK(g_eff.interval_s == 600, "effective interval follows", "eff=%u", g_eff.interval_s);
  BoxSettings re;
  settingsLoad(re);
  CHECK(re.seq == g_set.seq && re.interval_s == 600, "persisted across a settings reload");
  // a bad signature is refused and changes nothing
  fault("badsig_settings");
  long s2 = ctlSettings("i=300&u=900&b=12");
  long badBefore = g_st.setVerdict[SET_BADSIG];
  uint32_t seqBefore = g_set.seq;
  runUntil(g_wallMs + 90 * 60 * 1000ull);
  CHECK(g_st.setVerdict[SET_BADSIG] > badBefore, "bad signature refused", "badsig=%ld", g_st.setVerdict[SET_BADSIG]);
  CHECK(g_set.seq == seqBefore && g_set.interval_s == 600, "refused setting left no trace");
  fault("ok");
  runUntil(g_wallMs + 90 * 60 * 1000ull);
  CHECK(g_set.seq == (uint32_t)s2 && g_set.interval_s == 300, "good one accepted after", "seq=%lu srv=%ld", (unsigned long)g_set.seq, s2);
  // a replayed older setting is refused
  long oldBefore = g_st.setVerdict[SET_OLD];
  fault("replay_settings");
  runUntil(g_wallMs + 90 * 60 * 1000ull);
  CHECK(g_st.setVerdict[SET_OLD] > oldBefore || g_set.seq == (uint32_t)s2, "replayed setting not applied", "old=%ld", g_st.setVerdict[SET_OLD]);
  CHECK(g_set.seq == (uint32_t)s2, "seq did not go back");
  fault("ok");
  // out-of-bounds values the mock only signs with force=1: the box must not take them as sent
  long s3 = ctlSettings("s1=15000&force=1");
  runUntil(g_wallMs + 90 * 60 * 1000ull);
  CHECK(g_set.shed1_mv <= 14000, "shed1 never above 14000 mV", "s1=%u seq=%lu srv=%ld", g_set.shed1_mv, (unsigned long)g_set.seq, s3);
  finalChecks();
  char x[96];
  snprintf(x, sizeof x, "applied=%ld badsig=%ld old=%ld clamped=%ld", g_st.settingsApplied, g_st.setVerdict[SET_BADSIG], g_st.setVerdict[SET_OLD], g_st.setVerdict[SET_CLAMPED]);
  report("settings", x);
  writeResult("settings", "");
  return g_fails;
}

/* Run until the box has rebooted into the update and the trial has been passed and reported. */
static bool runOtaToEnd(uint64_t maxMs) {
  uint64_t end = g_wallMs + maxMs;
  runUntil(end, [] { return g_st.reboots > 0 && !trialActive() && !g_okPending && !g_otaPub[0]; });
  return g_st.reboots > 0 && !trialActive() && !g_okPending;
}

static void otaChecks() {
  Srv s = srvState();
  CHECK(g_st.reboots == 1, "one reboot into the update", "reboots=%ld", g_st.reboots);
  CHECK(!strcmp(FW, "1.7.1") && g_ota.running == 1, "running 1.7.1 from the other slot", "fw=%s slot=%d", FW, g_ota.running);
  CHECK(g_ota.markValidCalls >= 1 && g_ota.state[g_ota.running] == ESP_OTA_IMG_VALID, "trial passed: marked valid", "calls=%d", g_ota.markValidCalls);
  CHECK(!g_okPending, "ok:1.7.1 reported and acked");
  if (g_net.useCtl) CHECK(otaLogHas("ok:1.7.1"), "the server saw ota_state ok:1.7.1, log=%s", srvState().otaLog.c_str());
  CHECK(!trialActive(), "trial over");
  if (g_net.useCtl) CHECK(s.chunkGets > 0, "image downloaded in chunks", "chunk_gets=%lld", (long long)s.chunkGets);
}

static int scnOta() {
  freshBox(0);
  startMock();
  bool done = runOtaToEnd(4 * H);
  CHECK(done, "update, trial and ok:<ver> within 4 h", "reboots=%ld trial=%d", g_st.reboots, (int)trialActive());
  otaChecks();
  runUntil(g_wallMs + 2 * H);
  finalChecks();
  char x[64];
  snprintf(x, sizeof x, "fw=%s markValid=%d", FW, g_ota.markValidCalls);
  report("ota", x);
  writeResult("ota", "");
  return g_fails;
}

static int scnOtaBad() {
  freshBox(0);
  startMock();
  struct Case { const char *fault; ManVerdict want[2]; const char *name; };
  Case cases[] = {{"badsig_manifest", {MAN_BADSIG, MAN_BADSIG}, "bad signature"},
                  {"stale_manifest", {MAN_EXPIRED, MAN_EXPIRED}, "expired"},
                  {"wrong_hw", {MAN_WRONG_HW, MAN_WRONG_HW}, "wrong hardware"},
                  {"downgrade_manifest", {MAN_NOT_NEWER, MAN_BELOW_FLOOR}, "older version"}};
  for (auto &c : cases) {
    fault(c.fault);
    long b0 = g_st.verdict[c.want[0]] + (c.want[1] != c.want[0] ? g_st.verdict[c.want[1]] : 0);
    runUntil(g_wallMs + 50 * 60 * 1000ull);
    long b1 = g_st.verdict[c.want[0]] + (c.want[1] != c.want[0] ? g_st.verdict[c.want[1]] : 0);
    char w[96];
    snprintf(w, sizeof w, "%s refused (%s)", c.name, c.fault);
    chk(b1 > b0, w, "verdicts=%ld lastMv=%d", b1 - b0, (int)g_lastMv);
    chk(!otaJob.active && g_ota.bootable[1] == false, "  and nothing was downloaded or installed");
  }
  if (g_net.useCtl) { Srv s = srvState(); CHECK(s.chunkGets == 0, "no chunk was ever requested", "chunk_gets=%lld", (long long)s.chunkGets); }
  fault("ok");
  bool done = runOtaToEnd(5 * H);
  CHECK(done, "the genuine update then installs and passes its trial", "reboots=%ld", g_st.reboots);
  otaChecks();
  // replay: the captured, validly signed manifest again, against the floor the install left
  ManVerdict mv = MAN_OK;
  OtaStart s = otaStartWith(g_set, g_otaBody, g_otaSig, "1.7.0", (uint32_t)simEpoch(), millis(), OTA_SLOT_BYTES, g_pubRel, g_pubRel, &mv);
  CHECK(s == OTA_START_REFUSED && mv == MAN_OLD_SEQ, "replayed manifest refused as old seq", "start=%d verdict=%d", (int)s, (int)mv);
  runUntil(g_wallMs + H);
  finalChecks();
  char x[96];
  snprintf(x, sizeof x, "badsig=%ld expired=%ld hw=%ld notnewer=%ld below=%ld", g_st.verdict[MAN_BADSIG], g_st.verdict[MAN_EXPIRED], g_st.verdict[MAN_WRONG_HW], g_st.verdict[MAN_NOT_NEWER], g_st.verdict[MAN_BELOW_FLOOR]);
  report("ota_bad", x);
  writeResult("ota_bad", "");
  return g_fails;
}


// ---------------------------------------------------------------- the OTA path, end to end

/* The box as shipped has ota_enabled=0. An offered manifest is then not acted on; only a signed setting turns
   it on (a badly signed one does not); then the same offer runs through to markValid and ok:<ver>. */
static int scnOtaEnable() {
  freshBox(0);
  startMock();
  ctlRelease("1.7.1");
  CHECK(g_set.ota_enabled == 0 && g_set.seq == 0, "a fresh box ships with ota_enabled=0", "ota=%d", (int)g_set.ota_enabled);
  long s0 = ctlSettings("ota_enabled=0");
  runUntil(g_wallMs + 2 * H);
  CHECK(g_net.useCtl ? (s0 > 0 && g_set.seq == (uint32_t)s0) : true, "the signed settings (ota_enabled=0) were applied", "seq=%lu srv=%ld", (unsigned long)g_set.seq, s0);
  /* The mock offers regardless; Rootstock withholds the offer from a device whose ota_enabled is 0. Either way
     nothing may start: with an offer the engine itself must refuse it, without one the server did. */
  if (g_st.otaOffers == 0) printf("      [note] the server withheld the offer while ota_enabled=0\n");
  if (g_st.otaOffers > 0) {
    ManVerdict mv = MAN_OK;
    OtaStart st = otaStartWith(g_set, g_otaBody, g_otaSig, FW, (uint32_t)simEpoch(), millis(), OTA_SLOT_BYTES, g_pubRel, g_pubRel, &mv);
    CHECK(st == OTA_START_DISABLED, "the engine itself refuses the offered manifest while ota_enabled=0", "start=%d", (int)st);
  }
  CHECK(g_st.otaStarted == 0 && !otaJob.active, "nothing started");
  CHECK(!g_ota.bootable[1] && g_ota.state[1] == ESP_OTA_IMG_UNDEFINED && g_ota.version[1].empty(), "slot 1 untouched");
  CHECK(g_st.reboots == 0 && !strcmp(FW, "1.7.0"), "still 1.7.0, no reboot");
  Srv a = srvState();
  if (g_net.useCtl) CHECK(a.chunkGets == 0, "no chunk GET", "chunk_gets=%lld", (long long)a.chunkGets);
  // enabling settings with a bad signature
  fault("badsig_settings");
  long s1 = ctlSettings("ota_enabled=1");
  long bb = g_st.setVerdict[SET_BADSIG];
  runUntil(g_wallMs + 90 * 60 * 1000ull);
  CHECK(g_st.setVerdict[SET_BADSIG] > bb, "the badly signed enabling setting was refused", "badsig=%ld", g_st.setVerdict[SET_BADSIG]);
  BoxSettings re;
  settingsLoad(re);
  CHECK(g_set.ota_enabled == 0 && re.ota_enabled == 0 && g_set.seq == (uint32_t)s0, "OTA stays off, also after a reload");
  CHECK(g_st.otaStarted == 0 && !g_ota.bootable[1] && g_st.reboots == 0, "and still nothing started");
  if (g_net.useCtl) CHECK(srvState().chunkGets == 0, "still no chunk GET");
  // the genuine enabling setting
  fault("ok");
  runUntil(g_wallMs + 90 * 60 * 1000ull, [&] { return g_set.seq == (uint32_t)s1; });
  CHECK(g_set.seq == (uint32_t)s1 && g_set.ota_enabled == 1, "the signed enabling setting applied", "seq=%lu srv=%ld", (unsigned long)g_set.seq, s1);
  if (g_net.useCtl) {
    runUntil(g_wallMs + H, [&] { return srvState().setApplied == s1; });
    CHECK(srvState().setApplied == s1 && s1 > s0, "the server sees settings_applied_seq advance", "applied=%lld", (long long)srvState().setApplied);
  }
  bool done = runOtaToEnd(5 * H);
  CHECK(done, "then the same offer ran end to end: install, reboot, trial, markValid, ok:1.7.1", "reboots=%ld", g_st.reboots);
  otaChecks();
  if (g_net.useCtl) CHECK(otaLogHas("ok:1.7.1"), "the server logged ok:1.7.1, log=%s", srvState().otaLog.c_str());
  CHECK(g_ota.bytes[1].size() > 512, "the image is in slot 1");
  runUntil(g_wallMs + H);
  finalChecks();
  report("ota_enable", "");
  writeResult("ota_enable", "");
  return g_fails;
}

/* The image is good, the new firmware fails its trial. Two ways: the link works but nothing is acked (a proven bad
   image: rolled_back, the version is never taken again), and no link at all for the 4 h cap (unproven: fail:fetch,
   not blamed, tried once more, and the second time it is blamed). */
static void resignRelease() { Preferences p; if (p.begin("ps17", false)) { p.putUInt("man_seq", 0); p.end(); } }

static int scnOtaRollback() {
  freshBox(0);
  g_ota.state[0] = ESP_OTA_IMG_VALID;   // a box that has taken an OTA before: its other slot is a validated image
  startMock();
  ctlRelease("1.7.1");
  runUntil(g_wallMs + 30 * H, [] { return g_st.reboots >= 1; });   // the offer window is 09:00-16:00 only
  CHECK(g_st.reboots == 1 && g_ota.running == 1 && trialActive(), "1.7.1 installed and on trial", "reboots=%ld", g_st.reboots);
  if (g_net.useCtl) fault("500"); else g_net.denied = false;
  runUntil(g_wallMs + 3 * H, [] { return g_st.reboots >= 2; });
  CHECK(g_st.reboots == 2 && g_ota.running == 0 && !strcmp(FW, "1.7.0"), "the trial failed: back on slot 0, 1.7.0", "reboots=%ld fw=%s", g_st.reboots, FW);
  CHECK(g_ota.rollbackCalls == 1 && g_ota.markValidCalls == 0 && g_ota.state[1] == ESP_OTA_IMG_INVALID, "rolled back by the rollback call, never marked valid", "rb=%d mv=%d", g_ota.rollbackCalls, g_ota.markValidCalls);
  { char bad[16]; CHECK(otaBadVersion(bad, sizeof bad) && !strcmp(bad, "1.7.1"), "1.7.1 recorded bad"); }
  fault("ok");
  runUntil(g_wallMs + 3 * H, [] { return otaLogHas("rolled_back:1.7.1") && !g_otaPub[0]; });
  CHECK(otaLogHas("rolled_back:1.7.1") && !g_otaPub[0], "rolled_back:1.7.1 reported and acked");
  long g0 = srvState().chunkGets;
  runUntil(g_wallMs + 12 * H);
  /* The installed manifest is also refused as a replay (its seq is now the floor), so the engine's bad-version guard
     is only reached by a re-signed release: the server publishing 1.7.1 again with a higher seq, stood in for by
     taking the floor back. */
  resignRelease();
  long bad0 = g_st.startRes[OTA_START_BAD];
  runUntil(g_wallMs + 12 * H);
  CHECK(g_st.startRes[OTA_START_BAD] > bad0, "a re-signed 1.7.1 is refused as recorded bad on every offer", "bad %ld -> %ld", bad0, g_st.startRes[OTA_START_BAD]);
  CHECK(srvState().chunkGets == g0, "and never downloaded again", "chunk_gets %lld -> %lld", (long long)g0, (long long)srvState().chunkGets);
  CHECK(g_st.reboots == 2 && g_ota.running == 0, "no further reboot or install");
  ctlRelease("1.7.3");
  runUntil(g_wallMs + 12 * H, [] { return !strcmp(FW, "1.7.3") && !trialActive() && !g_okPending && !g_otaPub[0]; });
  CHECK(!strcmp(FW, "1.7.3") && g_ota.markValidCalls == 1 && otaLogHas("ok:1.7.3"), "a strictly higher release is still taken, passes and reports ok:1.7.3", "fw=%s", FW);
  runUntil(g_wallMs + H);
  finalChecks();

  // unproven: the link never came up
  freshBox(0);
  g_ota.state[0] = ESP_OTA_IMG_VALID;   // a box that has taken an OTA before: its other slot is a validated image
  startMock();
  ctlRelease("1.7.1");
  runUntil(g_wallMs + 30 * H, [] { return g_st.reboots >= 1; });   // the offer window is 09:00-16:00 only
  g_net.linkDown = true;
  runUntil(g_wallMs + 6 * H, [] { return g_st.reboots >= 2; });
  CHECK(g_st.reboots == 2 && g_ota.running == 0 && !strcmp(FW, "1.7.0"), "no link for the 4 h cap: back on 1.7.0", "reboots=%ld", g_st.reboots);
  g_net.linkDown = false;
  runUntil(g_wallMs + 4 * H, [] { return otaLogHas("fail:fetch:1.7.1") && !g_otaPub[0]; });
  CHECK(otaLogHas("fail:fetch:1.7.1") && !otaLogHas("rolled_back"), "reported as fail:fetch:1.7.1 (unproven), not rolled_back");
  { char bad[16]; CHECK(!otaBadVersion(bad, sizeof bad), "the first unproven rollback does not blame the version"); }
  resignRelease();   // a release withdrawn for a fault is re-signed with a higher seq
  runUntil(g_wallMs + 30 * H, [] { return g_st.reboots >= 3; });
  CHECK(g_st.reboots == 3 && g_ota.running == 1, "offered again, installed again: reboots=%ld running=%d state=%d", g_st.reboots, g_ota.running, (int)g_ota.state[1]);
  g_net.linkDown = true;
  runUntil(g_wallMs + 6 * H, [] { return g_st.reboots >= 4; });
  g_net.linkDown = false;
  CHECK(g_st.reboots == 4 && g_ota.running == 0, "unproven a second time: back on 1.7.0", "reboots=%ld", g_st.reboots);
  runUntil(g_wallMs + 4 * H, [] { return otaLogHas("rolled_back:1.7.1") && !g_otaPub[0]; });
  CHECK(otaLogHas("rolled_back:1.7.1"), "the second one is blamed: rolled_back:1.7.1");
  { char bad[16]; CHECK(otaBadVersion(bad, sizeof bad) && !strcmp(bad, "1.7.1"), "1.7.1 now recorded bad"); }
  long g1 = srvState().chunkGets;
  resignRelease();
  runUntil(g_wallMs + 12 * H);
  CHECK(srvState().chunkGets == g1 && g_st.reboots == 4, "the download-trial-rollback loop stops there");
  finalChecks();

  // a box flashed over the cable and never OTA'd has no validated image to go back to: the IDF refuses the
  // rollback call (ESP_ERR_OTA_ROLLBACK_FAILED) and trial.h then keeps the image, marks it valid, and still blames and reports it
  freshBox(0);
  startMock();
  ctlRelease("1.7.1");
  runUntil(g_wallMs + 30 * H, [] { return g_st.reboots >= 1; });   // the offer window is 09:00-16:00 only
  fault("500");
  runUntil(g_wallMs + 3 * H, [] { return g_ota.rollbackCalls >= 1; });
  fault("ok");
  CHECK(g_ota.rollbackCalls == 1 && g_st.reboots == 1 && g_ota.running == 1 && !strcmp(FW, "1.7.1"), "first OTA on a serial-flashed box: the rollback call is refused, the box stays on 1.7.1: calls=%d reboots=%ld running=%d fw=%s", g_ota.rollbackCalls, g_st.reboots, g_ota.running, FW);
  runUntil(g_wallMs + H, [] { return g_ota.markValidCalls >= 1; });
  CHECK(g_ota.markValidCalls >= 1 && g_ota.state[1] == ESP_OTA_IMG_VALID, "it is then marked valid, not left to strand on a reset");
  { char bad[16]; CHECK(otaBadVersion(bad, sizeof bad) && !strcmp(bad, "1.7.1"), "1.7.1 is still recorded bad"); }
  runUntil(g_wallMs + 3 * H, [] { return otaLogHas("rolled_back:1.7.1") && !g_otaPub[0]; });
  CHECK(otaLogHas("rolled_back:1.7.1") && !g_otaPub[0], "rolled_back:1.7.1 is still reported and acked");
  long g2 = srvState().chunkGets;
  runUntil(g_wallMs + 12 * H);
  CHECK(srvState().chunkGets == g2 && g_st.reboots == 1, "no further download or reboot");
  char x[64];
  snprintf(x, sizeof x, "reboots=%ld", g_st.reboots);
  report("ota_rollback", x);
  writeResult("ota_rollback", "");
  return g_fails;
}

/* A valid manifest and a bad image: the box checks before it installs. Each case ends with nothing bootable, 1.7.0
   still running, readings still acked, the exact fail:<stage>:<ver> at the server, and the version not tried
   for ever. A higher good release is then taken. */
static void badImageCase(const char *name, const char *rel, const char *want, const std::function<void(bool)> &inject) {
  printf("  -- %s\n", name);
  freshBox(0);
  startMock();
  ctlRelease(rel);
  inject(true);
  runUntil(g_wallMs + 8 * H, [&] { return g_net.useCtl ? otaLogHas(want) : g_otaPub[0] && strstr(g_otaPub, want); });
  CHECK(g_net.useCtl ? otaLogHas(want) : (bool)strstr(g_otaPub, want), "the exact report", "want=%s", want);
  CHECK(!g_ota.bootable[1] && g_ota.state[1] == ESP_OTA_IMG_UNDEFINED && g_ota.version[1].empty(), "nothing bootable in slot 1");
  CHECK(g_st.reboots == 0 && g_ota.markValidCalls == 0 && !strcmp(FW, "1.7.0"), "still running 1.7.0");
  Srv a = srvState();
  uint32_t seqA = g_lastSeq;
  long bad0 = g_st.startRes[OTA_START_BAD];
  runUntil(g_wallMs + 8 * H);
  Srv b = srvState();
  if (g_net.useCtl) CHECK(b.ack > a.ack, "readings kept being acked meanwhile", "ack %lld -> %lld", (long long)a.ack, (long long)b.ack);
  CHECK(g_lastSeq > seqA, "and kept being taken");
  // the failure caps run on a backoff of 15 min doubling to 6 h: give it days, with the fault still on
  runUntil(g_wallMs + 96 * H, [&] { return g_st.startRes[OTA_START_BAD] > bad0; });
  inject(false);
  long c1 = srvState().chunkGets;
  runUntil(g_wallMs + 12 * H);
  CHECK(g_st.startRes[OTA_START_BAD] > bad0, "the version is recorded bad and refused on every offer: bad %ld -> %ld, res ok=%ld dis=%ld busy=%ld back=%ld ref=%ld", bad0, g_st.startRes[OTA_START_BAD], g_st.startRes[0], g_st.startRes[1], g_st.startRes[2], g_st.startRes[3], g_st.startRes[4]);
  CHECK(srvState().chunkGets == c1, "so it is not downloaded again", "chunk_gets %lld -> %lld", (long long)c1, (long long)srvState().chunkGets);
  CHECK(!g_ota.bootable[1] && g_st.reboots == 0 && !strcmp(FW, "1.7.0"), "still 1.7.0 with nothing installed");
  ctlRelease("1.7.3");
  runUntil(g_wallMs + 14 * H, [] { return !strcmp(FW, "1.7.3") && !trialActive() && !g_okPending && !g_otaPub[0]; });
  CHECK(!strcmp(FW, "1.7.3") && g_ota.markValidCalls == 1, "a higher good release then installs and passes", "fw=%s", FW);
  finalChecks();
}

static int scnOtaBadImage() {
  badImageCase("sha mismatch: one byte of a chunk flipped", "1.7.1", "fail:sha:1.7.1", [](bool on) {
    if (g_net.useCtl) fault(on ? "bad_image" : "ok"); else g_net.chunkFlip = on;
  });
  badImageCase("bad image signature, valid manifest and sha", "1.7.2", "fail:sig:1.7.2", [](bool) {});
  badImageCase("short chunks: the link drops mid download", "1.7.1", "fail:chunk:1.7.1", [](bool on) { g_net.chunkTrunc = on; });
  char x[64];
  snprintf(x, sizeof x, "reboots=%ld", g_st.reboots);
  report("ota_bad_image", x);
  writeResult("ota_bad_image", "");
  return g_fails;
}

/* Key trust. The box trusts the keys it was given (--settings-pub, --release-pub), here a throwaway FIELD set; the
   server signs with whatever its flags say. ota_trust_field runs the whole ota_enable path with field keys on both
   sides: signed settings apply and a field-signed release installs. ota_trust_release has a server whose settings are
   field-signed but whose releases come from a TEST key (1.7.4 whole, 1.7.2 only its image trailer). ota_trust_settings
   has a server signing settings with a TEST key. */
static int scnTrustRelease() {
  freshBox(0);
  startMock();
  ctlRelease("1.7.4");
  runUntil(g_wallMs + 30 * H, [] { return g_st.verdict[MAN_BADSIG] > 0; });
  CHECK(g_set.ota_enabled == 1 && g_set.seq > 0, "the field-signed settings applied, OTA is on", "ota=%d seq=%lu", (int)g_set.ota_enabled, (unsigned long)g_set.seq);
  CHECK(g_st.verdict[MAN_BADSIG] > 0 && g_lastMv == MAN_BADSIG, "a release signed by a TEST key is refused with MAN_BADSIG", "badsig=%ld last=%d", g_st.verdict[MAN_BADSIG], (int)g_lastMv);
  CHECK(g_st.otaStarted == 0 && !otaJob.active, "no download started");
  CHECK(!g_ota.bootable[1] && g_ota.state[1] == ESP_OTA_IMG_UNDEFINED && g_ota.version[1].empty(), "nothing in slot 1");
  CHECK(g_st.reboots == 0 && !strcmp(FW, "1.7.0") && !g_otaPub[0], "still 1.7.0, no report");
  if (g_net.useCtl) CHECK(srvState().chunkGets == 0 && !otaLogHas("fail"), "no chunk GET and no fail report", "chunk_gets=%lld", (long long)srvState().chunkGets);
  long a0 = g_st.okPosts;
  runUntil(g_wallMs + 4 * H);
  CHECK(g_st.okPosts > a0, "readings keep flowing");
  finalChecks();
  badImageCase("manifest field-signed, image trailer signed by a TEST key", "1.7.2", "fail:sig:1.7.2", [](bool) {});
  char x[64];
  snprintf(x, sizeof x, "reboots=%ld", g_st.reboots);
  report("ota_trust_release", x);
  writeResult("ota_trust_release", "");
  return g_fails;
}

static int scnTrustSettings() {
  freshBox(0);
  startMock();
  ctlRelease("1.7.1");
  long s1 = ctlSettings("ota_enabled=1");
  runUntil(g_wallMs + 6 * H);
  CHECK(g_st.setVerdict[SET_BADSIG] > 0, "settings signed by a TEST key are refused", "badsig=%ld", g_st.setVerdict[SET_BADSIG]);
  BoxSettings re;
  settingsLoad(re);
  CHECK(g_set.ota_enabled == 0 && g_set.seq == 0 && re.ota_enabled == 0 && re.seq == 0, "nothing applied, also after a reload", "ota=%d seq=%lu srv_seq=%ld", (int)g_set.ota_enabled, (unsigned long)g_set.seq, s1);
  runUntil(g_wallMs + 30 * H);
  CHECK(g_st.otaStarted == 0 && !g_ota.bootable[1] && g_st.reboots == 0 && !strcmp(FW, "1.7.0"), "OTA never starts, still 1.7.0");
  if (g_net.useCtl) CHECK(srvState().chunkGets == 0, "no chunk GET", "chunk_gets=%lld", (long long)srvState().chunkGets);
  finalChecks();
  char x[64];
  snprintf(x, sizeof x, "badsig=%ld", g_st.setVerdict[SET_BADSIG]);
  report("ota_trust_settings", x);
  writeResult("ota_trust_settings", "");
  return g_fails;
}

static int scnResend() {
  freshBox(0);
  startMock();
  runUntil(g_wallMs + 75 * 60 * 1000ull);
  Srv s0 = srvState();
  CHECK(s0.ack > 10, "the box had been acked before the resend", "ack=%lld", (long long)s0.ack);
  // Phase 1: resend_from at or below ack_through. The mock never says this (it asks only while its ack is
  // below N), so the sim adds it to the next reply, as a Pi does after a restore that keeps ack_through (the
  // devices.resend_from field is separate from it, PROTOCOL.md). The box has acked past N and still holds the
  // records, so queueResendFrom is the only thing that can open them again.
  long A = (long)s0.ack, N = A - 9;
  g_resendWatch = (uint32_t)A;
  g_injectResend = (uint32_t)N;
  runUntil(g_wallMs + 40 * 60 * 1000ull);
  CHECK(g_st.resendReplies >= 1, "a resend_from at or below ack_through was taken in", "resend replies=%ld", g_st.resendReplies);
  // The first re-sent batch is acked at once (the server has them all), which closes the reopened range again,
  // so only the head of N..A goes out: at least one record, and every one of them a server-side duplicate.
  CHECK(g_st.reposted >= 1, "acked records from N on were sent again", "reposted=%ld", g_st.reposted);
  CHECK(g_st.serverDups >= 1 && g_st.serverDups == g_st.reposted, "the server saw exactly those seqs again (its duplicate count)", "duplicates=%ld reposted=%ld", g_st.serverDups, g_st.reposted);
  CHECK(g_st.ackRegress == 0, "a re-sent batch never moved ack_through back");
  // Phase 2: a server that forgot everything (ack_through back to 0) and asks for N on, as the mock does.
  Srv s1 = srvState();
  long A2 = (long)s1.ack, N2 = A2 - 9;
  ctlCall("/_reset");
  ctlCall("/_time?now=" + std::to_string(simEpoch()));
  fault("resend_from=" + std::to_string(N2));
  g_st.maxAck = 0;                                  // the server's ack_through legitimately goes back to 0 here
  g_resendWatch = (uint32_t)A2;
  long rep0 = g_st.reposted;
  runUntil(g_wallMs + 2 * H);
  CHECK(g_st.reposted - rep0 >= A2 - N2 + 1, "after a server reset the records from N on were sent again", "reposted=%ld", g_st.reposted - rep0);
  fault("ok");
  finalChecks(N2 - 1);                              // only what precedes N may stay lost
  Srv s2 = srvState();
  CHECK(s2.stored >= (int64_t)g_lastSeq - (N2 - 1), "the server holds every record from N on again", "stored=%lld from=%ld", (long long)s2.stored, N2);
  char x[96];
  snprintf(x, sizeof x, "resend=%ld reposted=%ld dups=%ld", g_st.resendReplies, g_st.reposted, g_st.serverDups);
  report("resend", x);
  writeResult("resend", "");
  return g_fails;
}

static int scnCrash() {
  freshBox(0);
  startMock();
  runUntil(g_wallMs + 40 * 60 * 1000ull);
  // a panic in the comms task at the POST stage, with a coredump summary
  crumbTask(2);
  crumb(STG_POST);
  DumpSummary dump;
  memset(&dump, 0, sizeof dump);
  dump.pc = 0x400d1234;
  strcpy(dump.task, "comms");
  dump.bt[0] = 0x400d1234; dump.bt[1] = 0x400d2000; dump.bt[2] = 0x40081000;
  dump.btLen = 3;
  shimReboot();
  g_st.reboots++;
  bootBox(4, &dump, true);
  g_nextSample = g_wallMs;
  g_nextComms = g_wallMs + 45000;
  CHECK(crashPending(), "crash held after the panic reboot", "reason=%s", crashReason());
  long c0 = g_st.crashCarried;
  runUntil(g_wallMs + 2 * H);
  CHECK(g_st.crashCarried > c0, "crash carried by a record", "records=%ld", g_st.crashCarried - c0);
  CHECK(!crashPending() && g_carry.crashSeq == 0, "crash acked and cleared");
  long c1 = g_st.crashCarried;
  runUntil(g_wallMs + H);
  CHECK(g_st.crashCarried == c1, "later records carry no crash", "extra=%ld", g_st.crashCarried - c1);
  finalChecks();
  report("crash");
  writeResult("crash", "");
  return g_fails;
}

// ---------------------------------------------------------------- soak (gap G11)
struct Win { uint64_t a, b; };
static std::vector<Win> g_wins;
static bool windowExcuses(uint64_t from, uint64_t to) {
  for (auto &w : g_wins) if (w.a < to && w.b > from) return true;
  return false;
}

static int scnSoak() {
  const uint64_t DAYS = 120;
  freshBox(0xFFFFFFFFull - 15 * 60 * 1000ull);   // 15 min to the first millis() wrap
  startMock();
  g_lastMillis = millis();
  g_tl.clear();
  g_tlPos = 0;
  g_wins.clear();
  auto at = [&](double day, std::function<void()> fn) { g_tl.push_back({(uint64_t)(day * D), fn}); };
  auto win = [&](double day, double hours, std::function<void()> on, std::function<void()> off) {
    uint64_t a = (uint64_t)(day * D), b = a + (uint64_t)(hours * H);
    g_wins.push_back({a, b});
    g_tl.push_back({a, on});
    g_tl.push_back({b, off});
  };
  auto clearNet = [&] { g_net.linkDown = g_net.dns = g_net.denied = g_net.noNtp = false; fault("ok"); };
  win(3, 6, [&] { fault("500"); }, clearNet);
  win(5, 2, [&] { fault("drop_ack"); }, clearNet);
  win(7, 2, [&] { fault("trunc"); }, clearNet);
  win(9, 2, [&] { Srv s = srvState(); fault("resend_from=" + std::to_string((long)g_lastSeq + 4)); (void)s; }, clearNet);
  win(12, 3, [&] { fault("clock_skew"); }, clearNet);
  win(15, 24, [&] { g_net.noNtp = true; }, clearNet);
  win(20, 6, [&] { g_net.dns = true; }, clearNet);
  win(22, 6, [&] { g_net.denied = true; }, clearNet);
  win(30, 9 * 24, [&] { g_net.linkDown = true; }, clearNet);     // long enough to overflow the queue
  win(60, 3, [&] { fault("500"); }, clearNet);
  win(75, 4, [&] { g_net.dns = true; fault("trunc"); }, clearNet);
  win(90, 8, [&] { fault("drop_ack"); }, clearNet);
  win(101, 3, [&] { fault("clock_skew"); }, clearNet);
  // settings changes, every ~10 days, never inside a fault window
  struct SetChg { double day; const char *q; };
  std::vector<SetChg> chg = {{10.5, "u=1200&b=10"}, {20.5, "u=900&b=12"}, {45, "i=360"}, {55, "i=300&u=1200"},
                             {70, "b=8"}, {80, "b=12&u=900"}, {95, "i=420"}, {110, "i=300"}};
  std::vector<long> setSeqs;
  for (auto &c : chg) at(c.day, [&, c] { setSeqs.push_back(ctlSettings(c.q)); });
  // daily bookkeeping: queue bounds, drop counters, ack stall
  long dayChecks = 0, boundFail = 0, stallFail = 0, maxSegs = 0;
  uint64_t maxQBytes = 0;
  uint32_t seenDroppedU = 0;
  for (uint64_t d = 1; d <= DAYS; d++)
    at((double)d - 0.01, [&] {
      dayChecks++;
      uint64_t qb = 0;
      long segs = 0;
      size_t files = 0;
      for (auto &kv : g_fs.files) {
        files++;
        if (!kv.first.compare(0, 3, "/q/")) { qb += kv.second.size(); segs++; }
      }
      if (qb > maxQBytes) maxQBytes = qb;
      if (segs > maxSegs) maxSegs = segs;
      if (qb > g_fs.total || segs > Q_MAX_SEGS || files > (size_t)Q_MAX_SEGS + 16) boundFail++;
      QueueStats q = queueStats();
      if (q.dropped_unacked > seenDroppedU) seenDroppedU = q.dropped_unacked;
      if (g_wallMs - g_st.lastAdvance > D && !windowExcuses(g_st.lastAdvance, g_wallMs)) stallFail++;
    });
  std::sort(g_tl.begin(), g_tl.end(), [](const Ev &x, const Ev &y) { return x.t < y.t; });
  runUntil(DAYS * D);
  CHECK(g_rawWraps >= 2 && (uint64_t)g_st.wraps == g_rawWraps, "millis() wrapped at 2^32 ms exactly as often as the raw clock crossed it", "seen=%ld raw=%llu", g_st.wraps, (unsigned long long)g_rawWraps);
  CHECK(stallFail == 0, "ack_through advanced at least daily outside fault windows", "stalls=%ld", stallFail);
  CHECK(boundFail == 0, "queue files stayed bounded", "maxSegs=%ld maxQ=%llu of %zu", maxSegs, (unsigned long long)maxQBytes, g_fs.total);
  CHECK(g_st.dropRegress == 0, "queue drop counters never decreased");
  CHECK(seenDroppedU > 0, "the long outage forced drops (overflow path exercised)", "dropped_unacked=%lu", (unsigned long)seenDroppedU);
  CHECK(g_st.skew401 >= 1, "401 clock_skew re-posted once with ts=0", "skews=%ld", g_st.skew401);
  CHECK(g_st.resendReplies >= 1, "a resend_from ahead of the box is taken in and ignored without loss (the real resend is the resend scenario)", "resends=%ld", g_st.resendReplies);
  CHECK(g_st.settingsApplied >= (long)chg.size(), "every settings change applied", "applied=%ld of %zu", g_st.settingsApplied, chg.size());
  CHECK(g_boots < UINT32_MAX && g_boots == 1, "boot counter did not wrap", "boots=%lu", (unsigned long)g_boots);
  finalChecks((long)queueStats().dropped_unacked + 64 * g_st.reboots);   // overflow drops plus the post-reboot seq-block gap, nothing else
  if (g_net.useCtl) {
    Srv s = srvState();
    CHECK(g_set.seq == (uint32_t)s.setSeq, "box settings seq == server's", "box=%lu srv=%lld", (unsigned long)g_set.seq, (long long)s.setSeq);
    CHECK(s.stored + s.lost >= (int64_t)g_lastSeq, "every allocated seq is stored or declared lost", "stored=%lld lost=%lld alloc=%lu", (long long)s.stored, (long long)s.lost, (unsigned long)g_lastSeq);
    printf("  stored=%lld lost=%lld alloc=%lu (stored+lost-alloc=%lld)\n", (long long)s.stored, (long long)s.lost, (unsigned long)g_lastSeq, (long long)(s.stored + s.lost - (int64_t)g_lastSeq));
  }
  // counters saturate: an allocator at the ceiling stays there, never wraps to a small seq
  {
    SeqAllocator t;
    t.begin(SeqAllocator::kCeiling - 3);
    uint32_t prev = 0, last = 0;
    bool mono = true;
    for (int i = 0; i < 8; i++) { last = t.next(); if (last < prev) mono = false; prev = last; }
    CHECK(mono && last == SeqAllocator::kCeiling && t.corruptSeen(), "seq counter saturates at the ceiling, never wraps", "last=%lu", (unsigned long)last);
  }
  char x[200];
  snprintf(x, sizeof x, ",\"samples\":%ld,\"wraps\":%ld,\"max_unacked\":%lu,\"max_q_bytes\":%llu,\"max_segments\":%ld", g_st.samples, g_st.wraps, (unsigned long)g_st.maxUnacked, (unsigned long long)maxQBytes, maxSegs);
  char y[200];
  snprintf(y, sizeof y, "samples=%ld wraps=%ld maxUnacked=%lu maxQ=%llu segs=%ld", g_st.samples, g_st.wraps, (unsigned long)g_st.maxUnacked, (unsigned long long)maxQBytes, maxSegs);
  report("soak", y);
  writeResult("soak", x);
  if (!g_stateDir.empty()) {
    std::string src = g_stateDir + "/result-soak.json", dst = g_stateDir + "/result.json";
    std::string t;
    if (vecRead(src, t)) { FILE *f = fopen(dst.c_str(), "w"); if (f) { fputs(t.c_str(), f); fclose(f); } }
  }
  return g_fails;
}

// ================================================================== vectors mode (box vs Rootstock's 1.7 vectors)
#include "simvec.h"

// ================================================================== main
int main(int argc, char **argv) {
  std::string base, keyFile, setPub, relPub, scn, vecDirArg, seqFile;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    auto val = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--base") base = val();
    else if (a == "--key-file") keyFile = val();
    else if (a == "--settings-pub") setPub = val();
    else if (a == "--release-pub") relPub = val();
    else if (a == "--state-dir") g_stateDir = val();
    else if (a == "--scenario") scn = val();
    else if (a == "--device") strlcpy(DEVICE_ID, val().c_str(), sizeof DEVICE_ID);
    else if (a == "--seq0") g_prov0 = (uint32_t)strtoul(val().c_str(), nullptr, 10);
    else if (a == "--seq-file") seqFile = val();
    else if (a == "--wall-epoch") g_epoch0 = (long)time(nullptr);
    else if (a == "--no-ctl") g_net.useCtl = false;
    else if (a == "--vectors") vecDirArg = val();
    else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
  }
  if (!vecDirArg.empty()) return runVectors(vecDirArg);
  if (!seqFile.empty()) {                            // carry the seq forward across runs against one server-side device
    FILE *f = fopen(seqFile.c_str(), "r");
    unsigned long v = 0;
    if (f) { if (fscanf(f, "%lu", &v) == 1) g_prov0 = (uint32_t)v; fclose(f); }
  }
  if (base.empty() || keyFile.empty() || setPub.empty() || relPub.empty() || scn.empty()) {
    fprintf(stderr, "usage: box_sim --base URL --key-file F --settings-pub P --release-pub P --state-dir D --scenario NAME [--device ID] [--no-ctl]\n       box_sim --vectors DIR\n");
    return 2;
  }
  g_keyHex = slurp(keyFile);
  if (g_keyHex.size() != 64) { fprintf(stderr, "key file must hold 64 hex characters\n"); return 2; }
  EVP_PKEY *sp = loadPub(setPub);
  g_relEvp = loadPub(relPub);
  if (!sp || !g_relEvp || !pubPoint(sp, g_pubSet) || !pubPoint(g_relEvp, g_pubRel)) { fprintf(stderr, "cannot read the public keys\n"); return 2; }
  EVP_PKEY_free(sp);
  g_net.base = base;
  g_hostPort = base.compare(0, 7, "http://") == 0 ? base.substr(7) : base;
  g_scn = scn;
  curl_global_init(CURL_GLOBAL_DEFAULT);
  int rc = 0;
  bool needsCtl = scn == "settings" || scn == "ota" || scn == "ota_bad" || scn == "resend" || scn == "crash" || scn == "soak";
  printf("box_sim: scenario %s, device %s, base %s%s\n", scn.c_str(), DEVICE_ID, base.c_str(), g_net.useCtl ? "" : " (no mock control)");
  if (!g_net.useCtl && needsCtl && scn != "crash" && scn != "soak" && scn != "ota") {
    printf("SCENARIO %s SKIP needs the mock's control endpoints\n", scn.c_str());
  } else if (scn == "steady") rc = scnSteady();
  else if (scn == "outage") rc = scnOutage();
  else if (scn == "settings") rc = scnSettings();
  else if (scn == "ota") rc = scnOta();
  else if (scn == "ota_bad") rc = scnOtaBad();
  else if (scn == "ota_enable" || scn == "ota_trust_field") rc = scnOtaEnable();
  else if (scn == "ota_trust_release") rc = scnTrustRelease();
  else if (scn == "ota_trust_settings") rc = scnTrustSettings();
  else if (scn == "ota_rollback") rc = scnOtaRollback();
  else if (scn == "ota_bad_image") rc = scnOtaBadImage();
  else if (scn == "resend") rc = scnResend();
  else if (scn == "crash") rc = scnCrash();
  else if (scn == "soak") rc = scnSoak();
  else { fprintf(stderr, "unknown scenario %s\n", scn.c_str()); rc = 2; }
  if (rc) {
    const std::string &o = Serial.out;
    printf("--- serial tail ---\n%s\n", o.size() > 3000 ? o.substr(o.size() - 3000).c_str() : o.c_str());
  }
  if (!seqFile.empty() && g_lastSeq) {              // the next seq, whatever the verdict: the server has seen these
    FILE *f = fopen(seqFile.c_str(), "w");
    if (f) { fprintf(f, "%lu\n", (unsigned long)g_lastSeq + 1); fclose(f); }
  }
  EVP_PKEY_free(g_relEvp);
  curl_global_cleanup();
  return rc ? 1 : 0;
}
