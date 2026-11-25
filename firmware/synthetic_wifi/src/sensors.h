#pragma once
/*
 * sensors.h - Board A sensor drivers behind the health layer (Task 9). Thin hardware glue:
 * every decision (plausibility, health states, the recovery ladder, median, rain mapping,
 * pulse debounce, heater policy) lives in health.h and is host-tested there. This file only
 * compiles for the ESP32 (Arduino core 3.x); there is no host test for it.
 *
 *   sensorsBegin()                      once, before the sampler task starts
 *   sensorsSample(Reading&, cfg, now)   fills the sensor fields of one Reading; a value that
 *                                       is missing, failed or implausible is NAN / null,
 *                                       never a number
 *   sensorsStates(JsonObject sens)      sens{}: bme, sht, ads, mlx, canopy, soil -> state name
 *   sensorsRaw()                        battery / panel in mV after the x6 divider only
 *
 * Called from the sampler task only (sensorsSample / sensorsStates / sensorsRaw). The one thing
 * that runs elsewhere is the rain-gauge ISR, which touches only the volatile PulseCounter.
 *
 * Channels and their health:
 *   bme     BME280 0x76 or 0x77: air_temp_c, humidity_pct, pressure_hpa (all three must be
 *           plausible or the sample fails)
 *   sht     SHT45 0x44: sht_temp_c, sht_rh_pct, heater policy, sht_heater_s_ago
 *   ads     ADS1115 0x48: A0 leaf grid (GPIO25 excitation held 50 ms, median of 3 conversions
 *           inside it), A2 battery x6, A3 panel x6 (median of 3 each). A1 is the Watermark: not
 *           read in 1.7 (soil_kpa stays null until that part is fitted and its driver exists).
 *   mlx     MLX90614 0x5A: sky_temp_c (object, raw), ir_amb_c (ambient, raw)
 *   canopy  DS18B20 first ROM on GPIO14;  soil  DS18B20 second ROM
 * Not under health (analog, nothing to probe): the rain plate (rain_wet) and the pulse port
 * (rain_tips, null until the first tip).
 *
 * Decisions where the plan was silent:
 *  - The ADS1115 is driven with direct register writes over Wire (gain +-4.096 V, 860 SPS,
 *    single shot) and a bounded 10 ms wait for each conversion, not the Adafruit class: that
 *    library spins forever when the chip stops answering, which the health layer must survive.
 *  - A reading is taken only when the channel is OK / SUSPECT / RECOVERING, or when an ABSENT or
 *    DEAD channel is due for its hourly reprobe. A failed read goes through healthOnResult(); the
 *    recovery step it returns is performed straight away, one step per sample, and the next
 *    sample is the check. The temperature jump check is skipped unless the channel is S_OK.
 *  - sht_heater_s_ago and the "heating" flag are taken BEFORE this sample's heater decision, so
 *    the clean reading that triggers a pulse is not marked as heated. The 0x39 pulse itself
 *    takes a (heated) measurement that is read and discarded.
 *  - Battery and panel use a median of 3 each. battery_v / panel_v are adc_mV * 6 / 1000 with
 *    no calibration; Task 10 applies gains and the 10-reading resting average.
 *  - Power cycle drops PIN_SENS_PWR (the I2C sensors' supply) low for 500 ms, so every I2C
 *    channel is re-initialised afterwards; it and the bus clear run at most once per sample.
 *    The DS18B20s are not on that supply: their power-cycle step is a bus rescan.
 */
#include <Arduino.h>
#include <Wire.h>
#include <ArduinoJson.h>
#include <Adafruit_BME280.h>
#include <Adafruit_SHT4x.h>
#include <Adafruit_MLX90614.h>
#include <OneWire.h>
#include <DallasTemperature.h>

#include "config.h"
#include "health.h"
#include "record.h"
#include "settings.h"

enum SensChan { CH_BME, CH_SHT, CH_ADS, CH_MLX, CH_CANOPY, CH_SOIL, CH_N };
static const char *const SENS_NAME[CH_N] = {"bme", "sht", "ads", "mlx", "canopy", "soil"};

struct SensorsRaw { float batt_mv = NAN, panel_mv = NAN; };   // after the x6 divider, uncalibrated

static const uint8_t ADS_ADDR = 0x48;
static const uint8_t SHT_ADDR = 0x44;
static const uint8_t MLX_ADDR = 0x5A;

static Health s_health[CH_N];
static bool s_init[CH_N];
static Adafruit_BME280 s_bme;
static Adafruit_SHT4x s_sht;
static Adafruit_MLX90614 s_mlx;
static OneWire *s_ow = nullptr;
static DallasTemperature *s_dt = nullptr;
static uint8_t s_owRom[2][8];
static uint8_t s_owCount = 0;
static ShtHeater s_heater;
static PulseCounter s_pulse;
static bool s_shtHeating = false;
static bool s_cycledThisSample = false, s_busClearedThisSample = false;
static SensorsRaw s_raw;

static void IRAM_ATTR sensorsRainIsr() { s_pulse.onEdge((uint32_t)millis()); }

static bool sensI2cPing(uint8_t a) { Wire.beginTransmission(a); return Wire.endTransmission() == 0; }

static bool sensIsI2c(SensChan c) { return c != CH_CANOPY && c != CH_SOIL; }

// ------------------------------------------------------------------ ADS1115 (bounded)
static bool adsWrite16(uint8_t reg, uint16_t v) {
  Wire.beginTransmission(ADS_ADDR);
  Wire.write(reg); Wire.write((uint8_t)(v >> 8)); Wire.write((uint8_t)v);
  return Wire.endTransmission() == 0;
}
static bool adsRead16(uint8_t reg, uint16_t &v) {
  Wire.beginTransmission(ADS_ADDR); Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((int)ADS_ADDR, 2) != 2) return false;
  uint8_t hi = Wire.read(), lo = Wire.read();
  v = ((uint16_t)hi << 8) | lo;
  return true;
}
/* One single-shot conversion on channel 0..3, +-4.096 V, 860 SPS. mV at the ADC pin; false if the chip
   does not answer or the conversion is not done in 10 ms. */
static bool adsReadMv(uint8_t ch, float &mv) {
  const uint16_t cfg = 0x8000 | (uint16_t)((4 + ch) << 12) | (1 << 9) | 0x0100 | (7 << 5) | 0x0003;
  if (!adsWrite16(0x01, cfg)) return false;
  uint32_t t0 = millis();
  uint16_t c = 0;
  for (;;) {
    delay(1);
    if (!adsRead16(0x01, c)) return false;
    if (c & 0x8000) break;
    if ((uint32_t)(millis() - t0) >= 10) return false;
  }
  uint16_t raw;
  if (!adsRead16(0x00, raw)) return false;
  mv = (float)(int16_t)raw * 0.125f;
  return true;
}
/* Median of 3 conversions on one channel. */
static bool adsMedian3(uint8_t ch, float &mv) {
  float a, b, c;
  if (!adsReadMv(ch, a) || !adsReadMv(ch, b) || !adsReadMv(ch, c)) return false;
  mv = median3(a, b, c);
  return true;
}

// ------------------------------------------------------------------ init / recovery
static bool sensInitOw() {
  if (!s_ow) { s_ow = new OneWire(PIN_ONEWIRE); s_dt = new DallasTemperature(s_ow); }
  s_ow->reset_search();
  s_dt->begin();
  s_owCount = 0;
  uint8_t n = s_dt->getDeviceCount();
  for (uint8_t i = 0; i < n && i < 2; i++) {
    if (s_dt->getAddress(s_owRom[i], i)) { s_dt->setResolution(s_owRom[i], 12); s_owCount = i + 1; }
  }
  return s_owCount > 0;
}

static bool sensInit(SensChan c) {
  switch (c) {
    case CH_BME:
      for (uint8_t a = 0x76; a <= 0x77; a++) {
        if (sensI2cPing(a) && s_bme.begin(a, &Wire)) {
          s_bme.setSampling(Adafruit_BME280::MODE_FORCED, Adafruit_BME280::SAMPLING_X1,
                            Adafruit_BME280::SAMPLING_X1, Adafruit_BME280::SAMPLING_X1,
                            Adafruit_BME280::FILTER_OFF);
          return true;
        }
      }
      return false;
    case CH_SHT:
      if (!sensI2cPing(SHT_ADDR) || !s_sht.begin(&Wire)) return false;
      s_sht.setPrecision(SHT4X_HIGH_PRECISION);
      s_sht.setHeater(SHT4X_NO_HEATER);
      return true;
    case CH_ADS: {
      uint16_t v;
      return sensI2cPing(ADS_ADDR) && adsRead16(0x01, v);
    }
    case CH_MLX: return sensI2cPing(MLX_ADDR) && s_mlx.begin(MLX_ADDR, &Wire);
    case CH_CANOPY: return sensInitOw();
    case CH_SOIL: return sensInitOw() && s_owCount >= 2;
    default: return false;
  }
}

static bool sensEnsure(SensChan c) {
  if (!s_init[c]) s_init[c] = sensInit(c);
  return s_init[c];
}

static void sensInvalidateI2c() { for (int c = 0; c < CH_N; c++) if (sensIsI2c((SensChan)c)) s_init[c] = false; }

static void sensBusClear() {
  if (s_busClearedThisSample) return;
  s_busClearedThisSample = true;
  Wire.end();                                   // the IDF clears a stuck bus when the driver is torn down
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  Wire.setClock(100000);                        // the MLX90614 is SMBus and often refuses 400 kHz
  Wire.setTimeOut(50);
  sensInvalidateI2c();
}

static void sensPowerCycle() {
  if (s_cycledThisSample) return;
  s_cycledThisSample = true;
  digitalWrite(PIN_SENS_PWR, LOW);
  delay(500);
  digitalWrite(PIN_SENS_PWR, HIGH);
  delay(100);
  sensInvalidateI2c();
}

/* Perform one rung of the ladder for a channel. Every rung leaves the channel to be re-initialised by
   the next sensEnsure(), so the next sample is the check. */
static void sensRecover(SensChan c, RStep s) {
  switch (s) {
    case R_RECONFIG: s_init[c] = false; break;
    case R_SOFTRESET:
      if (c == CH_SHT) s_sht.reset();
      if (c == CH_CANOPY || c == CH_SOIL) { if (s_ow) s_ow->reset_search(); }
      s_init[c] = false;                        // BME280 begin() itself soft-resets
      break;
    case R_BUSCLEAR:
      if (sensIsI2c(c)) sensBusClear(); else s_init[c] = false;
      break;
    case R_POWERCYCLE:
      if (sensIsI2c(c)) sensPowerCycle(); else s_init[c] = false;
      break;
    case R_GIVEUP: break;
  }
}

/* Is this channel read this sample? ABSENT / DEAD only on their hourly reprobe. */
static bool sensDue(SensChan c, uint32_t now) {
  SState st = s_health[c].st;
  if (st == S_ABSENT || st == S_DEAD) return healthShouldReprobe(s_health[c], now);
  return true;
}
/* Feed the result to the health layer and run the recovery step it asks for. */
static void sensResult(SensChan c, bool ok, uint32_t now) {
  RStep s = healthOnResult(s_health[c], ok, now);
  if (s_health[c].st == S_SUSPECT || s_health[c].st == S_RECOVERING) sensRecover(c, s);
}
static float sensLast(SensChan c) { return s_health[c].st == S_OK ? s_health[c].last : NAN; }
static uint32_t sensDt(SensChan c, uint32_t now) { return (uint32_t)(now - s_health[c].lastGoodMs); }

// ------------------------------------------------------------------ public
inline void sensorsBegin() {
  pinMode(PIN_SENS_PWR, OUTPUT); digitalWrite(PIN_SENS_PWR, HIGH);
  pinMode(PIN_LEAF_EXC, OUTPUT); digitalWrite(PIN_LEAF_EXC, LOW);
  pinMode(PIN_RAIN_PWR, OUTPUT); digitalWrite(PIN_RAIN_PWR, LOW);   // strap pin: low at rest
  pinMode(PIN_RAIN_AO, INPUT);
  analogSetPinAttenuation(PIN_RAIN_AO, ADC_11db);
  pinMode(PIN_RAIN_PULSE, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(PIN_RAIN_PULSE), sensorsRainIsr, FALLING);
  delay(100);                                   // sensor power settle
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  Wire.setClock(100000);
  Wire.setTimeOut(50);
  uint32_t now = (uint32_t)millis();
  for (int c = 0; c < CH_N; c++) {
    bool ok = sensEnsure((SensChan)c);
    if (!ok) { delay(50); ok = sensEnsure((SensChan)c); }         // one retry before calling it absent
    healthOnResult(s_health[c], ok, now);
  }
}

inline void sensorsSample(Reading &r, const BoxSettings &cfg, uint32_t now) {
  s_cycledThisSample = s_busClearedThisSample = false;
  float t, h, p;

  // ---- BME280
  r.air_temp_c = r.humidity_pct = r.pressure_hpa = NAN;
  if (sensDue(CH_BME, now)) {
    bool ok = sensEnsure(CH_BME) && s_bme.takeForcedMeasurement();
    if (ok) {
      t = s_bme.readTemperature(); h = s_bme.readHumidity(); p = s_bme.readPressure() / 100.0f;
      ok = plausible(K_TEMP, t, sensLast(CH_BME), sensDt(CH_BME, now)) &&
           plausible(K_RH, h, NAN, 0) && plausible(K_PRESS, p, NAN, 0);
      if (ok) { r.air_temp_c = t; r.humidity_pct = h; r.pressure_hpa = p; s_health[CH_BME].last = t; }
    }
    sensResult(CH_BME, ok, now);
  }

  // ---- SHT45 and its heater
  r.sht_temp_c = r.sht_rh_pct = NAN;
  s_shtHeating = s_heater.heating(now);
  r.sht_heater_s_ago = s_heater.sAgo(now);
  if (sensDue(CH_SHT, now)) {
    bool ok = sensEnsure(CH_SHT);
    if (ok) {
      sensors_event_t eh, et;
      ok = s_sht.getEvent(&eh, &et);
      t = et.temperature; h = eh.relative_humidity;
      ok = ok && plausible(K_TEMP, t, sensLast(CH_SHT), sensDt(CH_SHT, now)) && plausible(K_RH, h, NAN, 0);
      if (ok) { r.sht_temp_c = t; r.sht_rh_pct = h; s_health[CH_SHT].last = t; }
    }
    sensResult(CH_SHT, ok, now);
    if (ok && s_heater.update(r.sht_rh_pct, cfg.heat_rh, cfg.heat_min, now)) {
      sensors_event_t eh, et;                  // 0x39: 200 mW for 1 s; the measurement it returns is heated, so dropped
      s_sht.setHeater(SHT4X_HIGH_HEATER_1S);
      s_sht.getEvent(&eh, &et);
      s_sht.setHeater(SHT4X_NO_HEATER);
    }
  } else {
    s_heater.update(NAN, cfg.heat_rh, cfg.heat_min, now);   // no RH: restart the clock, keep ticking
  }

  // ---- ADS1115: leaf grid A0, battery A2, panel A3
  r.leaf_wet_mv = r.battery_v = r.panel_v = NAN;
  s_raw.batt_mv = s_raw.panel_mv = NAN;
  r.soil_kpa = NAN;                                          // Watermark (A1): driver comes with the part
  if (sensDue(CH_ADS, now)) {
    float leaf = NAN, batt = NAN, panel = NAN;
    bool ok = sensEnsure(CH_ADS);
    if (ok) {
      uint32_t t0 = (uint32_t)millis();
      digitalWrite(PIN_LEAF_EXC, HIGH);
      delay(20);                                             // settle, then 3 conversions inside the 50 ms window
      ok = adsMedian3(0, leaf);
      while ((uint32_t)(millis() - t0) < 50) delay(1);
      digitalWrite(PIN_LEAF_EXC, LOW);
      ok = ok && adsMedian3(2, batt) && adsMedian3(3, panel);
      ok = ok && plausible(K_MV, leaf, NAN, 0) && plausible(K_MV, batt, NAN, 0) && plausible(K_MV, panel, NAN, 0);
    }
    if (ok) {
      r.leaf_wet_mv = leaf;
      s_raw.batt_mv = batt * 6.0f;  s_raw.panel_mv = panel * 6.0f;
      r.battery_v = s_raw.batt_mv / 1000.0f;  r.panel_v = s_raw.panel_mv / 1000.0f;
    }
    sensResult(CH_ADS, ok, now);
  }

  // ---- MLX90614 as a sky sensor
  r.sky_temp_c = r.ir_amb_c = NAN;
  if (sensDue(CH_MLX, now)) {
    bool ok = sensEnsure(CH_MLX);
    if (ok) {
      float obj = (float)s_mlx.readObjectTempC(), amb = (float)s_mlx.readAmbientTempC();
      ok = plausible(K_SKY, obj, NAN, 0) && plausible(K_TEMP, amb, NAN, 0);
      if (ok) { r.sky_temp_c = obj; r.ir_amb_c = amb; }
    }
    sensResult(CH_MLX, ok, now);
  }

  // ---- DS18B20: canopy = first ROM, soil = second
  r.canopy_temp_c = r.soil_temp_c = NAN;
  bool owDone = false;
  for (int k = 0; k < 2; k++) {
    SensChan c = k == 0 ? CH_CANOPY : CH_SOIL;
    if (!sensDue(c, now)) continue;
    bool ok = sensEnsure(c) && s_owCount > (uint8_t)k;
    if (ok && !owDone) { s_dt->requestTemperatures(); owDone = true; }
    if (ok) {
      t = s_dt->getTempC(s_owRom[k]);                       // -127 on a missing device, 85 on power-up: both out of range
      ok = plausible(K_TEMP, t, sensLast(c), sensDt(c, now));
      if (ok) { (k == 0 ? r.canopy_temp_c : r.soil_temp_c) = t; s_health[c].last = t; }
    }
    sensResult(c, ok, now);
  }

  // ---- rain plate (duty powered) and the pulse port
  {
    int raw[4];
    digitalWrite(PIN_RAIN_PWR, HIGH);
    delay(10);
    for (int i = 0; i < 4; i++) { raw[i] = analogRead(PIN_RAIN_AO); delay(2); }
    digitalWrite(PIN_RAIN_PWR, LOW);
    r.rain_wet = rainWetFromRaw(raw);
  }
  r.rain_tips = s_pulse.value();
}

/* sens{}: channel -> state name. The SHT shows "heating" within 120 s of a heater pulse. */
inline void sensorsStates(JsonObject sens) {
  for (int c = 0; c < CH_N; c++) {
    const char *n = healthName(s_health[c].st);
    if (c == CH_SHT && s_health[c].st == S_OK && s_shtHeating) n = "heating";
    sens[SENS_NAME[c]] = n;
  }
}

inline const SensorsRaw &sensorsRaw() { return s_raw; }
