/*
  ESP32 Web Logger: Temperature & Pressure
  - Hosts a web page with live readings
  - Logs to CSV in SPIFFS
  - Provides /data.csv download
  - Uses NTP for timestamps
*/

#include <WiFi.h>
#include <WebServer.h>
#include <SPIFFS.h>
#include <FS.h>
#include <time.h>
#include <Wire.h>
#include <Adafruit_BMP280.h>

Adafruit_BMP280 bmp;

// ====== USER CONFIG ======
const char* WIFI_SSID     = "WIFI_SSID";
const char* WIFI_PASSWORD = "WIFI_PASSWORD";

// NTP and timezone: adjust TZ as needed
// Examples: "CET-1CEST,M3.5.0/2,M10.5.0/3", "EST5EDT,M3.2.0/2,M11.1.0/2"
// For UTC, use "UTC0"
const char* TZ_INFO = "UTC-6";  // (GMT+6) for BD
const char* NTP_SERVER_1 = "pool.ntp.org";
const char* NTP_SERVER_2 = "time.nist.gov";

// Logging
const char* CSV_PATH = "/data.csv";
const uint32_t LOG_INTERVAL_MS = 5000; // log every 5 seconds
const size_t MAX_CSV_SIZE = 2 * 1024 * 1024; // 2 MB cap to protect flash

// ====== GLOBALS ======
WebServer server(80);
unsigned long lastLog = 0;
volatile float g_tempC = NAN;
volatile float g_pressPa = NAN;

// ====== sensor code ======
bool sensorBegin() {
  
  Wire.begin(); 
  bmp.begin(0x76);

  /* Default settings from datasheet. */
  bmp.setSampling(Adafruit_BMP280::MODE_NORMAL,     /* Operating Mode. */
                  Adafruit_BMP280::SAMPLING_X2,     /* Temp. oversampling */
                  Adafruit_BMP280::SAMPLING_X16,    /* Pressure oversampling */
                  Adafruit_BMP280::FILTER_X16,      /* Filtering. */
                  Adafruit_BMP280::STANDBY_MS_500); /* Standby time. */

  return true;
}
bool readSensors(float& tempC, float& pressPa) {
  
  tempC = bmp.readTemperature(); 
  pressPa = bmp.readPressure();
  
  return true;
}

// ====== TIME ======
String formatTimeISO(time_t t) {
  struct tm tm;
  localtime_r(&t, &tm);
  char buf[32];
  // ISO 8601 like: 2025-09-30 12:34:56
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
  return String(buf);
}

time_t nowUnix() {
  time_t now;
  time(&now);
  return now;
}

bool timeIsSet() {
  // Consider time valid if year >= 2021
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

// ====== FILE / CSV ======
bool appendCSV(const String& line) {
  // Ensure file exists with header
  if (!SPIFFS.exists(CSV_PATH)) {
    File f = SPIFFS.open(CSV_PATH, FILE_WRITE);
    if (!f) return false;
    f.println("timestamp,temp_C,pressure_Pa");
    f.close();
  }

  // Size check
  File fsize = SPIFFS.open(CSV_PATH, FILE_READ);
  if (!fsize) return false;
  size_t sz = fsize.size();
  fsize.close();
  if (sz > MAX_CSV_SIZE) {
    Serial.println("CSV size limit reached, rotating file.");
    // Simple rotate: rename old and start new
    SPIFFS.remove("/data_old.csv");
    SPIFFS.rename(CSV_PATH, "/data_old.csv");
  }

  File f = SPIFFS.open(CSV_PATH, FILE_APPEND);
  if (!f) return false;
  f.println(line);
  f.close();
  return true;
}

// ====== HTTP HANDLERS ======
String htmlPage() {
  String html = R"HTML(
<!doctype html>
<html>
<head>
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>ESP32 Env Logger</title>
<style>
  :root { color-scheme: light dark; }
  body { font-family: system-ui, -apple-system, Segoe UI, Roboto, sans-serif; margin: 0; padding: 1rem; }
  .card { max-width: 700px; margin: 0 auto; padding: 1rem; border-radius: 12px; border: 1px solid #ccc3; }
  h1 { font-size: 1.2rem; margin: 0 0 .5rem; }
  .row { display: flex; gap: 1rem; flex-wrap: wrap; }
  .tile { flex: 1 1 200px; padding: .75rem; border-radius: 10px; background: #0001; }
  .small { color: #666; font-size: .9rem; }
  button, a.btn { display: inline-block; padding: .6rem 1rem; border-radius: 8px; border: 1px solid #8885; background: #eee; text-decoration: none; color: inherit; }
  .footer { margin-top: 1rem; font-size: .85rem; color: #666; }
</style>
</head>
<body>
  <div class="card">
    <h1>ESP32 Environmental Logger</h1>
    <div class="row">
      <div class="tile">
        <div class="small">Temperature</div>
        <div id="temp" style="font-size:2rem;">--</div>
      </div>
      <div class="tile">
        <div class="small">Pressure</div>
        <div id="press" style="font-size:2rem;">--</div>
      </div>
      <div class="tile">
        <div class="small">Timestamp</div>
        <div id="ts" style="font-size:1.2rem;">--</div>
      </div>
    </div>
    <p>
      <a class="btn" href="/data.csv">Download CSV</a>
      <button id="clear">Clear CSV</button>
    </p>
    <div class="footer">Auto-refreshing every 2s on your LAN.</div>
  </div>
<script>
async function refresh() {
  try {
    const r = await fetch('/api/latest');
    if (!r.ok) throw new Error('net');
    const j = await r.json();
    document.getElementById('temp').textContent = j.temp_C.toFixed(2) + ' °C';
    document.getElementById('press').textContent = j.pressure_Pa.toFixed(0) + ' Pa';
    document.getElementById('ts').textContent = j.timestamp;
  } catch(e) {
    // ignore
  }
}
setInterval(refresh, 2000);
refresh();

document.getElementById('clear').onclick = async () => {
  if (!confirm('Clear current CSV log?')) return;
  await fetch('/clear', { method: 'POST' });
  refresh();
};
</script>
</body>
</html>
)HTML";
  return html;
}

void handleRoot() {
  server.send(200, "text/html", htmlPage());
}

void handleLatest() {
  time_t t = nowUnix();
  String ts = timeIsSet() ? formatTimeISO(t) : String("time_not_set");
  String json = "{";
  json += "\"timestamp\":\"" + ts + "\",";
  json += "\"temp_C\":" + String(g_tempC, 3) + ",";
  json += "\"pressure_Pa\":" + String(g_pressPa, 1);
  json += "}";
  server.send(200, "application/json", json);
}

void handleCSV() {
  if (!SPIFFS.exists(CSV_PATH)) {
    server.send(200, "text/plain", "timestamp,temp_C,pressure_Pa\n");
    return;
  }
  File f = SPIFFS.open(CSV_PATH, FILE_READ);
  if (!f) { server.send(500, "text/plain", "Failed to open CSV"); return; }
  server.streamFile(f, "text/csv");
  f.close();
}

void handleClear() {
  SPIFFS.remove(CSV_PATH);
  server.send(200, "text/plain", "cleared");
}

void handleNotFound() {
  server.send(404, "text/plain", "Not found");
}

// ====== SETUP / LOOP ======
void setup() {
  Serial.begin(115200);
  delay(100);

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

  initTime();

  server.on("/", handleRoot);
  server.on("/api/latest", handleLatest);
  server.on("/data.csv", handleCSV);
  server.on("/clear", HTTP_POST, handleClear);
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

    float tC, pPa;
    if (readSensors(tC, pPa)) {
      g_tempC = tC;
      g_pressPa = pPa;

      String ts = timeIsSet() ? formatTimeISO(nowUnix()) : String("NA");
      String line = ts + "," + String(tC, 3) + "," + String(pPa, 1);
      if (!appendCSV(line)) {
        Serial.println("CSV append failed");
      } else {
        Serial.println("Logged: " + line);
      }
    } else {
      Serial.println("Sensor read failed");
    }
  }
}