# Project 5: Smart Parking Lot Digital Twin

## 1. Introduction

This project demonstrates a small smart-city parking service as a digital twin. An ESP32 simulation represents a six-space lot, publishes occupancy and gate events, and receives remote commands. A Python model mirrors the lot state, recommends a nearby free space, calculates occupancy, forecasts hourly demand, and evaluates what-if scenarios. A web dashboard presents the live model and its controls.

The demonstrator is designed for Wokwi and classroom evaluation. Its six slot buttons are independent simulated occupancy inputs; they do not represent calibrated vehicle-detection sensors. The entrance button represents an authorized vehicle because an interactive RFID reader is not used in this simulation.

## 2. Literature Review (focused on Digital Twins in Smart Cities)

An urban digital twin connects observations of a real or simulated urban asset to a model that can be inspected and used to evaluate decisions. The value comes from the maintained relationship between the asset, its data, its model, and the applications that use the model—not from visualization alone. Batty discusses the role and scale of digital twins in urban analytics, while Dembski and colleagues describe an urban twin for Herrenberg that combines built-environment, street-network, mobility, environmental, and citizen-generated data for visualization and collaborative planning.

The smart-parking lot in this project applies the same general idea at a much smaller scale. The physical layer is simulated hardware; MQTT transports changes and commands; the Python engine maintains a spatial and operational model; and the dashboard supports monitoring and scenario evaluation. This is a lot-level teaching prototype rather than a city-wide twin: it does not integrate municipal GIS, traffic networks, payment systems, or real sensor calibration.

Kritzinger and colleagues provide a useful taxonomy for distinguishing a digital model from a data-connected digital shadow and a bidirectional digital twin. Fuller and colleagues review enabling technologies and open challenges, including integration and security. This project has bidirectional communication because commands can return to the ESP32, but the fidelity of its model is limited by the button-based inputs and short simulation history. Its moving-average forecast is an interpretable baseline, not a validated long-range demand model.

## 3. Digital Twin Architecture (Physical, Edge, Communication, Model, Application layers)

| Layer | Project implementation |
|---|---|
| Physical | Wokwi ESP32, six independently controlled slot buttons, green/red slot LEDs, a 16×2 I2C LCD, a servo barrier, and an authorized-entry button. |
| Edge | ESP32 firmware samples and toggles slot states, updates LEDs and LCD, enforces local gate rules, reconnects to Wi-Fi/MQTT, and publishes JSON state and event messages. |
| Communication | The ESP32 connects to Wokwi's open `Wokwi-GUEST` network and publishes through MQTT to `broker.hivemq.com:1883`. The Python bridge subscribes to state and event topics and publishes remote commands. |
| Model | `ParkingTwinEngine` maintains a 2×3 coordinate map, occupancy and availability metrics, timestamped events, a moving-average forecast, nearest-space guidance, and isolated what-if simulations. |
| Application | FastAPI provides JSON endpoints and serves a responsive HTML/CSS/JavaScript dashboard with a floor map, event list, forecast chart, gate controls, slot controls, and scenario inputs. |

The topic prefix is `smartparking/wokwi/lot6-2c91a7`; the three topics append `/state`, `/events`, and `/commands`. State is published as a retained MQTT message so a newly connected bridge can load the latest snapshot. State and event messages include pending vehicle windows and the active window's seconds remaining. State is refreshed every second while the gate is open so the dashboard countdown and queue remain live. Events include a device uptime value; the bridge timestamps receipt in UTC and appends events to `parking_events.jsonl`. The dashboard distinguishes a fresh ESP32 state from broker connectivity. Gate commands include a unique request ID, which updated firmware echoes in the resulting event; the bridge also accepts matching legacy gate events from older sketches. An authorized request received while the barrier is open is acknowledged immediately and queued for its own four-second window. Close commands are always sent so the ESP32 reasserts the servo's closed angle even if telemetry already reports closed. The dashboard reports success only when the matching device event confirms the requested barrier state and accepted batch size; denial events and missing acknowledgments are shown as errors.

The public broker is unauthenticated and uses unencrypted MQTT. The dashboard API binds to `127.0.0.1` by default, but the broker and topic are still public. This arrangement is for simulation only and must not be used to control a real barrier.

## 4. Hardware Design

The Wokwi diagram uses an ESP32 DevKit board. Six pushbuttons provide independent, easy-to-test slot states: each press toggles that slot between free and occupied. A separate button simulates an authorized vehicle. Paired LEDs use green for free and red for occupied. The I2C LCD shows available capacity, and an SG90-style servo represents the entrance barrier.

| Function | ESP32 pin or connection |
|---|---|
| Slot buttons S1–S4 | GPIO33, GPIO32, GPIO25, GPIO26 |
| Slot buttons S5–S6 | GPIO36, GPIO39; external 10 kΩ pull-ups are used because these pins are input-only |
| Authorized-entry button | GPIO35 with an external 10 kΩ pull-up |
| Green LEDs S1–S6 | GPIO2, GPIO5, GPIO13, GPIO15, GPIO17, GPIO27 |
| Red LEDs S1–S6 | GPIO4, GPIO12, GPIO14, GPIO16, GPIO19, GPIO23 |
| Servo PWM | GPIO18 |
| LCD I2C | SDA GPIO21, SCL GPIO22, address `0x27` |

The button inputs replace distance sensors so all six occupancy states can be changed independently during a simulation. The entry button replaces RFID authorization. These are explicit simulator substitutions, not claims about the sensing accuracy or security of a deployed parking system. The diagram includes current-limiting resistors for the LEDs and external pull-ups for the ESP32 input-only button pins.

## 5. Modelling

The lot is a 2-row by 3-column grid. Slots S1–S3 are on row 1 and S4–S6 are on row 2. The entrance is represented by grid coordinate `(1, -1)`. Nearest-space guidance uses Manhattan grid distance from the entrance and a deterministic row/column tie-break. Out-of-service spaces are excluded from available capacity.

Occupancy rate is the number of occupied operational spaces divided by operational capacity. The gate policy returns `open` only when an entry is authorized and at least one operational space is available; it returns `close` for a full lot or an unauthorized entry. The ESP32 independently enforces this policy. Each authorized arrival receives a four-second window; arrivals queued during an open window are served consecutively without closing between windows. The queue is discarded and the barrier closes immediately if the lot becomes full.

The forecast aggregates received state samples by UTC hour. It produces historical one-step moving-average predictions alongside actual hourly averages, then recursively extends the recent moving average into future hours. The default window is three hours. Until hourly history exists, the current occupancy is used as the forecast baseline. Hourly samples are in memory and reset when the Python process restarts; the event log is persisted separately.

What-if simulation starts from the current model snapshot, optionally blocks free slots, and applies an authorized or unauthorized batch of incoming vehicles. It reports assignments, admitted and denied vehicles, resulting occupancy, availability, map, and gate decision without mutating live state. Marking an already occupied space out of service is rejected so the scenario does not silently remove a vehicle.

## 6. Codes (including ESP32 firmware and Python twin engine)

The implementation is split into the following files:

- [ESP32 firmware](./sketch.ino) manages Wi-Fi, MQTT state/events/commands, slot LEDs, LCD output, and barrier behavior.
- [Wokwi diagram](./diagram.json) defines the ESP32, six slot inputs, entrance input, indicators, LCD, servo, and wiring.
- [Wokwi libraries](./libraries.txt) lists the Arduino libraries used by the firmware.
- [MQTT bridge](./mqtt_bridge.py) validates incoming messages, updates the Python twin, logs events, and provides a command-line publisher.
- [Twin engine](./twin_engine.py) implements the map, metrics, gate decision, forecasting, and scenario simulation.
- [Dashboard API](./dashboard_server.py) serves the web application and exposes state, event, forecast, command, and what-if endpoints.
- [Dashboard HTML](./web/index.html), [CSS](./web/dashboard.css), and [JavaScript](./web/dashboard.js) implement the responsive visualisation.
- [Python dependencies](./requirements.txt) declare the MQTT, FastAPI, and Uvicorn packages.

The firmware gate rule for an MQTT entry command is:

```cpp
if (authorized && availableSpaces() > 0) {
  requestBarrierOpen("remote_gate_open", requestId, vehicles);
} else {
  publishEvent(availableSpaces() == 0 ? "entry_denied_full" : "entry_denied_unauthorized");
}
```

An authorized MQTT gate request may specify `vehicles` from 1 to 6; omitted counts default to one for backward compatibility. The API and firmware reject a batch larger than the currently available space count. The first vehicle opens the servo for a four-second window, and each additional vehicle adds a queued window. At each window's end, the firmware starts the next four-second window if requests remain and spaces are still available; otherwise it closes the servo. Queue counts are published as `pending_vehicles`, shown on the LCD and Remote Operations panel, and reported in Serial Monitor messages.

The Python engine makes the corresponding decision:

```python
def decide_barrier(self, authorized_entry: bool) -> dict[str, str]:
    if self.full:
        return {"command": "close", "reason": "lot_full"}
    if not authorized_entry:
        return {"command": "close", "reason": "entry_not_authorized"}
    return {"command": "open", "reason": "authorized_entry_with_space"}
```

The dashboard API exposes `GET /api/state`, `GET /api/events`, and `GET /api/forecast`; `POST /api/what-if`; and `POST /api/commands/gate` and `/api/commands/slot`. Remote Operations displays the active countdown, queued vehicle count, and currently free slots; free slots are suggestions, not reservations. An authorized open command may represent one to six vehicles, but cannot exceed current availability. Gate controls are disabled when no fresh ESP32 state has arrived, and the API also rejects such commands. When the device is online, controls wait for the ESP32's matching event and show an explicit no-acknowledgment message if it runs older firmware or fails to confirm the requested batch size. The barrier summary is derived from the latest reported device state rather than a fixed unauthorized-entry decision. The hourly chart marks actual hourly samples, including a single initial sample.

### Remote Operations — Gate controls

The Gate controls panel provides remote entry management for the dashboard. It is not a reservation system: free-slot chips show the latest ESP32 availability as a suggestion, and the firmware performs the final safety checks before changing the servo position.

1. **Device availability and command state.** The dashboard polls `/api/state`. An open or close button is enabled only while the MQTT bridge is available, the ESP32 has sent a non-retained state within the 45-second freshness window, and no gate command is currently waiting. The open button and vehicle-count input are additionally disabled when the lot is full. The input is limited to 1–6 cars and dynamically capped by the latest available-space count.

2. **Request construction and browser validation.** Clicking **Admit authorized cars** sends `{"action":"open","authorized":true,"vehicles":N}` to `POST /api/commands/gate`; clicking **Close barrier** sends `{"action":"close"}`. The browser validates that `N` is an integer from 1 through the smaller of 6 and the current available-space count before sending the HTTP request.

3. **Server-side authorization and capacity checks.** The FastAPI endpoint independently rejects an open request with `authorized=false` as HTTP 403. It also requires MQTT connectivity and a fresh ESP32 state, rejects a lot-full or unauthorized model decision as HTTP 409, and rejects a batch larger than the twin's current availability. The close action has no authorization or capacity requirement; the server always publishes it because the firmware reasserts the physical servo closed position even if telemetry already reports the barrier as closed.

4. **MQTT command delivery.** The server adds a unique request ID and publishes a QoS-1 JSON command to the `/commands` topic. It then waits up to six seconds for an ESP32 event containing that exact request ID, or for a matching legacy event from older firmware that has no request ID. The result is successful only when the event matches the requested barrier state and, for an open request, confirms the same accepted batch size.

5. **ESP32 gate logic and timing.** The firmware first verifies that the vehicle count is an integer from 1–6 and that it does not exceed the actual free-space count. On an accepted closed-barrier request, it opens the servo and starts a four-second window for the first vehicle; remaining vehicles are stored in `pending_vehicles`, which is the number of additional gate windows still queued. At the end of each window, the firmware starts the next window if one remains and the lot is not full; otherwise it closes the barrier. If a remote request arrives while the barrier is already open, it is acknowledged and added to the existing queue rather than reopening or cutting the active window short.

6. **Displayed live status.** The panel shows whether a vehicle window is active and how many seconds remain, the number of queued additional windows, and a chip for every currently free slot. The active countdown and queue are included in ESP32 state messages, and the firmware publishes state every second while the barrier is open. This makes the dashboard status reflect the edge device rather than a locally simulated timer.

7. **Feedback and failure modes.** After the command response, the dashboard distinguishes successful acceptance, denial, older firmware or missing acknowledgement, and a device that goes offline. A published command is considered fully successful only after the matching ESP32 event confirms the barrier state and batch size; a broker publish timeout or lost MQTT connection produces an HTTP 503. The lot closes immediately if a slot-occupancy change fills the last available space, and the queued windows are cleared.

The public MQTT broker used by this prototype is unauthenticated and the dashboard's HTTP API is local, so these controls demonstrate a gate workflow but must not be connected to real barrier hardware. A real deployment would require authenticated MQTT or a secure gateway, role-based authorization, sensor validation, audit logging, fail-safe control, and physical interlocks.

Start the local application with:

```text
python3 -m pip install -r requirements.txt
python3 dashboard_server.py
```

Then start the Wokwi simulation and open `http://127.0.0.1:8000`. The standalone MQTT bridge can instead be run with `python3 mqtt_bridge.py`. Remote commands can be published with `python3 mqtt_bridge.py --command gate-open --authorized` or `python3 mqtt_bridge.py --command gate-close`.

## 7. Demo Results (live occupancy map, automatic gate closing when full, forecast vs. actual chart)

The following checks were performed in the development environment:

| Check | Result |
|---|---|
| Dashboard browser smoke test | The page rendered a broker snapshot with S4 occupied, 5 of 6 spaces available, and S2 recommended at one grid step from the entrance. |
| Browser what-if interaction | Starting from one occupied space, three authorized arrivals were admitted in the scenario map; two spaces remained available, occupancy was 67%, and the simulated barrier ended closed. Live occupancy was unchanged. |
| API gate safeguards | An open request without authorization returned HTTP 403. An authorized open request against a full six-space model returned HTTP 409. |
| Forecast back-test | With sampled hourly occupancy of 2 followed by 4, the second hour's one-step forecast was 2 and its actual was 4. The forecast endpoint also returned future forecast points with actual values unset. |
| Firmware and diagram checks | Diagram JSON parsed successfully and pin/topic/library consistency checks passed. Python and dashboard JavaScript syntax checks passed. |

The code closes the barrier when occupancy reaches full and denies entry when no space remains. That behavior is implemented in the firmware and covered by model/API checks, but a full Wokwi firmware simulation and Arduino compilation were not run in this environment because Arduino CLI and PlatformIO were unavailable. The observed dashboard state is a broker-delivered snapshot; it is not evidence of a complete hardware simulation run. Forecast quality also requires more real hourly samples than the smoke test provides.

## 8. Conclusion

This prototype connects a simulated ESP32 parking lot to a Python twin and a browser dashboard. It demonstrates bidirectional MQTT, a small spatial model, occupancy and gate rules, an interpretable hourly baseline forecast, event logging, and isolated demand/maintenance scenarios. The architecture can be extended with calibrated sensors, authenticated transport, persistent hourly storage, a validated forecast model, and a city GIS or traffic-network layer. The current public-broker/button-based simulation is suitable for coursework demonstration only, not operational parking control.

## 9. References

1. Batty, M. (2018). “Digital twins.” *Environment and Planning B: Urban Analytics and City Science*, 45(5), 817–820. https://doi.org/10.1177/2399808318796416
2. Dembski, F., Wössner, U., Letzgus, M., Ruddat, M., & Yamu, C. (2020). “Urban Digital Twins for Smart Cities and Citizens: The Case Study of Herrenberg, Germany.” *Sustainability*, 12(6), 2307. https://doi.org/10.3390/su12062307
3. Fuller, A., Fan, Z., Day, C., & Barlow, C. (2020). “Digital Twin: Enabling Technologies, Challenges and Open Research.” *IEEE Access*, 8, 108952–108971. https://doi.org/10.1109/ACCESS.2020.2998358
4. Kritzinger, W., Karner, M., Traar, G., Henjes, J., & Sihn, W. (2018). “Digital Twin in manufacturing: A categorical literature review and classification.” *IFAC-PapersOnLine*, 51(11), 1016–1022. https://doi.org/10.1016/j.ifacol.2018.08.474
5. OASIS. (2014). *MQTT Version 3.1.1*. OASIS Standard. https://docs.oasis-open.org/mqtt/mqtt/v3.1.1/os/mqtt-v3.1.1-os.html
6. Wokwi. *ESP32 WiFi Networking*. https://docs.wokwi.com/guides/esp32-wifi
