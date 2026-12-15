/*
 * webpage.h — offline web interface for HapticDC (ESP32-S3). Keep beside HapticDC.ino.
 *
 * Served from flash over the ESP32's own softAP — no internet, no CDN, system fonts.
 *
 * Only served in WiFi mode (Bluetooth is off then). Reboot returns to the pad search.
 * What's different from the WROOM version:
 *   - ONE persistent WebSocket (/ws) carries everything time-critical:
 *       page → board   "m,<m1>,<m2>,<m3>"  motor command, every 40 ms while a
 *                                           button/slider is held, once on release
 *       page → board   "p,<ts>"            latency probe (echoed back → RTT badge)
 *       board → page   JSON telemetry, pushed 5×/s (V/A/W, haptic %, applied
 *                      motor %, recording state, storage, clock, controller)
 *     No per-tick HTTP requests, no 2 s polling.
 *   - Safety: the board zeroes web motor input 300 ms after the last frame, and
 *     this page also sends 0 on release / blur / tab-hide / socket loss.
 *   - Sections: Control · Live readings · Recording + files (SD card and
 *     internal flash) · Haptic config · Max motor power · Clock & reboot.
 *   - Config/file actions stay plain HTTP (rare, not latency-critical):
 *     /cfg /sethaptic /setmotorcap /setrecord /setauto /recordctl /files /download
 *     /delete /synctime /reboot /status
 */
#ifndef WEBPAGE_H
#define WEBPAGE_H

#include <Arduino.h>

const char PAGE_HTML[] PROGMEM = R"HTMLPAGE(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0, user-scalable=no">
<title>HapticDC</title>
<style>
  :root{
    --bg:#f2f4f6; --card:#fff; --line:#d8dfe6; --ink:#1a2733; --muted:#61707e;
    --xbox:#107c10; --xbox-dk:#0b5c0b; --bad:#c0392b; --bad-bg:#fbeceb;
    --blue:#1565c0; --amber:#a9740a;
    --mono:ui-monospace,"SF Mono",Menlo,Consolas,monospace; --radius:10px;
  }
  *{box-sizing:border-box;}
  body{margin:0;background:var(--bg);color:var(--ink);
    font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,Helvetica,Arial,sans-serif;
    font-size:15px;line-height:1.45;-webkit-text-size-adjust:100%;}
  .wrap{max-width:760px;margin:0 auto;padding:14px 14px 48px;}
  .head{display:flex;align-items:center;justify-content:space-between;gap:10px;margin:4px 2px 14px;flex-wrap:wrap;}
  h1{font-size:17px;margin:0;font-weight:700;letter-spacing:.3px;}
  h1 .dot{color:var(--xbox);}
  h2{font-size:12px;margin:0 0 14px;text-transform:uppercase;letter-spacing:1.2px;color:var(--muted);font-weight:700;}
  .badges{display:flex;gap:6px;flex-wrap:wrap;}
  .badge{font-family:var(--mono);font-size:11px;padding:3px 9px;border-radius:99px;
    border:1px solid var(--line);background:var(--card);color:var(--muted);white-space:nowrap;}
  .badge.ok{color:var(--xbox-dk);border-color:#a9d3a9;background:#eef7ee;}
  .badge.bad{color:var(--bad);border-color:#e3a9a3;background:var(--bad-bg);}

  .card{background:var(--card);border:1px solid var(--line);border-radius:var(--radius);padding:16px;margin-bottom:12px;}
  .live{display:grid;grid-template-columns:repeat(4,1fr);gap:10px;margin-bottom:12px;}
  @media(max-width:520px){.live{grid-template-columns:repeat(2,1fr);}}
  .pill{background:var(--card);border:1px solid var(--line);border-radius:var(--radius);padding:10px 14px;text-align:center;}
  .pill .l{font-size:11px;color:var(--muted);text-transform:uppercase;letter-spacing:1px;}
  .pill .v{font-family:var(--mono);font-size:22px;font-weight:700;font-variant-numeric:tabular-nums;}
  .pill .v small{font-size:12px;color:var(--muted);font-weight:500;}
  .pill.off .v{color:var(--muted);}

  .grid2{display:grid;grid-template-columns:1fr 1fr;gap:12px;}
  .grid3{display:grid;grid-template-columns:1fr 1fr 1fr;gap:12px;}
  @media(max-width:520px){.grid3{grid-template-columns:1fr 1fr;}}
  .field label{display:block;font-size:11px;color:var(--muted);margin-bottom:4px;text-transform:uppercase;letter-spacing:.6px;}
  input[type=number],select{width:100%;background:#fbfcfd;border:1px solid var(--line);color:var(--ink);
    border-radius:8px;padding:9px 10px;font-size:17px;font-weight:600;font-family:var(--mono);font-variant-numeric:tabular-nums;}
  input[type=number]:focus,select:focus{outline:none;border-color:var(--xbox);}
  input[type=text],input[type=password],input[type=url]{width:100%;background:#fbfcfd;border:1px solid var(--line);color:var(--ink);
    border-radius:8px;padding:9px 10px;font-size:15px;font-family:inherit;}
  input[type=text]:focus,input[type=password]:focus,input[type=url]:focus{outline:none;border-color:var(--xbox);}
  .netbox{border:1px solid var(--line);border-radius:8px;padding:12px;margin-bottom:12px;background:#fbfcfd;}
  .netbox .top{display:flex;align-items:center;gap:10px;margin-bottom:10px;font-weight:600;}
  .netbox .top label{display:flex;align-items:center;gap:6px;margin:0;font-size:14px;text-transform:none;letter-spacing:0;color:var(--ink);}
  .chk{display:flex;align-items:center;gap:6px;font-size:12px;color:var(--muted);margin-top:6px;}
  input.err{border-color:var(--bad);background:var(--bad-bg);}
  .field .u{font-size:11px;color:var(--muted);margin-top:3px;}

  button{background:var(--card);color:var(--ink);border:1px solid var(--line);border-radius:8px;
    padding:9px 16px;font-size:14px;font-weight:600;cursor:pointer;font-family:inherit;}
  button:active{transform:translateY(1px);}
  button.primary{background:var(--xbox);border-color:var(--xbox-dk);color:#fff;}
  button.ghost-danger{color:var(--bad);border-color:var(--bad);background:var(--card);}
  button.sm{padding:5px 12px;font-size:13px;}
  button:disabled{opacity:.5;cursor:default;}
  .topbtns{display:flex;gap:8px;flex-wrap:wrap;}

  .seg{display:inline-flex;border:1px solid var(--line);border-radius:8px;overflow:hidden;}
  .seg button{border:0;border-radius:0;padding:8px 22px;background:var(--card);color:var(--muted);font-weight:700;}
  .seg button.on{background:var(--xbox);color:#fff;}

  .map{margin-top:14px;}
  .map-strip{position:relative;height:14px;border-radius:7px;background:#e7ecf0;border:1px solid var(--line);overflow:hidden;}
  .map-fill{position:absolute;top:0;bottom:0;left:0;width:100%;background:linear-gradient(90deg,#bfe3bf,var(--xbox));}
  .map-lbl{display:flex;justify-content:space-between;font-family:var(--mono);font-size:12px;color:var(--muted);margin-top:4px;}
  .map-sum{font-size:13px;margin-top:8px;}
  .map-sum b{color:var(--xbox-dk);}

  .msg{font-size:13px;margin-top:10px;min-height:18px;}
  .msg.ok{color:var(--xbox-dk);} .msg.bad{color:var(--bad);}
  .rowflex{display:flex;align-items:center;justify-content:space-between;gap:10px;flex-wrap:wrap;margin-bottom:12px;}
  .savebar{display:flex;align-items:center;gap:12px;margin-top:14px;flex-wrap:wrap;}
  .sub{font-size:12px;color:var(--muted);}

  .bar{height:12px;border-radius:6px;background:#e7ecf0;border:1px solid var(--line);overflow:hidden;margin:4px 0 2px;}
  .bar i{display:block;height:100%;background:var(--blue);width:0;transition:width .4s;}
  .bar.full i{background:var(--bad);}
  .bar-lbl{font-family:var(--mono);font-size:12px;color:var(--muted);margin-bottom:8px;}
  table{width:100%;border-collapse:collapse;margin-top:10px;}
  th{font-size:11px;color:var(--muted);text-transform:uppercase;letter-spacing:.8px;text-align:left;padding:6px 8px;border-bottom:1px solid var(--line);}
  td{padding:8px;border-bottom:1px solid var(--line);font-size:14px;}
  td.fn{font-family:var(--mono);}
  td.sz{font-family:var(--mono);color:var(--muted);white-space:nowrap;}
  td.act{text-align:right;white-space:nowrap;}
  td.act a{color:var(--blue);text-decoration:none;font-weight:600;margin-right:12px;}
  .tag{font-size:10px;font-weight:700;padding:1px 6px;border-radius:4px;margin-left:6px;letter-spacing:.5px;vertical-align:middle;}
  .tag.sd{background:#e3effb;color:var(--blue);} .tag.fl{background:#f3ecdc;color:var(--amber);}
  .tag.rec{background:var(--bad-bg);color:var(--bad);}
  .empty{color:var(--muted);font-size:14px;padding:14px 4px;text-align:center;}

  .recstat{font-size:13px;font-weight:700;text-transform:uppercase;letter-spacing:.6px;}
  .recstat.idle{color:var(--muted);} .recstat.rec{color:var(--bad);} .recstat.pause{color:var(--amber);}

  /* ---- control ---- */
  .notice{display:none;background:#fff6e0;border:1px solid #ecd391;color:#7a5a06;border-radius:8px;
    padding:8px 12px;font-size:13px;margin-bottom:14px;}
  .notice.show{display:block;}
  .m1row{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:20px;flex-wrap:wrap;}
  .m1lbl{font-size:14px;font-weight:700;}
  .m1btns{display:flex;gap:12px;}
  .m1btn{width:64px;height:64px;border-radius:50%;font-size:20px;font-weight:800;display:flex;align-items:center;
    justify-content:center;user-select:none;-webkit-user-select:none;touch-action:none;-webkit-touch-callout:none;}
  .m1btn.rev{background:var(--bad);border-color:#96281b;color:#fff;}
  .m1btn.fwd{background:var(--xbox);border-color:var(--xbox-dk);color:#fff;}
  .m1btn.active{transform:scale(.92);filter:brightness(1.15);}
  .slider-row{margin-bottom:18px;}
  .slider-lbl{display:flex;justify-content:space-between;align-items:baseline;font-size:13px;font-weight:700;margin-bottom:4px;}
  .slider-lbl span:last-child{font-family:var(--mono);color:var(--muted);font-weight:600;}
  input[type=range]{width:100%;height:38px;accent-color:var(--xbox);touch-action:pan-y;}
  .applied{display:flex;gap:6px;margin-top:2px;}
  .applied div{flex:1;font-family:var(--mono);font-size:11px;color:var(--muted);text-align:center;}
</style>
</head>
<body>
<div class="wrap">

  <div class="head">
    <h1>Haptic<span class="dot">DC</span></h1>
    <div class="badges">
      <span class="badge" id="bLink">connecting&hellip;</span>
      <span class="badge" id="bRtt">-- ms</span>
      <span class="badge ok" id="bPad">WiFi mode &middot; Bluetooth off</span>
    </div>
  </div>

  <!-- 1. CONTROL -->
  <div class="card">
    <h2>Web control</h2>

    <div class="m1row">
      <div>
        <div class="m1lbl">Motor 1</div>
        <div class="sub">Hold to run, release to stop</div>
      </div>
      <div class="m1btns">
        <button type="button" id="btnX" class="m1btn rev">X</button>
        <button type="button" id="btnY" class="m1btn fwd">Y</button>
      </div>
    </div>

    <div class="slider-row">
      <div class="slider-lbl"><span>Motor 2</span><span id="m2lbl">0%</span></div>
      <input type="range" id="m2" min="-100" max="100" value="0" step="1">
    </div>
    <div class="slider-row">
      <div class="slider-lbl"><span>Motor 3</span><span id="m3lbl">0%</span></div>
      <input type="range" id="m3" min="-100" max="100" value="0" step="1">
    </div>
    <div class="sub">Applied output (after power caps):</div>
    <div class="applied"><div id="ap1">M1 0%</div><div id="ap2">M2 0%</div><div id="ap3">M3 0%</div></div>
  </div>

  <!-- 2. LIVE -->
  <div class="live">
    <div class="pill" id="pv"><div class="l">Voltage</div><div class="v"><span id="lv">--</span><small> V</small></div></div>
    <div class="pill" id="pa"><div class="l">Current</div><div class="v"><span id="la">--</span><small> A</small></div></div>
    <div class="pill" id="pw"><div class="l">Power</div><div class="v"><span id="lw">--</span><small> W</small></div></div>
    <div class="pill" id="ph"><div class="l">Haptic</div><div class="v"><span id="lh">--</span><small> %</small></div></div>
  </div>

  <!-- 3. RECORDING + FILES -->
  <div class="card">
    <div class="rowflex">
      <h2 style="margin:0">Recording</h2>
      <div class="recstat idle" id="recStat">Idle</div>
    </div>
    <div class="topbtns">
      <button class="primary" id="btnRecStart" onclick="recCtl('start')">Start</button>
      <button id="btnRecPause" onclick="recCtl(pauseAction())" disabled>Pause</button>
      <button class="ghost-danger" id="btnRecStop" onclick="recCtl('stop')" disabled>Stop</button>
    </div>
    <div class="sub" style="margin-top:8px" id="recTarget">Saving to: --</div>
    <div class="msg" id="recMsg"></div>

    <div class="grid2" style="margin:14px 0 12px">
      <div class="field"><label>Trigger</label>
        <select id="rmode" onchange="recModeUI()">
          <option value="0">Fixed interval</option>
          <option value="1">On value change</option>
        </select></div>
      <div class="field" id="fInt"><label>Interval</label>
        <input type="number" id="rint" min="0.2" max="60" step="0.1">
        <div class="u">seconds (0.2 &ndash; 60)</div></div>
    </div>
    <div class="grid3" id="fThr">
      <div class="field"><label>&Delta;V trigger</label><input type="number" id="rdv" min="0" step="0.1"><div class="u">Volt</div></div>
      <div class="field"><label>&Delta;A trigger</label><input type="number" id="rda" min="0" step="0.01"><div class="u">Ampere</div></div>
      <div class="field"><label>&Delta;W trigger</label><input type="number" id="rdw" min="0" step="0.1"><div class="u">Watt</div></div>
    </div>
    <div class="savebar">
      <button class="primary" onclick="saveRecord()">Save recording config</button>
      <div class="msg" id="rmsg"></div>
    </div>
    <div class="sub" style="margin:16px 0 8px"><b>Auto-record (Bluetooth mode only)</b> &mdash; starts and stops by itself from the current, no A / B press needed. B still stops manually; auto-record then waits until the current has dropped to the stop level before it can start again.</div>
    <div class="grid2">
      <div class="field"><label>Auto-record</label>
        <select id="aren"><option value="0">Off</option><option value="1">On</option></select></div>
      <div class="field"><label>Pre-record</label><input type="number" id="arpre" min="0" max="10" step="0.5"><div class="u">seconds kept from before the start (0 &ndash; 10)</div></div>
    </div>
    <div class="grid3">
      <div class="field"><label>Start when A &ge;</label><input type="number" id="arsa" min="0.01" step="0.05"><div class="u">Ampere</div></div>
      <div class="field"><label>Stop when A &le;</label><input type="number" id="arso" min="0" step="0.05"><div class="u">Ampere</div></div>
      <div class="field"><label>&hellip; for more than</label><input type="number" id="arst" min="1" max="3600" step="1"><div class="u">seconds</div></div>
    </div>
    <div class="savebar">
      <button class="primary" onclick="saveAuto()">Save auto-record</button>
      <div class="msg" id="armsg"></div>
    </div>
    <div class="sub" style="margin-top:10px">
      In Bluetooth mode the controller does the same with <b>A</b> start, <b>B</b> stop, <b>LB</b> pause/resume
      (no web server runs then &mdash; reboot from here to go back to the pad search).
      Uses the microSD card when one is detected, otherwise internal flash.
      CSV: Time, Voltage, Current, Power, Haptic%, M1%, M2%, M3%.
    </div>

    <div class="rowflex" style="margin-top:20px">
      <h2 style="margin:0">Recorded files</h2>
      <button class="sm" onclick="loadFiles()">Refresh</button>
    </div>
    <div id="stSd"><div class="sub">SD card: <span id="sdLbl">not detected</span></div><div class="bar" id="barSd"><i></i></div></div>
    <div id="stFl"><div class="sub">Internal flash: <span id="flLbl">--</span></div><div class="bar" id="barFl"><i></i></div></div>
    <table>
      <thead><tr><th>File</th><th>Size</th><th style="text-align:right">Actions</th></tr></thead>
      <tbody id="flist"><tr><td colspan="3" class="empty">Loading&hellip;</td></tr></tbody>
    </table>
  </div>

  <!-- 4. HAPTIC -->
  <div class="card">
    <div class="rowflex">
      <h2 style="margin:0">Haptic control</h2>
      <div class="seg"><button id="segA" onclick="setSrc(0)">A</button><button id="segW" onclick="setSrc(1)">W</button></div>
    </div>
    <div class="grid2" style="margin-bottom:12px">
      <div class="field"><label>Min vibration</label><input type="number" id="vmin" min="0" max="100" step="1"><div class="u">%</div></div>
      <div class="field"><label>Max vibration</label><input type="number" id="vmax" min="0" max="100" step="1"><div class="u">%</div></div>
    </div>
    <div class="grid2" style="margin-bottom:12px">
      <div class="field"><label>Min A</label><input type="number" id="amin" min="0" step="0.1"><div class="u">Ampere</div></div>
      <div class="field"><label>Max A</label><input type="number" id="amax" min="0" max="100" step="0.1"><div class="u">Ampere (shunt 100 A)</div></div>
    </div>
    <div class="grid2">
      <div class="field"><label>Min W</label><input type="number" id="wmin" min="0" step="1"><div class="u">Watt</div></div>
      <div class="field"><label>Max W</label><input type="number" id="wmax" min="0" step="1"><div class="u">Watt</div></div>
    </div>
    <div class="map">
      <div class="map-strip"><div class="map-fill"></div></div>
      <div class="map-lbl"><span id="mapLo">--</span><span id="mapHi">--</span></div>
      <div class="map-sum" id="mapSum"></div>
    </div>
    <div class="savebar">
      <button class="primary" onclick="saveHaptic()">Save haptic config</button>
      <div class="msg" id="hmsg"></div>
    </div>
  </div>

  <!-- 4b. MAX MOTOR POWER -->
  <div class="card">
    <h2>Max motor power</h2>
    <div class="sub" style="margin-bottom:14px">
      Caps every control path &mdash; Xbox controller and this page &mdash; to a percentage
      of full power. Applies immediately and persists across power off.
    </div>
    <div class="grid3">
      <div class="field"><label>Motor 1</label><input type="number" id="capm1" min="1" max="100" step="1"><div class="u">%</div></div>
      <div class="field"><label>Motor 2</label><input type="number" id="capm2" min="1" max="100" step="1"><div class="u">%</div></div>
      <div class="field"><label>Motor 3</label><input type="number" id="capm3" min="1" max="100" step="1"><div class="u">%</div></div>
    </div>
    <div class="savebar">
      <button class="primary" onclick="saveMotorCap()">Save motor power caps</button>
      <div class="msg" id="capmsg"></div>
    </div>
  </div>

  <!-- 4c. NETWORK -->
  <div class="card">
    <h2>Network &amp; remote files</h2>
    <div class="sub" style="margin-bottom:14px">
      Boot order: Bluetooth pad (60 s) &rarr; SSID-1 &rarr; SSID-2 &rarr; this access point. When the board joins
      your WiFi it serves this same page at its own IP (Bluetooth off; <code>http://hapticdc.local/</code> may also work),
      protected by the web password below. Remote file access (your own server) is optional.
      Hold the board&rsquo;s <b>BOOT</b> button 2 s (after it has started) to come back to this access point;
      10 s also resets the web password. Saved keys and the token are never shown again; leave a field empty to keep it.
    </div>
    <datalist id="ssidlist"></datalist>
    <div class="netbox">
      <div class="top"><span>SSID-1</span><label><input type="checkbox" id="ne1"> enabled</label></div>
      <div class="grid2">
        <div class="field"><label>Network name</label><input type="text" id="ns1" list="ssidlist" maxlength="32" autocomplete="off" autocapitalize="off"></div>
        <div class="field"><label>Key</label><input type="password" id="nk1" autocomplete="new-password"></div>
      </div>
      <div class="chk"><input type="checkbox" id="nx1"> forget the saved key (open network)</div>
      <div class="savebar" style="margin-top:10px"><button onclick="scanNets()">Scan</button><button onclick="testNet(1)">Test SSID-1</button></div>
    </div>
    <div class="netbox">
      <div class="top"><span>SSID-2 (backup)</span><label><input type="checkbox" id="ne2"> enabled</label></div>
      <div class="grid2">
        <div class="field"><label>Network name</label><input type="text" id="ns2" list="ssidlist" maxlength="32" autocomplete="off" autocapitalize="off"></div>
        <div class="field"><label>Key</label><input type="password" id="nk2" autocomplete="new-password"></div>
      </div>
      <div class="chk"><input type="checkbox" id="nx2"> forget the saved key (open network)</div>
      <div class="savebar" style="margin-top:10px"><button onclick="scanNets()">Scan</button><button onclick="testNet(2)">Test SSID-2</button></div>
    </div>
    <div class="netbox">
      <div class="top"><span>Remote file access</span><label><input type="checkbox" id="nrel"> enabled</label></div>
      <div class="field" style="margin-bottom:10px"><label>Server URL</label><input type="url" id="nsrv" placeholder="https://files.example.com" autocomplete="off" autocapitalize="off"></div>
      <div class="grid2">
        <div class="field"><label>Device token</label><input type="password" id="ntok" autocomplete="new-password"></div>
        <div class="field"><label>Device name</label><input type="text" id="ndev" maxlength="23" autocomplete="off"></div>
      </div>
      <div class="chk"><input type="checkbox" id="nxt"> forget the saved token</div>
    </div>
    <div class="sub" id="netboot" style="margin-bottom:12px"></div>
    <div class="netbox">
      <div class="top"><span>Web password</span><label><input type="checkbox" id="nau"> required</label></div>
      <div class="field"><label>New password (user is <b>admin</b>; empty keeps the current one)</label>
        <input type="password" id="npw" maxlength="32" autocomplete="new-password"></div>
      <div class="sub" id="pwwarn" style="margin-top:6px"></div>
      <div class="savebar" style="margin-top:10px">
        <button class="primary" onclick="saveAuth()">Save password setting</button>
        <div class="msg" id="authmsg"></div>
      </div>
    </div>
    <div class="savebar">
      <button class="primary" onclick="saveNet()">Save network settings</button>
      <div class="msg" id="netmsg"></div>
    </div>
    <div class="msg" id="nettest"></div>
    <div class="sub">Changes apply after a reboot &mdash; use <b>Reboot &amp; join WiFi</b> below to test straight away (a plain Reboot searches for the Xbox pad for 1 minute first). &ldquo;Test&rdquo; briefly joins that network; if this page
      drops during a test, reconnect to the access point &mdash; the result is shown here.</div>
  </div>

  <!-- 5. CLOCK -->
  <div class="card rowflex" style="margin-bottom:0">
    <div>
      <div class="sub" style="text-transform:uppercase;letter-spacing:1px">DS3231 time</div>
      <div id="clock" style="font-family:var(--mono);font-size:22px;font-weight:700">--:--:--</div>
    </div>
    <div class="topbtns">
      <button class="primary" onclick="syncTime()">Sync time</button>
      <button onclick="rebootWifi()" title="Restart now and join your saved WiFi (skips the Xbox pad search)">Reboot &amp; join WiFi</button>
      <button class="ghost-danger" onclick="reboot()">Reboot</button>
    </div>
  </div>

</div>
<script>
var ws = null, wsOpen = false, hsrc = 0, recState = 0, sdOk = false;
function $(i){ return document.getElementById(i); }
function num(i){ return parseFloat($(i).value); }

/* ================= WebSocket: control + telemetry ================= */
var ctl = {m1:0, m2:0, m3:0}, ctlTimer = null, lastTx = 0;

function connect(){
  ws = new WebSocket('ws://' + location.host + '/ws');
  ws.onopen = function(){ wsOpen = true; link(); ping(); };
  ws.onclose = function(){ wsOpen = false; link(); releaseAll(); setTimeout(connect, 800); };
  ws.onerror = function(){ try{ ws.close(); }catch(e){} };
  ws.onmessage = function(e){
    var d = e.data;
    if(d.charAt(0) === 'p'){ rtt(Date.now() - parseInt(d.split(',')[1], 10)); return; }
    try{ telemetry(JSON.parse(d)); }catch(x){}
  };
}
function link(){
  var b = $('bLink');
  b.textContent = wsOpen ? 'live' : 'reconnecting…';
  b.className = 'badge ' + (wsOpen ? 'ok' : 'bad');
  if(!wsOpen) $('bRtt').textContent = '-- ms';
}
function rtt(ms){
  var b = $('bRtt'); b.textContent = ms + ' ms';
  b.className = 'badge ' + (ms < 60 ? 'ok' : ms > 200 ? 'bad' : '');
}
function ping(){
  if(!wsOpen) return;
  ws.send('p,' + Date.now());
  setTimeout(ping, 2000);
}
function tx(){
  if(!wsOpen || ws.readyState !== 1) return;
  lastTx = Date.now();
  ws.send('m,' + ctl.m1 + ',' + ctl.m2 + ',' + ctl.m3);
}
/* send immediately on change (rate-limited to ~60 Hz), then a 40 ms heartbeat
   while anything is non-zero. The board's watchdog zeroes input after 300 ms. */
function ctlChanged(){
  var active = ctl.m1 || ctl.m2 || ctl.m3;
  if(!active || Date.now() - lastTx >= 16) tx();
  if(active && !ctlTimer) ctlTimer = setInterval(tx, 40);
  if(!active && ctlTimer){ clearInterval(ctlTimer); ctlTimer = null; }
}
function releaseAll(){
  ctl.m1 = ctl.m2 = ctl.m3 = 0;
  $('m2').value = 0; $('m3').value = 0; $('m2lbl').textContent = '0%'; $('m3lbl').textContent = '0%';
  $('btnX').classList.remove('active'); $('btnY').classList.remove('active');
  ctlChanged();
}
window.addEventListener('blur', releaseAll);
document.addEventListener('visibilitychange', function(){ if(document.hidden) releaseAll(); });

/* Motor 1 momentary buttons: stop on release, leave, cancel */
function bindMomentary(id, dir){
  var el = $(id);
  el.addEventListener('pointerdown', function(e){ e.preventDefault(); el.classList.add('active'); ctl.m1 = dir; ctlChanged(); });
  ['pointerup','pointerleave','pointercancel'].forEach(function(ev){
    el.addEventListener(ev, function(){ if(ctl.m1 === dir){ el.classList.remove('active'); ctl.m1 = 0; ctlChanged(); } });
  });
  el.addEventListener('contextmenu', function(e){ e.preventDefault(); });
}
bindMomentary('btnY', 1);
bindMomentary('btnX', -1);

/* Motor 2 / 3 sliders: spring back to 0 on release */
function bindSlider(id, key, lbl){
  var el = $(id), held = false;
  el.addEventListener('pointerdown', function(){ held = true; });
  el.addEventListener('input', function(){
    ctl[key] = parseInt(el.value, 10); $(lbl).textContent = el.value + '%'; ctlChanged();
  });
  var rel = function(){
    held = false; el.value = 0; ctl[key] = 0; $(lbl).textContent = '0%'; ctlChanged();
  };
  el.addEventListener('change', rel);               /* mouse / touch / keyboard release */
  ['pointerup','pointercancel','lostpointercapture'].forEach(function(ev){
    el.addEventListener(ev, function(){ if(held) rel(); });
  });
}
bindSlider('m2', 'm2', 'm2lbl');
bindSlider('m3', 'm3', 'm3lbl');

/* ================= telemetry ================= */
function telemetry(s){
  $('clock').textContent = s.t;
  $('clock').style.color = (!s.rok || s.rlost) ? 'var(--bad)' : '';
  $('lv').textContent = s.pz ? s.v.toFixed(2) : '--';
  $('la').textContent = s.pz ? s.a.toFixed(3) : '--';
  $('lw').textContent = s.pz ? s.w.toFixed(1) : '--';
  $('lh').textContent = s.hp.toFixed(1);
  ['pv','pa','pw'].forEach(function(p){ $(p).classList.toggle('off', !s.pz); });
  $('ap1').textContent = 'M1 ' + s.m[0] + '%';
  $('ap2').textContent = 'M2 ' + s.m[1] + '%';
  $('ap3').textContent = 'M3 ' + s.m[2] + '%';

  recState = s.rs; sdOk = !!s.sd;
  recUI(s.rf);
  var tg = s.tg === 0 ? 'SD card' : s.tg === 1 ? 'internal flash (no SD card)' : 'NOTHING — no storage';
  $('recTarget').textContent = 'Saving to: ' + tg;
  if(s.re && recState === 0 && !$('recMsg').textContent){ msg('recMsg', false, s.re); }

  usage('Sd', s.sd, s.su, s.st, 'not detected');
  usage('Fl', s.fl, s.fu, s.ft, 'unavailable');
}
function usage(k, ok, u, t, none){
  if(!ok || !t){ $(k.toLowerCase() + 'Lbl').textContent = none; $('bar' + k).querySelector('i').style.width = '0'; return; }
  var pct = Math.round(u / t * 100);
  $('bar' + k).querySelector('i').style.width = pct + '%';
  $('bar' + k).classList.toggle('full', pct > 85);
  $(k.toLowerCase() + 'Lbl').textContent = fmtB(u) + ' / ' + fmtB(t) + ' (' + pct + '%)';
}
var lastSd = null;
function msg(id, ok, t){ var m = $(id); m.className = 'msg ' + (ok ? 'ok' : 'bad'); m.textContent = t; }

/* ================= recording ================= */
function pauseAction(){ return recState === 2 ? 'resume' : 'pause'; }
function recUI(file){
  var lbl = recState === 0 ? 'Idle' : (recState === 1 ? 'Recording' : 'Paused') + (file ? ' — ' + file : '');
  $('recStat').className = 'recstat ' + (recState === 0 ? 'idle' : recState === 1 ? 'rec' : 'pause');
  $('recStat').textContent = lbl;
  $('btnRecStart').disabled = recState !== 0;
  $('btnRecPause').disabled = recState === 0;
  $('btnRecPause').textContent = recState === 2 ? 'Resume' : 'Pause';
  $('btnRecStop').disabled = recState === 0;
  if(recState !== 0) $('recMsg').textContent = '';
  if(lastSd !== null && lastSd !== sdOk) loadFiles();     /* card inserted / removed */
  lastSd = sdOk;
}
function recCtl(a){
  fetch('/recordctl?action=' + a).then(function(r){ return r.json(); }).then(function(j){
    msg('recMsg', j.ok, j.ok ? '' : (j.err || 'Action failed'));
    loadFiles();
  });
}
function recModeUI(){
  var chg = $('rmode').value === '1';
  $('fInt').style.opacity = chg ? .45 : 1;
  $('fThr').style.opacity = chg ? 1 : .45;
}
function saveRecord(){
  var iv = num('rint'), bad = isNaN(iv) || iv < 0.2 || iv > 60;
  $('rint').classList.toggle('err', bad);
  if(bad){ msg('rmsg', false, 'Interval must be 0.2 – 60 seconds.'); return; }
  fetch('/setrecord?mode=' + $('rmode').value + '&interval=' + iv + '&dv=' + num('rdv') + '&da=' + num('rda') + '&dw=' + num('rdw'))
    .then(function(r){ return r.json(); }).then(function(j){ msg('rmsg', j.ok, j.ok ? 'Saved — persists across power off.' : j.err); });
}

function saveAuto(){
  var sa = num('arsa'), so = num('arso'), st = num('arst'), pre = num('arpre');
  if(isNaN(sa) || sa < 0.01 || isNaN(so) || so < 0 || isNaN(st) || st < 1 || st > 3600 || isNaN(pre) || pre < 0 || pre > 10){
    msg('armsg', false, 'Check the values: start ≥ 0.01 A, stop ≥ 0 A, delay 1–3600 s, pre-record 0–10 s.'); return; }
  fetch('/setauto?en=' + $('aren').value + '&sa=' + sa + '&so=' + so + '&st=' + st + '&pre=' + pre)
    .then(function(r){ return r.json(); }).then(function(j){ msg('armsg', j.ok, j.ok ? 'Saved — persists across power off.' : j.err); });
}

/* ================= files ================= */
function fmtB(b){
  if(b > 1073741824) return (b / 1073741824).toFixed(2) + ' GB';
  if(b > 1048576) return (b / 1048576).toFixed(2) + ' MB';
  if(b > 1024) return (b / 1024).toFixed(1) + ' KB';
  return b + ' B';
}
function loadFiles(){
  fetch('/files').then(function(r){ return r.json(); }).then(function(fs){
    var tb = $('flist');
    if(!fs.length){ tb.innerHTML = '<tr><td colspan="3" class="empty">No recordings yet.</td></tr>'; return; }
    fs.sort(function(a, b){ return a.n < b.n ? 1 : -1; });
    tb.innerHTML = fs.map(function(f){
      var q = 'f=' + encodeURIComponent(f.n) + '&d=' + f.d;
      return '<tr><td class="fn">' + f.n + '<span class="tag ' + (f.d ? 'fl">FLASH' : 'sd">SD') + '</span>' +
        (f.r ? '<span class="tag rec">REC</span>' : '') + '</td><td class="sz">' + fmtB(f.s) + '</td>' +
        '<td class="act"><a href="/download?' + q + '">Download</a>' +
        (f.r ? '' : '<button class="sm ghost-danger" onclick="delFile(\'' + f.n + '\',' + f.d + ')">Delete</button>') + '</td></tr>';
    }).join('');
  });
}
function delFile(n, d){
  if(!confirm('Delete ' + n + '? This cannot be undone.')) return;
  fetch('/delete?f=' + encodeURIComponent(n) + '&d=' + d).then(function(r){ return r.json(); }).then(function(j){
    if(!j.ok) alert('Delete failed.');
    loadFiles();
  });
}

/* ================= haptic + caps config ================= */
function setSrc(s){ hsrc = s; segUI(); mapUI(); }
function segUI(){ $('segA').className = hsrc === 0 ? 'on' : ''; $('segW').className = hsrc === 1 ? 'on' : ''; }
function mapUI(){
  var lo = hsrc ? num('wmin') : num('amin'), hi = hsrc ? num('wmax') : num('amax'), u = hsrc ? 'W' : 'A';
  $('mapLo').textContent = isNaN(lo) ? '--' : lo + ' ' + u + ' → ' + num('vmin') + '%';
  $('mapHi').textContent = isNaN(hi) ? '--' : hi + ' ' + u + ' → ' + num('vmax') + '%';
  $('mapSum').innerHTML = 'Vibrates <b>' + num('vmin') + '&ndash;' + num('vmax') + '%</b> over <b>' + lo + '&ndash;' + hi + ' ' + u +
                          '</b>. Below ' + lo + ' ' + u + ' the controller is silent.';
}
['vmin','vmax','amin','amax','wmin','wmax'].forEach(function(i){ $(i).addEventListener('input', mapUI); });
function pairOK(a, b){
  var lo = num(a), hi = num(b), bad = isNaN(lo) || isNaN(hi) || lo >= hi;
  $(a).classList.toggle('err', bad); $(b).classList.toggle('err', bad);
  return !bad;
}
function saveHaptic(){
  var ok = pairOK('vmin','vmax') & pairOK('amin','amax') & pairOK('wmin','wmax');
  if(!ok || num('vmin') < 0 || num('vmax') > 100){ msg('hmsg', false, 'Min must be lower than Max (vibration 0–100%).'); return; }
  fetch('/sethaptic?vmin=' + num('vmin') + '&vmax=' + num('vmax') + '&amin=' + num('amin') + '&amax=' + num('amax') +
        '&wmin=' + num('wmin') + '&wmax=' + num('wmax') + '&src=' + hsrc)
    .then(function(r){ return r.json(); }).then(function(j){ msg('hmsg', j.ok, j.ok ? 'Saved — persists across power off.' : j.err); });
}
function capOK(id){ var v = num(id), bad = isNaN(v) || v < 1 || v > 100; $(id).classList.toggle('err', bad); return !bad; }
function saveMotorCap(){
  if(!(capOK('capm1') & capOK('capm2') & capOK('capm3'))){ msg('capmsg', false, 'Each cap must be 1–100%.'); return; }
  fetch('/setmotorcap?m1=' + num('capm1') + '&m2=' + num('capm2') + '&m3=' + num('capm3'))
    .then(function(r){ return r.json(); }).then(function(j){ msg('capmsg', j.ok, j.ok ? 'Saved — persists across power off.' : j.err); });
}
function loadCfg(){
  fetch('/cfg').then(function(r){ return r.json(); }).then(function(s){
    $('vmin').value = s.vmin; $('vmax').value = s.vmax; $('amin').value = s.amin; $('amax').value = s.amax;
    $('wmin').value = s.wmin; $('wmax').value = s.wmax; hsrc = s.hsrc; segUI();
    $('rmode').value = s.rmode; $('rint').value = s.rint; $('rdv').value = s.rdv; $('rda').value = s.rda; $('rdw').value = s.rdw;
    $('capm1').value = s.capm1; $('capm2').value = s.capm2; $('capm3').value = s.capm3;
    $('aren').value = s.aren; $('arsa').value = s.arsa; $('arso').value = s.arso; $('arst').value = s.arst; $('arpre').value = s.arpre;
    recModeUI(); mapUI();
  });
}

/* ================= network ================= */
function netBody(){
  var b = new URLSearchParams();
  [1,2].forEach(function(i){
    b.set('s'+i, $('ns'+i).value); b.set('k'+i, $('nk'+i).value);
    b.set('e'+i, $('ne'+i).checked ? '1' : '0'); b.set('x'+i, $('nx'+i).checked ? '1' : '0');
  });
  b.set('srv', $('nsrv').value); b.set('tok', $('ntok').value); b.set('dev', $('ndev').value);
  b.set('rel', $('nrel').checked ? '1' : '0'); b.set('xt', $('nxt').checked ? '1' : '0');
  return b.toString();
}
function saveNet(){
  fetch('/setnet', {method:'POST', headers:{'Content-Type':'application/x-www-form-urlencoded'}, body:netBody()})
    .then(function(r){ return r.json(); })
    .then(function(j){ msg('netmsg', j.ok, j.ok ? 'Saved. Reboot to apply.' : j.err); if(j.ok) loadNet(); })
    .catch(function(){ msg('netmsg', false, 'Request failed.'); });
}
function saveAuth(){
  var b = new URLSearchParams(); b.set('pw', $('npw').value); b.set('on', $('nau').checked ? '1' : '0');
  fetch('/setauth', {method:'POST', headers:{'Content-Type':'application/x-www-form-urlencoded'}, body:b.toString()})
    .then(function(r){ return r.json(); })
    .then(function(j){ msg('authmsg', j.ok, j.ok ? 'Saved. Applies after a reboot \u2014 then your browser will ask for the new password.' : j.err); if(j.ok){ $('npw').value = ''; loadNet(); } })
    .catch(function(){ msg('authmsg', false, 'Request failed.'); });
}
function loadNet(){
  fetch('/netcfg').then(function(r){ return r.json(); }).then(function(j){
    [1,2].forEach(function(i){
      $('ns'+i).value = j['s'+i]; $('ne'+i).checked = !!j['e'+i]; $('nk'+i).value = ''; $('nx'+i).checked = false;
      $('nk'+i).placeholder = j['k'+i] ? '\u2022\u2022\u2022\u2022\u2022\u2022 saved \u2014 empty keeps it' : '(none saved)';
    });
    $('netboot').textContent = 'Last boot: ' + j.boot;
    $('nau').checked = !!j.au; $('npw').value = '';
    $('pwwarn').textContent = !j.au ? 'Password is OFF \u2014 anyone who can reach this page can control the motors.' : (j.pwdef ? 'Still using the DEFAULT password (haptic1234) \u2014 please change it.' : 'A custom password is set.');
    $('nsrv').value = j.srv; $('ndev').value = j.dev; $('nrel').checked = !!j.rel; $('ntok').value = ''; $('nxt').checked = false;
    $('ntok').placeholder = j.tok ? '\u2022\u2022\u2022\u2022\u2022\u2022 saved \u2014 empty keeps it' : '(none saved)';
  });
}
function scanNets(){
  msg('netmsg', true, 'Scanning\u2026 (this page may pause for a few seconds)');
  fetch('/netscan?go=1').then(pollScan).catch(function(){ msg('netmsg', false, 'Scan failed.'); });
}
function pollScan(){
  setTimeout(function(){
    fetch('/netscan').then(function(r){ return r.json(); }).then(function(j){
      if(j.state === 'scanning'){ pollScan(); return; }
      var dl = $('ssidlist'); dl.innerHTML = '';
      (j.nets || []).forEach(function(n){ var o = document.createElement('option'); o.value = n.s; o.label = n.s + '  (' + n.r + ' dBm)'; dl.appendChild(o); });
      msg('netmsg', true, (j.nets || []).length + ' network(s) found \u2014 click the name field to pick one.');
    }).catch(function(){ pollScan(); });
  }, 1000);
}
function testNet(n){
  msg('nettest', true, 'Testing SSID-' + n + '\u2026');
  fetch('/nettest?n=' + n).then(function(r){ return r.json(); }).then(function(j){
    if(!j.ok){ msg('nettest', false, j.err); return; }
    pollTest();
  }).catch(function(){ msg('nettest', false, 'Request failed.'); });
}
function pollTest(){
  setTimeout(function(){
    fetch('/netstatus').then(function(r){ return r.json(); }).then(function(j){
      if(j.state === 1){ pollTest(); return; }
      msg('nettest', j.state === 2, j.msg);
    }).catch(function(){ msg('nettest', false, 'Lost the access point during the test \u2014 reconnect to it; the result will show here.'); setTimeout(pollTest, 4000); });
  }, 1200);
}

/* ================= clock / reboot ================= */
function syncTime(){
  var d = new Date();
  var epoch = Math.floor(d.getTime() / 1000) - d.getTimezoneOffset() * 60;   /* wall-clock into the DS3231 */
  fetch('/synctime?epoch=' + epoch).then(function(r){ return r.json(); })
    .then(function(j){ alert(j.ok ? 'RTC synced: ' + j.time : 'Sync failed: ' + j.err); });
}
function rebootWifi(){
  if(!confirm('Restart now and try your saved WiFi networks (SSID-1, then SSID-2)? This access point goes away while it connects (about 30 s). If neither connects, the access point comes back.')) return;
  fetch('/reboot?wifi=1');
  document.body.innerHTML = '<div style="padding:40px;text-align:center;font-family:sans-serif">Restarting and joining your WiFi&hellip; check the server page in about 30 s. If it does not appear, the <b>XboxHapticLogger</b> access point comes back and you can reload this page.</div>';
}
function reboot(){
  if(!confirm('Reboot the ESP32? WiFi turns off while it searches for the Xbox controller for 1 minute. If none is found it tries your saved WiFi networks, then comes back as this access point.')) return;
  fetch('/reboot');
  document.body.innerHTML = '<div style="padding:40px;text-align:center;font-family:sans-serif">Rebooting&hellip; searching for the Xbox controller for 1 minute. If none is found it tries your saved WiFi networks, then this access point returns: reconnect to <b>XboxHapticLogger</b> and reload this page.</div>';
}

loadCfg(); loadFiles(); loadNet(); connect();
</script>
</body>
</html>
)HTMLPAGE";

#endif // WEBPAGE_H
