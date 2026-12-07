#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESP32Servo.h>
#include <LiquidCrystal_I2C.h>
#include <PubSubClient.h>
#include <WiFi.h>
#include <stdint.h>

/*
 * Smart Parking Lot Digital Twin
 *
 * Slot buttons: GPIO33, 32, 25, 26, 36, 39.
 * GPIO36 (Wokwi VP), GPIO39 (Wokwi VN), and GPIO35 are input-only; their
 * buttons use external 10k pull-ups.
 * Authorized-entry button (RFID simulation): GPIO35.
 * Servo signal: GPIO18. LCD I2C: SDA=GPIO21, SCL=GPIO22, address=0x27.
 * Each slot has a green FREE LED and a red OCCUPIED LED.
 *
 * The buttons substitute for interactive distance sensors and an RFID reader.
 * Press a slot button to toggle its occupancy. Press the yellow entry button
 * to request entry. MQTT uses the unauthenticated public broker only for demos;
 * use a private, authenticated broker before connecting real equipment.
 */

static const uint8_t SLOT_BUTTON_PINS[] = {33, 32, 25, 26, 36, 39};
static const uint8_t GREEN_LED_PINS[] = {2, 5, 13, 15, 17, 27};
static const uint8_t RED_LED_PINS[] = {4, 12, 14, 16, 19, 23};
static const uint8_t AUTH_BUTTON_PIN = 35;
static const uint8_t SERVO_PIN = 18;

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
static const uint8_t MAX_VEHICLES_PER_REQUEST = 6;

static bool slotOccupied[6];
static bool slotLastReading[6];
static bool authLastReading = true;
static unsigned long slotDebounceUntil[6];
static unsigned long authDebounceUntil = 0;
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

void setSlotLED(uint8_t slot) {
  digitalWrite(GREEN_LED_PINS[slot], slotOccupied[slot] ? LOW : HIGH);
  digitalWrite(RED_LED_PINS[slot], slotOccupied[slot] ? HIGH : LOW);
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
  document["available"] = availableSpaces();
  document["occupied_count"] = 6 - availableSpaces();
  document["full"] = availableSpaces() == 0;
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
    const char *requestId = nullptr,
    uint16_t acceptedVehicles = 0) {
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
  if (acceptedVehicles > 0) {
    document["accepted_vehicles"] = acceptedVehicles;
  }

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
    const char *requestId = nullptr,
    uint16_t acceptedVehicles = 0) {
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
    publishEvent(eventType, -1, requestId, acceptedVehicles);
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
  publishEvent(eventType, -1, requestId, acceptedVehicles);
  publishState();
}

void requestBarrierOpen(
    const char *eventType,
    const char *requestId = nullptr,
    uint16_t vehicleCount = 1) {
  if (vehicleCount == 0 || vehicleCount > MAX_VEHICLES_PER_REQUEST) {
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
    if (vehicleCount > UINT16_MAX - pendingVehicleCount) {
      publishEvent("entry_denied_queue_limit", -1, requestId);
      publishState();
      Serial.println("Entry denied: pending vehicle queue is full");
      return;
    }
    pendingVehicleCount += vehicleCount;
    const char *queuedEventType =
        strcmp(eventType, "remote_gate_open") == 0
            ? "remote_gate_open"
            : "authorized_entry_queued";
    publishEvent(queuedEventType, -1, requestId, vehicleCount);
    publishState();
    lcdNeedsUpdate = true;
    Serial.print("Authorized vehicles queued: ");
    Serial.print(vehicleCount);
    Serial.print("; pending windows: ");
    Serial.println(pendingVehicleCount);
    return;
  }

  pendingVehicleCount = vehicleCount - 1;
  Serial.print("Authorized request accepted: ");
  Serial.print(vehicleCount);
  Serial.println(" vehicle(s); opening one 4-second window per vehicle");
  setBarrier(true, eventType, requestId, vehicleCount);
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
  if (strcmp(action, "gate_close") == 0) {
    setBarrier(false, "remote_gate_close", requestId);
    return;
  }
  if (strcmp(action, "gate_open") == 0) {
    bool authorized = document["authorized"] | false;
    if (authorized) {
      uint16_t vehicleCount = 1;
      JsonVariantConst vehicleValue = document["vehicles"];
      if (!vehicleValue.isNull()) {
        if (!vehicleValue.is<int>()) {
          publishEvent("entry_denied_invalid_vehicle_count", -1, requestId);
          publishState();
          Serial.println("Invalid MQTT gate command: vehicles must be an integer");
          return;
        }
        int requestedVehicles = vehicleValue.as<int>();
        if (requestedVehicles < 1 || requestedVehicles > MAX_VEHICLES_PER_REQUEST) {
          publishEvent("entry_denied_invalid_vehicle_count", -1, requestId);
          publishState();
          Serial.println("Invalid MQTT gate command: vehicles must be between 1 and 6");
          return;
        }
        vehicleCount = static_cast<uint16_t>(requestedVehicles);
      }
      requestBarrierOpen("remote_gate_open", requestId, vehicleCount);
    } else {
      publishEvent("entry_denied_unauthorized", -1, requestId);
      publishState();
      Serial.println("Entry denied: unauthorized gate-open request");
    }
    return;
  }
  if (strcmp(action, "set_slot") == 0) {
    int slot = document["slot"] | 0;
    if (slot < 1 || slot > 6 || !document["occupied"].is<bool>()) {
      Serial.println("Invalid set_slot command");
      return;
    }
    bool occupied = document["occupied"].as<bool>();
    bool changed = slotOccupied[slot - 1] != occupied;
    slotOccupied[slot - 1] = occupied;
    setSlotLED(slot - 1);
    lcdNeedsUpdate = true;
    if (changed) {
      publishOccupancyChange(slot - 1);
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

void setup() {
  Serial.begin(115200);

  for (uint8_t i = 0; i < 6; i++) {
    pinMode(SLOT_BUTTON_PINS[i], i >= 4 ? INPUT : INPUT_PULLUP);
    pinMode(GREEN_LED_PINS[i], OUTPUT);
    pinMode(RED_LED_PINS[i], OUTPUT);
    slotOccupied[i] = false;
    slotLastReading[i] = digitalRead(SLOT_BUTTON_PINS[i]);
    slotDebounceUntil[i] = 0;
    setSlotLED(i);
  }
  pinMode(AUTH_BUTTON_PIN, INPUT);
  authLastReading = digitalRead(AUTH_BUTTON_PIN);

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

  for (uint8_t i = 0; i < 6; i++) {
    bool reading = digitalRead(SLOT_BUTTON_PINS[i]);
    if (reading != slotLastReading[i] && now >= slotDebounceUntil[i]) {
      slotDebounceUntil[i] = now + 50;
      slotLastReading[i] = reading;
      if (reading == LOW) {
        slotOccupied[i] = !slotOccupied[i];
        setSlotLED(i);
        lcdNeedsUpdate = true;
        publishOccupancyChange(i);
      }
    }
  }

  bool authReading = digitalRead(AUTH_BUTTON_PIN);
  if (authReading != authLastReading && now >= authDebounceUntil) {
    authDebounceUntil = now + 50;
    authLastReading = authReading;
    if (authReading == LOW) {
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
  }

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
