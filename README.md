# Smart Parking System Digital Twin

A Wokwi ESP32 parking-lot simulation connected over MQTT to a Python digital twin and a local web dashboard. The lot has six simulated parking spaces, a barrier, LEDs, and an LCD. The dashboard shows occupancy, events, forecasts, and what-if scenarios.

> **Simulation only:** The ESP32 connects to the unauthenticated public HiveMQ MQTT broker over unencrypted MQTT. Do not use this project or its broker configuration to control real equipment.

## What is in this project?

- `sketch.ino` — ESP32 firmware for the simulated sensors, indicators, LCD, servo, and MQTT messages.
- `diagram.json` — Wokwi circuit diagram.
- `libraries.txt` — Arduino libraries used by the firmware.
- `mqtt_bridge.py` — MQTT client and event log.
- `twin_engine.py` — Parking-lot model, metrics, forecast, and what-if simulation.
- `dashboard_server.py` and `web/` — FastAPI server and browser dashboard.
- `report.md` — Project design, implementation details, and evaluation notes.

The six blue buttons toggle the occupancy of slots S1–S6. The yellow button simulates an authorized vehicle. These buttons stand in for parking sensors and RFID; they are not real sensors or an access-control system.

## Requirements

- Python 3.10 or later
- Internet access for the Wokwi simulation and public MQTT broker
- A browser
- A Wokwi account (to create and run the ESP32 simulation)

## Run it step by step

### 1. Start the ESP32 simulation in Wokwi

1. Sign in to [Wokwi](https://wokwi.com/) and create a new **ESP32** project.
2. In the new project, replace `sketch.ino` and `diagram.json` with the matching files from this repository.
3. Add the four libraries listed in this project's `libraries.txt` using Wokwi's Library Manager: `LiquidCrystal I2C`, `ESP32Servo`, `PubSubClient`, and `ArduinoJson`.
4. Start the simulation. Wait for the ESP32 to connect to Wi-Fi and MQTT.

The firmware uses Wokwi's `Wokwi-GUEST` network and publishes to `broker.hivemq.com`. The bridge and firmware must use the same MQTT topic prefix (`smartparking/wokwi/lot6-2c91a7`). If you change it, update `TOPIC_PREFIX` in `sketch.ino` and `DEFAULT_TOPIC_PREFIX` in `mqtt_bridge.py`.

### 2. Install and start the dashboard

On macOS or Linux, the included launcher creates the virtual environment, installs the dependencies, starts the dashboard and its MQTT bridge, waits for the dashboard to be ready, and opens it in your browser:

```bash
./run.sh
```

The launcher uses port 8000 when available, or selects the next free port through 8100. On another device connected to the same network, open `http://<computer-LAN-IP>:<port>` using the selected port printed in the terminal. If needed, allow Python through that computer's firewall for private/local networks. Do not configure router port forwarding.

The launcher binds to all network interfaces by default. To restrict it to this computer only, run `DASHBOARD_HOST=127.0.0.1 ./run.sh`. Directly running `python dashboard_server.py` also remains localhost-only by default.

To choose a specific port, for example `DASHBOARD_PORT=8001 ./run.sh`. The launcher prints and opens the local URL when the dashboard is ready.

**Network access is unauthenticated:** anyone who can reach the dashboard can use its control endpoints. Use only on a trusted local network and only with the Wokwi simulation; never expose it to the public internet or connect it to real equipment. Press **Ctrl+C** in the terminal to stop it.

To set it up manually, from the folder containing this repository run:

```bash
cd smart-parking-digital-twin
python3 -m venv .venv
```

Activate the virtual environment:

```bash
# macOS or Linux, from the project directory
source .venv/bin/activate

# Windows PowerShell, from the project directory (use instead of the command above)
.venv\Scripts\Activate.ps1
```

Then install dependencies and start the server:

```bash
python -m pip install -r requirements.txt
python dashboard_server.py
```

Leave the terminal running while you use the dashboard. The server starts the MQTT bridge automatically; the dashboard needs a fresh state from the running Wokwi simulation for live controls.

The Wokwi ESP32 simulation runs remotely and must still be started in your Wokwi project; `run.sh` starts the local dashboard and MQTT bridge but cannot launch that remote simulation.

### 3. Try the simulation

- Press a blue slot button in Wokwi to toggle that space between free and occupied. The dashboard and LCD should update.
- Press the yellow entry button to simulate an authorized entry. The barrier opens only when a space is available.
- Each authorized request gets a four-second opening window. Additional authorized arrivals while the barrier is open are queued and receive their own consecutive four-second window; the barrier closes immediately if the lot becomes full.
- In **Remote Operations**, choose the number of arriving cars (up to six and no more than the current free-space count) before admitting them. The panel shows the active gate window, queued cars, and currently free slots; free slots are suggestions, so update occupancy separately when a car parks.
- Use the dashboard's map, event list, forecast, and what-if controls to explore the model.
- Stop the Python server with **Ctrl+C** when finished. Deactivate the virtual environment with `deactivate`.

## Optional: run the MQTT bridge by itself

If you only need the bridge and its command-line controls, start it from this directory instead of starting `dashboard_server.py`:

```bash
python mqtt_bridge.py
```

In another terminal, for example:

```bash
python mqtt_bridge.py --command gate-open --authorized
python mqtt_bridge.py --command gate-open --authorized --vehicles 3
python mqtt_bridge.py --command gate-close
```

The three-vehicle example requires at least three free spaces. Do not run the standalone bridge at the same time as the dashboard server; the dashboard server already runs a bridge.

## Troubleshooting

- **Dashboard shows no fresh ESP32 state:** Make sure the Wokwi simulation is running, both sides use the same topic prefix, and the computer has internet access.
- **Connection is slow or keeps retrying:** Check the ESP32 Serial Monitor for separate WiFi and MQTT status messages, then check the dashboard terminal for broker connection/subscription errors. Wokwi and the public HiveMQ broker require internet access and may be temporarily unavailable; the firmware and bridge retry automatically.
- **Wokwi reports missing libraries:** Add each entry from `libraries.txt` through Wokwi's Library Manager, then restart the simulation.
- **The dashboard server will not start:** Confirm the virtual environment is active and rerun `python -m pip install -r requirements.txt`.

For architecture, API details, and the project's evaluation notes, see [`report.md`](report.md).
