#pragma once
/*
 * Reads the shared protocol 1.7 vectors for the host tests. Read only: the
 * directory belongs to the Pi server (Rootstock). $PROTOCOL_DIR is exported by
 * run_all.sh. A missing directory is a FAILURE the caller must report; the
 * vector tests never skip silently.
 */
#include <dirent.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <ArduinoJson.h>

static std::string vecDir() {
  const char *d = getenv("PROTOCOL_DIR");
  return d && *d ? d : "";
}
static bool vecRead(const std::string &path, std::string &out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  std::stringstream ss;
  ss << f.rdbuf();
  out = ss.str();
  return true;
}
/* Every vectors/ *.json whose file name starts with prefix, sorted, parsed. */
static std::vector<JsonDocument> vecLoad(const std::string &prefix, bool *dirOk = nullptr) {
  std::vector<JsonDocument> v;
  std::string dir = vecDir() + "/vectors";
  DIR *dp = vecDir().empty() ? nullptr : opendir(dir.c_str());
  if (dirOk) *dirOk = dp != nullptr;
  if (!dp) return v;
  std::vector<std::string> names;
  while (dirent *e = readdir(dp)) {
    std::string n = e->d_name;
    if (n.size() > 5 && n.compare(n.size() - 5, 5, ".json") == 0 && n.compare(0, prefix.size(), prefix) == 0)
      names.push_back(n);
  }
  closedir(dp);
  std::sort(names.begin(), names.end());
  for (auto &n : names) {
    std::string text;
    JsonDocument doc;
    if (vecRead(dir + "/" + n, text) && !deserializeJson(doc, text)) v.push_back(std::move(doc));
  }
  return v;
}
/* The 65-byte uncompressed point of a P-256 SubjectPublicKeyInfo PEM in keys/. */
[[maybe_unused]] static bool vecPub(const std::string &pemName, uint8_t out[65]) {
  std::string pem;
  if (!vecRead(vecDir() + "/keys/" + pemName, pem)) return false;
  std::string b64;
  std::istringstream ss(pem);
  std::string ln;
  while (std::getline(ss, ln))
    if (ln.rfind("-----", 0) != 0) for (char c : ln) if (c != '\r' && c != ' ') b64 += c;
  std::vector<uint8_t> der;
  uint32_t acc = 0; int bits = 0;
  for (char c : b64) {
    int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
    if (v < 0) continue;
    acc = acc << 6 | (uint32_t)v; bits += 6;
    if (bits >= 8) { bits -= 8; der.push_back((uint8_t)(acc >> bits)); }
  }
  static const uint8_t spki[26] = {0x30,0x59,0x30,0x13,0x06,0x07,0x2a,0x86,0x48,0xce,0x3d,0x02,0x01,0x06,0x08,0x2a,0x86,0x48,0xce,0x3d,0x03,0x01,0x07,0x03,0x42,0x00};
  if (der.size() != 91 || memcmp(der.data(), spki, 26) != 0 || der[26] != 0x04) return false;
  memcpy(out, der.data() + 26, 65);
  return true;
}
