/*
 * XboxBle.h — minimal direct BLE driver for the Xbox Series X|S controller
 * (model 1914, firmware v5+ = Bluetooth LE HID). Replaces Bluepad32 so the
 * sketch builds on the stock Espressif arduino-esp32 core (custom partition
 * tables selectable) with only the NimBLE-Arduino library (>= 2.0).
 *
 * !! PROTOCOL STATUS: the byte layouts below (input report, rumble report) come
 * from the publicly documented Xbox-over-BLE HID format (as used by xpadneo and
 * other open drivers). They have NOT been verified on your hardware yet.
 * Set XBOX_DEBUG 1 to dump every raw input report as hex on the serial monitor;
 * if a button/axis is wrong, only parseReport() / sendRumble() need adjusting.
 *
 * How it works
 *   - A dedicated FreeRTOS task (core 0) scans for a BLE device named "Xbox…"
 *     that advertises the HID service (0x1812), connects, bonds (Just Works),
 *     subscribes to the HID input-report characteristic(s) and keeps the
 *     rumble (output report) characteristic.
 *   - Notifications are parsed in the NimBLE callback and stored under a
 *     spinlock; read() returns a copy. Nothing here ever blocks loop().
 *   - Rumble is posted as a request (latest wins) and sent by the BLE task
 *     with write-without-response, so the control loop never waits on radio.
 *   - Link loss is detected by the BLE supervision timeout (2 s), which
 *     triggers onDisconnect → pad state zeroed → motors follow web input/stop.
 *
 * Pairing: first time, hold the pad's sync button (top edge) until the Xbox
 * logo flashes fast. The bond is stored in NVS; afterwards just power the pad
 * on. To drop the bond set XBOX_FORGET_BONDS_ON_BOOT 1 for one boot.
 */
#pragma once
#include <Arduino.h>
#include <NimBLEDevice.h>

#ifndef XBOX_DEBUG
#define XBOX_DEBUG 0
#endif
#ifndef XBOX_FORGET_BONDS_ON_BOOT
#define XBOX_FORGET_BONDS_ON_BOOT 0
#endif

struct XboxPad {
  bool     connected = false;
  uint32_t stampMs   = 0;               // millis() of the last input report
  int16_t  lx = 0, ly = 0, rx = 0, ry = 0;   // ±512, up = negative (Bluepad32 convention)
  uint16_t lt = 0, rt = 0;              // 0..1023
  bool a = false, b = false, x = false, y = false;
  bool lb = false, rb = false, view = false, menu = false, guide = false;
};

class XboxBle : public NimBLEClientCallbacks {
 public:
  void begin(int core = 0, int prio = 3) {
    NimBLEDevice::init("HapticDC");
    NimBLEDevice::setSecurityAuth(true, false, true);          // bond, no MITM, LE secure conn
    NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT); // "Just Works"
#if XBOX_FORGET_BONDS_ON_BOOT
    NimBLEDevice::deleteAllBonds();
#endif
    xTaskCreatePinnedToCore(&XboxBle::thunk, "xbox", 6144, this, prio, nullptr, core);
  }

  XboxPad read() {
    portENTER_CRITICAL(&mux_); XboxPad c = pad_; portEXIT_CRITICAL(&mux_);
    return c;
  }
  bool connected() { return pad_.connected; }

  // Tell the driver a WiFi client is on the AP: BLE then scans in short, low-duty
  // bursts so the shared 2.4 GHz radio leaves enough airtime for the web UI.
  void setLowDuty(bool v) { lowDuty_ = v; }

  // Intensities 0..255 (like Bluepad32's playDualRumble). ms: pulse length.
  void rumble(uint8_t strong, uint8_t weak, uint16_t ms) {
    portENTER_CRITICAL(&mux_);
    rStrong_ = strong; rWeak_ = weak; rMs_ = ms; rSeq_++;
    portEXIT_CRITICAL(&mux_);
  }

  // NimBLEClientCallbacks (2.x signatures)
  void onConnect(NimBLEClient*) override {}
  void onDisconnect(NimBLEClient*, int reason) override {
    portENTER_CRITICAL(&mux_); pad_ = XboxPad(); portEXIT_CRITICAL(&mux_);
    Serial.printf("XBOX: disconnected (reason %d)\n", reason);
  }

 private:
  portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
  XboxPad pad_;
  NimBLEClient* client_ = nullptr;
  NimBLERemoteCharacteristic* out_ = nullptr;
  uint8_t  rStrong_ = 0, rWeak_ = 0; uint16_t rMs_ = 0;
  volatile uint32_t rSeq_ = 0; uint32_t rSent_ = 0;
  volatile bool lowDuty_ = false;

  static void thunk(void* p) { static_cast<XboxBle*>(p)->run(); }

  // ---- Input report (HID report ID 1), 16 bytes, little endian ------------
  //  0-1 LX  2-3 LY  4-5 RX  6-7 RY   u16, centre ≈ 32768, Y: up = low value
  //  8-9 LT  10-11 RT                 u16, 0..1023
  //  12  D-pad hat (0 none, 1..8 clockwise from up)
  //  13  buttons: A=0x01 B=0x02 X=0x08 Y=0x10 LB=0x40 RB=0x80
  //  14  buttons: View=0x01 Menu=0x08 Xbox=0x10 LS=0x20 RS=0x40
  //  15  Share (some firmwares only)
  void parseReport(const uint8_t* d, size_t n) {
#if XBOX_DEBUG
    char h[3 * 24 + 1]; size_t k = 0;
    for (size_t i = 0; i < n && i < 24; i++) k += snprintf(h + k, sizeof(h) - k, "%02X ", d[i]);
    Serial.printf("XBOX rx[%u]: %s\n", (unsigned)n, h);
#endif
    if (n < 15) return;                                         // not the input report
    auto u16 = [&](int i) -> int { return d[i] | (d[i + 1] << 8); };
    auto ax = [](int raw) -> int16_t { return (int16_t)constrain((raw - 32768) / 64, -512, 512); };
    XboxPad p;
    p.connected = true; p.stampMs = millis();
    p.lx = ax(u16(0)); p.ly = ax(u16(2)); p.rx = ax(u16(4)); p.ry = ax(u16(6));
    p.lt = u16(8); p.rt = u16(10);
    uint8_t b1 = d[13], b2 = d[14];
    p.a = b1 & 0x01; p.b = b1 & 0x02; p.x = b1 & 0x08; p.y = b1 & 0x10; p.lb = b1 & 0x40; p.rb = b1 & 0x80;
    p.view = b2 & 0x01; p.menu = b2 & 0x08; p.guide = b2 & 0x10;
    portENTER_CRITICAL(&mux_); pad_ = p; portEXIT_CRITICAL(&mux_);
  }

  // ---- Output report (HID report ID 3), payload without the ID byte ------
  //  0 enable bits (0x01 weak, 0x02 strong, 0x04 LT motor, 0x08 RT motor)
  //  1 LT magnitude  2 RT magnitude  3 strong magnitude  4 weak magnitude  (0..100 %)
  //  5 sustain (10 ms units)  6 release (10 ms units)  7 extra loops
  void sendRumble(uint8_t strong255, uint8_t weak255, uint16_t ms) {
    if (!out_) return;
    uint8_t buf[8] = { 0x03, 0, 0, (uint8_t)(strong255 * 100 / 255), (uint8_t)(weak255 * 100 / 255),
                       (uint8_t)constrain(ms / 10, 0, 255), 0, 0 };
    out_->writeValue(buf, sizeof(buf), false);                  // no response: never stalls
  }

  void cleanup() {
    out_ = nullptr;
    if (client_) { NimBLEDevice::deleteClient(client_); client_ = nullptr; }
  }

  bool connectOnce() {
    static uint32_t scans = 0;
    NimBLEScan* scan = NimBLEDevice::getScan();
    scan->setActiveScan(true);                                  // need the scan response (name)
    bool low = lowDuty_;
    scan->setInterval(low ? 160 : 100); scan->setWindow(low ? 30 : 60);   // ~19 % / 60 % duty
    NimBLEScanResults res = scan->getResults(low ? 1000 : 2500, false);   // blocking, this task only
    scans++;
    bool verbose = (scans <= 3 || scans % 10 == 0);             // don't spam the log forever
    if (verbose) Serial.printf("XBOX: scan #%u — %d BLE device(s) in range\n", (unsigned)scans, res.getCount());

    const NimBLEAdvertisedDevice* target = nullptr;
    for (int i = 0; i < res.getCount(); i++) {
      const NimBLEAdvertisedDevice* d = res.getDevice(i);
      bool hid  = d->isAdvertisingService(NimBLEUUID((uint16_t)0x1812));
      bool name = d->getName().find("Xbox") != std::string::npos;
      bool pad  = hid && d->getAppearance() == 0x03C4;          // HID "gamepad" appearance
      if (verbose)
        Serial.printf("  %s  rssi %d  \"%s\"  hid=%d appearance=0x%04X%s\n", d->getAddress().toString().c_str(),
                      d->getRSSI(), d->getName().c_str(), hid, d->getAppearance(), (name || pad) ? "  <== candidate" : "");
      if (!target && (name || pad)) target = d;
    }
    if (!target) return false;
    Serial.printf("XBOX: found %s — connecting\n", target->getAddress().toString().c_str());

    client_ = NimBLEDevice::createClient();
    client_->setClientCallbacks(this, false);
    client_->setConnectionParams(12, 24, 0, 200);               // 15-30 ms interval, 2 s supervision timeout
    client_->setConnectTimeout(5000);
    if (!client_->connect(target)) { Serial.println("XBOX: connect failed (pad not connectable — is it in pairing mode / already connected elsewhere?)"); cleanup(); return false; }
    Serial.println("XBOX: link up — securing (pairing/bonding)…");
    if (!client_->secureConnection()) {
      // Most common cause: a stale bond from an earlier pairing the pad no longer knows about.
      Serial.println("XBOX: pairing/bonding failed — clearing stored bond; hold sync and it will retry");
      NimBLEDevice::deleteBond(target->getAddress());
      client_->disconnect(); cleanup(); return false;
    }
    Serial.println("XBOX: secured — discovering HID service…");

    NimBLERemoteService* svc = client_->getService(NimBLEUUID((uint16_t)0x1812));
    if (!svc) { Serial.println("XBOX: no HID service on this device"); client_->disconnect(); cleanup(); return false; }

    NimBLERemoteCharacteristic* firstWritable = nullptr;
    int subs = 0;
    for (auto* ch : svc->getCharacteristics(true)) {
      if (ch->getUUID() != NimBLEUUID((uint16_t)0x2A4D)) continue;          // HID Report
      int rid = -1, rtype = -1;
      if (auto* rd = ch->getDescriptor(NimBLEUUID((uint16_t)0x2908))) {     // Report Reference
        NimBLEAttValue v = rd->readValue();
        if (v.size() >= 2) { rid = v.data()[0]; rtype = v.data()[1]; }
      }
      if (ch->canNotify()) {
        if (ch->subscribe(true, [this](NimBLERemoteCharacteristic*, uint8_t* d, size_t n, bool) { parseReport(d, n); }, false)) subs++;
      }
      if (ch->canWrite() || ch->canWriteNoResponse()) {
        if (!firstWritable) firstWritable = ch;
        if (rid == 3 || rtype == 2) out_ = ch;                              // output report
      }
    }
    if (!out_) out_ = firstWritable;
    Serial.printf("XBOX: connected — %d input subscription(s), rumble %s\n", subs, out_ ? "ready" : "NOT found");
    return subs > 0;
  }

  void run() {
    for (;;) {
      if (!client_ || !client_->isConnected()) {
        cleanup();
        if (!connectOnce()) { vTaskDelay(pdMS_TO_TICKS(lowDuty_ ? 2500 : 150)); continue; }   // rest the radio for WiFi
        sendRumble(0x60, 0x40, 250);                            // hello pulse
        rSent_ = rSeq_;
      }
      if (rSent_ != rSeq_) {
        portENTER_CRITICAL(&mux_);
        uint8_t s = rStrong_, w = rWeak_; uint16_t ms = rMs_; rSent_ = rSeq_;
        portEXIT_CRITICAL(&mux_);
        sendRumble(s, w, ms);
      }
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }
};
