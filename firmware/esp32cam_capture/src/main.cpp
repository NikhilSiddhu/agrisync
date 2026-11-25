/*
 * AgriSync Board B - ESP32-CAM canopy imaging   fw 1.2.0
 *
 * One shot per power-up. Board A powers this board, sends one CAMCFG line,
 * this board warms the sensor up, takes a photo, saves it to the microSD card,
 * relays it to Board A over the UART and then idles until Board A cuts power.
 * No WiFi, no signing key: Board A is the only way off the board.
 * The wire format is documented in capture.h.
 *
 * microSD MUST be 32 GB or smaller and formatted FAT32.
 *
 * 1.2.0 changes (plan Task 14):
 *   - WiFi path, its credentials and the compiled-in signing key removed. The old key
 *     was leaked and must be treated as burned.
 *   - Takes one CAMCFG from Board A (ev, gain ceiling, framesize); defaults if
 *     it is missing or malformed.
 *   - Explicit auto-exposure, warm-up until stable, one retry, then manual
 *     exposure (gap G9). The exposure meta travels with the photo.
 *   - The flash LED (GPIO4) is held low from the first line of setup().
 *   - Reply timeout 12 s (F9).
 *
 * 1.1.0: hardware-JPEG with RGB565 software fallback for clone sensors, sensor
 * PID print, zeroed camera_config_t, camera init retry every 60 s (removed in 1.2.0: one attempt per power-up).
 */

#ifndef CAM_FIRMWARE_VERSION
#define CAM_FIRMWARE_VERSION "1.2.0"
#endif

#include <Arduino.h>
#include <esp_camera.h>
#include <img_converters.h>
#include <driver/gpio.h>
#include <esp_sleep.h>
#include <FS.h>
#include <SD_MMC.h>
#include "capture.h"
#include "photosender.h"
#include <Preferences.h>

// AI-Thinker ESP32-CAM pin map
#define PWDN_GPIO_NUM  32
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM   0
#define SIOD_GPIO_NUM  26
#define SIOC_GPIO_NUM  27
#define Y9_GPIO_NUM    35
#define Y8_GPIO_NUM    34
#define Y7_GPIO_NUM    39
#define Y6_GPIO_NUM    36
#define Y5_GPIO_NUM    21
#define Y4_GPIO_NUM    19
#define Y3_GPIO_NUM    18
#define Y2_GPIO_NUM     5
#define VSYNC_GPIO_NUM 25
#define HREF_GPIO_NUM  23
#define PCLK_GPIO_NUM  22

#define PIN_STATUS_LED 33  // active LOW on this board

#define CAMCFG_WAIT_MS 10000UL   // how long to wait for Board A's CAMCFG line

static_assert(PHOTOLINK_NAME_MAX == PHOTOLINK_MAX_NAME, "capture.h and photolink.h disagree on the name limit");

unsigned long imageCount   = 0;
CamCfg        camCfg       = CAMCFG_DEFAULT;
unsigned long bootId       = 0;    // survives power loss, unlike imageCount
Preferences   prefs;

bool cameraReady      = false;
bool sdReady          = false;
bool needsSoftwareJpeg = false;

static const char *sensorName(uint16_t pid) {
  switch (pid) {
    case 0x0026: return "OV2640";
    case 0x3660: return "OV3660";
    case 0x5640: return "OV5640";
    case 0x0076: return "OV7670";
    case 0x0077: return "OV7725";
    case 0x0096: return "OV9650";
    case 0x009b: return "GC0308";
    case 0x2145: return "GC2145";
    case 0x232a: return "GC032A";
    case 0x0030: return "BF3005";
    case 0x20a6: return "BF20A6";
    case 0x1410: return "NT99141";
    case 0x0031: return "SC031GS";
    case 0x9a46: return "SC030IOT";
    case 0xda4a: return "SC101IOT";
    default:     return "unrecognised - suspect a loose ribbon cable";
  }
}

static void fillPins(camera_config_t &c, bool psram) {
  memset(&c, 0, sizeof(c));   // the fields below are not all of them
  c.ledc_channel = LEDC_CHANNEL_0;
  c.ledc_timer   = LEDC_TIMER_0;
  c.pin_d0 = Y2_GPIO_NUM;   c.pin_d1 = Y3_GPIO_NUM;
  c.pin_d2 = Y4_GPIO_NUM;   c.pin_d3 = Y5_GPIO_NUM;
  c.pin_d4 = Y6_GPIO_NUM;   c.pin_d5 = Y7_GPIO_NUM;
  c.pin_d6 = Y8_GPIO_NUM;   c.pin_d7 = Y9_GPIO_NUM;
  c.pin_xclk      = XCLK_GPIO_NUM;
  c.pin_pclk      = PCLK_GPIO_NUM;
  c.pin_vsync     = VSYNC_GPIO_NUM;
  c.pin_href      = HREF_GPIO_NUM;
  c.pin_sccb_sda  = SIOD_GPIO_NUM;
  c.pin_sccb_scl  = SIOC_GPIO_NUM;
  c.pin_pwdn      = PWDN_GPIO_NUM;
  c.pin_reset     = RESET_GPIO_NUM;
  c.xclk_freq_hz  = 20000000;
  c.grab_mode     = CAMERA_GRAB_LATEST;   // warm-up must see fresh frames, not queued ones
  c.fb_location   = psram ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM;
}

bool startCamera(uint8_t frame) {
  const bool psram = psramFound();
  Serial.printf("[cam] PSRAM %s\n", psram ? "found" : "NOT found");

  camera_config_t config;

  // Attempt 1: let the sensor produce JPEG itself. This is what an OV2640 does
  // and it is by far the cheapest path.
  fillPins(config, psram);
  config.pixel_format = PIXFORMAT_JPEG;
  // Board A's CAMCFG picks the size; without PSRAM nothing above SVGA fits.
  config.frame_size   = (framesize_t)((psram || frame <= FRAMESIZE_SVGA) ? frame : FRAMESIZE_SVGA);
  config.jpeg_quality = psram ? 10 : 12;
  config.fb_count     = psram ? 2 : 1;

  esp_err_t err = esp_camera_init(&config);

  if (err == ESP_OK) {
    needsSoftwareJpeg = false;
    Serial.println("[cam] mode: hardware JPEG");
  } else {
    Serial.printf("[cam] JPEG init failed 0x%x, falling back to RGB565\n", err);
    esp_camera_deinit();
    delay(200);

    // Attempt 2: raw RGB565, encoded to JPEG in software. Frame sizes are
    // smaller here because RGB565 is two bytes per pixel with no compression -
    // UXGA would need 3.8 MB for a single frame.
    fillPins(config, psram);
    config.pixel_format = PIXFORMAT_RGB565;
    config.frame_size   = psram ? FRAMESIZE_SVGA : FRAMESIZE_QVGA;
    config.fb_count     = 1;

    err = esp_camera_init(&config);
    if (err != ESP_OK) {
      Serial.printf("[cam] RGB565 init also failed 0x%x\n", err);
      return false;
    }
    needsSoftwareJpeg = true;
    Serial.println("[cam] mode: RGB565 + software JPEG");
  }

  sensor_t *s = esp_camera_sensor_get();
  if (s) {
    Serial.printf("[cam] sensor PID 0x%04x  (%s)\n",
                  s->id.PID, sensorName(s->id.PID));
  }

  Serial.println("Camera OK");
  return true;
}

bool startSD() {
  // 1-bit mode frees up GPIO and is plenty fast for one image every 15 minutes.
  if (!SD_MMC.begin("/sdcard", true)) {
    Serial.println("[sd] mount failed - is the card FAT32 and 32 GB or smaller?");
    return false;
  }
  if (SD_MMC.cardType() == CARD_NONE) {
    Serial.println("[sd] no card detected");
    return false;
  }
  if (!SD_MMC.exists("/canopy")) {
    SD_MMC.mkdir("/canopy");
  }
  Serial.printf("SD OK - %llu MB\n", SD_MMC.cardSize() / (1024ULL * 1024ULL));
  return true;
}

/* ------------------------------------------------- shims over the real parts */

struct ArduinoGpio : GpioApi {
  void pinModeOutput(uint8_t pin) override { pinMode(pin, OUTPUT); }
  void write(uint8_t pin, bool high) override { digitalWrite(pin, high ? HIGH : LOW); }
};

/* Thin wrapper over sensor_t. Not every clone sensor implements every setter,
   so each call is null-checked. */
struct EspSensor : SensorApi {
  sensor_t* s() { return esp_camera_sensor_get(); }
#define CAP_SETTER(name) \
  void name(int v) override { sensor_t* x = s(); if (x && x->name) x->name(x, v); }
  CAP_SETTER(set_exposure_ctrl)
  CAP_SETTER(set_aec2)
  CAP_SETTER(set_ae_level)
  CAP_SETTER(set_aec_value)
  CAP_SETTER(set_gain_ctrl)
  CAP_SETTER(set_whitebal)
  CAP_SETTER(set_awb_gain)
  CAP_SETTER(set_lenc)
  CAP_SETTER(set_bpc)
  CAP_SETTER(set_wpc)
#undef CAP_SETTER
  void set_gainceiling(int v) override {
    sensor_t* x = s();
    if (x && x->set_gainceiling) x->set_gainceiling(x, (gainceiling_t)v);
  }
  uint16_t aecValue() override { sensor_t* x = s(); return x ? x->status.aec_value : 0; }
  uint8_t  agcGain()  override { sensor_t* x = s(); return x ? x->status.agc_gain : 0; }
};

/* Mean luma of big-endian RGB565 pixels, sampling every `step`-th pixel. */
static bool rgb565Mean(const uint8_t* buf, size_t len, size_t step, uint8_t& mean) {
  uint32_t sum = 0, n = 0;
  for (size_t i = 0; i + 1 < len; i += 2 * step) {
    uint16_t p = ((uint16_t)buf[i] << 8) | buf[i + 1];
    uint32_t r = (p >> 11) << 3, g = ((p >> 5) & 0x3F) << 2, b = (p & 0x1F) << 3;
    sum += (r + g + b) / 3;
    n++;
  }
  if (!n) return false;
  mean = (uint8_t)(sum / n);
  return true;
}

/* A hardware-JPEG frame is decoded at 1/8 scale (about 200x150 for UXGA) and
   the small RGB565 picture averaged. */
static bool frameMean(const camera_fb_t* fb, bool rgb565, uint8_t& mean) {
  if (rgb565) return rgb565Mean(fb->buf, fb->len, 16, mean);
  if (!fb->width || !fb->height) return false;
  const size_t outSize = (size_t)((fb->width + 7) / 8) * ((fb->height + 7) / 8) * 2;
  uint8_t* out = (uint8_t*)malloc(outSize);
  if (!out) return false;
  bool ok = jpg2rgb565_bounded(fb->buf, fb->len, out, outSize, JPG_SCALE_8X) &&
            rgb565Mean(out, outSize, 1, mean);
  free(out);
  return ok;
}

struct EspFrameSource : FrameSource {
  EspSensor sens;
  FrameKeeper<camera_fb_t> keep;   // the current frame, the one that will be sent
  bool rgb565;
  explicit EspFrameSource(bool softwareJpeg) : rgb565(softwareJpeg) {}
  ~EspFrameSource() { if (keep.cur) esp_camera_fb_return(keep.cur); }
  SensorApi& sensor() override { return sens; }
  bool haveFrame() override { return keep.cur != nullptr; }
  bool grabMean(uint8_t& mean) override {
    camera_fb_t* fresh = esp_camera_fb_get();
    if (!fresh) return false;                       // keep the last good frame
    if (!frameMean(fresh, rgb565, mean)) { esp_camera_fb_return(fresh); return false; }
    return keep.offer(fresh, esp_camera_fb_return);
  }
  uint32_t nowMs() override { return millis(); }
  bool psram() override { return psramFound(); }
};

/* ----------------------------------------------------------------- one shot */

/* Wait for Board A's CAMCFG line. Other lines (boot ROM noise) are ignored; a
   malformed CAMCFG or a timeout both give the defaults. */
static CamCfg waitForCamCfg(uint32_t timeoutMs) {
  CamCfgReader reader;
  const uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    while (Serial.available()) {
      if (reader.feed((char)Serial.read())) {
        Serial.printf("[cfg] CAMCFG %s: ev=%d g=%u f=%u\n", reader.valid ? "ok" : "malformed, defaults",
                      reader.cfg.ev, reader.cfg.gain, reader.cfg.frame);
        return reader.cfg;
      }
    }
    delay(5);
  }
  Serial.println("[cfg] no CAMCFG, defaults");
  return CAMCFG_DEFAULT;
}

/* Capture, save, relay. Returns false if no frame could be taken. */
static bool captureAndRelay() {
  EspFrameSource src(needsSoftwareJpeg);
  CapMeta meta;
  if (!captureAttempt(src, camCfg, meta)) {
    Serial.println("[img] no usable frame");
    return false;
  }
  camera_fb_t* fb = src.keep.cur;
  Serial.printf("[img] aec=%u agc=%u mean=%u tries=%u psram=%d\n",
                meta.aec, meta.agc, meta.mean, meta.tries, meta.psram ? 1 : 0);

  const uint8_t* data = fb->buf;
  size_t len          = fb->len;
  uint8_t* jpgBuf     = NULL;

  if (needsSoftwareJpeg) {
    size_t jpgLen = 0;
    if (!frame2jpg(fb, 55, &jpgBuf, &jpgLen)) {
      Serial.println("[img] software JPEG encode failed - out of memory?");
      return false;
    }
    data = jpgBuf;
    len  = jpgLen;
  }

  // No RTC on this board: the file name is boot counter + image counter.
  // Board A and the server own the time.
  char file[40];
  snprintf(file, sizeof(file), "img_%05lu_%06lu.jpg", bootId, imageCount);
  char path[64];
  snprintf(path, sizeof(path), "/canopy/%s", file);

  if (sdReady) {
    File f = SD_MMC.open(path, FILE_WRITE);
    if (f) {
      f.write(data, len);
      f.close();
      Serial.printf("[img] %s  %u bytes%s\n", path, (unsigned)len,
                    needsSoftwareJpeg ? "  (software jpeg)" : "");
    } else {
      Serial.printf("[img] could not open %s for write\n", path);
    }
  }

  char wire[PHOTOLINK_NAME_MAX + 1];
  if (!photoNameWithMeta(file, meta, wire, sizeof(wire))) {
    snprintf(wire, sizeof(wire), "%s", file);     // meta did not fit: send the bare name
  }
  photoSendAndCatchUp(file, wire, data, len, sdReady);

  if (jpgBuf) free(jpgBuf);
  imageCount++;
  return true;                                    // src destructor returns the frame
}

/* Park the board until Board A cuts power: camera off (PWDN high), GPIO4
   held low, SD unmounted, then deep sleep with no wake source. */
static void sleepUntilPowerCut() {
  Serial.println("[sleep] done, waiting for Board A to cut power");
  Serial.flush();
  if (cameraReady) esp_camera_deinit();
  if (sdReady) SD_MMC.end();
  pinMode(PWDN_GPIO_NUM, OUTPUT);
  digitalWrite(PWDN_GPIO_NUM, HIGH);              // camera power-down
  digitalWrite(FLASH_LED_PIN, LOW);
  gpio_hold_en((gpio_num_t)PWDN_GPIO_NUM);
  gpio_hold_en((gpio_num_t)FLASH_LED_PIN);
  gpio_deep_sleep_hold_en();
  esp_deep_sleep_start();
}

/* The one and only attempt of this power-up. No retry: if no frame comes out,
   Board A times out with NO_REPLY, which is its designed path. */
static void attemptOnce() {
  cameraReady = startCamera(camCfg.frame);
  sdReady     = startSD();
  if (!cameraReady) {
    Serial.println("[fatal] camera unavailable, no photo this power-up");
    return;
  }
  digitalWrite(PIN_STATUS_LED, LOW);              // on = camera healthy
  captureAndRelay();
}

void setup() {
  // An EN reset (no power cut) keeps the deep-sleep pad holds: release them
  // before anything touches the camera, or PWDN stays high and init fails.
  gpio_deep_sleep_hold_dis();
  gpio_hold_dis((gpio_num_t)PWDN_GPIO_NUM);
  gpio_hold_dis((gpio_num_t)FLASH_LED_PIN);
  ArduinoGpio gpio;
  holdFlashLedLow(gpio);                          // first thing: GPIO4 is the white flash LED

  Serial.begin(PHOTOLINK_BAUD);
  delay(500);
  Serial.println("\n\n=== AgriSync Board B (ESP32-CAM)  fw " CAM_FIRMWARE_VERSION " ===");
  prefs.begin("agrisync", false);
  bootId = prefs.getULong("boot", 0) + 1;
  prefs.putULong("boot", bootId);
  prefs.end();
  Serial.printf("[fs] boot #%lu\n", bootId);

  pinMode(PIN_STATUS_LED, OUTPUT);
  digitalWrite(PIN_STATUS_LED, HIGH);             // active LOW, so HIGH is off

  photoSenderBegin();
  camCfg = waitForCamCfg(CAMCFG_WAIT_MS);
  attemptOnce();
  digitalWrite(PIN_STATUS_LED, HIGH);
  sleepUntilPowerCut();
}

void loop() {
  delay(1000);                                    // not reached: setup() ends in deep sleep
}
