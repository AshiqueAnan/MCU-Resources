# ESP32 + BMP280 Local Web Logger

A minimal IoT experiment to read BMP280 sensor data on an ESP32, host a local webpage, and log everything to SPIFFS for later visualization.

I explored ESP32’s Wi‑Fi and SPIFFS features to:
- Serve a local website on my home network
- Stream live sensor readings
- Log data to CSV
- Visualize trends with real‑time graphs

I used AI as a coding companion (ChatGPT 5 and DeepSeek 3.2) to speed up iteration. I integrated, debugged, and adapted the generated code into my own project.

## Features

- Live dashboard on LAN (ESP32 hosts the webpage)
- BMP280 readings:
  - Temperature (°C)
  - Pressure (Pa, hPa)
  - Altitude (calculated)
- Sea‑level pressure estimation
- CSV logging to SPIFFS with download
- Runtime info:
  - Uptime
  - Entries logged
  - Logging interval
  - CSV file size
- Real‑time charts for temperature, pressure, altitude, and sea‑level pressure
- Optional QR code linking to my portfolio

## Versions (progress)

1) v1: Live sensor values on a local webpage  
2) v2: Altitude calculated from pressure  
3) v3: Timestamps, entry counts, and runtime info  
4) v4: Real‑time graphs + history backfill from CSV

## Hardware

- ESP32 Dev Board
- BMP280 (I2C)
- Wiring (default ESP32 I2C):
  - 3V3 → VCC
  - GND → GND
  - GPIO21 → SDA
  - GPIO22 → SCL

## Setup

- Arduino IDE + ESP32 core
- Libraries:
  - Adafruit BMP280
  - Adafruit Unified Sensor
- Configure in code:
  - Wi‑Fi SSID/PASSWORD
  - Timezone (TZ string)
  - Site altitude (meters) or fixed sea‑level pressure (optional)

## How it works

- ESP32 reads BMP280 at a set interval and logs to SPIFFS as CSV
- A small web server serves:
  - “/” dashboard with live values and charts
  - “/data.csv” for full log download
  - “/api/latest” for current JSON data
  - “/api/history?lines=N” for quick backfill to charts
  - “/api/info” for runtime stats
  - “/clear” to reset log
- Charts auto‑scale and show a rolling window; data backfills from CSV on load

## Accessing the dashboard

- Check the ESP32 IP in Serial Monitor (e.g., 192.168.1.42)
- Open http://<ESP32_IP>/ on any device on the same Wi‑Fi
- Optional: enable mDNS to use http://esp32.local/

## Notes on AI

This project combined hands‑on development with AI assistance. AI helped me move faster (days instead of much longer), but it still required careful prompts, debugging, and filtering out occasional hallucinations. It’s a powerful tool, not a replacement for learning or practical skills.

## Future work

- More sensors and dashboards
- ML‑based prediction and overlay on graphs
- Daily log rotation and export options

## License

Personal project. Use at your own risk.