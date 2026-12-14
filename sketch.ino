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
 *   ECHO: GPIO36(VP), 39(VN), 34, 35, 32, 33 (input-only pins 34-39 used for ECHO)
 * RFID RC522 (SPI VSPI): SCK=18, MISO=19, MOSI=23, SDA(SS)=5, RST=4
 * 74HC595 shift registers (12 slot LEDs g1-g6, r1-r6): DS=13, SHCP=16, STCP=17
 * Servo signal: GPIO27. LCD I2C: SDA=GPIO21, SCL=GPIO22, address=0x27.
 * Boot-strapping pins GPIO0, GPIO2, GPIO12, GPIO15 are left unused.
 *
 * MQTT uses the unauthenticated public broker only for demos;
 * use a private, authenticated broker before connecting real equipment.
 */

static const uint8_t TRIG_PINS[6] = {25, 25, 26, 26, 14, 14};
static const uint8_t ECHO_PINS[6] = {36, 39, 34, 35, 32, 33};
static const uint8_t SR_DATA_PIN = 13;
static const uint8_t SR_CLOCK_PIN = 16;
static const uint8_t SR_LATCH_PIN = 17;
static const uint8_t RFID_SS_PIN = 5;
static const uint8_t RFID_RST_PIN = 4;
static const uint8_t SERVO_PIN = 27;

// Keep this topic prefix identical to mqtt_bridge.py; use a unique suffix on public brokers.
static const char *WIFI_SSID = "Wokwi-GUEST";
static const char *WIFI_PASSWORD = "";
static const char *MQTT_HOST = "broker.hivemq.com";
static const uint16_t MQTT_PORT = 1883;
static const char *TOPIC_PREFIX = "smartparking/wokwi/lot6-2c91a7";
static const unsigned long STATE_INTERVAL_MS = 15000;
static const unsigned long WIFI_CONNECT_TIMEOUT_MS = 20000;
static const unsigned long WIFI_RETRY_DELAY_MS = 5000;
static const unsigned long MQTT_RETRY_DELAY_MS = 5000;
static const unsigned long VEHICLE_WINDOW_MS = 4000;
static const unsigned long SENSOR_POLL_INTERVAL_MS = 60;
static const unsigned long ULTRASONIC_TIMEOUT_US = 15000UL;
static const unsigned long RFID_COOLDOWN_MS = 2000;
static const float OCCUPIED_THRESHOLD_CM = 20.0f;
static const uint8_t SENSOR_DEBOUNCE_SAMPLES = 2;
static const uint8_t MAX_VEHICLES_PER_REQUEST = 6;

// Wokwi MFRC522 default Blue Card (01:02:03:04) and Green Card (11:22:33:44)
static const uint8_t AUTHORIZED_UIDS[][4] = {
    {0x01, 0x02, 0x03, 0x04},
    {0x11, 0x22, 0x33, 0x44},
};
static const size_t AUTHORIZED_UID_COUNT =
    sizeof(AUTHORIZED_UIDS) / sizeof(AUTHORIZED_UIDS[0]);

static bool slotOccupied[6];
static bool sensorOccupied[6];
static bool sensorCandidate[6];
static uint8_t sensorStableCount[6];
static bool slotManualOverride[6];
static uint8_t nextSensorSlot = 0;
static unsigned long lastSensorPollAt = 0;
static unsigned long lastRfidScanAt = 0;
static uint16_t pendingVehicleCount = 0;
static unsigned long nextWiFiAttemptAt = 0;
static unsigned long wifiConnectStartedAt = 0;
static unsigned long nextMqttAttemptAt = 0;
static unsigned long barrierCloseAt = 0;
static unsigned long lastStatePublishAt = 0;
static uint32_t wifiAttemptCount = 0;
static uint32_t mqttAttemptCount = 0;
static wl_status_t lastWiFiStatus = WL_IDLE_STATUS;
static bool wifiConnectInProgress = false;
static bool mqttConnectionEstablished = false;
static bool barrierOpen = false;
static bool lcdNeedsUpdate = true;
static char stateTopic[96];
static char eventTopic[96];
static char commandTopic[96];

WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);
Servo barrierServo;
LiquidCrystal_I2C lcd(0x27, 16, 2);
MFRC522 rfid(RFID_SS_PIN, RFID_RST_PIN);

const char *wifiStatusName(wl_status_t status) {
  switch (status) {
    case WL_NO_SSID_AVAIL: return "SSID not found";
    case WL_SCAN_COMPLETED: return "scan completed";
    case WL_CONNECTED: return "connected";
    case WL_CONNECT_FAILED: return "connection failed";
    case WL_CONNECTION_LOST: return "connection lost";
    case WL_DISCONNECTED: return "disconnected";
    case WL_IDLE_STATUS: return "idle";
    default: return "unknown WiFi status";
  }
}

const char *mqttStateName(int state) {
  switch (state) {
    case MQTT_CONNECTION_TIMEOUT: return "connection timed out";
    case MQTT_CONNECTION_LOST: return "connection lost";
    case MQTT_CONNECT_FAILED: return "TCP connection failed";
    case MQTT_DISCONNECTED: return "disconnected";
    case MQTT_CONNECTED: return "connected";
    case MQTT_CONNECT_BAD_PROTOCOL: return "unsupported MQTT protocol";
    case MQTT_CONNECT_BAD_CLIENT_ID: return "client ID rejected";
    case MQTT_CONNECT_UNAVAILABLE: return "broker unavailable";
    case MQTT_CONNECT_BAD_CREDENTIALS: return "bad credentials";
    case MQTT_CONNECT_UNAUTHORIZED: return "not authorized";
    default: return "unknown MQTT error";
  }
}

void logWiFiStatus(wl_status_t status) {
  if (status == lastWiFiStatus) return;
  lastWiFiStatus = status;
  Serial.print("WiFi status: ");
  Serial.print(wifiStatusName(status));
  Serial.print(" (");
  Serial.print(static_cast<int>(status));
  Serial.println(")");
}

uint8_t windowSecondsRemaining() {
  if (!barrierOpen) return 0;
  long remainingMs = static_cast<long>(barrierCloseAt - millis());
  if (remainingMs <= 0) return 0;
  return static_cast<uint8_t>((remainingMs + 999) / 1000);
}

uint8_t availableSpaces() {
  uint8_t available = 0;
  for (uint8_t i = 0; i < 6; i++) {
    if (!slotOccupied[i]) available++;
  }
  return available;
}

void updateSlotLEDs() {
  uint8_t greenBits = 0;
  uint8_t redBits = 0;
  for (uint8_t i = 0; i < 6; i++) {
    if (slotOccupied[i]) {
      redBits |= (1 << i);
    } else {
      greenBits |= (1 << i);
    }
  }
  digitalWrite(SR_LATCH_PIN, LOW);
  shiftOut(SR_DATA_PIN, SR_CLOCK_PIN, MSBFIRST, redBits);
  shiftOut(SR_DATA_PIN, SR_CLOCK_PIN, MSBFIRST, greenBits);
  digitalWrite(SR_LATCH_PIN, HIGH);
}

float measureSlotDistanceCm(uint8_t slot) {
  digitalWrite(TRIG_PINS[slot], LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PINS[slot], HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PINS[slot], LOW);

  unsigned long durationUs = pulseIn(ECHO_PINS[slot], HIGH, ULTRASONIC_TIMEOUT_US);
  if (durationUs == 0) {
    return 999.0f;
  }
  return durationUs * 0.0343f * 0.5f;
}

bool isAuthorizedUid(const MFRC522::Uid &uid) {
  if (uid.size != 4) return false;
  for (size_t i = 0; i < AUTHORIZED_UID_COUNT; i++) {
    if (memcmp(uid.uidByte, AUTHORIZED_UIDS[i], 4) == 0) {
      return true;
    }
  }
  return false;
}

void updateLCD() {
  uint8_t available = availableSpaces();
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Available: ");
  lcd.print(available);
  lcd.print("/6");
  lcd.setCursor(0, 1);
  if (barrierOpen && pendingVehicleCount > 0) {
    lcd.print("Next cars: ");
    lcd.print(pendingVehicleCount);
  } else if (barrierOpen) {
    lcd.print("GATE OPEN");
  } else if (available == 0) {
    lcd.print("LOT FULL");
  } else {
    lcd.print("Spaces: ");
    lcd.print(available);
  }
}

void publishState() {
  if (!mqttClient.connected()) return;

  StaticJsonDocument<320> document;
  JsonArray slots = document["slots"].to<JsonArray>();
  for (uint8_t i = 0; i < 6; i++) {
    slots.add(slotOccupied[i]);
  }
  uint8_t available = availableSpaces();
  document["available"] = available;
  document["occupied_count"] = 6 - available;
  document["full"] = available == 0;
  document["barrier"] = barrierOpen ? "open" : "closed";
  document["pending_vehicles"] = pendingVehicleCount;
  document["window_seconds_remaining"] = windowSecondsRemaining();
  document["device_ms"] = millis();

  char payload[320];
  size_t length = serializeJson(document, payload, sizeof(payload));
  if (length == 0 || !mqttClient.publish(stateTopic, payload, true)) {
    Serial.print("MQTT state publish failed for ");
    Serial.print(stateTopic);
    Serial.print("; state=");
    Serial.print(mqttClient.state());
    Serial.print(" (");
    Serial.print(mqttStateName(mqttClient.state()));
    Serial.println(")");
  }
}

void publishEvent(
    const char *type,
    int slot = -1,
    const char *requestId = nullptr) {
  if (!mqttClient.connected()) return;

  StaticJsonDocument<256> document;
  document["type"] = type;
  document["device_ms"] = millis();
  if (requestId != nullptr && requestId[0] != '\0') {
    document["request_id"] = requestId;
  }
  if (slot >= 0) {
    document["slot"] = slot + 1;
    document["occupied"] = slotOccupied[slot];
  }
  document["barrier"] = barrierOpen ? "open" : "closed";
  document["pending_vehicles"] = pendingVehicleCount;
  document["window_seconds_remaining"] = windowSecondsRemaining();

  char payload[256];
  size_t length = serializeJson(document, payload, sizeof(payload));
  if (length == 0 || !mqttClient.publish(eventTopic, payload)) {
    Serial.print("MQTT event publish failed for ");
    Serial.print(eventTopic);
    Serial.print("; state=");
    Serial.print(mqttClient.state());
    Serial.print(" (");
    Serial.print(mqttStateName(mqttClient.state()));
    Serial.println(")");
  }
}

void setBarrier(
    bool open,
    const char *eventType,
    const char *requestId = nullptr) {
  if (open && availableSpaces() == 0) {
    open = false;
    eventType = "entry_denied_full";
  }
  if (barrierOpen == open) {
    // Reassert the physical position even when the reported state already matches.
    barrierServo.write(open ? 90 : 0);
    if (!open) {
      pendingVehicleCount = 0;
      barrierCloseAt = 0;
    }
    lcdNeedsUpdate = true;
    publishEvent(eventType, -1, requestId);
    publishState();
    return;
  }

  barrierOpen = open;
  barrierServo.write(open ? 90 : 0);
  if (open) {
    barrierCloseAt = millis() + VEHICLE_WINDOW_MS;
  } else {
    barrierCloseAt = 0;
    pendingVehicleCount = 0;
  }
  lcdNeedsUpdate = true;
  Serial.print("Barrier ");
  Serial.println(open ? "opened" : "closed");
  publishEvent(eventType, -1, requestId);
  publishState();
}

void requestBarrierOpen(
    const char *eventType,
    const char *requestId = nullptr,
    int vehicleCount = 1) {
  if (vehicleCount < 1 || vehicleCount > MAX_VEHICLES_PER_REQUEST) {
    publishEvent("entry_denied_invalid_vehicle_count", -1, requestId);
    publishState();
    Serial.println("Entry denied: vehicle count must be between 1 and 6");
    return;
  }

  uint8_t available = availableSpaces();
  if (available == 0) {
    publishEvent("entry_denied_full", -1, requestId);
    publishState();
    Serial.println("Entry denied: lot full");
    return;
  }
  if (vehicleCount > available) {
    publishEvent("entry_denied_insufficient_spaces", -1, requestId);
    publishState();
    Serial.print("Entry denied: requested ");
    Serial.print(vehicleCount);
    Serial.print(" vehicles, but only ");
    Serial.print(available);
    Serial.println(" spaces are available");
    return;
  }

  if (barrierOpen) {
    pendingVehicleCount += static_cast<uint16_t>(vehicleCount);
    const char *queuedEventType =
        strcmp(eventType, "remote_gate_open") == 0
            ? "remote_gate_open"
            : "authorized_entry_queued";
    publishEvent(queuedEventType, -1, requestId);
    publishState();
    lcdNeedsUpdate = true;
    Serial.print("Authorized vehicles queued: ");
    Serial.print(vehicleCount);
    Serial.print("; pending windows: ");
    Serial.println(pendingVehicleCount);
    return;
  }

  pendingVehicleCount = static_cast<uint16_t>(vehicleCount - 1);
  Serial.print("Authorized request accepted: ");
  Serial.print(vehicleCount);
  Serial.println(" vehicle(s); opening one 4-second window per vehicle");
  setBarrier(true, eventType, requestId);
}

void publishOccupancyChange(uint8_t slot) {
  publishEvent(slotOccupied[slot] ? "entry" : "exit", slot);
  if (barrierOpen && availableSpaces() == 0) {
    setBarrier(false, "barrier_closed_full");
  } else {
    publishState();
  }
}

void onMqttMessage(char *topic, byte *payload, unsigned int length) {
  (void)topic;
  StaticJsonDocument<192> document;
  DeserializationError error = deserializeJson(document, payload, length);
  if (error) {
    Serial.print("Invalid MQTT command: ");
    Serial.println(error.c_str());
    return;
  }

  const char *action = document["action"] | "";
  const char *requestId = document["request_id"] | "";
  Serial.print("MQTT command received: action=");
  Serial.print(action);
  if (requestId[0] != '\0') {
    Serial.print(", request_id=");
    Serial.print(requestId);
  }
  Serial.println();
  if (strcmp(action, "gate_close") == 0) {
    setBarrier(false, "remote_gate_close", requestId);
    return;
  }
  if (strcmp(action, "gate_open") == 0) {
    if (!(document["authorized"] | false)) {
      publishEvent("entry_denied_unauthorized", -1, requestId);
      publishState();
      Serial.println("Entry denied: unauthorized gate-open request");
      return;
    }
    JsonVariantConst vehicleValue = document["vehicles"];
    int vehicleCount = 1;
    if (!vehicleValue.isNull()) {
      vehicleCount = vehicleValue.is<int>() ? vehicleValue.as<int>() : 0;
    }
    requestBarrierOpen("remote_gate_open", requestId, vehicleCount);
    return;
  }
  if (strcmp(action, "set_slot") == 0) {
    int slot = document["slot"] | 0;
    if (slot < 1 || slot > 6 || !document["occupied"].is<bool>()) {
      Serial.println("Invalid set_slot command");
      return;
    }
    uint8_t index = static_cast<uint8_t>(slot - 1);
    bool occupied = document["occupied"].as<bool>();
    bool changed = slotOccupied[index] != occupied;
    slotOccupied[index] = occupied;
    slotManualOverride[index] = (occupied != sensorOccupied[index]);
    updateSlotLEDs();
    lcdNeedsUpdate = true;
    if (changed) {
      publishOccupancyChange(index);
    } else {
      publishState();
    }
    return;
  }

  Serial.println("Unsupported MQTT command");
}

void connectWiFi() {
  wl_status_t status = WiFi.status();
  logWiFiStatus(status);
  if (status == WL_CONNECTED) {
    if (wifiConnectInProgress) {
      wifiConnectInProgress = false;
      Serial.println("WiFi connected successfully");
      Serial.print("WiFi connected, IP: ");
      Serial.println(WiFi.localIP());
    }
    return;
  }
  if (wifiConnectInProgress) {
    bool failedEarly =
        status == WL_NO_SSID_AVAIL ||
        status == WL_CONNECT_FAILED ||
        status == WL_CONNECTION_LOST;
    if (!failedEarly &&
        millis() - wifiConnectStartedAt < WIFI_CONNECT_TIMEOUT_MS) {
      return;
    }
    Serial.print("WiFi attempt #");
    Serial.print(wifiAttemptCount);
    Serial.print(failedEarly ? " failed" : " timed out after ");
    if (!failedEarly) {
      Serial.print(WIFI_CONNECT_TIMEOUT_MS / 1000);
      Serial.print(" seconds");
    }
    Serial.print("; status=");
    Serial.print(wifiStatusName(status));
    Serial.print(" (");
    Serial.print(static_cast<int>(status));
    Serial.println(")");
    WiFi.disconnect();
    wifiConnectInProgress = false;
    nextWiFiAttemptAt = millis() + WIFI_RETRY_DELAY_MS;
    return;
  }
  if (static_cast<long>(millis() - nextWiFiAttemptAt) < 0) return;
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  wifiAttemptCount++;
  Serial.print("Starting WiFi attempt #");
  Serial.print(wifiAttemptCount);
  Serial.print(" for SSID ");
  Serial.println(WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD, 6);
  wifiConnectStartedAt = millis();
  wifiConnectInProgress = true;
}

void connectMqtt() {
  if (WiFi.status() != WL_CONNECTED || mqttClient.connected()) return;
  if (static_cast<long>(millis() - nextMqttAttemptAt) < 0) return;

  String clientId = "parking-lot-";
  clientId += String((uint32_t)(ESP.getEfuseMac() & 0xFFFFFFFF), HEX);
  clientId += "-";
  clientId += String((uint32_t)esp_random(), HEX);
  mqttAttemptCount++;
  Serial.print("Connecting to MQTT broker ");
  Serial.print(MQTT_HOST);
  Serial.print(":");
  Serial.print(MQTT_PORT);
  Serial.print(" (attempt #");
  Serial.print(mqttAttemptCount);
  Serial.println(")");
  if (mqttClient.connect(clientId.c_str())) {
    if (!mqttClient.subscribe(commandTopic, 1)) {
      Serial.print("MQTT connected, but subscription failed for ");
      Serial.println(commandTopic);
      mqttClient.disconnect();
      nextMqttAttemptAt = millis() + MQTT_RETRY_DELAY_MS;
      return;
    }
    mqttConnectionEstablished = true;
    nextMqttAttemptAt = 0;
    publishState();
    lastStatePublishAt = millis();
    Serial.print("MQTT connected and subscribed; commands: ");
    Serial.println(commandTopic);
  } else {
    int state = mqttClient.state();
    mqttConnectionEstablished = false;
    nextMqttAttemptAt = millis() + MQTT_RETRY_DELAY_MS;
    Serial.print("MQTT connection failed; state=");
    Serial.print(state);
    Serial.print(" (");
    Serial.print(mqttStateName(state));
    Serial.print("). Retrying in ");
    Serial.print(MQTT_RETRY_DELAY_MS / 1000);
    Serial.println(" seconds.");
  }
}

void pollNextUltrasonicSlot(unsigned long now) {
  if (now - lastSensorPollAt < SENSOR_POLL_INTERVAL_MS) return;
  lastSensorPollAt = now;

  uint8_t slot = nextSensorSlot;
  nextSensorSlot = (nextSensorSlot + 1) % 6;

  float distanceCm = measureSlotDistanceCm(slot);
  bool rawOccupied = distanceCm < OCCUPIED_THRESHOLD_CM;

  if (rawOccupied == sensorCandidate[slot]) {
    if (sensorStableCount[slot] < SENSOR_DEBOUNCE_SAMPLES) {
      sensorStableCount[slot]++;
    }
  } else {
    sensorCandidate[slot] = rawOccupied;
    sensorStableCount[slot] = 1;
  }

  if (sensorStableCount[slot] < SENSOR_DEBOUNCE_SAMPLES) return;
  if (rawOccupied == sensorOccupied[slot]) return;

  sensorOccupied[slot] = rawOccupied;
  slotManualOverride[slot] = false;
  Serial.print("Slot S");
  Serial.print(slot + 1);
  Serial.print(" ultrasonic -> ");
  Serial.print(rawOccupied ? "OCCUPIED" : "FREE");
  Serial.print(" (");
  Serial.print(distanceCm, 1);
  Serial.println(" cm)");
  if (slotOccupied[slot] != rawOccupied) {
    slotOccupied[slot] = rawOccupied;
    updateSlotLEDs();
    lcdNeedsUpdate = true;
    publishOccupancyChange(slot);
  }
}

void pollRfid(unsigned long now) {
  if (now - lastRfidScanAt < RFID_COOLDOWN_MS) return;
  if (!rfid.PICC_IsNewCardPresent() || !rfid.PICC_ReadCardSerial()) return;

  lastRfidScanAt = now;
  Serial.print("RFID UID scanned: ");
  for (byte i = 0; i < rfid.uid.size; i++) {
    if (i > 0) Serial.print(":");
    if (rfid.uid.uidByte[i] < 0x10) Serial.print("0");
    Serial.print(rfid.uid.uidByte[i], HEX);
  }
  Serial.println();

  bool authorized = isAuthorizedUid(rfid.uid);
  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();

  if (!authorized) {
    publishEvent("entry_denied_unauthorized");
    publishState();
    Serial.println("Entry denied: unauthorized RFID card");
    return;
  }

  if (availableSpaces() > 0) {
    publishEvent("authorized_entry");
    requestBarrierOpen("barrier_open");
  } else {
    publishEvent("entry_denied_full");
    publishState();
    lcd.setCursor(0, 1);
    lcd.print("LOT FULL-STOP    ");
    Serial.println("Entry denied: lot full");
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
    slotOccupied[i] = false;
    sensorOccupied[i] = false;
    sensorCandidate[i] = false;
    sensorStableCount[i] = 0;
    slotManualOverride[i] = false;
  }
  updateSlotLEDs();

  SPI.begin();
  rfid.PCD_Init();
  rfid.PCD_SetAntennaGain(rfid.RxGain_max);
  byte rfidVersion = rfid.PCD_ReadRegister(MFRC522::VersionReg);
  Serial.print("MFRC522 firmware version: 0x");
  Serial.println(rfidVersion, HEX);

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
  Serial.print("MQTT target: ");
  Serial.print(MQTT_HOST);
  Serial.print(":");
  Serial.print(MQTT_PORT);
  Serial.print(", topic prefix: ");
  Serial.println(TOPIC_PREFIX);

  connectWiFi();
  connectMqtt();
}

void loop() {
  unsigned long now = millis();

  if (WiFi.status() != WL_CONNECTED) connectWiFi();
  if (!mqttClient.connected()) {
    if (mqttConnectionEstablished) {
      int state = mqttClient.state();
      Serial.print("MQTT connection lost; state=");
      Serial.print(state);
      Serial.print(" (");
      Serial.print(mqttStateName(state));
      Serial.println(")");
      mqttConnectionEstablished = false;
    }
    connectMqtt();
  }
  if (mqttClient.connected()) {
    mqttClient.loop();
    if (!mqttClient.connected() && mqttConnectionEstablished) {
      int state = mqttClient.state();
      Serial.print("MQTT connection dropped while processing; state=");
      Serial.print(state);
      Serial.print(" (");
      Serial.print(mqttStateName(state));
      Serial.println(")");
      mqttConnectionEstablished = false;
    }
  }

  pollNextUltrasonicSlot(now);
  pollRfid(now);

  if (barrierOpen && static_cast<long>(now - barrierCloseAt) >= 0) {
    if (availableSpaces() == 0) {
      setBarrier(false, "barrier_closed_full");
    } else if (pendingVehicleCount > 0) {
      pendingVehicleCount--;
      barrierCloseAt = millis() + VEHICLE_WINDOW_MS;
      lcdNeedsUpdate = true;
      Serial.print("Starting next 4-second vehicle window; pending windows: ");
      Serial.println(pendingVehicleCount);
      publishEvent("barrier_next_vehicle_window");
      publishState();
    } else {
      setBarrier(false, "barrier_closed");
    }
  }
  if (lcdNeedsUpdate) {
    updateLCD();
    lcdNeedsUpdate = false;
  }
  unsigned long stateInterval =
      barrierOpen ? 1000 : STATE_INTERVAL_MS;
  if (now - lastStatePublishAt >= stateInterval) {
    publishState();
    lastStatePublishAt = now;
  }

  delay(10);
}
