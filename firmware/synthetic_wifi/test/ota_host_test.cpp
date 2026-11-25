/*
 * Host test for src/ota.h: the ECDSA-signed OTA manifest, the kill switch, the ota_bad
 * and replay floors in NVS, the retry backoff, the ota_state strings, and the chunked
 * download (the 1.6 scenarios moved over from link_host_test.cpp).
 *
 * Signatures come from throwaway TEST keypairs made inside this test (mbedtls), checked
 * through the pubkey-injection overloads; the default overloads must still use
 * RELEASE_PUB_K1/K2. Rootstock's manifest / ota vectors come from $PROTOCOL_DIR
 * (run_all.sh sets it; read only).
 *
 *   firmware/synthetic_wifi/test/run_all.sh ota
 *
 * Cases: manifest_ok_k1, manifest_ok_k2_backup, default_keys_are_release_keys,
 * reject_bad_sig, reject_expired, reject_wrong_hw, reject_replayed_seq,
 * reject_downgrade_below_floor, reject_not_newer, reject_too_big, parse_rejects,
 * verdict_order, out_written_only_on_ok, contract_key_names_only, min_image_size,
 * ota_disabled_refuses_offer, rolled_back_version_not_retried,
 * fetch_failure_retried_with_backoff (+ _across_millis_wrap), ota_state_strings,
 * the per-version failure counts (per stage: sig 2, sha 2, end 2, begin 3, write 3; mixed stages do
 * not stack) and the attempts count (8, written before the first byte, so a reset or a power cut
 * mid-download counts; chunk and fetch failures count too), verifier_key_self_check, NVS put
 * failures falling back to RAM,
 * size_includes_trailer, floors_saved_on_success, floor_save_failure_reported,
 * and the 1.6 download scenarios: clean, spread over loops, altered chunk, short chunk,
 * dropped link, install failure, image signature failure.
 * OTATEST_CANARY=1 adds one check that must fail.
 */
#define OTA_HOST_TEST 1                  // ota.h: otaMinImage is writable here, a const on the board
#include <openssl/evp.h>
#include <openssl/sha.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "arduino_shim.h"
#include "linkcore.h"
#include "ota.h"
#include "vectors.h"

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/ecdsa.h>
#include <mbedtls/ecp.h>
#include <mbedtls/entropy.h>
#include <mbedtls/sha256.h>

static int g_pass = 0, g_fail = 0;
static const char *g_case = "";
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #c); } } while (0)
static void beginCase(const char *n) { g_case = n; printf("== %s\n", n); }

// ---- throwaway TEST signer (never a real key) ----
struct TestKey {
  mbedtls_ecp_group grp; mbedtls_mpi d; mbedtls_ecp_point Q;
  mbedtls_entropy_context ent; mbedtls_ctr_drbg_context drbg;
  uint8_t pub[65];
  TestKey() {
    mbedtls_ecp_group_init(&grp); mbedtls_mpi_init(&d); mbedtls_ecp_point_init(&Q);
    mbedtls_entropy_init(&ent); mbedtls_ctr_drbg_init(&drbg);
    mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &ent, (const unsigned char *)"ota-test", 8);
    mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1);
    mbedtls_ecp_gen_keypair(&grp, &d, &Q, mbedtls_ctr_drbg_random, &drbg);
    size_t n = 0;
    mbedtls_ecp_point_write_binary(&grp, &Q, MBEDTLS_ECP_PF_UNCOMPRESSED, &n, pub, 65);
  }
  ~TestKey() {
    mbedtls_ctr_drbg_free(&drbg); mbedtls_entropy_free(&ent);
    mbedtls_ecp_point_free(&Q); mbedtls_mpi_free(&d); mbedtls_ecp_group_free(&grp);
  }
  std::string sign(const std::string &body) {
    uint8_t h[32], rs[64];
    mbedtls_sha256((const uint8_t *)body.data(), body.size(), h, 0);
    mbedtls_mpi r, s; mbedtls_mpi_init(&r); mbedtls_mpi_init(&s);
    mbedtls_ecdsa_sign(&grp, &r, &s, &d, h, 32, mbedtls_ctr_drbg_random, &drbg);
    mbedtls_mpi_write_binary(&r, rs, 32); mbedtls_mpi_write_binary(&s, rs + 32, 32);
    mbedtls_mpi_free(&r); mbedtls_mpi_free(&s);
    std::string hex;
    for (int i = 0; i < 64; i++) { char t[3]; snprintf(t, 3, "%02x", rs[i]); hex += t; }
    return hex;
  }
};
static TestKey *K1t, *K2t, *Kx;

static std::string hexOf(const unsigned char *d, size_t n) {
  std::string s; char b[3];
  for (size_t i = 0; i < n; i++) { snprintf(b, 3, "%02x", d[i]); s += b; }
  return s;
}
static std::string refSha(const std::string &data) {
  unsigned char d[32]; SHA256((const unsigned char *)data.data(), data.size(), d); return hexOf(d, 32);
}
static std::string refB64(const std::string &data) {
  std::string out(4 * ((data.size() + 2) / 3) + 1, '\0');
  int n = EVP_EncodeBlock((unsigned char *)&out[0], (const unsigned char *)data.data(), (int)data.size());
  out.resize(n); return out;
}
static std::string makeImage(size_t n, unsigned seed) {
  std::string s(n, '\0');
  unsigned x = seed;
  for (size_t i = 0; i < n; i++) { x = x * 1103515245u + 12345u; s[i] = (char)(x >> 16); }
  s[0] = (char)0xE9;
  return s;
}

// ------------------------------------------------------------ manifests
static const uint32_t NOW = 1795586400;            // 2026-11-25 11:30 IST, the vectors' frozen clock
static const uint32_t EXP = NOW + 30u * 86400u;
static const char *HW = "phytoplex-a-wroom32d";
static const size_t SLOT = (size_t)OTA_SLOT_BYTES;

struct Offer { std::string body, sig; };
static std::string bodyOf(const std::string &fw, const std::string &min, size_t size, const std::string &sha,
                          uint32_t seq, uint32_t exp, const std::string &hw) {
  char b[512];
  snprintf(b, sizeof b, "fw=%s;min=%s;size=%zu;sha256=%s;seq=%u;exp=%u;hw=%s", fw.c_str(), min.c_str(), size,
           sha.c_str(), seq, exp, hw.c_str());
  return b;
}
static Offer offerOf(const std::string &img, const char *ver = "1.7.1", uint32_t seq = 7, const char *min = "1.7.0",
                     uint32_t exp = EXP, TestKey *k = nullptr, const char *hw = nullptr) {
  Offer o;
  o.body = bodyOf(ver, min, img.size(), refSha(img), seq, exp, hw ? hw : HW);
  o.sig = (k ? k : K1t)->sign(o.body);
  return o;
}
static ManVerdict chk(const Offer &o, const char *running = "1.7.0", uint32_t seqFloor = 0, const char *verFloor = "",
                      uint32_t now = NOW, size_t slot = SLOT, Manifest *out = nullptr) {
  Manifest m;
  return manifestCheck(o.body.c_str(), o.sig.c_str(), running, seqFloor, verFloor, now, slot, out ? *out : m,
                       K1t->pub, K2t->pub);
}

// ------------------------------------------------------------ fake Pi + install hooks
struct FakePi {
  std::string image, version = "1.7.1";
  std::function<int(long off, long len, std::string &body)> tamper;   // return a code to override
  int calls = 0;
  bool begun = false, ended = false, aborted = false;
  std::string written;
  size_t beginSize = 0;
  int beginKey = 0;
  std::string fcAtBegin = "<unset>";          // ps17/ota_fc as it was in NVS when Update.begin was called
  long cutAfterEnd = -1;                      // >= 0: arm a power cut this many NVS/flash changes after Update.end
  bool failBegin = false, failWrite = false, failEnd = false, sigBad = false;
};
static FakePi pi;

int otaFetch(const String &path, String &out) {
  pi.calls++;
  std::string p = path.s;
  long off = -1, len = -1; char v[32] = {0};
  if (sscanf(p.c_str(), "/api/v1/firmware/chunk?v=%31[^&]&off=%ld&len=%ld", v, &off, &len) != 3) return 400;
  if (pi.version != v) return 404;
  if (off < 0 || off >= (long)pi.image.size() || len <= 0 || len > 3072) return 416;
  std::string body = refB64(pi.image.substr(off, len));
  if (pi.tamper) { int c = pi.tamper(off, len, body); if (c) return c; }
  out = String(body);
  return 200;
}
bool otaInstallBegin(size_t size, int key) {
  pi.begun = true; pi.beginSize = size; pi.beginKey = key; pi.written.clear();
  { auto it = g_nvs.find("ps17/ota_fc"); pi.fcAtBegin = it == g_nvs.end() ? "<none>" : it->second; }
  return !pi.failBegin && size <= SLOT;
}
bool otaInstallWrite(const uint8_t *p, size_t n) { if (pi.failWrite) return false; pi.written.append((const char *)p, n); return true; }
bool otaInstallEnd() {
  if (pi.failEnd || pi.sigBad) return false;
  pi.ended = true;
  if (pi.cutAfterEnd >= 0) g_fs.cutAfterOps = pi.cutAfterEnd;
  return true;
}
bool otaInstallSigBad() { return pi.sigBad; }
void otaInstallAbort() { pi.aborted = true; }

static BoxSettings ST;                       // ota_enabled = 1 (set in world(); the box's default is 0)
static ManVerdict g_mv;
static OtaStart startOf(const Offer &o, const char *running = "1.7.0", uint32_t nowMs = 1000, const BoxSettings *st = nullptr) {
  return otaStartWith(st ? *st : ST, o.body.c_str(), o.sig.c_str(), running, NOW, nowMs, SLOT, K1t->pub, K2t->pub, &g_mv);
}
static int runToEnd(int maxSteps = 500) {
  int r = 0;
  for (int i = 0; i < maxSteps; i++) { r = otaStep(ST); if (r != 0 || !otaJob.active) return r; }
  return r;
}
static void world(const std::string &img) {      // a fresh box: new Pi, empty NVS, no job, no backoff
  pi = FakePi(); pi.image = img;
  g_nvs.clear(); g_nvsFailWrites = false; g_nvsFailAfter = -1; g_millis = 0;
  otaReset();
  ST = BoxSettings();
  ST.ota_enabled = 1;                            // as if signed settings had switched OTA on
}
static std::string nvs(const char *k) { auto it = g_nvs.find(std::string("ps17/") + k); return it == g_nvs.end() ? "<none>" : it->second; }
static std::string rep() { return std::string(otaReport.c_str()); }
// ps17/ota_fc: "<ver>,<sig>,<sha>,<end>,<begin>,<write>,<attempts>"
static std::string fc(const char *ver, int sig, int sha, int end, int begin, int wr, int att) {
  char b[64]; snprintf(b, sizeof b, "%s,%d,%d,%d,%d,%d,%d", ver, sig, sha, end, begin, wr, att); return b;
}
static const uint32_t MIN15 = 15u * 60u * 1000u;
static const uint32_t DAY = 24u * 3600u * 1000u;
static const auto flipFirst = [](long off, long, std::string &body) { if (off == 0) body[10] = (body[10] == 'A' ? 'B' : 'A'); return 0; };

int main() {
  K1t = new TestKey(); K2t = new TestKey(); Kx = new TestKey();
  std::string img = makeImage(100000, 5);   // 33 chunks, the last one short

  // ===================================================== manifest
  beginCase("manifest_ok_k1");
  { Offer o = offerOf(img); Manifest m;
    CHECK(chk(o, "1.7.0", 0, "", NOW, SLOT, &m) == MAN_OK);
    CHECK(std::string(m.ver) == "1.7.1" && std::string(m.min) == "1.7.0" && std::string(m.hw) == HW);
    CHECK(m.size == img.size() && m.seq == 7 && m.expires == EXP);
    uint8_t want[32]; SHA256((const unsigned char *)img.data(), img.size(), want);
    CHECK(memcmp(m.sha, want, 32) == 0); }

  beginCase("manifest_ok_k2_backup");
  { Offer o = offerOf(img, "1.7.1", 7, "1.7.0", EXP, K2t);
    CHECK(chk(o) == MAN_OK); }

  beginCase("default_keys_are_release_keys");
  { Offer o = offerOf(img); Manifest m;
    CHECK(manifestCheck(o.body.c_str(), o.sig.c_str(), "1.7.0", 0, "", NOW, SLOT, m) == MAN_BADSIG);   // test key is not K1/K2
    CHECK(std::string(m.ver).empty()); }

  beginCase("reject_bad_sig");
  { Offer o = offerOf(img);
    Offer t = o; t.body[t.body.find("seq=7")+4] = '8';                                  // body changed after signing
    CHECK(chk(t) == MAN_BADSIG);
    CHECK(chk(offerOf(img, "1.7.1", 7, "1.7.0", EXP, Kx)) == MAN_BADSIG);               // unknown key
    Offer u = o; for (auto &c : u.sig) c = (char)toupper(c); CHECK(chk(u) == MAN_BADSIG);
    Offer s = o; s.sig = s.sig.substr(0, 126); CHECK(chk(s) == MAN_BADSIG);
    Manifest m; CHECK(manifestCheck(nullptr, o.sig.c_str(), "1.7.0", 0, "", NOW, SLOT, m, K1t->pub, K2t->pub) == MAN_BADSIG);
    CHECK(manifestCheck(o.body.c_str(), nullptr, "1.7.0", 0, "", NOW, SLOT, m, K1t->pub, K2t->pub) == MAN_BADSIG); }

  beginCase("reject_expired");
  { Offer o = offerOf(img, "1.7.1", 7, "1.7.0", NOW - 1);
    CHECK(chk(o) == MAN_EXPIRED);
    Offer e = offerOf(img, "1.7.1", 7, "1.7.0", NOW);
    CHECK(chk(e) == MAN_OK);                                                            // exp itself is still valid
    CHECK(chk(e, "1.7.0", 0, "", NOW + 1) == MAN_EXPIRED);
    CHECK(chk(offerOf(img), "1.7.0", 0, "", 0) == MAN_EXPIRED); }                        // no clock: cannot show it is fresh

  beginCase("reject_wrong_hw");
  { CHECK(chk(offerOf(img, "1.7.1", 7, "1.7.0", EXP, nullptr, "phytoplex-b-esp32cam")) == MAN_WRONG_HW);
    CHECK(chk(offerOf(img, "1.7.1", 7, "1.7.0", EXP, nullptr, "")) != MAN_OK); }

  beginCase("reject_replayed_seq");
  { Offer o = offerOf(img, "1.7.1", 7);
    CHECK(chk(o, "1.7.0", 6) == MAN_OK);
    CHECK(chk(o, "1.7.0", 7) == MAN_OLD_SEQ);
    CHECK(chk(o, "1.7.0", 8) == MAN_OLD_SEQ); }

  beginCase("reject_downgrade_below_floor");
  { Offer o = offerOf(img, "1.7.1", 7, "1.7.0");
    CHECK(chk(o, "1.7.0", 0, "1.7.1") == MAN_OK);                                       // ver == floor is fine
    CHECK(chk(o, "1.7.0", 0, "1.7.2") == MAN_BELOW_FLOOR);                              // offer is under the floor
    CHECK(chk(offerOf(img, "1.7.1", 7, "1.7.5"), "1.7.0") == MAN_BELOW_FLOOR);          // box is below the manifest's min
    CHECK(chk(offerOf(img, "1.7.1", 7, "1.7.0"), "1.7.0", 0, "") == MAN_OK); }

  beginCase("reject_not_newer");
  { Offer o = offerOf(img, "1.7.1", 7, "1.7.0");
    CHECK(chk(o, "1.7.1") == MAN_NOT_NEWER);
    CHECK(chk(o, "1.7.2") == MAN_NOT_NEWER);
    CHECK(chk(o, "1.10.0") == MAN_NOT_NEWER);
    CHECK(chk(offerOf(img, "1.10.0", 7, "1.7.0"), "1.9.9") == MAN_OK); }                 // 1.10 is after 1.9

  beginCase("reject_too_big");
  { Offer o = offerOf(img);
    CHECK(chk(o, "1.7.0", 0, "", NOW, img.size()) == MAN_OK);                           // exactly the slot
    CHECK(chk(o, "1.7.0", 0, "", NOW, img.size() - 1) == MAN_TOO_BIG); }

  beginCase("parse_rejects");
  { std::string sha = refSha(img);
    auto rej = [&](const std::string &b) { Offer o; o.body = b; o.sig = K1t->sign(b); return chk(o); };
    std::string good = bodyOf("1.7.1", "1.7.0", img.size(), sha, 7, EXP, HW);
    CHECK(rej(good) == MAN_OK);
    CHECK(rej("fw=1.7.1;min=1.7.0;size=1;sha256=" + sha + ";seq=7;exp=" + std::to_string(EXP)) == MAN_PARSE);          // hw missing
    CHECK(rej("min=1.7.0;size=1;sha256=" + sha + ";seq=7;exp=" + std::to_string(EXP) + ";hw=" + HW) == MAN_PARSE);      // fw missing
    CHECK(rej(good + ";seq=8") == MAN_PARSE);                                            // duplicate key
    CHECK(rej(bodyOf("1.7.1", "1.7.0", img.size(), sha, 7, EXP, HW) + ";") == MAN_OK);    // one trailing ';' as settings
    CHECK(rej("fw=1.7.1;min=1.7.0;size=1x;sha256=" + sha + ";seq=7;exp=" + std::to_string(EXP) + ";hw=" + HW) == MAN_PARSE);
    CHECK(rej("fw=1.7.1;min=1.7.0;size=-5;sha256=" + sha + ";seq=7;exp=" + std::to_string(EXP) + ";hw=" + HW) == MAN_PARSE);
    CHECK(rej("fw=1.7.1;min=1.7.0;size=0;sha256=" + sha + ";seq=7;exp=" + std::to_string(EXP) + ";hw=" + HW) == MAN_PARSE);
    CHECK(rej("fw=1.7.1;min=1.7.0;size=1;sha256=" + sha + ";seq=0;exp=" + std::to_string(EXP) + ";hw=" + HW) == MAN_PARSE);
    CHECK(rej("fw=1.7.1;min=1.7.0;size=1;sha256=" + sha + ";seq=7;exp=0;hw=" + HW) == MAN_PARSE);
    CHECK(rej("fw=1.7.1;min=1.7.0;size=1;sha256=" + sha + ";seq=4294967296;exp=" + std::to_string(EXP) + ";hw=" + HW) == MAN_PARSE);
    CHECK(rej("fw=1.7.1;min=1.7.0;size=4294967296;sha256=" + sha + ";seq=7;exp=" + std::to_string(EXP) + ";hw=" + HW) == MAN_PARSE);
    std::string up = sha; up[0] = 'A';
    CHECK(rej("fw=1.7.1;min=1.7.0;size=1;sha256=" + up + ";seq=7;exp=" + std::to_string(EXP) + ";hw=" + HW) == MAN_PARSE);  // upper case
    CHECK(rej("fw=1.7.1;min=1.7.0;size=1;sha256=" + sha.substr(1) + ";seq=7;exp=" + std::to_string(EXP) + ";hw=" + HW) == MAN_PARSE);
    CHECK(rej("fw=latest;min=1.7.0;size=1;sha256=" + sha + ";seq=7;exp=" + std::to_string(EXP) + ";hw=" + HW) == MAN_PARSE);
    CHECK(rej("fw=1.7.1;min=x;size=1;sha256=" + sha + ";seq=7;exp=" + std::to_string(EXP) + ";hw=" + HW) == MAN_PARSE);
    CHECK(rej("fw=1.7.1;min=1.7.0;size=1;sha256=" + sha + ";seq=7;exp=" + std::to_string(EXP) + ";hw=" + std::string(40, 'h')) == MAN_PARSE);
    CHECK(rej(good + ";extra=1") == MAN_OK);                                             // an unknown key is ignored (signed anyway)
    CHECK(rej(std::string(400, 'x')) == MAN_PARSE);                                      // over the body cap (signed, still refused)
    CHECK(rej("") == MAN_PARSE);
    CHECK(rej("fwhatever") == MAN_PARSE); }

  beginCase("contract_key_names_only");
  { // Rootstock's contract names the keys fw and sha256. The plan's shorter v and sha are not accepted,
    // alone or beside the real ones.
    std::string sha = refSha(img);
    std::string tail = ";seq=7;exp=" + std::to_string(EXP) + ";hw=" + HW;
    auto go = [&](const std::string &b) { Offer o; o.body = b; o.sig = K1t->sign(b); Manifest m; ManVerdict v = chk(o, "1.7.0", 0, "", NOW, SLOT, &m); return std::make_pair(v, std::string(m.ver)); };
    auto r1 = go("fw=1.7.1;min=1.7.0;size=1000;sha256=" + sha + tail);
    CHECK(r1.first == MAN_OK && r1.second == "1.7.1");
    CHECK(go("v=1.7.1;min=1.7.0;size=1000;sha=" + sha + tail).first == MAN_PARSE);
    CHECK(go("v=1.7.1;min=1.7.0;size=1000;sha256=" + sha + tail).first == MAN_PARSE);       // v for fw
    CHECK(go("fw=1.7.1;min=1.7.0;size=1000;sha=" + sha + tail).first == MAN_PARSE);         // sha for sha256
    CHECK(go("v=1.7.1;fw=1.7.1;min=1.7.0;size=1000;sha256=" + sha + tail).first == MAN_OK); // an extra name is just an unknown key
    Manifest m;
    CHECK(manifestParseBody(("fw=1.7.1;min=1.7.0;size=1000;sha256=" + sha + tail).c_str(), m));
    CHECK(!manifestParseBody(("v=1.7.1;min=1.7.0;size=1000;sha=" + sha + tail).c_str(), m)); }

  beginCase("min_image_size");
  { // A real image is an app binary plus the 512-byte signature trailer, so a size of 512 or less cannot be one.
    CHECK(otaMinImage == 513);                                                           // the default
    std::string sha = refSha(img);
    auto go = [&](size_t size) { Offer o; o.body = bodyOf("1.7.1", "1.7.0", size, sha, 7, EXP, HW); o.sig = K1t->sign(o.body); return chk(o); };
    CHECK(go(1) == MAN_PARSE && go(25) == MAN_PARSE && go(511) == MAN_PARSE && go(512) == MAN_PARSE);
    CHECK(go(513) == MAN_OK && go(100000) == MAN_OK);
    Manifest m;
    CHECK(!manifestParseBody(bodyOf("1.7.1", "1.7.0", 512, sha, 7, EXP, HW).c_str(), m));
    CHECK(manifestParseBody(bodyOf("1.7.1", "1.7.0", 513, sha, 7, EXP, HW).c_str(), m) && m.size == 513);
    world(img);
    Offer o; o.body = bodyOf("1.7.1", "1.7.0", 512, sha, 7, EXP, HW); o.sig = K1t->sign(o.body);
    CHECK(startOf(o) == OTA_START_REFUSED && g_mv == MAN_PARSE && !otaJob.active && !pi.begun);
    // The Rootstock vectors carry 25-byte stand-in images and the cases below use small ones: they
    // run with the floor lowered, so each still tests the thing it names.
    otaMinImage = 1; }

  beginCase("verdict_order");
  { // length/sig, parse, hw, expiry, seq, floor, newer, size. Each case breaks everything after the one under test.
    std::string sha = refSha(img);
    Manifest m;
    Offer all = offerOf(img, "1.0.0", 1, "9.9.9", 5, nullptr, "other-hw");           // wrong hw + expired + old + floor + not newer + big
    CHECK(manifestCheck(all.body.c_str(), all.sig.c_str(), "1.7.0", 99, "2.0.0", NOW, 10, m, K1t->pub, K2t->pub) == MAN_WRONG_HW);
    Offer e = offerOf(img, "1.0.0", 1, "9.9.9", 5);
    CHECK(manifestCheck(e.body.c_str(), e.sig.c_str(), "1.7.0", 99, "2.0.0", NOW, 10, m, K1t->pub, K2t->pub) == MAN_EXPIRED);
    Offer s = offerOf(img, "1.0.0", 1, "9.9.9");
    CHECK(manifestCheck(s.body.c_str(), s.sig.c_str(), "1.7.0", 99, "2.0.0", NOW, 10, m, K1t->pub, K2t->pub) == MAN_OLD_SEQ);
    CHECK(manifestCheck(s.body.c_str(), s.sig.c_str(), "1.7.0", 0, "2.0.0", NOW, 10, m, K1t->pub, K2t->pub) == MAN_BELOW_FLOOR);
    Offer n = offerOf(img, "1.6.0", 1, "1.0.0");
    CHECK(manifestCheck(n.body.c_str(), n.sig.c_str(), "1.7.0", 0, "", NOW, 10, m, K1t->pub, K2t->pub) == MAN_NOT_NEWER);
    Offer b = offerOf(img, "1.8.0", 1, "1.0.0");
    CHECK(manifestCheck(b.body.c_str(), b.sig.c_str(), "1.7.0", 0, "", NOW, 10, m, K1t->pub, K2t->pub) == MAN_TOO_BIG);
    Offer bs = all; bs.sig = Kx->sign(all.body);                                      // bad sig wins over everything
    CHECK(manifestCheck(bs.body.c_str(), bs.sig.c_str(), "1.7.0", 99, "2.0.0", NOW, 10, m, K1t->pub, K2t->pub) == MAN_BADSIG);
    std::string junk = "no equals here";                                              // signed junk: PARSE before hw etc.
    CHECK(manifestCheck(junk.c_str(), K1t->sign(junk).c_str(), "1.7.0", 0, "", NOW, SLOT, m, K1t->pub, K2t->pub) == MAN_PARSE); }

  beginCase("out_written_only_on_ok");
  { Manifest m; memset(&m, 0, sizeof m); strcpy(m.ver, "keep");
    Offer o = offerOf(img, "1.7.1", 7, "1.7.0", NOW - 1);
    CHECK(chk(o, "1.7.0", 0, "", NOW, SLOT, &m) == MAN_EXPIRED && std::string(m.ver) == "keep" && m.seq == 0);
    Offer p = offerOf(img);
    CHECK(chk(p, "1.7.0", 0, "", NOW, 10, &m) == MAN_TOO_BIG && std::string(m.ver) == "keep");
    CHECK(chk(p, "1.7.0", 0, "", NOW, SLOT, &m) == MAN_OK && std::string(m.ver) == "1.7.1"); }

  // ===================================================== Rootstock vectors
  beginCase("manifest_vectors");
  { bool dirOk = false;
    std::vector<JsonDocument> sg = vecLoad("sign-manifest-", &dirOk);
    CHECK(dirOk && sg.size() == 3);
    uint8_t k1[65], k2[65];
    CHECK(vecPub("ota-k1.pub.pem", k1) && vecPub("ota-k2.pub.pem", k2));
    int n = 0;
    for (auto &d : sg) {
      std::string body = d["body"] | "", sig = d["sig_hex"] | "", pubName = d["pub"] | "";
      bool expect = d["expect"] | false;
      uint8_t pub[65];
      CHECK(vecPub(pubName, pub));
      Manifest m;
      // the vector's key alone must decide; both slots hold it so a K1/K2 mix-up cannot hide
      ManVerdict v = manifestCheck(body.c_str(), sig.c_str(), "1.7.0", 0, "", NOW, SLOT, m, pub, pub);
      CHECK(expect ? v == MAN_OK : v == MAN_BADSIG);
      if (expect) {
        CHECK(manifestCheck(body.c_str(), sig.c_str(), "1.7.0", 0, "", NOW, SLOT, m, k1, k2) == MAN_OK);   // either slot order
        CHECK(manifestCheck(body.c_str(), sig.c_str(), "1.7.0", 0, "", NOW, SLOT, m, k2, k1) == MAN_OK);
        CHECK(std::string(m.ver) == "1.7.1" && m.size == 25 && strcmp(m.hw, HW) == 0 && m.expires == 1798178400);
      }
      n++;
    }
    printf("  %d manifest sign vectors\n", n);
    std::vector<JsonDocument> kv = vecLoad("kv-encode-manifest", &dirOk);
    CHECK(dirOk && kv.size() == 1);
    for (auto &d : kv) {
      std::string body = d["expect"] | "";
      Manifest m;
      CHECK(manifestParseBody(body.c_str(), m));
      JsonObjectConst v = d["values"].as<JsonObjectConst>();
      CHECK(std::string(m.ver) == (const char *)(v["fw"] | "") && std::string(m.min) == (const char *)(v["min"] | ""));
      CHECK(std::string(m.hw) == (const char *)(v["hw"] | "") && m.size == (uint32_t)(v["size"] | 0));
      CHECK(m.seq == (uint32_t)(v["seq"] | 0) && m.expires == (uint32_t)(v["exp"] | 0));
      CHECK(hexOf(m.sha, 32) == (const char *)(v["sha256"] | ""));
    }
  }

  beginCase("ota_vectors");
  { bool dirOk = false;
    uint8_t k1[65], k2[65];
    CHECK(vecPub("ota-k1.pub.pem", k1) && vecPub("ota-k2.pub.pem", k2));
    int seen = 0, rel = 0;
    for (const char *pre : {"ota-", "reply-ota-"}) {
      std::vector<JsonDocument> vs = vecLoad(pre, &dirOk);
      CHECK(dirOk);
      for (auto &d : vs) {
        seen++;
        uint32_t now = d["now"] | 0u;
        std::string id = d["id"] | "";
        for (JsonObjectConst r : d["state"]["releases"].as<JsonArrayConst>()) {
          std::string body = r["manifest_body"] | "", sig = r["manifest_sig"] | "", b64 = r["image_b64"] | "";
          Manifest m;
          ManVerdict v = manifestCheck(body.c_str(), sig.c_str(), "1.7.0", 0, "", now, SLOT, m, k1, k2);
          if (v != MAN_OK) { printf("  FAIL vector %s verdict %d\n", id.c_str(), (int)v); g_fail++; continue; }
          g_pass++; rel++;
          CHECK(std::string(m.ver) == (const char *)(r["fw"] | "") && m.seq == (uint32_t)(r["seq"] | 0));
          if (!b64.empty()) {                                       // the served image: hash and size are what the manifest signs
            std::vector<uint8_t> raw(b64.size());
            long got = b64decode(b64.c_str(), b64.size(), raw.data(), raw.size());
            CHECK(got == (long)m.size);
            uint8_t h[32]; SHA256(raw.data(), (size_t)got, h);
            CHECK(memcmp(h, m.sha, 32) == 0);
            // and the whole path: offer -> download -> install -> floors, against this very image
            world(std::string((char *)raw.data(), (size_t)got));
            pi.version = m.ver;
            CHECK(otaStartWith(ST, body.c_str(), sig.c_str(), "1.7.0", now, 1000, SLOT, k1, k2, &g_mv) == OTA_START_OK);
            CHECK(runToEnd() == 1 && pi.written == pi.image && pi.beginSize == (size_t)got);
          }
        }
        // ota_state strings the box sends in these vectors must be exactly what the formatter produces
        std::string req = d["request"]["body"] | "";
        JsonDocument rd;
        if (!req.empty() && !deserializeJson(rd, req) && rd.is<JsonArray>()) {
          JsonVariantConst os = rd[0]["ota_state"];
          if (os.is<const char *>()) {
            std::string s = os.as<const char *>(), fmt;
            char out[48];
            if (s.compare(0, 3, "ok:") == 0) { otaStateFormat(out, sizeof out, OTA_ST_OK, OTA_STG_FETCH, s.c_str() + 3); fmt = out; }
            else if (s.compare(0, 12, "rolled_back:") == 0) { otaStateFormat(out, sizeof out, OTA_ST_ROLLED_BACK, OTA_STG_FETCH, s.c_str() + 12); fmt = out; }
            else if (s.compare(0, 5, "fail:") == 0) {
              size_t c2 = s.find(':', 5);
              std::string stg = s.substr(5, c2 - 5), ver = s.substr(c2 + 1);
              const char *names[] = {"fetch", "sig", "sha", "begin", "chunk", "write", "end"};
              for (int i = 0; i < 7; i++) if (stg == names[i]) { otaStateFormat(out, sizeof out, OTA_ST_FAIL, (OtaStage)i, ver.c_str()); fmt = out; }
            }
            CHECK(fmt == s);
          } else if (os.isNull()) {
            char out[8]; otaStateFormat(out, sizeof out, OTA_ST_NONE, OTA_STG_FETCH, "");
            CHECK(std::string(out) == "null");
          }
        }
      }
    }
    printf("  %d ota vectors, %d releases checked\n", seen, rel);
    CHECK(seen >= 20 && rel >= 8);
  }

  // ===================================================== kill switch
  beginCase("ota_disabled_refuses_offer");
  { world(img);
    Offer o = offerOf(img);
    ST.ota_enabled = 0;
    CHECK(startOf(o) == OTA_START_DISABLED);
    CHECK(!otaJob.active && pi.calls == 0 && !pi.begun && rep().empty());
    CHECK(otaStep(ST) == 0 && pi.calls == 0 && !pi.begun);                       // nothing to step
    ST.ota_enabled = 1;
    CHECK(startOf(o) == OTA_START_OK && otaJob.active);                          // the same offer, switch on: taken
    // switched off in the middle of a download: it stops, cleanly, and nothing is blamed on the version
    CHECK(otaStep(ST, 0) == 0 && otaJob.active && pi.begun);                     // a zero budget: begun, no chunk fetched
    int callsBefore = pi.calls;
    ST.ota_enabled = 0;
    CHECK(otaStep(ST) == 0 && !otaJob.active && pi.aborted && pi.calls == callsBefore && rep().empty());
    CHECK(nvs("ota_bad") == "<none>" && nvs("man_seq") == "<none>");
    ST.ota_enabled = 1;
    pi.aborted = false;
    CHECK(startOf(o) == OTA_START_OK && runToEnd() == 1 && pi.written == img);   // back on: the offer is still good
    // an unsigned or bad offer is not looked at while off (no verdict, no cost)
    world(img); ST.ota_enabled = 0;
    Offer bad; bad.body = "junk"; bad.sig = "00";
    g_mv = MAN_OK;
    CHECK(startOf(bad) == OTA_START_DISABLED && g_mv == MAN_OK); }

  // ===================================================== ota_bad
  beginCase("rolled_back_version_not_retried");
  { world(img);
    Offer o = offerOf(img, "1.7.1", 7);
    CHECK(startOf(o) == OTA_START_OK && runToEnd() == 1);
    // trial: the new image rolled back (Task 7 / the boot path calls otaMarkBad)
    CHECK(otaMarkBad("1.7.1"));
    CHECK(nvs("ota_bad") == "1.7.1");
    otaReset(); shimReboot(); pi = FakePi(); pi.image = img;                     // a reboot: RAM gone, NVS stays
    pi.calls = 0;
    // same version offered again (same manifest, or a re-signed one with a higher seq): never downloaded
    CHECK(startOf(o) != OTA_START_OK);
    Offer again = offerOf(img, "1.7.1", 9);
    CHECK(startOf(again) == OTA_START_BAD && !otaJob.active && pi.calls == 0 && !pi.begun);
    // lower than the bad one: also never taken (bad is 1.7.3, the box runs 1.7.0, 1.7.2 is offered)
    CHECK(otaMarkBad("1.7.3") && nvs("ota_bad") == "1.7.3");
    Offer lower = offerOf(img, "1.7.2", 10, "1.7.0");
    CHECK(startOf(lower, "1.7.0") == OTA_START_BAD && g_mv == MAN_OK);               // a good manifest, refused as bad
    CHECK(pi.calls == 0 && !otaJob.active);
    // a strictly higher version is taken
    Offer next = offerOf(img, "1.7.4", 11);
    pi.version = "1.7.4";
    CHECK(startOf(next) == OTA_START_OK && runToEnd() == 1 && pi.written == img);
    CHECK(otaMarkBad("1.7.4") && nvs("ota_bad") == "1.7.4");
    CHECK(otaMarkBad("1.7.1") && nvs("ota_bad") == "1.7.4");                     // the highest bad one is kept
    char b[16]; CHECK(otaBadVersion(b, sizeof b) && std::string(b) == "1.7.4");
    CHECK(!otaMarkBad("junk") && !otaMarkBad(nullptr) && nvs("ota_bad") == "1.7.4"); }

  beginCase("rolled_back_version_not_retried: sha and sig failures are recorded");
  { world(img);
    const uint32_t MIN15 = 15u * 60u * 1000u;
    pi.tamper = [](long off, long, std::string &body) { if (off == 3072 * 7) body[10] = (body[10] == 'A' ? 'B' : 'A'); return 0; };
    Offer o = offerOf(img, "1.7.1", 7);
    CHECK(startOf(o) == OTA_START_OK && runToEnd() == -1);
    CHECK(rep() == "fail:sha:1.7.1" && nvs("ota_bad") == "<none>");                  // the first sha failure is only counted
    g_millis += MIN15 + 1;
    CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == -1);   // the second one marks it
    CHECK(rep() == "fail:sha:1.7.1" && nvs("ota_bad") == "1.7.1" && nvs("man_seq") == "<none>");
    otaReset(); pi.tamper = nullptr; pi.calls = 0;
    CHECK(startOf(o) != OTA_START_OK && startOf(offerOf(img, "1.7.1", 8)) == OTA_START_BAD && pi.calls == 0);
    // the image signature failing at the end is a "sig" failure and also recorded
    world(img); pi.sigBad = true;
    CHECK(startOf(offerOf(img, "1.7.1", 7)) == OTA_START_OK && runToEnd() == -1);
    CHECK(rep() == "fail:sig:1.7.1" && nvs("ota_bad") == "<none>" && pi.aborted && !pi.ended);   // sig cap is 2
    g_millis += MIN15 + 1;
    CHECK(startOf(offerOf(img, "1.7.1", 7), "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == -1);
    CHECK(rep() == "fail:sig:1.7.1" && nvs("ota_bad") == "1.7.1");
    // a failed save of ota_bad still stops a retry in this boot
    world(img); g_nvsFailAfter = 4; pi.sigBad = true;      // att, sig count, att, sig count work; the ota_bad put fails
    CHECK(startOf(offerOf(img, "1.7.1", 7)) == OTA_START_OK && runToEnd() == -1);
    g_millis += MIN15 + 1;
    CHECK(startOf(offerOf(img, "1.7.1", 7), "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == -1);
    pi.calls = 0;
    CHECK(startOf(offerOf(img, "1.7.1", 7), "1.7.0", (uint32_t)g_millis + DAY) == OTA_START_BAD && pi.calls == 0); }

  // ===================================================== backoff
  beginCase("fetch_failure_retried_with_backoff");
  { world(img);
    const uint32_t MIN15 = 15u * 60u * 1000u;
    Offer o = offerOf(img, "1.7.1", 7);
    pi.tamper = [](long, long, std::string &) { return 503; };
    uint32_t t = 100000;
    CHECK(startOf(o, "1.7.0", t) == OTA_START_OK);
    CHECK(runToEnd() == -1 && rep() == "fail:fetch:1.7.1");
    CHECK(nvs("ota_bad") == "<none>");                                          // transient: never marked bad
    CHECK(otaBackoffMs() == MIN15);
    uint32_t f1 = (uint32_t)g_millis;                                            // failure time (clock did not move)
    CHECK(startOf(o, "1.7.0", f1 + MIN15 - 1) == OTA_START_BACKOFF);
    CHECK(startOf(o, "1.7.0", f1 + MIN15) == OTA_START_OK);                      // second try after 15 min: fails again
    g_millis = f1 + MIN15;                                                       // the engine stamps a failure with millis()
    CHECK(runToEnd() == -1);
    CHECK(otaBackoffMs() == 2 * MIN15);                                          // doubled
    uint32_t f2 = (uint32_t)g_millis;                                            // the 2nd failure happened at f2
    CHECK(startOf(o, "1.7.0", f2 + 2 * MIN15 - 1) == OTA_START_BACKOFF);
    CHECK(startOf(o, "1.7.0", f2 + 2 * MIN15) == OTA_START_OK);
    // drive the ladder properly: each failure at its own time
    world(img); pi.tamper = [](long, long, std::string &) { return 503; };
    uint32_t want[] = {MIN15, 2 * MIN15, 4 * MIN15, 8 * MIN15, 16 * MIN15, 24 * MIN15, 24 * MIN15, 24 * MIN15};
    for (int i = 0; i < 8; i++) {
      otaFailClear();                                                // the 8-attempt cap has its own tests; this is the ladder
      g_millis += (i ? want[i - 1] : 0) + 1000;                                   // wait the previous backoff out
      CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK);
      CHECK(runToEnd() == -1);
      CHECK(otaBackoffMs() == want[i]);
      uint32_t at = (uint32_t)g_millis;
      CHECK(startOf(o, "1.7.0", at + want[i] - 1) == OTA_START_BACKOFF);
      CHECK(startOf(o, "1.7.0", at + want[i]) == OTA_START_OK);                  // the first instant it is allowed again
      otaDropJob();                                                  // drop the job just started, keep the backoff
    }
    CHECK(otaBackoffMs() == 24 * MIN15 && want[7] == 6u * 3600u * 1000u);        // the cap is 6 h
    // a short, valid chunk reply that never decodes is a "chunk" failure, same rules
    world(img); pi.tamper = [](long off, long, std::string &body) { if (off == 0) body.resize(100); return 0; };
    CHECK(startOf(o) == OTA_START_OK && runToEnd() == -1 && rep() == "fail:chunk:1.7.1" && nvs("ota_bad") == "<none>");
    CHECK(otaBackoffMs() == MIN15);
    // success resets the ladder
    world(img); pi.tamper = [](long, long, std::string &) { return 503; };
    CHECK(startOf(o) == OTA_START_OK && runToEnd() == -1 && otaBackoffMs() == MIN15);
    g_millis += MIN15; pi.tamper = nullptr;
    CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == 1);
    CHECK(otaBackoffMs() == 0);
    otaReset(); g_nvs.clear(); pi.tamper = [](long, long, std::string &) { return 503; };
    CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == -1 && otaBackoffMs() == MIN15); }

  beginCase("fetch_failure_retried_with_backoff_across_millis_wrap");
  { world(img);
    const uint32_t MIN15 = 15u * 60u * 1000u;
    Offer o = offerOf(img, "1.7.1", 7);
    g_millis = 0xFFFFFF00UL;                                                     // 256 ms before the 32-bit wrap
    pi.tamper = [](long, long, std::string &) { return 503; };
    CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK);
    CHECK(runToEnd() == -1);
    uint32_t f = (uint32_t)g_millis;
    CHECK(f == 0xFFFFFF00u);
    CHECK(f + MIN15 < f);                                                        // the deadline itself wrapped
    CHECK(startOf(o, "1.7.0", f + 100) == OTA_START_BACKOFF);                    // 100 ms after: still before the wrap
    CHECK(startOf(o, "1.7.0", f + 1000) == OTA_START_BACKOFF);                   // 1 s after: past it
    CHECK(startOf(o, "1.7.0", f + 300) == OTA_START_BACKOFF);                    // just past the wrap
    CHECK(startOf(o, "1.7.0", f + MIN15 - 1) == OTA_START_BACKOFF);
    CHECK(startOf(o, "1.7.0", f + MIN15) == OTA_START_OK);
    // second failure straddling the wrap, then the 30 min wait
    pi.tamper = [](long, long, std::string &) { return 503; };
    g_millis = (unsigned long)f + MIN15;                                          // beyond 2^32 in the 64-bit shim; the box sees a small number
    CHECK(runToEnd() == -1 && otaBackoffMs() == 2 * MIN15);
    uint32_t f2 = (uint32_t)g_millis;
    CHECK(startOf(o, "1.7.0", f2 + 2 * MIN15 - 1) == OTA_START_BACKOFF);
    CHECK(startOf(o, "1.7.0", f2 + 2 * MIN15) == OTA_START_OK); }

  // ===================================================== per-version failure counts
  // NVS ps17/ota_fc = "<ver>,<sig>,<sha>,<end>,<begin>,<write>,<attempts>", one count per stage, so
  // different failures never stack. Caps: sig 2, sha 2, end 2, begin 3, write 3; at its stage's cap the
  // version is recorded bad. Below it the failure arms the backoff and the version is tried again.
  // "attempts" is bumped before every Update.begin (the first byte): 8 uncompleted ones stop the version.
  beginCase("stage_caps_then_marked_bad");
  { world(img); pi.failEnd = true;
    Offer o = offerOf(img, "1.7.1", 7);
    CHECK(startOf(o) == OTA_START_OK && runToEnd() == -1 && rep() == "fail:end:1.7.1");
    CHECK(nvs("ota_fc") == fc("1.7.1", 0, 0, 1, 0, 0, 1) && nvs("ota_bad") == "<none>" && pi.aborted);
    CHECK(otaBackoffMs() == MIN15);
    pi.aborted = false; g_millis += MIN15 + 1;
    CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == -1 && rep() == "fail:end:1.7.1");
    CHECK(nvs("ota_bad") == "1.7.1" && pi.aborted);                                  // the second end failure is the cap
    g_millis += DAY; pi.calls = 0;
    CHECK(startOf(offerOf(img, "1.7.1", 9), "1.7.0", (uint32_t)g_millis) == OTA_START_BAD && pi.calls == 0);
    // begin and write allow three
    for (int w = 0; w < 2; w++) {
      world(img); (w ? pi.failWrite : pi.failBegin) = true;
      const char *stg = w ? "fail:write:1.7.1" : "fail:begin:1.7.1";
      for (int i = 1; i <= 3; i++) {
        g_millis += DAY;
        CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == -1 && rep() == stg);
        CHECK(nvs("ota_fc") == (w ? fc("1.7.1", 0, 0, 0, 0, i, i) : fc("1.7.1", 0, 0, 0, i, 0, i)));
        CHECK(nvs("ota_bad") == (i < 3 ? "<none>" : "1.7.1"));
      }
    }
    // sig and sha allow two
    for (int w = 0; w < 2; w++) {
      world(img); if (w) pi.tamper = flipFirst; else pi.sigBad = true;
      for (int i = 1; i <= 2; i++) {
        g_millis += DAY;
        CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == -1);
        CHECK(nvs("ota_fc") == (w ? fc("1.7.1", 0, i, 0, 0, 0, i) : fc("1.7.1", i, 0, 0, 0, 0, i)));
        CHECK(nvs("ota_bad") == (i < 2 ? "<none>" : "1.7.1"));
      }
    } }

  beginCase("mixed_stage_failures_do_not_stack");
  { world(img);
    Offer o = offerOf(img, "1.7.1", 7);
    auto go = [&](const char *want) { g_millis += DAY; CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == -1 && rep() == want); };
    pi.failBegin = true; go("fail:begin:1.7.1"); go("fail:begin:1.7.1");              // two begin failures ...
    pi.failBegin = false; pi.failWrite = true; go("fail:write:1.7.1");                // ... then one write failure
    CHECK(nvs("ota_bad") == "<none>" && nvs("ota_fc") == fc("1.7.1", 0, 0, 0, 2, 1, 3));
    pi.failWrite = false; pi.failEnd = true; go("fail:end:1.7.1");                    // one end ...
    pi.failEnd = false; pi.tamper = flipFirst; go("fail:sha:1.7.1");                  // ... one sha
    CHECK(nvs("ota_bad") == "<none>" && nvs("ota_fc") == fc("1.7.1", 0, 1, 1, 2, 1, 5));
    pi.tamper = nullptr; g_millis += DAY;                                             // and the version still installs
    CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == 1 && pi.written == img);
    CHECK(nvs("ota_fc") == "<none>" && nvs("ota_bad") == "<none>"); }

  beginCase("sha_failure_once_retried_twice_marked_bad");
  { world(img);
    pi.tamper = flipFirst;
    Offer o = offerOf(img, "1.7.1", 7);
    CHECK(startOf(o) == OTA_START_OK && runToEnd() == -1);
    CHECK(rep() == "fail:sha:1.7.1" && nvs("ota_bad") == "<none>" && nvs("ota_fc") == fc("1.7.1", 0, 1, 0, 0, 0, 1));
    CHECK(startOf(o, "1.7.0", (uint32_t)g_millis + MIN15 - 1) == OTA_START_BACKOFF);   // one strike still waits
    pi.tamper = nullptr; g_millis += MIN15;                                           // a clean copy on the retry installs
    CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == 1 && pi.written == img);
    CHECK(nvs("ota_fc") == "<none>" && nvs("ota_bad") == "<none>");                  // success wipes the counts
    world(img); pi.tamper = flipFirst;                                                // two bad copies in a row: marked
    CHECK(startOf(o) == OTA_START_OK && runToEnd() == -1);
    g_millis += MIN15;
    CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == -1);
    CHECK(nvs("ota_bad") == "1.7.1");
    CHECK(startOf(o, "1.7.0", (uint32_t)g_millis + DAY) == OTA_START_BAD); }

  // The order that makes a reset count: 1. the attempt is written to NVS, 2. Update.begin, 3. the first byte
  // is fetched. A reset, brownout, watchdog or power cut anywhere after step 1 leaves the attempt on flash.
  // It is cleared only after Update.end succeeded and man_seq/ver_floor were saved (a cut between those leaves
  // a stale count for a version that is now running; it is dropped when another version is offered).
  beginCase("attempt_written_before_first_byte");
  { world(img);
    Offer o = offerOf(img, "1.7.1", 7);
    CHECK(startOf(o) == OTA_START_OK && nvs("ota_fc") == "<none>");                  // an offer alone is not an attempt
    CHECK(otaStep(ST, 0) == 0 && pi.begun && pi.calls == 0);                         // begun, no byte fetched
    CHECK(pi.fcAtBegin == fc("1.7.1", 0, 0, 0, 0, 0, 1));                            // already on flash when Update.begin ran
    // a manifest that is refused, or an offer that is dropped before the download starts, is no attempt
    world(img);
    for (int i = 0; i < 12; i++) { CHECK(startOf(o) == OTA_START_OK); otaDropJob(); }
    CHECK(startOf(offerOf(img, "1.7.1", 7, "1.7.0", EXP, Kx)) == OTA_START_REFUSED);
    CHECK(startOf(offerOf(img, "1.7.1", 7, "1.7.0", NOW - 1)) == OTA_START_REFUSED);
    CHECK(nvs("ota_fc") == "<none>" && nvs("ota_bad") == "<none>");
    // one attempt spread over several loops is still one attempt
    world(img);
    pi.tamper = [](long, long, std::string &) { g_millis += 5000; return 0; };
    CHECK(startOf(o) == OTA_START_OK);
    int loops = 0, r = 0;
    while ((r = otaStep(ST)) == 0 && otaJob.active && loops < 100) loops++;
    CHECK(r == 1 && loops >= 2); }

  beginCase("reset_mid_download_counts_eight_stops");
  { Offer o;
    auto cutAt5 = [](long off, long, std::string &) -> int { if (off == 3072 * 5) throw PowerCut(); return 0; };
    auto cycle = [&](int i) {                                    // offer, start the download, lose power at chunk 5, boot again
      CHECK(startOf(o, "1.7.0", 1000) == OTA_START_OK);
      pi.tamper = cutAt5;
      bool cut = false;
      try { runToEnd(); } catch (const PowerCut &) { cut = true; }
      CHECK(cut);
      otaReset(); shimReboot();                                  // RAM gone, NVS stays
      std::string im = pi.image; pi = FakePi(); pi.image = im;
      CHECK(nvs("ota_fc") == fc("1.7.1", 0, 0, 0, 0, 0, i));
    };
    world(img); o = offerOf(img, "1.7.1", 7);
    for (int i = 1; i <= 8; i++) cycle(i);
    CHECK(nvs("ota_bad") == "<none>");
    pi.calls = 0;
    CHECK(startOf(o, "1.7.0", 1000) == OTA_START_BAD && !otaJob.active && pi.calls == 0 && !pi.begun);   // the 9th is refused
    CHECK(rep() == "fail:chunk:1.7.1" && std::string(otaDetail) == "attempts" && nvs("ota_bad") == "1.7.1");
    CHECK(startOf(offerOf(img, "1.7.1", 9), "1.7.0", 2000) == OTA_START_BAD);          // and stays so after a reboot
    // seven cuts, then a clean run: installs, and the count is gone
    world(img);
    for (int i = 1; i <= 7; i++) cycle(i);
    CHECK(startOf(o, "1.7.0", 1000) == OTA_START_OK && (pi.tamper = nullptr, runToEnd() == 1) && pi.written == img);
    CHECK(nvs("ota_fc") == "<none>" && nvs("ota_bad") == "<none>" && nvs("man_seq") == "7");
    // a different version offered clears the old count
    world(img);
    for (int i = 1; i <= 5; i++) cycle(i);
    pi.version = "1.7.2";
    CHECK(startOf(offerOf(img, "1.7.2", 8), "1.7.0", 1000) == OTA_START_OK && nvs("ota_fc") == "<none>");
    CHECK(otaStep(ST, 0) == 0 && nvs("ota_fc") == fc("1.7.2", 0, 0, 0, 0, 0, 1)); }

  beginCase("network_failures_count_as_attempts");
  { world(img);
    Offer o = offerOf(img, "1.7.1", 7);
    for (int i = 1; i <= 8; i++) {                                // fetch failures and chunk failures alike
      pi.tamper = (i & 1) ? std::function<int(long, long, std::string &)>([](long, long, std::string &) { return 503; })
                          : std::function<int(long, long, std::string &)>([](long, long, std::string &b) { b.resize(40); return 0; });
      g_millis += 7u * 3600u * 1000u;
      CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK);
      CHECK(runToEnd() == -1 && rep() == ((i & 1) ? "fail:fetch:1.7.1" : "fail:chunk:1.7.1"));
      CHECK(nvs("ota_fc") == fc("1.7.1", 0, 0, 0, 0, 0, i));      // only attempts: no stage count
      CHECK(nvs("ota_bad") == "<none>");
    }
    g_millis += 7u * 3600u * 1000u; pi.calls = 0; pi.tamper = nullptr;
    CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_BAD && pi.calls == 0);   // the ninth try is refused
    CHECK(rep() == "fail:chunk:1.7.1" && std::string(otaDetail) == "attempts" && nvs("ota_bad") == "1.7.1" && !otaJob.active);
    char b[16]; CHECK(otaBadVersion(b, sizeof b) && std::string(b) == "1.7.1");
    // a higher version is a fresh start
    pi.version = "1.7.2"; g_millis += DAY;
    CHECK(startOf(offerOf(img, "1.7.2", 8), "1.7.0", (uint32_t)g_millis) == OTA_START_OK && nvs("ota_fc") == "<none>");
    CHECK(runToEnd() == 1); }

  beginCase("counter_resets_on_new_version");
  { world(img);
    pi.tamper = flipFirst;
    CHECK(startOf(offerOf(img, "1.7.1", 7)) == OTA_START_OK && runToEnd() == -1);
    CHECK(nvs("ota_fc") == fc("1.7.1", 0, 1, 0, 0, 0, 1));
    g_millis += MIN15 + 1; pi.version = "1.7.2";
    CHECK(startOf(offerOf(img, "1.7.2", 8), "1.7.0", (uint32_t)g_millis) == OTA_START_OK);   // another version offered
    CHECK(nvs("ota_fc") == "<none>");                                                  // the old counts are gone at once
    CHECK(runToEnd() == -1 && nvs("ota_fc") == fc("1.7.2", 0, 1, 0, 0, 0, 1) && nvs("ota_bad") == "<none>");
    g_millis += MIN15 * 2 + 1;                                                         // the same version offered again keeps its counts
    CHECK(startOf(offerOf(img, "1.7.2", 8), "1.7.0", (uint32_t)g_millis) == OTA_START_OK && nvs("ota_fc") == fc("1.7.2", 0, 1, 0, 0, 0, 1)); }

  beginCase("counter_survives_reboot");
  { world(img);
    pi.tamper = flipFirst;
    Offer o = offerOf(img, "1.7.1", 7);
    CHECK(startOf(o) == OTA_START_OK && runToEnd() == -1 && nvs("ota_fc") == fc("1.7.1", 0, 1, 0, 0, 0, 1));
    otaReset(); shimReboot(); pi = FakePi(); pi.image = img; pi.tamper = flipFirst;     // RAM gone, NVS stays, backoff gone
    CHECK(startOf(o) == OTA_START_OK && runToEnd() == -1);
    CHECK(nvs("ota_bad") == "1.7.1"); }                                                // the strike before the reboot counted

  beginCase("nvs_put_failure_falls_back_to_ram");
  { // g_nvsFailAfter = 1: the attempt's put works, the next put (the sha count) fails once.
    world(img);
    pi.tamper = flipFirst;
    Offer o = offerOf(img, "1.7.1", 7);
    g_nvsFailAfter = 1;
    CHECK(startOf(o) == OTA_START_OK && runToEnd() == -1);
    CHECK(nvs("ota_fc") == fc("1.7.1", 0, 0, 0, 0, 0, 1) && nvs("ota_bad") == "<none>");   // only the attempt reached flash
    g_millis += MIN15;                                                                 // same boot: the RAM count still carries it
    CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == -1);
    CHECK(nvs("ota_bad") == "1.7.1");
    // the same lost put, then a reboot: the sha count restarts (documented). Not banned, nothing wrong,
    // and the box still gets the version once a clean copy arrives.
    world(img);
    pi.tamper = flipFirst;
    g_nvsFailAfter = 1;
    CHECK(startOf(o) == OTA_START_OK && runToEnd() == -1);
    otaReset(); shimReboot(); pi = FakePi(); pi.image = img; pi.tamper = flipFirst;
    CHECK(nvs("ota_fc") == fc("1.7.1", 0, 0, 0, 0, 0, 1));
    CHECK(startOf(o) == OTA_START_OK && runToEnd() == -1);
    CHECK(nvs("ota_bad") == "<none>" && nvs("ota_fc") == fc("1.7.1", 0, 1, 0, 0, 0, 2));   // one sha strike, two attempts
    pi.tamper = nullptr; g_millis += MIN15;
    CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == 1 && nvs("ota_fc") == "<none>");
    // the attempt's own put failing: no Update.begin, fail:fetch, backoff; a retry that can save goes through
    world(img); g_nvsFailAfter = 0;
    CHECK(startOf(o) == OTA_START_OK && runToEnd() == -1);
    CHECK(rep() == "fail:fetch:1.7.1" && !pi.begun && pi.calls == 0 && nvs("ota_fc") == "<none>" && nvs("ota_bad") == "<none>");
    CHECK(otaBackoffMs() == MIN15 && startOf(o, "1.7.0", 1000) == OTA_START_BACKOFF);
    g_millis += MIN15;
    CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == 1 && pi.written == img);
    CHECK(nvs("ota_fc") == "<none>"); }

  beginCase("dead_nvs_never_begins_and_stops_after_eight");
  { world(img);
    g_nvsFailWrites = true;                                                            // NVS refuses every write
    Offer o = offerOf(img, "1.7.1", 7);
    for (int i = 1; i <= 8; i++) {
      g_millis += DAY;
      CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == -1);
      CHECK(rep() == "fail:fetch:1.7.1" && !pi.begun && pi.calls == 0 && nvs("ota_fc") == "<none>");
    }
    g_millis += DAY;                                                                   // the RAM count reached 8 this boot
    CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_BAD && pi.calls == 0);
    g_nvsFailWrites = false; otaReset(); shimReboot();                                  // a reboot with a healthy NVS: not banned
    world(img); CHECK(startOf(o) == OTA_START_OK && runToEnd() == 1); }

  // The floors are saved first and the count cleared last, so a power cut in between can never leave
  // "count cleared, old floors": after the reboot either the attempt is still counted, or the floors are new.
  beginCase("power_cut_during_success_save_keeps_count_or_floors");
  { Offer o = offerOf(img, "1.7.1", 7);
    for (long k = 0; k <= 3; k++) {              // cut before man_seq, ver_floor, the count's removal, or not at all
      world(img); pi.cutAfterEnd = k;
      CHECK(startOf(o) == OTA_START_OK);
      bool cut = false; int r = 0;
      try { r = runToEnd(); } catch (const PowerCut &) { cut = true; }
      g_fs.cutAfterOps = -1;
      CHECK(cut == (k < 3) && (cut || r == 1));
      otaReset(); shimReboot();
      bool counted = nvs("ota_fc") == fc("1.7.1", 0, 0, 0, 0, 0, 1);
      bool newFloors = nvs("man_seq") == "7" && nvs("ver_floor") == "1.7.0";
      CHECK(counted || newFloors);               // never: count cleared with old floors
      if (k == 3) CHECK(!counted && newFloors);
      if (k < 2) CHECK(counted);
    } }

  beginCase("job_strike_total_capped");
  { world(img);
    Offer o = offerOf(img, "1.7.1", 7);
    int n = 0;                                   // 5 failures, then one good chunk, again and again: never 6 in a row
    pi.tamper = [&n](long, long, std::string &) { return (n++ % 6) == 5 ? 0 : 503; };
    CHECK(startOf(o) == OTA_START_OK && runToEnd() == -1);
    CHECK(rep() == "fail:chunk:1.7.1" && pi.calls == 20 + 3);                           // 20 failures, 3 good chunks between
    CHECK(nvs("ota_fc") == fc("1.7.1", 0, 0, 0, 0, 0, 1) && nvs("ota_bad") == "<none>"); }

  beginCase("bad_signature_manifest_marks_nothing");
  { world(img);
    // a forged offer that fails its signature is refused before anything is recorded: its text is not trusted
    Offer f = offerOf(img, "1.7.1", 7, "1.7.0", EXP, Kx);
    CHECK(startOf(f) == OTA_START_REFUSED && g_mv == MAN_BADSIG);
    CHECK(nvs("ota_bad") == "<none>" && nvs("ota_fc") == "<none>" && !otaBackoffActive(1000));
    char b[16]; CHECK(!otaBadVersion(b, sizeof b));
    CHECK(startOf(offerOf(img, "1.7.1", 7)) == OTA_START_OK); }                        // the real 1.7.1 is not locked out

  beginCase("verifier_key_self_check");
  { // Before the Updater's verifier is built from a key, the same 65 bytes must parse here (sigverify path).
    uint8_t good[65]; memcpy(good, K1t->pub, 65);
    CHECK(otaKeyParses(good) && otaKeyParses(K2t->pub));
    uint8_t bad[65];
    memcpy(bad, good, 65); bad[40] ^= 0x55;  CHECK(!otaKeyParses(bad));                 // not on the curve
    memcpy(bad, good, 65); bad[0] = 0x02;    CHECK(!otaKeyParses(bad));                 // not an uncompressed point
    memset(bad, 0, 65);                      CHECK(!otaKeyParses(bad));
    CHECK(!otaKeyParses(nullptr));
    // the engine, with a corrupted key where the install would use it: it does not start, says fail:key,
    // and counts nothing against the version
    world(img);
    Offer o = offerOf(img, "1.7.1", 7);
    CHECK(startOf(o) == OTA_START_OK);
    memcpy(bad, good, 65); bad[40] ^= 0x55;
    otaJob.pub = bad;
    CHECK(otaStep(ST) == -1 && rep() == "fail:sig:1.7.1" && std::string(otaDetail) == "key" && !otaJob.active);
    CHECK(!pi.begun && pi.calls == 0);
    CHECK(nvs("ota_fc") == "<none>" && nvs("ota_bad") == "<none>");
    CHECK(otaBackoffMs() == MIN15);                                                    // waits, so it is not retried every loop
    g_millis += MIN15;
    CHECK(startOf(o, "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == 1);  // a good key installs the same version
    // a good key, every time: nothing about the check is visible
    world(img);
    CHECK(startOf(o) == OTA_START_OK && runToEnd() == 1 && rep().empty()); }

  // ===================================================== ota_state strings
  beginCase("ota_state_strings");
  { char o[48];
    CHECK(otaStateFormat(o, sizeof o, OTA_ST_NONE, OTA_STG_FETCH, "") == 4 && std::string(o) == "null");
    CHECK(otaStateFormat(o, sizeof o, OTA_ST_NONE, OTA_STG_SHA, "1.7.1") == 4 && std::string(o) == "null");
    CHECK(otaStateFormat(o, sizeof o, OTA_ST_OK, OTA_STG_FETCH, "1.7.1") > 0 && std::string(o) == "ok:1.7.1");
    CHECK(otaStateFormat(o, sizeof o, OTA_ST_ROLLED_BACK, OTA_STG_FETCH, "1.7.1") > 0 && std::string(o) == "rolled_back:1.7.1");
    const char *names[] = {"fetch", "sig", "sha", "begin", "chunk", "write", "end", "chunk", "sig"};
    for (int i = 0; i < 9; i++) {
      size_t n = otaStateFormat(o, sizeof o, OTA_ST_FAIL, (OtaStage)i, "1.7.1");
      std::string want = std::string("fail:") + names[i] + ":1.7.1";
      CHECK(n == want.size() && std::string(o) == want);
    }
    CHECK(otaStateFormat(o, 5, OTA_ST_OK, OTA_STG_FETCH, "1.7.1") == 0 && o[0] == 0);      // no room: nothing, terminated
    CHECK(otaStateFormat(o, sizeof o, OTA_ST_OK, OTA_STG_FETCH, "") == 0);                  // no version
    CHECK(otaStateFormat(o, sizeof o, OTA_ST_OK, OTA_STG_FETCH, nullptr) == 0);
    CHECK(otaStateFormat(o, sizeof o, OTA_ST_OK, OTA_STG_FETCH, "1.7.1;x") == 0);           // not a version: never put on the wire
    CHECK(otaStateFormat(o, sizeof o, OTA_ST_FAIL, (OtaStage)10, "1.7.1") == 0);
    CHECK(otaStateFormat(nullptr, 10, OTA_ST_OK, OTA_STG_FETCH, "1.7.1") == 0);
    // and the engine's own report for every stage it can produce
    struct S { const char *want; std::function<void()> setup; };
    std::vector<S> ss = {
      {"fail:begin:1.7.1", [] { pi.failBegin = true; }},
      {"fail:write:1.7.1", [] { pi.failWrite = true; }},
      {"fail:end:1.7.1",   [] { pi.failEnd = true; }},
      {"fail:sig:1.7.1",   [] { pi.sigBad = true; }},
      {"fail:fetch:1.7.1", [] { pi.tamper = [](long, long, std::string &) { return 404; }; }},
      {"fail:chunk:1.7.1", [] { pi.tamper = [](long, long, std::string &b) { b.resize(40); return 0; }; }},
      {"fail:sha:1.7.1",   [] { pi.tamper = [](long off, long, std::string &b) { if (off == 0) b[5] = (b[5] == 'A' ? 'B' : 'A'); return 0; }; }},
    };
    for (auto &s : ss) {
      world(img); s.setup();
      CHECK(startOf(offerOf(img)) == OTA_START_OK && runToEnd() == -1 && rep() == s.want);
    }
  }

  // ===================================================== size, floors
  beginCase("size_includes_trailer");
  { // manifest.size and sha256 describe every served byte, the 512-byte DER signature trailer included
    // (the vectors: size 25 = len(image_b64 decoded), sha256 over those bytes). Update.begin() gets that size.
    world(img);
    std::string withTrailer = img + std::string(512, '\0');
    pi.image = withTrailer;
    Offer o = offerOf(withTrailer);
    CHECK(startOf(o) == OTA_START_OK && runToEnd() == 1);
    CHECK(pi.beginSize == img.size() + 512 && pi.written == withTrailer);
    world(img);
    std::string big((size_t)OTA_SLOT_BYTES + 1, 'x'); pi.image = big;
    CHECK(startOf(offerOf(big)) == OTA_START_REFUSED && g_mv == MAN_TOO_BIG && !pi.begun);   // slot check counts the trailer too
    world(img);
    std::string exact((size_t)OTA_SLOT_BYTES, 'x'); pi.image = exact;
    CHECK(startOf(offerOf(exact)) == OTA_START_OK); }

  beginCase("floors_saved_on_success");
  { world(img);
    Offer o = offerOf(img, "1.7.1", 7, "1.7.0");
    CHECK(startOf(o) == OTA_START_OK && nvs("man_seq") == "<none>");             // nothing saved before the install finished
    CHECK(runToEnd() == 1);
    CHECK(nvs("man_seq") == "7" && nvs("ver_floor") == "1.7.0" && !otaFloorSaveFailed());
    CHECK(rep().empty());                                                        // ok:<ver> is said by the boot after the trial, not here
    // the box reboots; the very same manifest, or an older one, is now refused by the saved floors
    otaReset(); shimReboot(); pi = FakePi(); pi.image = img;
    CHECK(startOf(o) == OTA_START_REFUSED && g_mv == MAN_OLD_SEQ);
    CHECK(startOf(offerOf(img, "1.7.2", 6)) == OTA_START_REFUSED && g_mv == MAN_OLD_SEQ);
    CHECK(startOf(offerOf(img, "1.7.2", 8)) == OTA_START_OK);
    uint32_t sq; char fl[16];
    CHECK(otaFloors(sq, fl, sizeof fl) && sq == 7 && std::string(fl) == "1.7.0"); }

  beginCase("floor_save_failure_reported");
  { world(img);
    CHECK(startOf(offerOf(img)) == OTA_START_OK);
    CHECK(otaStep(ST, 0) == 0 && pi.begun);                                      // attempt saved, begun
    g_nvsFailWrites = true;                                                      // NVS refuses from here on
    int r = runToEnd();
    CHECK(r == 1 && pi.ended);                                                   // the image is installed: reboot is still right
    CHECK(otaFloorSaveFailed() && nvs("man_seq") == "<none>");
    // a second failing write path: only one of the two puts fails
    world(img); g_nvsFailAfter = 1;
    CHECK(startOf(offerOf(img)) == OTA_START_OK && runToEnd() == 1 && otaFloorSaveFailed()); }

  // ===================================================== the 1.6 download scenarios
  beginCase("ota: a clean download installs, byte for byte");
  { world(img);
    CHECK(startOf(offerOf(img)) == OTA_START_OK);
    CHECK(runToEnd() == 1);
    CHECK(pi.ended && !pi.aborted && pi.written == img && pi.beginSize == img.size());
    CHECK(pi.beginKey == 1);                                                     // signed by K1 -> image verifier K1
    CHECK(pi.calls == (int)((img.size() + 3071) / 3072));
    CHECK(!otaJob.active); }

  beginCase("ota: image signed by K2 installs with the K2 verifier");
  { world(img);
    CHECK(startOf(offerOf(img, "1.7.1", 7, "1.7.0", EXP, K2t)) == OTA_START_OK && runToEnd() == 1 && pi.beginKey == 2); }

  beginCase("ota: spread over several loops when the budget is short");
  { world(img);
    startOf(offerOf(img));
    int loops = 0, r = 0;
    pi.tamper = [](long, long, std::string &) { g_millis += 5000; return 0; };   // each fetch "takes" 5 s of the 60 s budget
    while ((r = otaStep(ST)) == 0 && otaJob.active && loops < 100) loops++;
    CHECK(r == 1 && loops >= 2 && pi.written == img); }

  beginCase("ota: spread over several loops across the millis wrap");
  { world(img);
    startOf(offerOf(img));
    g_millis = 0xFFFFFFFFUL - 60000UL;
    int loops = 0, r = 0;
    pi.tamper = [](long, long, std::string &) { g_millis += 5000; return 0; };
    while ((r = otaStep(ST)) == 0 && otaJob.active && loops < 100) loops++;
    CHECK(r == 1 && loops >= 2 && pi.written == img && g_millis > 0xFFFFFFFFUL); }

  beginCase("ota: an altered chunk is caught by the hash, never installed");
  { world(img);
    pi.tamper = [](long off, long, std::string &body) { if (off == 3072 * 7) body[10] = (body[10] == 'A' ? 'B' : 'A'); return 0; };
    startOf(offerOf(img));
    CHECK(runToEnd() == -1 && pi.aborted && !pi.ended);
    CHECK(rep() == "fail:sha:1.7.1");
    CHECK(nvs("man_seq") == "<none>" && nvs("ver_floor") == "<none>" && nvs("ota_bad") == "<none>"); }   // one strike only

  beginCase("ota: a short chunk is fetched again; six in a row gives up");
  { world(img);
    int bad = 2;
    pi.tamper = [&bad](long off, long, std::string &body) { if (off == 3072 * 3 && bad > 0) { bad--; body.resize(100); } return 0; };
    startOf(offerOf(img));
    CHECK(runToEnd() == 1 && pi.written == img);
    world(img);
    pi.tamper = [](long off, long, std::string &) { return off == 0 ? 503 : 0; };
    startOf(offerOf(img));
    CHECK(runToEnd() == -1 && rep() == "fail:fetch:1.7.1" && pi.aborted);
    int strikesCalls = pi.calls;
    CHECK(strikesCalls == 6); }                                                  // exactly OTA_MAX_STRIKES tries

  beginCase("ota: a failed fetch waits for the next loop, then resumes");
  { world(img);
    int down = 1;
    pi.tamper = [&down](long off, long, std::string &) { if (off == 3072 * 10 && down) { down--; return -1; } return 0; };
    startOf(offerOf(img));
    CHECK(otaStep(ST) == 0 && otaJob.active && otaJob.off == 3072 * 10);
    CHECK(otaPercent() == (int)(3072L * 10 * 100 / (long)img.size()));
    CHECK(runToEnd() == 1 && pi.written == img); }

  beginCase("ota: only newer, one job at a time");
  { world(img);
    CHECK(startOf(offerOf(img, "1.7.0"), "1.7.0") == OTA_START_REFUSED && g_mv == MAN_NOT_NEWER);
    CHECK(startOf(offerOf(img, "1.6.9"), "1.7.0") == OTA_START_REFUSED);
    CHECK(startOf(offerOf(img, "1.7.1", 7)) == OTA_START_OK);
    CHECK(startOf(offerOf(img, "1.7.3", 8)) == OTA_START_BUSY);
    CHECK(otaPercent() == 0); }

  beginCase("ota: write, finish and begin failures abort cleanly");
  { world(img); pi.failWrite = true;
    startOf(offerOf(img));
    CHECK(runToEnd() == -1 && rep() == "fail:write:1.7.1" && pi.aborted);
    world(img); pi.failEnd = true;
    startOf(offerOf(img));
    CHECK(runToEnd() == -1 && rep() == "fail:end:1.7.1");
    world(img); pi.failBegin = true;
    startOf(offerOf(img));
    CHECK(runToEnd() == -1 && rep() == "fail:begin:1.7.1" && !pi.ended && pi.aborted);   // a half-set-up Update is always aborted
    CHECK(nvs("ota_bad") == "<none>"); }                                         // flash trouble is not the version's fault

  beginCase("ota: the install hook sees a one-job-at-a-time engine after a failure");
  { world(img); pi.failEnd = true;
    startOf(offerOf(img));
    CHECK(runToEnd() == -1 && !otaJob.active);
    pi.failEnd = false; g_millis += 24u * 3600u * 1000u;
    CHECK(startOf(offerOf(img), "1.7.0", (uint32_t)g_millis) == OTA_START_OK && runToEnd() == 1); }

  if (getenv("OTATEST_CANARY")) { beginCase("canary: must fail"); CHECK(1 == 2); }
  printf("\n%d checks passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
