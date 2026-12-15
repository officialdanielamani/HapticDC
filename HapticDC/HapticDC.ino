/*
 * HapticDC — Xbox haptic motor control + PZEM-017 data logger
 * ESP32-S3 N16R8 (GOOUUU ESP32-S3-CAM board, camera unused) — v2, RTOS rewrite
 * =========================================================================
 * Rewrite of XboxHapticLogger (ESP32 WROOM). What changed and why:
 *
 *  - BOOT MODES — the radio does ONE job at a time (as in the WROOM version):
 *
 *        Power on ──► BLUETOOTH MODE: scan for the Xbox pad (up to 60 s)
 *                        │ found → stay in Bluetooth mode (no WiFi, no web server;
 *                        │         the pad auto-reconnects if the link drops)
 *                        │ not found in 60 s → set NVS flag, restart
 *                        ▼
 *                     WIFI CHAIN: SSID-1 → SSID-2 (whenever one is enabled)
 *                        │ joined → STA MODE: same web UI at the LAN IP (password protected),
 *                        │          + optional outbound file relay to your server; Bluetooth off
 *                        │ nothing available → AP MODE: softAP + web UI (no Bluetooth)
 *                        │   BOOT button 2 s (non-AP modes) → AP MODE
 *                        │   AP web "Reboot" button / power cycle
 *                        ▼
 *                     plain restart → Bluetooth search again
 *
 *    The flag is cleared as soon as it is read, so ANY reboot starts with the
 *    Bluetooth search. PZEM, RTC, SD/flash logging and motor caps work in both.
 *  - Web UI is driven over a WebSocket (/ws). The old UI opened a new HTTP
 *    request per slider tick on a single-threaded blocking WebServer that was
 *    also busy with SPIFFS + PZEM — that was the "bit of delay". Now motor
 *    commands are ~10-byte frames on a persistent socket, handled by the
 *    async TCP task, applied by the control task within ≤5 ms.
 *    Sensor data is PUSHED to the page at 5 Hz instead of polled every 2 s.
 *  - FreeRTOS tasks (see section 10):
 *        loop()        core 1, prio 4  arbiter + motors + rumble request
 *        xboxTask      core 0, prio 3  BLE scan/connect/notify/rumble (XboxBle.h)
 *        pzemTask      core 0, prio 3  Modbus RTU poll, blocking, 10 Hz
 *        loggerTask    core 0, prio 2  SD / flash storage + CSV recording
 *        telemetryTask core 0, prio 2  5 Hz WebSocket push
 *        (AsyncTCP + WiFi stack run on their own tasks)
 *    SD/flash I/O can stall for 100+ ms; it can no longer delay motor output.
 *  - Storage: microSD (SD_MMC, 1-bit) is used whenever a card is detected,
 *    otherwise the internal-flash LittleFS partition. Card is (re)detected at
 *    runtime — insert it any time between recordings.
 *  - 16 MB flash: custom partitions.csv (2×3 MB app slots + 9.9 MB LittleFS).
 *    PSRAM (8 MB, OPI) holds the CSV write buffer.
 *  - Time: DS3231 is read once at boot (phase-locked to its second tick) and
 *    loaded into the ESP32 system clock; CSV timestamps use gettimeofday(), so
 *    no I2C traffic per row and milliseconds are real. Re-synced hourly while idle.
 *
 * PIN MAP  (every pin below is digital-only use → unaffected by WiFi/BT;
 *           ADC2 is irrelevant because analogRead() is never used)
 * ----------------------------------------------------------------------
 *   DS3231 RTC (I2C)    SDA=GPIO1  SCL=GPIO2   (the board's QWIIC header)
 *   PZEM-017 RS485      UART1  RX=GPIO5 ◄── converter TXD
 *                              TX=GPIO4 ──► converter RXD   (9600 8N2)
 *   MDDS30 (Motor 1)    GPIO21 → AN1 (PWM, locked anti-phase; left terminal block)
 *   MDDRC10 (Motor 2)   GPIO47 → RC1
 *   MDDRC10 (Motor 3)   GPIO14 → RC2
 *   microSD (on board)  CLK=39 CMD=38 D0=40, SD_MMC 1-bit — fixed by the PCB
 *   Status NeoPixel     GPIO48 (on board)
 *   Serial monitor      UART0 GPIO43/44 via the CH343 USB port (115200)
 *
 *   Deliberately NOT used: GPIO0/3/45/46 (strapping), 19/20 (native USB),
 *   26-32 (flash), 35-37 (octal PSRAM), 38-40 (SD card), 43/44 (UART0).
 *   GPIO4-18 (except 14) are the camera pins. Motors use 21/47/14, which a
 *   fitted camera never touches. PZEM on 4/5 shares the camera's SCCB lines
 *   (harmless: UART idles high, same as the I2C pull-ups).
 *   Free spare headers: GPIO41, 42.
 *
 * CONTROLS
 * ----------------------------------------------------------------------
 *   Bluetooth mode: right stick (dominant axis) → M2 / M3,  Y = M1 fwd, X = M1 rev,
 *                A = start rec, B = stop rec, LB = pause/resume rec.
 *   WiFi mode:   X/Y buttons (M1), two sliders (M2, M3), spring back to 0;
 *                Start/Pause/Stop buttons for recording.
 *   Failsafes:   web input older than 300 ms (tab closed, WiFi drop, phone
 *                locked) → 0.  Pad link loss (2 s BLE timeout) → 0.  Boot → 0.
 *   Max motor power caps (per motor) apply to BOTH paths at one choke point.
 *
 * LIBRARIES / BOARD (see README.md for the full walkthrough)
 *   Board package  Espressif "esp32" core 3.x, board "ESP32S3 Dev Module"
 *   Library        NimBLE-Arduino >= 2.0 (h2zero)   — Xbox pad is driven directly, no Bluepad32
 *   Library        RTClib (Adafruit)
 *   Library        ESP Async WebServer + Async TCP  (mathieucarbou or ESP32Async fork)
 *   Arduino IDE    Flash 16MB, PSRAM "OPI PSRAM", Partition "Custom"
 *                  (partitions.csv beside this file), USB CDC On Boot: Disabled
 * =========================================================================
 */

// ==========================================================================
// 1. INCLUDES
// ==========================================================================
#include <Arduino.h>
#include <stdarg.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ESPAsyncWebServer.h>
#include <SD_MMC.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <nvs.h>
#include <ESPmDNS.h>
#include <Wire.h>
#include <RTClib.h>
#include "XboxBle.h"
#include <sys/time.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>

// ==========================================================================
// 2. USER CONFIGURATION
// ==========================================================================

// ---- WiFi access point -----------------------------------------------------
const char* AP_SSID    = "XboxHapticLogger";
const char* AP_PASS    = "haptic1234";      // min 8 chars
const uint8_t AP_CHANNEL  = 6;              // fixed channel: no scan/roam hiccups
const uint8_t AP_MAX_CONN = 4;

// ---- Pins (see header) -----------------------------------------------------
#define I2C_SDA_PIN      1
#define I2C_SCL_PIN      2
#define PZEM_RX_PIN      5      // ← RS485 converter TXD
#define PZEM_TX_PIN      4      // → RS485 converter RXD
#define MDDS30_RC1_PIN   21     // not a camera pin (6/7/15 are OV2640 VSYNC/HREF/XCLK)
#define RC_M2_PIN        47
#define RC_M3_PIN        14
#define SD_CLK_PIN       39
#define SD_CMD_PIN       38
#define SD_D0_PIN        40
#define STATUS_LED_PIN   48

// ---- PZEM-017 --------------------------------------------------------------
// Auto-flow-control RS485 converter (no DE/RE pin). Default shunt range of the
// PZEM-017 is 100 A, which matches the 100 A shunt — nothing to configure.
#define PZEM_ADDR        0x01
const uint32_t PZEM_POLL_MS    = 100;      // 10 Hz (a transaction takes ~35 ms)
const uint32_t PZEM_TIMEOUT_MS = 120;
const int      PZEM_FAIL_LIMIT = 4;
const float    PZEM_RANGE_A    = 100.0f;   // shunt rating
const float    PZEM_RANGE_W    = 30000.0f;

// ---- RC servo outputs (LEDC) -----------------------------------------------
const int RC_FREQ_HZ  = 50;
const int RC_RES_BITS = 16;
const int RC_STOP_US  = 1500;
const int RC_MIN_US   = 1000;
const int RC_MAX_US   = 2000;
const int STICK_DEADZONE = 60;               // of ±512

// ---- Timing ----------------------------------------------------------------
const uint32_t WEB_MOTOR_TIMEOUT_MS   = 300; // page sends every 40 ms while held
const uint32_t RUMBLE_UPDATE_MS       = 100;
const uint32_t BT_SEARCH_TIMEOUT_MS   = 60000;   // no pad within this → WiFi mode
const uint32_t TELEMETRY_MS           = 200;

// ---- Network (WiFi client + remote file access) ------------------------------
#define BOOT_BTN_PIN                0             // board BOOT button (strapping pin: press only AFTER boot)
const uint32_t BOOT_BTN_HOLD_MS      = 2000;      // hold → restart into AP / settings mode
const uint32_t BOOT_BTN_RESET_MS     = 10000;     // hold this long → also reset the web password to the default
const uint32_t WIFI_CONNECT_TIMEOUT_MS = 15000;   // per SSID (same window the Test button uses)
const uint32_t STA_LOST_RESTART_MS   = 180000;    // WiFi gone this long → re-run the boot chain
// TLS to your server. Leave empty = encrypted but the server certificate is NOT verified
// (a man-in-the-middle could read the token). To verify, paste the ROOT CA PEM of your
// server's certificate chain here (see README, "Remote file access").
static const char RELAY_CA_PEM[] = "";

// ---- Recording -------------------------------------------------------------
const float    REC_INTERVAL_MIN_S = 0.2f;
const float    REC_INTERVAL_MAX_S = 60.0f;
const uint64_t MIN_FREE_BYTES     = 256ULL * 1024;   // refuse to start below
const uint32_t LOG_FLUSH_MS       = 1000;            // max data-at-risk on power loss
const uint32_t SD_RETRY_MS        = 4000;
// Autosave: every AUTOSAVE_MS the open CSV is closed and re-opened (append) so the
// file's size/directory entry is committed to the card — a power cut then loses
// at most the last second of rows AND leaves a valid, listed file. 0 = disabled.
#define AUTOSAVE_ENABLED 1                           // feature flag
const uint32_t AUTOSAVE_MS        = 30000;
// Hold pad button B this long (Bluetooth mode only) → stop recording + motors, rumble, reboot.
const uint32_t PAD_REBOOT_HOLD_MS = 10000;
const size_t   LOG_BUF_BYTES      = 32 * 1024;       // PSRAM if available

// ---- Task priorities / cores ----------------------------------------------
const int CONTROL_PRIO = 4;                  // loop() itself
const int PZEM_PRIO = 3, LOGGER_PRIO = 2, TELEM_PRIO = 2;

// ==========================================================================
// 3. TYPES
// ==========================================================================
struct HapticCfg { float minVib, maxVib, minA, maxA, minW, maxW; uint8_t src; };
struct RecordCfg { uint8_t mode; float intervalS, dV, dA, dW; };
// Auto-record (Bluetooth mode): start when A >= startA, stop after A <= stopA for stopS seconds; preS seconds of history are kept.
struct AutoRecCfg { uint8_t en; float startA, stopA, stopS, preS; };
struct MotorCapCfg { float m1, m2, m3; };
struct Pz { float v, a, p, e; bool online, have; uint32_t seq; };
// WiFi client + remote-file settings (NVS "net"). Defined up here, ahead of every function, because the
// Arduino IDE auto-generates function prototypes that need the type to exist already.
struct NetCfg {
  char    ssid[2][33];
  char    key[2][65];
  uint8_t en[2];
  char    dev[24];                 // label shown on the server page
  char    server[96];              // https://files.example.com
  char    token[72];               // per-device bearer token
  uint8_t relay;                   // remote file access on/off
};
struct Cmd { int8_t m1; int16_t m2, m3; };   // m1: -1/0/+1, m2/m3: -100..100 %

enum FbPattern { FB_NONE, FB_REC_START_OK, FB_REC_START_ERR, FB_REC_STOP_OK, FB_REC_STOP_ERR };
enum RecAction : uint8_t { REC_START, REC_PAUSE, REC_RESUME, REC_STOP, REC_TOGGLE_PAUSE };
enum { ST_SD = 0, ST_FLASH = 1 };

struct RecReq { RecAction act; bool fromPad; uint32_t id; };

// ==========================================================================
// 4. GLOBAL STATE
// ==========================================================================
static portMUX_TYPE gMux = portMUX_INITIALIZER_UNLOCKED;   // guards small structs below

Preferences prefs;
AsyncWebServer server(80);
AsyncWebSocket ws("/ws");
RTC_DS3231 rtc;
SemaphoreHandle_t i2cMtx = nullptr;

bool rtcAvailable = false, rtcLostPower = false;

// Persistent config (copy under gMux)
HapticCfg   hapticCfg = { 20.0f, 100.0f, 5.0f, 15.0f, 30.0f, 120.0f, 0 };
RecordCfg   recordCfg = { 0, 1.0f, 0.5f, 0.10f, 1.0f };
AutoRecCfg  autoCfg   = { 0, 0.5f, 0.5f, 30.0f, 5.0f };
MotorCapCfg motorCap  = { 98.0f, 95.0f, 95.0f };

// Live PZEM snapshot
static Pz pz = {0, 0, 0, 0, false, false, 0};

// Controller
XboxBle xbox;                                    // BLE driver (own task)

// Web command (written by async task, read by loop())
static Cmd      webCmd = {0, 0, 0};
static uint32_t webCmdStampMs = 0;

// Live outputs (written by loop(), read everywhere)
static volatile float livePct[3] = {0, 0, 0};   // applied M1..M3 %
static volatile float rumblePct  = 0.0f;
static volatile bool  ctlConnected = false;
static volatile bool  ctlOwns      = false;     // controller currently owns motors
int pulseUs[3] = {RC_STOP_US, RC_STOP_US, RC_STOP_US};

// Feedback pattern engine (loop() only) + request from logger task
FbPattern fbPattern = FB_NONE;
uint32_t fbStartMs = 0, fbLastStep = 0; int fbStep = 0;
static volatile uint8_t pendingFb = FB_NONE;

// Storage
static volatile bool sdMounted = false, flashMounted = false;
static volatile uint64_t storUsed[2] = {0, 0}, storTotal[2] = {0, 0};

// Recording status (logger task owns; others read)
static volatile uint8_t recState = 0;           // 0 idle, 1 recording, 2 paused
static volatile int     recStore = -1;          // which store the open file is on
static char recFileName[40] = "";
static char recErr[64]      = "";
static QueueHandle_t     recQ = nullptr;
static SemaphoreHandle_t recReqMtx = nullptr, recDone = nullptr;
static volatile uint32_t recReplyId = 0;
static volatile bool     recReplyOk = false;
static uint32_t          recNextId = 1;

uint32_t rebootAtMs = 0;
volatile bool rebootToWifi = false;              // web "Reboot & join WiFi": skip the 60 s pad search

// Operating mode (decided once at boot, see header)
// MODE_WIFI = access-point mode (web UI, control, settings); MODE_STA = joined your WiFi (file relay only)
enum { MODE_BLUETOOTH = 0, MODE_WIFI = 1, MODE_STA = 2 };
enum { BOOT_BT = 0, BOOT_CHAIN = 1, BOOT_AP = 2 };     // NVS boot flag (cleared on read)
static int      operatingMode = MODE_BLUETOOTH;
static bool     everConnected = false;           // once true, never falls back to WiFi
static uint32_t btSearchStart = 0;

#include "webpage_gz.h"   // generated from webpage.h by tools/make_webpage_gz.py (re-run after editing the page)

// ==========================================================================
// 5. SMALL HELPERS
// ==========================================================================
static Pz pzGet()               { portENTER_CRITICAL(&gMux); Pz c = pz; portEXIT_CRITICAL(&gMux); return c; }
static HapticCfg getHaptic()    { portENTER_CRITICAL(&gMux); HapticCfg c = hapticCfg; portEXIT_CRITICAL(&gMux); return c; }
static RecordCfg getRecordCfg() { portENTER_CRITICAL(&gMux); RecordCfg c = recordCfg; portEXIT_CRITICAL(&gMux); return c; }
static AutoRecCfg getAuto()    { portENTER_CRITICAL(&gMux); AutoRecCfg c = autoCfg; portEXIT_CRITICAL(&gMux); return c; }
static MotorCapCfg getCap()     { portENTER_CRITICAL(&gMux); MotorCapCfg c = motorCap; portEXIT_CRITICAL(&gMux); return c; }

static void setRecErr(const char* s) {
  portENTER_CRITICAL(&gMux); strlcpy(recErr, s, sizeof(recErr)); portEXIT_CRITICAL(&gMux);
}

static fs::FS& storeFS(int s) { return s == ST_SD ? (fs::FS&)SD_MMC : (fs::FS&)LittleFS; }

// ==========================================================================
// 6. PERSISTENT CONFIG (NVS) — same keys as the old firmware
// ==========================================================================
void loadConfig() {
  prefs.begin("cfg", true);
  hapticCfg.minVib = prefs.getFloat("vmin", hapticCfg.minVib);
  hapticCfg.maxVib = prefs.getFloat("vmax", hapticCfg.maxVib);
  hapticCfg.minA   = prefs.getFloat("amin", hapticCfg.minA);
  hapticCfg.maxA   = prefs.getFloat("amax", hapticCfg.maxA);
  hapticCfg.minW   = prefs.getFloat("wmin", hapticCfg.minW);
  hapticCfg.maxW   = prefs.getFloat("wmax", hapticCfg.maxW);
  hapticCfg.src    = prefs.getUChar("hsrc", hapticCfg.src);
  recordCfg.mode      = prefs.getUChar("rmode", recordCfg.mode);
  recordCfg.intervalS = prefs.getFloat("rint", recordCfg.intervalS);
  recordCfg.dV        = prefs.getFloat("rdv",  recordCfg.dV);
  recordCfg.dA        = prefs.getFloat("rda",  recordCfg.dA);
  recordCfg.dW        = prefs.getFloat("rdw",  recordCfg.dW);
  autoCfg.en     = prefs.getUChar("aren", autoCfg.en);
  autoCfg.startA = prefs.getFloat("arsa", autoCfg.startA);
  autoCfg.stopA  = prefs.getFloat("arso", autoCfg.stopA);
  autoCfg.stopS  = prefs.getFloat("arst", autoCfg.stopS);
  autoCfg.preS   = prefs.getFloat("arpre", autoCfg.preS);
  motorCap.m1 = prefs.getFloat("capm1", motorCap.m1);
  motorCap.m2 = prefs.getFloat("capm2", motorCap.m2);
  motorCap.m3 = prefs.getFloat("capm3", motorCap.m3);
  prefs.end();
  Serial.printf("CFG: vib %.0f-%.0f%% A %.2f-%.2f W %.1f-%.1f src=%s | rec %s %.1fs | cap %.0f/%.0f/%.0f%%\n",
    hapticCfg.minVib, hapticCfg.maxVib, hapticCfg.minA, hapticCfg.maxA, hapticCfg.minW,
    hapticCfg.maxW, hapticCfg.src ? "W" : "A", recordCfg.mode ? "change" : "interval",
    recordCfg.intervalS, motorCap.m1, motorCap.m2, motorCap.m3);
}

void saveHapticCfg() {
  HapticCfg c = getHaptic();
  prefs.begin("cfg", false);
  prefs.putFloat("vmin", c.minVib); prefs.putFloat("vmax", c.maxVib);
  prefs.putFloat("amin", c.minA);   prefs.putFloat("amax", c.maxA);
  prefs.putFloat("wmin", c.minW);   prefs.putFloat("wmax", c.maxW);
  prefs.putUChar("hsrc", c.src);
  prefs.end();
}
void saveRecordCfg() {
  RecordCfg c = getRecordCfg();
  prefs.begin("cfg", false);
  prefs.putUChar("rmode", c.mode); prefs.putFloat("rint", c.intervalS);
  prefs.putFloat("rdv", c.dV); prefs.putFloat("rda", c.dA); prefs.putFloat("rdw", c.dW);
  prefs.end();
}
void saveAutoCfg() {
  AutoRecCfg c = getAuto();
  prefs.begin("cfg", false);
  prefs.putUChar("aren", c.en); prefs.putFloat("arsa", c.startA); prefs.putFloat("arso", c.stopA);
  prefs.putFloat("arst", c.stopS); prefs.putFloat("arpre", c.preS);
  prefs.end();
}
// Validate + store auto-record settings; returns an error text or nullptr.
static const char* setAutoCfg(int en, float sa, float so, float st, float pre) {
  if (en != 0 && en != 1) return "Enable must be 0 or 1";
  if (!(sa >= 0.01f && sa <= 100.0f) || !(so >= 0.0f && so <= 100.0f)) return "Start/stop ampere must be 0.01-100 A";
  if (!(st >= 1.0f && st <= 3600.0f)) return "Stop delay must be 1-3600 s";
  if (!(pre >= 0.0f && pre <= 10.0f)) return "Pre-record must be 0-10 s";
  portENTER_CRITICAL(&gMux); autoCfg = { (uint8_t)en, sa, so, st, pre }; portEXIT_CRITICAL(&gMux);
  saveAutoCfg();
  return nullptr;
}
void saveMotorCap() {
  MotorCapCfg c = getCap();
  prefs.begin("cfg", false);
  prefs.putFloat("capm1", c.m1); prefs.putFloat("capm2", c.m2); prefs.putFloat("capm3", c.m3);
  prefs.end();
}

// ==========================================================================
// 7. TIME — DS3231 → system clock
// ==========================================================================
// The RTC stores LOCAL wall-clock time (the browser sends it already shifted).
// The ESP32 TZ is UTC, so gmtime_r() of the system clock returns that wall time.

static void setSystemEpoch(uint32_t e) {
  struct timeval tv = { (time_t)e, 0 };
  settimeofday(&tv, nullptr);
}

// Wait for the DS3231's next second tick so the system clock's millisecond
// phase matches the RTC's seconds (≤ ~1 s, boot / hourly idle resync only).
static bool syncSystemFromRtc() {
  if (!rtcAvailable) return false;
  if (i2cMtx) xSemaphoreTake(i2cMtx, portMAX_DELAY);
  DateTime a = rtc.now(), b = a;
  uint32_t t0 = millis();
  while (millis() - t0 < 1100) {
    b = rtc.now();
    if (b.second() != a.second()) break;
    vTaskDelay(pdMS_TO_TICKS(2));
  }
  if (i2cMtx) xSemaphoreGive(i2cMtx);
  setSystemEpoch(b.unixtime());
  return true;
}

bool initRTC() {
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  Wire.setClock(400000);
  if (!rtc.begin(&Wire)) { Serial.println("RTC: DS3231 NOT found on I2C!"); return false; }
  rtcAvailable = true;
  rtcLostPower = rtc.lostPower();
  if (rtcLostPower) Serial.println("RTC: lost power — time invalid until synced from the web page.");
  syncSystemFromRtc();
  Serial.println("RTC: DS3231 ready, system clock set.");
  return true;
}

static void nowParts(struct tm& tm, int& ms) {
  struct timeval tv; gettimeofday(&tv, nullptr);
  time_t s = tv.tv_sec; gmtime_r(&s, &tm); ms = tv.tv_usec / 1000;
}
static void fileStamp(char* out, size_t n) {
  struct tm t; int ms; nowParts(t, ms);
  snprintf(out, n, "%04d%02d%02d-%02d%02d%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
}
static void displayStamp(char* out, size_t n) {
  if (!rtcAvailable) { strlcpy(out, "RTC not found", n); return; }
  struct tm t; int ms; nowParts(t, ms);
  snprintf(out, n, "%04d-%02d-%02d %02d:%02d:%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
}

// ==========================================================================
// 8. MOTOR DRIVERS (LEDC RC pulses) — requires arduino-esp32 core 3.x
// ==========================================================================
void rcWriteUs(int pin, int us) {
  us = constrain(us, RC_MIN_US, RC_MAX_US);
  uint32_t duty = (uint32_t)((uint64_t)us * ((1UL << RC_RES_BITS) - 1) / 20000UL);
  ledcWrite(pin, duty);
}
static const int MOTOR_PIN[3] = { MDDS30_RC1_PIN, RC_M2_PIN, RC_M3_PIN };

float pulseToPct(int us) { return (us - RC_STOP_US) * 100.0f / (RC_MAX_US - RC_STOP_US); }

// Scales a pulse toward STOP by capPct. Single choke point for BT + web.
int applyMotorCap(int us, float capPct) {
  capPct = constrain(capPct, 0.0f, 100.0f);
  return RC_STOP_US + (int)lroundf((us - RC_STOP_US) * (capPct / 100.0f));
}

// The MDDS30 latches an input error if no valid stop pulse is present when it
// powers up — call this first thing in setup(). If its ERR LED blinks: set the
// DIP switches to RC + INDEPENDENT mode (see the old sketch notes), reset it,
// and power the ESP32 before the driver.
// M1 (MDDS30) uses PWM mode, locked anti-phase: 50% duty = stop, 0% = full
// reverse, 100% = full forward (20 kHz). DIP 10100011. M2/M3 stay RC pulses.
const int M1_PWM_HZ = 20000, M1_PWM_BITS = 10;
static void m1WritePwm(int us) {             // us in the same 1000..2000 units as the other motors
  us = constrain(us, RC_MIN_US, RC_MAX_US);
  ledcWrite(MOTOR_PIN[0], (uint32_t)((uint64_t)(us - RC_MIN_US) * ((1UL << M1_PWM_BITS) - 1) / (RC_MAX_US - RC_MIN_US)));
}
void motorsInit() {
  ledcAttach(MOTOR_PIN[0], M1_PWM_HZ, M1_PWM_BITS); m1WritePwm(RC_STOP_US);
  for (int i = 1; i < 3; i++) { ledcAttach(MOTOR_PIN[i], RC_FREQ_HZ, RC_RES_BITS); rcWriteUs(MOTOR_PIN[i], RC_STOP_US); }
}

static void writeMotor(int i, int us) {
  if (us == pulseUs[i]) return;
  pulseUs[i] = us;
  if (i == 0) m1WritePwm(us); else rcWriteUs(MOTOR_PIN[i], us);
  Serial.printf("MOTOR M%d (GPIO%d): %d (1500 = stop)\n", i + 1, MOTOR_PIN[i], us);
  livePct[i] = pulseToPct(us);
}

void stopAllMotors() { for (int i = 0; i < 3; i++) { pulseUs[i] = -1; writeMotor(i, RC_STOP_US); } }

// ==========================================================================
// 9. PZEM-017 — Modbus RTU (task-based, blocking)
// ==========================================================================
// Read Input Registers 0x04 @0x0000 ×8: V×0.01, A×0.01, P×0.1 (32-bit lo/hi),
// E×1 Wh (32-bit lo/hi).

uint16_t modbusCRC(const uint8_t* d, int n) {
  uint16_t crc = 0xFFFF;
  for (int i = 0; i < n; i++) { crc ^= d[i]; for (int b = 0; b < 8; b++) crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : crc >> 1; }
  return crc;
}

static bool pzemReadOnce(Pz& out) {
  uint8_t f[8] = { PZEM_ADDR, 0x04, 0x00, 0x00, 0x00, 0x08, 0, 0 };
  uint16_t c = modbusCRC(f, 6); f[6] = c & 0xFF; f[7] = c >> 8;
  while (Serial1.available()) Serial1.read();
  Serial1.write(f, 8);
  Serial1.flush();

  uint8_t rx[32]; int n = 0;
  uint32_t t0 = millis();
  while (n < 21 && millis() - t0 < PZEM_TIMEOUT_MS) {
    while (Serial1.available() && n < (int)sizeof(rx)) rx[n++] = Serial1.read();
    if (n < 21) vTaskDelay(1);                       // yield, never busy-wait
  }
  if (n < 21) return false;
  if (rx[0] != PZEM_ADDR || rx[1] != 0x04 || rx[2] != 0x10) return false;
  uint16_t crc = modbusCRC(rx, 19);
  if ((crc & 0xFF) != rx[19] || (crc >> 8) != rx[20]) return false;

  uint16_t r[8];
  for (int i = 0; i < 8; i++) r[i] = ((uint16_t)rx[3 + i * 2] << 8) | rx[4 + i * 2];
  out.v = r[0] * 0.01f;
  out.a = r[1] * 0.01f;
  out.p = (((uint32_t)r[3] << 16) | r[2]) * 0.1f;
  out.e = (float)(((uint32_t)r[5] << 16) | r[4]);
  if (out.v > 320 || out.a > PZEM_RANGE_A * 1.2f || out.p > PZEM_RANGE_W * 1.2f) return false;
  return true;
}

void pzemTaskFn(void*) {
  Serial1.begin(9600, SERIAL_8N2, PZEM_RX_PIN, PZEM_TX_PIN);   // PZEM-017 is 8N2
  Serial1.setRxBufferSize(256);
  int fails = 0;
  TickType_t last = xTaskGetTickCount();
  for (;;) {
    Pz n = {};
    if (pzemReadOnce(n)) {
      fails = 0;
      portENTER_CRITICAL(&gMux);
      pz.v = n.v; pz.a = n.a; pz.p = n.p; pz.e = n.e;
      pz.have = true; pz.online = true; pz.seq++;
      portEXIT_CRITICAL(&gMux);
    } else if (++fails >= PZEM_FAIL_LIMIT) {
      portENTER_CRITICAL(&gMux);
      if (pz.online) { pz.online = false; pz.v = pz.a = pz.p = 0; pz.seq++; }
      portEXIT_CRITICAL(&gMux);
    }
    vTaskDelayUntil(&last, pdMS_TO_TICKS(PZEM_POLL_MS));
  }
}

// ==========================================================================
// 10. HAPTIC MAPPING
// ==========================================================================
// source < min → 0 (silent); at min → minVib; ≥ max → maxVib; linear between.
float hapticPct(const Pz& s, const HapticCfg& h) {
  if (!s.online) return 0.0f;
  float val = h.src ? s.p : s.a, lo = h.src ? h.minW : h.minA, hi = h.src ? h.maxW : h.maxA;
  if (hi <= lo || val < lo) return 0.0f;
  if (val >= hi) return h.maxVib;
  return h.minVib + (val - lo) / (hi - lo) * (h.maxVib - h.minVib);
}
uint8_t pctToMotor(float pct) {
  if (pct <= 0.0f) return 0;
  if (pct >= 100.0f) return 255;
  return (uint8_t)(pct * 2.55f + 0.5f);
}

// ==========================================================================
// 11. STORAGE + RECORDING (logger task owns everything in this section)
// ==========================================================================
static File     recFH;
static char*    wbuf = nullptr;
static size_t   wlen = 0, wcap = 0;
static uint32_t lastFlushMs = 0;
static char     recPath[48] = "";
static uint32_t lastAutosaveMs = 0;
static int64_t  nextDueUs = 0;
static Pz       lastLogged = {};
static bool     haveLogged = false;
static uint32_t lastSeqSeen = 0;
static uint32_t lastSpaceChk = 0;
struct PreRow { struct tm t; int ms; Pz s; float hp, m1, m2, m3; uint32_t atMs; };
#define PRE_N 128
static PreRow* preBuf = nullptr;                          // PSRAM ring, ~10 s at 10 Hz
static int     preHead = 0, preCount = 0;
static uint32_t preSeq = 0;
static bool    autoStarted = false;                       // current recording was started by auto-record
static bool    autoArmed = true;                          // after a stop, current must fall to the stop level before re-arming
static uint32_t autoLowSince = 0, autoRetryMs = 0;


static void refreshUsage() {
  if (flashMounted) { storUsed[ST_FLASH] = LittleFS.usedBytes(); storTotal[ST_FLASH] = LittleFS.totalBytes(); }
  if (sdMounted)    { storUsed[ST_SD] = SD_MMC.usedBytes();      storTotal[ST_SD] = SD_MMC.totalBytes(); }
}

static void unmountSd() {
  sdMounted = false; storUsed[ST_SD] = storTotal[ST_SD] = 0;
  SD_MMC.end();
  Serial.println("SD: unmounted.");
}

static bool tryMountSd() {
  SD_MMC.setPins(SD_CLK_PIN, SD_CMD_PIN, SD_D0_PIN);        // 1-bit bus
  if (!SD_MMC.begin("/sdcard", true) || SD_MMC.cardType() == CARD_NONE) { SD_MMC.end(); return false; }
  sdMounted = true;
  refreshUsage();
  Serial.printf("SD: mounted, %llu MB card.\n", SD_MMC.cardSize() / (1024ULL * 1024ULL));
  return true;
}

static void storageMaintain() {
  static uint32_t lastTry = 0, lastProbe = 0, lastUse = 0, lastFlashTry = 0;
  uint32_t now = millis();

  if (!flashMounted && now - lastFlashTry > 10000) {
    lastFlashTry = now;
    static bool formatted = false;
    flashMounted = LittleFS.begin(true);                    // formats automatically if the mount fails
    if (!flashMounted && !formatted) {                      // belt and braces: explicit format, once
      formatted = true;
      Serial.println("FLASH: mount failed (normal on the first boot after a partition-table change) — formatting, this takes a few seconds...");
      LittleFS.format();
      flashMounted = LittleFS.begin(true);
    }
    if (flashMounted) Serial.printf("FLASH: LittleFS mounted, %u KB total.\n", (unsigned)(LittleFS.totalBytes() / 1024));
    else Serial.println("FLASH: LittleFS mount FAILED — check Tools > Partition Scheme = Custom (partitions.csv in the sketch folder); logging will use the SD card only.");
  }
  if (!sdMounted) {
    if (now - lastTry >= SD_RETRY_MS) { lastTry = now; tryMountSd(); }
  } else if (recState == 0 && now - lastProbe >= 2000) {    // detect removal while idle
    lastProbe = now;
    File r = SD_MMC.open("/");
    if (!r || !r.isDirectory()) unmountSd();
    if (r) r.close();
  }
  if (now - lastUse >= 5000) { lastUse = now; refreshUsage(); }
}

static bool bufFlush() {
  if (!recFH) return false;
  bool ok = true;
  if (wlen) { ok = (recFH.write((const uint8_t*)wbuf, wlen) == wlen); wlen = 0; }
  if (ok) recFH.flush();
  lastFlushMs = millis();
  return ok;
}
static bool bufAppend(const char* s, size_t n) {
  if (wlen + n > wcap && !bufFlush()) return false;
  memcpy(wbuf + wlen, s, n); wlen += n; return true;
}

static void recClose() {
  if (recFH) { bufFlush(); recFH.close(); }
  wlen = 0; recState = 0;
  portENTER_CRITICAL(&gMux); recFileName[0] = 0; portEXIT_CRITICAL(&gMux);
  recStore = -1;
}

// Storage died or filled mid-recording
static void recAbort(const char* why, bool storageDead) {
  int s = recStore;
  if (recFH) recFH.close();
  wlen = 0; recState = 0;
  portENTER_CRITICAL(&gMux); recFileName[0] = 0; portEXIT_CRITICAL(&gMux);
  recStore = -1;
  setRecErr(why);
  pendingFb = FB_REC_STOP_ERR;
  Serial.printf("REC: aborted — %s\n", why);
  if (storageDead && s == ST_SD) unmountSd();
}

static bool recStart() {
  if (recState != 0)  { setRecErr("Already recording"); return false; }
  if (!rtcAvailable)  { setRecErr("RTC not found — cannot name the file"); return false; }
  int s = sdMounted ? ST_SD : (flashMounted ? ST_FLASH : -1);
  if (s < 0)          { setRecErr("No storage (SD card / flash) available"); return false; }
  refreshUsage();
  if (storTotal[s] - storUsed[s] < MIN_FREE_BYTES) { setRecErr("Storage is full"); return false; }

  fs::FS& fs = storeFS(s);
  char stamp[24]; fileStamp(stamp, sizeof(stamp));
  char path[48];
  snprintf(path, sizeof(path), "/%s.csv", stamp);
  for (int i = 1; fs.exists(path) && i < 100; i++) snprintf(path, sizeof(path), "/%s-%d.csv", stamp, i);

  strlcpy(recPath, path, sizeof(recPath));
  recFH = fs.open(path, FILE_WRITE);
  if (!recFH) {
    setRecErr(s == ST_SD ? "Cannot create file on SD card" : "Cannot create file on flash");
    if (s == ST_SD) unmountSd();
    return false;
  }
  wlen = 0;
  const char* hdr = "Time,Voltage(V),Current(A),Power(W),Haptic(%),M1(%),M2(%),M3(%)\n";
  bufAppend(hdr, strlen(hdr));
  if (!bufFlush()) { recFH.close(); setRecErr("Write failed"); if (s == ST_SD) unmountSd(); return false; }

  portENTER_CRITICAL(&gMux); strlcpy(recFileName, path + 1, sizeof(recFileName)); recErr[0] = 0; portEXIT_CRITICAL(&gMux);
  recStore = s; haveLogged = false; nextDueUs = 0; lastSeqSeen = pzGet().seq;
  lastSpaceChk = millis();
  lastAutosaveMs = millis();
  recState = 1;
  Serial.printf("REC: started → %s on %s\n", path, s == ST_SD ? "SD" : "FLASH");
  return true;
}

static bool recHandle(RecAction a) {
  switch (a) {
    case REC_START:  return recStart();
    case REC_PAUSE:  if (recState != 1) return false; bufFlush(); recState = 2; return true;
    case REC_RESUME: if (recState != 2) return false; nextDueUs = 0; recState = 1; return true;
    case REC_TOGGLE_PAUSE:
      if (recState == 1) { bufFlush(); recState = 2; return true; }
      if (recState == 2) { nextDueUs = 0; recState = 1; return true; }
      return false;
    case REC_STOP:
      if (recState == 0) { setRecErr("Not recording"); return false; }
      recClose(); autoStarted = false; autoArmed = false; preCount = 0; Serial.println("REC: stopped."); return true;
  }
  return false;
}

static bool writeRowAt(const struct tm& t, int ms, const Pz& s, float hp, float m1, float m2, float m3) {
  char line[112];
  int n = snprintf(line, sizeof(line), "%02d:%02d:%02d.%03d,%.2f,%.3f,%.1f,%.1f,%.1f,%.1f,%.1f\n",
    t.tm_hour, t.tm_min, t.tm_sec, ms, s.v, s.a, s.p, hp, m1, m2, m3);
  if (!bufAppend(line, n)) { recAbort("Write failed — storage removed?", true); return false; }
  lastLogged = s; haveLogged = true;
  return true;
}
static void writeRow(const Pz& s) {
  struct tm t; int ms; nowParts(t, ms);
  writeRowAt(t, ms, s, (float)rumblePct, (float)livePct[0], (float)livePct[1], (float)livePct[2]);
}

// ---- Auto-record (Bluetooth mode): rolling pre-record history + start/stop on current ----
static void preFeed(const Pz& s) {
  if (!preBuf) { preBuf = (PreRow*)ps_malloc(sizeof(PreRow) * PRE_N); if (!preBuf) return; }
  PreRow& r = preBuf[preHead];
  nowParts(r.t, r.ms); r.s = s; r.hp = (float)rumblePct; r.m1 = livePct[0]; r.m2 = livePct[1]; r.m3 = livePct[2]; r.atMs = millis();
  preHead = (preHead + 1) % PRE_N; if (preCount < PRE_N) preCount++;
}
// Write the last preS seconds (before the newest sample), thinned to the fixed interval when that mode is chosen.
static void preFlush(float preS, const RecordCfg& rc) {
  if (!preBuf || preCount == 0 || preS <= 0) return;
  uint32_t now = millis(); uint32_t lastW = 0; bool first = true;
  for (int k = preCount - 1; k >= 1; k--) {               // oldest..newest-1 (newest is written by the normal path)
    PreRow& r = preBuf[(preHead - 1 - k + 2 * PRE_N) % PRE_N];
    if ((now - r.atMs) > (uint32_t)(preS * 1000.0f)) continue;
    if (rc.mode == 0 && !first && (r.atMs - lastW) < (uint32_t)(rc.intervalS * 1000.0f)) continue;
    if (!writeRowAt(r.t, r.ms, r.s, r.hp, r.m1, r.m2, r.m3)) return;
    lastW = r.atMs; first = false;
  }
}

static void autoStep() {
  if (operatingMode != MODE_BLUETOOTH) return;
  AutoRecCfg c = getAuto();
  Pz s = pzGet();
  if (!c.en) { preCount = 0; autoStarted = false; return; }
  if (!s.have || !s.online) return;
  uint32_t now = millis();
  if (recState == 0) {
    autoStarted = false;
    if (s.seq != preSeq) { preSeq = s.seq; preFeed(s); }
    if (!autoArmed && s.a <= c.stopA) autoArmed = true;
    if (autoArmed && s.a >= c.startA && now - autoRetryMs >= 5000) {
      autoRetryMs = now;
      RecordCfg rc = getRecordCfg();
      if (recStart()) {
        autoStarted = true; autoLowSince = 0; pendingFb = FB_REC_START_OK;
        preFlush(c.preS, rc);
        writeRow(s);
        if (rc.mode == 0) nextDueUs = esp_timer_get_time() + (int64_t)(rc.intervalS * 1e6f);
        Serial.printf("AUTO: recording started at %.3f A (pre-record %.0f s)\n", s.a, c.preS);
      } else {
        pendingFb = FB_REC_START_ERR;
        Serial.printf("AUTO: start failed — %s\n", recErr);
      }
    }
  } else if (autoStarted) {
    if (s.a <= c.stopA) {
      if (!autoLowSince) autoLowSince = now ? now : 1;
      else if (now - autoLowSince >= (uint32_t)(c.stopS * 1000.0f)) {
        recClose(); autoStarted = false; autoArmed = false; autoLowSince = 0; preCount = 0;
        pendingFb = FB_REC_STOP_OK;
        Serial.printf("AUTO: recording stopped (current <= %.2f A for %.0f s)\n", c.stopA, c.stopS);
      }
    } else autoLowSince = 0;
  }
}

static void recordStep() {
  autoStep();
  if (recState == 0) return;
  uint32_t now = millis();

  if (recState == 1) {
    Pz s = pzGet();
    if (s.have) {
      RecordCfg c = getRecordCfg();
      if (c.mode == 0) {                                   // fixed interval, drift-free
        int64_t nowUs = esp_timer_get_time();
        int64_t iv = (int64_t)(c.intervalS * 1e6f);
        if (nextDueUs == 0 || nowUs >= nextDueUs) {
          writeRow(s);
          nextDueUs = (nextDueUs == 0 || nowUs - nextDueUs > iv) ? nowUs + iv : nextDueUs + iv;
        }
      } else if (s.seq != lastSeqSeen) {                   // on-change: every fresh sample
        lastSeqSeen = s.seq;
        if (!haveLogged || fabsf(s.v - lastLogged.v) >= c.dV || fabsf(s.a - lastLogged.a) >= c.dA ||
            fabsf(s.p - lastLogged.p) >= c.dW) writeRow(s);
      }
    }
  }
  if (recState != 0 && now - lastFlushMs >= LOG_FLUSH_MS) {
    if (!bufFlush()) { recAbort("Write failed — storage removed?", true); return; }
  }
#if AUTOSAVE_ENABLED
  if (recState != 0 && now - lastAutosaveMs >= AUTOSAVE_MS) {
    lastAutosaveMs = now;
    int st = recStore;
    if (!bufFlush()) { recAbort("Write failed — storage removed?", true); return; }
    recFH.close();                                         // commits file size + directory entry
    recFH = storeFS(st).open(recPath, FILE_APPEND);
    if (!recFH) { recAbort("Autosave could not re-open the file", true); return; }
    Serial.printf("REC: autosaved %s\n", recPath);
  }
#endif
  if (recState != 0 && now - lastSpaceChk >= 5000) {
    lastSpaceChk = now; refreshUsage();
    int s = recStore;
    if (s >= 0 && storTotal[s] - storUsed[s] < MIN_FREE_BYTES / 2) recAbort("Storage full — recording stopped", false);
  }
}

void loggerTaskFn(void*) {
  wcap = LOG_BUF_BYTES;
  wbuf = (char*)ps_malloc(wcap);                           // 8 MB OPI PSRAM
  if (!wbuf) { wcap = 4096; wbuf = (char*)malloc(wcap); }
  Serial.printf("LOG: write buffer %u bytes (%s)\n", (unsigned)wcap, wcap == LOG_BUF_BYTES ? "PSRAM" : "heap");

  uint32_t lastRtcSync = millis();
  for (;;) {
    RecReq rq;
    if (xQueueReceive(recQ, &rq, pdMS_TO_TICKS(10)) == pdTRUE) {
      bool ok = recHandle(rq.act);
      if (rq.fromPad) pendingFb = rq.act == REC_START ? (ok ? FB_REC_START_OK : FB_REC_START_ERR)
                                                      : (ok ? FB_REC_STOP_OK  : FB_REC_STOP_ERR);
      recReplyOk = ok; recReplyId = rq.id;
      xSemaphoreGive(recDone);
    }
    storageMaintain();
    recordStep();
    if (recState == 0 && rtcAvailable && millis() - lastRtcSync > 3600000UL) {
      lastRtcSync = millis(); syncSystemFromRtc();
    }
  }
}

// Post a recording command. wait=true blocks until the logger answered.
bool recRequest(RecAction a, bool wait, bool fromPad = false) {
  if (!wait) {
    RecReq rq = { a, fromPad, 0 };
    return xQueueSend(recQ, &rq, 0) == pdTRUE;
  }
  xSemaphoreTake(recReqMtx, portMAX_DELAY);
  while (xSemaphoreTake(recDone, 0) == pdTRUE) {}           // drain stale replies
  RecReq rq = { a, fromPad, recNextId++ };
  bool ok = false;
  if (xQueueSend(recQ, &rq, pdMS_TO_TICKS(200)) == pdTRUE) {
    uint32_t t0 = millis();
    while (millis() - t0 < 5000) {
      if (xSemaphoreTake(recDone, pdMS_TO_TICKS(100)) == pdTRUE && recReplyId == rq.id) { ok = recReplyOk; break; }
    }
  }
  xSemaphoreGive(recReqMtx);
  return ok;
}

// ==========================================================================
// 12. CONTROLLER FEEDBACK (Xbox 1914: no RGB LED → Guide LED + rumble patterns)
// ==========================================================================
void startFeedback(FbPattern p) { fbPattern = p; fbStartMs = millis(); fbLastStep = 0; fbStep = 0; }

void padRumble(uint8_t strong, uint8_t weak, uint16_t ms) { xbox.rumble(strong, weak, ms); }

void feedbackTask() {
  if (fbPattern == FB_NONE || !ctlConnected) return;
  uint32_t now = millis(), el = now - fbStartMs;
  switch (fbPattern) {
    case FB_REC_START_OK:                    // two medium pulses
      if (fbStep == 0) { padRumble(0x90, 0x90, 150); fbStep = 1; fbLastStep = now; }
      else if (fbStep == 1 && now - fbLastStep >= 250) { padRumble(0x90, 0x90, 150); fbStep = 2; }
      if (el >= 600) fbPattern = FB_NONE;
      break;
    case FB_REC_STOP_OK:                     // three light pulses
      if (now - fbLastStep >= 220 && fbStep < 6) {
        fbLastStep = now;
        if (fbStep % 2 == 0) padRumble(0x50, 0x50, 120);
        fbStep++;
      }
      if (el >= 1400) fbPattern = FB_NONE;
      break;
    case FB_REC_START_ERR:                   // 5 s of strong pulsing
    case FB_REC_STOP_ERR:
      if (now - fbLastStep >= 250) {
        fbLastStep = now;
        if (fbStep % 2 == 0) padRumble(0xFF, 0xFF, 200);
        fbStep++;
      }
      if (el >= 5000) fbPattern = FB_NONE;
      break;
    default: fbPattern = FB_NONE;
  }
}

// ==========================================================================
// 13. CONTROL TASK — runs in loop()
// ==========================================================================
// Gamepad → Cmd. Returns true while the pad is connected. Link loss is caught
// by the BLE supervision timeout (2 s) → pad state zeroed → returns false.
// (No data-age timeout: the Xbox pad only notifies on change, so a steadily
// held button would look "silent".)
static bool readGamepad(Cmd& c) {
  static bool lastA = false, lastB = false, lastL = false, wasConn = false;
  c = {0, 0, 0};
  XboxPad p = xbox.read();
  ctlConnected = p.connected;
  if (p.connected != wasConn) {
    wasConn = p.connected;
    Serial.println(p.connected ? "BT: controller connected." : "BT: controller disconnected — motors follow web input / stop.");
    if (!p.connected) { fbPattern = FB_NONE; lastA = lastB = lastL = false; }
  }
  if (!p.connected) return false;
  everConnected = true;

  c.m1 = (p.y && !p.x) ? 1 : (p.x && !p.y) ? -1 : 0;

  // Right stick: dominant axis wins, so a diagonal never drives both M2 and M3.
  int rx = p.rx, ry = p.ry;                          // ±512, up = negative
  if (abs(rx) < STICK_DEADZONE) rx = 0;
  if (abs(ry) < STICK_DEADZONE) ry = 0;
  if (abs(ry) >= abs(rx)) c.m2 = constrain(-ry * 100 / 512, -100, 100);
  else                    c.m3 = constrain( rx * 100 / 512, -100, 100);

  // Hold B ≥ 10 s: safe stop + reboot (re-enters the Bluetooth pad search).
  static uint32_t bDownMs = 0;
  if (p.b) {
    if (!bDownMs) bDownMs = millis();
    else if (millis() - bDownMs >= PAD_REBOOT_HOLD_MS) {
      Serial.println("PAD: B held 10 s — stopping recording + motors, rebooting");
      stopAllMotors();
      recRequest(REC_STOP, true, false);                 // no-op if idle
      stopAllMotors();
      xbox.rumble(255, 255, 900);
      vTaskDelay(pdMS_TO_TICKS(1200));                   // let the rumble go out
      ESP.restart();
    }
  } else bDownMs = 0;

  if (p.a && !lastA) recRequest(REC_START, false, true);
  if (p.b && !lastB) recRequest(REC_STOP, false, true);
  if (p.lb && !lastL) recRequest(REC_TOGGLE_PAUSE, false, true);
  lastA = p.a; lastB = p.b; lastL = p.lb;
  return true;
}

static void controlStep() {
  uint32_t now = millis();

  Cmd pad = {0, 0, 0};
  if (operatingMode == MODE_BLUETOOTH) readGamepad(pad);   // BLE is off in WiFi mode
  bool padActive = pad.m1 || pad.m2 || pad.m3;

  Cmd web; uint32_t stamp;
  portENTER_CRITICAL(&gMux); web = webCmd; stamp = webCmdStampMs; portEXIT_CRITICAL(&gMux);
  if (now - stamp > WEB_MOTOR_TIMEOUT_MS) web = {0, 0, 0};   // dead-man's switch

  const Cmd& use = padActive ? pad : web;                    // pad wins when touched
  ctlOwns = padActive;

  MotorCapCfg cap = getCap();
  writeMotor(0, applyMotorCap(RC_STOP_US + use.m1 * 500, cap.m1));
  writeMotor(1, applyMotorCap(RC_STOP_US + use.m2 * 5,   cap.m2));
  writeMotor(2, applyMotorCap(RC_STOP_US + use.m3 * 5,   cap.m3));

  // Haptic % + rumble on a 10 Hz timer (the pad only reports on movement,
  // so never gate rumble on hasData()).
  static uint32_t lastRumble = 0;
  if (now - lastRumble >= RUMBLE_UPDATE_MS) {
    lastRumble = now;
    rumblePct = hapticPct(pzGet(), getHaptic());
    if (ctlConnected && fbPattern == FB_NONE) {
      uint8_t m = pctToMotor(rumblePct);
      if (m > 0) padRumble(m, m, RUMBLE_UPDATE_MS + 20);
    }
  }

  uint8_t fb = pendingFb;                                    // set by logger task
  if (fb != FB_NONE) { pendingFb = FB_NONE; if (ctlConnected) startFeedback((FbPattern)fb); }
  feedbackTask();
}

// NeoPixel: blue blink = searching for pad · green = pad connected · cyan = WiFi
// mode · red = recording · amber = paused. Low brightness on purpose.
static void statusLedTask() {
  static uint32_t last = 0; static bool ph = false;
  uint32_t now = millis();
  if (now - last < 250) return;
  last = now; ph = !ph;
  uint8_t r = 0, g = 0, b = 0;
  if (recState == 1) { r = ph ? 24 : 6; }
  else if (recState == 2) { r = 16; g = 8; }
  else if (operatingMode == MODE_WIFI) { g = 8; b = 8; }          // cyan = AP mode
  else if (operatingMode == MODE_STA)  { r = 8; b = 10; }         // magenta = file relay
  else if (ctlConnected)  { g = 10; }
  else                    { b = ph ? 12 : 1; }
  neopixelWrite(STATUS_LED_PIN, r, g, b);
}

// ==========================================================================
// 13b. BOOT MODE FLAG (NVS) — "first boot = Bluetooth search" rule
// ==========================================================================
int readBootMode() {
  prefs.begin("boot", false);
  int m = prefs.getUChar("mode", BOOT_BT);
  prefs.putUChar("mode", BOOT_BT);          // always clear: next reboot searches BT again
  prefs.end();
  return m;
}
void requestWifiModeAndRestart() {
  prefs.begin("boot", false);
  prefs.putUChar("mode", BOOT_CHAIN);
  prefs.end();
  Serial.println("MODE: restarting into the WiFi chain (SSID-1 → SSID-2 → AP)");
  stopAllMotors();
  delay(100);
  ESP.restart();
}
void requestApModeAndRestart() {
  prefs.begin("boot", false);
  prefs.putUChar("mode", BOOT_AP);
  prefs.end();
  Serial.println("MODE: BOOT button held → restarting into AP / settings mode");
  stopAllMotors();
  delay(100);
  ESP.restart();
}

// ==========================================================================
// 14. WEB: JSON builders, WebSocket, REST
// ==========================================================================
static size_t buildStatus(char* buf, size_t n) {
  Pz s = pzGet();
  char tstr[32]; displayStamp(tstr, sizeof(tstr));
  char rf[40], re[64];
  portENTER_CRITICAL(&gMux); strlcpy(rf, recFileName, sizeof(rf)); strlcpy(re, recErr, sizeof(re)); portEXIT_CRITICAL(&gMux);
  int tgt = sdMounted ? ST_SD : (flashMounted ? ST_FLASH : -1);
  return snprintf(buf, n,
    "{\"t\":\"%s\",\"rok\":%d,\"rlost\":%d,\"pz\":%d,\"v\":%.2f,\"a\":%.3f,\"w\":%.1f,\"e\":%.0f,\"hp\":%.1f,"
    "\"m\":[%.0f,%.0f,%.0f],\"ca\":%d,\"co\":%d,\"rs\":%d,\"rf\":\"%s\",\"re\":\"%s\",\"tg\":%d,"
    "\"sd\":%d,\"fl\":%d,\"su\":%llu,\"st\":%llu,\"fu\":%llu,\"ft\":%llu}",
    tstr, rtcAvailable, rtcLostPower, s.online, s.v, s.a, s.p, s.e, (float)rumblePct,
    (float)livePct[0], (float)livePct[1], (float)livePct[2], (int)ctlConnected, (int)ctlOwns,
    (int)recState, rf, re, tgt, (int)sdMounted, (int)flashMounted,
    (unsigned long long)storUsed[ST_SD], (unsigned long long)storTotal[ST_SD],
    (unsigned long long)storUsed[ST_FLASH], (unsigned long long)storTotal[ST_FLASH]);
}

static void sendJson(AsyncWebServerRequest* r, const String& j) {
  AsyncWebServerResponse* res = r->beginResponse(200, "application/json", j);
  res->addHeader("Cache-Control", "no-store");
  r->send(res);
}
static String arg(AsyncWebServerRequest* r, const char* k) {
  return r->hasParam(k) ? r->getParam(k)->value() : String("");
}

// ---- WebSocket: "m,<m1>,<m2>,<m3>" motor frame, "p,<ts>" ping (echoed) ----
static void onWsEvent(AsyncWebSocket*, AsyncWebSocketClient* c, AwsEventType type, void* a, uint8_t* data, size_t len) {
  if (type == WS_EVT_DISCONNECT) {
    portENTER_CRITICAL(&gMux); webCmd = {0, 0, 0}; portEXIT_CRITICAL(&gMux);
    return;
  }
  if (type != WS_EVT_DATA) return;
  AwsFrameInfo* info = (AwsFrameInfo*)a;
  if (!(info->final && info->index == 0 && info->len == len && info->opcode == WS_TEXT) || len == 0 || len > 40) return;

  char msg[48]; memcpy(msg, data, len); msg[len] = 0;
  if (msg[0] == 'm') {
    int m1, m2, m3;
    if (sscanf(msg, "m,%d,%d,%d", &m1, &m2, &m3) == 3) {
      Cmd cm = { (int8_t)constrain(m1, -1, 1), (int16_t)constrain(m2, -100, 100), (int16_t)constrain(m3, -100, 100) };
      portENTER_CRITICAL(&gMux); webCmd = cm; webCmdStampMs = millis(); portEXIT_CRITICAL(&gMux);
    }
  } else if (msg[0] == 'p') {
    c->text(msg);                                           // latency probe
  }
}

void telemetryTaskFn(void*) {
  char b[760];
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(TELEMETRY_MS));
    ws.cleanupClients();
    if (ws.count() && ws.availableForWriteAll()) { size_t n = buildStatus(b, sizeof(b)); ws.textAll(b, n); }
  }
}

static void handleStatus(AsyncWebServerRequest* r) {
  char b[760]; buildStatus(b, sizeof(b)); sendJson(r, b);
}

static void handleCfg(AsyncWebServerRequest* r) {
  HapticCfg h = getHaptic(); RecordCfg c = getRecordCfg(); MotorCapCfg m = getCap(); AutoRecCfg ar = getAuto();
  char b[640];
  snprintf(b, sizeof(b),
    "{\"vmin\":%.0f,\"vmax\":%.0f,\"amin\":%.2f,\"amax\":%.2f,\"wmin\":%.1f,\"wmax\":%.1f,\"hsrc\":%d,"
    "\"rmode\":%d,\"rint\":%.1f,\"rdv\":%.2f,\"rda\":%.3f,\"rdw\":%.2f,\"capm1\":%.0f,\"capm2\":%.0f,\"capm3\":%.0f,"
    "\"aren\":%d,\"arsa\":%.2f,\"arso\":%.2f,\"arst\":%.0f,\"arpre\":%.1f}",
    h.minVib, h.maxVib, h.minA, h.maxA, h.minW, h.maxW, h.src, c.mode, c.intervalS, c.dV, c.dA, c.dW, m.m1, m.m2, m.m3,
    ar.en, ar.startA, ar.stopA, ar.stopS, ar.preS);
  sendJson(r, b);
}

// GET /synctime?epoch=<seconds shifted to LOCAL wall-clock by the browser>
static void handleSyncTime(AsyncWebServerRequest* r) {
  if (!rtcAvailable) { sendJson(r, "{\"ok\":false,\"err\":\"RTC not found\"}"); return; }
  uint32_t e = (uint32_t)strtoul(arg(r, "epoch").c_str(), nullptr, 10);
  if (e < 1600000000UL) { sendJson(r, "{\"ok\":false,\"err\":\"bad epoch\"}"); return; }
  if (recState != 0)    { sendJson(r, "{\"ok\":false,\"err\":\"Stop recording before syncing the clock\"}"); return; }
  xSemaphoreTake(i2cMtx, portMAX_DELAY); rtc.adjust(DateTime(e)); xSemaphoreGive(i2cMtx);
  setSystemEpoch(e); rtcLostPower = false;
  char t[32]; displayStamp(t, sizeof(t));
  sendJson(r, String("{\"ok\":true,\"time\":\"") + t + "\"}");
}

static void handleReboot(AsyncWebServerRequest* r) {
  sendJson(r, "{\"ok\":true}");
  rebootToWifi = (arg(r, "wifi") == "1");
  rebootAtMs = millis() + 500;
}

static void handleSetHaptic(AsyncWebServerRequest* r) {
  float vmin = arg(r, "vmin").toFloat(), vmax = arg(r, "vmax").toFloat();
  float amin = arg(r, "amin").toFloat(), amax = arg(r, "amax").toFloat();
  float wmin = arg(r, "wmin").toFloat(), wmax = arg(r, "wmax").toFloat();
  int src = arg(r, "src").toInt();
  if (vmin < 0 || vmax > 100 || vmin >= vmax || amin < 0 || amin >= amax || amax > PZEM_RANGE_A ||
      wmin < 0 || wmin >= wmax || wmax > PZEM_RANGE_W || (src != 0 && src != 1)) {
    sendJson(r, "{\"ok\":false,\"err\":\"Min must be lower than Max (A \\u2264 100, W \\u2264 30000)\"}");
    return;
  }
  portENTER_CRITICAL(&gMux); hapticCfg = { vmin, vmax, amin, amax, wmin, wmax, (uint8_t)src }; portEXIT_CRITICAL(&gMux);
  saveHapticCfg();
  sendJson(r, "{\"ok\":true}");
}

static void handleSetMotorCap(AsyncWebServerRequest* r) {
  float m1 = arg(r, "m1").toFloat(), m2 = arg(r, "m2").toFloat(), m3 = arg(r, "m3").toFloat();
  if (m1 < 1 || m1 > 100 || m2 < 1 || m2 > 100 || m3 < 1 || m3 > 100) {
    sendJson(r, "{\"ok\":false,\"err\":\"Each cap must be 1\\u2013100%\"}"); return;
  }
  portENTER_CRITICAL(&gMux); motorCap = { m1, m2, m3 }; portEXIT_CRITICAL(&gMux);
  saveMotorCap();
  sendJson(r, "{\"ok\":true}");
}

static void handleSetRecord(AsyncWebServerRequest* r) {
  int mode = arg(r, "mode").toInt();
  float iv = arg(r, "interval").toFloat(), dv = arg(r, "dv").toFloat(), da = arg(r, "da").toFloat(), dw = arg(r, "dw").toFloat();
  if ((mode != 0 && mode != 1) || iv < REC_INTERVAL_MIN_S || iv > REC_INTERVAL_MAX_S || dv < 0 || da < 0 || dw < 0) {
    sendJson(r, "{\"ok\":false,\"err\":\"Interval must be 0.2\\u201360 s, thresholds \\u2265 0\"}"); return;
  }
  portENTER_CRITICAL(&gMux); recordCfg = { (uint8_t)mode, iv, dv, da, dw }; portEXIT_CRITICAL(&gMux);
  saveRecordCfg();
  sendJson(r, "{\"ok\":true}");
}

static void handleSetAuto(AsyncWebServerRequest* r) {
  const char* e = setAutoCfg(arg(r, "en").toInt(), arg(r, "sa").toFloat(), arg(r, "so").toFloat(), arg(r, "st").toFloat(), arg(r, "pre").toFloat());
  if (e) { String j = String("{\"ok\":false,\"err\":\"") + e + "\"}"; sendJson(r, j.c_str()); return; }
  sendJson(r, "{\"ok\":true}");
}

static void handleRecordCtl(AsyncWebServerRequest* r) {
  String a = arg(r, "action");
  RecAction act;
  if      (a == "start")  act = REC_START;
  else if (a == "pause")  act = REC_PAUSE;
  else if (a == "resume") act = REC_RESUME;
  else if (a == "stop")   act = REC_STOP;
  else { sendJson(r, "{\"ok\":false,\"err\":\"bad action\"}"); return; }
  bool ok = recRequest(act, true);
  char e[64]; portENTER_CRITICAL(&gMux); strlcpy(e, recErr, sizeof(e)); portEXIT_CRITICAL(&gMux);
  sendJson(r, ok ? String("{\"ok\":true}") : String("{\"ok\":false,\"err\":\"") + (e[0] ? e : "Action failed") + "\"}");
}

// ---- Files ----------------------------------------------------------------
static bool safeCsvName(const String& n) {
  if (n.length() < 5 || n.length() > 36 || !n.endsWith(".csv")) return false;
  for (size_t i = 0; i < n.length(); i++) {
    char c = n[i];
    if (!(isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.')) return false;
  }
  return n.indexOf("..") < 0;
}
static bool storeOk(int s) { return s == ST_SD ? sdMounted : flashMounted; }

static String buildFilesJson() {
  String j = "[";
  bool first = true;
  char rf[40]; portENTER_CRITICAL(&gMux); strlcpy(rf, recFileName, sizeof(rf)); portEXIT_CRITICAL(&gMux);
  for (int s = 0; s < 2; s++) {
    if (!storeOk(s)) continue;
    File root = storeFS(s).open("/");
    if (!root || !root.isDirectory()) continue;
    File f = root.openNextFile();
    while (f) {
      if (!f.isDirectory()) {
        String name = f.name();
        if (name.startsWith("/")) name = name.substring(1);
        if (name.endsWith(".csv") && safeCsvName(name)) {
          bool active = (recState != 0 && recStore == s && name == rf);
          if (!first) j += ",";
          first = false;
          j += "{\"n\":\"" + name + "\",\"s\":" + String((unsigned long)f.size()) + ",\"d\":" + String(s) + ",\"r\":" + (active ? "1" : "0") + "}";
        }
      }
      f = root.openNextFile();
    }
  }
  j += "]";
  return j;
}
static void handleFiles(AsyncWebServerRequest* r) { sendJson(r, buildFilesJson()); }

static void handleDownload(AsyncWebServerRequest* r) {
  String n = arg(r, "f"); int s = arg(r, "d").toInt();
  if (!safeCsvName(n) || (s != 0 && s != 1) || !storeOk(s) || !storeFS(s).exists("/" + n)) { r->send(404, "text/plain", "Not found"); return; }
  r->send(storeFS(s), "/" + n, "text/csv", true);
}

static void handleDelete(AsyncWebServerRequest* r) {
  String n = arg(r, "f"); int s = arg(r, "d").toInt();
  char rf[40]; portENTER_CRITICAL(&gMux); strlcpy(rf, recFileName, sizeof(rf)); portEXIT_CRITICAL(&gMux);
  if (!safeCsvName(n) || (s != 0 && s != 1) || !storeOk(s) || !storeFS(s).exists("/" + n) ||
      (recState != 0 && recStore == s && n == rf)) { sendJson(r, "{\"ok\":false}"); return; }
  bool ok = storeFS(s).remove("/" + n);
  sendJson(r, ok ? "{\"ok\":true}" : "{\"ok\":false}");
}

// ==========================================================================
// 14b. NETWORK — WiFi-client chain (SSID-1 → SSID-2), settings, remote-file relay
// ==========================================================================
// STA mode serves the same password-protected web UI on your LAN (Bluetooth off). Separately, the
// optional relay dials OUT to your server over HTTPS (long-poll) and answers read-only requests:
//   list  → the CSV file list        get <name> <offset> <len> → file bytes        ap → restart into AP mode
// Files never leave the SD card / flash unless you ask for them on the server page.

static NetCfg netCfg;
static NetCfg getNet() { portENTER_CRITICAL(&gMux); NetCfg c = netCfg; portEXIT_CRITICAL(&gMux); return c; }

// Stored as ONE blob (namespace "net2", key "cfg") = a single atomic write/read, checked with a
// magic number + CRC. (v1 stored ten separate keys; loadNetCfg still reads those once as a fallback.)
struct NetBlob { uint32_t magic; uint32_t crc; NetCfg c; };
static const uint32_t NET_MAGIC = 0x48444331;     // "HDC1"
static uint32_t netCrc(const NetCfg& c) {
  const uint8_t* d = (const uint8_t*)&c; uint32_t h = 2166136261u;       // FNV-1a over the struct bytes
  for (size_t i = 0; i < sizeof(NetCfg); i++) { h ^= d[i]; h *= 16777619u; }
  return h;
}
static void netSanitize(NetCfg& c) {              // force NUL terminators / booleans after any load
  for (int i = 0; i < 2; i++) { c.ssid[i][32] = 0; c.key[i][64] = 0; c.en[i] = c.en[i] ? 1 : 0; }
  c.dev[23] = 0; c.server[95] = 0; c.token[71] = 0; c.relay = c.relay ? 1 : 0;
  if (!c.dev[0]) strlcpy(c.dev, "hapticdc", sizeof(c.dev));
}

static void loadNetCfg() {
  NetCfg c; memset(&c, 0, sizeof(c));
  bool got = false;
  Preferences p;
  if (p.begin("net2", true)) {
    NetBlob b;
    if (p.getBytesLength("cfg") == sizeof(b) && p.getBytes("cfg", &b, sizeof(b)) == sizeof(b) &&
        b.magic == NET_MAGIC && b.crc == netCrc(b.c)) { c = b.c; got = true; }
    p.end();
  }
  if (!got && p.begin("net", true)) {              // fallback: old per-key format
    for (int i = 0; i < 2; i++) {
      char k[4];
      snprintf(k, sizeof(k), "s%d", i + 1); p.getString(k, c.ssid[i], sizeof(c.ssid[i]));
      snprintf(k, sizeof(k), "k%d", i + 1); p.getString(k, c.key[i],  sizeof(c.key[i]));
      snprintf(k, sizeof(k), "e%d", i + 1); c.en[i] = p.getUChar(k, 0);
    }
    p.getString("dev", c.dev, sizeof(c.dev));
    p.getString("srv", c.server, sizeof(c.server));
    p.getString("tok", c.token, sizeof(c.token));
    c.relay = p.getUChar("rel", 0);
    p.end();
    Serial.println("NET: loaded settings from the old per-key format");
  } else if (got) Serial.println("NET: settings blob loaded (checksum ok)");
  else Serial.println("NET: no stored network settings");
  netSanitize(c);
  portENTER_CRITICAL(&gMux); netCfg = c; portEXIT_CRITICAL(&gMux);
}

// Writes the blob, reads it back and compares. Returns false (and logs why) if flash did not take it —
// never report "saved" for something that will not survive a reboot.
static bool saveNetCfg(const NetCfg& in) {
  NetCfg c = in; netSanitize(c);
  NetBlob b; memset(&b, 0, sizeof(b)); b.magic = NET_MAGIC; b.c = c; b.crc = netCrc(b.c);
  {
    Preferences p;
    if (!p.begin("net2", false)) { Serial.println("NET: NVS namespace \"net2\" cannot be opened for writing"); return false; }
    size_t w = p.putBytes("cfg", &b, sizeof(b));
    p.end();
    if (w != sizeof(b)) { Serial.printf("NET: NVS write failed (%u of %u bytes written)\n", (unsigned)w, (unsigned)sizeof(b)); return false; }
  }
  NetBlob r; memset(&r, 0, sizeof(r));
  Preferences q;
  bool ok = q.begin("net2", true) && q.getBytes("cfg", &r, sizeof(r)) == sizeof(r) && r.magic == NET_MAGIC && r.crc == netCrc(r.c) &&
            r.crc == b.crc;
  q.end();
  if (!ok) { Serial.println("NET: NVS read-back check FAILED — settings did not reach flash"); return false; }
  portENTER_CRITICAL(&gMux); netCfg = c; portEXIT_CRITICAL(&gMux);
  Serial.printf("NET: settings saved to flash (verified) — SSID-1 %s/%s, SSID-2 %s/%s, remote %s, server %s, token %s\n",
                c.ssid[0][0] ? c.ssid[0] : "-", c.en[0] ? "on" : "off", c.ssid[1][0] ? c.ssid[1] : "-", c.en[1] ? "on" : "off",
                c.relay ? "on" : "off", c.server[0] ? "set" : "-", c.token[0] ? "set" : "-");
  return true;
}

static String jsonEsc(const String& s) {
  String o; o.reserve(s.length() + 4);
  for (size_t i = 0; i < s.length(); i++) {
    char ch = s[i];
    if (ch == '"' || ch == '\\') { o += '\\'; o += ch; }
    else if ((uint8_t)ch < 0x20) o += ' ';
    else o += ch;
  }
  return o;
}

// BOOT button (GPIO0) held ≥ 2 s → restart into the AP (settings) mode.
// NOTE: GPIO0 is a strapping pin — never hold it while powering up / resetting,
// that enters the serial bootloader. Press it AFTER the board is running.
static uint32_t bootBtnHeldMs() {                          // 0 when released
  static uint32_t down = 0;
  if (digitalRead(BOOT_BTN_PIN) == LOW) { if (!down) down = millis(); return millis() - down; }
  down = 0; return 0;
}
static bool bootBtnLongPress() { return bootBtnHeldMs() >= BOOT_BTN_HOLD_MS; }

static char netBootMsg[220] = "The WiFi chain did not run this boot (started in Bluetooth or forced-AP mode).";
static void bootNote(const char* fmt, ...) {          // serial + a summary the settings page shows
  char b[110]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof(b), fmt, ap); va_end(ap);
  Serial.printf("NET: %s\n", b);
  if (strstr(netBootMsg, "did not run")) netBootMsg[0] = 0;
  if (netBootMsg[0]) strlcat(netBootMsg, " | ", sizeof(netBootMsg));
  strlcat(netBootMsg, b, sizeof(netBootMsg));
}
static const char* wlText(int st) {
  switch (st) {
    case 1: return "network not found"; case 4: return "connect failed (wrong key?)";
    case 5: return "connection lost"; case 6: return "disconnected / auth failed"; case 0: return "idle";
    default: return "unknown";
  }
}

// Tries SSID-1 then SSID-2. Blocking, runs once from setup(). Returns true when connected.
// The scan is informational only: a scan right after boot can miss networks, and the
// connection attempt itself is what decides (one attempt, 15 s per network).
static bool connectStaChain() {
  NetCfg c = getNet();
  bool any = false;
  for (int i = 0; i < 2; i++) if (c.en[i] && c.ssid[i][0]) any = true;
  if (!any) { bootNote("no WiFi network enabled (SSID-1 / SSID-2) → AP mode"); return false; }   // remote access is NOT required to join WiFi
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setHostname("hapticdc");
  delay(100);
  int n = WiFi.scanNetworks();
  Serial.printf("NET: scan found %d network(s)\n", n);
  for (int i = 0; i < 2; i++) {
    if (!c.en[i] || !c.ssid[i][0]) continue;
    int rssi = 0; bool seen = false;
    for (int k = 0; k < n && !seen; k++) if (WiFi.SSID(k) == c.ssid[i]) { seen = true; rssi = WiFi.RSSI(k); }
    if (seen) Serial.printf("NET: SSID-%d \"%s\" visible (%d dBm)\n", i + 1, c.ssid[i], rssi);
    else      Serial.printf("NET: SSID-%d \"%s\" not seen in the scan — trying anyway\n", i + 1, c.ssid[i]);
    Serial.printf("NET: connecting to SSID-%d \"%s\" (up to %u s)…\n", i + 1, c.ssid[i], (unsigned)(WIFI_CONNECT_TIMEOUT_MS / 1000));
    WiFi.begin(c.ssid[i], c.key[i][0] ? c.key[i] : nullptr);      // ONE attempt, left alone: a retry would restart a slow handshake
    uint32_t t0 = millis();
    while (millis() - t0 < WIFI_CONNECT_TIMEOUT_MS) {
      if (WiFi.status() == WL_CONNECTED) {
        bootNote("connected to SSID-%d \"%s\" in %u ms, IP %s, %d dBm", i + 1, c.ssid[i], (unsigned)(millis() - t0), WiFi.localIP().toString().c_str(), WiFi.RSSI());
        WiFi.scanDelete();
        return true;
      }
      if (bootBtnLongPress()) { bootNote("BOOT button held → AP mode"); WiFi.disconnect(true); WiFi.scanDelete(); return false; }
      delay(100);
    }
    int st = (int)WiFi.status();
    bootNote("SSID-%d \"%s\" failed: %s%s", i + 1, c.ssid[i], wlText(st), seen ? "" : " (not in scan)");
    WiFi.disconnect(true);
  }
  WiFi.scanDelete();
  bootNote("no configured network available → AP mode");
  return false;
}

// ---- Remote-file relay (runs only in STA mode) ----------------------------
static bool jStr(const String& j, const char* key, char* out, size_t n) {
  String k = String("\"") + key + "\":\"";
  int i = j.indexOf(k); if (i < 0) return false;
  i += k.length();
  int e = j.indexOf('"', i); if (e < 0) return false;
  strlcpy(out, j.substring(i, e).c_str(), n);
  return true;
}
static long jNum(const String& j, const char* key, long def) {
  String k = String("\"") + key + "\":";
  int i = j.indexOf(k); if (i < 0) return def;
  return strtol(j.c_str() + i + k.length(), nullptr, 10);
}

static String buildHeartbeat(const NetCfg& c) {
  Pz s = pzGet();
  char b[400];
  snprintf(b, sizeof(b),
    "\",\"rssi\":%d,\"up\":%lu,\"rec\":%d,\"pz\":%d,\"v\":%.2f,\"a\":%.3f,\"w\":%.1f,\"hp\":%.1f,"
    "\"sd\":%d,\"fl\":%d,\"su\":%llu,\"st\":%llu,\"fu\":%llu,\"ft\":%llu}",
    WiFi.RSSI(), (unsigned long)(millis() / 1000), (int)recState, s.online, s.v, s.a, s.p, (float)rumblePct,
    (int)sdMounted, (int)flashMounted,
    (unsigned long long)storUsed[ST_SD], (unsigned long long)storTotal[ST_SD],
    (unsigned long long)storUsed[ST_FLASH], (unsigned long long)storTotal[ST_FLASH]);
  return String("{\"name\":\"") + jsonEsc(c.dev) + "\",\"ip\":\"" + WiFi.localIP().toString() +
         "\",\"ssid\":\"" + jsonEsc(WiFi.SSID()) + b;
}

static bool relayBegin(HTTPClient& http, WiFiClientSecure& cl, const NetCfg& c, const String& path, uint16_t timeoutMs) {
  if (!http.begin(cl, String(c.server) + path)) return false;
  http.setReuse(true);                                     // keep-alive: the live view polls ~1x/s without a TLS handshake each time
  http.setConnectTimeout(8000);
  http.setTimeout(timeoutMs);
  http.addHeader("Authorization", String("Bearer ") + c.token);
  http.addHeader("Content-Type", "application/json");
  return true;
}

static void relayReply(HTTPClient& http, WiFiClientSecure& cl, const NetCfg& c, const char* id, const String& body) {
  if (!relayBegin(http, cl, c, String("/api/device/result/") + id, 15000)) return;
  http.POST(body);
  http.end();
}

static void relayServeGet(HTTPClient& http, WiFiClientSecure& cl, const NetCfg& c, const String& job, const char* id) {
  char name[48] = "";
  jStr(job, "name", name, sizeof(name));
  int  s   = (int)jNum(job, "store", -1);
  long off = jNum(job, "off", 0), len = jNum(job, "len", 0);
  String n(name);
  char rf[40]; portENTER_CRITICAL(&gMux); strlcpy(rf, recFileName, sizeof(rf)); portEXIT_CRITICAL(&gMux);
  const char* err = nullptr;
  if (!safeCsvName(n) || (s != 0 && s != 1) || !storeOk(s)) err = "not found";
  else if (recState != 0 && recStore == s && n == rf)        err = "file is being recorded";
  File f;
  if (!err) { f = storeFS(s).open("/" + n, FILE_READ); if (!f) err = "cannot open file"; }
  if (err) { relayReply(http, cl, c, id, String("{\"ok\":false,\"err\":\"") + err + "\"}"); return; }

  long total = f.size();
  if (off < 0 || off > total) off = total;
  if (len <= 0 || len > total - off) len = total - off;
  f.seek(off);
  if (!relayBegin(http, cl, c, String("/api/device/data/") + id + "?size=" + total, 30000)) { f.close(); return; }
  http.addHeader("Content-Type", "application/octet-stream");
  int code = len > 0 ? http.sendRequest("POST", &f, (size_t)len) : http.sendRequest("POST", (uint8_t*)nullptr, 0);
  http.end(); f.close();
  Serial.printf("RELAY: sent %s [%ld+%ld] → HTTP %d\n", name, off, len, code);
}

static double jFloat(const String& j, const char* key, double def) {
  String k = String("\"") + key + "\":";
  int i = j.indexOf(k); if (i < 0) return def;
  return strtod(j.c_str() + i + k.length(), nullptr);
}
static bool jHex(const String& j, const char* key, char* out, size_t n) {    // text sent hex-encoded (no JSON escaping issues)
  char h[150];
  if (!jStr(j, key, h, sizeof(h))) return false;
  size_t L = strlen(h);
  if ((L & 1) || L / 2 >= n) return false;
  auto nib = [](char c) -> int { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
  for (size_t i = 0; i < L / 2; i++) { int a = nib(h[2 * i]), b = nib(h[2 * i + 1]); if (a < 0 || b < 0) return false; out[i] = (char)(a * 16 + b); }
  out[L / 2] = 0;
  return true;
}

// ---- Remote settings jobs (from the server page) -----------------------------------------
static void relayGetCfg(HTTPClient& http, WiFiClientSecure& cl, const NetCfg& c, const char* id) {
  RecordCfg r = getRecordCfg(); NetCfg n = getNet(); AutoRecCfg a = getAuto();
  char b[330];
  snprintf(b, sizeof(b), "{\"ok\":true,\"rec\":{\"mode\":%d,\"interval\":%.2f,\"dv\":%.3f,\"da\":%.3f,\"dw\":%.3f},"
           "\"auto\":{\"en\":%d,\"sa\":%.2f,\"so\":%.2f,\"st\":%.0f,\"pre\":%.1f},\"net\":{",
           (int)r.mode, r.intervalS, r.dV, r.dA, r.dW, (int)a.en, a.startA, a.stopA, a.stopS, a.preS);
  String j = String(b) + "\"s1\":\"" + jsonEsc(n.ssid[0]) + "\",\"e1\":" + (int)n.en[0] + ",\"k1\":" + (n.key[0][0] ? 1 : 0) +
             ",\"s2\":\"" + jsonEsc(n.ssid[1]) + "\",\"e2\":" + (int)n.en[1] + ",\"k2\":" + (n.key[1][0] ? 1 : 0) + "}}";
  relayReply(http, cl, c, id, j);
}
static void relaySetRec(HTTPClient& http, WiFiClientSecure& cl, const NetCfg& c, const String& job, const char* id) {
  int mode = (int)jNum(job, "mode", -1);
  float iv = (float)jFloat(job, "interval", -1), dv = (float)jFloat(job, "dv", -1), da = (float)jFloat(job, "da", -1), dw = (float)jFloat(job, "dw", -1);
  if ((mode != 0 && mode != 1) || iv < REC_INTERVAL_MIN_S || iv > REC_INTERVAL_MAX_S || dv < 0 || da < 0 || dw < 0) {
    relayReply(http, cl, c, id, "{\"ok\":false,\"err\":\"Interval must be 0.2-60 s, thresholds >= 0\"}"); return;
  }
  portENTER_CRITICAL(&gMux); recordCfg = { (uint8_t)mode, iv, dv, da, dw }; portEXIT_CRITICAL(&gMux);
  saveRecordCfg();
  Serial.println("RELAY: recording trigger settings updated from the server");
  relayReply(http, cl, c, id, "{\"ok\":true}");
}
static void relaySetAuto(HTTPClient& http, WiFiClientSecure& cl, const NetCfg& c, const String& job, const char* id) {
  const char* e = setAutoCfg((int)jNum(job, "en", -1), (float)jFloat(job, "sa", -1), (float)jFloat(job, "so", -1), (float)jFloat(job, "st", -1), (float)jFloat(job, "pre", -1));
  if (e) { String j = String("{\"ok\":false,\"err\":\"") + e + "\"}"; relayReply(http, cl, c, id, j); return; }
  Serial.println("RELAY: auto-record settings updated from the server");
  relayReply(http, cl, c, id, "{\"ok\":true}");
}
static void relaySetSsid2(HTTPClient& http, WiFiClientSecure& cl, const NetCfg& c, const String& job, const char* id) {
  int en = (int)jNum(job, "en", 0), forget = (int)jNum(job, "forget", 0);
  char ssid[40] = "", key[72] = "";
  bool hasS = jHex(job, "ssid_h", ssid, sizeof(ssid)), hasK = jHex(job, "key_h", key, sizeof(key));
  NetCfg n = getNet();
  const char* err = nullptr;
  if (hasS) { if (strlen(ssid) > 32) err = "SSID is limited to 32 characters"; else strlcpy(n.ssid[1], ssid, sizeof(n.ssid[1])); }
  if (!err) {
    if (forget) n.key[1][0] = 0;
    else if (hasK && key[0]) { if (strlen(key) < 8 || strlen(key) > 64) err = "WiFi key must be 8-64 characters"; else strlcpy(n.key[1], key, sizeof(n.key[1])); }
  }
  n.en[1] = en ? 1 : 0;
  if (!err && n.en[1] && !n.ssid[1][0]) err = "Enabled network needs an SSID";
  if (!err && !saveNetCfg(n)) err = "Could not store the settings in flash";
  if (err) { relayReply(http, cl, c, id, String("{\"ok\":false,\"err\":\"") + err + "\"}"); return; }
  Serial.println("RELAY: SSID-2 settings updated from the server (apply after the next reboot)");
  relayReply(http, cl, c, id, "{\"ok\":true}");
}

void relayTaskFn(void*) {
  WiFiClientSecure cl;
  if (strlen(RELAY_CA_PEM)) cl.setCACert(RELAY_CA_PEM);
  else { cl.setInsecure(); Serial.println("RELAY: WARNING — TLS certificate NOT verified (set RELAY_CA_PEM in the sketch to fix)."); }
  HTTPClient http;
  uint32_t lostSince = 0, backoffMs = 3000;
  bool wasOk = false;
  for (;;) {
    NetCfg c = getNet();
    if (WiFi.status() != WL_CONNECTED) {
      if (!lostSince) { lostSince = millis(); Serial.println("NET: WiFi connection lost — waiting for it to return"); }
      else if (millis() - lostSince > STA_LOST_RESTART_MS) requestWifiModeAndRestart();   // re-run the chain, ends in AP if nothing
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    lostSince = 0;

    String job; int code = -1;
    for (int attempt = 0; attempt < 2 && code < 0; attempt++) {      // 2nd try on a fresh socket if a kept-alive one went stale
      if (attempt) cl.stop();
      if (relayBegin(http, cl, c, "/api/device/poll", 35000)) {
        code = http.POST(buildHeartbeat(c));
        if (code == 200) job = http.getString();
        http.end();
      }
    }
    if (code == 200 || code == 204) {
      if (!wasOk) { wasOk = true; Serial.println("RELAY: connected to server"); }
      backoffMs = 3000;
      if (code == 200) {
        char id[24] = "", op[12] = "";
        if (jStr(job, "id", id, sizeof(id)) && jStr(job, "op", op, sizeof(op))) {
          if (!strcmp(op, "list"))     relayReply(http, cl, c, id, buildFilesJson());
          else if (!strcmp(op, "get")) relayServeGet(http, cl, c, job, id);
          else if (!strcmp(op, "getcfg"))   relayGetCfg(http, cl, c, id);
          else if (!strcmp(op, "setrec"))   relaySetRec(http, cl, c, job, id);
          else if (!strcmp(op, "setauto"))  relaySetAuto(http, cl, c, job, id);
          else if (!strcmp(op, "setssid2")) relaySetSsid2(http, cl, c, job, id);
          else if (!strcmp(op, "ap")) {                    // "Reboot into AP mode" button on the server page
            relayReply(http, cl, c, id, "{\"ok\":true}");
            requestApModeAndRestart();                     // never returns
          }
        }
      }
      vTaskDelay(pdMS_TO_TICKS(20));
    } else {
      if (wasOk || backoffMs == 3000) Serial.printf("RELAY: server unreachable (%d %s) — retrying\n", code, code < 0 ? HTTPClient::errorToString(code).c_str() : (code == 401 ? "bad token" : ""));
      wasOk = false;
      vTaskDelay(pdMS_TO_TICKS(backoffMs));
      if (backoffMs < 30000) backoffMs += 3000;
    }
  }
}

// ---- Settings endpoints (AP mode only) ------------------------------------
// Web password state (see the auth block below)
static const char* WEB_USER = "admin";
static const char* WEB_PASS_DEFAULT = "haptic1234";
static char    webPass[33] = "haptic1234";
static uint8_t webAuthOn = 1;
static AsyncAuthenticationMiddleware authMw;

static String parg(AsyncWebServerRequest* r, const char* k) {
  return r->hasParam(k, true) ? r->getParam(k, true)->value() : String("");
}

static void handleNetCfg(AsyncWebServerRequest* r) {
  NetCfg c = getNet();
  String j = "{";
  for (int i = 0; i < 2; i++) {
    j += String("\"s") + (i + 1) + "\":\"" + jsonEsc(c.ssid[i]) + "\",\"e" + (i + 1) + "\":" + (int)c.en[i] +
         ",\"k" + (i + 1) + "\":" + (c.key[i][0] ? 1 : 0) + ",";
  }
  j += String("\"boot\":\"") + jsonEsc(netBootMsg) + "\",\"au\":" + (int)webAuthOn + ",\"pwdef\":" + (!strcmp(webPass, "haptic1234") ? 1 : 0) + ",\"sta\":" + (operatingMode == MODE_STA ? 1 : 0) + ",";
  j += String("\"dev\":\"") + jsonEsc(c.dev) + "\",\"srv\":\"" + jsonEsc(c.server) + "\",\"tok\":" + (c.token[0] ? 1 : 0) +
       ",\"rel\":" + (int)c.relay + "}";
  sendJson(r, j);                                          // keys/token are NEVER sent back
}

static void handleSetNet(AsyncWebServerRequest* r) {
  NetCfg c = getNet();
  for (int i = 0; i < 2; i++) {
    char k[8];
    snprintf(k, sizeof(k), "s%d", i + 1); String s = parg(r, k); s.trim();
    if (s.length() > 32) { sendJson(r, "{\"ok\":false,\"err\":\"SSID is limited to 32 characters\"}"); return; }
    strlcpy(c.ssid[i], s.c_str(), sizeof(c.ssid[i]));
    snprintf(k, sizeof(k), "k%d", i + 1); String key = parg(r, k);
    snprintf(k, sizeof(k), "x%d", i + 1); bool forget = parg(r, k) == "1";
    if (forget) c.key[i][0] = 0;
    else if (key.length()) {
      if (key.length() < 8 || key.length() > 64) { sendJson(r, "{\"ok\":false,\"err\":\"WiFi key must be 8\\u201364 characters\"}"); return; }
      strlcpy(c.key[i], key.c_str(), sizeof(c.key[i]));
    }
    snprintf(k, sizeof(k), "e%d", i + 1); c.en[i] = parg(r, k) == "1";
    if (c.en[i] && !c.ssid[i][0]) { sendJson(r, "{\"ok\":false,\"err\":\"Enabled network needs an SSID\"}"); return; }
  }
  String dev = parg(r, "dev"), srv = parg(r, "srv"), tok = parg(r, "tok");
  String d2; for (size_t i = 0; i < dev.length() && d2.length() < 23; i++) { char ch = dev[i]; if (isalnum((unsigned char)ch) || ch == '-' || ch == '_' || ch == ' ') d2 += ch; }
  strlcpy(c.dev, d2.length() ? d2.c_str() : "hapticdc", sizeof(c.dev));
  srv.trim(); while (srv.endsWith("/")) srv.remove(srv.length() - 1);
  if (srv.length() && (!srv.startsWith("https://") || srv.length() > 95)) { sendJson(r, "{\"ok\":false,\"err\":\"Server URL must start with https://\"}"); return; }
  strlcpy(c.server, srv.c_str(), sizeof(c.server));
  if (parg(r, "xt") == "1") c.token[0] = 0;
  else if (tok.length()) {
    if (tok.length() > 70) { sendJson(r, "{\"ok\":false,\"err\":\"Token too long\"}"); return; }
    strlcpy(c.token, tok.c_str(), sizeof(c.token));
  }
  c.relay = parg(r, "rel") == "1";            // may be on with blank URL/token: it then simply stays inactive
  if (!saveNetCfg(c)) { sendJson(r, "{\"ok\":false,\"err\":\"Could not store the settings in flash (NVS full?) \\u2014 see the serial monitor; try Tools > Erase All Flash once.\"}"); return; }
  sendJson(r, "{\"ok\":true}");
}

// WiFi mode changes happen in loop() (netStep), never inside the web handlers.
enum { NT_IDLE = 0, NT_RUN = 1, NT_OK = 2, NT_FAIL = 3 };
static volatile int  ntState = NT_IDLE;
static volatile int  ntIdx = 0;
static uint32_t      ntStart = 0;
static char          ntMsg[112] = "";
static volatile bool scanReq = false;

static void handleNetScan(AsyncWebServerRequest* r) {
  if (arg(r, "go") == "1") { scanReq = true; sendJson(r, "{\"state\":\"scanning\"}"); return; }
  int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_RUNNING || scanReq) { sendJson(r, "{\"state\":\"scanning\"}"); return; }
  if (n < 0) { sendJson(r, "{\"state\":\"idle\",\"nets\":[]}"); return; }
  String j = "{\"state\":\"done\",\"nets\":[";
  for (int i = 0; i < n && i < 24; i++) {
    if (i) j += ",";
    j += String("{\"s\":\"") + jsonEsc(WiFi.SSID(i)) + "\",\"r\":" + WiFi.RSSI(i) + "}";
  }
  j += "]}";
  WiFi.scanDelete();
  sendJson(r, j);
}

static void handleNetTest(AsyncWebServerRequest* r) {
  int n = arg(r, "n").toInt();
  NetCfg c = getNet();
  if (operatingMode != MODE_WIFI) { sendJson(r, "{\"ok\":false,\"err\":\"Test only works in AP mode (hold BOOT 2 s). You are already connected to a network.\"}"); return; }
  if ((n != 1 && n != 2) || !c.ssid[n - 1][0]) { sendJson(r, "{\"ok\":false,\"err\":\"Save the SSID first\"}"); return; }
  if (ntState == NT_RUN) { sendJson(r, "{\"ok\":false,\"err\":\"A test is already running\"}"); return; }
  strlcpy(ntMsg, "Connecting…", sizeof(ntMsg));
  ntIdx = n; ntStart = 0; ntState = NT_RUN;
  sendJson(r, "{\"ok\":true}");
}

static void handleNetStatus(AsyncWebServerRequest* r) {
  sendJson(r, String("{\"state\":") + (int)ntState + ",\"msg\":\"" + jsonEsc(ntMsg) + "\"}");
}

static void netStep() {                                    // called from loop(), AP mode only
  if (scanReq) { scanReq = false; WiFi.scanDelete(); WiFi.scanNetworks(true); }
  if (operatingMode != MODE_WIFI || ntState != NT_RUN) return;
  if (!ntStart) {
    NetCfg c = getNet(); int i = ntIdx - 1;
    WiFi.mode(WIFI_AP_STA);
    WiFi.begin(c.ssid[i], c.key[i][0] ? c.key[i] : nullptr);
    ntStart = millis() | 1;
    return;
  }
  if (WiFi.status() == WL_CONNECTED) {
    snprintf(ntMsg, sizeof(ntMsg), "Connected — IP %s, signal %d dBm. This network works.", WiFi.localIP().toString().c_str(), WiFi.RSSI());
    ntState = NT_OK;
    WiFi.disconnect(false); WiFi.mode(WIFI_AP);
  } else if (millis() - ntStart > 15000) {
    wl_status_t st = WiFi.status();
    snprintf(ntMsg, sizeof(ntMsg), "%s", st == WL_NO_SSID_AVAIL ? "Network not found (out of range / wrong name)." :
                                      st == WL_CONNECT_FAILED ? "Connection refused — check the WiFi key." : "Could not connect in 15 s.");
    ntState = NT_FAIL;
    WiFi.disconnect(false); WiFi.mode(WIFI_AP);
  }
}

// ---- Web password (HTTP Basic, user "admin") — protects the AP page AND the LAN page -------------
// Default password = "haptic1234" until you change it on the page. Stored in NVS (namespace "net2").
// BOOT held 10 s resets it to the default (recovery). NOTE: Basic auth over plain HTTP can be sniffed on a LAN.

static void loadAuth() {
  Preferences p;
  if (p.begin("net2", true)) {
    char b[33] = "";
    if (p.getString("pw", b, sizeof(b)) && strlen(b) >= 4) strlcpy(webPass, b, sizeof(webPass));
    webAuthOn = p.getUChar("au", 1) ? 1 : 0;
    p.end();
  }
}
static bool saveAuth(const char* pw, uint8_t on) {
  Preferences p;
  if (!p.begin("net2", false)) return false;
  p.putString("pw", pw); p.putUChar("au", on);
  p.end();
  Preferences q; char b[33] = "";
  bool ok = q.begin("net2", true) && q.getString("pw", b, sizeof(b)) == strlen(pw) && !strcmp(b, pw) && q.getUChar("au", 9) == on;
  q.end();
  return ok;
}
static void resetWebAuth() { saveAuth(WEB_PASS_DEFAULT, 1); Serial.println("AUTH: web password reset to the default (BOOT held 10 s)"); }

static void handleSetAuth(AsyncWebServerRequest* r) {
  String pw = parg(r, "pw"); bool on = parg(r, "on") == "1";
  const char* use = webPass;
  if (pw.length()) {
    if (pw.length() < 4 || pw.length() > 32) { sendJson(r, "{\"ok\":false,\"err\":\"Password must be 4\\u201332 characters\"}"); return; }
    for (size_t i = 0; i < pw.length(); i++) if ((uint8_t)pw[i] < 0x21 || (uint8_t)pw[i] > 0x7e) { sendJson(r, "{\"ok\":false,\"err\":\"Use visible ASCII characters, no spaces\"}"); return; }
    use = pw.c_str();
  }
  if (!saveAuth(use, on ? 1 : 0)) { sendJson(r, "{\"ok\":false,\"err\":\"Could not store the password in flash\"}"); return; }
  Serial.println("AUTH: password settings saved (apply after reboot)");
  sendJson(r, "{\"ok\":true}");
}

static void startWeb(bool apMode) {
  if (apMode) {
    WiFi.mode(WIFI_AP);
    WiFi.softAP(AP_SSID, AP_PASS, AP_CHANNEL, 0, AP_MAX_CONN);
    Serial.printf("WiFi: AP \"%s\" pass \"%s\" → http://%s/\n", AP_SSID, AP_PASS, WiFi.softAPIP().toString().c_str());
  } else {
    if (MDNS.begin("hapticdc")) { MDNS.addService("http", "tcp", 80); Serial.println("WiFi: also reachable as http://hapticdc.local/ (if your network/phone supports mDNS)"); }
    Serial.printf("WiFi: web UI on your network → http://%s/\n", WiFi.localIP().toString().c_str());
  }
  loadAuth();
  authMw.setUsername(WEB_USER); authMw.setPassword(webPass);
  authMw.setAuthType(webAuthOn ? AsyncAuthType::AUTH_BASIC : AsyncAuthType::AUTH_NONE);
  server.addMiddleware(&authMw);
  Serial.printf("AUTH: web password %s (user \"%s\"%s)\n", webAuthOn ? "ON" : "OFF", WEB_USER, !strcmp(webPass, WEB_PASS_DEFAULT) ? ", DEFAULT password — change it" : "");

  WiFi.onEvent([](arduino_event_id_t ev, arduino_event_info_t) {
    if (ev == ARDUINO_EVENT_WIFI_AP_STACONNECTED)         Serial.println("WIFI: client joined the AP");
    else if (ev == ARDUINO_EVENT_WIFI_AP_STADISCONNECTED) Serial.println("WIFI: client left the AP");
  });
  ws.onEvent(onWsEvent);
  server.addHandler(&ws);
  server.on("/", HTTP_GET, [](AsyncWebServerRequest* r) {
    uint32_t t0 = millis();
    Serial.printf("WEB: GET / from %s (heap %u KB free)\n", r->client()->remoteIP().toString().c_str(), (unsigned)(ESP.getFreeHeap() / 1024));
    AsyncWebServerResponse* res = r->beginResponse(200, "text/html", PAGE_GZ, PAGE_GZ_LEN);   // gzip, streamed from flash, no heap copy
    res->addHeader("Content-Encoding", "gzip");
    res->addHeader("Cache-Control", "no-cache");
    r->onDisconnect([t0]() { Serial.printf("WEB: / transfer finished after %u ms\n", (unsigned)(millis() - t0)); });
    r->send(res);
  });
  server.on("/status",      HTTP_GET, handleStatus);
  server.on("/cfg",         HTTP_GET, handleCfg);
  server.on("/synctime",    HTTP_GET, handleSyncTime);
  server.on("/reboot",      HTTP_GET, handleReboot);
  server.on("/sethaptic",   HTTP_GET, handleSetHaptic);
  server.on("/setmotorcap", HTTP_GET, handleSetMotorCap);
  server.on("/setrecord",   HTTP_GET, handleSetRecord);
  server.on("/setauto",     HTTP_GET, handleSetAuto);
  server.on("/recordctl",   HTTP_GET, handleRecordCtl);
  server.on("/files",       HTTP_GET, handleFiles);
  server.on("/download",    HTTP_GET, handleDownload);
  server.on("/delete",      HTTP_GET, handleDelete);
  server.on("/netcfg",      HTTP_GET, handleNetCfg);
  server.on("/setnet",      HTTP_POST, handleSetNet);
  server.on("/netscan",     HTTP_GET, handleNetScan);
  server.on("/nettest",     HTTP_GET, handleNetTest);
  server.on("/netstatus",   HTTP_GET, handleNetStatus);
  server.on("/setauth",     HTTP_POST, handleSetAuth);
  server.on("/favicon.ico", HTTP_GET, [](AsyncWebServerRequest* r) { r->send(204); });
  server.onNotFound([](AsyncWebServerRequest* r) { Serial.printf("WEB: 404 %s\n", r->url().c_str()); r->send(404, "text/plain", "Not found"); });
  server.begin();
  Serial.println("WEB: server started.");
}

// ==========================================================================
// 15. SETUP / LOOP
// ==========================================================================
void setup() {
  motorsInit();                                    // stop pulses FIRST (MDDS30 power-up rule)
  Serial.begin(115200);
  vTaskPrioritySet(nullptr, CONTROL_PRIO);         // loop() = control task
  Serial.println("\n=== HapticDC v2 (ESP32-S3) ===");
  Serial.printf("PSRAM: %u KB free\n", (unsigned)(ESP.getFreePsram() / 1024));
  if (!ESP.getFreePsram()) Serial.println("WARN: PSRAM not enabled — set Tools > PSRAM > OPI PSRAM (log buffer falls back to 4 KB heap).");

  // Quiet the SD driver while polling for a card that isn't there.
  const char* noisy[] = { "sdmmc_common", "sdmmc_cmd", "sdmmc_init", "sdmmc_sd", "sdmmc_req", "vfs_fat_sdmmc", "diskio_sdmmc", "sdspi_host" };
  for (auto t : noisy) esp_log_level_set(t, ESP_LOG_NONE);

  i2cMtx    = xSemaphoreCreateMutex();
  recReqMtx = xSemaphoreCreateMutex();
  recDone   = xSemaphoreCreateBinary();
  recQ      = xQueueCreate(8, sizeof(RecReq));

  pinMode(BOOT_BTN_PIN, INPUT_PULLUP);
  loadConfig();
  loadNetCfg();
  { nvs_stats_t st; if (nvs_get_stats(nullptr, &st) == ESP_OK) Serial.printf("NVS: %u of %u entries used, %u free\n", (unsigned)st.used_entries, (unsigned)st.total_entries, (unsigned)st.free_entries); }
  { NetCfg n = getNet(); Serial.printf("NET: loaded — SSID-1 %s/%s, SSID-2 %s/%s, remote %s, server %s, token %s\n", n.ssid[0][0] ? n.ssid[0] : "-", n.en[0] ? "on" : "off", n.ssid[1][0] ? n.ssid[1] : "-", n.en[1] ? "on" : "off", n.relay ? "on" : "off", n.server[0] ? "set" : "-", n.token[0] ? "set" : "-"); }
  initRTC();

  xTaskCreatePinnedToCore(pzemTaskFn,      "pzem",   4096, nullptr, PZEM_PRIO,   nullptr, 0);
  xTaskCreatePinnedToCore(loggerTaskFn,    "logger", 8192, nullptr, LOGGER_PRIO, nullptr, 0);

  int boot = readBootMode();                       // flag auto-clears: every reboot → BT search
  if (boot == BOOT_BT) {
    operatingMode = MODE_BLUETOOTH;
    Serial.println("MODE: BLUETOOTH — searching for the Xbox pad (60 s). Hold sync to pair. No WiFi in this mode.");
    xbox.begin(0, 3);                              // BLE task on core 0 (see XboxBle.h)
    btSearchStart = millis();
  } else {
    bool sta = (boot == BOOT_CHAIN) && connectStaChain();   // BOOT_AP skips the chain
    if (sta) {
      operatingMode = MODE_STA;
      Serial.println("MODE: STA — joined your WiFi: same web UI at this IP (Bluetooth off). Hold BOOT 2 s for the access point.");
      startWeb(false);
      xTaskCreatePinnedToCore(telemetryTaskFn, "telem", 4096, nullptr, TELEM_PRIO, nullptr, 0);
      NetCfg n = getNet();
      if (n.relay && n.server[0] && n.token[0]) {
        Serial.println("RELAY: remote file access enabled — starting.");
        xTaskCreatePinnedToCore(relayTaskFn, "relay", 16384, nullptr, 1, nullptr, 0);
      } else Serial.println("RELAY: off (needs enabled + server URL + token).");
    } else {
      operatingMode = MODE_WIFI;
      Serial.println("MODE: AP — access point + web UI (Bluetooth off). Reboot to search for the pad again.");
      startWeb(true);
      xTaskCreatePinnedToCore(telemetryTaskFn, "telem", 4096, nullptr, TELEM_PRIO, nullptr, 0);
    }
  }
}

void loop() {
  controlStep();
  statusLedTask();
  netStep();
  {
    uint32_t held = bootBtnHeldMs();
    if (held >= BOOT_BTN_RESET_MS) { resetWebAuth(); requestApModeAndRestart(); }                 // never returns
    else if (operatingMode != MODE_WIFI && held >= BOOT_BTN_HOLD_MS) requestApModeAndRestart();  // never returns
  }
  if (operatingMode == MODE_STA) {                       // WiFi gone for a long time → re-run the boot chain
    static uint32_t lostSince = 0;
    if (WiFi.status() == WL_CONNECTED) lostSince = 0;
    else if (!lostSince) lostSince = millis();
    else if (millis() - lostSince > STA_LOST_RESTART_MS) requestWifiModeAndRestart();
  }

  // 60 s search window — only before the first ever connection
  if (operatingMode == MODE_BLUETOOTH && !everConnected && millis() - btSearchStart >= BT_SEARCH_TIMEOUT_MS)
    requestWifiModeAndRestart();                   // → WiFi chain; never returns

  if (rebootAtMs && millis() >= rebootAtMs) {
    if (rebootToWifi) requestWifiModeAndRestart();   // → WiFi chain now (no pad search); never returns
    stopAllMotors();
    delay(50);
    ESP.restart();
  }
  vTaskDelay(pdMS_TO_TICKS(5));                    // 200 Hz control loop; lets BT task run
}
