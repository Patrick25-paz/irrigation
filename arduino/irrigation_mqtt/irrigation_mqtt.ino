#include <Wire.h>
#include <RTClib.h>
#include <Servo.h>
#include <ESP8266WiFi.h>
#include <NTPClient.h>
#include <WiFiUdp.h>
#include <PubSubClient.h>

// ---------------- WIFI ----------------
const char* ssid     = "Salle polyvalente";
const char* password = "Jgiovanni@2324?";

// ---------------- NTP ----------------
WiFiUDP ntpUDP;
NTPClient timeClient(ntpUDP, "pool.ntp.org", 7200, 10 * 1000); // UTC+2 (Rwanda), refresh 10s

// ---------------- RTC & SERVO ----------------
RTC_DS3231 rtc;
Servo myServo;

// ---------------- MQTT ----------------
static const char* MQTT_HOST = "broker.hivemq.com";
static const uint16_t MQTT_PORT = 1883;

WiFiClient espClient;
PubSubClient mqtt(espClient);

String deviceId;
String topicBase;
String topicCmd;
String topicConfig;
String topicTelemetry;
String topicAvailability;

static const char* DEVICE_ID = "device-irrig1";

// ---------------- PIN DEFINITIONS ----------------
#define SERVO_PIN   D2
#define RELAY_PIN   D6
#define BUTTON_PIN  D5
#define MOISTURE_PIN A0

// ---------------- LEDS ----------------
#define LED_EMERGENCY_PIN D3
#define LED_CONNECTED_PIN LED_BUILTIN
#define LED_PUMP_PIN      D0

// If your LEDs are wired to turn on when the pin is HIGH, keep these as false.
// If your LEDs are wired to 3.3V and you sink current (turn on when pin is LOW), set to true.
static const bool LED_EMERGENCY_ACTIVE_LOW = false;
static const bool LED_CONNECTED_ACTIVE_LOW = false;
static const bool LED_PUMP_ACTIVE_LOW = false;

// ---------------- CALIBRATION ----------------
const int AIR_DRY = 1024;
const int WATER_WET = 495;

// ---------------- CONFIG (editable via MQTT UI) ----------------
int moistureThreshold = 35; // below this = dry
bool scheduleEnabled = false;
static const uint8_t MAX_SCHEDULE_TIMES = 8;
uint16_t scheduleTimesMinOfDay[MAX_SCHEDULE_TIMES] = { 6 * 60 };
uint8_t scheduleTimesCount = 1;
uint16_t scheduleDurationMin = 10;

// ---------------- VARIABLES ----------------
bool pumpActive = false;
bool emergencyStop = false;

// State tracking for event-driven telemetry updates
bool lastPumpActive = false;
bool lastEmergencyStop = false;

int servoAngle = 0;
int servoDirection = 1;
unsigned long lastServoMove = 0;
const int servoDelay = 40;
const int servoStep = 10;

// Button debounce
const unsigned long debounceDelay = 50;
unsigned long lastButtonPress = 0;

// Mode
enum ControlMode : uint8_t {
  MODE_AUTO = 0,
  MODE_MANUAL_ON = 1,
  MODE_MANUAL_OFF = 2
};
ControlMode controlMode = MODE_AUTO;
ControlMode lastControlMode = MODE_AUTO;
int lastPublishedMoisture = -1;

// Schedule runtime state
unsigned long autoPumpUntilEpoch = 0; // safety cutoff
unsigned long lastScheduleStartKey = 0; // day*1440 + minuteOfDay

// Telemetry timing
unsigned long lastTelemetryMs = 0;

// MQTT reconnect timing
unsigned long lastMqttAttempt = 0;

// ---------------- HELPERS ----------------
static void setLed(uint8_t pin, bool on, bool activeLow) {
  digitalWrite(pin, on ? (activeLow ? LOW : HIGH) : (activeLow ? HIGH : LOW));
}

int getMoisturePercent() {
  long sum = 0;
  for (int i = 0; i < 15; i++) {
    sum += analogRead(MOISTURE_PIN);
    delay(2);
  }
  int avgRaw = sum / 15;
  int percent = map(avgRaw, AIR_DRY, WATER_WET, 0, 100);
  return constrain(percent, 0, 100);
}

static bool extractBool(const String& s, const char* key, bool& out) {
  String needle = String("\"") + key + "\":";
  int idx = s.indexOf(needle);
  if (idx < 0) return false;
  int valIdx = idx + needle.length();
  while (valIdx < (int)s.length() && (s[valIdx] == ' ')) valIdx++;
  if (s.startsWith("true", valIdx)) { out = true; return true; }
  if (s.startsWith("false", valIdx)) { out = false; return true; }
  return false;
}

static bool extractInt(const String& s, const char* key, long& out) {
  String needle = String("\"") + key + "\":";
  int idx = s.indexOf(needle);
  if (idx < 0) return false;
  int valIdx = idx + needle.length();
  while (valIdx < (int)s.length() && (s[valIdx] == ' ')) valIdx++;

  bool neg = false;
  if (valIdx < (int)s.length() && s[valIdx] == '-') { neg = true; valIdx++; }

  long v = 0;
  bool any = false;
  while (valIdx < (int)s.length()) {
    char c = s[valIdx];
    if (c < '0' || c > '9') break;
    any = true;
    v = (v * 10) + (c - '0');
    valIdx++;
  }
  if (!any) return false;
  out = neg ? -v : v;
  return true;
}

static bool extractString(const String& s, const char* key, String& out) {
  String needle = String("\"") + key + "\":\"";
  int idx = s.indexOf(needle);
  if (idx < 0) return false;
  int start = idx + needle.length();
  int end = s.indexOf('"', start);
  if (end < 0) return false;
  out = s.substring(start, end);
  return true;
}

static String ipToString(const IPAddress& ip) {
  return String(ip[0]) + "." + ip[1] + "." + ip[2] + "." + ip[3];
}

static String two(uint8_t x) {
  if (x < 10) return "0" + String(x);
  return String(x);
}

static String modeToString(ControlMode m) {
  if (m == MODE_MANUAL_ON) return "MANUAL_ON";
  if (m == MODE_MANUAL_OFF) return "MANUAL_OFF";
  return "AUTO";
}

static bool parseHHMMToMinOfDay(const String& hhmm, uint16_t& outMinOfDay) {
  // Accept "HH:MM" or "H:MM" (and tolerate "HH:MM:SS" by ignoring seconds).
  int colon = hhmm.indexOf(':');
  if (colon < 1) return false;
  int hh = hhmm.substring(0, colon).toInt();
  if (colon + 2 >= (int)hhmm.length()) return false;
  int mm = hhmm.substring(colon + 1, colon + 3).toInt();
  if (hh < 0 || hh > 23 || mm < 0 || mm > 59) return false;
  outMinOfDay = (uint16_t)(hh * 60 + mm);
  return true;
}

static String minOfDayToHHMM(uint16_t m) {
  uint8_t hh = (uint8_t)(m / 60);
  uint8_t mm = (uint8_t)(m % 60);
  return two(hh) + ":" + two(mm);
}

static void addScheduleTimeMin(uint16_t minOfDay) {
  // Deduplicate
  for (uint8_t i = 0; i < scheduleTimesCount; i++) {
    if (scheduleTimesMinOfDay[i] == minOfDay) return;
  }
  if (scheduleTimesCount >= MAX_SCHEDULE_TIMES) return;
  scheduleTimesMinOfDay[scheduleTimesCount++] = minOfDay;
}

static void sortScheduleTimes() {
  for (uint8_t i = 0; i < scheduleTimesCount; i++) {
    for (uint8_t j = i + 1; j < scheduleTimesCount; j++) {
      if (scheduleTimesMinOfDay[j] < scheduleTimesMinOfDay[i]) {
        uint16_t tmp = scheduleTimesMinOfDay[i];
        scheduleTimesMinOfDay[i] = scheduleTimesMinOfDay[j];
        scheduleTimesMinOfDay[j] = tmp;
      }
    }
  }
}

static bool extractStringArray(const String& s, const char* key, String* out, uint8_t maxItems, uint8_t& outCount) {
  outCount = 0;
  String needle = String("\"") + key + "\":[";
  int idx = s.indexOf(needle);
  if (idx < 0) return false;
  int i = idx + needle.length();
  while (i < (int)s.length() && s[i] != ']') {
    // Skip whitespace/commas
    while (i < (int)s.length() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t' || s[i] == ',')) i++;
    if (i >= (int)s.length() || s[i] == ']') break;
    if (s[i] != '"') {
      // Not a quoted string; give up.
      break;
    }
    i++; // after opening quote
    int start = i;
    int end = s.indexOf('"', start);
    if (end < 0) break;
    if (outCount < maxItems) {
      out[outCount++] = s.substring(start, end);
    }
    i = end + 1;
  }
  return outCount > 0;
}

void publishConfigEcho(bool retained) {
  // Non-authoritative echo from device (useful for UI), but should not replace retained UI config.
  String payload = "{";
  payload += "\"type\":\"config_echo\",";
  payload += "\"src\":\"device\",";
  payload += "\"moistureThreshold\":" + String(moistureThreshold) + ",";
  payload += "\"scheduleEnabled\":" + String(scheduleEnabled ? "true" : "false") + ",";
  payload += "\"scheduleTimes\":[";
  for (uint8_t i = 0; i < scheduleTimesCount; i++) {
    if (i) payload += ",";
    payload += "\"" + minOfDayToHHMM(scheduleTimesMinOfDay[i]) + "\"";
  }
  payload += "],";
  payload += "\"durationMin\":" + String(scheduleDurationMin);
  payload += "}";
  mqtt.publish(topicConfig.c_str(), payload.c_str(), retained);
}

void maybeActivateScheduleNow(unsigned long epoch) {
  if (!scheduleEnabled) return;

  // If we're currently within today's scheduled window, make it active immediately.
  unsigned long day = epoch / 86400UL;
  unsigned long nowSec = (unsigned long)timeClient.getHours() * 3600UL + (unsigned long)timeClient.getMinutes() * 60UL + (unsigned long)timeClient.getSeconds();
  if (scheduleTimesCount == 0) return;

  // Find the most recent start time that could be active now.
  long bestStartSec = -1;
  for (uint8_t i = 0; i < scheduleTimesCount; i++) {
    unsigned long startSec = (unsigned long)scheduleTimesMinOfDay[i] * 60UL;
    unsigned long endSec = startSec + (unsigned long)scheduleDurationMin * 60UL;
    if (nowSec >= startSec && nowSec < endSec) {
      if ((long)startSec > bestStartSec) bestStartSec = (long)startSec;
    }
  }

  if (bestStartSec >= 0) {
    uint16_t startMinOfDay = (uint16_t)((unsigned long)bestStartSec / 60UL);
    lastScheduleStartKey = day * 1440UL + (unsigned long)startMinOfDay;
    unsigned long endSec = (unsigned long)bestStartSec + (unsigned long)scheduleDurationMin * 60UL;
    autoPumpUntilEpoch = epoch + (endSec - nowSec);
  }
}

void publishAvailability(const char* state, bool retained) {
  mqtt.publish(topicAvailability.c_str(), state, retained);
}

void publishTelemetry(int moisture) {
  // Update state tracking baselines to prevent redundant state-change triggers
  lastPumpActive = pumpActive;
  lastEmergencyStop = emergencyStop;
  lastControlMode = controlMode;
  lastPublishedMoisture = moisture;

  uint8_t hour = timeClient.getHours();
  uint8_t minute = timeClient.getMinutes();
  uint8_t second = timeClient.getSeconds();
  String payload = "{";
  payload += "\"moisture\":" + String(moisture) + ",";
  payload += "\"pumpActive\":" + String(pumpActive ? "true" : "false") + ",";
  payload += "\"emergencyStop\":" + String(emergencyStop ? "true" : "false") + ",";
  payload += "\"mode\":\"" + modeToString(controlMode) + "\",";
  payload += "\"time\":\"" + two(hour) + ":" + two(minute) + ":" + two(second) + "\",";
  payload += "\"rssi\":" + String(WiFi.RSSI()) + ",";
  payload += "\"ip\":\"" + ipToString(WiFi.localIP()) + "\",";
  payload += "\"moistureThreshold\":" + String(moistureThreshold) + ",";
  payload += "\"scheduleEnabled\":" + String(scheduleEnabled ? "true" : "false") + ",";
  payload += "\"scheduleTimes\":[";
  for (uint8_t i = 0; i < scheduleTimesCount; i++) {
    if (i) payload += ",";
    payload += "\"" + minOfDayToHHMM(scheduleTimesMinOfDay[i]) + "\"";
  }
  payload += "],";
  payload += "\"durationMin\":" + String(scheduleDurationMin);
  payload += "}";

  mqtt.publish(topicTelemetry.c_str(), payload.c_str(), false);
}

void applyConfigFromMessage(const String& msg) {
  long v = 0;
  bool b = false;
  String s;

  if (extractInt(msg, "moistureThreshold", v)) {
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    moistureThreshold = (int)v;
  }

  if (extractBool(msg, "scheduleEnabled", b)) {
    scheduleEnabled = b;
    if (!scheduleEnabled) {
      autoPumpUntilEpoch = 0;
    }
  }

  // New format: scheduleTimes: ["06:00","07:00"]
  {
    String items[MAX_SCHEDULE_TIMES];
    uint8_t count = 0;
    if (extractStringArray(msg, "scheduleTimes", items, MAX_SCHEDULE_TIMES, count)) {
      scheduleTimesCount = 0;
      for (uint8_t i = 0; i < count; i++) {
        uint16_t minOfDay = 0;
        if (parseHHMMToMinOfDay(items[i], minOfDay)) {
          addScheduleTimeMin(minOfDay);
        }
      }
      if (scheduleTimesCount == 0) {
        // Fallback to a sensible default if array was invalid.
        scheduleTimesMinOfDay[0] = 6 * 60;
        scheduleTimesCount = 1;
      }
      sortScheduleTimes();
    } else if (extractString(msg, "startTime", s)) {
      // Backward compatible: single startTime
      uint16_t minOfDay = 0;
      if (parseHHMMToMinOfDay(s, minOfDay)) {
        scheduleTimesMinOfDay[0] = minOfDay;
        scheduleTimesCount = 1;
      }
    }
  }

  if (extractInt(msg, "durationMin", v)) {
    if (v < 1) v = 1;
    if (v > 180) v = 180;
    scheduleDurationMin = (uint16_t)v;
  }

  Serial.printf("Config: threshold=%d scheduleEnabled=%s duration=%u times=",
                moistureThreshold,
                scheduleEnabled ? "true" : "false",
                scheduleDurationMin);
  for (uint8_t i = 0; i < scheduleTimesCount; i++) {
    if (i) Serial.print(",");
    Serial.print(minOfDayToHHMM(scheduleTimesMinOfDay[i]));
  }
  Serial.println();

  // Make sure runtime state reflects config immediately.
  autoPumpUntilEpoch = 0;
  lastScheduleStartKey = 0;
  maybeActivateScheduleNow(timeClient.getEpochTime());

  // Echo back what the device actually stored (retained), so UI doesn't revert.
  if (mqtt.connected()) {
    publishConfigEcho(false);
  }
}

void applyCmdFromMessage(const String& msg) {
  String lower = msg;
  lower.toLowerCase();

  if (lower.indexOf("status") >= 0) {
    Serial.println("CMD: status");
    if (mqtt.connected()) {
      publishTelemetry(getMoisturePercent());
    }
    return;
  }

  if (lower.indexOf("pump_on") >= 0) {
    controlMode = MODE_MANUAL_ON;
    Serial.println("CMD: pump_on");
    return;
  }
  if (lower.indexOf("pump_off") >= 0) {
    controlMode = MODE_MANUAL_OFF;
    Serial.println("CMD: pump_off");
    return;
  }
  if (lower.indexOf("auto") >= 0) {
    controlMode = MODE_AUTO;
    Serial.println("CMD: auto");
    return;
  }
  if (lower.indexOf("emergency_on") >= 0) {
    emergencyStop = true;
    Serial.println("CMD: emergency_on");
    return;
  }
  if (lower.indexOf("emergency_off") >= 0) {
    emergencyStop = false;
    Serial.println("CMD: emergency_off");
    return;
  }
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String t = String(topic);
  String msg;
  msg.reserve(length + 1);
  for (unsigned int i = 0; i < length; i++) {
    msg += (char)payload[i];
  }

  Serial.printf("MQTT RX %s: %s\n", t.c_str(), msg.c_str());

  if (t == topicConfig) {
    // Ignore our own echo if broker delivers it back to us.
    if (msg.indexOf("\"type\":\"config_echo\"") >= 0 || msg.indexOf("\"src\":\"device\"") >= 0) {
      return;
    }
    applyConfigFromMessage(msg);
    // Also publish telemetry immediately after applying config.
    if (mqtt.connected()) {
      publishTelemetry(getMoisturePercent());
    }
    return;
  }

  if (t == topicCmd) {
    applyCmdFromMessage(msg);
    // status requests: publish telemetry quickly next loop
    return;
  }
}

void ensureMqttConnected() {
  if (mqtt.connected()) return;

  unsigned long nowMs = millis();
  if (nowMs - lastMqttAttempt < 5000) return;
  lastMqttAttempt = nowMs;

  String clientId = "esp-" + deviceId + "-" + String(ESP.getFlashChipId(), HEX);

  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(mqttCallback);

  mqtt.disconnect();

  Serial.printf("Connecting to MQTT %s:%u as %s...\n", MQTT_HOST, MQTT_PORT, clientId.c_str());

  // Last will: offline
  bool ok = mqtt.connect(clientId.c_str(),
                         nullptr, nullptr,
                         topicAvailability.c_str(), 0, true, "offline");

  if (!ok) {
    Serial.printf("MQTT connect failed, rc=%d\n", mqtt.state());
    return;
  }

  Serial.println("MQTT connected");
  mqtt.subscribe(topicCmd.c_str());
  mqtt.subscribe(topicConfig.c_str());

  publishAvailability("online", true);

  // Ask UI to pick up retained config (UI already subscribes), but also keep device ready.
}

void updateSchedule(unsigned long epoch) {
  if (!scheduleEnabled) return;

  if (scheduleTimesCount == 0) return;

  unsigned long day = epoch / 86400UL;
  uint8_t h = timeClient.getHours();
  uint8_t m = timeClient.getMinutes();
  // Seconds are intentionally not used to trigger; we start once per minute.

  uint16_t minuteOfDay = (uint16_t)h * 60 + (uint16_t)m;
  unsigned long startKey = day * 1440UL + (unsigned long)minuteOfDay;

  // Start when time matches any configured start minute (allow multiple per day).
  bool match = false;
  for (uint8_t i = 0; i < scheduleTimesCount; i++) {
    if (scheduleTimesMinOfDay[i] == minuteOfDay) { match = true; break; }
  }

  if (match && startKey != lastScheduleStartKey) {
    lastScheduleStartKey = startKey;
    unsigned long until = epoch + (unsigned long)scheduleDurationMin * 60UL;
    if (autoPumpUntilEpoch < until) autoPumpUntilEpoch = until;
    Serial.printf("Schedule started (%s), until epoch=%lu\n", minOfDayToHHMM(minuteOfDay).c_str(), autoPumpUntilEpoch);
  }
}

void setup() {
  Serial.begin(115200);

  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, LOW);

  pinMode(LED_EMERGENCY_PIN, OUTPUT);
  pinMode(LED_CONNECTED_PIN, OUTPUT);
  pinMode(LED_PUMP_PIN, OUTPUT);
  setLed(LED_EMERGENCY_PIN, false, LED_EMERGENCY_ACTIVE_LOW);
  setLed(LED_CONNECTED_PIN, false, LED_CONNECTED_ACTIVE_LOW);
  setLed(LED_PUMP_PIN, false, LED_PUMP_ACTIVE_LOW);

  pinMode(BUTTON_PIN, INPUT_PULLUP);

  myServo.attach(SERVO_PIN);
  myServo.write(0);

  Wire.begin(D1, D7);
  if (!rtc.begin()) {
    Serial.println("RTC NOT FOUND!");
    // Continue anyway: NTP can still work.
  }

  deviceId = DEVICE_ID;
  topicBase = "irrigation/" + deviceId;
  topicCmd = topicBase + "/cmd";
  topicConfig = topicBase + "/config";
  topicTelemetry = topicBase + "/telemetry";
  topicAvailability = topicBase + "/availability";

  Serial.printf("Device ID: %s\n", deviceId.c_str());
  Serial.printf("Topics: %s\n", topicBase.c_str());

  Serial.println("Connecting to WiFi...");
  WiFi.begin(ssid, password);
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nWiFi Connected!");
  Serial.print("IP Address: ");
  Serial.println(WiFi.localIP());

  timeClient.begin();
  timeClient.update();

  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(mqttCallback);
}

void loop() {
  timeClient.update();
  unsigned long epoch = timeClient.getEpochTime();

  unsigned long currentMillis = millis();
  int moisture = getMoisturePercent();

  // ---------------- BUTTON LOGIC (toggle emergency) ----------------
  bool buttonPressed = (digitalRead(BUTTON_PIN) == LOW);
  if (buttonPressed && (currentMillis - lastButtonPress > debounceDelay)) {
    emergencyStop = !emergencyStop;
    lastButtonPress = currentMillis;
    Serial.println(emergencyStop ? "Emergency STOP activated!" : "Emergency cleared.");
  }

  // ---------------- MQTT ----------------
  ensureMqttConnected();
  mqtt.loop();

  // ---------------- SCHEDULE ----------------
  updateSchedule(epoch);

  // ---------------- PUMP LOGIC ----------------
  bool wantPump = false;

  if (emergencyStop) {
    autoPumpUntilEpoch = 0;
    wantPump = false;
  } else if (controlMode == MODE_MANUAL_ON) {
    autoPumpUntilEpoch = 0;
    wantPump = true;
  } else if (controlMode == MODE_MANUAL_OFF) {
    autoPumpUntilEpoch = 0;
    wantPump = false;
  } else {
    // AUTO
    // AUTO starts ONLY from scheduled times (handled in updateSchedule()).
    // Stop early when water is detected; duration is a safety cutoff.

    if (!scheduleEnabled) {
      autoPumpUntilEpoch = 0;
    }

    if (autoPumpUntilEpoch != 0 && epoch >= autoPumpUntilEpoch) {
      autoPumpUntilEpoch = 0;
    }

    bool dry = (moisture < moistureThreshold);
    if (!dry) {
      // Stop as soon as "water detected" (sensor reports not dry).
      autoPumpUntilEpoch = 0;
    }

    wantPump = (autoPumpUntilEpoch != 0 && epoch < autoPumpUntilEpoch);
  }

  pumpActive = wantPump;
  digitalWrite(RELAY_PIN, pumpActive ? HIGH : LOW);

  // ---------------- LEDS ----------------
  setLed(LED_EMERGENCY_PIN, emergencyStop, LED_EMERGENCY_ACTIVE_LOW);
  setLed(LED_CONNECTED_PIN, (WiFi.status() == WL_CONNECTED) && mqtt.connected(), LED_CONNECTED_ACTIVE_LOW);
  setLed(LED_PUMP_PIN, pumpActive, LED_PUMP_ACTIVE_LOW);

  // ---------------- SERVO SWEEP (Only if pump ON) ----------------
  if (pumpActive) {
    if (currentMillis - lastServoMove > (unsigned long)servoDelay) {
      servoAngle += (servoStep * servoDirection);
      if (servoAngle >= 180 || servoAngle <= 0) {
        servoDirection *= -1;
      }
      myServo.write(servoAngle);
      lastServoMove = currentMillis;
    }
  } else {
    myServo.write(0);
    servoAngle = 0;
    servoDirection = 1;
  }

  // ---------------- TELEMETRY (EVENT-DRIVEN / ON-DEMAND) ----------------
  bool stateChanged = (pumpActive != lastPumpActive) || 
                      (emergencyStop != lastEmergencyStop) || 
                      (controlMode != lastControlMode) ||
                      (abs(moisture - lastPublishedMoisture) >= 2);

  if (stateChanged && mqtt.connected()) {
    publishTelemetry(moisture);
  }

  // ---------------- SERIAL LOG ----------------
  static unsigned long lastLog = 0;
  if (currentMillis - lastLog > 1000) {
    Serial.printf("WiFi: %s | Time: %02d:%02d:%02d | Moisture: %d%% | Pump: %s | Emergency: %s | Mode: %s\n",
                  (WiFi.status() == WL_CONNECTED) ? "Connected" : "Disconnected",
                  timeClient.getHours(), timeClient.getMinutes(), timeClient.getSeconds(),
                  moisture,
                  pumpActive ? "ON" : "OFF",
                  emergencyStop ? "YES" : "NO",
                  modeToString(controlMode).c_str());
    lastLog = currentMillis;
  }
}
