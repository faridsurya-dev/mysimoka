/*
 * MySimoka SmartGrowth firmware (ESP32 + HX711 + height sensor, BLE)
 * Protocol: docs/ble-smartgrowth-protocol.md (protocol version 1)
 *
 * Replaces the team's v1.1 sketch (Classic Bluetooth SPP "TimbanganBadan",
 * JSON lines), which the MySimoka app cannot see: the app only speaks BLE,
 * and iPhones do not support SPP. Pins, calibration constants and the
 * empty -> measuring -> hold flow are taken over from v1.1.
 *
 * Fixes compared with v1.1:
 *   - a missing or broken height sensor no longer halts the device
 *     (v1.1 looped forever in setup()); the unit keeps weighing
 *   - VL53L0X ranging is actually started (continuous mode)
 *   - tare no longer subtracts the zero offset twice (weight stuck at 0)
 *   - tare and calibration are stored in flash (NVS) and survive a reboot
 *   - weight and height calibration work (Serial commands, see below)
 *   - calibration can also be done from the app over BLE (Control 0x01/0x20/
 *     0x21/0x22, result on the Calibration characteristic 519e0006)
 *
 * Sensor stabiliser (2.3.0): weight and height are no longer one fixed factor /
 * offset. Calibration points (sensor value + reference value from a
 * calibrated scale / tape) are stored in flash, a linear regression
 * (least squares) is fitted on them and its error (RMSE) is kept; every
 * measurement is filtered (median, stability window, mode) and then corrected
 * by that model. Points are added and removed from the app over BLE (Control
 * 0x23/0x24/0x25, model + points on the Model characteristic 519e0007), so
 * retraining needs no USB cable.
 *
 * 2.3.1: a weight point whose counts-per-kg is far from the calibrated factor
 * is refused (CAL_ERR_BAD_POINT; e.g. tare pressed with the load still on).
 * Sharp height: wider slope limits (its datasheet curve is generic, the scale
 * of one sensor can be off by tens of %) and with >= 3 spread points the
 * height follows straight lines between neighbouring points (MODEL_PIECEWISE),
 * which also follows the curvature of the Sharp output.
 *
 * 2.4.0: the standard Weight Scale service (0x181D) now carries the complete
 * result, see docs/KONTRAK_BLE.md: BMI and height are added to Weight
 * Measurement (0x2A9D), which is indicated once per measurement instead of
 * every second; Weight Scale Feature (0x2A9E) and Device Information (0x180A)
 * are added. The 519e... service (protocol version 1) is unchanged.
 *
 * 2.5.0: text monitor over BLE (Nordic UART Service), e.g. for the Android app
 * "Serial Bluetooth Terminal": the same lines as the serial monitor. It only
 * accepts the read-only commands i and l.
 *
 * 2.6.0: the device reports the DISTANCE from the sensor to the head board; the
 * app computes the height (DISTANCE_OUTPUT 1). The "height" model, points and
 * commands below then hold distances: reference = true distance in cm, with
 * their own flash keys, so height points of older versions are kept but unused.
 * Serial: kg=.. d=.. (d = calibrated). BLE: 519e0002 gets a distance field
 * (FLAG_DISTANCE), its height field stays empty; 0x2A9D carries weight only.
 * Sharp readings are the median of the last second: single readings jitter by
 * several cm beyond ~50 cm, which never passed the stability window.
 * New: pd <cm> [raw cm] adds a distance point, live or from a noted raw value.
 *
 * Board: "ESP32 Dev Module" (ESP32 DevKit V1, ESP32-WROOM-32).
 * Libraries (Arduino Library Manager):
 *   - NimBLE-Arduino (h2zero) 2.x
 *   - VL53L0X (Pololu)
 * The HX711 is read directly (no library): the common HX711 libraries block
 * forever in begin()/read() when no HX711 is connected.
 *
 * Serial monitor (115200 baud, line ending "Newline"):
 *   t            tare (platform empty)
 *   pw 46.25     add a weight point: 46.25 kg reference on the platform
 *   ph 170.0     add a height point: 170.0 cm reference under the head board
 *   l            list points and models
 *   xw 2 / xw *  delete weight point 2 / all weight points (xh for height)
 *   c 10.00      single-point weight calibration (replaces all weight points)
 *   h 100.0      single-point height calibration (replaces all height points)
 *   r            reset calibration (and all points) to the defaults below
 *   i            print status
 * The same operations are available over BLE (Control characteristic), see
 * firmware/smartgrowth/README.md and docs/ble-smartgrowth-protocol.md.
 */

#include <Arduino.h>
#include <algorithm>
#include <climits>
#include <NimBLEDevice.h>
#include <Preferences.h>
#include <Wire.h>
#include <VL53L0X.h>  // Pololu VL53L0X

// ---------------------------------------------------------------------------
// Hardware configuration (match the PCB)
// ---------------------------------------------------------------------------

// HX711 load cell amplifier (PCB Esp32_Sensorjarak: DT=D16, SCK=D4).
// Prototype rework: GPIO16 on the first ESP32 died (stuck LOW, likely from the
// HX711's 5 V DT), so DT is rerouted to D18 via a 10k series resistor and the
// RX2 pin is bent out of the socket. Use 16 for a board without that rework.
#define HX711_DT_PIN 18
#define HX711_SCK_PIN 4

// Status LEDs (from v1.1). -1 disables a LED.
#define LED_READY_PIN 25    // blinks slowly: platform empty, ready
#define LED_MEASURE_PIN 26  // blinks fast: measuring
#define LED_HOLD_PIN 27     // on: result held
#define LED_BLE_PIN 14      // on: phone connected

// Height sensor:
//   HEIGHT_SENSOR_AUTO   VL53L0X on I2C if found, else Sharp if SHARP_ADC_PIN >= 0, else none
//   HEIGHT_SENSOR_SHARP  Sharp GP2Y0A02YK0F (analog, 20-150 cm) only
//   HEIGHT_SENSOR_NONE   weight-only unit
#define HEIGHT_SENSOR_NONE 0
#define HEIGHT_SENSOR_AUTO 1
#define HEIGHT_SENSOR_SHARP 2
#define HEIGHT_SENSOR HEIGHT_SENSOR_AUTO

#define I2C_SDA_PIN 21
#define I2C_SCL_PIN 22

// Sharp output on an ADC1 pin (32-39; ADC2 is not reliable with the radio).
// The sensor runs on 5 V but its output stays below ~2.8 V, safe for the ESP32.
// -1 = not fitted.
#define SHARP_ADC_PIN 34  // PCB connector GP-2Y02 -> D34

// Mounting. SmartGrowth hardware: sensor on the frame above the child pointing
// DOWN at the head board (height = offset - distance; offset = sensor height
// above the platform, set by height calibration). HEIGHT_MOUNT_UP is the v1.1
// geometry: sensor on the platform pointing up (height = distance + offset).
#define HEIGHT_MOUNT_UP 0
#define HEIGHT_MOUNT_DOWN 1
// 1: report the calibrated distance, the app computes the height.
// 0: report the height (as before 2.6.0).
#define DISTANCE_OUTPUT 1
#if DISTANCE_OUTPUT
#define HEIGHT_MOUNT HEIGHT_MOUNT_UP  // true distance grows with the raw distance
#define KEY_OFFSET "doffset"
#define KEY_CALIBRATED "dcal"
#define KEY_COUNT "dn"
#define KEY_POINTS "dpts"
#define LENGTH_NAME "distance"
#define LENGTH_PREFIX "d"
#else
#define HEIGHT_MOUNT HEIGHT_MOUNT_DOWN
#define KEY_OFFSET "hoffset"
#define KEY_CALIBRATED "hcal"
#define KEY_COUNT "hn"
#define KEY_POINTS "hpts"
#define LENGTH_NAME "height"
#define LENGTH_PREFIX "h"
#endif

// Optional battery sense through a divider on an ADC1 pin. -1 = none.
#define BATTERY_ADC_PIN -1
#define BATTERY_DIVIDER_RATIO 2.0f  // Vbat = Vadc * ratio (100k/100k divider)

// ---------------------------------------------------------------------------
// Calibration defaults (overridden by values saved in flash)
// ---------------------------------------------------------------------------

#define DEFAULT_ZERO_OFFSET 1355500L   // HX711 raw value with empty platform (v1.1)
#define DEFAULT_CAL_FACTOR 23666.0f    // raw units per kg (v1.1)
#define DEFAULT_HEIGHT_OFFSET_CM 0.0f  // calibrate with "h <cm>"

// ---------------------------------------------------------------------------
// Firmware identity
// ---------------------------------------------------------------------------

#define FW_MAJOR 2
#define FW_MINOR 7
#define FW_PATCH 3
#define MANUFACTURER_NAME "MySimoka"
#define MODEL_NUMBER "SmartGrowth"
// Serial number in Device Info. Empty = "SG-" + last 3 bytes of the MAC.
#define SERIAL_NUMBER ""

// ---------------------------------------------------------------------------
// Protocol (do not change without bumping the protocol version)
// ---------------------------------------------------------------------------

#define PROTOCOL_VERSION 1
#define SG_SERVICE_UUID "519e0001-59fe-44b5-828f-34822e2361a9"
#define SG_MEASUREMENT_UUID "519e0002-59fe-44b5-828f-34822e2361a9"
#define SG_DEVICE_INFO_UUID "519e0003-59fe-44b5-828f-34822e2361a9"
#define SG_CONTROL_UUID "519e0004-59fe-44b5-828f-34822e2361a9"
#define SG_STATUS_UUID "519e0005-59fe-44b5-828f-34822e2361a9"
#define SG_CALIBRATION_UUID "519e0006-59fe-44b5-828f-34822e2361a9"
#define SG_MODEL_UUID "519e0007-59fe-44b5-828f-34822e2361a9"

// Status characteristic (read + notify), additive to protocol v1.
// Standard Weight Scale service (Bluetooth SIG), docs/KONTRAK_BLE.md.
#define WS_FLAG_BMI_HEIGHT 0x08     // SI units; BMI and height fields present
#define WS_FEATURE_BMI (1UL << 2)
#define WS_FEATURE_WEIGHT_0_1KG (3UL << 3)   // = WEIGHT_MODE_STEP_KG
#define WS_FEATURE_HEIGHT_5MM (2UL << 7)     // = HEIGHT_MODE_STEP_CM
#define WS_APPEARANCE 0x0C80        // generic weight scale

// Nordic UART Service: text monitor, docs/KONTRAK_BLE.md.
#define NUS_SERVICE_UUID "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
#define NUS_RX_UUID "6e400002-b5a3-f393-e0a9-e50e24dcca9e"
#define NUS_TX_UUID "6e400003-b5a3-f393-e0a9-e50e24dcca9e"
#define NUS_CHUNK 20  // fits a notification at the default MTU 23

#define STATUS_VERSION 1
#define ST_HX711_OK 0x01        // HX711 delivered a sample in the last second
#define ST_HEIGHT_PRESENT 0x02  // a height sensor was detected at boot
#define ST_HEIGHT_READING 0x04  // the height sensor gave a valid reading recently
#define ST_BATTERY_SENSE 0x08
#define ST_WEIGHT_CALIBRATED 0x10  // weight factor set with "c <kg>"
#define ST_ZERO_SET 0x20           // tare done (boot auto-tare, "t" or BLE)
#define STATUS_PERIOD_MS 5000

#define FLAG_WEIGHT 0x01
#define FLAG_HEIGHT 0x02
#define FLAG_STABLE 0x04
#define FLAG_BATTERY 0x08
#define FLAG_DISTANCE 0x10  // u16 distance 0.1 cm appended after the battery byte (if any)

#define CMD_TARE 0x01  // optional param u8: 0x01 = force (skip "platform empty" check)
#define CMD_START 0x02
#define CMD_STOP 0x03
#define CMD_CAL_WEIGHT 0x20        // param float32 LE: reference mass in kg (0 < kg <= 200); replaces all weight points
#define CMD_CAL_HEIGHT 0x21        // param float32 LE: reference height in cm (0 < cm <= 250); replaces all height points
#define CMD_CAL_RESET 0x22         // param u8 0xA5 (confirm): restore default calibration, delete all points
#define CMD_CAL_ADD_WEIGHT 0x23    // param float32 LE kg: add a weight point, refit
#define CMD_CAL_ADD_HEIGHT 0x24    // param float32 LE cm: add a height point, refit
#define CMD_CAL_DELETE_POINT 0x25  // param u8 kind (1 weight, 2 height), u8 index (0xFF = all of that kind)

#define TARE_FORCE 0x01
#define CAL_RESET_CONFIRM 0xA5
#define CAL_HEIGHT_MAX_REF_CM 250.0f

// Calibration characteristic (read + notify), additive to protocol v1. 20 bytes
// so a notification fits the default MTU 23:
//   [0] version (=1) | [1] flags | [2] last opcode | [3] last result | [4] seq u8
//   | [5-8] zero offset i32 | [9-12] cal factor f32 | [13-16] height offset cm f32
//   | [17-19] last measured value i24 (tare/weight: HX711 raw; height: distance 0.01 cm)
#define CALIBRATION_VERSION 1
#define CF_WEIGHT_CALIBRATED 0x01
#define CF_ZERO_SET 0x02
#define CF_HEIGHT_CALIBRATED 0x04
#define CF_BUSY 0x08  // a calibration command is running
#define CF_HEIGHT_PRESENT 0x10

#define CAL_OK 0x00
#define CAL_ERR_HX711 0x01           // HX711 not responding
#define CAL_ERR_NO_LOAD 0x02         // reference load not detected (tare first)
#define CAL_ERR_BAD_ARG 0x03         // reference value missing / out of range / no confirm byte
#define CAL_ERR_HEIGHT_READING 0x04  // height sensor gave no stable reading
#define CAL_ERR_NOT_EMPTY 0x05       // tare refused: platform not empty
#define CAL_ERR_NO_HEIGHT_SENSOR 0x06
#define CAL_ERR_BUSY 0x07  // another calibration command is still running
#define CAL_ERR_UNKNOWN 0x08
#define CAL_ERR_FULL 0x09       // all point slots are used, delete one first
#define CAL_ERR_BAD_POINT 0x0A  // weight point far off the calibrated factor (tare with load on?)
#define CAL_NONE 0xFF           // no command since boot

// Sensor stabiliser model (Model characteristic, read; refreshed after every
// calibration command, whose completion is notified on the Calibration
// characteristic). Little-endian:
//   [0] version (=1)
//   [1] weight model type | [2] weight point count
//   [3] height model type | [4] height point count
//   [5-8] weight slope f32 (kg per HX711 count) | [9-12] weight intercept f32 kg
//   [13-16] weight RMSE f32 kg (NaN without points)
//   [17-20] height slope f32 (cm per cm distance) | [21-24] height intercept f32 cm
//   [25-28] height RMSE f32 cm | [29-32] zero offset i32 (current tare)
//   then per weight point: counts i32 (raw - zero) | reference kg f32
//   then per height point: distance cm f32 | reference cm f32
#define MODEL_VERSION 1
#define MODEL_DEFAULT 0     // no points: factory factor / saved single-point values
#define MODEL_SINGLE 1      // points too close together: fixed slope, offset fitted
#define MODEL_REGRESSION 2  // least squares slope + intercept
#define MODEL_PIECEWISE 3   // Sharp height, >= 3 points: lines between neighbouring points; \
                            // slope/intercept on the Model characteristic = least squares fit
#define MAX_CAL_POINTS 10
#define POINT_KIND_WEIGHT 1
#define POINT_KIND_HEIGHT 2
#define POINT_INDEX_ALL 0xFF
// A regression needs references at least this far apart; closer points only
// fix the offset (a slope from two near-equal loads is mostly noise).
#define WEIGHT_MIN_SPAN_KG 10.0f
#define HEIGHT_MIN_SPAN_CM 20.0f
// A height slope outside this range means a bad point (the distance sensor is
// linear, its scale error is a few %); the single model is used instead.
#define HEIGHT_SLOPE_MIN 0.8f
#define HEIGHT_SLOPE_MAX 1.2f
// Sharp GP2Y0A02: the distance comes from the generic datasheet curve, one
// sensor (and the ESP32 ADC) can be off by tens of % -> wider limits, and the
// piecewise model when there are enough points.
#define SHARP_SLOPE_MIN 0.5f
#define SHARP_SLOPE_MAX 2.0f
#define SHARP_PIECEWISE_MIN_POINTS 3
// The Sharp sensor refreshes its output every ~40 ms.
#define SHARP_SAMPLE_MS 40
#define SHARP_FILTER_SIZE 25
#define SHARP_FILTER_MIN 10
#define SHARP_SEGMENT_MIN_CM 5.0f  // neighbours closer than this (in distance) are merged
// A weight point is accepted only when its counts per kg are within this ratio
// of the calibrated factor (one load cell does not change its scale by 2x).
#define WEIGHT_POINT_MIN_RATIO 0.5f
#define WEIGHT_POINT_MAX_RATIO 2.0f

#define WEIGHT_MIN_KG 2.0f
#define WEIGHT_MAX_KG 200.0f
#if DISTANCE_OUTPUT
#define HEIGHT_MIN_CM 15.0f
#define HEIGHT_MAX_CM 200.0f
#else
#define HEIGHT_MIN_CM 45.0f
#define HEIGHT_MAX_CM 220.0f
#endif

// Measuring
#define PERSON_KG 2.0f         // measuring starts above this
#define EMPTY_KG 1.0f          // platform considered empty below this
#define AUTO_TARE_MAX_KG 3.0f  // boot auto-tare only when the reading is this close to zero
#define MEDIAN_SIZE 5          // spike filter before the stability check
#define WEIGHT_WINDOW 8        // ~0.8 s at the HX711 default 10 SPS
#define HEIGHT_WINDOW 10       // ~2 s at ~5 Hz: a head board paused briefly is not "stable"
#define WEIGHT_STABLE_TOL_KG 0.05f
#define HEIGHT_STABLE_TOL_CM 2.0f  // VL53L0X high-accuracy noise is a few mm; 0.5 cm rarely held
#define MEASURING_NOTIFY_MS 200    // <= 5 Hz
#define HOLD_REPEAT_MS 1000        // repeat the held result at most 1x/s
#define HEIGHT_TIMEOUT_MS 3000     // then send weight only
#define HX711_TIMEOUT_MS 1000
#define DISTANCE_FRESH_MS 1000  // an older distance is no longer used as height
// After hold the result is refined for HOLD_REFINE_MS, then frozen: the held
// weight becomes the most frequent value (mode, in WEIGHT_MODE_STEP_KG bins) of
// every sample in that time, so sway and leaning do not pull it like a mean
// would. The held height follows the sensor; only a real move of the head board
// (> HOLD_RESTART_CM) restarts the period, and never beyond HOLD_MAX_MS after
// hold: Sharp noise used to restart it forever, so no final result was sent.
// Later changes (board lifted away, child stepping off) never touch the result.
#define HOLD_REFINE_MS 2000
#define HOLD_MAX_MS 5000
#define HOLD_RESTART_CM 3.0f
#define HOLD_REFINE_MAX_KG 3.0f  // samples further off are ignored (stepping off, leaning)
#define HOLD_REFINE_CM 0.5f
#define WEIGHT_MODE_STEP_KG 0.1f  // mode bin; the held weight is the bin centre
#define HEIGHT_MODE_STEP_CM 0.5f
#define WEIGHT_MODE_BINS 64  // +-3.2 kg around the first held value

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

enum State { STATE_EMPTY,
             STATE_MEASURING,
             STATE_HOLD };

enum HeightSource { HEIGHT_NONE,
                    HEIGHT_VL53L0X,
                    HEIGHT_SHARP };

#define VL53L0X_I2C_ADDR 0x29
VL53L0X tof;
Preferences prefs;

HeightSource heightSource = HEIGHT_NONE;
long zeroOffset = DEFAULT_ZERO_OFFSET;
float calFactor = DEFAULT_CAL_FACTOR;
float heightOffsetCm = DEFAULT_HEIGHT_OFFSET_CM;
bool factorCalibrated = false;  // calFactor set by a single-point calibration
bool offsetCalibrated = false;  // heightOffsetCm set by a single-point calibration
bool weightCalibrated = false;  // factor or points: the weight is calibrated
bool heightCalibrated = false;
bool zeroSet = false;
unsigned long lastDistanceMs = 0;
long lastWeightRaw = 0;  // last HX711 sample, before tare and filter

// Training points of the sensor stabiliser (saved in flash).
struct WeightPoint {
  int32_t counts;  // HX711 raw minus the tare at the time of the point
  float referenceKg;
};
struct HeightPoint {
  float distanceCm;
  float referenceCm;
};
struct LinearModel {
  uint8_t type;
  float slope;
  float intercept;
  float rmse;
};
WeightPoint weightPoints[MAX_CAL_POINTS];
uint8_t weightPointCount = 0;
HeightPoint heightPoints[MAX_CAL_POINTS];
uint8_t heightPointCount = 0;
LinearModel weightModel = { MODEL_DEFAULT, 1.0f / DEFAULT_CAL_FACTOR, 0, NAN };
// MODEL_PIECEWISE: knots sorted by distance (merged when closer than SHARP_SEGMENT_MIN_CM).
float pieceDistance[MAX_CAL_POINTS];
float pieceHeight[MAX_CAL_POINTS];
uint8_t pieceCount = 0;
LinearModel heightModel = { MODEL_DEFAULT, -1.0f, DEFAULT_HEIGHT_OFFSET_CM, NAN };

NimBLECharacteristic* weightMeasurementChar = nullptr;  // 0x2A9D
NimBLECharacteristic* sgMeasurementChar = nullptr;
NimBLECharacteristic* sgStatusChar = nullptr;
NimBLECharacteristic* sgCalibrationChar = nullptr;
NimBLECharacteristic* sgModelChar = nullptr;
NimBLECharacteristic* nusTxChar = nullptr;

// Calibration command handed from the BLE task to loop() (one at a time).
static portMUX_TYPE calCmdMux = portMUX_INITIALIZER_UNLOCKED;
volatile uint8_t pendingCalOp = 0;  // 0 = none, else CMD_TARE / CMD_CAL_*
volatile float pendingCalArg = 0;
volatile bool pendingTareForce = false;
volatile bool calRejectedBusy = false;
// Result of the last calibration command (Calibration characteristic).
uint8_t lastCalOp = 0;
uint8_t lastCalResult = CAL_NONE;
uint8_t calSequence = 0;
int32_t lastCalMeasured = 0;
bool calBusy = false;

volatile bool clientConnected = false;
volatile bool clientJustConnected = false;
volatile bool weightScaleSubscribed = false;  // client enabled indications on 0x2A9D
volatile bool monitorSubscribed = false;      // client reads the text monitor
volatile char monitorCommand = 0;             // i or l, handled in loop()
volatile bool tareRequested = false;
volatile bool startRequested = false;
volatile bool measuringEnabled = true;

State state = STATE_EMPTY;
uint16_t sequenceNumber = 0;
unsigned long stateSinceMs = 0;
unsigned long lastMeasuringNotifyMs = 0;
unsigned long lastHoldNotifyMs = 0;
unsigned long holdRefineSinceMs = 0;
bool holdRefining = false;
float holdRestartHeightCm = NAN;  // held height when the refine period (re)started
bool weightScaleSent = false;  // this measurement was already indicated on 0x2A9D
// Histogram of the held weight while refining: bin i = holdModeBase + i steps.
uint16_t holdWeightBins[WEIGHT_MODE_BINS];
long holdModeBase = 0;
uint16_t holdWeightSamples = 0;
unsigned long lastWeightReadyMs = 0;
float heldWeightKg = NAN;
float heldHeightCm = NAN;

float medianBuf[MEDIAN_SIZE];
uint8_t medianCount = 0, medianIndex = 0;
float weightWindow[WEIGHT_WINDOW];
uint8_t weightCount = 0;
float heightWindow[HEIGHT_WINDOW];
uint8_t heightCount = 0;
float lastWeightKg = NAN;
float lastDistanceCm = NAN;
bool distancePending = false;  // new distance not yet pushed into the height window

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

// Prints a line on Serial and on the BLE text monitor. Call from loop() only.
static void monitorPrintf(const char* format, ...) {
  char line[256];
  va_list args;
  va_start(args, format);
  vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  Serial.print(line);
  if (!nusTxChar || !clientConnected || !monitorSubscribed) return;
  size_t length = strlen(line);
  for (size_t i = 0; i < length; i += NUS_CHUNK) {
    nusTxChar->setValue((const uint8_t*)line + i, min((size_t)NUS_CHUNK, length - i));
    nusTxChar->notify();
  }
}

static void ledWrite(int pin, bool on) {
  if (pin >= 0) digitalWrite(pin, on ? HIGH : LOW);
}

static void pushWindow(float* window, uint8_t size, uint8_t& count, float value) {
  for (int i = size - 1; i > 0; i--) window[i] = window[i - 1];
  window[0] = value;
  if (count < size) count++;
}

// Stable = window full and every sample within +-tolerance of the mean.
static bool windowStable(const float* window, uint8_t size, uint8_t count, float tolerance) {
  if (count < size) return false;
  float lo = window[0], hi = window[0];
  for (int i = 1; i < size; i++) {
    lo = min(lo, window[i]);
    hi = max(hi, window[i]);
  }
  return (hi - lo) <= 2 * tolerance;
}

static float windowAverage(const float* window, uint8_t count) {
  if (count == 0) return NAN;
  float sum = 0;
  for (int i = 0; i < count; i++) sum += window[i];
  return sum / count;
}

// Most frequent value of the window in `step` bins (bin centre). Ties go to
// the bin closest to the window mean.
static float windowMode(const float* window, uint8_t count, float step) {
  if (count == 0) return NAN;
  float mean = windowAverage(window, count);
  long bestBin = 0;
  int bestCount = 0;
  for (int i = 0; i < count; i++) {
    long bin = lroundf(window[i] / step);
    int n = 0;
    for (int j = 0; j < count; j++) {
      if (lroundf(window[j] / step) == bin) n++;
    }
    if (n > bestCount || (n == bestCount && fabsf(bin * step - mean) < fabsf(bestBin * step - mean))) {
      bestBin = bin;
      bestCount = n;
    }
  }
  return bestBin * step;
}

static void holdModeStart(const float* window, uint8_t count) {
  memset(holdWeightBins, 0, sizeof(holdWeightBins));
  holdWeightSamples = 0;
  holdModeBase = lroundf(windowMode(window, count, WEIGHT_MODE_STEP_KG) / WEIGHT_MODE_STEP_KG) - WEIGHT_MODE_BINS / 2;
}

static void holdModeAdd(float kg) {
  long i = lroundf(kg / WEIGHT_MODE_STEP_KG) - holdModeBase;
  if (i < 0 || i >= WEIGHT_MODE_BINS || holdWeightBins[i] == UINT16_MAX) return;
  holdWeightBins[i]++;
  holdWeightSamples++;
}

// Most frequent bin so far; ties go to the bin closest to `previous`.
static float holdModeValue(float previous) {
  int best = -1;
  for (int i = 0; i < WEIGHT_MODE_BINS; i++) {
    if (holdWeightBins[i] == 0) continue;
    if (best < 0 || holdWeightBins[i] > holdWeightBins[best] || (holdWeightBins[i] == holdWeightBins[best] && fabsf((holdModeBase + i) * WEIGHT_MODE_STEP_KG - previous) < fabsf((holdModeBase + best) * WEIGHT_MODE_STEP_KG - previous))) {
      best = i;
    }
  }
  return best < 0 ? previous : (holdModeBase + best) * WEIGHT_MODE_STEP_KG;
}

static float pushMedian(float value) {
  medianBuf[medianIndex] = value;
  medianIndex = (medianIndex + 1) % MEDIAN_SIZE;
  if (medianCount < MEDIAN_SIZE) medianCount++;
  float sorted[MEDIAN_SIZE];
  memcpy(sorted, medianBuf, sizeof(float) * medianCount);
  for (int i = 1; i < medianCount; i++) {
    float v = sorted[i];
    int j = i - 1;
    while (j >= 0 && sorted[j] > v) {
      sorted[j + 1] = sorted[j];
      j--;
    }
    sorted[j + 1] = v;
  }
  return sorted[medianCount / 2];
}

static void resetFilters() {
  medianCount = medianIndex = 0;
  weightCount = 0;
  heightCount = 0;
}

static void enterState(State next) {
  state = next;
  stateSinceMs = millis();
  if (next != STATE_HOLD) {
    heldWeightKg = NAN;
    heldHeightCm = NAN;
    weightScaleSent = false;
  }
  const char* names[] = { "empty", "measuring", "hold" };
  monitorPrintf("state: %s\n", names[next]);
}

// ---------------------------------------------------------------------------
// Calibration storage
// ---------------------------------------------------------------------------

// Height = slope * distance + intercept; a down-facing sensor sees a shorter
// distance for a taller child, so the physical slope is -1 (up-facing: +1).
#if HEIGHT_MOUNT == HEIGHT_MOUNT_DOWN
#define HEIGHT_MOUNT_SLOPE -1.0f
#else
#define HEIGHT_MOUNT_SLOPE 1.0f
#endif

// Least squares y = slope * x + intercept. false when x has no spread.
static bool fitLine(const double* x, const double* y, uint8_t n, double& slope, double& intercept) {
  if (n < 2) return false;
  double mx = 0, my = 0;
  for (int i = 0; i < n; i++) {
    mx += x[i];
    my += y[i];
  }
  mx /= n;
  my /= n;
  double sxx = 0, sxy = 0;
  for (int i = 0; i < n; i++) {
    sxx += (x[i] - mx) * (x[i] - mx);
    sxy += (x[i] - mx) * (y[i] - my);
  }
  if (sxx <= 0) return false;
  slope = sxy / sxx;
  intercept = my - slope * mx;
  return true;
}

// Root mean square of (prediction - reference); NAN without points.
static float fitRmse(const double* x, const double* y, uint8_t n, double slope, double intercept) {
  if (n == 0) return NAN;
  double sum = 0;
  for (int i = 0; i < n; i++) {
    double e = slope * x[i] + intercept - y[i];
    sum += e * e;
  }
  return (float)sqrt(sum / n);
}

static float referenceSpan(const double* y, uint8_t n) {
  if (n == 0) return 0;
  double lo = y[0], hi = y[0];
  for (int i = 1; i < n; i++) {
    lo = min(lo, y[i]);
    hi = max(hi, y[i]);
  }
  return (float)(hi - lo);
}

// Weight: kg = slope * (raw - zero). Without points the saved single factor is
// used (also the value from firmware before 2.3.0).
// Least squares through the tare point: 0 counts = 0 kg by definition of the
// tare, so the pole and other fixed parts only move the zero and an empty
// platform reads 0 after a tare. The intercept stays 0 (it is still part of
// the Model characteristic).
static void rebuildWeightModel() {
  uint8_t n = weightPointCount;
  double x[MAX_CAL_POINTS], y[MAX_CAL_POINTS];
  double sxx = 0, sxy = 0;
  for (int i = 0; i < n; i++) {
    x[i] = weightPoints[i].counts;
    y[i] = weightPoints[i].referenceKg;
    sxx += x[i] * x[i];
    sxy += x[i] * y[i];
  }
  LinearModel m = { MODEL_DEFAULT, 1.0f / calFactor, 0, NAN };
  double slope = sxx > 0 ? sxy / sxx : 0;
  if (n >= 1 && slope != 0) {
    bool spread = n >= 2 && referenceSpan(y, n) >= WEIGHT_MIN_SPAN_KG;
    m = { (uint8_t)(spread ? MODEL_REGRESSION : MODEL_SINGLE), (float)slope, 0, fitRmse(x, y, n, slope, 0) };
  }
  weightModel = m;
  weightCalibrated = factorCalibrated || n > 0;
}

// Knots for MODEL_PIECEWISE: points sorted by distance, neighbours closer than
// SHARP_SEGMENT_MIN_CM averaged. false (pieceCount = 0) when fewer than 3 knots
// remain or a segment slope is outside [slopeMin, slopeMax] (bad point).
static bool buildPieces(const double* x, const double* y, uint8_t n, float slopeMin, float slopeMax) {
  uint8_t order[MAX_CAL_POINTS];
  for (int i = 0; i < n; i++) order[i] = i;
  for (int i = 1; i < n; i++) {  // insertion sort by distance
    uint8_t k = order[i];
    int j = i - 1;
    while (j >= 0 && x[order[j]] > x[k]) {
      order[j + 1] = order[j];
      j--;
    }
    order[j + 1] = k;
  }
  uint8_t count = 0;
  float sumD = 0, sumH = 0;
  int group = 0;
  for (int i = 0; i < n; i++) {
    float d = (float)x[order[i]], h = (float)y[order[i]];
    if (group > 0 && d - sumD / group >= SHARP_SEGMENT_MIN_CM) {
      pieceDistance[count] = sumD / group;
      pieceHeight[count] = sumH / group;
      count++;
      sumD = sumH = 0;
      group = 0;
    }
    sumD += d;
    sumH += h;
    group++;
  }
  pieceDistance[count] = sumD / group;
  pieceHeight[count] = sumH / group;
  count++;
  if (count < SHARP_PIECEWISE_MIN_POINTS) return false;
  for (int i = 1; i < count; i++) {
    float s = (pieceHeight[i] - pieceHeight[i - 1]) / (pieceDistance[i] - pieceDistance[i - 1]);
    float physical = s * HEIGHT_MOUNT_SLOPE;
    if (physical < slopeMin || physical > slopeMax) return false;
  }
  pieceCount = count;
  return true;
}

// Height on the line through the two nearest knots (end segments extended).
static float pieceValue(float distanceCm) {
  int i = 1;
  while (i < pieceCount - 1 && distanceCm > pieceDistance[i]) i++;
  float d0 = pieceDistance[i - 1], d1 = pieceDistance[i];
  float h0 = pieceHeight[i - 1], h1 = pieceHeight[i];
  return h0 + (h1 - h0) * (distanceCm - d0) / (d1 - d0);
}

// Height: cm = slope * distance + intercept. Without points the saved
// single-point offset is used.
static void rebuildHeightModel() {
  uint8_t n = heightPointCount;
  double x[MAX_CAL_POINTS], y[MAX_CAL_POINTS];
  for (int i = 0; i < n; i++) {
    x[i] = heightPoints[i].distanceCm;
    y[i] = heightPoints[i].referenceCm;
  }
  LinearModel m = { MODEL_DEFAULT, HEIGHT_MOUNT_SLOPE, heightOffsetCm, NAN };
  bool sharp = heightSource == HEIGHT_SHARP;
  float slopeMin = sharp ? SHARP_SLOPE_MIN : HEIGHT_SLOPE_MIN;
  float slopeMax = sharp ? SHARP_SLOPE_MAX : HEIGHT_SLOPE_MAX;
  pieceCount = 0;
  double slope, intercept;
  bool fitted = n >= 2 && referenceSpan(y, n) >= HEIGHT_MIN_SPAN_CM && fitLine(x, y, n, slope, intercept);
  double physical = fitted ? slope * HEIGHT_MOUNT_SLOPE : 0;  // > 0 when the sign is right
  if (fitted && physical >= slopeMin && physical <= slopeMax) {
    m = { MODEL_REGRESSION, (float)slope, (float)intercept, fitRmse(x, y, n, slope, intercept) };
    if (sharp && n >= SHARP_PIECEWISE_MIN_POINTS && buildPieces(x, y, n, slopeMin, slopeMax)) {
      double sum = 0;
      for (int i = 0; i < n; i++) {
        double e = pieceValue((float)x[i]) - y[i];
        sum += e * e;
      }
      m = { MODEL_PIECEWISE, (float)slope, (float)intercept, (float)sqrt(sum / n) };
    }
  } else if (n >= 1) {
    // Fixed physical slope, offset = mean of what each point asks for.
    double sum = 0;
    for (int i = 0; i < n; i++) sum += y[i] - HEIGHT_MOUNT_SLOPE * x[i];
    double offset = sum / n;
    m = { MODEL_SINGLE, HEIGHT_MOUNT_SLOPE, (float)offset, fitRmse(x, y, n, HEIGHT_MOUNT_SLOPE, offset) };
  }
  heightModel = m;
  heightCalibrated = offsetCalibrated || n > 0;
}

static float weightFromCounts(long counts) {
  return weightModel.slope * counts + weightModel.intercept;
}

static void loadCalibration() {
  prefs.begin("smartgrowth", true);
  zeroOffset = prefs.getLong("zero", DEFAULT_ZERO_OFFSET);
  calFactor = prefs.getFloat("factor", DEFAULT_CAL_FACTOR);
  heightOffsetCm = prefs.getFloat(KEY_OFFSET, DEFAULT_HEIGHT_OFFSET_CM);
  factorCalibrated = prefs.getBool("calibrated", false);
  offsetCalibrated = prefs.getBool(KEY_CALIBRATED, false);
  zeroSet = prefs.isKey("zero");
  weightPointCount = min((uint8_t)MAX_CAL_POINTS, prefs.getUChar("wn", 0));
  heightPointCount = min((uint8_t)MAX_CAL_POINTS, prefs.getUChar(KEY_COUNT, 0));
  if (prefs.getBytes("wpts", weightPoints, sizeof(WeightPoint) * weightPointCount) != sizeof(WeightPoint) * weightPointCount) {
    weightPointCount = 0;
  }
  if (prefs.getBytes(KEY_POINTS, heightPoints, sizeof(HeightPoint) * heightPointCount) != sizeof(HeightPoint) * heightPointCount) {
    heightPointCount = 0;
  }
  prefs.end();
  if (calFactor == 0 || isnan(calFactor)) calFactor = DEFAULT_CAL_FACTOR;
  rebuildWeightModel();
  rebuildHeightModel();
}

static void saveCalibration() {
  prefs.begin("smartgrowth", false);
  prefs.putLong("zero", zeroOffset);
  prefs.putFloat("factor", calFactor);
  prefs.putFloat(KEY_OFFSET, heightOffsetCm);
  prefs.putBool("calibrated", factorCalibrated);
  prefs.putBool(KEY_CALIBRATED, offsetCalibrated);
  prefs.putUChar("wn", weightPointCount);
  prefs.putUChar(KEY_COUNT, heightPointCount);
  if (weightPointCount) prefs.putBytes("wpts", weightPoints, sizeof(WeightPoint) * weightPointCount);
  if (heightPointCount) prefs.putBytes(KEY_POINTS, heightPoints, sizeof(HeightPoint) * heightPointCount);
  prefs.end();
}

// ---------------------------------------------------------------------------
// HX711 (bit-banged, never blocks)
// ---------------------------------------------------------------------------

static portMUX_TYPE hx711Mux = portMUX_INITIALIZER_UNLOCKED;

static void hx711Begin() {
  // Pull-up: a missing HX711 reads HIGH = "not ready" instead of floating.
  pinMode(HX711_DT_PIN, INPUT_PULLUP);
  pinMode(HX711_SCK_PIN, OUTPUT);
  digitalWrite(HX711_SCK_PIN, LOW);
}

static bool hx711Ready() {
  return digitalRead(HX711_DT_PIN) == LOW;
}

// Reads one 24-bit sample (channel A, gain 128). Call only when hx711Ready().
// SCK high must stay < 60 us or the HX711 powers down, hence the critical section.
// The pull-up is dropped while clocking: on the SmartGrowth PCB the HX711 DOUT
// (5 V module, 10k series resistor to D18) sinks too weakly to pull the line LOW
// against the internal pull-up between bits, which read as 0..01..1 garbage.
// Each bit is sampled at the end of a 5 us low phase so the weak edge settles.
static int32_t hx711ReadRaw() {
  uint32_t value = 0;
  pinMode(HX711_DT_PIN, INPUT);
  portENTER_CRITICAL(&hx711Mux);
  for (int i = 0; i < 24; i++) {
    digitalWrite(HX711_SCK_PIN, HIGH);
    delayMicroseconds(5);
    digitalWrite(HX711_SCK_PIN, LOW);
    delayMicroseconds(5);
    value = (value << 1) | (digitalRead(HX711_DT_PIN) ? 1 : 0);
  }
  digitalWrite(HX711_SCK_PIN, HIGH);  // 25th pulse: next sample channel A, gain 128
  delayMicroseconds(5);
  digitalWrite(HX711_SCK_PIN, LOW);
  portEXIT_CRITICAL(&hx711Mux);
  pinMode(HX711_DT_PIN, INPUT_PULLUP);
  if (value & 0x800000) value |= 0xFF000000;  // sign-extend
  return (int32_t)value;
}

// ---------------------------------------------------------------------------
// Sensors
// ---------------------------------------------------------------------------

// NAN when the HX711 has no new sample (it runs at 10 SPS).
static float readWeightKg() {
  if (!hx711Ready()) return NAN;
  lastWeightReadyMs = millis();
  lastWeightRaw = hx711ReadRaw();
  return weightFromCounts(lastWeightRaw - zeroOffset);
}

static long readRawAverage(int samples) {
  long sum = 0;
  int got = 0;
  unsigned long start = millis();
  while (got < samples && millis() - start < (unsigned long)samples * 200) {
    if (hx711Ready()) {
      sum += hx711ReadRaw();
      got++;
      lastWeightReadyMs = millis();  // no false "HX711 timeout" after a calibration
    }
    delay(5);
  }
  return got ? sum / got : LONG_MIN;
}

static bool tareWithRaw(long raw) {
  if (raw == LONG_MIN) return false;
  zeroOffset = raw;
  zeroSet = true;
  saveCalibration();
  resetFilters();
  return true;
}

static bool tare() {
  return tareWithRaw(readRawAverage(20));
}

// Reads one VL53L0X register; -1 when the transfer fails.
static int readTofRegister(uint8_t reg) {
  Wire.beginTransmission(VL53L0X_I2C_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return -1;
  if (Wire.requestFrom((uint8_t)VL53L0X_I2C_ADDR, (uint8_t)1) != 1) return -1;
  return Wire.read();
}

static void setupHeightSensor() {
#if HEIGHT_SENSOR == HEIGHT_SENSOR_AUTO
  // 50 kHz: the sensor sits at the top of the pole on a long cable with only
  // the module's pull-ups, which is marginal at the default 100 kHz.
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN, 50000);
  // Pololu driver: it takes the reference SPAD setup from the sensor's NVM.
  // The ST/Adafruit driver re-measures it (PerformRefSpadManagement) and fails
  // with -7 once the sensor sits in its housing on the pole.
  tof.setBus(&Wire);
  tof.setTimeout(500);
  for (int attempt = 1; attempt <= 3; attempt++) {
    if (tof.init()) {
      // High accuracy (200 ms timing budget): a few mm of noise within ~1.2 m,
      // where long-range mode jittered by several cm and height never passed
      // the stability window.
      tof.setMeasurementTimingBudget(200000);
      tof.startContinuous(0);
      heightSource = HEIGHT_VL53L0X;
      Serial.printf("height: VL53L0X (high accuracy, attempt %d)\n", attempt);
      return;
    }
    delay(100);
  }
  // Diagnostic for the field: model id register 0xC0 reads 0xEE on a VL53L0X.
  Wire.beginTransmission(VL53L0X_I2C_ADDR);
  uint8_t ack = Wire.endTransmission();
  Serial.printf("height: VL53L0X not found (ack=%u, id=0x%02X)\n", ack, readTofRegister(0xC0) & 0xFF);
#endif
#if HEIGHT_SENSOR == HEIGHT_SENSOR_AUTO || HEIGHT_SENSOR == HEIGHT_SENSOR_SHARP
  if (SHARP_ADC_PIN >= 0) {
    analogSetPinAttenuation(SHARP_ADC_PIN, ADC_11db);
    heightSource = HEIGHT_SHARP;
    Serial.println("height: Sharp GP2Y0A02");
    return;
  }
#endif
  heightSource = HEIGHT_NONE;
  Serial.println("height: none (weight only)");
}

#if SHARP_ADC_PIN >= 0
// Median output voltage over the last second. NAN when no new sample is due.
static float readSharpVolts() {
  static float ring[SHARP_FILTER_SIZE];
  static uint8_t count = 0, index = 0;
  static unsigned long lastSampleMs = 0;
  if (count > 0 && millis() - lastSampleMs < SHARP_SAMPLE_MS) return NAN;
  if (count > 0 && millis() - lastSampleMs > 1000) count = index = 0;  // old samples
  lastSampleMs = millis();
  uint32_t mv = 0;
  for (int i = 0; i < 32; i++) mv += analogReadMilliVolts(SHARP_ADC_PIN);
  ring[index] = mv / 32 / 1000.0f;
  index = (index + 1) % SHARP_FILTER_SIZE;
  if (count < SHARP_FILTER_SIZE) count++;
  if (count < SHARP_FILTER_MIN) return NAN;
  float sorted[SHARP_FILTER_SIZE];
  memcpy(sorted, ring, sizeof(float) * count);
  std::sort(sorted, sorted + count);
  return sorted[count / 2];
}
#endif

// Distance from the sensor to the head board in cm, NAN when invalid.
static float readDistanceCm() {
  switch (heightSource) {
    case HEIGHT_VL53L0X:
      {
        // Non-blocking: a new range is ready when the interrupt status is set.
        if ((tof.readReg(VL53L0X::RESULT_INTERRUPT_STATUS) & 0x07) == 0) return NAN;
        uint16_t mm = tof.readRangeContinuousMillimeters();
        if (tof.timeoutOccurred() || mm == 0 || mm >= 8190) return NAN;
        return mm / 10.0f;
      }
    case HEIGHT_SHARP:
      {
#if SHARP_ADC_PIN >= 0
        float v = readSharpVolts();
        if (isnan(v) || v < 0.4f) return NAN;  // beyond ~150 cm: nothing in range
        // Datasheet curve fit, valid 20-150 cm.
        float cm = 60.374f * powf(v, -1.16f);
        if (cm < 20.0f || cm > 150.0f) return NAN;
        return cm;
#else
        return NAN;
#endif
      }
    default:
      return NAN;
  }
}

static float distanceToHeightCm(float distanceCm) {
  if (isnan(distanceCm)) return NAN;
  if (heightModel.type == MODEL_PIECEWISE && pieceCount >= SHARP_PIECEWISE_MIN_POINTS) return pieceValue(distanceCm);
  return heightModel.slope * distanceCm + heightModel.intercept;
}

static int readBatteryPct() {
#if BATTERY_ADC_PIN >= 0
  float v = analogReadMilliVolts(BATTERY_ADC_PIN) / 1000.0f * BATTERY_DIVIDER_RATIO;
  // Rough Li-ion curve: 3.3 V = 0 %, 4.2 V = 100 %.
  int pct = (int)((v - 3.3f) / (4.2f - 3.3f) * 100.0f);
  return constrain(pct, 0, 100);
#else
  return -1;
#endif
}

// ---------------------------------------------------------------------------
// BLE
// ---------------------------------------------------------------------------

static void notifyMeasurement(float weightKg, float heightCm, bool stable) {
  if (!clientConnected || !measuringEnabled) return;

  uint8_t frame[10];
  uint8_t flags = 0;
  uint16_t weightRaw = 0xFFFF;
  uint16_t heightRaw = 0xFFFF;

  if (!isnan(weightKg) && weightKg >= WEIGHT_MIN_KG && weightKg <= WEIGHT_MAX_KG) {
    flags |= FLAG_WEIGHT;
    weightRaw = (uint16_t)lroundf(weightKg * 100.0f);
  }
  if (!isnan(heightCm) && heightCm >= HEIGHT_MIN_CM && heightCm <= HEIGHT_MAX_CM) {
    flags |= DISTANCE_OUTPUT ? FLAG_DISTANCE : FLAG_HEIGHT;
    heightRaw = (uint16_t)lroundf(heightCm * 10.0f);
  }
  uint16_t distanceRaw = heightRaw;
  if (DISTANCE_OUTPUT) heightRaw = 0xFFFF;
  if (stable && (flags & (FLAG_WEIGHT | FLAG_HEIGHT))) flags |= FLAG_STABLE;

  size_t length = 7;
  int battery = readBatteryPct();
  if (battery >= 0) {
    flags |= FLAG_BATTERY;
    frame[7] = (uint8_t)battery;
    length = 8;
  }
  if (flags & FLAG_DISTANCE) {
    frame[length++] = distanceRaw & 0xFF;
    frame[length++] = distanceRaw >> 8;
  }

  frame[0] = flags;
  frame[1] = weightRaw & 0xFF;
  frame[2] = weightRaw >> 8;
  frame[3] = heightRaw & 0xFF;
  frame[4] = heightRaw >> 8;
  frame[5] = sequenceNumber & 0xFF;
  frame[6] = sequenceNumber >> 8;
  sequenceNumber++;

  sgMeasurementChar->setValue(frame, length);
  sgMeasurementChar->notify();
}

// Standard Weight Measurement (0x2A9D), little-endian, SI units:
//   [0] flags | [1-2] weight u16 0.005 kg
//   and with a valid height: | [3-4] BMI u16 0.1 kg/m2 | [5-6] height u16 1 mm
// Returns the length, 0 when the weight is not valid (nothing to send: many
// readers show the "unsuccessful" value 0xFFFF as 327.675 kg).
static size_t buildWeightScaleFrame(uint8_t* out, float weightKg, float heightCm) {
  if (isnan(weightKg) || weightKg < WEIGHT_MIN_KG || weightKg > WEIGHT_MAX_KG) return 0;
  uint16_t weightRaw = (uint16_t)lroundf(weightKg / 0.005f);
  out[0] = 0;
  out[1] = weightRaw & 0xFF;
  out[2] = weightRaw >> 8;
  if (isnan(heightCm) || heightCm < HEIGHT_MIN_CM || heightCm > HEIGHT_MAX_CM) return 3;
  float heightM = heightCm / 100.0f;
  uint16_t bmiRaw = (uint16_t)lroundf(weightKg / (heightM * heightM) * 10.0f);
  uint16_t heightRaw = (uint16_t)lroundf(heightCm * 10.0f);
  out[0] = WS_FLAG_BMI_HEIGHT;
  out[3] = bmiRaw & 0xFF;
  out[4] = bmiRaw >> 8;
  out[5] = heightRaw & 0xFF;
  out[6] = heightRaw >> 8;
  return 7;
}

// Indicates the final result once per measurement. A phone that subscribes
// while the child is still on the platform gets it then; after the child
// steps off the result is dropped and never reaches the next child's record.
static void sendWeightScaleResult() {
  if (weightScaleSent || !clientConnected || !weightScaleSubscribed || !measuringEnabled) return;
  uint8_t frame[7];
  size_t length = buildWeightScaleFrame(frame, heldWeightKg, DISTANCE_OUTPUT ? NAN : heldHeightCm);
  if (length == 0) return;
  weightMeasurementChar->setValue(frame, length);
  weightScaleSent = weightMeasurementChar->indicate();
  monitorPrintf("BLE: result %s (%u bytes)\n", weightScaleSent ? "sent" : "send failed", (unsigned)length);
}

// 5 bytes: version, sensor flags, height sensor type, state, battery (0xFF = none).
static size_t buildStatus(uint8_t* out) {
  uint8_t flags = 0;
  if (lastWeightReadyMs != 0 && millis() - lastWeightReadyMs < HX711_TIMEOUT_MS) flags |= ST_HX711_OK;
  if (heightSource != HEIGHT_NONE) flags |= ST_HEIGHT_PRESENT;
  if (lastDistanceMs != 0 && millis() - lastDistanceMs < 2000) flags |= ST_HEIGHT_READING;
  int battery = readBatteryPct();
  if (battery >= 0) flags |= ST_BATTERY_SENSE;
  if (weightCalibrated) flags |= ST_WEIGHT_CALIBRATED;
  if (zeroSet) flags |= ST_ZERO_SET;
  out[0] = STATUS_VERSION;
  out[1] = flags;
  out[2] = (uint8_t)heightSource;  // 0 none, 1 VL53L0X, 2 Sharp
  out[3] = (uint8_t)state;         // 0 empty, 1 measuring, 2 hold
  out[4] = battery >= 0 ? (uint8_t)battery : 0xFF;
  return 5;
}

// Keeps the readable value current; notifies on change or every STATUS_PERIOD_MS.
static void updateStatus() {
  static uint8_t last[5] = { 0 };
  static unsigned long lastSentMs = 0;
  uint8_t now[5];
  size_t length = buildStatus(now);
  bool changed = memcmp(now, last, length) != 0;
  if (!changed && millis() - lastSentMs < STATUS_PERIOD_MS) return;
  memcpy(last, now, length);
  lastSentMs = millis();
  sgStatusChar->setValue(now, length);
  if (clientConnected) sgStatusChar->notify();
}

// 20 bytes, layout documented at CALIBRATION_VERSION.
static void updateCalibrationChar(bool notify) {
  if (!sgCalibrationChar) return;
  uint8_t out[20];
  uint8_t flags = 0;
  if (weightCalibrated) flags |= CF_WEIGHT_CALIBRATED;
  if (zeroSet) flags |= CF_ZERO_SET;
  if (heightCalibrated) flags |= CF_HEIGHT_CALIBRATED;
  if (calBusy) flags |= CF_BUSY;
  if (heightSource != HEIGHT_NONE) flags |= CF_HEIGHT_PRESENT;
  int32_t zero = (int32_t)zeroOffset;
  // Effective values of the current models (protocol v1 readers expect a
  // factor and an offset; the full model is on the Model characteristic).
  float factor = 1.0f / weightModel.slope;
  float hoffset = heightModel.intercept;
  int32_t measured = lastCalMeasured;
  if (measured > 8388607) measured = 8388607;
  if (measured < -8388608) measured = -8388608;
  out[0] = CALIBRATION_VERSION;
  out[1] = flags;
  out[2] = lastCalOp;
  out[3] = lastCalResult;
  out[4] = calSequence;
  memcpy(out + 5, &zero, 4);  // ESP32 is little-endian
  memcpy(out + 9, &factor, 4);
  memcpy(out + 13, &hoffset, 4);
  uint32_t m = (uint32_t)measured;
  out[17] = (uint8_t)(m & 0xFF);
  out[18] = (uint8_t)((m >> 8) & 0xFF);
  out[19] = (uint8_t)((m >> 16) & 0xFF);
  sgCalibrationChar->setValue(out, sizeof(out));
  if (notify && clientConnected) sgCalibrationChar->notify();
}

// Layout documented at MODEL_VERSION. Read only: the app re-reads it after a
// calibration result arrives on the Calibration characteristic.
static void updateModelChar() {
  if (!sgModelChar) return;
  uint8_t out[33 + MAX_CAL_POINTS * 16];
  int32_t zero = (int32_t)zeroOffset;
  out[0] = MODEL_VERSION;
  out[1] = weightModel.type;
  out[2] = weightPointCount;
  out[3] = heightModel.type;
  out[4] = heightPointCount;
  memcpy(out + 5, &weightModel.slope, 4);
  memcpy(out + 9, &weightModel.intercept, 4);
  memcpy(out + 13, &weightModel.rmse, 4);
  memcpy(out + 17, &heightModel.slope, 4);
  memcpy(out + 21, &heightModel.intercept, 4);
  memcpy(out + 25, &heightModel.rmse, 4);
  memcpy(out + 29, &zero, 4);
  size_t length = 33;
  for (int i = 0; i < weightPointCount; i++) {
    memcpy(out + length, &weightPoints[i].counts, 4);
    memcpy(out + length + 4, &weightPoints[i].referenceKg, 4);
    length += 8;
  }
  for (int i = 0; i < heightPointCount; i++) {
    memcpy(out + length, &heightPoints[i].distanceCm, 4);
    memcpy(out + length + 4, &heightPoints[i].referenceCm, 4);
    length += 8;
  }
  sgModelChar->setValue(out, length);
}

class ServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer* server, NimBLEConnInfo& info) override {
    clientConnected = true;
    clientJustConnected = true;
  }
  void onDisconnect(NimBLEServer* server, NimBLEConnInfo& info, int reason) override {
    clientConnected = false;
    weightScaleSubscribed = false;
    monitorSubscribed = false;
    NimBLEDevice::startAdvertising();
  }
};

class WeightScaleCallbacks : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic* c, NimBLEConnInfo& info, uint16_t subValue) override {
    weightScaleSubscribed = (subValue & 0x02) != 0;  // bit 1 = indications
  }
};

class MonitorCallbacks : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic* c, NimBLEConnInfo& info, uint16_t subValue) override {
    monitorSubscribed = subValue != 0;
  }
  void onWrite(NimBLECharacteristic* c, NimBLEConnInfo& info) override {
    NimBLEAttValue value = c->getValue();
    // Read-only commands; calibration stays on Serial and the 519e service.
    if (value.size() > 0 && (value.data()[0] == 'i' || value.data()[0] == 'l')) monitorCommand = value.data()[0];
  }
};

// Queues a calibration command for loop(). false = one is already pending.
static bool queueCalCommand(uint8_t op, float arg, bool force) {
  bool queued = false;
  portENTER_CRITICAL(&calCmdMux);
  if (pendingCalOp == 0) {
    pendingCalArg = arg;
    pendingTareForce = force;
    pendingCalOp = op;
    queued = true;
  }
  portEXIT_CRITICAL(&calCmdMux);
  return queued;
}

static float readFloatLE(const uint8_t* data) {
  float value;
  memcpy(&value, data, 4);
  return value;
}

// Runs on the BLE task: only set flags, the loop does the work.
class ControlCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* c, NimBLEConnInfo& info) override {
    NimBLEAttValue value = c->getValue();
    if (value.size() == 0) return;
    const uint8_t* data = value.data();
    size_t size = value.size();
    bool queued = true;
    switch (data[0]) {
      case CMD_TARE:
        if (size >= 2 && data[1] == TARE_FORCE) {
          queued = queueCalCommand(CMD_TARE, 0, true);
        } else {
          tareRequested = true;  // v1 behaviour: refused unless the platform is empty
        }
        break;
      case CMD_START:
        startRequested = true;
        measuringEnabled = true;
        break;
      case CMD_STOP: measuringEnabled = false; break;
      case CMD_CAL_WEIGHT:
      case CMD_CAL_HEIGHT:
      case CMD_CAL_ADD_WEIGHT:
      case CMD_CAL_ADD_HEIGHT:
        // A missing parameter becomes NAN and is rejected with CAL_ERR_BAD_ARG.
        queued = queueCalCommand(data[0], size >= 5 ? readFloatLE(data + 1) : NAN, false);
        break;
      case CMD_CAL_RESET:
        queued = queueCalCommand(CMD_CAL_RESET, (size >= 2 && data[1] == CAL_RESET_CONFIRM) ? 1.0f : 0.0f, false);
        break;
      case CMD_CAL_DELETE_POINT:
        // kind * 256 + index, exact in a float; -1 = parameter missing.
        queued = queueCalCommand(CMD_CAL_DELETE_POINT, size >= 3 ? data[1] * 256.0f + data[2] : -1.0f, false);
        break;
      default: break;  // 0x10 reserved; unknown commands are acknowledged and ignored
    }
    if (!queued) calRejectedBusy = true;
  }
};

static void setupBle() {
  NimBLEDevice::init("SmartGrowth");
  const uint8_t* mac = NimBLEDevice::getAddress().getVal();  // little-endian
  char name[20];
  snprintf(name, sizeof(name), "SmartGrowth-%02X%02X", mac[1], mac[0]);
  NimBLEDevice::setDeviceName(name);

  char serial[17];
  if (strlen(SERIAL_NUMBER) > 0) {
    snprintf(serial, sizeof(serial), "%s", SERIAL_NUMBER);
  } else {
    snprintf(serial, sizeof(serial), "SG-%02X%02X%02X", mac[2], mac[1], mac[0]);
  }

  NimBLEServer* server = NimBLEDevice::createServer();
  server->setCallbacks(new ServerCallbacks());

  NimBLEService* ws = server->createService(NimBLEUUID((uint16_t)0x181D));
  weightMeasurementChar =
    ws->createCharacteristic(NimBLEUUID((uint16_t)0x2A9D), NIMBLE_PROPERTY::INDICATE);
  weightMeasurementChar->setCallbacks(new WeightScaleCallbacks());
  uint32_t feature = WS_FEATURE_WEIGHT_0_1KG;
  if (!DISTANCE_OUTPUT && heightSource != HEIGHT_NONE) feature |= WS_FEATURE_BMI | WS_FEATURE_HEIGHT_5MM;
  ws->createCharacteristic(NimBLEUUID((uint16_t)0x2A9E), NIMBLE_PROPERTY::READ)
    ->setValue((uint8_t*)&feature, sizeof(feature));  // ESP32 is little-endian

  char firmware[12];
  snprintf(firmware, sizeof(firmware), "%d.%d.%d", FW_MAJOR, FW_MINOR, FW_PATCH);
  NimBLEService* deviceInfo = server->createService(NimBLEUUID((uint16_t)0x180A));
  const struct {
    uint16_t uuid;
    const char* text;
  } infoTexts[] = { { 0x2A29, MANUFACTURER_NAME }, { 0x2A24, MODEL_NUMBER }, { 0x2A25, serial }, { 0x2A26, firmware } };
  for (const auto& item : infoTexts) {
    deviceInfo->createCharacteristic(NimBLEUUID(item.uuid), NIMBLE_PROPERTY::READ)
      ->setValue((uint8_t*)item.text, strlen(item.text));
  }

  NimBLEService* sg = server->createService(SG_SERVICE_UUID);
  sgMeasurementChar = sg->createCharacteristic(
    SG_MEASUREMENT_UUID, NIMBLE_PROPERTY::NOTIFY | NIMBLE_PROPERTY::READ);
  NimBLECharacteristic* info = sg->createCharacteristic(SG_DEVICE_INFO_UUID, NIMBLE_PROPERTY::READ);
  NimBLECharacteristic* control = sg->createCharacteristic(SG_CONTROL_UUID, NIMBLE_PROPERTY::WRITE);
  sgStatusChar = sg->createCharacteristic(SG_STATUS_UUID, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  sgCalibrationChar =
    sg->createCharacteristic(SG_CALIBRATION_UUID, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  sgModelChar = sg->createCharacteristic(SG_MODEL_UUID, NIMBLE_PROPERTY::READ, 33 + MAX_CAL_POINTS * 16);
  control->setCallbacks(new ControlCallbacks());
  updateCalibrationChar(false);
  updateModelChar();

  uint8_t infoValue[20];
  infoValue[0] = PROTOCOL_VERSION;
  infoValue[1] = FW_MAJOR;
  infoValue[2] = FW_MINOR;
  infoValue[3] = FW_PATCH;
  size_t serialLength = min((size_t)16, strlen(serial));
  memcpy(infoValue + 4, serial, serialLength);
  info->setValue(infoValue, 4 + serialLength);

  NimBLEService* nus = server->createService(NUS_SERVICE_UUID);
  nusTxChar = nus->createCharacteristic(NUS_TX_UUID, NIMBLE_PROPERTY::NOTIFY);
  NimBLECharacteristic* nusRx =
    nus->createCharacteristic(NUS_RX_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
  nusTxChar->setCallbacks(new MonitorCallbacks());
  nusRx->setCallbacks(new MonitorCallbacks());

  server->start();

  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  NimBLEAdvertisementData advData;
  advData.setFlags(BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP);
  advData.setAppearance(WS_APPEARANCE);
  advData.setName(name);
  advData.addServiceUUID(NimBLEUUID((uint16_t)0x181D));
  NimBLEAdvertisementData scanData;
  scanData.addServiceUUID(NimBLEUUID(SG_SERVICE_UUID));  // 128-bit UUID: scan response
  adv->enableScanResponse(true);
  adv->setAdvertisementData(advData);
  adv->setScanResponseData(scanData);
  adv->start();

  Serial.printf("BLE: advertising as %s, serial %s\n", name, serial);
}

// ---------------------------------------------------------------------------
// LEDs
// ---------------------------------------------------------------------------

static void updateLeds() {
  unsigned long now = millis();
  ledWrite(LED_BLE_PIN, clientConnected);
  ledWrite(LED_READY_PIN, state == STATE_EMPTY && (now / 1000) % 2 == 0);
  ledWrite(LED_MEASURE_PIN, state == STATE_MEASURING && (now / 250) % 2 == 0);
  ledWrite(LED_HOLD_PIN, state == STATE_HOLD);
}

// ---------------------------------------------------------------------------
// Serial commands (calibration)
// ---------------------------------------------------------------------------

static const char* modelName(uint8_t type) {
  return type == MODEL_PIECEWISE    ? "piecewise"
         : type == MODEL_REGRESSION ? "regression"
         : type == MODEL_SINGLE     ? "single"
                                    : "default";
}

static void printStatus() {
  const char* sources[] = { "none", "VL53L0X", "Sharp" };
  monitorPrintf("fw %d.%d.%d | zero=%ld weight=%s(%u) %s=%s(%u) | sensor=%s | kg=%.2f raw=%.1f %s=%.1f | ble=%s\n",
                FW_MAJOR, FW_MINOR, FW_PATCH, zeroOffset, modelName(weightModel.type), weightPointCount,
                LENGTH_NAME, modelName(heightModel.type), heightPointCount,
                sources[heightSource], lastWeightKg, lastDistanceCm, DISTANCE_OUTPUT ? "d" : "h",
                distanceToHeightCm(lastDistanceCm), clientConnected ? "connected" : "advertising");
}

// ---------------------------------------------------------------------------
// Calibration operations (shared by Serial and BLE). Each returns a CAL_* code
// and stores the measured raw value in lastCalMeasured. They sample for up to
// ~5 s but always time out, also without HX711 / height sensor.
// ---------------------------------------------------------------------------

static uint8_t calTare() {
  long raw = readRawAverage(20);
  if (raw == LONG_MIN) return CAL_ERR_HX711;
  lastCalMeasured = (int32_t)raw;
  return tareWithRaw(raw) ? CAL_OK : CAL_ERR_HX711;
}

// Adds a weight point (reference load on the platform) and refits. `single`
// = the pre-2.3.0 one-point calibration: it replaces all weight points and
// also becomes the saved factor used when every point is deleted.
// enteredCounts != 0: use these counts (raw minus tare) instead of measuring.
static uint8_t calWeight(float referenceKg, bool single, long enteredCounts = 0) {
  if (isnan(referenceKg) || referenceKg <= 0 || referenceKg > WEIGHT_MAX_KG) return CAL_ERR_BAD_ARG;
  if (!single && weightPointCount >= MAX_CAL_POINTS) return CAL_ERR_FULL;
  long raw = enteredCounts != 0 ? zeroOffset + enteredCounts : readRawAverage(20);
  if (raw == LONG_MIN) return CAL_ERR_HX711;
  lastCalMeasured = (int32_t)raw;
  long counts = raw - zeroOffset;
  float factor = counts / referenceKg;
  if (fabsf(factor) < 1) return CAL_ERR_NO_LOAD;
  if (!single) {
    float ratio = factor / calFactor;
    if (!(ratio >= WEIGHT_POINT_MIN_RATIO && ratio <= WEIGHT_POINT_MAX_RATIO)) return CAL_ERR_BAD_POINT;
  }
  if (single) {
    calFactor = factor;
    factorCalibrated = true;
    weightPointCount = 0;
  }
  weightPoints[weightPointCount++] = { (int32_t)counts, referenceKg };
  rebuildWeightModel();
  saveCalibration();
  resetFilters();
  return CAL_OK;
}

// Adds a height point (reference height under the head board) and refits.
// `rawCm` > 0 uses that noted sensor value instead of measuring now.
static uint8_t calHeight(float referenceCm, bool single, float rawCm = 0) {
  if (isnan(referenceCm) || referenceCm <= 0 || referenceCm > CAL_HEIGHT_MAX_REF_CM) return CAL_ERR_BAD_ARG;
  if (heightSource == HEIGHT_NONE) return CAL_ERR_NO_HEIGHT_SENSOR;
  if (!single && heightPointCount >= MAX_CAL_POINTS) return CAL_ERR_FULL;
  float sum = rawCm * 20;
  int got = rawCm > 0 ? 20 : 0;
  unsigned long start = millis();
  while (got < 20 && millis() - start < 5000) {
    float d = readDistanceCm();
    if (!isnan(d)) {
      sum += d;
      got++;
    }
    delay(60);
  }
  if (got < 10) return CAL_ERR_HEIGHT_READING;
  float distance = sum / got;
  lastCalMeasured = (int32_t)lroundf(distance * 100.0f);
  if (single) {
    heightOffsetCm = referenceCm - HEIGHT_MOUNT_SLOPE * distance;
    offsetCalibrated = true;
    heightPointCount = 0;
  }
  heightPoints[heightPointCount++] = { distance, referenceCm };
  rebuildHeightModel();
  saveCalibration();
  return CAL_OK;
}

// `arg` = kind * 256 + index (POINT_INDEX_ALL = every point of that kind).
static uint8_t calDeletePoint(float arg) {
  if (arg < 0) return CAL_ERR_BAD_ARG;
  int kind = (int)arg / 256;
  int index = (int)arg % 256;
  uint8_t* count = kind == POINT_KIND_WEIGHT   ? &weightPointCount
                   : kind == POINT_KIND_HEIGHT ? &heightPointCount
                                               : nullptr;
  if (!count) return CAL_ERR_BAD_ARG;
  if (index == POINT_INDEX_ALL) {
    *count = 0;
  } else if (index < *count) {
    if (kind == POINT_KIND_WEIGHT) {
      for (int i = index; i < *count - 1; i++) weightPoints[i] = weightPoints[i + 1];
    } else {
      for (int i = index; i < *count - 1; i++) heightPoints[i] = heightPoints[i + 1];
    }
    (*count)--;
  } else {
    return CAL_ERR_BAD_ARG;
  }
  rebuildWeightModel();
  rebuildHeightModel();
  saveCalibration();
  resetFilters();
  return CAL_OK;
}

static uint8_t calReset() {
  zeroOffset = DEFAULT_ZERO_OFFSET;
  calFactor = DEFAULT_CAL_FACTOR;
  heightOffsetCm = DEFAULT_HEIGHT_OFFSET_CM;
  factorCalibrated = false;
  offsetCalibrated = false;
  weightPointCount = 0;
  heightPointCount = 0;
  rebuildWeightModel();
  rebuildHeightModel();
  saveCalibration();
  resetFilters();
  lastCalMeasured = 0;
  return CAL_OK;
}

static void printModels() {
  monitorPrintf("weight model %s: kg = %.8f * counts + %.3f, rmse %.3f kg, %u points\n",
                modelName(weightModel.type), weightModel.slope, weightModel.intercept, weightModel.rmse,
                weightPointCount);
  for (int i = 0; i < weightPointCount; i++) {
    float predicted = weightFromCounts(weightPoints[i].counts);
    monitorPrintf("  w%d: counts %ld ref %.2f kg -> %.2f (%+.2f)\n", i, (long)weightPoints[i].counts,
                  weightPoints[i].referenceKg, predicted, predicted - weightPoints[i].referenceKg);
  }
  monitorPrintf("%s model %s: cm = %.4f * raw + %.2f, rmse %.2f cm, %u points\n", LENGTH_NAME,
                modelName(heightModel.type), heightModel.slope, heightModel.intercept, heightModel.rmse,
                heightPointCount);
  for (int i = 0; i < heightPointCount; i++) {
    float predicted = distanceToHeightCm(heightPoints[i].distanceCm);
    monitorPrintf("  " LENGTH_PREFIX "%d: raw %.1f ref %.1f cm -> %.1f (%+.1f)\n", i, heightPoints[i].distanceCm,
                  heightPoints[i].referenceCm, predicted, predicted - heightPoints[i].referenceCm);
  }
}

// Publishes the result on the Calibration characteristic (seq + 1).
static void finishCalibration(uint8_t op, uint8_t result) {
  lastCalOp = op;
  lastCalResult = result;
  calSequence++;
  calBusy = false;
  updateModelChar();  // before the notify: the app re-reads it on that notification
  updateCalibrationChar(true);
}

// BLE-triggered calibration (from loop()).
static void runCalibration(uint8_t op, float arg, bool force) {
  calBusy = true;
  lastCalMeasured = 0;
  updateCalibrationChar(true);
  uint8_t result;
  switch (op) {
    case CMD_TARE:
      // Forced tare: the app wizard has the operator confirm the platform is empty.
      result = (force || state == STATE_EMPTY) ? calTare() : CAL_ERR_NOT_EMPTY;
      break;
    case CMD_CAL_WEIGHT: result = calWeight(arg, true); break;
    case CMD_CAL_HEIGHT: result = calHeight(arg, true); break;
    case CMD_CAL_ADD_WEIGHT: result = calWeight(arg, false); break;
    case CMD_CAL_ADD_HEIGHT: result = calHeight(arg, false); break;
    case CMD_CAL_DELETE_POINT: result = calDeletePoint(arg); break;
    case CMD_CAL_RESET: result = arg == 1.0f ? calReset() : CAL_ERR_BAD_ARG; break;
    default: result = CAL_ERR_UNKNOWN; break;
  }
  Serial.printf("calibration (BLE) op=0x%02X result=%u zero=%ld\n", op, result, zeroOffset);
  printModels();
  finishCalibration(op, result);
}

static void printCalResult(uint8_t result) {
  switch (result) {
    case CAL_OK: printModels(); break;
    case CAL_ERR_HX711: Serial.println("HX711 not responding"); break;
    case CAL_ERR_NO_LOAD: Serial.println("no load detected, tare first and put the weight on"); break;
    case CAL_ERR_BAD_ARG: Serial.println("reference / point out of range"); break;
    case CAL_ERR_FULL: Serial.println("all point slots used, delete one first (xw / xh)"); break;
    case CAL_ERR_BAD_POINT: Serial.println("point far off the calibrated factor: tare with the platform empty, then retry"); break;
    case CAL_ERR_NO_HEIGHT_SENSOR: Serial.println("no height sensor"); break;
    default: Serial.println("height sensor gives no stable reading"); break;
  }
}

static void handleSerialCommand(String line) {
  line.trim();
  if (line.length() == 0) return;
  char cmd = line.charAt(0);
  float arg = line.length() > 1 ? line.substring(1).toFloat() : 0;

  // Two-letter commands: pw/ph <ref> add a point, xw/xh <index|*> delete.
  char sub = line.length() > 1 ? line.charAt(1) : 0;
  if (sub == 'd') sub = 'h';  // pd/xd = ph/xh
  if ((cmd == 'p' || cmd == 'x') && (sub == 'w' || sub == 'h')) {
    String param = line.substring(2);
    param.trim();
    uint8_t result;
    if (cmd == 'p') {
      float reference = param.toFloat();
      int space = param.indexOf(' ');
      float raw = space > 0 ? param.substring(space + 1).toFloat() : 0;
      long counts = space > 0 ? param.substring(space + 1).toInt() : 0;
      result = sub == 'w' ? calWeight(reference, false, counts) : calHeight(reference, false, raw);
      finishCalibration(sub == 'w' ? CMD_CAL_ADD_WEIGHT : CMD_CAL_ADD_HEIGHT, result);
    } else {
      int kind = sub == 'w' ? POINT_KIND_WEIGHT : POINT_KIND_HEIGHT;
      int index = param == "*" ? POINT_INDEX_ALL : (isDigit(param.charAt(0)) ? param.toInt() : 256);
      result = index > POINT_INDEX_ALL ? CAL_ERR_BAD_ARG : calDeletePoint(kind * 256.0f + index);
      finishCalibration(CMD_CAL_DELETE_POINT, result);
    }
    printCalResult(result);
    return;
  }

  switch (cmd) {
    case 't':
      {
        uint8_t result = calTare();
        Serial.println(result == CAL_OK ? "tare ok" : "tare failed: HX711 not responding");
        finishCalibration(CMD_TARE, result);
        break;
      }
    case 'c':
      {
        if (arg <= 0) {
          Serial.println("usage: c <reference kg>");
          break;
        }
        uint8_t result = calWeight(arg, true);
        printCalResult(result);
        finishCalibration(CMD_CAL_WEIGHT, result);
        break;
      }
    case 'h':
      {
        if (arg <= 0) {
          Serial.println("usage: h <reference cm>");
          break;
        }
        uint8_t result = calHeight(arg, true);
        printCalResult(result);
        finishCalibration(CMD_CAL_HEIGHT, result);
        break;
      }
    case 'r':
      finishCalibration(CMD_CAL_RESET, calReset());
      Serial.println("calibration reset to defaults (points deleted)");
      break;
    case 'i':
      printStatus();
      break;
    case 'l':
      printModels();
      break;
    default:
      Serial.println("commands: t | pw <kg> [counts] | pd <cm> [raw] | l | xw <i|*> | xd <i|*> | c <kg> | h <cm> | r | i");
  }
}

static void pollSerial() {
  static String buffer;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      if (buffer.length()) handleSerialCommand(buffer);
      buffer = "";
    } else if (buffer.length() < 32) {
      buffer += c;
    }
  }
}

// ---------------------------------------------------------------------------
// Arduino entry points
// ---------------------------------------------------------------------------

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.printf("\nMySimoka SmartGrowth fw %d.%d.%d (BLE, protocol %d)\n",
                FW_MAJOR, FW_MINOR, FW_PATCH, PROTOCOL_VERSION);

  const int leds[] = { LED_READY_PIN, LED_MEASURE_PIN, LED_HOLD_PIN, LED_BLE_PIN };
  for (int pin : leds) {
    if (pin >= 0) {
      pinMode(pin, OUTPUT);
      digitalWrite(pin, LOW);
    }
  }

  loadCalibration();
  hx711Begin();
  // Re-zero only when the platform is (almost) empty, so a child standing on
  // it during power-up does not become the new zero.
  long raw = readRawAverage(10);
  if (raw == LONG_MIN) {
    Serial.println("HX711 not responding, check wiring");
  } else if (fabsf(weightFromCounts(raw - zeroOffset)) < AUTO_TARE_MAX_KG) {
    tare();
    Serial.println("auto tare ok");
  } else {
    Serial.println("platform not empty at boot, keeping saved zero");
  }

  setupHeightSensor();
  rebuildHeightModel();  // the Sharp limits / piecewise model depend on the detected sensor
  setupBle();
  enterState(STATE_EMPTY);
  printStatus();
  Serial.println("ready (type i for status)");
}

void loop() {
  pollSerial();
  updateLeds();

  static bool loggedSubscribed = false;
  if (weightScaleSubscribed != loggedSubscribed) {
    loggedSubscribed = weightScaleSubscribed;
    monitorPrintf("BLE: weight scale indications %s\n", loggedSubscribed ? "on" : "off");
  }
  if (monitorCommand != 0) {
    char command = monitorCommand;
    monitorCommand = 0;
    if (command == 'i') printStatus();
    else printModels();
  }

  if (tareRequested) {
    tareRequested = false;
    // Refuse while someone stands on the platform (would zero their weight).
    uint8_t result = CAL_ERR_NOT_EMPTY;
    if (state == STATE_EMPTY) {
      result = calTare();
      Serial.println(result == CAL_OK ? "tare ok (BLE)" : "tare failed (BLE)");
    } else {
      Serial.println("tare refused: platform not empty");
    }
    finishCalibration(CMD_TARE, result);
  }
  if (pendingCalOp != 0) {
    portENTER_CRITICAL(&calCmdMux);
    uint8_t op = pendingCalOp;
    float arg = pendingCalArg;
    bool force = pendingTareForce;
    portEXIT_CRITICAL(&calCmdMux);
    runCalibration(op, arg, force);
    portENTER_CRITICAL(&calCmdMux);
    pendingCalOp = 0;  // accept the next command only after this one finished
    portEXIT_CRITICAL(&calCmdMux);
  }
  if (calRejectedBusy) {
    calRejectedBusy = false;
    finishCalibration(lastCalOp, CAL_ERR_BUSY);
  }
  if (startRequested) {
    startRequested = false;
    resetFilters();
    if (state != STATE_EMPTY) enterState(STATE_MEASURING);
  }
  if (clientJustConnected) {
    clientJustConnected = false;
    lastHoldNotifyMs = 0;  // resend a held result to a phone that just connected
  }

  float distance = readDistanceCm();
  if (!isnan(distance)) {
    lastDistanceCm = distance;
    lastDistanceMs = millis();
    distancePending = true;
  }
  updateStatus();
  float sample = readWeightKg();

  if (isnan(sample)) {
    if (millis() - lastWeightReadyMs > HX711_TIMEOUT_MS && state != STATE_EMPTY) {
      Serial.println("HX711 timeout");
      resetFilters();
      enterState(STATE_EMPTY);
    }
    delay(5);
    return;
  }

  float weight = pushMedian(sample);
  lastWeightKg = weight;
  // The distance sensor and the HX711 become ready at different moments; a
  // distance read in an iteration without a weight sample is kept instead of
  // dropped (dropping it starved the height window, so hold had no height).
  bool distanceFresh = lastDistanceMs != 0 && millis() - lastDistanceMs < DISTANCE_FRESH_MS;
  float height = distanceFresh ? distanceToHeightCm(lastDistanceCm) : NAN;
  bool newHeight = distancePending;
  distancePending = false;

  switch (state) {
    case STATE_EMPTY:
      if (weight > PERSON_KG) {
        resetFilters();
        enterState(STATE_MEASURING);
      }
      break;

    case STATE_MEASURING:
      {
        if (weight < EMPTY_KG) {
          resetFilters();
          enterState(STATE_EMPTY);
          break;
        }
        pushWindow(weightWindow, WEIGHT_WINDOW, weightCount, weight);
        if (newHeight && !isnan(height) && height >= HEIGHT_MIN_CM && height <= HEIGHT_MAX_CM) {
          pushWindow(heightWindow, HEIGHT_WINDOW, heightCount, height);
        }

        bool weightStable = weight >= WEIGHT_MIN_KG && weight <= WEIGHT_MAX_KG && windowStable(weightWindow, WEIGHT_WINDOW, weightCount, WEIGHT_STABLE_TOL_KG);
        bool heightStable = windowStable(heightWindow, HEIGHT_WINDOW, heightCount, HEIGHT_STABLE_TOL_CM);
        bool heightPending = heightSource != HEIGHT_NONE && millis() - stateSinceMs < HEIGHT_TIMEOUT_MS;

        if (weightStable && (heightStable || !heightPending)) {
          enterState(STATE_HOLD);
          holdRefineSinceMs = millis();
          holdRefining = true;
          holdModeStart(weightWindow, weightCount);
          for (int i = 0; i < weightCount; i++) holdModeAdd(weightWindow[i]);
          heldWeightKg = holdModeValue(windowAverage(weightWindow, weightCount));
          heldHeightCm = heightStable ? windowMode(heightWindow, heightCount, HEIGHT_MODE_STEP_CM) : NAN;
          holdRestartHeightCm = heldHeightCm;
          monitorPrintf("hold: %.2f kg, " LENGTH_PREFIX "=%.1f cm\n", heldWeightKg, heldHeightCm);
          // Not flagged stable until the refine period ends (see STATE_HOLD).
          notifyMeasurement(heldWeightKg, heldHeightCm, false);
          lastHoldNotifyMs = millis();
        } else if (millis() - lastMeasuringNotifyMs >= MEASURING_NOTIFY_MS) {
          lastMeasuringNotifyMs = millis();
          notifyMeasurement(weight, height, false);
        }
        break;
      }

    case STATE_HOLD:
      {
      if (weight < EMPTY_KG) {
        resetFilters();
        enterState(STATE_EMPTY);
        break;
      }
      // A full but unsteady height window = the head board is moving: wait for it
      // (until HOLD_MAX_MS) instead of freezing the old height. Not when the
      // sensor stopped reading: the window then only holds old samples.
      bool heightSettled = !distanceFresh || heightCount < HEIGHT_WINDOW || windowStable(heightWindow, HEIGHT_WINDOW, heightCount, HEIGHT_STABLE_TOL_CM);
      if (holdRefining && ((heightSettled && millis() - holdRefineSinceMs >= HOLD_REFINE_MS) || millis() - stateSinceMs >= HOLD_MAX_MS)) {
        holdRefining = false;
        monitorPrintf("hold final: %.2f kg (%u samples), " LENGTH_PREFIX "=%.1f cm\n", heldWeightKg,
                      holdWeightSamples, heldHeightCm);
        lastHoldNotifyMs = 0;  // send the final result now
      }
      if (holdRefining) {
        // The repeat below sends the current mode at most 1x/s.
        if (fabsf(weight - heldWeightKg) <= HOLD_REFINE_MAX_KG) {
          holdModeAdd(weight);
          heldWeightKg = holdModeValue(heldWeightKg);
        }
        if (newHeight && !isnan(height) && height >= HEIGHT_MIN_CM && height <= HEIGHT_MAX_CM) {
          pushWindow(heightWindow, HEIGHT_WINDOW, heightCount, height);
        }
        if (windowStable(heightWindow, HEIGHT_WINDOW, heightCount, HEIGHT_STABLE_TOL_CM)) {
          float mode = windowMode(heightWindow, heightCount, HEIGHT_MODE_STEP_CM);
          if (isnan(heldHeightCm) || fabsf(mode - heldHeightCm) > HOLD_REFINE_CM) heldHeightCm = mode;
          if (isnan(holdRestartHeightCm) || fabsf(heldHeightCm - holdRestartHeightCm) > HOLD_RESTART_CM) {
            holdRestartHeightCm = heldHeightCm;
            holdRefineSinceMs = millis();
            monitorPrintf("hold update: %.2f kg, " LENGTH_PREFIX "=%.1f cm\n", heldWeightKg, heldHeightCm);
            lastHoldNotifyMs = 0;  // send the new height now
          }
        }
      }
      if (lastHoldNotifyMs == 0 || millis() - lastHoldNotifyMs >= HOLD_REPEAT_MS) {
        // Repeat the held result at most 1x/s (protocol section 7), so a phone
        // that connected or subscribed late still receives it. It is flagged
        // stable only once frozen, so an app saving on the first stable frame
        // gets the final value, which never changes after that.
        notifyMeasurement(heldWeightKg, heldHeightCm, !holdRefining);
        lastHoldNotifyMs = millis();
      }
      if (!holdRefining) sendWeightScaleResult();
      break;
      }
  }

  static unsigned long lastLog = 0;
  if (millis() - lastLog > 1000) {
    lastLog = millis();
#if DISTANCE_OUTPUT
    monitorPrintf("kg=%.2f d=%.1f adc=%ld\n", weight, height, lastWeightRaw);
#else
    monitorPrintf("kg=%.2f d=%.1f h=%.1f adc=%ld\n", weight, distanceFresh ? lastDistanceCm : NAN, height, lastWeightRaw);
#endif
  }
}