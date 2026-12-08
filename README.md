# HapticDC — ESP32-S3 version

Xbox-controller haptic motor control + PZEM-017 data logger, rewritten for the
**ESP32-S3 N16R8** (GOOUUU ESP32-S3-CAM board, camera unused).
Sketch folder: [`HapticDC/`](HapticDC/) — `HapticDC.ino`, `XboxBle.h`, `webpage.h`, `partitions.csv`.

> **Status:** written against the ESP32 Arduino core 3.x / NimBLE-Arduino 2.x / ESPAsyncWebServer APIs and
> syntax-checked, but **not yet compiled or run on hardware**. The Xbox BLE byte layouts in `XboxBle.h` are
> from the public Xbox-over-BLE HID format and are **unverified on your pad** (see "Xbox controller" below). Expect to fix small API mismatches
> on first build; test with motors disconnected first.

## What changed vs. the WROOM version

| Old | New |
|---|---|
| Bluepad32 + BT *or* WiFi, 60 s search → reboot into WiFi | Own Xbox BLE driver (`XboxBle.h`, NimBLE) — **no Bluepad32**, so the stock Espressif core and custom partitions work. Same exclusive modes as before (see below) |
| Blocking `WebServer`, one HTTP request per slider tick, 2 s status polling | Async server + **WebSocket**: 40 ms control frames, telemetry pushed 5×/s, RTT badge on the page |
| Everything in `loop()`; SPIFFS writes could stall motors | FreeRTOS tasks: control (core 1), PZEM / logger / telemetry (core 0) |
| SPIFFS only | **microSD** (auto-detected, hot-insert) → falls back to 9.9 MB internal LittleFS |
| 4 MB flash layout | 16 MB layout: 2×3 MB app (OTA-capable) + 9.9 MB FS; PSRAM used for the log buffer |
| RTC read per CSV row | RTC → system clock once (phase-locked), rows use `gettimeofday()` (real ms), hourly resync |
| PZEM polled at 2 Hz | 10 Hz |

## Modes (one radio job at a time)

```
Power on ─► BLUETOOTH MODE: scan for the Xbox pad up to 60 s  (no WiFi, no web server)
              │ pad found → stay here; the pad auto-reconnects if the link drops
              │ no pad in 60 s → restart
              ▼
            WIFI MODE: access point + web UI                  (Bluetooth completely off)
              │ web "Reboot" button or power cycle
              ▼
            plain restart → Bluetooth search again
```

The mode flag is cleared as soon as it is read, so *any* reboot starts with the Bluetooth search.
PZEM, RTC, SD/flash logging and the motor power caps work in both modes. NeoPixel: blue blink = searching,
green = pad connected, cyan = WiFi mode, red = recording, amber = paused.
Failsafes: web input older than 300 ms → motors 0; pad link loss (2 s BLE timeout) → motors 0.
Max-power caps apply to both control paths at one choke point.

## Pin map (all digital use — unaffected by WiFi/BT)

| Function | GPIO | Notes |
|---|---|---|
| DS3231 SDA / SCL | 1 / 2 | the board's QWIIC header |
| PZEM-017 RS485 RX / TX | 5 / 4 | UART1, 9600 8N2. RX ← converter TXD, TX → converter RXD |
| Motor 1 (MDDS30 **PWM** → AN1) | 21 | 20 kHz, locked anti-phase, DIP `10100011` |
| Motor 2 (MDDRC10 RC1) | 47 | |
| Motor 3 (MDDRC10 RC2) | 14 | |
| microSD CLK / CMD / D0 | 39 / 38 / 40 | fixed on the PCB, SD_MMC **1-bit** mode |
| Status NeoPixel | 48 | blue blink = no pad, green = pad, red = recording, amber = paused |
| Serial monitor | 43 / 44 | CH343 USB port, 115200 |

Avoided on purpose: 0/3/45/46 (strapping), 19/20 (native USB), 26–32 (flash), 35–37 (octal PSRAM), 38–40 (SD).
GPIO 4–18 (except 14) are camera pins — the motor outputs deliberately avoid them, because a fitted camera drives 6 (VSYNC), 7 (HREF) and 15 (XCLK).
Spare: 41, 42. ADC2 (GPIO 11–20) is irrelevant — `analogRead()` is never used.

## Arduino IDE setup

Bluepad32 is **not used any more** (its 4.1.0 board package hides custom partitions, and v5 beta has no Arduino
Boards Manager package yet), so this builds on the normal Espressif core:

1. Boards Manager → **esp32 by Espressif Systems**, version **3.x**.
2. Libraries: **NimBLE-Arduino ≥ 2.0** (h2zero), **RTClib** (Adafruit), **ESPAsyncWebServer ≥ 3.7** + **AsyncTCP ≥ 3.3**
   from the **ESP32Async** organisation (or the recent mathieucarbou forks). **Remove the old `me-no-dev` copies** — with
   core 3.x they crash at start-up: `assert failed: tcp_alloc … Required to lock TCPIP core functionality!`.
3. Board **ESP32S3 Dev Module**, then:
   - Flash Size **16MB (128Mb)**, Flash Mode QIO 80 MHz
   - PSRAM **OPI PSRAM** (N16R8 = octal)
   - Partition Scheme **Custom** — appears when `partitions.csv` is in the sketch folder
     (otherwise pick *16M Flash (3MB APP/9.9MB FATFS)*; the sketch then uses whatever data partition exists,
     LittleFS mounts the first `spiffs`/`ffat`-type partition — check the serial log says `LittleFS mounted`)
   - USB CDC On Boot **Disabled** (serial goes through the CH343 / UART0)
4. Upload, open the serial monitor at 115200.

## Xbox controller (direct BLE, model 1914)

* **First pairing:** hold the sync button on the top edge until the Xbox logo flashes fast. The serial log shows
  `XBOX: found … connecting` then `XBOX: connected — 1 input subscription(s), rumble ready`. The bond is stored in
  NVS; afterwards just switch the pad on (it reconnects within a few seconds). Set `XBOX_FORGET_BONDS_ON_BOOT 1`
  in `XboxBle.h` for one boot to wipe the bond.
* **Needs controller firmware v5+** (BLE). Older firmware is classic Bluetooth, which the S3 cannot do at all.
* **Verify on first run:** set `XBOX_DEBUG 1` in `XboxBle.h`; every raw input report is dumped as hex. Check that
  A/B/X/Y/LB, the right stick and rumble behave. If something is off, only `parseReport()` (offsets) and
  `sendRumble()` (rumble payload) need changing — nothing else in the sketch depends on the byte layout.
* **Failsafe:** link loss is caught by a 2 s BLE supervision timeout. There is deliberately no "no data for 5 s"
  timer any more, because the pad only notifies on change and a steadily held button would look silent.
* The pad's LED can't be controlled over BLE, so recording feedback is rumble-only
  (start = 2 pulses, stop = 3 light pulses, error = 5 s strong pulsing).

## Using it

* Power on with the pad switched on (or in pairing mode). If no pad is found in 60 s the board restarts into WiFi mode:
  AP `XboxHapticLogger` / `haptic1234` → <http://192.168.4.1/> (type the `http://`).
* Pair the Xbox pad once (see above); pairing is remembered.
* Header badges (WiFi mode): **live / reconnecting** and the round-trip **ms** (should sit well under 60 ms).
* First use: press **Sync time** (DS3231 stores browser wall-clock time).
* Recording: Start/Pause/Stop on the page, or pad **A / B / LB**. Files are `YYYYMMDD-HHMMSS.csv`
* **Autosave** (`AUTOSAVE_ENABLED`, `AUTOSAVE_MS` = 30 s): while recording, the CSV is closed and re-opened every 30 s so the file is committed to the card. Set `AUTOSAVE_ENABLED 0` to disable.
* **Hold pad B for 10 s** (Bluetooth mode only, `PAD_REBOOT_HOLD_MS`): stops recording and motors, rumbles the pad, then reboots into the pad search.
  on the SD card if detected, else internal flash. The files table tags each file `SD` / `FLASH`.
  A card inserted while idle is picked up within ~4 s; a recording already started on flash stays on flash.

## Notes / things to verify on the bench

* **PZEM-017 shunt:** factory default range is 100 A, which matches your shunt — nothing to program.
  Haptic A/W maxima are validated against 100 A / 30 kW.
* **MDDS30** runs in PWM mode (locked anti-phase, 50 % = stop): DIP SW1–8 = `10100011` (SW1 up, SW2 down, SW3 up, SW4 down = independent left, SW5–6 down, SW7–8 up), signal on AN1 only (AN2 and NC left open; left motor terminal), common GND, press RESET after changing the DIP.
* **SD removal** is detected on the next access (idle probe every 2 s, or a failed write, which ends the recording with an error and the pad's error rumble).
* Downloads are streamed from the async task; the control loop is unaffected, but a very large download can delay other web traffic.
