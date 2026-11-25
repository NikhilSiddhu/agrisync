/*
 * Host test for src/sigverify.h: ECDSA-P256 verify of the signed k=v bodies,
 * and the k=v reader. Real vectors from $PROTOCOL_DIR (run_all.sh sets it;
 * Rootstock's protocol/1.7/vectors, read only). No board.
 *
 *   firmware/synthetic_wifi/test/run_all.sh sig
 *
 * Cases: verify_good_vector, verify_rejects_flipped_byte (message and
 * signature), verify_rejects_wrong_key, verify_any_tries_every_key,
 * verify_format_lock (upper case, length, DER, non-hex, null),
 * kv_exact_match_not_prefix, kv_well_formed_vectors, kv_get_vectors,
 * kv_edge_cases.
 * SIGTEST_CANARY=1 adds one check that must fail.
 */
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

#include "sigverify.h"
#include "vectors.h"

static int g_pass = 0, g_fail = 0;
static const char *g_case = "";
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #c); } } while (0)
static void beginCase(const char *n) { g_case = n; printf("== %s\n", n); }

static std::map<std::string, std::vector<uint8_t>> g_pubs;
static const uint8_t *pubOf(const std::string &name) {
  if (!g_pubs.count(name)) {
    std::vector<uint8_t> p(65);
    if (!vecPub(name, p.data())) { printf("  FAIL cannot read key %s under %s\n", name.c_str(), vecDir().c_str()); g_fail++; return nullptr; }
    g_pubs[name] = p;
  }
  return g_pubs[name].data();
}

int main() {
  bool dirOk = false;
  std::vector<JsonDocument> sign = vecLoad("sign-", &dirOk);
  beginCase("vectors are present");
  if (!dirOk) { printf("  FAIL PROTOCOL_DIR '%s' not readable: the vector tests do not skip\n", vecDir().c_str()); g_fail++; }
  CHECK(sign.size() >= 10);
  int nTrue = 0, nFalse = 0, nVec = 0;

  beginCase("verify_good_vector");
  for (auto &d : sign) {
    if (strcmp(d["kind"] | "", "sign") != 0) continue;
    const uint8_t *pub = pubOf(d["pub"] | "");
    if (!pub) continue;
    std::string body = d["body"] | "", sig = d["sig_hex"] | "";
    bool expect = d["expect"] | false;
    bool got = ecdsaP256Verify(pub, (const uint8_t *)body.data(), body.size(), sig.c_str());
    if (got != expect) printf("  vector %s: got %d want %d\n", (const char *)d["id"], got, expect);
    CHECK(got == expect);
    nVec++; expect ? nTrue++ : nFalse++;
  }
  CHECK(nVec > 0 && nTrue >= 3 && nFalse >= 6);
  printf("  %d sign vectors (%d valid, %d invalid)\n", nVec, nTrue, nFalse);

  const uint8_t *settings = pubOf("settings.pub.pem"), *k1 = pubOf("ota-k1.pub.pem"), *k2 = pubOf("ota-k2.pub.pem");
  std::string body = "seq=1;i=300;u=900;b=12;ct=630,735,840;ce=0;cg=4;hr=95;hm=30;s1=12000;s2=11800;s3=11500;ota_enabled=1";
  std::string sig = "ecbf479e43d2838cd98d965b792a5aa6b18280271c7b4b467e67b66737580c307ad109f3b6fb5d503cc508e9f032357ba2e4f83bae56814c6957e6452f2d9126";
  if (!settings || !k1 || !k2) { printf("keys missing\n"); return 1; }
  auto V = [&](const uint8_t *pub, const std::string &m, const std::string &s) {
    return ecdsaP256Verify(pub, (const uint8_t *)m.data(), m.size(), s.c_str());
  };

  beginCase("verify_rejects_flipped_byte");
  CHECK(V(settings, body, sig));
  { int bad = 0;
    for (size_t i = 0; i < body.size(); i++) { std::string m = body; m[i] ^= 1; if (V(settings, m, sig)) bad++; }
    CHECK(bad == 0);                                           // every message byte
    bad = 0;
    for (size_t i = 0; i < sig.size(); i++) {                  // every signature nibble
      std::string s = sig; s[i] = s[i] == '0' ? '1' : '0';
      if (V(settings, body, s)) bad++;
    }
    CHECK(bad == 0);
    CHECK(!V(settings, body.substr(0, body.size() - 1), sig));  // truncated and extended message
    CHECK(!V(settings, body + ";", sig));
    CHECK(!V(settings, "", sig)); }

  beginCase("verify_rejects_wrong_key");
  CHECK(!V(k1, body, sig) && !V(k2, body, sig));
  { uint8_t zero[65] = {0}; CHECK(!ecdsaP256Verify(zero, (const uint8_t *)body.data(), body.size(), sig.c_str()));
    uint8_t off[65]; memcpy(off, settings, 65); off[64] ^= 1;   // not on the curve
    CHECK(!ecdsaP256Verify(off, (const uint8_t *)body.data(), body.size(), sig.c_str()));
    uint8_t comp[65]; memcpy(comp, settings, 65); comp[0] = 0x02;   // not an uncompressed point
    CHECK(!ecdsaP256Verify(comp, (const uint8_t *)body.data(), body.size(), sig.c_str()));
    CHECK(!ecdsaP256Verify(nullptr, (const uint8_t *)body.data(), body.size(), sig.c_str())); }

  beginCase("verify_any_tries_every_key");
  { std::string mb = "fw=1.7.1;min=1.7.0;size=25;sha256=05e6034f87eea9efdcb865d73324b4b9bd014b227cee75ddf2cac8deb001179e;seq=7;exp=1798178400;hw=phytoplex-a-wroom32d";
    std::string ms = "dff44522651e9170e1764ebc17a8d9c871e3b5e008c278781f1f7586c70506d8904d9c1009acee1d70b12cd3b908ed60a54d26c4fa0b3e81f4bf3349e7cd6de6";
    const uint8_t *both[2] = {k2, k1}, *rev[2] = {k1, k2}, *only2[1] = {k2}, *none[1] = {settings};
    CHECK(verifyAny(both, 2, (const uint8_t *)mb.data(), mb.size(), ms.c_str()));     // k1 sig, k2 listed first
    CHECK(verifyAny(rev, 2, (const uint8_t *)mb.data(), mb.size(), ms.c_str()));
    CHECK(!verifyAny(only2, 1, (const uint8_t *)mb.data(), mb.size(), ms.c_str()));    // vector sign-manifest-k1-sig-under-k2-key
    CHECK(!verifyAny(none, 1, (const uint8_t *)mb.data(), mb.size(), ms.c_str()));
    CHECK(!verifyAny(both, 0, (const uint8_t *)mb.data(), mb.size(), ms.c_str()));
    CHECK(!verifyAny(nullptr, 2, (const uint8_t *)mb.data(), mb.size(), ms.c_str())); }

  beginCase("verify_format_lock");
  { std::string up = sig; for (auto &c : up) c = (char)toupper(c);
    CHECK(up != sig && !V(settings, body, up));                              // upper case
    CHECK(!V(settings, body, sig.substr(0, 127)) && !V(settings, body, sig + "0") && !V(settings, body, ""));
    std::string nonhex = sig; nonhex[5] = 'g'; CHECK(!V(settings, body, nonhex));
    std::string sp = sig; sp[10] = ' '; CHECK(!V(settings, body, sp));
    std::string pfx = "0x" + sig.substr(2); CHECK(!V(settings, body, pfx));
    CHECK(!ecdsaP256Verify(settings, (const uint8_t *)body.data(), body.size(), nullptr));
    CHECK(!ecdsaP256Verify(settings, nullptr, 5, sig.c_str()));
    CHECK(ecdsaP256Verify(settings, (const uint8_t *)"", 0, sig.c_str()) == false);
    // r = 0 and s = 0: a degenerate signature is refused
    CHECK(!V(settings, body, std::string(128, '0')));
    // the only accepted spelling still verifies
    CHECK(V(settings, body, sig)); }

  beginCase("kv_exact_match_not_prefix");
  { char out[16];
    CHECK(kvGet("ic=7;i=300", "i", out, sizeof out) && std::string(out) == "300");
    CHECK(kvGet("i=300;ic=7", "ic", out, sizeof out) && std::string(out) == "7");
    CHECK(!kvGet("ic=7", "i", out, sizeof out));
    CHECK(!kvGet("i=300", "ic", out, sizeof out));
    CHECK(!kvGet("xi=3;i2=4", "i", out, sizeof out));
    CHECK(!kvGet("seq=1", "se", out, sizeof out) && !kvGet("seq=1", "seqq", out, sizeof out));
    CHECK(kvGet("ct=630,735,840;ce=0", "ce", out, sizeof out) && std::string(out) == "0");
    CHECK(kvGet("ct=630,735,840;ce=0", "ct", out, sizeof out) && std::string(out) == "630,735,840"); }

  beginCase("kv_well_formed_vectors");
  { std::vector<JsonDocument> kv = vecLoad("kv-decode-");
    int n = 0;
    for (auto &d : kv) {
      if (strcmp(d["kind"] | "", "kv") != 0 || strcmp(d["op"] | "", "decode") != 0) continue;
      std::string b = d["body"] | "";
      bool wantErr = d["expect_error"] | false;
      CHECK(kvWellFormed(b.c_str()) == !wantErr);
      if (!wantErr) {                       // every expected pair comes out, exactly
        size_t pairs = 0;
        for (JsonPair p : d["expect"].as<JsonObject>()) {
          char out[64] = {0};
          bool ok = kvGet(b.c_str(), p.key().c_str(), out, sizeof out);
          if (!ok || std::string(out) != (const char *)p.value().as<const char *>()) printf("  vector %s key %s\n", (const char *)d["id"], p.key().c_str());
          CHECK(ok && std::string(out) == p.value().as<const char *>());
          pairs++;
        }
        CHECK(pairs > 0);
      }
      n++;
    }
    CHECK(n >= 4);
    printf("  %d kv decode vectors\n", n); }

  beginCase("kv_edge_cases");
  CHECK(kvWellFormed("") );                                    // Python decode("") == {}
  CHECK(kvWellFormed("a=1") && kvWellFormed("a=1;") && kvWellFormed("a=;b=2"));
  CHECK(!kvWellFormed("a=1;;") && !kvWellFormed(";") && !kvWellFormed("a=1;;b=2"));
  CHECK(!kvWellFormed("=1") && !kvWellFormed("a=1;=2") && !kvWellFormed("a=b=c"));
  CHECK(!kvWellFormed("a=1;b=2;a=3") && !kvWellFormed("ab=1;ab=1"));
  CHECK(kvWellFormed("a=1;ab=2;b=3"));                         // a and ab are different keys
  CHECK(!kvWellFormed(nullptr));
  { char out[4];
    CHECK(!kvGet("a=12345", "a", out, sizeof out));            // does not fit: never truncated
    CHECK(kvGet("a=123", "a", out, sizeof out) && std::string(out) == "123");
    CHECK(!kvGet("a=123", "a", out, 3));
    CHECK(!kvGet("a=123", "a", out, 0) && !kvGet(nullptr, "a", out, 4) && !kvGet("a=1", nullptr, out, 4) && !kvGet("a=1", "", out, 4));
    CHECK(kvGet("a=;b=2", "a", out, sizeof out) && out[0] == 0);   // empty value
    CHECK(!kvGet("a=1=2", "a", out, sizeof out));                  // a value never holds '='
    CHECK(kvGet("a=1;a=2", "a", out, sizeof out) && std::string(out) == "1"); }  // first wins; callers check kvWellFormed first

  if (getenv("SIGTEST_CANARY")) { beginCase("canary: must fail"); CHECK(1 == 2); }
  printf("\n%d checks passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
