/*
 * Host test for the link helpers (src/linkcore.h: k=v config, interval, SHA-256,
 * base64, versions). The update download moved to test/ota_host_test.cpp. No board, no modem.
 *
 *   cd firmware/synthetic_wifi
 *   g++ -std=c++17 -Wall -I src -I test test/link_host_test.cpp -lcrypto -o ltest && ./ltest
 *
 * OpenSSL is used only here, as the independent reference for SHA-256 and
 * base64; the board uses linkcore.h's own.
 */
#include <openssl/evp.h>
#include <openssl/sha.h>

#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "arduino_shim.h"
#include "linkcore.h"

static int g_pass = 0, g_fail = 0;
static const char *g_case = "";
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #c); } } while (0)
static void beginCase(const char *n) { g_case = n; printf("== %s\n", n); }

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
static std::string mySha(const std::string &data, size_t step = 0) {
  Sha256 h;
  if (!step) h.update((const uint8_t *)data.data(), data.size());
  else for (size_t i = 0; i < data.size(); i += step) h.update((const uint8_t *)data.data() + i, std::min(step, data.size() - i));
  char hex[65]; h.hex(hex); return hex;
}

static std::string makeImage(size_t n, unsigned seed) {
  std::string s(n, '\0');
  unsigned x = seed;
  for (size_t i = 0; i < n; i++) { x = x * 1103515245u + 12345u; s[i] = (char)(x >> 16); }
  s[0] = (char)0xE9;
  return s;
}
int main() {
  // ---------------------------------------------------------- SHA-256
  beginCase("sha256 matches OpenSSL, whole and in pieces");
  CHECK(mySha("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(mySha("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  for (size_t n : {1, 55, 56, 63, 64, 65, 119, 128, 3072, 10007, 1048576}) {
    std::string d = makeImage(n, (unsigned)n);
    CHECK(mySha(d) == refSha(d));
    CHECK(mySha(d, 3072) == refSha(d));
    CHECK(mySha(d, 7) == refSha(d));
  }

  // ---------------------------------------------------------- base64
  beginCase("base64 decodes what OpenSSL encodes, refuses junk");
  for (size_t n : {0, 1, 2, 3, 4, 3071, 3072}) {
    std::string d = makeImage(n, 99), e = refB64(d);
    std::vector<uint8_t> out(4000);
    long got = b64decode(e.c_str(), e.size(), out.data(), out.size());
    CHECK(got == (long)n && std::string((char *)out.data(), n) == d);
  }
  { uint8_t o[16]; CHECK(b64decode("SGVsbG8=", 8, o, 16) == 5 && memcmp(o, "Hello", 5) == 0);
    CHECK(b64decode("SGV$bG8=", 8, o, 16) == -1);
    CHECK(b64decode("SGVsbG8=QQ", 10, o, 16) == -1);
    CHECK(b64decode("SGVsbG8gd29ybGQ=", 16, o, 4) == -1); }

  // ---------------------------------------------------------- versions
  beginCase("versions");
  CHECK(versionCmp("1.6.1", "1.6.0") > 0);
  CHECK(versionCmp("1.10.0", "1.9.9") > 0);
  CHECK(versionCmp("1.6", "1.6.0") == 0);
  CHECK(versionCmp("1.5.0", "1.6.0") < 0);
  CHECK(isVersion("1.6.1") && isVersion("2.0") && !isVersion("1") && !isVersion("1..2") && !isVersion("v1.6") && !isVersion("1.6.") );

  // ---------------------------------------------------------- config string
  beginCase("config: parse what the Pi sends, drop what is out of range");
  std::string sha = refSha("x");
  BoxCfg c;
  CHECK(cfgParse(String("v=1;i=150;b=12"), c) && c.v == 1 && c.interval_s == 150 && c.batch == 12 && c.ota.length() == 0);
  CHECK(cfgParse(String(("v=1;i=300;b=8;ota=1.6.1;osz=1040000;osha=" + sha).c_str()), c) &&
        std::string(c.ota.c_str()) == "1.6.1" && c.osz == 1040000 && std::string(c.osha.c_str()) == sha);
  CHECK(cfgParse(String("v=1;i=5;b=99"), c) && c.interval_s == 0 && c.batch == 0);
  CHECK(cfgParse(String(("v=1;ota=1.6.1;osz=99999999;osha=" + sha).c_str()), c) && c.ota.length() == 0);
  CHECK(cfgParse(String("v=1;ota=1.6.1;osz=1000;osha=ABC"), c) && c.ota.length() == 0);
  CHECK(cfgParse(String("v=1;ota=latest;osz=1000;osha=" + sha), c) && c.ota.length() == 0);
  CHECK(!cfgParse(String("i=150"), c));
  CHECK(cfgParse(String("v=2;iv=150;i=200"), c) && c.interval_s == 200);

  beginCase("interval: clamped, and the battery has the last word");
  CHECK(effectiveInterval(150, 0) == 150);
  CHECK(effectiveInterval(10, 0) == 60 && effectiveInterval(99999, 0) == 1800);
  CHECK(effectiveInterval(150, 12.6f) == 150);
  CHECK(effectiveInterval(150, 11.8f) == 600 && effectiveInterval(1200, 11.8f) == 1200);
  CHECK(effectiveInterval(150, 11.4f) == 900);

  if (getenv("LTEST_CANARY")) { beginCase("canary: must fail"); CHECK(1 == 2); }
  printf("\n%d checks passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
