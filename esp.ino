/*
  ESP32 VPP Model - Clean ASCII UI + Simple Graph + 0.4s refresh
 
  City-scale settings (as requested):
  - Max city demand: 2000 GW
  - Renewable capacity limit: 1000 GW
 
  Behavior:
  - Potentiometer controls City Demand
  - Demand < 1000 GW: Renewable LED ON, Non-renew LED OFF
  - Demand >= 1000 GW: BOTH LEDs ON (Hybrid mode)
 
  Dashboard:
  - Clean ASCII UI (no weird characters)
  - Simple graph: City Demand + Threshold line
  - Refresh every 0.4 seconds
 
  Access:
  - WiFi SSID: VPP-ESP32
  - PASS: vpp12345
  - URL: http://192.168.4.1/
*/
 
#include <WiFi.h>
#include <WebServer.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Adafruit_INA219.h>
 
// ---------------- WiFi AP ----------------
const char* AP_SSID = "VPP-ESP32";
const char* AP_PASS = "vpp12345";
WebServer server(80);
 
// ---------------- OLED ----------------
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_RESET -1
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);
 
// ---------------- INA219 ----------------
Adafruit_INA219 ina219;
bool inaFound = false;
 
// ---------------- Pins ----------------
const int POT_PIN = 34;
const int LED_RENEWABLE = 26;
const int LED_NONRENEWABLE = 27;
 
// ---------------- City settings (in MW internally) ----------------
// 2000 GW = 2,000,000 MW
// 1000 GW = 1,000,000 MW
const float MAX_CITY_DEMAND_MW = 2000000.0f;
const float THRESHOLD_MW       = 1000000.0f;
 
// ---------------- PWM (no resistors) ----------------
const int PWM_FREQ = 5000;
const int PWM_RES  = 8;        // 0..255
const int PWM_SAFE_DUTY = 40;  // keep low since no resistors
 
// ---------------- Smoothing ----------------
const int SMOOTH_SAMPLES = 10;
int potSamples[SMOOTH_SAMPLES];
int sampleIndex = 0;
long sampleSum = 0;
 
// ---------------- Live values ----------------
float cityDemandMW = 0;
float busVoltage_V = 0;
float current_mA   = 0;
float power_mW     = 0;
 
// ---------- Helper: ADC -> MW ----------
float adcToMW(int adcValue) {
  return (adcValue / 4095.0f) * MAX_CITY_DEMAND_MW;
}
 
// ---------- Helper: MW -> string in GW (since you want GW) ----------
String formatGW(float mw) {
  float gw = mw / 1000.0f;
  // show without too many decimals for readability
  if (gw >= 100.0f) return String((int)gw) + " GW";
  return String(gw, 1) + " GW";
}
 
// ---------- Web UI (clean ASCII, simple graph) ----------
String htmlPage() {
  String page = R"HTML(
<!doctype html>
<html lang="en">
<head>
  <meta name="viewport" content="width=device-width,initial-scale=1">
  <title>VPP Dashboard</title>
  <style>
    body{font-family:Arial,Helvetica,sans-serif;margin:16px;background:#0b1020;color:#e9ecff}
    .wrap{max-width:900px;margin:0 auto}
    .card{background:#111a33;border:1px solid #22305a;border-radius:14px;padding:14px;margin:12px 0}
    h1{font-size:20px;margin:0 0 6px 0}
    .sub{color:#aab2d5;font-size:12px}
    .row{display:flex;justify-content:space-between;gap:10px;margin:8px 0}
    .label{color:#aab2d5}
    .value{font-weight:800}
    .badge{display:inline-block;padding:6px 10px;border-radius:999px;font-size:12px;font-weight:800}
    .renew{background:#13331f;color:#4ade80;border:1px solid #1e6b3a}
    .hyb{background:#332a12;color:#fbbf24;border:1px solid #7a5a12}
    canvas{width:100%;height:260px;border:1px solid #22305a;border-radius:12px;background:#0f1730}
    .small{color:#aab2d5;font-size:12px}
  </style>
</head>
<body>
<div class="wrap">
  <h1>Virtual Power Plant - Live Dashboard</h1>
  <div class="sub">Refresh: 0.4s | Connect WiFi: VPP-ESP32 | Open: http://192.168.4.1</div>
 
  <div class="card">
    <div class="row">
      <div><div class="label">City Demand</div><div class="value" id="demand">--</div></div>
      <div><div class="label">Renewable Limit</div><div class="value" id="limit">--</div></div>
      <div>
        <div class="label">Mode</div>
        <div id="modeBadge" class="badge">--</div>
      </div>
    </div>
    <div class="small" id="modeText">--</div>
  </div>
 
  <div class="card">
    <div class="label" style="font-weight:800;margin-bottom:10px;">City Demand Graph</div>
    <canvas id="chart" width="1000" height="320"></canvas>
    <div class="small">Line = demand. Dashed line = renewable limit.</div>
  </div>
 
  <div class="card">
    <div class="label" style="font-weight:800;margin-bottom:6px;">Real Load Meter (INA219)</div>
    <div class="row"><span class="label">Voltage</span><span class="value" id="v">--</span></div>
    <div class="row"><span class="label">Current</span><span class="value" id="i">--</span></div>
    <div class="row"><span class="label">Power</span><span class="value" id="p">--</span></div>
    <div class="small">If these show 0, check VIN+ and VIN- wiring and common GND.</div>
  </div>
</div>
 
<script>
  const REFRESH_MS = 400;     // 0.4 sec
  const MAX_POINTS = 240;     // ~96 sec history (240 * 0.4)
  const demandArr = [];
 
  function fmtGW_fromMW(mw){
    const gw = mw/1000.0;
    if(gw >= 100) return Math.round(gw) + " GW";
    return gw.toFixed(1) + " GW";
  }
 
  function drawChart(limitMW){
    const c = document.getElementById('chart');
    const ctx = c.getContext('2d');
    const W = c.width, H = c.height;
 
    // clear
    ctx.clearRect(0,0,W,H);
 
    // simple grid
    ctx.strokeStyle = 'rgba(255,255,255,0.08)';
    ctx.lineWidth = 1;
    for(let i=1;i<=4;i++){
      const y = i*H/5;
      ctx.beginPath(); ctx.moveTo(0,y); ctx.lineTo(W,y); ctx.stroke();
    }
 
    if(demandArr.length < 2) return;
 
    // scale based on 0..max seen or at least limit
    const maxSeen = Math.max(...demandArr, limitMW);
    const minVal = 0;
    const maxVal = maxSeen * 1.05; // little headroom
 
    const padL=50, padR=10, padT=10, padB=30;
    const plotW=W-padL-padR, plotH=H-padT-padB;
 
    const xAt = (i)=> padL + (i/(MAX_POINTS-1))*plotW;
    const yAt = (val)=> padT + (1-((val-minVal)/(maxVal-minVal)))*plotH;
 
    // threshold dashed line
    ctx.setLineDash([10,6]);
    ctx.strokeStyle = 'rgba(251,191,36,0.9)';
    ctx.lineWidth = 2;
    ctx.beginPath();
    ctx.moveTo(padL, yAt(limitMW));
    ctx.lineTo(padL+plotW, yAt(limitMW));
    ctx.stroke();
    ctx.setLineDash([]);
 
    // demand line
    ctx.strokeStyle = 'rgba(110,231,255,0.95)';
    ctx.lineWidth = 2.5;
    ctx.beginPath();
    for(let i=0;i<demandArr.length;i++){
      const x = xAt(i);
      const y = yAt(demandArr[i]);
      if(i===0) ctx.moveTo(x,y);
      else ctx.lineTo(x,y);
    }
    ctx.stroke();
 
    // labels
    ctx.fillStyle = 'rgba(233,236,255,0.85)';
    ctx.font = '12px Arial';
    ctx.fillText("0", 10, H-16);
    ctx.fillText(fmtGW_fromMW(maxVal), 10, 18);
    ctx.fillText("older", padL, H-10);
    ctx.fillText("newer", W-55, H-10);
    ctx.fillText("limit", padL+4, yAt(limitMW)-6);
  }
 
  async function refresh(){
    try{
      const r = await fetch('/api');
      const d = await r.json();
 
      const demandMW = parseFloat(d.cityDemandMW);
      const limitMW  = parseFloat(d.renewCapMW);
 
      document.getElementById('demand').textContent = fmtGW_fromMW(demandMW);
      document.getElementById('limit').textContent  = fmtGW_fromMW(limitMW);
 
      const badge = document.getElementById('modeBadge');
      const modeText = document.getElementById('modeText');
 
      if(d.mode === 'RENEWABLE_ONLY'){
        badge.className = 'badge renew';
        badge.textContent = 'RENEWABLE';
        modeText.textContent = 'Demand is within renewable capacity.';
      } else {
        badge.className = 'badge hyb';
        badge.textContent = 'HYBRID';
        modeText.textContent = 'Demand exceeds renewable capacity. Non-renewable supports demand.';
      }
 
      document.getElementById('v').textContent = parseFloat(d.voltageV).toFixed(2) + " V";
      document.getElementById('i').textContent = parseFloat(d.currentmA).toFixed(1) + " mA";
      document.getElementById('p').textContent = parseFloat(d.powerW).toFixed(3) + " W";
 
      demandArr.push(demandMW);
      while(demandArr.length > MAX_POINTS) demandArr.shift();
      drawChart(limitMW);
 
    } catch(e) {}
  }
 
  setInterval(refresh, REFRESH_MS);
  refresh();
</script>
</body>
</html>
)HTML";
  return page;
}
 
// ---------- Web API ----------
void handleApi() {
  const bool hybrid = (cityDemandMW >= THRESHOLD_MW);
  const String mode = hybrid ? "HYBRID" : "RENEWABLE_ONLY";
 
  float powerW = power_mW / 1000.0f;
 
  String json = "{";
  json += "\"cityDemandMW\":" + String(cityDemandMW, 1) + ",";
  json += "\"renewCapMW\":" + String(THRESHOLD_MW, 1) + ",";
  json += "\"mode\":\"" + mode + "\",";
  json += "\"voltageV\":" + String(busVoltage_V, 2) + ",";
  json += "\"currentmA\":" + String(current_mA, 1) + ",";
  json += "\"powerW\":" + String(powerW, 4);
  json += "}";
  server.send(200, "application/json", json);
}
 
void handleRoot() {
  server.send(200, "text/html", htmlPage());
}
 
void setup() {
  Serial.begin(115200);
  Wire.begin();
 
  // PWM attach (new ESP32 core style)
  ledcAttach(LED_RENEWABLE, PWM_FREQ, PWM_RES);
  ledcAttach(LED_NONRENEWABLE, PWM_FREQ, PWM_RES);
 
  ledcWrite(LED_RENEWABLE, PWM_SAFE_DUTY);
  ledcWrite(LED_NONRENEWABLE, 0);
 
  // OLED init
  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    while (true) delay(100);
  }
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
 
  // INA219 init
  inaFound = ina219.begin();
 
  // smoothing init
  for (int i = 0; i < SMOOTH_SAMPLES; i++) {
    potSamples[i] = analogRead(POT_PIN);
    sampleSum += potSamples[i];
  }
 
  // WiFi AP
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASS);
 
  // Web server
  server.on("/", handleRoot);
  server.on("/api", handleApi);
  server.begin();
}
 
void loop() {
  server.handleClient();
 
  // smooth pot
  int raw = analogRead(POT_PIN);
  sampleSum -= potSamples[sampleIndex];
  potSamples[sampleIndex] = raw;
  sampleSum += potSamples[sampleIndex];
  sampleIndex = (sampleIndex + 1) % SMOOTH_SAMPLES;
 
  int smoothADC = sampleSum / SMOOTH_SAMPLES;
  cityDemandMW = adcToMW(smoothADC);
 
  // LED logic
  if (cityDemandMW >= THRESHOLD_MW) {
    ledcWrite(LED_RENEWABLE, PWM_SAFE_DUTY);
    ledcWrite(LED_NONRENEWABLE, PWM_SAFE_DUTY);
  } else {
    ledcWrite(LED_RENEWABLE, PWM_SAFE_DUTY);
    ledcWrite(LED_NONRENEWABLE, 0);
  }
 
  // INA reads
  if (inaFound) {
    busVoltage_V = ina219.getBusVoltage_V();
    current_mA   = ina219.getCurrent_mA();
    power_mW     = ina219.getPower_mW();
  } else {
    busVoltage_V = 0; current_mA = 0; power_mW = 0;
  }
 
  // OLED (show GW clearly)
  display.clearDisplay();
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.println("VPP City Demand");
 
  display.setTextSize(2);
  display.setCursor(0, 18);
  // show integer GW on OLED for readability
  float demandGW = cityDemandMW / 1000.0f;
  display.print((int)demandGW);
  display.print(" GW");
 
  display.setTextSize(1);
  display.setCursor(0, 44);
  display.print("Mode: ");
  display.println((cityDemandMW >= THRESHOLD_MW) ? "HYBRID" : "RENEW");
 
  display.setCursor(0, 56);
  display.print("Bulb:");
  display.print(power_mW / 1000.0f, 2);
  display.print("W");
 
  display.display();
 
  delay(80);
}