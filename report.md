# Project 5: Smart Parking Lot Digital Twin

## 1. Introduction

This project implements a smart-city parking lot digital twin. A simulated ESP32 parking lot (`sketch.ino` + `diagram.json`) monitors six parking spaces with `HC-SR04` ultrasonic sensors, authenticates vehicles at the entrance with an `MFRC522` RFID reader, and controls an SG90 servo barrier and 16×2 I2C LCD. A Python backend (`mqtt_bridge.py`, `twin_engine.py`, `dashboard_server.py`) mirrors live lot state over MQTT, recommends the nearest free space, forecasts hourly occupancy, runs what-if scenarios, and serves a live web dashboard.

## 2. Literature Review (Digital Twins in Smart Cities)

An urban digital twin links physical or simulated assets to a live model used for monitoring and decision-making (Batty, 2018; Dembski et al., 2020). Kritzinger et al. (2018) distinguish a static digital model from a one-way digital shadow and a bidirectional digital twin, while Fuller et al. (2020) highlight integration and security challenges. This project is a small-scale bidirectional digital twin: sensor and RFID changes flow from the ESP32 to the Python twin, and gate/slot commands flow back to the ESP32. Its 3-hour moving-average forecast is an interpretable baseline rather than a long-range demand model.

## 3. Digital Twin Architecture

| Layer | Implementation |
|---|---|
| Physical | Wokwi ESP32 DevKit v1, 6× `HC-SR04` ultrasonic sensors (`us1`–`us6`), `MFRC522` RFID reader (`rfid1`), 2× `74HC595` shift registers (`sr1`–`sr2`) + 12 slot LEDs, 16×2 I2C LCD (`lcd1`), SG90 servo (`servo1`). |
| Edge | `sketch.ino` polls ultrasonic sensors, validates RFID UIDs, updates LEDs/LCD, enforces 4-second gate windows, and maintains Wi-Fi/MQTT. |
| Communication | ESP32 connects via `Wokwi-GUEST` to `broker.hivemq.com:1883` using prefix `smartparking/wokwi/lot6-2c91a7` (`/state`, `/events`, `/commands`). |
| Model | `ParkingTwinEngine` maintains a 2×3 lot map, occupancy metrics, UTC event log (`parking_events.jsonl`), hourly moving-average forecast, and what-if simulation. |
| Application | FastAPI serves the web dashboard (`web/index.html`, `web/dashboard.js`, `web/dashboard.css`) and REST endpoints. |

State is published with `retain=true` (every 1s when the gate is open, 15s when closed), and `device_is_online` requires a fresh non-retained message within 45 seconds. All communication uses an unauthenticated public broker for simulation only—never connect real barrier hardware.

## 4. Hardware Design

Wokwi simulation: [https://wokwi.com/projects/482705349473974273](https://wokwi.com/projects/482705349473974273) (`diagram.json`).

Because the 30-pin ESP32 exposes 23 usable GPIOs (excluding `TX0`/`RX0` for Serial), two `74HC595` shift registers drive all 12 LEDs using 3 GPIOs, and ultrasonic `TRIG` pins are paired on 3 non-strapping GPIOs. Input-only pins (`34`, `35`, `36/VP`, `39/VN`) are used strictly for `ECHO`, and boot-strapping pins (`0`, `2`, `12`, `15`) are left unused.

- **6× `HC-SR04` (`us1`–`us6`)**: Powered by `VIN` (5 V). Pulses `TRIG` for `10 µs` and reads `ECHO` with a `15 ms` timeout (`cm = duration_us * 0.0343 / 2`; timeout = `999 cm`). Polled round-robin every `60 ms`; `< 20 cm` across `2` consecutive samples marks a slot occupied.
- **`MFRC522` RFID (`rfid1`)**: Powered by `3.3V` on VSPI (`SCK=18`, `MISO=19`, `MOSI=23`, `SDA=5`, `RST=4`). Validates 4-byte UIDs (`01:02:03:04` Blue Card, `11:22:33:44` Green Card) with a `2000 ms` scan cooldown.
- **2× `74HC595` (`sr1`, `sr2`) + 12 LEDs**: Powered by `3.3V` (`DS=13`, `SHCP=16`, `STCP=17`, `sr1:Q7S → sr2:DS`). `sr1:Q0–Q5` drive green `FREE` LEDs and `sr2:Q0–Q5` drive red `OCCUPIED` LEDs via `220 Ω` resistors.
- **Servo (`servo1`) & LCD (`lcd1`)**: Powered by `VIN` (5 V). Servo on `D27` (`0°` closed, `90°` open); 16×2 I2C LCD (`0x27`) on `SDA=21`, `SCL=22`.

| Component | Signal | ESP32 Pin | Notes |
|---|---|---|---|
| `us1`–`us2` (`S1`–`S2`) | `TRIG` / `ECHO` | `D25` / `VP (36)`, `VN (39)` | Shared `TRIG`; input-only `ECHO` |
| `us3`–`us4` (`S3`–`S4`) | `TRIG` / `ECHO` | `D26` / `D34`, `D35` | Shared `TRIG`; input-only `ECHO` |
| `us5`–`us6` (`S5`–`S6`) | `TRIG` / `ECHO` | `D14` / `D32`, `D33` | Shared `TRIG`; standard `ECHO` |
| `rfid1` (`MFRC522`) | `SCK` / `MISO` / `MOSI` / `SDA` / `RST` | `D18` / `D19` / `D23` / `D5` / `D4` | VSPI (`3.3V`) |
| `sr1` + `sr2` (`74HC595`) | `DS` / `SHCP` / `STCP` | `D13` / `RX2 (16)` / `TX2 (17)` | 12 LEDs (`Q0–Q5` each) |
| `servo1` / `lcd1` | `PWM` / `SDA`, `SCL` | `D27` / `D21`, `D22` | Servo + I2C LCD (`0x27`) |
| Strapping pins | `D0`, `D2`, `D12`, `D15` | **Unused** | Clean ESP32 boot |

## 5. Modelling

Slots `S1`–`S3` (row 1) and `S4`–`S6` (row 2) form a 2×3 grid with entrance `(1, -1)`. Nearest-free-slot guidance uses Manhattan distance with deterministic row/column tie-breaking. Occupancy rate is `occupied / operational_capacity`. Hourly samples are aggregated in memory by UTC hour to compute a 3-hour moving-average forecast. What-if simulation evaluates incoming vehicle batches and out-of-service slots on a copy of the snapshot without changing live state.

## 6. Firmware & Backend

- [`sketch.ino`](./sketch.ino) — ESP32 firmware (ultrasonic polling, RFID, shift-register LEDs, LCD, servo, MQTT).
- [`diagram.json`](./diagram.json) & [`libraries.txt`](./libraries.txt) — Wokwi hardware circuit and Arduino libraries.
- [`mqtt_bridge.py`](./mqtt_bridge.py) — MQTT client, payload validation, and JSONL event logger.
- [`twin_engine.py`](./twin_engine.py) — Spatial map, gate policy, forecast, and what-if model.
- [`dashboard_server.py`](./dashboard_server.py) & [`web/`](./web/index.html) — FastAPI server and browser UI.

**Firmware Slot & Gate Logic:** Each slot uses `SlotState` (`occupied`, `sensorOccupied`, `candidate`, `manualOverride`, `stableCount`). Dashboard `set_slot` commands set `manualOverride` so sensor polling will not overwrite a manual toggle until the physical ultrasonic state changes.

### Remote Operations — Gate controls

- **UI**: Lets the user admit `1` to `min(6, available)` authorized cars or close the barrier. Controls disable when MQTT/ESP32 is offline or stale, and opening disables when full. Live status shows the ESP32-driven 4-second countdown, `pending_vehicles`, and free-slot chips (suggestions only).
- **FastAPI (`POST /api/commands/gate`)**: Rejects unauthorized opens (`403`) and full/over-capacity opens (`409`), always allows `close`, publishes the command with a `request_id`, and returns `503` if MQTT is down, the device is offline, or no matching `request_id` confirmation arrives within 6 seconds.
- **ESP32**: Validates `1–6` and `<= availableSpaces()`. Opens the servo for 4 seconds on the first car and queues extras in `pending_vehicles` (incoming valid opens while already open append to `pending_vehicles` without resetting the active 4-second window). Advances every 4 seconds while slots remain, or closes immediately and clears `pending_vehicles` if the lot becomes full.

Run locally with `./run.sh` (or `python3 dashboard_server.py`), start the [Wokwi simulation](https://wokwi.com/projects/482705349473974273), and open `http://127.0.0.1:8000`.

## 7. Verification Results

| Check | Result |
|---|---|
| `diagram.json` & pin map | Valid JSON; zero pin conflicts; boot-strapping pins (`D0, D2, D12, D15`) unused. |
| Python & JS syntax | `py_compile` (`dashboard_server.py`, `mqtt_bridge.py`) and `node --check web/dashboard.js` passed. |
| FastAPI gate/slot endpoints | `TestClient` verified `403` (unauthorized), `409` (full/over-capacity), `503` (offline/no ack), and `200` with `request_id` ack. |
| Wokwi runtime | Not compiled locally (`arduino-cli`/`wokwi-cli` not installed); verify live in Wokwi. |

## 8. Conclusion

This prototype connects a Wokwi ESP32 parking lot (`HC-SR04` sensors, `MFRC522` RFID, `74HC595` LEDs, servo, LCD) to a Python digital twin and web dashboard over MQTT. It is intended for coursework demonstration and would require calibrated hardware, authenticated MQTT, and persistent storage for production deployment.

## 9. References

1. Batty, M. (2018). “Digital twins.” *Environment and Planning B: Urban Analytics and City Science*, 45(5), 817–820.
2. Dembski, F., Wössner, U., Letzgus, M., Ruddat, M., & Yamu, C. (2020). “Urban Digital Twins for Smart Cities and Citizens: The Case Study of Herrenberg, Germany.” *Sustainability*, 12(6), 2307.
3. Fuller, A., Fan, Z., Day, C., & Barlow, C. (2020). “Digital Twin: Enabling Technologies, Challenges and Open Research.” *IEEE Access*, 8, 108952–108971.
4. Kritzinger, W., Karner, M., Traar, G., Henjes, J., & Sihn, W. (2018). “Digital Twin in manufacturing: A categorical literature review and classification.” *IFAC-PapersOnLine*, 51(11), 1016–1022.
5. OASIS. (2014). *MQTT Version 3.1.1*.
6. Wokwi. *ESP32 WiFi Networking*. https://docs.wokwi.com/guides/esp32-wifi
