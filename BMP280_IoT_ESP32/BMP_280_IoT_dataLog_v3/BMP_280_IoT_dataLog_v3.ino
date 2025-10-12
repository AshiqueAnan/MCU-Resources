/*
  ESP32 Web Logger: Temperature, Pressure, Altitude (BMP280)
  - Hosts a web page with live readings
  - Logs to CSV in SPIFFS
  - Provides /data.csv download
  - Provides /api/history?lines=N for quick backfill (for external tools)
  - Uses NTP for timestamps
*/

#include <WiFi.h>
#include <WebServer.h>
#include <SPIFFS.h>
#include <FS.h>
#include <time.h>
#include <Wire.h>
#include <Adafruit_BMP280.h>
// Optional mDNS
#include <ESPmDNS.h>

// ====== USER CONFIG ======
const char* WIFI_SSID     = "WIFI_SSID";
const char* WIFI_PASSWORD = "WIFI_PASSWORD";

const char* TZ_INFO = "UTC-6";
const char* NTP_SERVER_1 = "pool.ntp.org";
const char* NTP_SERVER_2 = "time.nist.gov";

// Logging
const char* CSV_PATH = "/data.csv";
const uint32_t LOG_INTERVAL_MS = 5000; // every 5 seconds
const size_t MAX_CSV_SIZE = 2 * 1024 * 1024; // 2 MB cap

// History/backfill size (still available for external tools)
const size_t HISTORY_LINES = 500;

// BMP280 / Altitude settings
const float SITE_ALTITUDE_M = 250.0f;
const bool  USE_FIXED_SEA_LEVEL_P = true;
const float FIXED_SEA_LEVEL_hPa  = 1013.25f;

// ====== GLOBALS ======
WebServer server(80);
Adafruit_BMP280 bmp; // I2C

// Latest measurements
volatile float g_tempC = NAN;
volatile float g_pressPa = NAN;
volatile float g_press_hPa = NAN;
volatile float g_alt_m = NAN;
volatile float g_seaLevel_hPa = NAN;

unsigned long lastLog = 0;
unsigned long startMillis = 0;     // for uptime
uint32_t entriesLogged = 0;        // count of CSV entries written

// ====== TIME ======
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
  Serial.print("Syncing time");
  for (int i = 0; i < 20; i++) {
    if (timeIsSet()) break;
    Serial.print(".");
    delay(500);
  }
  Serial.println();
  if (timeIsSet()) {
    Serial.println("Time synced: " + formatTimeISO(nowUnix()));
  } else {
    Serial.println("Warning: time not set yet.");
  }
}

// ====== BMP280 SENSOR ======
bool sensorBegin() {
  Wire.begin(); // default ESP32 I2C: SDA=21, SCL=22
  if (!bmp.begin(0x76) && !bmp.begin(0x77)) {
    Serial.println("BMP280 not found at 0x76 or 0x77");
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
  if (USE_FIXED_SEA_LEVEL_P) {
    seaLevel_hPa = FIXED_SEA_LEVEL_hPa;
  } else {
    seaLevel_hPa = seaLevelFromStation(press_hPa, SITE_ALTITUDE_M);
  }
  alt_m = altitudeFromSeaLevel(press_hPa, seaLevel_hPa);

  if (!isfinite(tempC) || !isfinite(pressPa) || pressPa < 30000 || pressPa > 110000) return false;
  if (!isfinite(alt_m)) alt_m = NAN;
  return true;
}

// ====== FILE / CSV ======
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
  // Rotate if needed
  File fsize = SPIFFS.open(CSV_PATH, FILE_READ);
  if (!fsize) return false;
  size_t sz = fsize.size();
  fsize.close();
  if (sz > MAX_CSV_SIZE) {
    Serial.println("CSV size limit reached, rotating file.");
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

// Return last N lines of CSV efficiently
String tailCSVLines(const char* path, size_t lines) {
  if (!SPIFFS.exists(path)) return "";
  File f = SPIFFS.open(path, FILE_READ);
  if (!f) return "";

  if (lines == 0) { f.close(); return ""; }

  size_t fileSize = f.size();
  const size_t chunk = 512;
  int64_t pos = fileSize;
  size_t found = 0;

  while (pos > 0 && found <= lines) {
    size_t step = (pos >= (int64_t)chunk) ? chunk : pos;
    pos -= step;
    f.seek(pos);
    String s = f.readStringUntil('\0');
    for (int i = s.length() - 1; i >= 0; --i) {
      if (s[i] == '\n') {
        found++;
        if (found > lines) {
          pos += i + 1;
          goto FOUND_POS;
        }
      }
    }
  }
FOUND_POS:
  f.seek(0);
  String header = f.readStringUntil('\n');
  if (pos < (int64_t)f.position()) {
    f.seek(f.position());
  } else {
    f.seek(pos);
  }

  String out = header + "\n";
  while (f.available()) {
    out += (char)f.read();
    if (out.length() > 200000) break;
  }
  f.close();
  return out;
}

// ====== WEB UI (HTML + JS) ======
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
</style>
</head>
<body>
<div class="card">
  <h1>ESP32 Environmental Logger (BMP280)</h1>
  <div class="row">
    <div class="tile">
      <div class="small">Temperature</div>
      <div id="temp" style="font-size:2rem;">--</div>
    </div>
    <div class="tile">
      <div class="small">Pressure</div>
      <div id="press" style="font-size:2rem;">--</div>
      <div class="small" id="pressPa">--</div>
    </div>
    <div class="tile">
      <div class="small">Altitude</div>
      <div id="alt" style="font-size:2rem;">--</div>
      <div class="small">Using SLP: <span id="slp">--</span></div>
    </div>
    <div class="tile">
      <div class="small">Timestamp</div>
      <div id="ts" style="font-size:1.2rem;">--</div>
      <div class="small">Device IP: <code id="ip">--</code></div>
    </div>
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

  <div class="footer">Auto-refreshing every 2s on your LAN.</div>
</div>

<script>
function humanDuration(ms){
  const s = Math.floor(ms/1000);
  const d = Math.floor(s/86400);
  const h = Math.floor((s%86400)/3600);
  const m = Math.floor((s%3600)/60);
  const sec = s%60;
  const parts = [];
  if(d) parts.push(d+'d');
  if(h||d) parts.push(h+'h');
  if(m||h||d) parts.push(m+'m');
  parts.push(sec+'s');
  return parts.join(' ');
}

async function fetchLatest(){
  const r = await fetch('/api/latest');
  if(!r.ok) throw new Error('net');
  return r.json();
}
async function fetchInfo(){
  const r = await fetch('/api/info');
  if(!r.ok) throw new Error('net');
  return r.json();
}

async function refresh(){
  try {
    const j = await fetchLatest();
    if (isFinite(j.temp_C)) document.getElementById('temp').textContent = j.temp_C.toFixed(2) + ' °C';
    if (isFinite(j.pressure_hPa)) document.getElementById('press').textContent = j.pressure_hPa.toFixed(1) + ' hPa';
    if (isFinite(j.pressure_Pa)) document.getElementById('pressPa').textContent = j.pressure_Pa.toFixed(0) + ' Pa';
    document.getElementById('alt').textContent = (isFinite(j.altitude_m) ? j.altitude_m.toFixed(1) : 'NaN') + ' m';
    if (isFinite(j.seaLevel_hPa)) document.getElementById('slp').textContent = j.seaLevel_hPa.toFixed(1) + ' hPa';
    document.getElementById('ts').textContent = j.timestamp;
    document.getElementById('ip').textContent = j.ip || 'N/A';

    const info = await fetchInfo();
    document.getElementById('uptime').textContent = humanDuration(info.uptime_ms);
    document.getElementById('entries').textContent = info.entries_logged;
    document.getElementById('interval').textContent = info.log_interval_ms;
    document.getElementById('csvsize').textContent = (info.csv_size_bytes/1024).toFixed(1) + ' KB';
  } catch(e) { /* ignore transient errors */ }
}

document.getElementById('clear').onclick = async () => {
  if (!confirm('Clear current CSV log?')) return;
  await fetch('/clear', { method: 'POST' });
};

setInterval(refresh, 2000);
refresh();
</script>
</body>
</html>)HTML";
  return html;
}

// ====== HTTP HANDLERS ======
void handleRoot() {
  server.send(200, "text/html", htmlPage());
}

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

void handleLatest() {
  server.send(200, "application/json", jsonLatest());
}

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

void handleNotFound() {
  server.send(404, "text/plain", "Not found");
}

// ====== SETUP / LOOP ======
void setup() {
  Serial.begin(115200);
  delay(100);

  startMillis = millis();

  if (!SPIFFS.begin(true)) {
    Serial.println("SPIFFS mount failed");
  }

  if (!sensorBegin()) {
    Serial.println("Sensor init failed");
  }

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("Connecting to %s", WIFI_SSID);
  while (WiFi.status() != WL_CONNECTED) {
    Serial.print(".");
    delay(500);
  }
  Serial.println();
  Serial.print("Connected. IP: ");
  Serial.println(WiFi.localIP());

  // Optional mDNS
  if (MDNS.begin("esp32")) {
      MDNS.addService("http", "tcp", 80);
      Serial.println("mDNS responder started: http://esp32.local/");
   } else {
      Serial.println("Error setting up mDNS");
   }

  initTime();

  server.on("/", handleRoot);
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

  // Periodic sensor read and log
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
      if (appendCSV(line)) {
        entriesLogged++;
        Serial.println("Logged: " + line);
      } else {
        Serial.println("CSV append failed");
      }
    } else {
      Serial.println("Sensor read failed");
    }
  }
}