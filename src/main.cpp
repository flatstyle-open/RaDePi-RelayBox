/*
 * ESP32 Wireless Relay Box Firmware (for RaDePi CNC DRO)
 * Copyright (c) 2026 RaDePi Project (flatstyle-open)
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */



#include <Arduino.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <WebServer.h>
#include <WiFiServer.h>
#include <Preferences.h>

// ==========================================
// 0. 全体概要と構成の考え方
// ==========================================
// 離れた場所のコンセント付近や遠隔テスト用機材に置く「無線リレーボックス（ESP32 WROOM）」用です。
// ・DRO、無線ESP32ペンダント、ブラウザ管理画面のどこから操作しても、
//   現在の各リレーON/OFF状態が管理画面のランプとボタン表示に反映されます。
// ・受け口：
//     1) TCP ポート 8888 ：DROやペンダントからの1行コマンド受信（例: "R1:ON", "R1:TOGGLE", "R2:HOLD"）
//     2) HTTP ポート 80   ：ブラウザ管理画面（/）、状態JSON取得（/status）、HTTPコマンド実行（/cmd）

// ==========================================
// 1. リレー設定構造体とピン定義
// ==========================================
struct RelayCfg {
  String id;                // コマンド指定用の短いID（例: "R1", "R2", "R3", "R4"）
  String label;             // 管理画面やログに表示する名称（例: "DUST", "COMP", "PWR_A", "TEST1"）
  int pin;                  // ESP32 WROOM の出力GPIO番号
  bool activeHigh;          // true = GPIOがHIGHでリレーON、false = GPIOがLOWでリレーON
  bool state;               // 現在の論理状態（true = ON, false = OFF）
  unsigned long lastHoldMs; // HOLD（長押し維持）コマンドを最後に受け取った時刻(ms)
};

const int RELAY_COUNT = 4; // 1chリレーモジュール4ch分（管理画面からID/名称/GPIO/極性を変更可能）
RelayCfg relays[RELAY_COUNT];

String wifiSsid = "";
String wifiPass = "";
String uiLang   = "ja"; // "ja" または "en"
bool isApMode   = false;

WebServer httpServer(80);   // ブラウザ管理画面・状態取得・HTTPコマンド受付（ポート80）
WiFiServer tcpServer(8888); // DRO / ペンダントからのTCPコマンド受付（ポート8888）
Preferences prefs;          // 不揮発メモリ（再起動後も設定を保持）

const unsigned long HOLD_TIMEOUT_MS = 1500; // モーメンタリ無通信タイムアウト（1.5秒で自動OFF）

bool isEn() {
  return uiLang == "en";
}

// 論理状態（state）と極性（activeHigh）から実際のGPIO電圧（HIGH/LOW）を決めて出力する
void applyPinState(int idx) {
  bool level = relays[idx].activeHigh ? relays[idx].state : !relays[idx].state;
  digitalWrite(relays[idx].pin, level ? HIGH : LOW);
}

// 指定チャンネルのリレーを ON / OFF する共通関数
void setRelay(int idx, bool on, bool isHold = false) {
  if (idx < 0 || idx >= RELAY_COUNT) return;
  relays[idx].state = on;
  if (on && isHold) {
    relays[idx].lastHoldMs = millis();
  } else if (!on) {
    relays[idx].lastHoldMs = 0;
  }
  applyPinState(idx);
  Serial.printf("Relay [%s:%s] -> %s\n", relays[idx].id.c_str(), relays[idx].label.c_str(), on ? "ON" : "OFF");
}

// 現在のON/OFFを反転させる（トグル動作）
void toggleRelay(int idx) {
  if (idx < 0 || idx >= RELAY_COUNT) return;
  setRelay(idx, !relays[idx].state, false);
}

// 受信した文字列（"R1" や "16" や "1" など）からチャンネル番号（0〜3）を探す
int findRelayIndex(String idOrPin) {
  idOrPin.trim();
  idOrPin.toUpperCase();
  for (int i = 0; i < RELAY_COUNT; i++) {
    String idUp = relays[i].id;
    idUp.toUpperCase();
    if (idUp == idOrPin || String(relays[i].pin) == idOrPin) {
      return i;
    }
  }
  if (idOrPin.startsWith("R")) {
    int n = idOrPin.substring(1).toInt() - 1;
    if (n >= 0 && n < RELAY_COUNT) return n;
  }
  int n = idOrPin.toInt() - 1;
  if (n >= 0 && n < RELAY_COUNT) return n;
  return -1;
}

// ==========================================
// 2. 受信コマンド解釈処理
// ==========================================
String handleCommandText(String raw) {
  raw.trim();
  if (raw.length() == 0) return "ERR:EMPTY";
  String up = raw;
  up.toUpperCase();

  if (up == "ALL:OFF" || up == "OFF:ALL") {
    for (int i = 0; i < RELAY_COUNT; i++) setRelay(i, false, false);
    return "OK:ALL_OFF";
  }
  if (up == "STATUS") {
    String res = "OK";
    for (int i = 0; i < RELAY_COUNT; i++) {
      res += " " + relays[i].id + "=" + (relays[i].state ? "1" : "0");
    }
    return res;
  }

  int sep = up.indexOf(':');
  if (sep <= 0) return "ERR:FORMAT";
  String target = up.substring(0, sep);
  String act = up.substring(sep + 1);

  int idx = findRelayIndex(target);
  if (idx < 0) return "ERR:NOT_FOUND";

  if (act == "ON" || act == "1") {
    setRelay(idx, true, false);
    return "OK:" + relays[idx].id + ":ON";
  } else if (act == "OFF" || act == "0") {
    setRelay(idx, false, false);
    return "OK:" + relays[idx].id + ":OFF";
  } else if (act == "TOGGLE" || act == "T") {
    toggleRelay(idx);
    return "OK:" + relays[idx].id + ":" + (relays[idx].state ? "ON" : "OFF");
  } else if (act == "HOLD" || act == "KEEP") {
    setRelay(idx, true, true);
    return "OK:" + relays[idx].id + ":HOLD";
  }
  return "ERR:ACTION";
}

// ==========================================
// 3. 保存設定の読み込みとGPIO初期化
// ==========================================
void loadConfig() {
  const char* defIds[RELAY_COUNT]    = {"R1",   "R2",   "R3",  "R4"};
  const char* defLabels[RELAY_COUNT] = {"DUST", "COMP", "VAC", "LED"};
  const int defPins[RELAY_COUNT]     = {16,     17,     18,    19};

  prefs.begin("relay_box", true);
  wifiSsid = prefs.getString("ssid", "");
  wifiPass = prefs.getString("pass", "");
  uiLang   = prefs.getString("lang", "ja");
  if (uiLang != "ja" && uiLang != "en") uiLang = "ja";

  for (int i = 0; i < RELAY_COUNT; i++) {
    relays[i].id         = prefs.getString(("id" + String(i)).c_str(), defIds[i]);
    relays[i].label      = prefs.getString(("lb" + String(i)).c_str(), defLabels[i]);
    relays[i].pin        = prefs.getInt(("pn" + String(i)).c_str(), defPins[i]);
    relays[i].activeHigh = prefs.getBool(("ah" + String(i)).c_str(), true);
    relays[i].state      = false;
    relays[i].lastHoldMs = 0;
  }
  prefs.end();
}

void initPins() {
  for (int i = 0; i < RELAY_COUNT; i++) {
    pinMode(relays[i].pin, OUTPUT);
    applyPinState(i);
  }
}

String esc(String s) {
  s.replace("&", "&amp;");
  s.replace("<", "&lt;");
  s.replace(">", "&gt;");
  s.replace("\"", "&quot;");
  return s;
}

// ==========================================
// 4. Web管理画面（状態ランプ・操作ボタン・自動同期・日英切替・設定・配線カンペ）
// ==========================================
void handleRoot() {
  bool en = isEn();
  String connText = isApMode
    ? (en ? "AP Mode (192.168.4.1)" : "APモード (192.168.4.1)")
    : (en ? ("STA Connected (" + WiFi.localIP().toString() + " / http://relaybox.local)")
          : ("STA接続中 (" + WiFi.localIP().toString() + " / http://relaybox.local)"));

  String html = "<!DOCTYPE html><html lang='" + String(en ? "en" : "ja") + "'><head><meta charset='UTF-8'>";
  html += "<meta name='viewport' content='width=device-width,initial-scale=1'>";
  html += "<title>" + String(en ? "ESP32 Relay Box Control" : "ESP32 リレーボックス管理・操作") + "</title><style>";
  html += "body{font-family:sans-serif;margin:16px;background:#f4f4f4;font-size:14px;line-height:1.5;color:#222;}";
  html += ".box{background:#fff;padding:14px;border:1px solid #ccc;max-width:820px;margin-bottom:14px;border-radius:4px;}";
  html += ".topbar{display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:8px;max-width:820px;margin-bottom:10px;}";
  html += ".lang-group button{padding:6px 12px;border:1px solid #666;border-radius:4px;background:#fff;cursor:pointer;font-weight:bold;}";
  html += ".lang-group button.active{background:#0d6efd;color:#fff;border-color:#0d6efd;}";
  html += ".warn{background:#fff3cd;border:2px solid #dc3545;color:#721c24;padding:10px;margin-top:10px;border-radius:4px;}";
  html += "code{background:#eee;padding:2px 5px;border-radius:3px;font-family:monospace;}";
  html += "table{border-collapse:collapse;width:100%;margin-top:8px;}th,td{border:1px solid #ccc;padding:7px;text-align:left;}";
  html += "th{background:#eee;}";
  html += "input[type=text],input[type=password],input[type=number],select{width:95%;padding:4px;box-sizing:border-box;}";
  html += ".ctrl-grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(230px,1fr));gap:10px;margin-top:10px;}";
  html += ".rcard{border:1px solid #bbb;border-radius:6px;padding:10px;background:#fafafa;}";
  html += ".rcard.on{border-color:#198754;background:#edf7f1;}";
  html += ".rhead{display:flex;justify-content:space-between;align-items:center;margin-bottom:8px;font-weight:bold;}";
  html += ".badge{padding:2px 8px;border-radius:10px;font-size:12px;color:#fff;background:#6c757d;}";
  html += ".badge.on{background:#198754;}";
  html += ".rbtns button{padding:5px 9px;margin-right:4px;cursor:pointer;border:1px solid #888;border-radius:4px;background:#fff;font-size:12px;}";
  html += ".rbtns button.btn-on:hover{background:#d1e7dd;}";
  html += ".rbtns button.btn-off:hover{background:#f8d7da;}";
  html += ".rbtns button.btn-tog:hover{background:#cfe2ff;}";
  html += ".alloff-btn{padding:6px 14px;background:#dc3545;color:#fff;border:none;border-radius:4px;cursor:pointer;font-weight:bold;}";
  html += ".save-btn{padding:8px 16px;background:#198754;color:#fff;border:none;border-radius:4px;cursor:pointer;font-weight:bold;}";
  html += "</style></head><body>";

  html += "<div class='topbar'>";
  html += "<h2 style='margin:0;'>" + String(en ? "ESP32 Wireless Relay Box (TCP:8888 / HTTP:80)" : "ESP32 無線リレーボックス (TCP:8888 / HTTP:80)") + "</h2>";
  html += "<div class='lang-group'>";
  html += "<button type='button' class='" + String(!en ? "active" : "") + "' onclick=\"setLang('ja')\">日本語</button> ";
  html += "<button type='button' class='" + String(en ? "active" : "") + "' onclick=\"setLang('en')\">English</button>";
  html += "</div></div>";

  html += "<div class='box'>";
  html += "<div style='display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:8px;'>";
  html += "<div><b>" + String(en ? "Connection:" : "接続状態:") + "</b> " + connText +
          " <span style='color:#666;font-size:12px;'>" + String(en ? "(auto-sync every 1.5s)" : "(1.5秒ごとに状態同期)") + "</span></div>";
  html += "<button type='button' class='alloff-btn' onclick=\"sendCmd('ALL:OFF')\">" + String(en ? "ALL OFF" : "全リレー OFF") + "</button>";
  html += "</div>";

  html += "<div class='ctrl-grid'>";
  for (int i = 0; i < RELAY_COUNT; i++) {
    bool isOn = relays[i].state;
    html += "<div id='card_" + String(i) + "' class='rcard" + String(isOn ? " on" : "") + "'>";
    html += "<div class='rhead'>";
    html += "<span>" + esc(relays[i].id) + " : " + esc(relays[i].label) + " <small style='color:#666;'>(GPIO " + String(relays[i].pin) + ")</small></span>";
    html += "<span id='badge_" + String(i) + "' class='badge" + String(isOn ? " on" : "") + "'>" + String(isOn ? "ON" : "OFF") + "</span>";
    html += "</div>";
    html += "<div class='rbtns'>";
    html += "<button type='button' class='btn-on' onclick=\"sendCmd('" + esc(relays[i].id) + ":ON')\">ON</button>";
    html += "<button type='button' class='btn-off' onclick=\"sendCmd('" + esc(relays[i].id) + ":OFF')\">OFF</button>";
    html += "<button type='button' class='btn-tog' onclick=\"sendCmd('" + esc(relays[i].id) + ":TOGGLE')\">" + String(en ? "TOGGLE" : "切替") + "</button>";
    html += "</div></div>";
  }
  html += "</div>";
  html += "<div id='st' style='margin-top:8px;font-weight:bold;color:#0056b3;'>" + String(en ? "Response: Ready" : "応答: 待機中") + "</div>";
  html += "</div>";

  html += "<form action='/save' method='POST'>";
  html += "<input type='hidden' name='lang' value='" + esc(uiLang) + "'>";
  html += "<div class='box'><h3>" + String(en ? "Wi-Fi Settings" : "Wi-Fi設定") + "</h3>";
  html += (en ? "SSID (leave blank to start in AP mode):<br>" : "SSID（空欄ならAPモードで起動）:<br>");
  html += "<input type='text' name='ssid' value='" + esc(wifiSsid) + "'><br><br>";
  html += (en ? "Password:<br>" : "パスワード:<br>");
  html += "<input type='password' name='pass' value='" + esc(wifiPass) + "'></div>";

  html += "<div class='box'><h3>" + String(en ? "Relay Channel Settings" : "リレーチャンネル設定") + "</h3>";
  html += "<table><tr>";
  html += "<th>ID</th>";
  html += "<th>" + String(en ? "Label" : "表示名") + "</th>";
  html += "<th>" + String(en ? "GPIO Pin" : "GPIO番号") + "</th>";
  html += "<th>" + String(en ? "Polarity" : "動作極性") + "</th></tr>";
  for (int i = 0; i < RELAY_COUNT; i++) {
    html += "<tr><td><input type='text' name='id" + String(i) + "' value='" + esc(relays[i].id) + "'></td>";
    html += "<td><input type='text' name='lb" + String(i) + "' value='" + esc(relays[i].label) + "'></td>";
    html += "<td><input type='number' name='pn" + String(i) + "' value='" + String(relays[i].pin) + "'></td>";
    html += "<td><select name='ah" + String(i) + "'>";
    html += "<option value='1'" + String(relays[i].activeHigh ? " selected" : "") + ">" + String(en ? "HIGH (Active High)" : "HIGH（HIGHでON）") + "</option>";
    html += "<option value='0'" + String(!relays[i].activeHigh ? " selected" : "") + ">" + String(en ? "LOW (Active Low)" : "LOW（LOWでON）") + "</option>";
    html += "</select></td></tr>";
  }
  html += "</table><br><button type='submit' class='save-btn'>" + String(en ? "Save & Reboot" : "設定を保存して再起動") + "</button></div></form>";

  html += "<div class='box'><h3>" + String(en ? "Wiring & Pin Reference (USB Power + Relay Modules)" : "配線・ピン配置カンペ（USB給電 ＋ 1chリレー複数接続用）") + "</h3>";
  html += "<table><tr>";
  html += "<th>" + String(en ? "Target" : "接続先") + "</th>";
  html += "<th>" + String(en ? "Relay Terminal" : "1chリレー側の端子") + "</th>";
  html += "<th>" + String(en ? "ESP32 WROOM Pin" : "ESP32 WROOM 側の接続先") + "</th>";
  html += "<th>" + String(en ? "Notes" : "備考") + "</th></tr>";
  html += "<tr><td><b>R1 (Default: DUST)</b></td><td>IN / SIG</td><td><b>GPIO 16</b></td><td>" + String(en ? "Boot-safe pin" : "起動時安定ピン") + "</td></tr>";
  html += "<tr><td><b>R2 (Default: COMP)</b></td><td>IN / SIG</td><td><b>GPIO 17</b></td><td>" + String(en ? "Boot-safe pin" : "起動時安定ピン") + "</td></tr>";
  html += "<tr><td><b>R3 (Default: VAC)</b></td><td>IN / SIG</td><td><b>GPIO 18</b></td><td>" + String(en ? "Boot-safe pin" : "起動時安定ピン") + "</td></tr>";
  html += "<tr><td><b>R4 (Default: LED)</b></td><td>IN / SIG</td><td><b>GPIO 19</b></td><td>" + String(en ? "Boot-safe pin" : "起動時安定ピン") + "</td></tr>";
  html += "<tr><td><b>" + String(en ? "Relay Power (+)" : "リレー電源(+)") + "</b></td><td>DC+ / VCC (5V)</td><td><b>VIN / 5V</b> (" + String(en ? "3V relay: 3V3" : "3Vリレー時は 3V3") + ")</td><td>" + String(en ? "5V from USB adapter" : "USB充電器から5V供給") + "</td></tr>";
  html += "<tr><td><b>" + String(en ? "Relay Power (-)" : "リレー電源(-)") + "</b></td><td>DC- / GND</td><td><b>GND</b></td><td>" + String(en ? "Common ground with ESP32" : "ESP32とGND共通化") + "</td></tr>";
  html += "</table>";

  if (en) {
    html += "<div class='warn'><b>[Wiring & Safety Notes]</b><br>";
    html += "- If your relay module has a <code>HIGH / LOW</code> jumper, set it to <b>HIGH</b> to reduce boot glitches.<br>";
    html += "- <b>GPIO 34, 35, 36, 39</b> are input-only and must not be used for relay outputs.<br>";
    html += "- Always disconnect mains power before wiring AC loads, and use adequately rated relays/SSRs for inductive loads.</div>";
  } else {
    html += "<div class='warn'><b>【配線・安全上の注意】</b><br>";
    html += "・リレーモジュールに <code>HIGH / LOW</code> 切替ジャンパーがある場合は、基本 <b>HIGH</b> 側にしておくと起動時の誤動作を防げます。<br>";
    html += "・<b>GPIO 34, 35, 36, 39</b> は入力専用のため、リレー出力には使わないでください。<br>";
    html += "・AC100V機器の配線は必ず電源を抜いた状態で行い、集塵機やコンプレッサーなど起動電流が大きい機器は接点溶着防止のため大容量リレー/SSR経由で扱ってください。</div>";
  }
  html += "</div>";

  String jsLang = en ? "en" : "ja";
  html += "<script>const UI_LANG='" + jsLang + "';\n";
  html += R"rawliteral(
const I18N = {
  ja: { respPrefix: '応答: ', errPrefix: '通信エラー: ' },
  en: { respPrefix: 'Response: ', errPrefix: 'Comm Error: ' }
};

function applyStates(list) {
  if (!Array.isArray(list)) return;
  list.forEach((item, idx) => {
    const card = document.getElementById('card_' + idx);
    const badge = document.getElementById('badge_' + idx);
    if (!card || !badge) return;
    const isOn = !!item.state;
    card.classList.toggle('on', isOn);
    badge.classList.toggle('on', isOn);
    badge.textContent = isOn ? 'ON' : 'OFF';
  });
}

function refreshStatus() {
  fetch('/status', { cache: 'no-store' })
    .then(r => r.json())
    .then(data => applyStates(data.relays))
    .catch(() => {});
}

function sendCmd(c) {
  const m = I18N[UI_LANG] || I18N.ja;
  fetch('/cmd?cmd=' + encodeURIComponent(c), { cache: 'no-store' })
    .then(r => r.text())
    .then(t => {
      document.getElementById('st').innerText = m.respPrefix + t;
      refreshStatus();
    })
    .catch(err => {
      document.getElementById('st').innerText = m.errPrefix + err;
    });
}

function setLang(lang) {
  fetch('/lang?lang=' + encodeURIComponent(lang), { cache: 'no-store' })
    .then(() => location.reload())
    .catch(() => location.reload());
}

refreshStatus();
setInterval(refreshStatus, 1500);
</script></body></html>
)rawliteral";

  httpServer.send(200, "text/html", html);
}

void handleLang() {
  if (httpServer.hasArg("lang")) {
    String nextLang = httpServer.arg("lang");
    nextLang.toLowerCase();
    if (nextLang == "en" || nextLang == "ja") {
      uiLang = nextLang;
      prefs.begin("relay_box", false);
      prefs.putString("lang", uiLang);
      prefs.end();
    }
  }
  httpServer.send(200, "text/plain", "OK:" + uiLang);
}

void handleStatusJson() {
  String json = "{\"lang\":\"" + esc(uiLang) + "\",\"relays\":[";
  for (int i = 0; i < RELAY_COUNT; i++) {
    if (i > 0) json += ",";
    json += "{\"id\":\"" + esc(relays[i].id) + "\",";
    json += "\"label\":\"" + esc(relays[i].label) + "\",";
    json += "\"pin\":" + String(relays[i].pin) + ",";
    json += "\"state\":" + String(relays[i].state ? "true" : "false") + "}";
  }
  json += "]}";
  httpServer.send(200, "application/json", json);
}

void handleHttpCmd() {
  if (!httpServer.hasArg("cmd")) {
    httpServer.send(400, "text/plain", "ERR:NO_CMD");
    return;
  }
  String out = handleCommandText(httpServer.arg("cmd"));
  httpServer.send(out.startsWith("OK") ? 200 : 400, "text/plain", out);
}

void handleSave() {
  prefs.begin("relay_box", false);
  if (httpServer.hasArg("ssid")) prefs.putString("ssid", httpServer.arg("ssid"));
  if (httpServer.hasArg("pass")) prefs.putString("pass", httpServer.arg("pass"));
  if (httpServer.hasArg("lang")) {
    String l = httpServer.arg("lang");
    if (l == "en" || l == "ja") prefs.putString("lang", l);
  }
  for (int i = 0; i < RELAY_COUNT; i++) {
    if (httpServer.hasArg("id" + String(i))) prefs.putString(("id" + String(i)).c_str(), httpServer.arg("id" + String(i)));
    if (httpServer.hasArg("lb" + String(i))) prefs.putString(("lb" + String(i)).c_str(), httpServer.arg("lb" + String(i)));
    if (httpServer.hasArg("pn" + String(i))) prefs.putInt(("pn" + String(i)).c_str(), httpServer.arg("pn" + String(i)).toInt());
    if (httpServer.hasArg("ah" + String(i))) prefs.putBool(("ah" + String(i)).c_str(), httpServer.arg("ah" + String(i)) == "1");
  }
  prefs.end();
  String msg = isEn()
    ? "<!DOCTYPE html><meta charset='UTF-8'><h3>Saved. Rebooting...</h3>"
    : "<!DOCTYPE html><meta charset='UTF-8'><h3>保存しました。再起動します...</h3>";
  httpServer.send(200, "text/html", msg);
  delay(800);
  ESP.restart();
}

// ==========================================
// 5. Wi-Fi接続（失敗時は設定用APモードで起動）
// ==========================================
void setupWiFi() {
  if (wifiSsid.length() > 0) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
    unsigned long t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 10000) {
      delay(400);
    }
    if (WiFi.status() == WL_CONNECTED) {
      isApMode = false;
      Serial.println("RelayBox Connected! IP: " + WiFi.localIP().toString());
      return;
    }
  }
  WiFi.mode(WIFI_AP);
  WiFi.softAP("RaDePi_RelayBox_Setup");
  isApMode = true;
  Serial.println("RelayBox AP Mode: 192.168.4.1");
}

// ==========================================
// 6. 起動時処理（setup）と常時ループ（loop）
// ==========================================
void setup() {
  Serial.begin(115200);
  loadConfig();
  initPins();
  setupWiFi();

  if (MDNS.begin("relaybox")) {
    Serial.println("mDNS started: http://relaybox.local");
  }

  httpServer.on("/", handleRoot);
  httpServer.on("/lang", handleLang);
  httpServer.on("/status", handleStatusJson);
  httpServer.on("/cmd", handleHttpCmd);
  httpServer.on("/save", HTTP_POST, handleSave);
  httpServer.begin();
  tcpServer.begin();
  Serial.println("RelayBox TCP:8888 & HTTP:80 ready.");
}

void loop() {
  httpServer.handleClient();

  unsigned long now = millis();
  for (int i = 0; i < RELAY_COUNT; i++) {
    if (relays[i].lastHoldMs > 0 && (now - relays[i].lastHoldMs > HOLD_TIMEOUT_MS)) {
      Serial.printf("Hold timeout on %s -> AUTO OFF\n", relays[i].id.c_str());
      setRelay(i, false, false);
    }
  }

  WiFiClient client = tcpServer.available();
  if (client) {
    unsigned long waitStart = millis();
    String line = "";
    while (client.connected() && millis() - waitStart < 25) {
      while (client.available()) {
        char c = client.read();
        if (c == '\n' || c == '\r') {
          if (line.length() > 0) {
            String resp = handleCommandText(line);
            client.println(resp);
            line = "";
          }
        } else {
          line += c;
        }
      }
      delay(1);
    }
    if (line.length() > 0) {
      String resp = handleCommandText(line);
      client.println(resp);
    }
    client.stop();
  }
}
