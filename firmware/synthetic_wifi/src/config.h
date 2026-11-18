#pragma once
/*
 * Board A (ESP32 WROOM-32D) pin map, Phytoplex 1.7. One place for every pin.
 * Source: design.md section 4.5. Verify on the desk against the real modem
 * board before the box goes up.
 *
 * Strap pins: GPIO12 (WM_B) must float low at boot, so it goes through 10 kohm.
 * GPIO15 (TPL_DONE) and GPIO2 (RAIN_PWR) are also strap pins; keep them
 * low/floating at reset.
 */

// I2C: BME280, ADS1115, MLX90614, SHT45
static const int PIN_I2C_SDA = 21;
static const int PIN_I2C_SCL = 22;

// Modem UART (UART2)
static const int PIN_MODEM_TX = 26;   // ESP32 TX2 -> modem RXD
static const int PIN_MODEM_RX = 27;   // ESP32 RX2 <- modem TXD

// Photo link to Board B (UART1). 10 kohm series on A's TX so a powered-off
// Board B is not back-powered through its RX pin.
static const int PIN_CAM_RX = 18;     // <- Board B U0T
static const int PIN_CAM_TX = 19;     // -> Board B U0R

// Analog and excitation
static const int PIN_BATT_ADC = 39;   // battery reading, backup only
static const int PIN_LEAF_EXC = 25;   // leaf-grid excitation
static const int PIN_RAIN_PWR = 2;    // rain-plate power (status LED dropped in the field)
static const int PIN_RAIN_AO  = 35;   // rain-plate analog, ADC1, input only

// Power switches and control
static const int PIN_MODEM_EN      = 23;  // modem supply switch
static const int PIN_MODEM_PWRKEY  = 4;   // modem PWRKEY, through an NPN
static const int PIN_MODEM_DTR     = 13;  // modem DTR, for sleep
static const int PIN_CAM_EN        = 16;  // Board B supply switch
static const int PIN_CAM_IO0       = 17;  // Board B IO0, through 1 kohm: the update wire

// Sensor ports
static const int PIN_ONEWIRE    = 14;  // 1-Wire, 4.7 kohm pull-up (DS18B20s)
static const int PIN_SENS_PWR   = 33;  // I2C sensor power
static const int PIN_RAIN_PULSE = 32;  // rain-gauge pulse port (RTC)
static const int PIN_TPL_DONE   = 15;  // TPL5010 DONE
static const int PIN_WM_A       = 5;   // Watermark excitation pair
static const int PIN_WM_B       = 12;  // (GPIO12: strap pin, 10 kohm)
