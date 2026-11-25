#pragma once
/*
 * ota_glue.h - the board's side of ota.h's install hooks, on the Arduino-ESP32 Update library.
 * Include it once from the sketch, after ota.h. Not built on a computer; test/ota_host_test.cpp
 * fakes these five calls. otaFetch (the signed HTTP GET) stays in the sketch.
 *
 * The image is an app binary with a DER ECDSA signature, zero-padded to 512 bytes, appended by
 * sign_release.py. Update hashes everything before the trailer while it writes and checks the
 * signature at end(); a bad one gives UPDATE_ERROR_SIGN and the image is never made bootable.
 * The verifier is built from the same release key (K1 or K2) that signed the manifest, in
 * the SubjectPublicKeyInfo form mbedtls wants. installSignature is checked on every begin: if it
 * fails the update does not start (without it Update would install an unsigned image).
 *
 * Needs -DUPDATE_SIGN (platformio.ini has it). Without it Update would install unsigned images,
 * so this refuses to compile.
 */
#include <Update.h>

#include <new>

#include "keys_pub.h"

#ifndef UPDATE_SIGN
#error "ota_glue.h needs -DUPDATE_SIGN: without it Update installs images with no signature check"
#endif
#include <Updater_Signing.h>

/* id-ecPublicKey, prime256v1, BIT STRING header; the 65-byte point follows. */
static const uint8_t OTA_SPKI_PREFIX[26] = {0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01,
                                            0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00};
/* One verifier per release key, built the first time that key is used and kept for good: Update
   holds the pointer it is given, so a verifier is never deleted or rebuilt under it, and a
   failed or abandoned update can never leave it pointing at freed memory. */
static uint8_t otaSpki[2][26 + 65];
static UpdaterECDSAVerifier *otaVerifier[2] = {nullptr, nullptr};

/* Verifier for key 1 (K1) or 2 (K2); null if the key does not parse or it could not be built. */
inline UpdaterECDSAVerifier *otaVerifierFor(int key) {
  int i = key == 2 ? 1 : 0;
  if (!otaKeyParses(i ? RELEASE_PUB_K2 : RELEASE_PUB_K1)) return nullptr;     // same check as ota.h's, first
  if (!otaVerifier[i]) {
    memcpy(otaSpki[i], OTA_SPKI_PREFIX, sizeof OTA_SPKI_PREFIX);
    memcpy(otaSpki[i] + sizeof OTA_SPKI_PREFIX, i ? RELEASE_PUB_K2 : RELEASE_PUB_K1, 65);
    otaVerifier[i] = new (std::nothrow) UpdaterECDSAVerifier(otaSpki[i], sizeof otaSpki[i]);
  }
  return otaVerifier[i];
}

/* False, with the Update torn down, if the verifier is missing, Update refuses it, or Update.begin
   fails. The caller (ota.h) also aborts on false; Update.abort() twice is harmless. An update that
   began with no signature check installed is never allowed to continue. */
inline bool otaInstallBegin(size_t size, int key) {
  UpdaterECDSAVerifier *v = otaVerifierFor(key);
  if (!v || !Update.installSignature(v)) {
    Serial.println("[ota] could not install the image signature check: refusing the update");
    Update.abort();
    return false;
  }
  if (!Update.begin(size)) {                       // size includes the 512-byte trailer
    Update.abort();
    return false;
  }
  return true;
}
inline bool otaInstallWrite(const uint8_t *p, size_t n) { return Update.write((uint8_t *)p, n) == n; }
inline bool otaInstallEnd() { return Update.end(); }
inline bool otaInstallSigBad() { return Update.getError() == UPDATE_ERROR_SIGN; }
inline void otaInstallAbort() { Update.abort(); }
