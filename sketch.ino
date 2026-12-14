#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESP32Servo.h>
#include <LiquidCrystal_I2C.h>
#include <MFRC522.h>
#include <PubSubClient.h>
#include <SPI.h>
#include <WiFi.h>
#include <stdint.h>

/*
 * Smart Parking Lot Digital Twin
 *
 * HC-SR04 slot sensors (S1-S6):
 *   TRIG: GPIO25 (S1-S2), GPIO26 (S3-S4), GPIO14 (S5-S6)
 *   ECHO: GPIO36(VP), 39(VN), 34, 35, 32, 33 (input-only pins 34-39 for ECHO)
 * RFID RC522 (VSPI): SCK=18, MISO=19, MOSI=23, SDA(SS)=5, RST=4
 * 74HC595 LEDs (g1-g6, r1-r6): DS=13, SHCP=16, STCP=17
 * Servo: GPIO27 | LCD I2C (0x27): SDA=21, SCL=22
 * Boot-strapping pins GPIO0, GPIO2, GPIO12, GPIO15 are unused.
 */

static const uint8_t TRIG_PINS[6] = {25, 25, 26, 26, 14, 14};
static const uint8_t ECHO_PINS[6] = {36, 39, 34, 35, 32, 33};
static const uint8_t SR_DATA_PIN = 13;
static const uint8_t SR_CLOCK_PIN = 16;
static const uint8_t SR_LATCH_PIN = 17;
static const uint8_t RFID_SS_PIN = 5;
static const uint8_t RFID_RST_PIN = 4;
static const uint8_t SERVO_PIN = 27;

static const char *WIFI_SSID = "Wokwi-GUEST";
static const char *WIFI_PASSWORD = "";
static const char *MQTT_HOST = "broker.hivemq.com";
static const uint16_t MQTT_PORT = 1883;
static const char *TOPIC_PREFIX = "smartparking/wokwi/lot6-2c91a7";

static const unsigned long STATE_INTERVAL_MS = 15000;
static const unsigned long WIFI_RETRY_MS = 5000;
static const unsigned long WIFI_TIMEOUT_MS = 20000;
static const unsigned long MQTT_RETRY_MS = 5000;
static const unsigned long VEHICLE_WINDOW_MS = 4000;
static const unsigned long SENSOR_POLL_MS = 60;
static const unsigned long ULTRASONIC_TIMEOUT_US = 15000UL;
static const unsigned long RFID_COOLDOWN_MS = 2000;
static const float OCCUPIED_CM = 20.0f;
static const uint8_t DEBOUNCE_SAMPLES = 2;
static const uint8_t MAX_VEHICLES = 6;

// Wokwi MFRC522 default Blue Card (01:02:03:04) and Green Card (11:22:33:44)
static const uint8_t AUTHORIZED_UIDS[][4] = {
    {0x01, 0x02, 0x03, 0x04},
    {0x11, 0x22, 0x33, 0x44},
};

struct SlotState {
  bool occupied;
  bool sensorOccupied;
  bool candidate;
  bool manualOverride;
  uint8_t stableCount;
};

static SlotState slots[6];
static uint8_t nextSensorSlot = 0;
static unsigned long lastSensorPollAt = 0;
static unsigned long lastRfidScanAt = 0;
static unsigned long nextWiFiAt = 0;
static unsigned long wifiStartedAt = 0;
static unsigned long nextMqttAt = 0;
static unsigned long barrierCloseAt = 0;
static unsigned long lastStateAt = 0;
static bool wifiConnecting = false;
static bool wifiWasConnected = false;
static bool mqttWasConnected = false;
static bool barrierOpen = false;
static bool lcdDirty = true;
static uint16_t pendingVehicles = 0;
static char stateTopic[96], eventTopic[96], commandTopic[96];

WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);
Servo barrierServo;
LiquidCrystal_I2C lcd(0x27, 16, 2);
MFRC522 rfid(RFID_SS_PIN, RFID_RST_PIN);

uint8_t availableSpaces() {
  uint8_t freeCount = 0;
  for (uint8_t i = 0; i < 6; i++) {
    if (!slots[i].occupied) freeCount++;
  }
  return freeCount;
}

uint8_t windowSecondsRemaining() {
  if (!barrierOpen) return 0;
  long remaining = static_cast<long>(barrierCloseAt - millis());
  return remaining <= 0 ? 0 : static_cast<uint8_t>((remaining + 999) / 1000);
}

void updateSlotLEDs() {
  uint8_t greenBits = 0, redBits = 0;
  for (uint8_t i = 0; i < 6; i++) {
    if (slots[i].occupied) redBits |= (1 << i);
    else greenBits |= (1 << i);
  }
  digitalWrite(SR_LATCH_PIN, LOW);
  shiftOut(SR_DATA_PIN, SR_CLOCK_PIN, MSBFIRST, redBits);
  shiftOut(SR_DATA_PIN, SR_CLOCK_PIN, MSBFIRST, greenBits);
  digitalWrite(SR_LATCH_PIN, HIGH);
}

void updateLCD() {
  uint8_t avail = availableSpaces();
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.printf("Available: %u/6", avail);
  lcd.setCursor(0, 1);
  if (barrierOpen && pendingVehicles > 0) {
    lcd.printf("Next cars: %u", pendingVehicles);
  } else if (barrierOpen) {
    lcd.print("GATE OPEN");
  } else if (avail == 0) {
    lcd.print("LOT FULL");
  } else {
    lcd.printf("Spaces: %u", avail);
  }
}

void publishJson(const char *topic, JsonDocument &doc, bool retained) {
  if (!mqttClient.connected()) return;
  char payload[320];
  size_t len = serializeJson(doc, payload, sizeof(payload));
  if (len == 0 || !mqttClient.publish(topic, payload, retained)) {
    Serial.printf("MQTT publish failed (%s) rc=%d\n", topic, mqttClient.state());
  }
}

void publishState() {
  StaticJsonDocument<320> doc;
  JsonArray arr = doc["slots"].to<JsonArray>();
  for (uint8_t i = 0; i < 6; i++) arr.add(slots[i].occupied);
  uint8_t avail = availableSpaces();
  doc["available"] = avail;
  doc["occupied_count"] = 6 - avail;
  doc["full"] = (avail == 0);
  doc["barrier"] = barrierOpen ? "open" : "closed";
  doc["pending_vehicles"] = pendingVehicles;
  doc["window_seconds_remaining"] = windowSecondsRemaining();
  doc["device_ms"] = millis();
  publishJson(stateTopic, doc, true);
}

void publishEvent(const char *type, int slot = -1, const char *requestId = nullptr) {
  StaticJsonDocument<256> doc;
  doc["type"] = type;
  doc["device_ms"] = millis();
  if (requestId && requestId[0] != '\0') doc["request_id"] = requestId;
  if (slot >= 0) {
    doc["slot"] = slot + 1;
    doc["occupied"] = slots[slot].occupied;
  }
  doc["barrier"] = barrierOpen ? "open" : "closed";
  doc["pending_vehicles"] = pendingVehicles;
  doc["window_seconds_remaining"] = windowSecondsRemaining();
  publishJson(eventTopic, doc, false);
}

void setBarrier(bool open, const char *eventType, const char *requestId = nullptr) {
  if (open && availableSpaces() == 0) {
    open = false;
    eventType = "entry_denied_full";
  }
  bool changed = (barrierOpen != open);
  barrierOpen = open;
  barrierServo.write(open ? 90 : 0);
  if (open) {
    if (changed) barrierCloseAt = millis() + VEHICLE_WINDOW_MS;
  } else {
    barrierCloseAt = 0;
    pendingVehicles = 0;
  }
  lcdDirty = true;
  if (changed) Serial.printf("Barrier %s\n", open ? "opened" : "closed");
  publishEvent(eventType, -1, requestId);
  publishState();
}

void denyEntry(const char *eventType, const char *requestId, const char *reason) {
  publishEvent(eventType, -1, requestId);
  publishState();
  Serial.println(reason);
}

void requestBarrierOpen(const char *eventType, const char *requestId = nullptr, int count = 1) {
  if (count < 1 || count > MAX_VEHICLES) {
    denyEntry("entry_denied_invalid_vehicle_count", requestId, "Entry denied: count must be 1-6");
    return;
  }
  uint8_t avail = availableSpaces();
  if (avail == 0) {
    denyEntry("entry_denied_full", requestId, "Entry denied: lot full");
    return;
  }
  if (count > avail) {
    denyEntry("entry_denied_insufficient_spaces", requestId, "Entry denied: insufficient spaces");
    return;
  }
  if (barrierOpen) {
    pendingVehicles += static_cast<uint16_t>(count);
    const char *evt = strcmp(eventType, "remote_gate_open") == 0
                          ? "remote_gate_open"
                          : "authorized_entry_queued";
    publishEvent(evt, -1, requestId);
    publishState();
    lcdDirty = true;
    Serial.printf("Queued +%d vehicle(s); pending=%u\n", count, pendingVehicles);
    return;
  }
  pendingVehicles = static_cast<uint16_t>(count - 1);
  Serial.printf("Accepted %d vehicle(s); opening 4s window\n", count);
  setBarrier(true, eventType, requestId);
}

void publishOccupancyChange(uint8_t slot) {
  publishEvent(slots[slot].occupied ? "entry" : "exit", slot);
  if (barrierOpen && availableSpaces() == 0) {
    setBarrier(false, "barrier_closed_full");
  } else {
    publishState();
  }
}

void onMqttMessage(char *topic, byte *payload, unsigned int length) {
  (void)topic;
  StaticJsonDocument<192> doc;
  DeserializationError err = deserializeJson(doc, payload, length);
  if (err) {
    Serial.printf("Invalid MQTT JSON: %s\n", err.c_str());
    return;
  }
  const char *action = doc["action"] | "";
  const char *requestId = doc["request_id"] | "";
  Serial.printf("MQTT cmd: action=%s request_id=%s\n", action, requestId);

  if (strcmp(action, "gate_close") == 0) {
    setBarrier(false, "remote_gate_close", requestId);
  } else if (strcmp(action, "gate_open") == 0) {
    if (!(doc["authorized"] | false)) {
      denyEntry("entry_denied_unauthorized", requestId, "Entry denied: unauthorized");
      return;
    }
    JsonVariantConst v = doc["vehicles"];
    int count = v.isNull() ? 1 : (v.is<int>() ? v.as<int>() : 0);
    requestBarrierOpen("remote_gate_open", requestId, count);
  } else if (strcmp(action, "set_slot") == 0) {
    int slot = doc["slot"] | 0;
    if (slot < 1 || slot > 6 || !doc["occupied"].is<bool>()) {
      Serial.println("Invalid set_slot command");
      return;
    }
    uint8_t idx = static_cast<uint8_t>(slot - 1);
    bool occ = doc["occupied"].as<bool>();
    bool changed = (slots[idx].occupied != occ);
    slots[idx].occupied = occ;
    slots[idx].manualOverride = (occ != slots[idx].sensorOccupied);
    updateSlotLEDs();
    lcdDirty = true;
    if (changed) publishOccupancyChange(idx);
    else publishState();
  } else {
    Serial.println("Unsupported MQTT command");
  }
}

void maintainWiFi(unsigned long now) {
  wl_status_t status = WiFi.status();
  if (status == WL_CONNECTED) {
    if (!wifiWasConnected) {
      wifiWasConnected = true;
      wifiConnecting = false;
      Serial.print("WiFi connected, IP: ");
      Serial.println(WiFi.localIP());
    }
    return;
  }
  wifiWasConnected = false;
  if (wifiConnecting) {
    bool failed = (status == WL_NO_SSID_AVAIL || status == WL_CONNECT_FAILED ||
                   status == WL_CONNECTION_LOST);
    if (!failed && now - wifiStartedAt < WIFI_TIMEOUT_MS) return;
    Serial.printf("WiFi connect %s (status=%d)\n", failed ? "failed" : "timed out", status);
    WiFi.disconnect();
    wifiConnecting = false;
    nextWiFiAt = now + WIFI_RETRY_MS;
    return;
  }
  if (static_cast<long>(now - nextWiFiAt) < 0) return;
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD, 6);
  wifiStartedAt = now;
  wifiConnecting = true;
  Serial.printf("Connecting WiFi (%s)...\n", WIFI_SSID);
}

void maintainMqtt(unsigned long now) {
  if (WiFi.status() != WL_CONNECTED) return;
  if (mqttClient.connected()) {
    mqttClient.loop();
    if (!mqttClient.connected() && mqttWasConnected) {
      Serial.printf("MQTT dropped (rc=%d)\n", mqttClient.state());
      mqttWasConnected = false;
    }
    return;
  }
  if (mqttWasConnected) {
    Serial.printf("MQTT lost (rc=%d)\n", mqttClient.state());
    mqttWasConnected = false;
  }
  if (static_cast<long>(now - nextMqttAt) < 0) return;

  String clientId = "parking-lot-" +
                    String((uint32_t)(ESP.getEfuseMac() & 0xFFFFFFFF), HEX) +
                    "-" + String((uint32_t)esp_random(), HEX);
  if (mqttClient.connect(clientId.c_str()) && mqttClient.subscribe(commandTopic, 1)) {
    mqttWasConnected = true;
    nextMqttAt = 0;
    publishState();
    lastStateAt = now;
    Serial.printf("MQTT connected; subscribed to %s\n", commandTopic);
  } else {
    Serial.printf("MQTT connect failed (rc=%d); retrying\n", mqttClient.state());
    mqttClient.disconnect();
    nextMqttAt = now + MQTT_RETRY_MS;
  }
}

void pollNextUltrasonicSlot(unsigned long now) {
  if (now - lastSensorPollAt < SENSOR_POLL_MS) return;
  lastSensorPollAt = now;

  uint8_t slot = nextSensorSlot;
  nextSensorSlot = (nextSensorSlot + 1) % 6;

  digitalWrite(TRIG_PINS[slot], LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PINS[slot], HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PINS[slot], LOW);

  unsigned long us = pulseIn(ECHO_PINS[slot], HIGH, ULTRASONIC_TIMEOUT_US);
  float cm = (us == 0) ? 999.0f : (us * 0.0343f * 0.5f);
  bool raw = (cm < OCCUPIED_CM);

  SlotState &s = slots[slot];
  if (raw == s.candidate) {
    if (s.stableCount < DEBOUNCE_SAMPLES) s.stableCount++;
  } else {
    s.candidate = raw;
    s.stableCount = 1;
  }
  if (s.stableCount < DEBOUNCE_SAMPLES || raw == s.sensorOccupied) return;

  s.sensorOccupied = raw;
  s.manualOverride = false;
  Serial.printf("Slot S%u -> %s (%.1f cm)\n", slot + 1, raw ? "OCCUPIED" : "FREE", cm);
  if (s.occupied != raw) {
    s.occupied = raw;
    updateSlotLEDs();
    lcdDirty = true;
    publishOccupancyChange(slot);
  }
}

void pollRfid(unsigned long now) {
  if (now - lastRfidScanAt < RFID_COOLDOWN_MS) return;
  if (!rfid.PICC_IsNewCardPresent() || !rfid.PICC_ReadCardSerial()) return;

  lastRfidScanAt = now;
  bool authorized = false;
  if (rfid.uid.size == 4) {
    for (const auto &uid : AUTHORIZED_UIDS) {
      if (memcmp(rfid.uid.uidByte, uid, 4) == 0) {
        authorized = true;
        break;
      }
    }
  }
  Serial.print("RFID UID: ");
  for (byte i = 0; i < rfid.uid.size; i++) {
    Serial.printf("%s%02X", i ? ":" : "", rfid.uid.uidByte[i]);
  }
  Serial.println(authorized ? " (authorized)" : " (denied)");

  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();

  if (!authorized) {
    denyEntry("entry_denied_unauthorized", nullptr, "Entry denied: unauthorized RFID");
  } else if (availableSpaces() > 0) {
    publishEvent("authorized_entry");
    requestBarrierOpen("barrier_open");
  } else {
    denyEntry("entry_denied_full", nullptr, "Entry denied: lot full");
    lcd.setCursor(0, 1);
    lcd.print("LOT FULL-STOP    ");
  }
}

void setup() {
  Serial.begin(115200);
  Serial.println("Booting Smart Parking Digital Twin...");

  pinMode(SR_DATA_PIN, OUTPUT);
  pinMode(SR_CLOCK_PIN, OUTPUT);
  pinMode(SR_LATCH_PIN, OUTPUT);
  for (uint8_t i = 0; i < 6; i++) {
    pinMode(TRIG_PINS[i], OUTPUT);
    digitalWrite(TRIG_PINS[i], LOW);
    pinMode(ECHO_PINS[i], INPUT);
    slots[i] = {false, false, false, false, 0};
  }
  updateSlotLEDs();

  SPI.begin();
  rfid.PCD_Init();
  rfid.PCD_SetAntennaGain(rfid.RxGain_max);
  Serial.printf("MFRC522 version: 0x%02X\n", rfid.PCD_ReadRegister(MFRC522::VersionReg));

  barrierServo.setPeriodHertz(50);
  barrierServo.attach(SERVO_PIN, 500, 2400);
  barrierServo.write(0);

  lcd.init();
  lcd.backlight();
  updateLCD();

  snprintf(stateTopic, sizeof(stateTopic), "%s/state", TOPIC_PREFIX);
  snprintf(eventTopic, sizeof(eventTopic), "%s/events", TOPIC_PREFIX);
  snprintf(commandTopic, sizeof(commandTopic), "%s/commands", TOPIC_PREFIX);
  mqttClient.setServer(MQTT_HOST, MQTT_PORT);
  mqttClient.setCallback(onMqttMessage);
  mqttClient.setBufferSize(512);
  mqttClient.setSocketTimeout(5);
  mqttClient.setKeepAlive(30);

  unsigned long now = millis();
  maintainWiFi(now);
  maintainMqtt(now);
}

void loop() {
  unsigned long now = millis();
  maintainWiFi(now);
  maintainMqtt(now);
  pollNextUltrasonicSlot(now);
  pollRfid(now);

  if (barrierOpen && static_cast<long>(now - barrierCloseAt) >= 0) {
    if (availableSpaces() == 0) {
      setBarrier(false, "barrier_closed_full");
    } else if (pendingVehicles > 0) {
      pendingVehicles--;
      barrierCloseAt = now + VEHICLE_WINDOW_MS;
      lcdDirty = true;
      Serial.printf("Next 4s window; pending=%u\n", pendingVehicles);
      publishEvent("barrier_next_vehicle_window");
      publishState();
    } else {
      setBarrier(false, "barrier_closed");
    }
  }

  if (lcdDirty) {
    updateLCD();
    lcdDirty = false;
  }

  unsigned long interval = barrierOpen ? 1000 : STATE_INTERVAL_MS;
  if (now - lastStateAt >= interval) {
    publishState();
    lastStateAt = now;
  }

  delay(10);
}
