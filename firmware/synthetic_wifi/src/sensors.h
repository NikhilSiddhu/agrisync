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
 *   sensorsStates(JsonObject sens)      sens{}: bme, sht, ads, mlx, canopy, soil, rain -> state name
 *                                       ("guarded" while the Task 12b block hook holds that driver)
 *   sensorsSetCrumbHook(fn)             fn(sub) runs before each driver's read, sub = Guardable
 *                                       (guard_ids.h: BME 2, SHT 3, ADS 4, MLX 5, DS 6, RAIN 7)
 *   sensorsSetBlockHook(fn)             fn(sub) true = skip that driver this sample, report "guarded"
 *   dsRomReset()                        forget the pinned DS18B20 ROMs (Task 13 desk serial command);
 *                                       takes effect on the next sample, safe from any task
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
 *   canopy  DS18B20 on GPIO14, soil the second one. Roles are pinned by ROM in NVS ps17/ds_rom on
 *           first discovery (first = canopy, second = soil; if only one was ever seen only it is
 *           pinned) and matched by ROM afterwards, so a dead canopy probe reads canopy null and the
 *           soil probe stays soil. The matching logic is dsAssign() in health.h.
 *   rain    rain plate (rain_wet): analog, so only a placeholder health key (it can only be guarded).
 * The pulse port (rain_tips, null until the first tip) is not under health.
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
 *    The DS18B20s are not on that supply: their power-cycle step is a bus rescan. A bus clear or
 *    power cycle skipped because one already ran this sample hands its ladder step back
 *    (healthUnconsume), so it is not burnt. The MLX90614 is not read for 250 ms after a power
 *    cycle (it needs that long to wake): the read is skipped, not failed.
 *  - Watermark A1 (soil_kpa) deferral is accepted: design section 4.4 / section 8.
 */
#include <Arduino.h>
#include <Wire.h>
#include <ArduinoJson.h>
#include <Adafruit_BME280.h>
#include <Adafruit_SHT4x.h>
#include <Adafruit_MLX90614.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <Preferences.h>

#include "config.h"
#include "guard_ids.h"
#include "health.h"
#include "record.h"
#include "settings.h"

enum SensChan { CH_BME, CH_SHT, CH_ADS, CH_MLX, CH_CANOPY, CH_SOIL, CH_RAIN, CH_N };
static const char *const SENS_NAME[CH_N] = {"bme", "sht", "ads", "mlx", "canopy", "soil", "rain"};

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
static uint8_t s_owRom[4][8];
static uint8_t s_owCount = 0;
static DsPins s_dsPins;
static bool s_dsPinsLoaded = false;
static volatile bool s_dsResetReq = false;
static int s_owIdx[2] = {-1, -1};               // [0] canopy, [1] soil: index into s_owRom, -1 = not on the bus
static bool s_guarded[CH_N];
static void (*s_crumb)(uint8_t) = nullptr;
static bool (*s_block)(uint8_t) = nullptr;
static uint32_t s_cycleMs = 0;
static bool s_cycleArmed = false;
static bool s_wireOk = true;
static ShtHeater s_heater;
static PulseCounter s_pulse;
static bool s_shtHeating = false;
static bool s_cycledThisSample = false, s_busClearedThisSample = false;
static SensorsRaw s_raw;

static void IRAM_ATTR sensorsRainIsr() { s_pulse.onEdge((uint32_t)millis()); }

static bool sensI2cPing(uint8_t a) { Wire.beginTransmission(a); return Wire.endTransmission() == 0; }

static bool sensIsI2c(SensChan c) { return c <= CH_MLX; }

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
  mv = adsCleanMv((float)(int16_t)raw * 0.125f);   // -10..0 mV noise at 0 V reads as 0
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
static void dsPinsLoad() {
  if (s_dsPinsLoaded) return;
  s_dsPinsLoaded = true;
  Preferences pr;
  if (!pr.begin("ps17", false)) return;
  uint8_t blob[DS_PINS_BLOB];
  if (pr.getBytesLength("ds_rom") == DS_PINS_BLOB && pr.getBytes("ds_rom", blob, DS_PINS_BLOB) == DS_PINS_BLOB)
    dsPinsUnpack(s_dsPins, blob, DS_PINS_BLOB);
  pr.end();
}
static void dsPinsSave() {
  Preferences pr;
  if (!pr.begin("ps17", false)) return;
  uint8_t blob[DS_PINS_BLOB];
  dsPinsPack(s_dsPins, blob);
  pr.putBytes("ds_rom", blob, DS_PINS_BLOB);
  pr.end();
}

/* Scan the bus (up to 4 probes) and map the pinned canopy / soil ROMs to bus indices. */
static bool sensInitOw() {
  if (!s_ow) { s_ow = new OneWire(PIN_ONEWIRE); s_dt = new DallasTemperature(s_ow); }
  dsPinsLoad();
  s_ow->reset_search();
  s_dt->begin();
  s_owCount = 0;
  uint8_t n = s_dt->getDeviceCount();
  for (uint8_t i = 0; i < n && s_owCount < 4; i++) {
    if (s_dt->getAddress(s_owRom[s_owCount], i)) { s_dt->setResolution(s_owRom[s_owCount], 12); s_owCount++; }
  }
  DsMatch m = dsAssign(s_dsPins, s_owRom, s_owCount);
  s_owIdx[0] = m.canopy; s_owIdx[1] = m.soil;
  if (m.changed) dsPinsSave();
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
    case CH_CANOPY: return sensInitOw() && s_owIdx[0] >= 0;
    case CH_SOIL: return sensInitOw() && s_owIdx[1] >= 0;
    case CH_RAIN: return true;
    default: return false;
  }
}

static bool sensEnsure(SensChan c) {
  if (sensIsI2c(c) && !s_wireOk) return false;
  if (!s_init[c]) s_init[c] = sensInit(c);
  return s_init[c];
}

static void sensInvalidateI2c() { for (int c = 0; c < CH_N; c++) if (sensIsI2c((SensChan)c)) s_init[c] = false; }

/* Wire.begin with its result checked: one retry after tearing the driver down. While it fails,
   every I2C channel fails its init (sensEnsure), so the health ladder sees it. */
static bool sensWireBegin() {
  bool ok = Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  if (!ok) { Wire.end(); delay(10); ok = Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL); }
  if (ok) {
    Wire.setClock(100000);                      // the MLX90614 is SMBus and often refuses 400 kHz
    Wire.setTimeOut(50);
  }
  s_wireOk = ok;
  return ok;
}

/* True if it ran; false if one already ran this sample. */
static bool sensBusClear() {
  if (s_busClearedThisSample) return false;
  s_busClearedThisSample = true;
  Wire.end();                                   // the IDF clears a stuck bus when the driver is torn down
  sensWireBegin();
  sensInvalidateI2c();
  return true;
}

static bool sensPowerCycle() {
  if (s_cycledThisSample) return false;
  s_cycledThisSample = true;
  digitalWrite(PIN_SENS_PWR, LOW);
  delay(500);
  digitalWrite(PIN_SENS_PWR, HIGH);
  delay(100);
  s_cycleMs = (uint32_t)millis(); s_cycleArmed = true;
  sensInvalidateI2c();
  return true;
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
      if (!sensIsI2c(c)) s_init[c] = false;
      else if (!sensBusClear()) healthUnconsume(s_health[c]);   // already ran this sample: keep the rung
      break;
    case R_POWERCYCLE:
      if (!sensIsI2c(c)) s_init[c] = false;
      else if (!sensPowerCycle()) healthUnconsume(s_health[c]);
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
/* Block hook first (a blocked driver is skipped and reported "guarded"). */
static bool sensBlocked(SensChan c, uint8_t sub) { return s_guarded[c] = (s_block && s_block(sub)); }
static void sensCrumb(uint8_t sub) { if (s_crumb) s_crumb(sub); }
static uint8_t sensGuardId(SensChan c) {
  switch (c) {
    case CH_BME: return GD_BME;
    case CH_SHT: return GD_SHT;
    case CH_ADS: return GD_ADS;
    case CH_MLX: return GD_MLX;
    case CH_CANOPY: case CH_SOIL: return GD_DS;
    default: return GD_RAIN;
  }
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
  sensWireBegin();
  uint32_t now = (uint32_t)millis();
  for (int c = 0; c < CH_N; c++) {
    SensChan ch = (SensChan)c;
    uint8_t sub = sensGuardId(ch);
    // blocked: no init, no bus traffic, reported "guarded"; else crumbed, one retry before "absent"
    bootChannel(s_health[c], s_guarded[c], sub, now,
                [](uint8_t b) { return s_block && s_block(b); },
                [](uint8_t b) { sensCrumb(b); },
                [ch]() { return sensEnsure(ch); },
                []() { delay(50); });
  }
}

inline void sensorsSetCrumbHook(void (*fn)(uint8_t sub)) { s_crumb = fn; }
inline void sensorsSetBlockHook(bool (*fn)(uint8_t sub)) { s_block = fn; }

/* Forget the pinned DS18B20 ROMs. The NVS key goes now; the in-memory pins are dropped by the
   sampler at the start of its next sample, and the probes are pinned afresh from the bus. */
inline void dsRomReset() {
  Preferences pr;
  if (pr.begin("ps17", false)) { pr.remove("ds_rom"); pr.end(); }
  s_dsResetReq = true;
}

inline void sensorsSample(Reading &r, const BoxSettings &cfg, uint32_t now) {
  s_cycledThisSample = s_busClearedThisSample = false;
  if (s_dsResetReq) {
    s_dsResetReq = false;
    s_dsPins.clear(); s_dsPinsLoaded = true;
    s_owIdx[0] = s_owIdx[1] = -1;
    s_init[CH_CANOPY] = s_init[CH_SOIL] = false;
  }
  float t, h, p;

  // ---- BME280
  r.air_temp_c = r.humidity_pct = r.pressure_hpa = NAN;
  if (!sensBlocked(CH_BME, GD_BME) && sensDue(CH_BME, now)) {
    sensCrumb(GD_BME);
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
  float rhForHeater = NAN;                                   // NAN (failed / guarded / not due) restarts the humid clock
  if (!sensBlocked(CH_SHT, GD_SHT) && sensDue(CH_SHT, now)) {
    sensCrumb(GD_SHT);
    bool ok = sensEnsure(CH_SHT);
    if (ok) {
      sensors_event_t eh, et;
      ok = s_sht.getEvent(&eh, &et);
      t = et.temperature; h = eh.relative_humidity;
      ok = ok && plausible(K_TEMP, t, sensLast(CH_SHT), sensDt(CH_SHT, now)) && plausible(K_RH, h, NAN, 0);
      if (ok) { r.sht_temp_c = t; r.sht_rh_pct = h; s_health[CH_SHT].last = t; rhForHeater = h; }
    }
    sensResult(CH_SHT, ok, now);
  }
  if (s_heater.update(rhForHeater, cfg.heat_rh, cfg.heat_min, now)) {
    sensCrumb(GD_SHT);
    sensors_event_t eh, et;                    // 0x39: 200 mW for 1 s; the measurement it returns is heated, so dropped
    s_sht.setHeater(SHT4X_HIGH_HEATER_1S);
    s_sht.getEvent(&eh, &et);
    s_sht.setHeater(SHT4X_NO_HEATER);
  }

  // ---- ADS1115: leaf grid A0, battery A2, panel A3
  r.leaf_wet_mv = r.battery_v = r.panel_v = NAN;
  s_raw.batt_mv = s_raw.panel_mv = NAN;
  r.soil_kpa = NAN;                                          // Watermark (A1): deferral accepted (design 4.4 / 8)
  if (!sensBlocked(CH_ADS, GD_ADS) && sensDue(CH_ADS, now)) {
    sensCrumb(GD_ADS);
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
  bool mlxSettling = s_cycleArmed && withinMs((uint32_t)millis(), s_cycleMs, 250);   // just powered up: skip, do not fail
  if (!sensBlocked(CH_MLX, GD_MLX) && !mlxSettling && sensDue(CH_MLX, now)) {
    sensCrumb(GD_MLX);
    bool ok = sensEnsure(CH_MLX);
    if (ok) {
      float obj = (float)s_mlx.readObjectTempC(), amb = (float)s_mlx.readAmbientTempC();
      ok = plausible(K_SKY, obj, NAN, 0) && plausible(K_TEMP, amb, NAN, 0);
      if (ok) { r.sky_temp_c = obj; r.ir_amb_c = amb; }
    }
    sensResult(CH_MLX, ok, now);
  }

  // ---- DS18B20: canopy / soil, matched by pinned ROM (not by bus order)
  r.canopy_temp_c = r.soil_temp_c = NAN;
  {
    bool due[2], ok[2] = {false, false};
    for (int k = 0; k < 2; k++) {
      SensChan c = k == 0 ? CH_CANOPY : CH_SOIL;
      due[k] = !sensBlocked(c, GD_DS) && sensDue(c, now);
      if (due[k]) { sensCrumb(GD_DS); ok[k] = sensEnsure(c) && s_owIdx[k] >= 0; }
    }
    if (ok[0] || ok[1]) s_dt->requestTemperatures();
    for (int k = 0; k < 2; k++) {
      if (!due[k]) continue;
      SensChan c = k == 0 ? CH_CANOPY : CH_SOIL;
      if (ok[k]) {
        t = s_dt->getTempC(s_owRom[s_owIdx[k]]);            // -127 on a missing device, 85 on power-up: both out of range
        ok[k] = plausible(K_TEMP, t, sensLast(c), sensDt(c, now));
        if (ok[k]) { (k == 0 ? r.canopy_temp_c : r.soil_temp_c) = t; s_health[c].last = t; }
      }
      sensResult(c, ok[k], now);
    }
  }

  // ---- rain plate (duty powered) and the pulse port
  r.rain_wet = NAN;
  if (!sensBlocked(CH_RAIN, GD_RAIN) && sensDue(CH_RAIN, now)) {
    sensCrumb(GD_RAIN);
    int raw[4];
    digitalWrite(PIN_RAIN_PWR, HIGH);
    delay(10);
    for (int i = 0; i < 4; i++) { raw[i] = analogRead(PIN_RAIN_AO); delay(2); }
    digitalWrite(PIN_RAIN_PWR, LOW);
    float w = rainWetFromRaw(raw);
    bool ok = isfinite(w);
    if (ok) r.rain_wet = w;
    sensResult(CH_RAIN, ok, now);
  }
  r.rain_tips = s_pulse.value();
}

/* sens{}: channel -> state name. The SHT shows "heating" within 120 s of a heater pulse; a driver
   held by the block hook shows "guarded". */
inline void sensorsStates(JsonObject sens) {
  for (int c = 0; c < CH_N; c++)
    sens[SENS_NAME[c]] = sensName(s_health[c].st, c == CH_SHT && s_shtHeating, s_guarded[c]);
}

inline const SensorsRaw &sensorsRaw() { return s_raw; }
