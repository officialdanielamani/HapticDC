# HapticDC — ESP32-S3 version

Xbox-controller haptic motor control + PZEM-017 data logger, rewritten for the
**ESP32-S3 N16R8** (GOOUUU ESP32-S3-CAM board, camera unused).
Sketch folder: [`HapticDC/`](HapticDC/) — `HapticDC.ino`, `XboxBle.h`, `webpage.h` (page source), `webpage_gz.h` (generated, what the board serves), `partitions.csv`.
**After editing `webpage.h`, run `python3 tools/make_webpage_gz.py`** to regenerate `webpage_gz.h`.
Remote-file relay server (Docker): [`server/`](server/).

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
            WIFI CHAIN (whenever SSID-1 or SSID-2 is enabled):
              SSID-1 in range? connect (12 s)  →  else SSID-2  →  else ↓
              │ connected                                │ nothing available / not configured
              ▼                                          ▼
            STA MODE: same web UI at the board's        AP MODE: access point + web UI
            LAN IP (+ optional remote file relay      (control, recording, settings;
             that dials OUT to your server)             Bluetooth off)
              │                                          │
              │ hold BOOT 2 s → AP mode                  │ web "Reboot" button or power cycle
              ▼                                          ▼
            (power cycle → Bluetooth search)            plain restart → Bluetooth search again
```

The mode flag is cleared as soon as it is read, so *any* reboot starts with the Bluetooth search.
PZEM, RTC, SD/flash logging and the motor power caps work in every mode. NeoPixel: blue blink = searching,
green = pad connected, cyan = AP mode, magenta = joined your WiFi (STA), red = recording, amber = paused.
Failsafes: web input older than 300 ms → motors 0; pad link loss (2 s BLE timeout) → motors 0.
Max-power caps apply to both control paths at one choke point.

**Reboot & join WiFi** (AP page, next to Reboot) restarts straight into the WiFi chain, skipping the 60 s pad search — use it to test your network settings. A plain *Reboot* always searches for the pad first.

**BOOT button (GPIO0):** hold it for 2 s *after the board has started* (in Bluetooth search or STA mode) to restart straight
into AP mode; hold it **10 s** to also reset the web password to the default. GPIO0 is a strapping pin — never hold it while
powering up or pressing reset (that enters the serial bootloader).

**Web password:** the page (AP and LAN) asks for HTTP Basic login — user `admin`, default password `haptic1234`. Change it in
*Network & remote files → Web password* (applies after a reboot); it can also be switched off there. Basic auth over plain HTTP
can be sniffed on a shared LAN, so use a unique password and keep the board off untrusted networks.

**STA mode** serves the same page (motor control, recording, files, settings) at the IP printed in the serial monitor, and as
`http://hapticdc.local/` where mDNS works. The remote file relay (below) runs in addition when enabled.

## Remote file access (WiFi client + Docker relay + Cloudflare Tunnel)

```
Browser (anywhere) ─HTTPS─► Cloudflare ─your existing tunnel─► relay container (your Celeron)
                                                      ▲
ESP32 (office WiFi) ── outbound HTTPS long-poll ──────┘   files stay on the SD card / flash
```

The relay itself needs no incoming connection: the ESP32 polls `POST /api/device/poll` (25 s hold, sends a heartbeat with IP, SSID,
RSSI, V/A/W, storage); the server answers with a job — `list` or `get <name> <offset> <length>` (read-only), or `ap` (the page's *Reboot into AP mode* button: restarts the board into its settings access point) — and streams the
bytes through to your browser in 2 MiB pieces (HTTP Range supported). Nothing is stored on the server. The file being recorded
is listed but locked until the recording stops.

**Live view and remote settings (no motor control — it would lag).** Select a device on the server page to get:
- *Live values* — V, A, W and haptic % with sparklines. While the page is open the relay switches the device to ~1 s polling (back to the 25 s hold a few seconds after you close it).
- *Recording trigger* — trigger option (fixed interval / on value change), interval, trigger voltage / ampere / watt; *Load current* reads them from the board, *Save trigger* writes and stores them in its flash.
- *SSID-2 (backup WiFi)* — enable, name and write-only key (blank keeps the stored key). Sent over the tunnel hex-encoded, never logged or stored on the server; applies after the board's next reboot.
- *Auto-record* — see below.
- *File list* — 5 / 10 / 25 per page with paging, sortable by name, size or storage. Tick files and press *Download selected as ZIP*: the browser fetches each file (resuming after connection drops) into its Cache Storage, builds the ZIP locally and saves it; cached copies are reused and expire after 6 h.
Extra job ops: `getcfg`, `setrec`, `setauto`, `setssid2`.

**Auto-record (Bluetooth mode only).** Set on the AP / LAN page (*Recording* card) or on the server page. When enabled, the CSV starts by itself once the PZEM current is ≥ *start A* and stops once it has been ≤ *stop A* for more than *stop delay* seconds (any rise above the stop level restarts that timer, so pauses between motor runs stay in one file). The last *pre-record* seconds (0–10, default 5) before the trigger are written at the start of the file. The pad's A / B buttons still work; after a manual stop, auto-record waits until the current falls to the stop level before it can start again. The pad gives the normal start / stop rumble. Example: start 0.5 A, stop 0.5 A, delay 30 s, pre-record 5 s. Defaults: off.

**1 — Server** (`server/`)
1. On the Celeron: `cd server && cp .env.example .env`, edit it (admin password, one token per device from
   `openssl rand -hex 24`), then `docker compose up -d --build`. The relay listens on `127.0.0.1:8000` only.
2. In your **existing** Cloudflare Tunnel add a public hostname (e.g. `files.example.com`) → service
   `http://localhost:8000` (cloudflared on the host). If cloudflared runs in a container, join its Docker network
   (commented `networks` block in `docker-compose.yml`) and use `http://hapticdc-relay:8000` instead.
3. Open `https://files.example.com`, log in with `ADMIN_USER` / `ADMIN_PASS`. Optionally also put Cloudflare Access in front.

**2 — ESP32** (AP mode page → *Network & remote files*)
* SSID-1 / SSID-2 (+ keys, enable switches, *Scan*, *Test*), server URL `https://files.example.com`, the device token
  from `.env`, a device name, *Remote file access: enabled* → **Save**, then **Reboot**.
* Keys and the token are stored in NVS and are never sent back to the page (empty field = keep).
* The boot chain runs whenever at least one SSID is enabled. Remote file access is optional: with it off, or with the URL / token blank, the board still joins your WiFi and serves the page on your LAN; the relay starts only when *enabled + server URL + token* are all set. *Scan* works in both modes; *Test* only in AP mode.
* Hidden SSIDs are not supported (the board only tries networks it can see in a scan).

**TLS verification:** by default the ESP32 encrypts but does **not** verify the server certificate (`RELAY_CA_PEM` is empty in
the sketch). To verify, paste the PEM of the root CA that signs your hostname's certificate chain into `RELAY_CA_PEM`
(`openssl s_client -showcerts -connect files.example.com:443`, take the last certificate in the chain, or the matching public root).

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
