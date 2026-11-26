#pragma once
/*
 * simvec.h - box_sim --vectors DIR: runs the REAL 1.7 headers against Rootstock's protocol vectors
 * (DIR is protocol/1.7, read only) and says, per vector, whether the box and the server agree.
 *
 * What a box can say about each kind of vector:
 *   http          the X-Sig on every request (POST over body, GET over path+query) recomputed with the
 *                 box's own signing code and the TEST-ONLY device key; the reply class the box takes
 *                 from the status; the box's parse of the reply the server is expected to send
 *                 (ack_through, resend_from, missing, settings, ota); settings and manifests verified
 *                 and applied/checked as the box does; the GET path the box builds; the 401 clock_skew
 *                 re-post body (mlDesyncBatch). Vectors about what only a server does (auth, storage,
 *                 quarantine, halting a release) have nothing for the box to check and count n/a.
 *   sign          ecdsaP256Verify against the vector's key.
 *   settings_sign the box is handed the body the server's signer refused (signed here with the TEST-ONLY
 *                 settings key): it must not apply it as sent. A body the signer accepts must apply.
 *   kv            decode as kvGet/kvWellFormed; the settings encode round trip. Other encodes are the
 *                 server's.
 * A vector agrees when every check that applies passes, disagrees when one fails, n/a when none applies.
 */
#include <openssl/ecdsa.h>
#include <openssl/bn.h>

struct VecProbe : SimLink {
  static bool sign(const char *keyHex, const std::string &msg, long ts, char hex[65]) {
    char pfx[16], sig[65];
    if (msg.empty()) return false;
    if (signBatch(keyHex, "h", msg.c_str(), msg.size(), (uint32_t)ts, pfx, sig) != 0) return false;
    memcpy(hex, sig, 65);
    return true;
  }
  /* a GET signs path+query, the same HMAC over "<ts>." + text */
  static bool signGet(const char *keyHex, const std::string &pq, long ts, char hex[65]) {
    uint8_t key[32];
    if (!decodeKey(keyHex, key)) return false;
    char pfx[16];
    int pl = snprintf(pfx, sizeof pfx, "%lu.", (unsigned long)ts);
    bool ok = hmacRaw(key, sizeof key, (const uint8_t *)pfx, (size_t)pl, (const uint8_t *)pq.c_str(), pq.size(), hex);
    memset(key, 0, sizeof key);
    return ok;
  }
};

struct VecRun {
  int total = 0, agree = 0, disagree = 0, na = 0, checks = 0;
  std::map<std::string, std::array<int, 4>> byKind;   // total, agree, disagree, n/a
  std::string dir;
  JsonDocument devKeys, extraKeys, sigs;
  uint8_t pubSettings[65], pubK1[65], pubK2[65];
  EVP_PKEY *settingsPriv = nullptr;
  // per vector
  int vChecks = 0, vFail = 0;
  std::string vId, vFile;

  void check(bool ok, const char *what) {
    vChecks++;
    checks++;
    if (!ok) { vFail++; printf("DISAGREE %s: %s\n", vFile.c_str(), what); }
  }
  void note(const char *kind) {
    auto &k = byKind[kind];
    total++;
    k[0]++;
    if (vFail) { disagree++; k[2]++; }
    else if (vChecks) { agree++; k[1]++; }
    else { na++; k[3]++; }
  }
};

static std::string vhex(const uint8_t *p, size_t n) {
  static const char *d = "0123456789abcdef";
  std::string s;
  for (size_t i = 0; i < n; i++) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
  return s;
}

/* r||s hex from an ECDSA/SHA-256 signature made with the TEST-ONLY settings key */
static bool vsignSettings(VecRun &V, const std::string &body, std::string &sigHex) {
  if (!V.settingsPriv) return false;
  EVP_MD_CTX *c = EVP_MD_CTX_new();
  size_t n = 0;
  uint8_t der[128];
  bool ok = EVP_DigestSignInit(c, nullptr, EVP_sha256(), nullptr, V.settingsPriv) == 1 &&
            EVP_DigestSign(c, nullptr, &n, (const uint8_t *)body.data(), body.size()) == 1 && n <= sizeof der &&
            EVP_DigestSign(c, der, &n, (const uint8_t *)body.data(), body.size()) == 1;
  EVP_MD_CTX_free(c);
  if (!ok) return false;
  const uint8_t *p = der;
  ECDSA_SIG *s = d2i_ECDSA_SIG(nullptr, &p, (long)n);
  if (!s) return false;
  const BIGNUM *r, *ss;
  ECDSA_SIG_get0(s, &r, &ss);
  uint8_t raw[64] = {0};
  BN_bn2binpad(r, raw, 32);
  BN_bn2binpad(ss, raw + 32, 32);
  ECDSA_SIG_free(s);
  sigHex = vhex(raw, 64);
  return true;
}

static std::string vkeyFor(VecRun &V, const std::string &signedWith) {
  // "ID@epoch": device-keys.json holds ID with its current epoch; extra-keys.json holds the others by "ID@epoch"
  size_t at = signedWith.find('@');
  std::string id = signedWith.substr(0, at), ep = at == std::string::npos ? "" : signedWith.substr(at + 1);
  JsonVariantConst d = V.devKeys[id];
  if (!d.isNull() && std::to_string((int)(d["epoch"] | -1)) == ep) return d["key_hex"] | "";
  JsonVariantConst x = V.extraKeys[signedWith];
  if (x.is<const char *>()) return x.as<const char *>();
  return "";
}

/* the X-Sig of one request, recomputed */
static void vcheckXSig(VecRun &V, JsonVariantConst req, const char *signedWith, const char *sigCheck, const char *label) {
  if (!sigCheck || strcmp(sigCheck, "valid")) return;                // mismatch / malformed / absent are the server's to refuse
  std::string xs = req["headers"]["X-Sig"] | "";
  size_t dot = xs.find('.');
  if (dot == std::string::npos) { V.check(false, label); return; }
  long ts = atol(xs.substr(0, dot).c_str());
  std::string key = vkeyFor(V, signedWith ? signedWith : "");
  if (key.size() != 64) return;                                      // a key the vectors do not give: nothing to say
  bool get = !strcmp(req["method"] | "", "GET");
  std::string body = req["body"] | "";
  std::string text = get ? std::string(req["path"] | "") : body;
  char hex[65] = "";
  bool ok = get ? VecProbe::signGet(key.c_str(), text, ts, hex) : VecProbe::sign(key.c_str(), text, ts, hex);
  V.check(ok && xs.substr(dot + 1) == hex, label);
}

static ReplyClass vwantClass(int status, const std::string &code, bool carriedLost) {
  if (status >= 200 && status < 300) return ReplyClass::Ok;
  if (status == 401) return code == "clock_skew" ? ReplyClass::ClockSkew : ReplyClass::AuthFail;
  if (status == 400 && (carriedLost || code == "lost_above_high_water")) return ReplyClass::LostRejected;
  return ReplyClass::Retry;
}

static void vhttp(VecRun &V, JsonVariantConst d) {
  JsonVariantConst req = d["request"], ex = d["expect"];
  for (JsonVariantConst s : d["setup"].as<JsonArrayConst>())
    vcheckXSig(V, s, s["signed_with"] | "", s["sig_check"] | "", "setup X-Sig differs from the box's HMAC");
  vcheckXSig(V, req, d["signed_with"] | "", d["sig_check"] | "", "X-Sig differs from the box's HMAC");

  int status = ex["status"] | 0;
  std::string body = req["body"] | "";
  bool post = !strcmp(req["method"] | "", "POST");
  if (post && status) {
    std::string code = ex["json"]["error"] | "";
    bool lostBody = body.size() && body[0] == '{' && body.find("\"lost\"") != std::string::npos;
    ReplyClass got = classifyReply(status, code.c_str(), lostBody);
    V.check(got == vwantClass(status, code, lostBody), "classifyReply disagrees on the status");
  }
  // the 401 clock_skew story: the box strips the time fields and re-posts the same batch
  for (JsonVariantConst s : d["setup"].as<JsonArrayConst>()) {
    if (!(s["expect"]["json"]["error"] | "")[0] || strcmp(s["expect"]["json"]["error"] | "", "clock_skew")) continue;
    std::string b = s["body"] | "";
    std::vector<char> buf(b.size() + 64);
    memcpy(buf.data(), b.c_str(), b.size() + 1);
    int n = mlDesyncBatch(buf.data(), b.size(), buf.size());
    V.check(n >= 0 && std::string(buf.data(), (size_t)n) == body, "mlDesyncBatch does not give the re-post body");
    V.check(!strncmp((req["headers"]["X-Sig"] | ""), "0.", 2), "the re-post is signed with ts 0");
  }
  // the GET path the box builds
  if (!post && !strcmp(req["method"] | "", "GET")) {
    std::string p = req["path"] | "";
    size_t k = p.rfind("&device=");
    if (k != std::string::npos) {
      char out[256];
      int n = mlGetPath(p.substr(0, k).c_str(), p.substr(k + 8).c_str(), out, sizeof out);
      V.check(n > 0 && p == out, "mlGetPath builds another path than the server verifies");
    }
  }
  // the reply the server is expected to send, taken in by the box
  JsonVariantConst j = ex["json"];
  if (status == 200 && j.is<JsonObjectConst>() && (j["ack_through"].is<long long>() || j["settings"].is<JsonObjectConst>() ||
                                                    j["ota"].is<JsonObjectConst>() || j.containsKey("resend_from"))) {
    JsonDocument rd;
    rd["status"] = "ok";
    rd["ack_through"] = j["ack_through"].is<long long>() ? (long long)j["ack_through"] : 0;   // the vectors list only the keys under test
    if (j.containsKey("resend_from")) rd["resend_from"] = j["resend_from"];
    if (j["missing"].is<JsonArrayConst>()) rd["missing"] = j["missing"];
    std::string sBody, oBody, sSig, oSig, okey;
    if (j["settings"].is<JsonObjectConst>()) {
      sBody = j["settings"]["body"] | "";
      JsonVariantConst sg = V.sigs["settings"][sBody];
      sSig = sg.is<const char *>() ? sg.as<const char *>() : std::string(128, '0');
      rd["settings"]["body"] = sBody;
      rd["settings"]["sig"] = sSig;
      rd["settings"]["seq"] = j["settings"]["seq"];
    }
    if (j["ota"].is<JsonObjectConst>()) {
      oBody = j["ota"]["body"] | "";
      okey = j["ota"]["key"] | "";
      JsonVariantConst sg = V.sigs[std::string("ota-") + okey][oBody];
      oSig = sg.is<const char *>() ? sg.as<const char *>() : std::string(128, '0');
      rd["ota"]["body"] = oBody;
      rd["ota"]["sig"] = oSig;
      rd["ota"]["key"] = okey;
    }
    std::string txt;
    serializeJson(rd, txt);
    Reply R;
    bool ok = parseReply(txt.c_str(), txt.size(), R);
    V.check(ok, "parseReply refuses a reply the server is specified to send");
    if (ok) {
      if (j["ack_through"].is<long long>()) V.check(R.ackThrough == (long long)j["ack_through"], "ack_through read wrongly");
      if (j.containsKey("resend_from")) V.check(R.resendFrom == (j["resend_from"].isNull() ? -1 : (long long)j["resend_from"]), "resend_from read wrongly");
      if (j["missing"].is<JsonArrayConst>()) {
        size_t want = std::min<size_t>(j["missing"].size(), REPLY_MAX_RANGES);
        V.check(R.nMissing == want, "missing ranges read wrongly");
      }
      if (!sBody.empty()) {
        V.check(!strcmp(R.setBody, sBody.c_str()) && R.setSeq == (uint32_t)(j["settings"]["seq"] | 0), "settings block read wrongly");
        if (sSig != std::string(128, '0')) {
          BoxSettings cur;
          cur.seq = 0;
          SetVerdict sv = settingsApply(R.setBody, R.setSig, R.setSeq, cur, V.pubSettings);
          // a tampered body (i=299) carries a signature for another body in signatures.json: only an OK one is checked
          V.check(sv == SET_OK || sv == SET_CLAMPED, "settingsApply refuses a settings block signed by the settings key");
        }
      }
      if (!oBody.empty() && oSig != std::string(128, '0')) {
        Manifest m;
        const uint8_t *k1 = V.pubK1, *k2 = V.pubK2;
        size_t keep = otaMinImage;
        otaMinImage = 1;                                               // the vector images are 25 bytes
        ManVerdict mv = manifestCheck(R.otaBody, R.otaSig, "1.7.0", 0, "", (uint32_t)(d["now"] | 0), (size_t)OTA_SLOT_BYTES, m, k1, k2);
        otaMinImage = keep;
        V.check(mv == MAN_OK, "manifestCheck refuses the offered manifest");
      }
    }
  }
}

static void vsign(VecRun &V, JsonVariantConst d) {
  uint8_t pub[65];
  if (!vecPub(d["pub"] | "", pub)) { V.check(false, "cannot read the vector's public key"); return; }
  std::string body = d["body"] | "", sig = d["sig_hex"] | "";
  bool got = ecdsaP256Verify(pub, (const uint8_t *)body.data(), body.size(), sig.c_str());
  V.check(got == (bool)d["expect"], "ecdsaP256Verify and the vector disagree");
}

static std::string vjoinSettings(JsonVariantConst vals, long seq) {
  static const char *ord[] = {"seq", "i", "u", "b", "ct", "ce", "cg", "hr", "hm", "s1", "s2", "s3", "ota_enabled"};
  std::string s;
  for (const char *k : ord) {
    std::string v;
    if (!strcmp(k, "seq")) v = std::to_string(seq);
    else if (vals[k].is<const char *>()) v = vals[k].as<const char *>();
    else if (!vals[k].isNull()) v = std::to_string((long long)vals[k]);
    else continue;
    if (!s.empty()) s += ';';
    s += std::string(k) + "=" + v;
  }
  return s;
}

static void vsettingsSign(VecRun &V, JsonVariantConst d) {
  long seq = d["seq"] | 0, last = d["last_seq"] | 0;
  std::string body = vjoinSettings(d["values"], seq), sig;
  if (!vsignSettings(V, body, sig)) { V.check(false, "cannot sign with the TEST-ONLY settings key"); return; }
  BoxSettings cur;
  cur.seq = (uint32_t)last;
  SetVerdict sv = settingsApply(body.c_str(), sig.c_str(), (uint32_t)seq, cur, V.pubSettings);
  std::string ex = d["expect"] | "";
  if (ex == "signed") {
    V.check(sv == SET_OK, "the box refuses a body the signer accepts");
    std::string eb = d["expect_body"] | "";
    if (!eb.empty()) V.check(eb == body, "the vector's expect_body differs from the field order the box expects");
    char enc[400];
    V.check(settingsEncode(cur, enc, sizeof enc) > 0 && eb == enc, "settingsEncode does not give the signer's body");
  } else if ((d["id"] | "") == std::string("settings-refuse-seq-jump")) {
    return;   // "exactly last + 1" is the signer's guard; the box has no last_sent, it only requires seq > its own (n/a)
  } else {
    // refused by the signer: the box, handed it anyway, must not apply it as sent
    bool asSent = sv == SET_OK;
    bool safe = cur.shed1_mv <= 14000 && (int)cur.shed1_mv - (int)cur.shed2_mv >= 200 && (int)cur.shed2_mv - (int)cur.shed3_mv >= 200;
    V.check(!asSent && safe, "the box applies a body the signer refuses");
  }
}

static void vkv(VecRun &V, JsonVariantConst d) {
  std::string op = d["op"] | "", body = d["body"] | "";
  if (op == "decode") {
    if (!d["expect"].is<JsonObjectConst>()) {
      V.check(!kvWellFormed(body.c_str()), "kvWellFormed accepts a body the contract rejects");
      return;
    }
    V.check(kvWellFormed(body.c_str()), "kvWellFormed rejects a well-formed body");
    for (JsonPairConst kv : d["expect"].as<JsonObjectConst>()) {
      char out[128];
      V.check(kvGet(body.c_str(), kv.key().c_str(), out, sizeof out) && !strcmp(out, kv.value().as<const char *>()), "kvGet reads a value wrongly");
    }
  } else if (op == "encode" && (d["id"] | "") == std::string("kv-encode-settings-defaults")) {
    std::string eb = d["expect"] | "";
    BoxSettings base, out;
    bool cl = false;
    V.check(settingsParseBody(eb.c_str(), base, out, &cl), "settingsParseBody refuses the default settings body");
    char enc[400];
    V.check(settingsEncode(out, enc, sizeof enc) > 0 && eb == enc, "settingsEncode does not round trip the default body");
  }
}

static int runVectors(const std::string &dirArg) {
  VecRun V;
  V.dir = dirArg;
  setenv("PROTOCOL_DIR", dirArg.c_str(), 1);
  std::string t;
  if (!vecRead(dirArg + "/keys/TEST-ONLY/device-keys.json", t) || deserializeJson(V.devKeys, t)) { fprintf(stderr, "no device-keys.json under %s\n", dirArg.c_str()); return 2; }
  if (vecRead(dirArg + "/keys/TEST-ONLY/extra-keys.json", t)) deserializeJson(V.extraKeys, t);
  if (vecRead(dirArg + "/keys/TEST-ONLY/signatures.json", t)) deserializeJson(V.sigs, t);
  if (!vecPub("settings.pub.pem", V.pubSettings) || !vecPub("ota-k1.pub.pem", V.pubK1) || !vecPub("ota-k2.pub.pem", V.pubK2)) {
    fprintf(stderr, "cannot read the public keys under %s/keys\n", dirArg.c_str());
    return 2;
  }
  FILE *pf = fopen((dirArg + "/keys/TEST-ONLY/settings-key.pem").c_str(), "r");
  if (pf) { V.settingsPriv = PEM_read_PrivateKey(pf, nullptr, nullptr, nullptr); fclose(pf); }
  bool dirOk = false;
  std::vector<JsonDocument> docs = vecLoad("", &dirOk);
  if (!dirOk || docs.empty()) { fprintf(stderr, "no vectors under %s/vectors\n", dirArg.c_str()); return 2; }
  for (auto &doc : docs) {
    JsonVariantConst d = doc.as<JsonVariantConst>();
    std::string kind = d["kind"] | "";
    V.vChecks = V.vFail = 0;
    V.vId = d["id"] | "";
    V.vFile = V.vId;
    if (kind == "http") vhttp(V, d);
    else if (kind == "sign") vsign(V, d);
    else if (kind == "settings_sign") vsettingsSign(V, d);
    else if (kind == "kv") vkv(V, d);
    V.note(kind.c_str());
  }
  for (auto &kv : V.byKind)
    printf("  %-14s %3d vectors, %3d agree, %3d disagree, %3d n/a\n", kv.first.c_str(), kv.second[0], kv.second[1], kv.second[2], kv.second[3]);
  printf("%d vectors, %d agree, %d disagree, %d n/a (%d checks)\n", V.total, V.agree, V.disagree, V.na, V.checks);
  if (V.settingsPriv) EVP_PKEY_free(V.settingsPriv);
  return V.disagree ? 1 : 0;
}
