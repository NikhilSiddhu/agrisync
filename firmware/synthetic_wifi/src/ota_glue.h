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
 * the SubjectPublicKeyInfo form mbedtls wants.
 *
 * Needs -DUPDATE_SIGN (platformio.ini has it). Without it Update would install unsigned images,
 * so this refuses to compile.
 */
#include <Update.h>

#include "keys_pub.h"

#ifndef UPDATE_SIGN
#error "ota_glue.h needs -DUPDATE_SIGN: without it Update installs images with no signature check"
#endif
#include <Updater_Signing.h>

/* id-ecPublicKey, prime256v1, BIT STRING header; the 65-byte point follows. */
static const uint8_t OTA_SPKI_PREFIX[26] = {0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01,
                                            0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00};
static uint8_t otaSpki[26 + 65];
static UpdaterECDSAVerifier *otaVerifier = nullptr;

inline bool otaInstallBegin(size_t size, int key) {
  const uint8_t *pub = key == 2 ? RELEASE_PUB_K2 : RELEASE_PUB_K1;
  memcpy(otaSpki, OTA_SPKI_PREFIX, sizeof OTA_SPKI_PREFIX);
  memcpy(otaSpki + sizeof OTA_SPKI_PREFIX, pub, 65);
  delete otaVerifier;
  otaVerifier = new UpdaterECDSAVerifier(otaSpki, sizeof otaSpki);
  Update.installSignature(otaVerifier);
  return Update.begin(size);                       // size includes the 512-byte trailer
}
inline bool otaInstallWrite(const uint8_t *p, size_t n) { return Update.write((uint8_t *)p, n) == n; }
inline bool otaInstallEnd() { return Update.end(); }
inline bool otaInstallSigBad() { return Update.getError() == UPDATE_ERROR_SIGN; }
inline void otaInstallAbort() { Update.abort(); }
