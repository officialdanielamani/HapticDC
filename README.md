# HapticDC — ESP32-S3 version

Xbox-controller haptic motor control + PZEM-017 data logger, rewritten for the
**ESP32-S3 N16R8** (GOOUUU ESP32-S3-CAM board, camera unused).
Sketch folder: [`HapticDC/`](HapticDC/) — `HapticDC.ino`, `webpage.h`, `partitions.csv`.

> **Status:** written against the ESP32 Arduino core 3.x / Bluepad32 / ESPAsyncWebServer APIs and
> syntax-checked, but **not yet compiled or run on hardware**. Expect to fix small API mismatches
> on first build; test with motors disconnected first.

## What changed vs. the WROOM version

| Old | New |
|---|---|
| BT *or* WiFi, 60 s search → reboot into WiFi | BLE controller **and** WiFi AP run together; no reboot dance |
| Blocking `WebServer`, one HTTP request per slider tick, 2 s status polling | Async server + **WebSocket**: 40 ms control frames, telemetry pushed 5×/s, RTT badge on the page |
| Everything in `loop()`; SPIFFS writes could stall motors | FreeRTOS tasks: control (core 1), PZEM / logger / telemetry (core 0) |
| SPIFFS only | **microSD** (auto-detected, hot-insert) → falls back to 9.9 MB internal LittleFS |
| 4 MB flash layout | 16 MB layout: 2×3 MB app (OTA-capable) + 9.9 MB FS; PSRAM used for the log buffer |
| RTC read per CSV row | RTC → system clock once (phase-locked), rows use `gettimeofday()` (real ms), hourly resync |
| PZEM polled at 2 Hz | 10 Hz |

Both input paths share one arbiter: if the Xbox pad is deflected/pressed it owns the motors, otherwise
fresh web input (< 300 ms old) is used, otherwise stop. The web page shows a banner when the pad has control.
Max-power caps (per motor) still apply to both paths at one choke point.

## Pin map (all digital use — unaffected by WiFi/BT)

| Function | GPIO | Notes |
|---|---|---|
| DS3231 SDA / SCL | 1 / 2 | the board's QWIIC header |
| PZEM-017 RS485 RX / TX | 5 / 4 | UART1, 9600 8N2. RX ← converter TXD, TX → converter RXD |
| Motor 1 (MDDS30 RC) | 6 | |
| Motor 2 (MDDRC10 RC1) | 7 | |
| Motor 3 (MDDRC10 RC2) | 15 | |
| microSD CLK / CMD / D0 | 39 / 38 / 40 | fixed on the PCB, SD_MMC **1-bit** mode |
| Status NeoPixel | 48 | blue blink = no pad, green = pad, red = recording, amber = paused |
| Serial monitor | 43 / 44 | CH343 USB port, 115200 |

Avoided on purpose: 0/3/45/46 (strapping), 19/20 (native USB), 26–32 (flash), 35–37 (octal PSRAM), 38–40 (SD).
GPIO 4–18 are the camera-connector pins; they are only free because **no camera is fitted**.
Spare: 8–14, 16–18. ADC2 (GPIO 11–20) is irrelevant — `analogRead()` is never used.

## Arduino IDE setup

1. Boards Manager URL (Bluepad32 package):
   `https://raw.githubusercontent.com/ricardoquesada/esp32-arduino-lib-builder/master/bluepad32_files/package_esp32_bluepad32_index.json`
   → install **ESP32 + Bluepad32** (needs a version with ESP32-S3 + core 3.x; S3 supports BLE pads only — Xbox Series pads with firmware v5+ are BLE).
2. Libraries: **RTClib** (Adafruit), **ESP Async WebServer** + **Async TCP** (mathieucarbou or ESP32Async forks).
3. Board: an *ESP32-S3 Dev Module* from the Bluepad32 section, then:
   - Flash Size **16MB**, Flash Mode QIO 80 MHz
   - PSRAM **OPI PSRAM** (N16R8 = octal)
   - Partition Scheme **Custom** (uses `partitions.csv` from the sketch folder)
   - USB CDC On Boot **Disabled** (serial goes through the CH343 / UART0)
4. Upload, open the serial monitor at 115200.

## Using it

* WiFi AP `XboxHapticLogger` / `haptic1234` → <http://192.168.4.1/>
* Hold the Xbox pairing button; pairing is remembered.
* Header badges: **live / reconnecting**, round-trip **ms** (should sit well under 60 ms), **controller** state.
* First use: press **Sync time** (DS3231 stores browser wall-clock time).
* Recording: Start/Pause/Stop on the page, or pad **A / B / LB**. Files are `YYYYMMDD-HHMMSS.csv`
  on the SD card if detected, else internal flash. The files table tags each file `SD` / `FLASH`.
  A card inserted while idle is picked up within ~4 s; a recording already started on flash stays on flash.

## Notes / things to verify on the bench

* **PZEM-017 shunt:** factory default range is 100 A, which matches your shunt — nothing to program.
  Haptic A/W maxima are validated against 100 A / 30 kW.
* **MDDS30** still needs a valid stop pulse at its power-up: power the ESP32 first, or reset the driver after boot (DIP: RC + independent mode).
* **Pad + WiFi coexistence** shares one 2.4 GHz radio. If rumble/pad latency feels worse with a phone connected, set `AP_CHANNEL` and keep the phone close; BLE and WiFi coexist fine on the S3 but this is the first thing to measure.
* **SD removal** is detected on the next access (idle probe every 2 s, or a failed write, which ends the recording with an error and the pad's error rumble).
* Downloads are streamed from the async task; the control loop is unaffected, but a very large download can delay other web traffic.
