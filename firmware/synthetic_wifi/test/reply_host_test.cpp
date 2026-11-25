/*
 * Host test for src/reply.h: the Pi's reply to a batch (ack_through, missing,
 * resend_from, signed settings and OTA offer), its HTTP Date, and the error
 * classes. Real vectors from $PROTOCOL_DIR (Rootstock's protocol/1.7, read
 * only). No board.
 *
 *   firmware/synthetic_wifi/test/run_all.sh reply
 *
 * Cases: reply_full_parse, reply_vectors (every 200 vector that carries a
 * reply body, parsed, signatures verified where the test key set has them),
 * reply_truncated_not_acked (Review Focus 1: cut at every byte, never
 * parsed), reply_rejects_malformed, http_date_parse, error_code_parse,
 * clock_skew_classified, lost_400_classified.
 * REPLYTEST_CANARY=1 adds one check that must fail.
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "reply.h"
#include "sigverify.h"
#include "vectors.h"

static int g_pass = 0, g_fail = 0;
static const char *g_case = "";
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #c); } } while (0)
static void beginCase(const char *n) { g_case = n; printf("== %s\n", n); }

/* Parse from an exactly sized heap copy, so ASan sees any read past len. */
static bool parseExact(const std::string &s, Reply &r, size_t len) {
  char *b = (char *)malloc(len ? len : 1);
  memcpy(b, s.data(), len);
  bool ok = parseReply(b, len, r);
  free(b);
  return ok;
}
static std::string SIG(char c) { return std::string(128, c); }

int main() {
  const std::string sbody = "seq=6;i=300;u=900;b=12;ct=630,735,840;ce=0;cg=4;hr=95;hm=30;s1=12000;s2=11800;s3=11500;ota_enabled=1";
  const std::string obody = "fw=1.7.1;min=1.7.0;size=25;sha256=05e6034f87eea9efdcb865d73324b4b9bd014b227cee75ddf2cac8deb001179e;seq=7;exp=1798178400;hw=phytoplex-a-wroom32d";
  const std::string full =
      "{\"status\":\"ok\",\"stored\":3,\"duplicate\":0,\"quarantined\":0,\"ack_through\":40,"
      "\"missing\":[[41,42],[50,50]],\"resend_from\":41,"
      "\"settings\":{\"body\":\"" + sbody + "\",\"sig\":\"" + SIG('a') + "\",\"seq\":6},"
      "\"ota\":{\"body\":\"" + obody + "\",\"sig\":\"" + SIG('b') + "\",\"key\":\"k1\"}}";

  beginCase("reply_full_parse");
  { Reply r;
    CHECK(parseReply(full.data(), full.size(), r));
    CHECK(r.ackThrough == 40 && r.resendFrom == 41 && r.dateEpoch == -1);
    CHECK(r.nMissing == 2 && r.missing[0][0] == 41 && r.missing[0][1] == 42 && r.missing[1][0] == 50 && r.missing[1][1] == 50);
    CHECK(sbody == r.setBody && SIG('a') == r.setSig && r.setSeq == 6);
    CHECK(obody == r.otaBody && SIG('b') == r.otaSig);
    // spaced and indented as another JSON writer might
    std::string sp = "{\n  \"ack_through\" : 7 ,\n  \"missing\" : [ [ 8 , 9 ] ] ,\n  \"resend_from\" : null\n}\n";
    Reply s; CHECK(parseReply(sp.data(), sp.size(), s) && s.ackThrough == 7 && s.nMissing == 1 && s.missing[0][1] == 9 && s.resendFrom == -1);
    CHECK(s.setBody[0] == 0 && s.otaBody[0] == 0 && s.setSeq == 0);
    // the smallest reply, and nulls for the optional parts
    Reply m; std::string mn = "{\"ack_through\":0}";
    CHECK(parseReply(mn.data(), mn.size(), m) && m.ackThrough == 0 && m.nMissing == 0 && m.resendFrom == -1);
    std::string nl = "{\"ack_through\":5,\"missing\":null,\"resend_from\":null,\"settings\":null,\"ota\":null}";
    Reply n; CHECK(parseReply(nl.data(), nl.size(), n) && n.ackThrough == 5 && n.nMissing == 0 && !n.setBody[0] && !n.otaBody[0]);
    // uint32 extremes
    std::string ex = "{\"ack_through\":4294967295,\"missing\":[[4294967294,4294967295]],\"resend_from\":4294967295,\"settings\":{\"body\":\"seq=4294967295\",\"sig\":\"" + SIG('c') + "\",\"seq\":4294967295}}";
    Reply e; CHECK(parseReply(ex.data(), ex.size(), e) && e.ackThrough == 4294967295LL && e.resendFrom == 4294967295LL && e.missing[0][0] == 4294967294u && e.setSeq == 4294967295u);
    // unknown fields are ignored, 8 ranges are the limit
    std::string eight = "{\"ack_through\":1,\"extra\":{\"x\":[1,2]},\"missing\":[[2,2],[4,4],[6,6],[8,8],[10,10],[12,12],[14,14],[16,16]]}";
    Reply g; CHECK(parseReply(eight.data(), eight.size(), g) && g.nMissing == 8 && g.missing[7][0] == 16); }

  beginCase("reply_vectors");
  { bool dirOk = false;
    std::vector<JsonDocument> all = vecLoad("", &dirOk);
    if (!dirOk) { printf("  FAIL PROTOCOL_DIR '%s' not readable: the vector tests do not skip\n", vecDir().c_str()); g_fail++; }
    std::string sigText;
    JsonDocument sigs;
    bool haveSigs = vecRead(vecDir() + "/keys/TEST-ONLY/signatures.json", sigText) && !deserializeJson(sigs, sigText);
    CHECK(haveSigs);
    int n = 0, nSettings = 0, nOta = 0, nVerified = 0;
    for (auto &d : all) {
      if (strcmp(d["kind"] | "", "http") != 0) continue;
      if ((d["expect"]["status"] | 0) != 200 || !d["expect"]["json"].is<JsonObject>()) continue;
      JsonDocument rep;                                  // the reply body the Pi sends, from the vector's expectations
      rep.set(d["expect"]["json"]);
      if (!rep["ack_through"].is<int64_t>()) rep["ack_through"] = 0;
      std::string signedBy[2];                           // pub for settings, ota
      for (const char *k : {"settings", "ota"}) {
        if (!rep[k].is<JsonObject>()) continue;
        std::string body = rep[k]["body"] | "";
        std::string sec = !strcmp(k, "settings") ? "settings" : std::string("ota-") + (rep[k]["key"] | "k1");
        std::string sig = sigs[sec][body] | "";
        rep[k]["sig"] = sig.empty() ? SIG('d') : sig;    // no test signature for this body: parse only
        if (!sig.empty()) signedBy[!strcmp(k, "settings") ? 0 : 1] = sec;
      }
      std::string text; serializeJson(rep, text);
      Reply r;
      bool ok = parseExact(text, r, text.size());
      if (!ok) printf("  vector %s did not parse: %s\n", (const char *)d["id"], text.c_str());
      CHECK(ok);
      if (!ok) continue;
      n++;
      JsonObject want = d["expect"]["json"];
      CHECK(r.ackThrough == (int64_t)(rep["ack_through"] | 0));
      CHECK(r.resendFrom == (want["resend_from"].isNull() ? -1 : (int64_t)want["resend_from"]));   // absent and null both mean none
      JsonArray miss = rep["missing"];
      CHECK(r.nMissing == miss.size());
      for (size_t i = 0; i < miss.size() && i < 8; i++) CHECK(r.missing[i][0] == (uint32_t)miss[i][0] && r.missing[i][1] == (uint32_t)miss[i][1]);
      if (rep["settings"].is<JsonObject>()) {
        nSettings++;
        CHECK(std::string(r.setBody) == (const char *)rep["settings"]["body"] && r.setSeq == (uint32_t)rep["settings"]["seq"]);
        if (!signedBy[0].empty()) {
          uint8_t pub[65]; std::string pn = "settings.pub.pem";
          CHECK(vecPub(pn, pub) && ecdsaP256Verify(pub, (const uint8_t *)r.setBody, strlen(r.setBody), r.setSig)); nVerified++;
        }
      } else CHECK(r.setBody[0] == 0);
      if (rep["ota"].is<JsonObject>()) {
        nOta++;
        CHECK(std::string(r.otaBody) == (const char *)rep["ota"]["body"]);
        if (!signedBy[1].empty()) {
          uint8_t pub[65];
          CHECK(vecPub(signedBy[1] == "ota-k1" ? "ota-k1.pub.pem" : "ota-k2.pub.pem", pub) && ecdsaP256Verify(pub, (const uint8_t *)r.otaBody, strlen(r.otaBody), r.otaSig)); nVerified++;
        }
      } else CHECK(r.otaBody[0] == 0);
      // every one of these vectors, cut anywhere, must not parse
      for (size_t cut = 0; cut < text.size(); cut += 1 + text.size() / 64) { Reply t; CHECK(!parseExact(text, t, cut)); }
    }
    CHECK(n > 0 && nSettings >= 4 && nOta >= 3 && nVerified >= 3);
    printf("  %d reply vectors parsed (%d with settings, %d with ota, %d signatures verified)\n", n, nSettings, nOta, nVerified); }

  beginCase("reply_truncated_not_acked");
  { // Review Focus 1: a reply cut anywhere must never be taken for an ack.
    int accepted = 0;
    for (size_t cut = 0; cut < full.size(); cut++) { Reply r; if (parseExact(full, r, cut)) accepted++; }
    CHECK(accepted == 0);
    Reply whole; CHECK(parseExact(full, whole, full.size()));
    std::string small = "{\"ack_through\":12,\"missing\":[[13,14]],\"resend_from\":13}";
    accepted = 0;
    for (size_t cut = 0; cut < small.size(); cut++) { Reply r; if (parseExact(small, r, cut)) accepted++; }
    CHECK(accepted == 0);
    // a failed parse leaves no ack to use
    Reply r; r.ackThrough = 99; CHECK(!parseReply(small.data(), 10, r) && r.ackThrough == -1);
    CHECK(!parseReply(nullptr, 5, r) && !parseReply("", 0, r) && !parseReply(small.data(), 0, r)); }

  beginCase("reply_rejects_malformed");
  { auto bad = [&](const std::string &s) { Reply r; return !parseExact(s, r, s.size()); };
    CHECK(bad("not json") && bad("[]") && bad("[1,2]") && bad("{}") && bad("null") && bad("\"ack_through\""));
    CHECK(bad("{\"status\":\"ok\"}"));                                       // no ack_through: not an ack
    CHECK(bad("{\"ack_through\":-1}") && bad("{\"ack_through\":4294967296}") && bad("{\"ack_through\":1.5}") && bad("{\"ack_through\":\"7\"}") && bad("{\"ack_through\":null}") && bad("{\"ack_through\":true}"));
    CHECK(bad("{\"ack_through\":1,\"missing\":[[3,2]]}") && bad("{\"ack_through\":1,\"missing\":[[0,2]]}") && bad("{\"ack_through\":1,\"missing\":[[1]]}") && bad("{\"ack_through\":1,\"missing\":[[1,2,3]]}") && bad("{\"ack_through\":1,\"missing\":[1,2]}") && bad("{\"ack_through\":1,\"missing\":\"x\"}") && bad("{\"ack_through\":1,\"missing\":[[1,4294967296]]}") && bad("{\"ack_through\":1,\"missing\":[[\"1\",2]]}"));
    CHECK(bad("{\"ack_through\":1,\"missing\":[[2,2],[4,4],[6,6],[8,8],[10,10],[12,12],[14,14],[16,16],[18,18]]}"));   // nine ranges
    CHECK(bad("{\"ack_through\":1,\"resend_from\":0}") && bad("{\"ack_through\":1,\"resend_from\":-3}") && bad("{\"ack_through\":1,\"resend_from\":\"4\"}") && bad("{\"ack_through\":1,\"resend_from\":4294967296}"));
    CHECK(bad("{\"ack_through\":1,\"settings\":{\"body\":\"a=1\"}}") && bad("{\"ack_through\":1,\"settings\":{\"body\":\"a=1\",\"sig\":\"" + SIG('a') + "\"}}") && bad("{\"ack_through\":1,\"settings\":{\"sig\":\"" + SIG('a') + "\",\"seq\":1}}") && bad("{\"ack_through\":1,\"settings\":\"x\"}") && bad("{\"ack_through\":1,\"settings\":{\"body\":5,\"sig\":\"" + SIG('a') + "\",\"seq\":1}}") && bad("{\"ack_through\":1,\"settings\":{\"body\":\"a=1\",\"sig\":\"" + SIG('a') + "\",\"seq\":-1}}"));
    CHECK(bad("{\"ack_through\":1,\"ota\":{\"body\":\"a=1\"}}") && bad("{\"ack_through\":1,\"ota\":[1]}"));
    // a body or sig that does not fit its buffer is a parse error, never a truncation
    CHECK(bad("{\"ack_through\":1,\"settings\":{\"body\":\"" + std::string(384, 'x') + "\",\"sig\":\"" + SIG('a') + "\",\"seq\":1}}"));
    CHECK(bad("{\"ack_through\":1,\"settings\":{\"body\":\"a=1\",\"sig\":\"" + SIG('a') + "0\",\"seq\":1}}"));
    CHECK(bad("{\"ack_through\":1,\"ota\":{\"body\":\"" + std::string(384, 'x') + "\",\"sig\":\"" + SIG('a') + "\"}}"));
    Reply fits; std::string ok383 = "{\"ack_through\":1,\"settings\":{\"body\":\"" + std::string(383, 'x') + "\",\"sig\":\"" + SIG('a') + "\",\"seq\":1}}";
    CHECK(parseExact(ok383, fits, ok383.size()) && strlen(fits.setBody) == 383);
    // deep nesting must not blow the stack or the heap
    CHECK(bad(std::string(5000, '[')) && bad("{\"ack_through\":1,\"x\":" + std::string(500, '[') + std::string(500, ']') + "}")); }

  beginCase("http_date_parse");
  CHECK(parseHttpDate("Thu, 01 Jan 1970 00:00:00 GMT") == 0);
  CHECK(parseHttpDate("Wed, 25 Nov 2026 06:00:00 GMT") == 1795586400);
  CHECK(parseHttpDate("Sat, 29 Feb 2020 12:00:00 GMT") == 1582977600);
  CHECK(parseHttpDate("Tue, 19 Jan 2038 03:14:07 GMT") == 2147483647);
  CHECK(parseHttpDate("Wed, 01 Mar 2000 00:00:00 GMT") == 951868800);
  CHECK(parseHttpDate("Thu, 31 Dec 2026 23:59:59 GMT") == 1798761599);
  CHECK(parseHttpDate("Mon, 01 Mar 2100 00:00:00 GMT") == 4107542400LL);
  CHECK(parseHttpDate("Sun, 07 Feb 2106 06:28:16 GMT") == 4294967296LL);        // int64, no 2038 or 2106 wrap
  CHECK(parseHttpDate("Wed, 25 Nov 2026 06:00:00 UTC") == -1);
  CHECK(parseHttpDate("Thu, 25 Nov 2026 06:00:00 GMT") == -1);                   // wrong weekday
  CHECK(parseHttpDate("Wed, 25 Nox 2026 06:00:00 GMT") == -1);
  CHECK(parseHttpDate("Wed, 32 Nov 2026 06:00:00 GMT") == -1 && parseHttpDate("Wed, 31 Nov 2026 06:00:00 GMT") == -1);
  CHECK(parseHttpDate("Sat, 30 Feb 2020 12:00:00 GMT") == -1 && parseHttpDate("Fri, 29 Feb 2019 12:00:00 GMT") == -1);
  CHECK(parseHttpDate("Wed, 25 Nov 2026 24:00:00 GMT") == -1 && parseHttpDate("Wed, 25 Nov 2026 06:60:00 GMT") == -1 && parseHttpDate("Wed, 25 Nov 2026 06:00:60 GMT") == -1);
  CHECK(parseHttpDate("Wed, 25 Nov 2026 06:00:00 GMT ") == -1 && parseHttpDate(" Wed, 25 Nov 2026 06:00:00 GMT") == -1);
  CHECK(parseHttpDate("Wed, 25 Nov 2026 06:00:00") == -1 && parseHttpDate("Wed, 25 Nov 26 06:00:00 GMT") == -1);
  CHECK(parseHttpDate("Wed, 5 Nov 2026 06:00:00 GMT") == -1 && parseHttpDate("Wed, 00 Nov 2026 06:00:00 GMT") == -1);
  CHECK(parseHttpDate("Wed, 25 Nov 1969 06:00:00 GMT") == -1);
  CHECK(parseHttpDate("") == -1 && parseHttpDate(nullptr) == -1 && parseHttpDate("garbage") == -1);
  { std::string d = "Wed, 25 Nov 2026 06:00:00 GMT";                                // every prefix is refused
    int ok = 0; for (size_t n = 0; n < d.size(); n++) if (parseHttpDate(d.substr(0, n).c_str()) != -1) ok++;
    CHECK(ok == 0); }

  beginCase("error_code_parse");
  { char c[40];
    CHECK(parseErrorCode("{\"error\":\"clock_skew\"}", 22, c, sizeof c) && std::string(c) == "clock_skew");
    std::string s = "{\"error\": \"lost_above_high_water\", \"detail\": 3}";
    CHECK(parseErrorCode(s.data(), s.size(), c, sizeof c) && std::string(c) == "lost_above_high_water");
    CHECK(!parseErrorCode("{\"error\":\"clock_skew\"", 21, c, sizeof c));        // cut
    CHECK(!parseErrorCode("{\"status\":\"ok\"}", 15, c, sizeof c) && !parseErrorCode("{\"error\":5}", 11, c, sizeof c) && !parseErrorCode("[]", 2, c, sizeof c) && !parseErrorCode("nope", 4, c, sizeof c));
    CHECK(!parseErrorCode("{\"error\":\"clock_skew\"}", 22, c, 5));             // does not fit: not truncated
    CHECK(!parseErrorCode("{\"error\":\"clock_skew\"}", 22, c, 0) && !parseErrorCode(nullptr, 3, c, sizeof c) && !parseErrorCode("{}", 2, nullptr, 4)); }

  beginCase("clock_skew_classified");
  CHECK(classifyReply(401, "clock_skew", false) == ReplyClass::ClockSkew);
  CHECK(classifyReply(401, "unauthorized", false) == ReplyClass::AuthFail);
  CHECK(classifyReply(401, "", false) == ReplyClass::AuthFail && classifyReply(401, nullptr, false) == ReplyClass::AuthFail);
  CHECK(classifyReply(200, nullptr, false) == ReplyClass::Ok && classifyReply(204, "", false) == ReplyClass::Ok && classifyReply(299, "x", false) == ReplyClass::Ok);
  CHECK(classifyReply(200, "clock_skew", false) == ReplyClass::Ok);                       // the status decides first
  CHECK(classifyReply(500, nullptr, false) == ReplyClass::Retry && classifyReply(503, "x", false) == ReplyClass::Retry && classifyReply(0, nullptr, false) == ReplyClass::Retry && classifyReply(-1, nullptr, false) == ReplyClass::Retry);
  CHECK(classifyReply(413, nullptr, false) == ReplyClass::Retry && classifyReply(404, nullptr, false) == ReplyClass::Retry && classifyReply(301, nullptr, false) == ReplyClass::Retry);
  CHECK(classifyReply(400, "clock_skew", false) == ReplyClass::Retry);                    // only a 401 is clock skew
  { // the vector: a 401 clock_skew body names itself
    char c[40];
    CHECK(parseErrorCode("{\"error\":\"clock_skew\"}", 22, c, sizeof c) && classifyReply(401, c, false) == ReplyClass::ClockSkew); }

  beginCase("lost_400_classified");
  CHECK(classifyReply(400, "lost_above_high_water", false) == ReplyClass::LostRejected);
  CHECK(classifyReply(400, "lost_above_high_water", true) == ReplyClass::LostRejected);
  CHECK(classifyReply(400, nullptr, true) == ReplyClass::LostRejected);            // a malformed range: any 400 to a body that carried lost
  CHECK(classifyReply(400, "", true) == ReplyClass::LostRejected);
  CHECK(classifyReply(400, nullptr, false) == ReplyClass::Retry);                  // a 400 to a plain array is not about lost
  CHECK(classifyReply(401, nullptr, true) == ReplyClass::AuthFail);
  CHECK(classifyReply(500, nullptr, true) == ReplyClass::Retry);
  { bool dirOk = false; int n = 0;
    std::vector<JsonDocument> lost = vecLoad("lost-", &dirOk);
    CHECK(dirOk);
    for (auto &d : lost) {
      if (strcmp(d["kind"] | "", "http") != 0 || (d["expect"]["status"] | 0) != 400) continue;
      std::string code = d["expect"]["json"]["error"] | "";
      CHECK(classifyReply(400, code.c_str(), true) == ReplyClass::LostRejected);
      n++;
    }
    CHECK(n >= 5);
    printf("  %d lost 400 vectors\n", n); }

  if (getenv("REPLYTEST_CANARY")) { beginCase("canary: must fail"); CHECK(1 == 2); }
  printf("\n%d checks passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
