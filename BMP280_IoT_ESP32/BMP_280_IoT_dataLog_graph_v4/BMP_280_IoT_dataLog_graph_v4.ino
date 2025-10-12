/* ESP32 Web Logger: Temperature, Pressure, Altitude (BMP280) + Runtime, Charts, QR placeholder */

#include <WiFi.h>
#include <WebServer.h>
#include <SPIFFS.h>
#include <FS.h>
#include <time.h>
#include <Wire.h>
#include <Adafruit_BMP280.h>

const char* WIFI_SSID     = "WIFI_SSID";
const char* WIFI_PASSWORD = "WIFI_PASSWORD";

const char* TZ_INFO = "UTC-6"; // GMT+6 for BD (POSIX-style TZ)
const char* NTP_SERVER_1 = "pool.ntp.org";
const char* NTP_SERVER_2 = "time.nist.gov";

const char* CSV_PATH = "/data.csv";
const uint32_t LOG_INTERVAL_MS = 5000;
const size_t MAX_CSV_SIZE = 2 * 1024 * 1024;

// Backfill rows for charts
const size_t HISTORY_LINES = 500;

const float SITE_ALTITUDE_M = 250.0f;
const bool  USE_FIXED_SEA_LEVEL_P = true; //using constant sea level pressure
const float FIXED_SEA_LEVEL_hPa  = 1013.25f;

WebServer server(80);
Adafruit_BMP280 bmp;

volatile float g_tempC = NAN;
volatile float g_pressPa = NAN;
volatile float g_press_hPa = NAN;
volatile float g_alt_m = NAN;
volatile float g_seaLevel_hPa = NAN;

unsigned long lastLog = 0;
unsigned long startMillis = 0;
uint32_t entriesLogged = 0;

// Time helpers
String formatTimeISO(time_t t) {
  struct tm tm;
  localtime_r(&t, &tm);
  char buf[32];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
  return String(buf);
}
time_t nowUnix() { time_t now; time(&now); return now; }
bool timeIsSet() {
  time_t now = nowUnix();
  struct tm tm;
  localtime_r(&now, &tm);
  return (tm.tm_year + 1900) >= 2021;
}
void initTime() {
  configTzTime(TZ_INFO, NTP_SERVER_1, NTP_SERVER_2);
  for (int i = 0; i < 20 && !timeIsSet(); i++) delay(500);
}

// BMP280
bool sensorBegin() {
  Wire.begin();
  if (!bmp.begin(0x76) && !bmp.begin(0x77)) {
    Serial.println("BMP280 not found");
    return false;
  }
  bmp.setSampling(
    Adafruit_BMP280::MODE_NORMAL,
    Adafruit_BMP280::SAMPLING_X2,
    Adafruit_BMP280::SAMPLING_X16,
    Adafruit_BMP280::FILTER_X16,
    Adafruit_BMP280::STANDBY_MS_125
  );
  return true;
}
float seaLevelFromStation(float station_hPa, float altitude_m) {
  return station_hPa / powf(1.0f - (altitude_m / 44330.0f), 5.255f);
}
float altitudeFromSeaLevel(float station_hPa, float seaLevel_hPa) {
  if (seaLevel_hPa <= 0) return NAN;
  return 44330.0f * (1.0f - powf(station_hPa / seaLevel_hPa, 0.190294957f));
}
bool readSensors(float& tempC, float& pressPa, float& press_hPa, float& alt_m, float& seaLevel_hPa) {
  tempC = bmp.readTemperature();
  float pPa = bmp.readPressure();
  pressPa  = pPa;
  press_hPa = pPa * 0.01f;
  seaLevel_hPa = USE_FIXED_SEA_LEVEL_P ? FIXED_SEA_LEVEL_hPa
                                       : seaLevelFromStation(press_hPa, SITE_ALTITUDE_M);
  alt_m = altitudeFromSeaLevel(press_hPa, seaLevel_hPa);
  if (!isfinite(tempC) || !isfinite(pressPa) || pressPa < 30000 || pressPa > 110000) return false;
  if (!isfinite(alt_m)) alt_m = NAN;
  return true;
}

// CSV
bool ensureCSVHeader() {
  if (!SPIFFS.exists(CSV_PATH)) {
    File f = SPIFFS.open(CSV_PATH, FILE_WRITE);
    if (!f) return false;
    f.println("timestamp,temp_C,pressure_Pa,pressure_hPa,altitude_m,seaLevel_hPa");
    f.close();
  }
  return true;
}
bool appendCSV(const String& line) {
  if (!ensureCSVHeader()) return false;
  File fsize = SPIFFS.open(CSV_PATH, FILE_READ);
  if (!fsize) return false;
  size_t sz = fsize.size();
  fsize.close();
  if (sz > MAX_CSV_SIZE) {
    SPIFFS.remove("/data_old.csv");
    SPIFFS.rename(CSV_PATH, "/data_old.csv");
    if (!ensureCSVHeader()) return false;
  }
  File f = SPIFFS.open(CSV_PATH, FILE_APPEND);
  if (!f) return false;
  f.println(line);
  f.close();
  return true;
}

// Tail N lines of CSV
String tailCSVLines(const char* path, size_t lines) {
  if (!SPIFFS.exists(path)) return "";
  File f = SPIFFS.open(path, FILE_READ);
  if (!f) return "";
  if (lines == 0) { f.close(); return ""; }

  size_t size = f.size();
  int64_t pos = size;
  size_t nl = 0;
  const size_t chunk = 512;

  while (pos > 0 && nl <= lines) {
    size_t step = pos >= (int64_t)chunk ? chunk : pos;
    pos -= step;
    f.seek(pos);
    String s = f.readStringUntil('\0');
    for (int i = s.length() - 1; i >= 0; --i) {
      if (s[i] == '\n') {
        nl++;
        if (nl > lines) {
          pos += i + 1;
          goto DONE;
        }
      }
    }
  }
DONE:
  // Read header
  f.seek(0);
  String header = f.readStringUntil('\n');
  if (pos < (int64_t)f.position()) pos = f.position(); // start after header
  f.seek(pos);
  String out = header + "\n";
  while (f.available()) {
    out += (char)f.read();
    if (out.length() > 200000) break;
  }
  f.close();
  return out;
}

// HTML + JS
String htmlPage() {
  String html = R"HTML(<!doctype html>
<html>
<head>
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>ESP32 Env Logger</title>
<style>
  :root { color-scheme: light dark; }
  body { font-family: system-ui, -apple-system, Segoe UI, Roboto, sans-serif; margin:0; padding:1rem; }
  .card { max-width: 1100px; margin: 0 auto; padding: 1rem; border-radius: 12px; border: 1px solid #ccc3; }
  h1 { font-size: 1.25rem; margin: 0 0 .75rem; }
  .row { display:flex; gap:1rem; flex-wrap:wrap; }
  .tile { flex:1 1 220px; padding:.75rem; border-radius: 10px; background:#0001; min-width:220px; }
  .small { color:#666; font-size:.9rem; }
  button, a.btn { display:inline-block; padding:.6rem 1rem; border-radius:8px; border:1px solid #8885; background:#eee; text-decoration:none; color:#222021; }
  .footer { margin-top:1rem; font-size:.85rem; color:#666; }
  code { background:#0002; padding:0 .25rem; border-radius:4px; }

  .charts { 
    display:grid; 
    gap:1rem; 
    grid-template-columns: 1fr; 
    justify-items: stretch;
  }
  @media (min-width:900px){
    .charts { 
      grid-template-columns: 1fr 1fr; 
      justify-items: center; /* center lone last item */
    }
    .charts > .tile { width: 100%; }
  }
  .chart { height: 260px; position: relative; }
  .chart canvas { width: 100%; height: 100%; display:block; }
  .axis-label { position:absolute; font-size:12px; color: inherit; pointer-events:none; }
  .axis-left { left: 0; top: 0; bottom: 0; width: 48px; display:flex; flex-direction:column; justify-content:space-between; align-items:flex-start; padding: 4px; }
  .axis-bottom { left: 48px; right: 0; bottom: 0; height: 18px; display:flex; justify-content:space-between; align-items:flex-end; padding: 0 6px; }
  .plotpad { position:absolute; left: 48px; right: 6px; top: 6px; bottom: 18px; } /* inner plot area with margins so labels never overlap */
  
  /* QR placeholder styles */
  .qr-wrap { display:flex; justify-content:center; padding: .5rem; }
  .qr-box { padding: .75rem; border: 1px dashed #8885; border-radius: 10px; background:#0001; text-align:center; }
</style>
</head>
<body>
<div class="card">
  <h1>ESP32 Environmental Logger (BMP280)</h1>
  <div class="row">
    <div class="tile"><div class="small">Temperature</div><div id="temp" style="font-size:2rem;">--</div></div>
    <div class="tile"><div class="small">Pressure</div><div id="press" style="font-size:2rem;">--</div><div class="small" id="pressPa">--</div></div>
    <div class="tile"><div class="small">Altitude</div><div id="alt" style="font-size:2rem;">--</div><div class="small">Using SLP: <span id="slp">--</span></div></div>
    <div class="tile"><div class="small">Timestamp</div><div id="ts" style="font-size:1.2rem;">--</div><div class="small">Device IP: <code id="ip">--</code></div></div>
  </div>

  <div class="row" style="margin-top: .5rem;">
    <div class="tile">
      <div class="small">Runtime</div>
      <div id="uptime" style="font-size:1.2rem;">--</div>
      <div class="small">Entries Logged: <span id="entries">--</span></div>
      <div class="small">Log Interval: <span id="interval">--</span> ms</div>
      <div class="small">CSV Size: <span id="csvsize">--</span></div>
    </div>
  </div>

  <p style="margin-top: .5rem;">
    <a class="btn" href="/data.csv">Download CSV</a>
    <button id="clear">Clear CSV</button>
  </p>

  <div class="charts">
    <!-- Each chart has: axis-left div, axis-bottom div, plotpad (canvas draws inside) -->
    <div class="tile">
      <div class="small">Temperature (°C)</div>
      <div id="chartT" class="chart">
        <div class="axis-label axis-left"><div id="yTmax">--</div><div id="yTmin">--</div></div>
        <div class="axis-label axis-bottom"><div id="xTmin">--</div><div id="xTmid">--</div><div id="xTmax">--</div></div>
        <div class="plotpad"><canvas></canvas></div>
      </div>
    </div>

    <div class="tile">
      <div class="small">Pressure (hPa)</div>
      <div id="chartP" class="chart">
        <div class="axis-label axis-left"><div id="yPmax">--</div><div id="yPmin">--</div></div>
        <div class="axis-label axis-bottom"><div id="xPmin">--</div><div id="xPmid">--</div><div id="xPmax">--</div></div>
        <div class="plotpad"><canvas></canvas></div>
      </div>
    </div>

    <div class="tile">
      <div class="small">Altitude (m)</div>
      <div id="chartA" class="chart">
        <div class="axis-label axis-left"><div id="yAmax">--</div><div id="yAmin">--</div></div>
        <div class="axis-label axis-bottom"><div id="xAmin">--</div><div id="xAmid">--</div><div id="xAmax">--</div></div>
        <div class="plotpad"><canvas></canvas></div>
      </div>
    </div>
  </div>

  <!-- BEGIN REMOVABLE QR PLACEHOLDER BLOCK -->
  <div class="row" style="margin-top:1rem;">
    <div class="tile" style="flex:1 1 100%;">
      <div class="small">Scan to visit my portfolio</div>
      <div class="small">[ashiqueanan.github.io/portfolio]</div>
      <div class="qr-wrap">
        <div class="qr-box">
          
          <img src="https://github.com/AshiqueAnan/portfolio/blob/main/assets/images/QR_AAA.png?raw=true" alt="QR" style="max-width:180px;">
          
        </div>
      </div>
    </div>
  </div>
  <!-- END REMOVABLE QR PLACEHOLDER BLOCK -->

  <div class="footer">Auto-refreshing every 2s on your LAN.</div>
</div>

<script>
// Tiny chart renderer with outside axes and inner plot padding
function makeChart(chartId, color, unit, axisIds){
  const root = document.getElementById(chartId);
  const plotpad = root.querySelector('.plotpad');
  const cvs = plotpad.querySelector('canvas');
  const ctx = cvs.getContext('2d');
  const yMaxEl = document.getElementById(axisIds.yMax);
  const yMinEl = document.getElementById(axisIds.yMin);
  const xMinEl = document.getElementById(axisIds.xMin);
  const xMidEl = document.getElementById(axisIds.xMid);
  const xMaxEl = document.getElementById(axisIds.xMax);

  let X=[], Y=[];
  let w=0,h=0;

  function resize(){
    const r = plotpad.getBoundingClientRect();
    const dpr = window.devicePixelRatio||1;
    w = Math.max(100, Math.floor(r.width*dpr));
    h = Math.max(100, Math.floor(r.height*dpr));
    cvs.width = w;
    cvs.height = h;
    cvs.style.width = r.width+"px";
    cvs.style.height = r.height+"px";
    draw();
  }

  function fmt(v){
    if (!isFinite(v)) return '';
    if (Math.abs(v) >= 1000) return v.toFixed(0);
    if (Math.abs(v) >= 100)  return v.toFixed(1);
    return v.toFixed(2);
  }

  function tsFmt(sec){
    const d = new Date(sec*1000);
    const hh = String(d.getHours()).padStart(2,'0');
    const mm = String(d.getMinutes()).padStart(2,'0');
    return `${hh}:${mm}`;
  }

  function draw(){
    ctx.setTransform(1,0,0,1,0,0);
    ctx.clearRect(0,0, w, h);

    // Grid inside plot area
    ctx.strokeStyle = "#9995"; ctx.lineWidth = 1;
    for (let i=0;i<=10;i++){
      let y = i/10*h; ctx.beginPath(); ctx.moveTo(0,y); ctx.lineTo(w,y); ctx.stroke();
    }
    for (let i=0;i<=10;i++){
      let x = i/10*w; ctx.beginPath(); ctx.moveTo(x,0); ctx.lineTo(x,h); ctx.stroke();
    }

    if (X.length < 2) {
      yMaxEl.textContent = "--"; yMinEl.textContent = "--";
      xMinEl.textContent = "--"; xMidEl.textContent = "--"; xMaxEl.textContent = "--";
      return;
    }

    const xmin = X[0], xmax = X[X.length-1];
    const yf = Y.filter(Number.isFinite);
    const ymin = Math.min(...yf), ymax = Math.max(...yf);
    const same = (ymin==Infinity||ymax==-Infinity||ymin===ymax);
    const pad = same ? 1 : Math.max(1e-6, (ymax - ymin) * 0.05);
    const yMin = same ? (ymin===Infinity?0:ymin-1) : (ymin - pad);
    const yMax = same ? (ymax===-Infinity?1:ymax+1) : (ymax + pad);

    // Update outside labels
    yMaxEl.textContent = `${fmt(yMax)} ${unit}`;
    yMinEl.textContent = `${fmt(yMin)} ${unit}`;
    xMinEl.textContent = tsFmt(xmin);
    xMidEl.textContent = tsFmt((xmin + xmax)/2);
    xMaxEl.textContent = tsFmt(xmax);

    function x2px(x){ return (xmax===xmin) ? 0 : (x - xmin) / (xmax - xmin) * w; }
    function y2px(y){ return h - (y - yMin) / (yMax - yMin) * h; }

    // Series
    const dpr = window.devicePixelRatio||1;
    ctx.strokeStyle = color; ctx.lineWidth = Math.max(1, dpr);
    ctx.beginPath();
    for (let i=0;i<X.length;i++){
      const x = x2px(X[i]), y = y2px(Y[i]);
      if (i==0) ctx.moveTo(x,y); else ctx.lineTo(x,y);
    }
    ctx.stroke();

    // Latest point marker
    const yLast = y2px(Y[Y.length-1]);
    const xLast = x2px(X[X.length-1]);
    if (isFinite(yLast)) {
      ctx.fillStyle = color;
      ctx.beginPath(); ctx.arc(xLast, yLast, 3*dpr, 0, Math.PI*2); ctx.fill();

      // Draw latest value label (feature from V4)
      const label = `${fmt(Y[Y.length-1])} ${unit}`;
      const fg = getComputedStyle(document.body).color || "#000";
      const bg = getComputedStyle(document.body).backgroundColor || "#fff";
      ctx.font = `${12*dpr}px system-ui, -apple-system, Segoe UI, Roboto, sans-serif`;
      const textW = ctx.measureText(label).width;
      const offX = 6*dpr, offY = 6*dpr;

      // Prefer placing label to the right of the point; clamp inside canvas
      let boxX = xLast + offX;
      let boxY = yLast - offY;

      // Keep inside plotpad bounds
      boxX = Math.min(Math.max(0, boxX), w - textW - 8*dpr);
      boxY = Math.max(12*dpr, Math.min(h - 12*dpr, boxY));

      // Background for readability
      ctx.save();
      ctx.globalAlpha = 0.7;
      ctx.fillStyle = bg;
      ctx.fillRect(boxX - 4*dpr, boxY - 12*dpr, textW + 8*dpr, 16*dpr);
      ctx.restore();

      // Text
      ctx.fillStyle = fg;
      ctx.textAlign = "left";
      ctx.textBaseline = "bottom";
      ctx.fillText(label, boxX, boxY + 2*dpr);
    }
  }

  function setData(xs, ys){
    X = xs.slice(); Y = ys.slice(); draw();
  }
  function addPoint(x, y, maxPts){
    X.push(x); Y.push(y);
    if (X.length > maxPts) { X.shift(); Y.shift(); }
    draw();
  }

  window.addEventListener('resize', resize);
  resize();

  return {setData, addPoint, resize};
}

const charts = {
  T: makeChart('chartT', '#e53935', '°C', {yMax:'yTmax', yMin:'yTmin', xMin:'xTmin', xMid:'xTmid', xMax:'xTmax'}),
  P: makeChart('chartP', '#1e88e5', 'hPa', {yMax:'yPmax', yMin:'yPmin', xMin:'xPmin', xMid:'xPmid', xMax:'xPmax'}),
  A: makeChart('chartA', '#6a1b9a', 'm',  {yMax:'yAmax', yMin:'yAmin', xMin:'xAmin', xMid:'xAmid', xMax:'xAmax'}),
};

function humanDuration(ms){
  const s = Math.floor(ms/1000);
  const d = Math.floor(s/86400);
  const h = Math.floor((s%86400)/3600);
  const m = Math.floor((s%3600)/60);
  const sec = s%60;
  const parts=[]; if(d) parts.push(d+'d'); if(h||d) parts.push(h+'h'); if(m||h||d) parts.push(m+'m'); parts.push(sec+'s'); return parts.join(' ');
}

// NaN-safe parse of "YYYY-MM-DD HH:MM:SS" (treat as local time)
function parseTs(ts){
  const d = new Date(ts.replace(' ', 'T'));
  const t = d.getTime();
  return isNaN(t) ? Date.now() : t;
}

async function fetchJSON(url){
  const r = await fetch(url);
  if(!r.ok) throw new Error('net');
  return r.json();
}
async function fetchText(url){
  const r = await fetch(url);
  if(!r.ok) return '';
  return r.text();
}
function parseCSV(text){
  const lines = text.trim().split(/\r?\n/);
  if (lines.length < 2) return [];
  const out=[];
  for(let i=1;i<lines.length;i++){
    const parts = lines[i].split(',');
    if (parts.length < 6) continue;
    const [ts,temp,ppa,p,alt,slp] = parts;
    const t = parseFloat(temp), hpa = parseFloat(p), a = parseFloat(alt);
    if (!ts) continue;
    out.push({ts, t, hpa, a});
  }
  return out;
}

let MAXPTS = 300;

async function backfill(){
  try{
    const csv = await fetchText('/api/history?lines=HISTORY_LINES');
    if (csv) {
      const rows = parseCSV(csv);
      const xsT=[], ysT=[], xsP=[], ysP=[], xsA=[], ysA=[];
      for (const r of rows){
        const x = parseTs(r.ts)/1000;
        xsT.push(x); ysT.push(r.t);
        xsP.push(x); ysP.push(r.hpa);
        xsA.push(x); ysA.push(r.a);
      }
      charts.T.setData(xsT, ysT);
      charts.P.setData(xsP, ysP);
      charts.A.setData(xsA, ysA);
    }
  } catch(e){}
}

async function refresh(){
  try{
    const j = await fetchJSON('/api/latest');
    document.getElementById('temp').textContent  = j.temp_C.toFixed(2) + ' °C';
    document.getElementById('press').textContent = j.pressure_hPa.toFixed(1) + ' hPa';
    document.getElementById('pressPa').textContent = j.pressure_Pa.toFixed(0) + ' Pa';
    document.getElementById('alt').textContent   = (isFinite(j.altitude_m) ? j.altitude_m.toFixed(1) : 'NaN') + ' m';
    document.getElementById('slp').textContent   = j.seaLevel_hPa.toFixed(1) + ' hPa';
    document.getElementById('ts').textContent    = j.timestamp;
    document.getElementById('ip').textContent    = j.ip || 'N/A';

    const info = await fetchJSON('/api/info');
    document.getElementById('uptime').textContent = humanDuration(info.uptime_ms);
    document.getElementById('entries').textContent= info.entries_logged;
    document.getElementById('interval').textContent= info.log_interval_ms;
    document.getElementById('csvsize').textContent = (info.csv_size_bytes/1024).toFixed(1) + ' KB';

    // Append to charts
    const x = parseTs(j.timestamp)/1000;
    charts.T.addPoint(x, j.temp_C, MAXPTS);
    charts.P.addPoint(x, j.pressure_hPa, MAXPTS);
    charts.A.addPoint(x, j.altitude_m, MAXPTS);
  } catch(e){}
}

document.getElementById('clear').onclick = async () => {
  if (!confirm('Clear current CSV log?')) return;
  await fetch('/clear', { method: 'POST' });
};

async function bootstrap(){
  await backfill();
  refresh();
  setInterval(refresh, 2000);
}
bootstrap();
</script>
</body>
</html>)HTML";
  return html;
}

// JSON latest/info/history
String jsonLatest() {
  time_t t = nowUnix();
  String ts = timeIsSet() ? formatTimeISO(t) : String("time_not_set");
  String json = "{";
  json += "\"timestamp\":\"" + ts + "\",";
  json += "\"temp_C\":" + String(g_tempC, 3) + ",";
  json += "\"pressure_Pa\":" + String(g_pressPa, 1) + ",";
  json += "\"pressure_hPa\":" + String(g_press_hPa, 2) + ",";
  json += "\"altitude_m\":" + String(g_alt_m, 2) + ",";
  json += "\"seaLevel_hPa\":" + String(g_seaLevel_hPa, 2) + ",";
  json += "\"ip\":\"" + WiFi.localIP().toString() + "\"";
  json += "}";
  return json;
}
void handleLatest() { server.send(200, "application/json", jsonLatest()); }

void handleCSV() {
  if (!SPIFFS.exists(CSV_PATH)) {
    server.send(200, "text/csv", "timestamp,temp_C,pressure_Pa,pressure_hPa,altitude_m,seaLevel_hPa\n");
    return;
  }
  File f = SPIFFS.open(CSV_PATH, FILE_READ);
  if (!f) { server.send(500, "text/plain", "Failed to open CSV"); return; }
  server.streamFile(f, "text/csv");
  f.close();
}
void handleClear() {
  entriesLogged = 0;
  SPIFFS.remove(CSV_PATH);
  server.send(200, "text/plain", "cleared");
}
void handleInfo() {
  size_t csvSize = 0;
  if (SPIFFS.exists(CSV_PATH)) {
    File f = SPIFFS.open(CSV_PATH, FILE_READ);
    if (f) { csvSize = f.size(); f.close(); }
  }
  unsigned long uptime = millis() - startMillis;
  String json = "{";
  json += "\"uptime_ms\":" + String(uptime) + ",";
  json += "\"entries_logged\":" + String(entriesLogged) + ",";
  json += "\"log_interval_ms\":" + String(LOG_INTERVAL_MS) + ",";
  json += "\"csv_size_bytes\":" + String(csvSize);
  json += "}";
  server.send(200, "application/json", json);
}
void handleHistory() {
  size_t lines = HISTORY_LINES;
  if (server.hasArg("lines")) {
    int l = server.arg("lines").toInt();
    if (l > 0 && l < 5000) lines = (size_t)l;
  }
  String csv = tailCSVLines(CSV_PATH, lines);
  if (csv.length() == 0) {
    csv = "timestamp,temp_C,pressure_Pa,pressure_hPa,altitude_m,seaLevel_hPa\n";
  }
  server.send(200, "text/csv", csv);
}
void handleNotFound() { server.send(404, "text/plain", "Not found"); }

// Setup/loop
void setup() {
  Serial.begin(115200);
  delay(100);
  startMillis = millis();

  SPIFFS.begin(true);
  sensorBegin();

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("Connecting to %s", WIFI_SSID);
  while (WiFi.status() != WL_CONNECTED) { Serial.print("."); delay(500); }
  Serial.printf("\nIP: %s\n", WiFi.localIP().toString().c_str());

  initTime();

  server.on("/", [](){ server.send(200, "text/html", htmlPage()); });
  server.on("/api/latest", handleLatest);
  server.on("/data.csv", handleCSV);
  server.on("/clear", HTTP_POST, handleClear);
  server.on("/api/info", handleInfo);
  server.on("/api/history", handleHistory);
  server.onNotFound(handleNotFound);
  server.begin();
  Serial.println("HTTP server started");
}

void loop() {
  server.handleClient();
  unsigned long now = millis();
  if (now - lastLog >= LOG_INTERVAL_MS) {
    lastLog = now;
    float tC, pPa, p_hPa, alt_m, slp_hPa;
    if (readSensors(tC, pPa, p_hPa, alt_m, slp_hPa)) {
      g_tempC = tC;
      g_pressPa = pPa;
      g_press_hPa = p_hPa;
      g_alt_m = alt_m;
      g_seaLevel_hPa = slp_hPa;

      String ts = timeIsSet() ? formatTimeISO(nowUnix()) : String("NA");
      String line = ts + "," + String(tC, 3) + "," + String(pPa, 1) + "," + String(p_hPa, 2) + "," +
                    String(alt_m, 2) + "," + String(slp_hPa, 2);
      if (appendCSV(line)) entriesLogged++;
    }
  }
}