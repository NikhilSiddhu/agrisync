/*
 * sigverify.h - ECDSA P-256 verify of a signed body, and the k=v body format.
 *
 * Pure: no WiFi, no flash, no globals. It builds on the host (test/sig_host_test.cpp)
 * and on the board against the same mbedtls.
 *
 * The signature is ECDSA P-256 over SHA-256 of the exact body bytes, sent as the
 * raw 64-byte r||s in exactly 128 LOWERCASE hex characters. DER, upper-case hex
 * and any other length are refused before any crypto runs. The public key is the
 * 65-byte uncompressed point (0x04 || X || Y); it is checked to be on the curve.
 *
 *   ecdsaP256Verify(pub, msg, len, sigHex)   true only for a valid signature
 *   verifyAny(pubs, n, msg, len, sigHex)     true if any listed key verifies it
 *                                             (an OTA manifest's "key" field is only a hint)
 *   kvWellFormed(body)                       the body decodes under the Rootstock k=v rules
 *   kvGet(body, key, out, cap)               one value, exact key match
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <mbedtls/bignum.h>
#include <mbedtls/ecdsa.h>
#include <mbedtls/ecp.h>
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>

static const size_t SIG_HEX_LEN = 128;

/* 0..15 for a lowercase hex digit, -1 for anything else (upper case included). */
inline int sigHexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

inline bool ecdsaP256Verify(const uint8_t *pub, const uint8_t *msg, size_t len, const char *sigHex) {
  if (!pub || !sigHex || (!msg && len)) return false;
  uint8_t rs[64];
  for (size_t j = 0; j < 64; j++) {                     // exactly 128 lowercase hex, then the end
    int hi = sigHexVal(sigHex[2 * j]);
    if (hi < 0) return false;                           // a NUL is not hex: never reads past the end
    int lo = sigHexVal(sigHex[2 * j + 1]);
    if (lo < 0) return false;
    rs[j] = (uint8_t)(hi << 4 | lo);
  }
  if (sigHex[SIG_HEX_LEN] != 0) return false;

  uint8_t digest[32];
#if MBEDTLS_VERSION_NUMBER >= 0x03000000
  if (mbedtls_sha256(msg ? msg : (const uint8_t *)"", len, digest, 0) != 0) return false;
#else
  if (mbedtls_sha256_ret(msg ? msg : (const uint8_t *)"", len, digest, 0) != 0) return false;
#endif

  mbedtls_ecp_group grp;
  mbedtls_ecp_point Q;
  mbedtls_mpi r, s;
  mbedtls_ecp_group_init(&grp);
  mbedtls_ecp_point_init(&Q);
  mbedtls_mpi_init(&r);
  mbedtls_mpi_init(&s);
  bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
            pub[0] == 0x04 &&
            mbedtls_ecp_point_read_binary(&grp, &Q, pub, 65) == 0 &&
            mbedtls_ecp_check_pubkey(&grp, &Q) == 0 &&
            mbedtls_mpi_read_binary(&r, rs, 32) == 0 &&
            mbedtls_mpi_read_binary(&s, rs + 32, 32) == 0 &&
            mbedtls_ecdsa_verify(&grp, digest, sizeof digest, &Q, &r, &s) == 0;   // also range-checks r and s
  mbedtls_mpi_free(&s);
  mbedtls_mpi_free(&r);
  mbedtls_ecp_point_free(&Q);
  mbedtls_ecp_group_free(&grp);
  return ok;
}

inline bool verifyAny(const uint8_t *const pubs[], int n, const uint8_t *msg, size_t len, const char *sigHex) {
  if (!pubs || n <= 0) return false;
  for (int i = 0; i < n; i++)
    if (pubs[i] && ecdsaP256Verify(pubs[i], msg, len, sigHex)) return true;
  return false;
}

/* ---- k=v bodies ("seq=6;i=300;ct=630,735,840"), as Rootstock kv.py decode ----
   "" is {}. One trailing ';' is tolerated. An error: a segment with no '=', an empty
   key, a second '=' in a value, an empty segment, a duplicate key. "k=" (empty value)
   is fine. */
inline bool kvWellFormed(const char *body) {
  if (!body) return false;
  size_t n = strlen(body);
  if (n == 0) return true;
  if (body[n - 1] == ';') n--;
  if (n == 0) return false;                             // ";" alone is an empty segment
  const char *end = body + n;
  for (const char *seg = body; seg <= end;) {
    const char *e = seg;
    while (e < end && *e != ';') e++;                   // the segment is [seg, e)
    const char *eq = nullptr;
    for (const char *p = seg; p < e; p++)
      if (*p == '=') { if (eq) return false; eq = p; }
    if (!eq || eq == seg) return false;                 // no '=' or an empty key (an empty segment has no '=')
    size_t kl = (size_t)(eq - seg);
    for (const char *o = body; o < seg;) {              // a key seen before
      const char *oe = o;
      while (oe < seg && *oe != ';') oe++;
      const char *oq = (const char *)memchr(o, '=', (size_t)(oe - o));
      if (oq && (size_t)(oq - o) == kl && !memcmp(o, seg, kl)) return false;
      o = oe + 1;
    }
    seg = e + 1;
  }
  return true;
}

/* Copies the value of `key` (an exact match, not a prefix) into out. The first
   occurrence wins; call kvWellFormed first to refuse duplicates. False when the key
   is absent, the value holds a '=', or it does not fit cap with its NUL (never truncated). */
inline bool kvGet(const char *body, const char *key, char *out, size_t cap) {
  if (!body || !key || !*key || !out || cap == 0) return false;
  size_t kl = strlen(key);
  for (const char *seg = body; *seg;) {
    const char *e = seg;
    while (*e && *e != ';') e++;
    if ((size_t)(e - seg) > kl && seg[kl] == '=' && !memcmp(seg, key, kl)) {
      const char *v = seg + kl + 1;
      size_t vl = (size_t)(e - v);
      if (memchr(v, '=', vl) || vl + 1 > cap) return false;
      memcpy(out, v, vl);
      out[vl] = 0;
      return true;
    }
    seg = *e ? e + 1 : e;
  }
  return false;
}
