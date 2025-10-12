/*
  ESP32 Web Logger: Temperature, Pressure, Altitude (BMP280)
  - Hosts a web page with live readings
  - Logs to CSV in SPIFFS
  - Provides /data.csv download
  - Uses NTP for timestamps
  - Pressure: Pa and hPa
  - Altitude: meters (barometric estimate)
*/

#include <WiFi.h>
#include <WebServer.h>
#include <SPIFFS.h>
#include <FS.h>
#include <time.h>
#include <Wire.h>
#include <Adafruit_BMP280.h>

// ====== USER CONFIG ======
// Wi-Fi
const char* WIFI_SSID     = "WIFI_SSID";
const char* WIFI_PASSWORD = "WIFI_PASSWORD";

// Timezone (POSIX TZ). For UTC use "UTC0". Examples:
// "CET-1CEST,M3.5.0/2,M10.5.0/3", "EST5EDT,M3.2.0/2,M11.1.0/2"
const char* TZ_INFO = "UTC-6";
const char* NTP_SERVER_1 = "pool.ntp.org";
const char* NTP_SERVER_2 = "time.nist.gov";

// Logging
const char* CSV_PATH = "/data.csv";
const uint32_t LOG_INTERVAL_MS = 5000; // every 5 seconds
const size_t MAX_CSV_SIZE = 2 * 1024 * 1024; // 2 MB cap

// BMP280 / Altitude settings
// Altitude estimation uses the barometric formula relative to sea-level pressure.
// Option A (recommended): set your site altitude (meters) to compute sea-level pressure dynamically.
// Option B: if you prefer to use a known sea-level pressure reference, set USE_FIXED_SEA_LEVEL_P to true and provide value.

// Your site altitude above mean sea level (meters)
const float SITE_ALTITUDE_M = 250.0f; // change this to your location, e.g., 0 for sea level

// Use a fixed sea-level pressure instead of computing from altitude?
const bool USE_FIXED_SEA_LEVEL_P = true;
// Fixed sea-level pressure (hPa). Typical standard is 1013.25 hPa, weather-dependent.
const float FIXED_SEA_LEVEL_hPa = 1013.25f;

// ====== GLOBALS ======
WebServer server(80);
unsigned long lastLog = 0;

Adafruit_BMP280 bmp; // I2C
volatile float g_tempC = NAN;
volatile float g_pressPa = NAN;
volatile float g_press_hPa = NAN;
volatile float g_alt_m = NAN;
volatile float g_seaLevel_hPa = NAN;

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
  // Probe common addresses
  if (!bmp.begin(0x76) && !bmp.begin(0x77)) {
    Serial.println("BMP280 not found at 0x76 or 0x77");
    return false;
  }
  bmp.setSampling(
    Adafruit_BMP280::MODE_NORMAL,
    Adafruit_BMP280::SAMPLING_X2,   // temperature oversampling
    Adafruit_BMP280::SAMPLING_X16,  // pressure oversampling
    Adafruit_BMP280::FILTER_X16,    // IIR filter
    Adafruit_BMP280::STANDBY_MS_125 // standby time
  );
  return true;
}

// Compute sea-level pressure (hPa) from station pressure (hPa) and altitude (m)
float seaLevelFromStation(float station_hPa, float altitude_m) {
  // International barometric formula inverse:
  // p0 = p / (1 - h/44330)^5.255
  return station_hPa / powf(1.0f - (altitude_m / 44330.0f), 5.255f);
}

// Compute altitude (m) from station pressure (hPa) and sea-level pressure (hPa)
float altitudeFromSeaLevel(float station_hPa, float seaLevel_hPa) {
  // h = 44330 * (1 - (p/p0)^(1/5.255))
  if (seaLevel_hPa <= 0) return NAN;
  return 44330.0f * (1.0f - powf(station_hPa / seaLevel_hPa, 0.190294957f)); // 1/5.255
}

bool readSensors(float& tempC, float& pressPa, float& press_hPa, float& alt_m, float& seaLevel_hPa) {
  tempC = bmp.readTemperature();
  float pPa = bmp.readPressure();         // returns Pascals
  pressPa = pPa;
  press_hPa = pPa * 0.01f;

  // Determine sea-level pressure reference
  if (USE_FIXED_SEA_LEVEL_P) {
    seaLevel_hPa = FIXED_SEA_LEVEL_hPa;
  } else {
    // Estimate sea-level pressure from measured station pressure and known site altitude
    seaLevel_hPa = seaLevelFromStation(press_hPa, SITE_ALTITUDE_M);
  }

  // Compute altitude from current pressure and sea-level reference
  alt_m = altitudeFromSeaLevel(press_hPa, seaLevel_hPa);

  // Sanity checks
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

  // Size check
  File fsize = SPIFFS.open(CSV_PATH, FILE_READ);
  if (!fsize) return false;
  size_t sz = fsize.size();
  fsize.close();
  if (sz > MAX_CSV_SIZE) {
    Serial.println("CSV size limit reached, rotating file.");
    SPIFFS.remove("/data_old.csv");
    SPIFFS.rename(CSV_PATH, "/data_old.csv");
    // recreate header for new file
    if (!ensureCSVHeader()) return false;
  }

  File f = SPIFFS.open(CSV_PATH, FILE_APPEND);
  if (!f) return false;
  f.println(line);
  f.close();
  return true;
}

// ====== HTTP / UI ======
WebServer::THandlerFunction apiLatestHandler;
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
  .card { max-width: 800px; margin: 0 auto; padding: 1rem; border-radius: 12px; border: 1px solid #ccc3; }
  h1 { font-size: 1.2rem; margin: 0 0 .5rem; }
  .row { display: flex; gap: 1rem; flex-wrap: wrap; }
  .tile { flex: 1 1 220px; padding: .75rem; border-radius: 10px; background: #0001; }
  .small { color: #666; font-size: .9rem; }
  button, a.btn { display: inline-block; padding: .6rem 1rem; border-radius: 8px; border: 1px solid #8885; background: #eee; text-decoration: none; color: inherit; }
  .footer { margin-top: 1rem; font-size: .85rem; color: #666; }
  code { background: #0002; padding: 0 .25rem; border-radius: 4px; }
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
    <p>
      <a class="btn" href="/data.csv">Download CSV</a>
      <button id="clear">Clear CSV</button>
    </p>
    <div class="footer">
      Auto-refreshing every 2s on your LAN.
    </div>
  </div>
<script>
async function refresh() {
  try {
    const r = await fetch('/api/latest');
    if (!r.ok) throw new Error('net');
    const j = await r.json();
    document.getElementById('temp').textContent = j.temp_C.toFixed(2) + ' °C';
    document.getElementById('press').textContent = j.pressure_hPa.toFixed(1) + ' hPa';
    document.getElementById('pressPa').textContent = j.pressure_Pa.toFixed(0) + ' Pa';
    document.getElementById('alt').textContent = (isFinite(j.altitude_m) ? j.altitude_m.toFixed(1) : NaN) + ' m';
    document.getElementById('slp').textContent = j.seaLevel_hPa.toFixed(1) + ' hPa';
    document.getElementById('ts').textContent = j.timestamp;
    document.getElementById('ip').textContent = j.ip || 'N/A';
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
  json += "\"pressure_Pa\":" + String(g_pressPa, 1) + ",";
  json += "\"pressure_hPa\":" + String(g_press_hPa, 2) + ",";
  json += "\"altitude_m\":" + String(g_alt_m, 2) + ",";
  json += "\"seaLevel_hPa\":" + String(g_seaLevel_hPa, 2) + ",";
  json += "\"ip\":\"" + WiFi.localIP().toString() + "\"";
  json += "}";
  server.send(200, "application/json", json);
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

    float tC, pPa, p_hPa, alt_m, slp_hPa;
    if (readSensors(tC, pPa, p_hPa, alt_m, slp_hPa)) {
      g_tempC = tC;
      g_pressPa = pPa;
      g_press_hPa = p_hPa;
      g_alt_m = alt_m;
      g_seaLevel_hPa = slp_hPa;

      String ts = timeIsSet() ? formatTimeISO(nowUnix()) : String("NA");
      // CSV: timestamp,temp_C,pressure_Pa,pressure_hPa,altitude_m,seaLevel_hPa
      String line = ts + "," + String(tC, 3) + "," + String(pPa, 1) + "," + String(p_hPa, 2) + "," +
                    String(alt_m, 2) + "," + String(slp_hPa, 2);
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