/*
 * Host test for src/settings.h: ECDSA-signed remote settings, the box's own
 * clamps, and the NVS copy. Signatures here come from a throwaway TEST keypair
 * made inside this test (mbedtls), checked through the pubkey overload; the
 * default overload must still use SETTINGS_PUB. Rootstock's sign / kv vectors
 * come from $PROTOCOL_DIR (run_all.sh sets it; read only).
 *
 *   firmware/synthetic_wifi/test/run_all.sh settings
 *
 * Cases: defaults, apply_valid, absent_keys_keep_current, reject_bad_sig,
 * default_key_is_settings_pub, reject_replay_same_seq, reject_older_seq,
 * clamp_interval_59_to_60, clamp_all_ranges, clamp_shed_below_hard_floor,
 * shed_descending_rule, ct_list_rules, body_seq_mismatch_rejected,
 * unknown_key_ignored, parse_rejects, apply_is_atomic,
 * ota_enabled_parsed_and_clamped, sign_vectors, kv_vectors, settings_sign_vectors,
 * settings_json_bounds (protocol/1.7/settings.json),
 * save_load_roundtrip, corrupt_store_loads_defaults.
 * SETTEST_CANARY=1 adds one check that must fail.
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "arduino_shim.h"
#include "settings.h"
#include "vectors.h"

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>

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
    mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &ent, (const unsigned char *)"settings-test", 13);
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
static TestKey *K, *K2;

static bool eq(const BoxSettings &a, const BoxSettings &b) {
  if (a.interval_s != b.interval_s || a.upload_s != b.upload_s || a.batch != b.batch || a.cam_n != b.cam_n ||
      a.cam_ev != b.cam_ev || a.cam_gain != b.cam_gain || a.heat_rh != b.heat_rh || a.heat_min != b.heat_min ||
      a.shed1_mv != b.shed1_mv || a.shed2_mv != b.shed2_mv || a.shed3_mv != b.shed3_mv || a.seq != b.seq ||
      a.ota_enabled != b.ota_enabled) return false;
  for (int i = 0; i < 4; i++) if (a.cam_min[i] != b.cam_min[i]) return false;
  return true;
}
// Sign body with the test key and apply it as reply seq `seq`.
static SetVerdict ap(const std::string &body, uint32_t seq, BoxSettings &cur) {
  return settingsApply(body.c_str(), K->sign(body).c_str(), seq, cur, K->pub);
}
static SetVerdict ap1(const std::string &body, BoxSettings &cur) {   // seq taken from the body's own prefix "seq=N;"
  return ap(body, (uint32_t)atol(body.c_str() + 4), cur);
}

int main() {
  K = new TestKey(); K2 = new TestKey();

  beginCase("defaults");
  { BoxSettings d;
    CHECK(d.interval_s == 300 && d.upload_s == 900 && d.batch == 12 && d.cam_n == 3);
    CHECK(d.cam_min[0] == 630 && d.cam_min[1] == 735 && d.cam_min[2] == 840 && d.cam_min[3] == 0);
    CHECK(d.cam_ev == 0 && d.cam_gain == 4 && d.heat_rh == 95 && d.heat_min == 30);
    CHECK(d.shed1_mv == 12000 && d.shed2_mv == 11800 && d.shed3_mv == 11500);
    CHECK(d.seq == 0 && d.ota_enabled == 0); }          // no OTA until signed settings say so (review item 5)

  beginCase("apply_valid");
  { BoxSettings c;
    CHECK(ap1("seq=1;i=150;u=600;b=6;ct=600,700;ce=-1;cg=3;hr=92;hm=45;s1=12100;s2=11900;s3=11600;ota_enabled=0", c) == SET_OK);
    CHECK(c.seq == 1 && c.interval_s == 150 && c.upload_s == 600 && c.batch == 6);
    CHECK(c.cam_n == 2 && c.cam_min[0] == 600 && c.cam_min[1] == 700 && c.cam_min[2] == 0 && c.cam_min[3] == 0);
    CHECK(c.cam_ev == -1 && c.cam_gain == 3 && c.heat_rh == 92 && c.heat_min == 45);
    CHECK(c.shed1_mv == 12100 && c.shed2_mv == 11900 && c.shed3_mv == 11600 && c.ota_enabled == 0); }

  beginCase("absent_keys_keep_current");
  { BoxSettings c;
    CHECK(ap1("seq=1;i=200;b=3", c) == SET_OK);
    CHECK(ap1("seq=2;u=1200", c) == SET_OK);
    CHECK(c.seq == 2 && c.interval_s == 200 && c.batch == 3 && c.upload_s == 1200 && c.cam_n == 3 && c.shed1_mv == 12000); }

  beginCase("reject_bad_sig");
  { BoxSettings c, before;
    std::string body = "seq=1;i=150", sig = K->sign(body);
    CHECK(settingsApply(body.c_str(), sig.c_str(), 1, c, K->pub) == SET_OK);
    c = before;
    sig[5] = sig[5] == '0' ? '1' : '0';
    CHECK(settingsApply(body.c_str(), sig.c_str(), 1, c, K->pub) == SET_BADSIG);
    CHECK(eq(c, before));
    CHECK(settingsApply("seq=1;i=151", K->sign(body).c_str(), 1, c, K->pub) == SET_BADSIG);          // body changed after signing
    CHECK(settingsApply(body.c_str(), K2->sign(body).c_str(), 1, c, K->pub) == SET_BADSIG);          // other key
    std::string up = K->sign(body); for (auto &ch : up) ch = (char)toupper(ch);
    CHECK(settingsApply(body.c_str(), up.c_str(), 1, c, K->pub) == SET_BADSIG);                      // upper-case hex
    CHECK(settingsApply(body.c_str(), "", 1, c, K->pub) == SET_BADSIG);
    CHECK(settingsApply(body.c_str(), nullptr, 1, c, K->pub) == SET_BADSIG);
    CHECK(settingsApply(nullptr, sig.c_str(), 1, c, K->pub) == SET_BADSIG);
    CHECK(eq(c, before)); }

  beginCase("default_key_is_settings_pub");
  { BoxSettings c, before;
    std::string body = "seq=1;i=150";
    CHECK(settingsApply(body.c_str(), K->sign(body).c_str(), 1, c) == SET_BADSIG);                   // test key is not SETTINGS_PUB
    CHECK(eq(c, before)); }

  beginCase("reject_replay_same_seq");
  { BoxSettings c;
    CHECK(ap1("seq=4;i=200", c) == SET_OK);
    BoxSettings after = c;
    CHECK(ap1("seq=4;i=250", c) == SET_OLD);
    CHECK(eq(c, after)); }

  beginCase("reject_older_seq");
  { BoxSettings c;
    CHECK(ap1("seq=9;i=200", c) == SET_OK);
    BoxSettings after = c;
    CHECK(ap1("seq=8;i=250", c) == SET_OLD);
    CHECK(ap1("seq=1;i=250", c) == SET_OLD);
    CHECK(eq(c, after));
    CHECK(ap1("seq=10;i=250", c) == SET_OK && c.interval_s == 250 && c.seq == 10);
    CHECK(ap1("seq=4294967295;i=260", c) == SET_OK && c.seq == 4294967295u);
    CHECK(ap1("seq=4294967295;i=270", c) == SET_OLD); }

  beginCase("clamp_interval_59_to_60");
  { BoxSettings c;
    CHECK(ap1("seq=1;i=59", c) == SET_CLAMPED);
    CHECK(c.interval_s == 60 && c.seq == 1);
    CHECK(ap1("seq=2;i=60", c) == SET_OK && c.interval_s == 60); }

  beginCase("clamp_all_ranges");
  { struct T { const char *kv; int which; long want; } t[] = {
      {"i=1801", 0, 1800}, {"i=0", 0, 60}, {"u=299", 1, 300}, {"u=3601", 1, 3600},
      {"b=0", 2, 1}, {"b=13", 2, 12}, {"b=255", 2, 12}, {"ce=-3", 3, -2}, {"ce=3", 3, 2},
      {"cg=7", 4, 6}, {"cg=-1", 4, 0}, {"hr=89", 5, 90}, {"hr=100", 5, 99},
      {"hm=9", 6, 10}, {"hm=121", 6, 120}, {"i=99999999", 0, 1800} };
    uint32_t seq = 0;
    for (auto &x : t) {
      BoxSettings c;
      std::string b = "seq=" + std::to_string(++seq) + ";" + x.kv;
      SetVerdict v = ap(b, seq, c);
      long got = x.which == 0 ? c.interval_s : x.which == 1 ? c.upload_s : x.which == 2 ? c.batch : x.which == 3 ? c.cam_ev :
                 x.which == 4 ? c.cam_gain : x.which == 5 ? c.heat_rh : c.heat_min;
      if (v != SET_CLAMPED || got != x.want) printf("  %s: verdict %d got %ld want %ld\n", x.kv, v, got, x.want);
      CHECK(v == SET_CLAMPED && got == x.want);
    }
    BoxSettings c;                                                          // every bound itself is accepted as is
    CHECK(ap1("seq=1;i=60;u=300;b=1;ce=-2;cg=0;hr=90;hm=10", c) == SET_OK);
    CHECK(ap1("seq=2;i=1800;u=3600;b=12;ce=2;cg=6;hr=99;hm=120", c) == SET_OK); }

  beginCase("clamp_shed_below_hard_floor");
  { BoxSettings c;
    CHECK(ap1("seq=1;s3=11000", c) == SET_CLAMPED);
    CHECK(c.shed3_mv == 11300);
    CHECK(ap1("seq=2;s2=11000", c) == SET_CLAMPED && c.shed2_mv == 11600);
    CHECK(ap1("seq=3;s1=11000", c) == SET_CLAMPED && c.shed1_mv == 11800);
    BoxSettings d;
    CHECK(ap1("seq=1;s1=11800;s2=11600;s3=11300", d) == SET_OK);               // exactly the floors, descending
    CHECK(d.shed1_mv == 11800 && d.shed2_mv == 11600 && d.shed3_mv == 11300);
    BoxSettings e;
    CHECK(ap1("seq=1;s1=70000", e) == SET_CLAMPED && e.shed1_mv == 14000); }   // ceiling 14000 mV
  { BoxSettings c;
    CHECK(ap1("seq=1;s1=65535;s2=14000;s3=14000", c) == SET_CLAMPED);       // ceiling first, then the order rule
    CHECK(c.shed1_mv == 14000 && c.shed2_mv == 13800 && c.shed3_mv == 13600);
    BoxSettings d;
    CHECK(ap1("seq=1;s3=14000", d) == SET_CLAMPED);                          // alone: s3 comes down under s2
    CHECK(d.shed1_mv == 12000 && d.shed2_mv == 11800 && d.shed3_mv == 11600); }

  beginCase("shed_descending_rule");
  /* After the floors, s1 > s2 > s3 must hold on the merged set. Rule: a later step that is not at
     least 200 mV (the hysteresis) under the earlier one is lowered to earlier - 200, s2 first
     then s3. The floors always leave room (s1 >= 11800 gives s2 >= 11600, s2 >= 11600 gives
     s3 >= 11400 >= 11300), and earlier steps are never raised. The result is CLAMPED. */
  { BoxSettings c;
    CHECK(ap1("seq=1;s1=11800;s2=11800;s3=11500", c) == SET_CLAMPED);          // s2 == s1
    CHECK(c.shed1_mv == 11800 && c.shed2_mv == 11600 && c.shed3_mv == 11400);   // s3 follows s2 down
    BoxSettings d;
    CHECK(ap1("seq=1;s2=12500", d) == SET_CLAMPED);                            // s2 above the current s1 (12000)
    CHECK(d.shed1_mv == 12000 && d.shed2_mv == 11800 && d.shed3_mv == 11500);
    BoxSettings e;
    CHECK(ap1("seq=1;s1=12000;s2=11800;s3=12400", e) == SET_CLAMPED);          // s3 above s2
    CHECK(e.shed2_mv == 11800 && e.shed3_mv == 11600);
    BoxSettings f;
    CHECK(ap1("seq=1;s1=11800;s2=11700;s3=11700", f) == SET_CLAMPED);
    CHECK(f.shed1_mv == 11800 && f.shed2_mv == 11600 && f.shed3_mv == 11400);
    BoxSettings g;
    CHECK(ap1("seq=1;s1=11800;s2=11600;s3=11600", g) == SET_CLAMPED);
    CHECK(g.shed2_mv == 11600 && g.shed3_mv == 11400);
    BoxSettings h;
    CHECK(ap1("seq=1;s1=11000;s2=11000;s3=11000", h) == SET_CLAMPED);          // all below floor
    CHECK(h.shed1_mv == 11800 && h.shed2_mv == 11600 && h.shed3_mv == 11300);
    BoxSettings k;
    CHECK(ap1("seq=1;s1=11800;s2=11799;s3=11300", k) == SET_CLAMPED);          // 1 mV gap is not a gap
    CHECK(k.shed2_mv == 11600 && k.shed1_mv > k.shed2_mv && k.shed2_mv > k.shed3_mv); }

  beginCase("ct_list_rules");
  { BoxSettings c;
    CHECK(ap1("seq=1;ct=1,12345678901234567890", c) == SET_PARSE);
    CHECK(ap1("seq=1;ct=0,1439", c) == SET_OK && c.cam_n == 2 && c.cam_min[0] == 0 && c.cam_min[1] == 1439);
    CHECK(ap1("seq=2;ct=100,200,300,400", c) == SET_OK && c.cam_n == 4 && c.cam_min[3] == 400);
    CHECK(ap1("seq=3;ct=100,200,300,400,500,600", c) == SET_CLAMPED);          // more than 4: first 4 kept
    CHECK(c.cam_n == 4 && c.cam_min[0] == 100 && c.cam_min[3] == 400);
    CHECK(ap1("seq=4;ct=1440,2000,-5", c) == SET_CLAMPED);                     // out of range: clamped to 0..1439
    CHECK(c.cam_n == 3 && c.cam_min[0] == 1439 && c.cam_min[1] == 1439 && c.cam_min[2] == 0);
    CHECK(ap1("seq=5;ct=", c) == SET_OK && c.cam_n == 0 && c.cam_min[0] == 0 && c.cam_min[3] == 0);   // empty: camera schedule off
    CHECK(ap1("seq=6;ct=700", c) == SET_OK && c.cam_n == 1 && c.cam_min[0] == 700 && c.cam_min[1] == 0);
    BoxSettings before = c;
    CHECK(ap1("seq=7;ct=630,,700", c) == SET_PARSE);
    CHECK(ap1("seq=7;ct=630,", c) == SET_PARSE);
    CHECK(ap1("seq=7;ct=,630", c) == SET_PARSE);
    CHECK(ap1("seq=7;ct=6a0", c) == SET_PARSE);
    CHECK(ap1("seq=7;ct=630 700", c) == SET_PARSE);
    CHECK(eq(c, before)); }

  beginCase("body_seq_mismatch_rejected");
  { BoxSettings c, before;
    CHECK(ap("seq=5;i=200", 6, c) == SET_PARSE);
    CHECK(ap("seq=6;i=200", 5, c) == SET_PARSE);
    CHECK(ap("i=200", 1, c) == SET_PARSE);                                     // no seq in the body
    CHECK(ap("seq=;i=200", 1, c) == SET_PARSE);
    CHECK(ap("seq=x;i=200", 1, c) == SET_PARSE);
    CHECK(eq(c, before));
    CHECK(ap("seq=5;i=200", 5, c) == SET_OK); }

  beginCase("unknown_key_ignored");
  { BoxSettings c;
    CHECK(ap1("seq=1;zz=5;i=200;future_key=hello", c) == SET_OK);
    CHECK(c.interval_s == 200 && c.seq == 1);
    CHECK(ap1("seq=2;iX=1;ii=2;i2=3", c) == SET_OK && c.interval_s == 200);    // near-miss keys are not "i" } 
  }

  beginCase("parse_rejects");
  { BoxSettings c, before;
    CHECK(ap("seq=1;seq=1;i=200", 1, c) == SET_PARSE);                         // duplicate key
    CHECK(ap("seq=1;i=200;i=201", 1, c) == SET_PARSE);
    CHECK(ap("seq=1;i", 1, c) == SET_PARSE);                                   // no '='
    CHECK(ap("seq=1;i=2=3", 1, c) == SET_PARSE);
    CHECK(ap("seq=1;;i=200", 1, c) == SET_PARSE);
    CHECK(ap("seq=1;=5", 1, c) == SET_PARSE);
    CHECK(ap("", 1, c) == SET_PARSE);
    CHECK(ap("seq=1;i=abc", 1, c) == SET_PARSE);
    CHECK(ap("seq=1;i=", 1, c) == SET_PARSE);
    CHECK(ap("seq=1;i=3.5", 1, c) == SET_PARSE);
    CHECK(ap("seq=1;i=+300", 1, c) == SET_PARSE);
    CHECK(ap("seq=1;i=300x", 1, c) == SET_PARSE);
    CHECK(ap("seq=1;i=99999999999999999999999", 1, c) == SET_PARSE);           // overflows 64 bits
    CHECK(ap("seq=1;ce=-", 1, c) == SET_PARSE);
    CHECK(ap("seq=1;ota_enabled=yes", 1, c) == SET_PARSE);
    CHECK(ap("seq=4294967296;i=200", 4294967295u, c) == SET_PARSE);            // seq does not fit 32 bits
    CHECK(eq(c, before));
    std::string big = "seq=1;zz=" + std::string(400, 'a');                      // longer than the 383-byte body cap
    CHECK(ap(big, 1, c) == SET_PARSE);
    CHECK(eq(c, before));
    CHECK(ap("seq=1;i=200;", 1, c) == SET_OK); }                               // one trailing ';' is allowed (kv rules)

  beginCase("apply_is_atomic");
  { BoxSettings c;
    CHECK(ap1("seq=1;i=200;u=700", c) == SET_OK);
    BoxSettings before = c;
    CHECK(ap1("seq=2;i=100;u=bad;b=3", c) == SET_PARSE);                       // first keys good, a later one bad
    CHECK(eq(c, before));
    CHECK(ap1("seq=2;i=100;b=3;ct=1,,2", c) == SET_PARSE);
    CHECK(eq(c, before));
    CHECK(ap1("seq=1;i=100", c) == SET_OLD);
    CHECK(eq(c, before)); }

  beginCase("ota_enabled_parsed_and_clamped");
  { BoxSettings c;
    CHECK(c.ota_enabled == 0);
    CHECK(ap1("seq=1;i=200", c) == SET_OK && c.ota_enabled == 0);              // absent from the first body: still off
    CHECK(ap1("seq=1;ota_enabled=0", c) == SET_OLD);
    CHECK(ap1("seq=2;ota_enabled=1", c) == SET_OK && c.ota_enabled == 1);
    c = BoxSettings();
    CHECK(ap1("seq=1;ota_enabled=0", c) == SET_OK && c.ota_enabled == 0);
    CHECK(ap1("seq=2;ota_enabled=1", c) == SET_OK && c.ota_enabled == 1);
    CHECK(ap1("seq=3;ota_enabled=2", c) == SET_CLAMPED && c.ota_enabled == 1);
    CHECK(ap1("seq=4;ota_enabled=0", c) == SET_OK);
    CHECK(ap1("seq=5;ota_enabled=-1", c) == SET_CLAMPED && c.ota_enabled == 0);
    CHECK(ap1("seq=6;i=200", c) == SET_OK && c.ota_enabled == 0);              // absent: the kill switch stays set
    CHECK(ap1("seq=7;ota_enabled=300", c) == SET_CLAMPED && c.ota_enabled == 1); }

  beginCase("sign_vectors");
  { bool dirOk = false;
    std::vector<JsonDocument> sign = vecLoad("sign-", &dirOk);
    CHECK(dirOk);
    int n = 0, ok = 0, bad = 0;
    for (auto &d : sign) {
      std::string body = d["body"] | "";
      if (strcmp(d["kind"] | "", "sign") != 0 || body.compare(0, 4, "seq=") != 0) continue;
      uint8_t pub[65];
      if (!vecPub(d["pub"] | "", pub)) { printf("  FAIL key %s\n", (const char *)(d["pub"] | "")); g_fail++; continue; }
      std::string sig = d["sig_hex"] | "";
      bool expect = d["expect"] | false;
      BoxSettings c, before;
      SetVerdict v = settingsApply(body.c_str(), sig.c_str(), (uint32_t)atol(body.c_str() + 4), c, pub);
      if (expect) { CHECK(v == SET_OK || v == SET_CLAMPED); ok++; }
      else { CHECK(v == SET_BADSIG); CHECK(eq(c, before)); bad++; }
      n++;
    }
    printf("  %d settings sign vectors (%d accepted, %d refused)\n", n, ok, bad);
    CHECK(n >= 4 && ok >= 1 && bad >= 3);
    /* Rootstock's signed vector under the box's real key must NOT verify (test key != SETTINGS_PUB). */
    BoxSettings c;
    CHECK(settingsApply("seq=1;i=300;u=900;b=12;ct=630,735,840;ce=0;cg=4;hr=95;hm=30;s1=12000;s2=11800;s3=11500;ota_enabled=1",
        "ecbf479e43d2838cd98d965b792a5aa6b18280271c7b4b467e67b66737580c307ad109f3b6fb5d503cc508e9f032357ba2e4f83bae56814c6957e6452f2d9126",
        1, c) == SET_BADSIG); }

  beginCase("kv_vectors");
  { bool dirOk = false;
    std::vector<JsonDocument> kv = vecLoad("kv-", &dirOk);
    CHECK(dirOk);
    int nDec = 0, nRej = 0, nEnc = 0;
    for (auto &d : kv) {
      std::string id = d["id"] | "", op = d["op"] | "";
      if (id.find("settings") == std::string::npos && id.find("decode-rejects") == std::string::npos) continue;
      if (op == "decode" && d["expect_error"].as<bool>()) {                    // must not apply, signed or not
        std::string body = d["body"] | "";
        BoxSettings c, before;
        CHECK(!settingsParseBody(body.c_str(), before, c, nullptr));
        nRej++;
      } else if (op == "decode" && id == "kv-decode-settings") {
        std::string body = d["body"] | "";
        BoxSettings base, out; bool clamped = true;
        CHECK(settingsParseBody(body.c_str(), base, out, &clamped) && !clamped);
        CHECK(out.interval_s == 300 && out.upload_s == 900 && out.batch == 12 && out.cam_n == 3 && out.cam_min[2] == 840);
        CHECK(out.shed1_mv == 12000 && out.shed2_mv == 11800 && out.shed3_mv == 11500 && out.ota_enabled == 1);
        CHECK(out.seq == 2);
        nDec++;
      } else if (op == "encode" && id == "kv-encode-settings-defaults") {
        BoxSettings s; s.seq = d["values"]["seq"] | 0; s.ota_enabled = d["values"]["ota_enabled"] | 0;   // Rootstock defaults 1, the box 0
        char buf[SETTINGS_BODY_MAX + 1];
        CHECK(settingsEncode(s, buf, sizeof buf) > 0);
        CHECK(std::string(buf) == (const char *)d["expect"]);
        BoxSettings back, none;                                                // and the box reads its own encoding
        CHECK(settingsParseBody(buf, none, back, nullptr) && eq(back, s));
        nEnc++;
      }
    }
    printf("  kv vectors: %d decode, %d reject, %d encode\n", nDec, nRej, nEnc);
    CHECK(nDec == 1 && nRej >= 2 && nEnc == 1); }

  beginCase("settings_sign_vectors");
  { // Rootstock's signer guards (settings_sign): the box takes the same body and, where the signer
    // refuses, still ends inside the same bounds. PROTOCOL.md: the box clamps the merged set (CLAMPED);
    // "seq = last + 1" is the signer's rule, the box's is "above its own seq" (a box that missed a
    // daily re-sign must still take the current seq).
    bool dirOk = false;
    std::vector<JsonDocument> vs = vecLoad("settings-", &dirOk);
    CHECK(dirOk);
    int n = 0, nSigned = 0, nShed = 0, nSeq = 0;
    for (auto &d : vs) {
      if (strcmp(d["kind"] | "", "settings_sign") != 0) continue;
      JsonObject v = d["values"];
      BoxSettings want;
      want.seq = d["seq"] | 0u;
      want.interval_s = v["i"]; want.upload_s = v["u"]; want.batch = v["b"];
      want.cam_ev = v["ce"]; want.cam_gain = v["cg"]; want.heat_rh = v["hr"]; want.heat_min = v["hm"];
      want.shed1_mv = v["s1"]; want.shed2_mv = v["s2"]; want.shed3_mv = v["s3"]; want.ota_enabled = v["ota_enabled"];
      { std::string ct = v["ct"] | ""; want.cam_n = 0; memset(want.cam_min, 0, sizeof want.cam_min);
        for (size_t at = 0; !ct.empty() && want.cam_n < 4;) {
          size_t e = ct.find(',', at); want.cam_min[want.cam_n++] = (uint16_t)atoi(ct.c_str() + at);
          if (e == std::string::npos) break; at = e + 1; } }
      char body[SETTINGS_BODY_MAX + 1];
      CHECK(settingsEncode(want, body, sizeof body) > 0);                     // the box's canonical body
      if (d["expect_body"].is<const char *>()) CHECK(strcmp(body, d["expect_body"]) == 0);
      long s1 = v["s1"], s2 = v["s2"], s3 = v["s3"];
      bool shedBad = s1 > 14000 || s2 > 14000 || s3 > 14000 || s1 - s2 < 200 || s2 - s3 < 200;
      uint32_t last = d["last_seq"] | 0u;
      bool seqJump = want.seq != last + 1;
      bool refused = strcmp(d["expect"] | "", "refused") == 0;
      CHECK(refused == (shedBad || seqJump));                                // the box's bounds name the same refusals
      BoxSettings c; c.seq = last;
      SetVerdict r = ap(body, want.seq, c);
      CHECK(c.shed1_mv <= 14000 && c.shed2_mv <= 14000 && c.shed3_mv <= 14000);
      CHECK(c.shed1_mv - c.shed2_mv >= 200 && c.shed2_mv - c.shed3_mv >= 200);
      CHECK(c.seq == want.seq);
      if (shedBad) { CHECK(r == SET_CLAMPED); nShed++; }
      else { CHECK(r == SET_OK && eq(c, want)); }
      if (seqJump) {
        nSeq++;
        BoxSettings old; old.seq = want.seq;                                  // never at or below its own seq
        CHECK(ap(body, want.seq, old) == SET_OLD);
      }
      if (!refused) nSigned++;
      n++;
    }
    printf("  %d settings_sign vectors (%d signed, %d shed refusals, %d seq refusals)\n", n, nSigned, nShed, nSeq);
    CHECK(n >= 5 && nSigned >= 1 && nShed >= 3 && nSeq >= 1); }

  beginCase("settings_json_bounds");
  { // protocol/1.7/settings.json: key order, every range and every default, against the box.
    std::string text;
    JsonDocument sj;
    CHECK(vecRead(vecDir() + "/settings.json", text) && !deserializeJson(sj, text));
    BoxSettings def;
    char enc[SETTINGS_BODY_MAX + 1];
    CHECK(settingsEncode(def, enc, sizeof enc) > 0);
    std::string order;
    for (JsonVariant k : sj["order"].as<JsonArray>()) order += std::string(order.empty() ? "" : ";") + k.as<const char *>() + "=";
    std::string encKeys;                                                      // "seq=;i=;..." from the box's own encoding
    for (const char *p = enc; *p;) {
      const char *eqp = strchr(p, '='), *sc = strchr(p, ';');
      encKeys += std::string(encKeys.empty() ? "" : ";") + std::string(p, eqp - p + 1);
      if (!sc) break; p = sc + 1;
    }
    CHECK(order == encKeys);
    int nKeys = 0;
    for (JsonPair kv : sj["keys"].as<JsonObject>()) {
      std::string key = kv.key().c_str();
      JsonObject k = kv.value();
      if (key == "seq") { nKeys++; continue; }
      long lo = k["min"], hi = k["max"];
      if (key == "ct") {
        CHECK(lo == 0 && hi == 1439 && (k["max_items"] | 0) == 4);
        BoxSettings c; CHECK(ap1("seq=1;ct=-1,1440,0,1439,5", c) == SET_CLAMPED);
        CHECK(c.cam_n == 4 && c.cam_min[0] == 0 && c.cam_min[1] == 1439 && c.cam_min[2] == 0 && c.cam_min[3] == 1439);
        CHECK(std::string(enc).find(std::string("ct=") + (const char *)k["default"] + ";") != std::string::npos);
        nKeys++; continue;
      }
      auto one = [&](long x, SetVerdict wantV, long wantGot) {
        BoxSettings c; c.shed1_mv = 14000; c.shed2_mv = 12000; c.shed3_mv = 11300;   // room for any single step
        if (key == "s1") c.shed1_mv = 14000, c.shed2_mv = 11600, c.shed3_mv = 11300;
        std::string b = "seq=1;" + key + "=" + std::to_string(x);
        SetVerdict r = ap(b, 1, c);
        long got = key == "i" ? c.interval_s : key == "u" ? c.upload_s : key == "b" ? c.batch : key == "ce" ? c.cam_ev
                 : key == "cg" ? c.cam_gain : key == "hr" ? c.heat_rh : key == "hm" ? c.heat_min : key == "s1" ? c.shed1_mv
                 : key == "s2" ? c.shed2_mv : key == "s3" ? c.shed3_mv : c.ota_enabled;
        if (r != wantV || got != wantGot) printf("  %s=%ld -> verdict %d got %ld\n", key.c_str(), x, (int)r, got);
        CHECK(r == wantV && got == wantGot);
      };
      if (key == "s2" || key == "s3") {                                       // the descending rule lowers these when at the
        one(lo, SET_OK, lo); one(lo - 1, SET_CLAMPED, lo); nKeys++;          // ceiling, so only the floors are seen alone
        BoxSettings c; CHECK(ap1("seq=1;s1=14000;s2=14001;s3=14001", c) == SET_CLAMPED);
        CHECK(c.shed1_mv == 14000 && c.shed2_mv == 13800 && c.shed3_mv == 13600);
      } else {
        one(lo, SET_OK, lo); one(hi, SET_OK, hi); one(lo - 1, SET_CLAMPED, lo); one(hi + 1, SET_CLAMPED, hi); nKeys++;
      }
      long dv = k["default"];
      if (key == "ota_enabled") CHECK(def.ota_enabled == 0 && dv == 1);      // the box starts OFF (review item 5); the Pi's
      else {                                                                 // per-device default is 0 too (plan, R10)
        std::string want = key + "=" + std::to_string(dv);
        size_t at = std::string(";") .append(enc).find(";" + want + ";");
        if (at == std::string::npos && std::string(enc).size() >= want.size())
          at = std::string(enc).compare(std::string(enc).size() - want.size(), want.size(), want) == 0 ? 0 : std::string::npos;
        if (at == std::string::npos) printf("  default %s not in '%s'\n", want.c_str(), enc);
        CHECK(at != std::string::npos);
      }
    }
    printf("  settings.json: %d keys checked\n", nKeys);
    CHECK(nKeys == 13); }

  beginCase("save_load_roundtrip");
  { g_nvs.clear();
    BoxSettings s;
    s.interval_s = 150; s.upload_s = 1200; s.batch = 7; s.cam_n = 4;
    s.cam_min[0] = 1; s.cam_min[1] = 2; s.cam_min[2] = 1439; s.cam_min[3] = 700;
    s.cam_ev = -2; s.cam_gain = 6; s.heat_rh = 99; s.heat_min = 120;
    s.shed1_mv = 12500; s.shed2_mv = 12100; s.shed3_mv = 11700; s.seq = 4000000000u; s.ota_enabled = 0;
    CHECK(settingsSave(s));
    CHECK(g_nvs.size() == 2);
    for (auto &kvp : g_nvs) CHECK(kvp.first.compare(0, 5, "ps17/") == 0);
    BoxSettings back; back.interval_s = 61;
    settingsLoad(back);
    CHECK(eq(back, s));
    BoxSettings z; z.cam_n = 0; memset(z.cam_min, 0, sizeof z.cam_min); settingsSave(z); BoxSettings zb; zb.cam_n = 3; settingsLoad(zb);
    CHECK(eq(zb, z));                                                          // cam_n 0 survives
    unsigned w = g_nvsWrites;
    CHECK(settingsSave(s));
    CHECK(g_nvsWrites == w + 2);                                               // main store then floor
    g_nvsFailWrites = true; CHECK(!settingsSave(z)); g_nvsFailWrites = false;          // a refused write is not a crash
    settingsLoad(back); CHECK(eq(back, s));
    settingsLoad(back);                                                        // atomic apply + save + reload
    BoxSettings live; CHECK(ap1("seq=3;i=222;s3=11000", live) == SET_CLAMPED);
    settingsSave(live); BoxSettings re; settingsLoad(re); CHECK(eq(re, live) && re.shed3_mv == 11300); }

  beginCase("corrupt_store_loads_defaults");
  { BoxSettings def;
    g_nvs.clear();
    BoxSettings c; c.interval_s = 77; c.seq = 9; settingsLoad(c);
    CHECK(eq(c, def));                                                         // missing store
    BoxSettings good; good.seq = 5; good.interval_s = 200;
    settingsSave(good);
    std::string key = "ps17/set_kv";
    std::string goodv = g_nvs[key];
    g_nvs.erase("ps17/set_flr");                                               // no floor here: plain defaults (floor cases below)
    const char *bad[] = { "garbage", "", "seq=5;i=200", "seq=5;i=5;u=900;b=12;ct=630;ce=0;cg=4;hr=95;hm=30;s1=12000;s2=11800;s3=11500;ota_enabled=1",
      "seq=5;i=200;u=900;b=12;ct=630;ce=0;cg=4;hr=95;hm=30;s1=12000;s2=11800;s3=11500;ota_enabled=", "\xff\xfe;;==",
      "seq=5;i=200;u=900;b=12;ct=630;ce=0;cg=4;hr=95;hm=30;s1=12000;s2=11800;s3=11500;ota_enabled=1;ota_enabled=1" };
    for (const char *b : bad) {
      g_nvs[key] = b;
      BoxSettings x; x.interval_s = 123; x.seq = 99; settingsLoad(x);
      if (!eq(x, def)) printf("  not defaults for stored '%s'\n", b);
      CHECK(eq(x, def));
    }
    for (size_t cut = 0; cut < goodv.size(); cut++) {                          // a torn value: every prefix is refused
      g_nvs[key] = goodv.substr(0, cut);
      BoxSettings x; x.seq = 99; settingsLoad(x);
      CHECK(eq(x, def));
    }
    g_nvs[key] = goodv;
    BoxSettings x; settingsLoad(x); CHECK(eq(x, good)); }

  beginCase("checked_save_and_floor");
  { g_nvs.clear();
    BoxSettings s; s.seq = 5; s.ota_enabled = 0;
    g_nvsFailAfter = 0;                                                        // the floor write fails
    CHECK(!settingsSave(s));
    CHECK(g_nvs.empty());                                                      // and the main store is not written
    g_nvsFailAfter = 1;                                                        // floor ok, main write fails
    CHECK(!settingsSave(s));
    CHECK(g_nvs.count("ps17/set_flr") == 1 && g_nvs.count("ps17/set_kv") == 0);
    { g_nvs.clear();                                                           // kill switch survives a failed main write
      BoxSettings a; a.seq = 5; a.ota_enabled = 1; CHECK(settingsSave(a));
      BoxSettings b = a; b.seq = 6; b.ota_enabled = 0;
      g_nvsFailAfter = 1; CHECK(!settingsSave(b));                             // floor (6,0) written, main still seq 5
      BoxSettings l; settingsLoad(l); CHECK(eq(l, a));                         // valid main wins
      g_nvs["ps17/set_kv"] = "corrupt";
      BoxSettings m; settingsLoad(m); CHECK(m.seq == 5 && m.ota_enabled == 0); // then lost main: newest kill switch kept
      g_nvs.clear(); }
    CHECK(settingsSave(s) && g_nvs["ps17/set_flr"] == "5,0");
    BoxSettings x; settingsLoad(x); CHECK(eq(x, s));                           // a valid main store ignores the floor
    g_nvs["ps17/set_flr"] = "9,1"; settingsLoad(x); CHECK(eq(x, s));
    g_nvs["ps17/set_flr"] = "5,0";
    g_nvs["ps17/set_kv"] = "corrupt";                                          // corrupt main + floor (5,0)
    BoxSettings y; settingsLoad(y);
    BoxSettings def;
    CHECK(y.seq == 4 && y.ota_enabled == 0);
    y.seq = 4; y.ota_enabled = 0; CHECK(eq(y, [&] { BoxSettings e = def; e.seq = 4; e.ota_enabled = 0; return e; }()));
    CHECK(ap1("seq=3;i=200", y) == SET_OLD);
    CHECK(ap1("seq=5;i=200", y) == SET_OK && y.seq == 5 && y.ota_enabled == 0);
    g_nvs.erase("ps17/set_kv");                                                // missing main + floor (0,1): plain defaults
    g_nvs["ps17/set_flr"] = "0,1";
    BoxSettings z; settingsLoad(z); CHECK(eq(z, def) && z.ota_enabled == 0);   // seq 0: nothing signed, OTA stays off
    const char *badf[] = { "garbage", "", "5", "5,", ",1", "5,2", "5,-1", "-1,0", "4294967296,0", "5,0,1", "5;0", "a,b" };
    for (const char *b : badf) {
      g_nvs["ps17/set_flr"] = b; BoxSettings w; w.seq = 77; settingsLoad(w);
      if (!eq(w, def)) printf("  floor '%s' not ignored\n", b);
      CHECK(eq(w, def));
    }
    g_nvs["ps17/set_flr"] = "0,0";                                             // floor seq 0: seq stays 0, kill switch kept
    BoxSettings v; settingsLoad(v); CHECK(v.seq == 0 && v.ota_enabled == 0);
    g_nvs.clear();                                                             // neither store
    settingsLoad(v); CHECK(eq(v, def));
    // torn inside a number that then clamps: "i=9" corrupted to "i=99999"
    BoxSettings good; good.interval_s = 900; good.seq = 7;
    settingsSave(good);
    std::string gv = g_nvs["ps17/set_kv"];
    size_t at = gv.find("i=900");
    g_nvs["ps17/set_kv"] = gv.substr(0, at) + "i=99999" + gv.substr(at + 5);
    BoxSettings t; settingsLoad(t);                                            // clamps, so refused; floor (7,0) applies
    CHECK(t.interval_s == 300 && t.seq == 6 && t.ota_enabled == good.ota_enabled);
    g_nvs["ps17/set_kv"] = gv.substr(0, at) + "i=9";                           // really cut short inside the number
    BoxSettings t2; settingsLoad(t2); CHECK(t2.interval_s == 300 && t2.seq == 6);
    g_nvs.erase("ps17/set_flr");
    g_nvs["ps17/set_kv"] = gv.substr(0, at) + "i=99999" + gv.substr(at + 5);
    BoxSettings t3; settingsLoad(t3); CHECK(eq(t3, def)); }

  if (getenv("SETTEST_CANARY")) { beginCase("canary"); CHECK(false); }
  delete K; delete K2;
  printf("\nsettings_host_test: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
