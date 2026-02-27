# Irrigation (ESP8266 + Public MQTT)

This repo contains:
- A simple **web dashboard** (HTML/CSS/JS) to control irrigation via **public MQTT** (no database).
- An **ESP8266 sketch** that subscribes to MQTT commands/config and publishes live telemetry.

## 1) Web dashboard

Open the dashboard from a local web server (recommended).

### Option A (Python)

From the repo root:

```bash
cd web
python -m http.server 5173
```

Open:
- http://localhost:5173

### Option B (Node)

```bash
npx serve web
```

### Dashboard settings

- **Broker URL**: `wss://broker.hivemq.com:8884/mqtt`
- **Device ID**: must match the device’s MQTT base topic.

The dashboard uses topics:

- `irrigation/<deviceId>/cmd`
- `irrigation/<deviceId>/config` (retained)
- `irrigation/<deviceId>/telemetry`
- `irrigation/<deviceId>/availability` (retained)

## 2) ESP8266 firmware

Sketch:
- [arduino/irrigation_mqtt/irrigation_mqtt.ino](arduino/irrigation_mqtt/irrigation_mqtt.ino)

### Arduino IDE libraries

Install these libraries (Library Manager):
- **RTClib** (Adafruit)
- **NTPClient**
- **PubSubClient**

(Servo / Wire / ESP8266WiFi / WiFiUdp are built-in in ESP8266 core.)

### Configure WiFi

Edit in the sketch:

```cpp
const char* ssid     = "...";
const char* password = "...";
```

### Device ID (important)

The ESP8266 sketch uses a fixed device id:

- `device-irrig1`

Set the dashboard **Device ID** to exactly `device-irrig1`.

### What you can control

From the dashboard:
- **Pump ON / Pump OFF / AUTO**
- **Emergency STOP / Clear Emergency**
- **Schedule**: start time + duration (minutes)
- **Moisture threshold** (used in AUTO)

### Notes about “public MQTT”

This uses a public broker (`broker.hivemq.com`). Anyone can publish to your topics if they guess them.

To reduce risk:
- Use a unique Device ID.
- Don’t use this for safety-critical pumping.

## 3) Quick test (without hardware)

You can connect the dashboard and publish commands, but you will only see live state once the ESP8266 is online and publishing telemetry.
