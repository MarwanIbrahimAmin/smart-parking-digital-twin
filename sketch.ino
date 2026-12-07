#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESP32Servo.h>
#include <LiquidCrystal_I2C.h>
#include <PubSubClient.h>
#include <WiFi.h>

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

static bool slotOccupied[6];
static bool slotLastReading[6];
static bool authLastReading = true;
static unsigned long slotDebounceUntil[6];
static unsigned long authDebounceUntil = 0;
static unsigned long nextWiFiAttemptAt = 0;
static unsigned long wifiConnectStartedAt = 0;
static unsigned long nextMqttAttemptAt = 0;
static unsigned long barrierCloseAt = 0;
static unsigned long lastStatePublishAt = 0;
static bool wifiConnectInProgress = false;
static bool barrierOpen = false;
static bool lcdNeedsUpdate = true;
static char stateTopic[96];
static char eventTopic[96];
static char commandTopic[96];

WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);
Servo barrierServo;
LiquidCrystal_I2C lcd(0x27, 16, 2);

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
  if (available == 0) {
    lcd.print("LOT FULL");
  } else {
    lcd.print("Spaces: ");
    lcd.print(available);
  }
}

void publishState() {
  if (!mqttClient.connected()) return;

  StaticJsonDocument<256> document;
  JsonArray slots = document["slots"].to<JsonArray>();
  for (uint8_t i = 0; i < 6; i++) {
    slots.add(slotOccupied[i]);
  }
  document["available"] = availableSpaces();
  document["occupied_count"] = 6 - availableSpaces();
  document["full"] = availableSpaces() == 0;
  document["barrier"] = barrierOpen ? "open" : "closed";
  document["device_ms"] = millis();

  char payload[256];
  size_t length = serializeJson(document, payload, sizeof(payload));
  if (length == 0 || !mqttClient.publish(stateTopic, payload, true)) {
    Serial.println("MQTT state publish failed");
  }
}

void publishEvent(const char *type, int slot = -1, const char *requestId = nullptr) {
  if (!mqttClient.connected()) return;

  StaticJsonDocument<192> document;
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

  char payload[192];
  size_t length = serializeJson(document, payload, sizeof(payload));
  if (length == 0 || !mqttClient.publish(eventTopic, payload)) {
    Serial.println("MQTT event publish failed");
  }
}

void setBarrier(bool open, const char *eventType, const char *requestId = nullptr) {
  if (open && availableSpaces() == 0) {
    open = false;
    eventType = "entry_denied_full";
  }
  if (barrierOpen == open) {
    // Reassert the physical position even when the reported state already matches.
    barrierServo.write(open ? 90 : 0);
    publishEvent(eventType, -1, requestId);
    publishState();
    return;
  }

  barrierOpen = open;
  barrierServo.write(open ? 90 : 0);
  if (open) {
    barrierCloseAt = millis() + 3000;
  } else {
    barrierCloseAt = 0;
  }
  publishEvent(eventType, -1, requestId);
  publishState();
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
    if (authorized && availableSpaces() > 0) {
      setBarrier(true, "remote_gate_open", requestId);
    } else {
      publishEvent(
          availableSpaces() == 0 ? "entry_denied_full" : "entry_denied_unauthorized",
          -1,
          requestId);
      publishState();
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
  if (WiFi.status() == WL_CONNECTED) {
    if (wifiConnectInProgress) {
      wifiConnectInProgress = false;
      Serial.print("WiFi connected, IP: ");
      Serial.println(WiFi.localIP());
    }
    return;
  }
  if (wifiConnectInProgress) {
    if (millis() - wifiConnectStartedAt < WIFI_CONNECT_TIMEOUT_MS) return;
    Serial.print("WiFi connection timed out, status=");
    Serial.println(WiFi.status());
    WiFi.disconnect();
    wifiConnectInProgress = false;
    nextWiFiAttemptAt = millis() + 5000;
    return;
  }
  if (millis() < nextWiFiAttemptAt) return;
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD, 6);
  wifiConnectStartedAt = millis();
  wifiConnectInProgress = true;
  Serial.println("Starting WiFi connection to Wokwi-GUEST");
}

void connectMqtt() {
  if (WiFi.status() != WL_CONNECTED || mqttClient.connected()) return;
  if (millis() < nextMqttAttemptAt) return;
  nextMqttAttemptAt = millis() + 5000;

  String clientId = "parking-lot-";
  clientId += String((uint32_t)(ESP.getEfuseMac() & 0xFFFFFFFF), HEX);
  if (mqttClient.connect(clientId.c_str())) {
    mqttClient.subscribe(commandTopic);
    publishState();
    lastStatePublishAt = millis();
    Serial.print("MQTT connected; commands: ");
    Serial.println(commandTopic);
  } else {
    Serial.print("MQTT connection failed, state=");
    Serial.println(mqttClient.state());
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

  connectWiFi();
  connectMqtt();
}

void loop() {
  unsigned long now = millis();

  if (WiFi.status() != WL_CONNECTED) connectWiFi();
  if (!mqttClient.connected()) connectMqtt();
  mqttClient.loop();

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
        setBarrier(true, "barrier_open");
        lcd.setCursor(0, 1);
        lcd.print("Entry Authorized");
      } else {
        publishEvent("entry_denied_full");
        lcd.setCursor(0, 1);
        lcd.print("LOT FULL-STOP    ");
      }
    }
  }

  if (barrierOpen && barrierCloseAt != 0 && now >= barrierCloseAt) {
    setBarrier(false, "barrier_closed");
  }
  if (lcdNeedsUpdate) {
    updateLCD();
    lcdNeedsUpdate = false;
  }
  if (now - lastStatePublishAt >= STATE_INTERVAL_MS) {
    publishState();
    lastStatePublishAt = now;
  }

  delay(10);
}
