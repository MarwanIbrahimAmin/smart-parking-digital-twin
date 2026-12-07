const refreshIntervalMs = 1000;
const chartCanvas = document.querySelector("#forecastChart");
let latestSnapshot = null;
let latestForecast = null;
let dashboardApiAvailable = false;
let gateCommandInProgress = false;

async function requestJSON(path, options = {}) {
  const response = await fetch(path, {
    headers: { "Content-Type": "application/json" },
    ...options,
  });
  const responseText = await response.text();
  let payload;
  try {
    payload = responseText ? JSON.parse(responseText) : {};
  } catch {
    throw new Error(
      `Server returned a non-JSON response (HTTP ${response.status}): ${responseText.slice(0, 160)}`,
    );
  }
  if (!response.ok) {
    throw new Error(payload.detail || `Request failed (${response.status})`);
  }
  return payload;
}

function setConnectionStatus(online, message) {
  const indicator = document.querySelector(".connection");
  indicator.classList.toggle("is-online", online);
  indicator.classList.toggle("is-offline", !online);
  document.querySelector("#connectionLabel").textContent = message;
}

function renderMetrics(snapshot) {
  document.querySelector("#availableMetric").textContent = snapshot.available;
  document.querySelector("#capacityLabel").textContent = `of ${snapshot.capacity} operational spaces`;
  document.querySelector("#occupancyMetric").textContent =
    `${Math.round(snapshot.occupancy_rate * 100)}%`;

  const lotStatus = document.querySelector("#lotStatusMetric");
  lotStatus.textContent = snapshot.full ? "Full" : "Spaces available";
  lotStatus.style.color = snapshot.full ? "var(--red)" : "var(--green)";

  const barrier = document.querySelector("#barrierMetric");
  barrier.textContent = snapshot.barrier_state;
  barrier.style.color = snapshot.barrier_state === "open" ? "var(--green)" : "var(--ink)";
  const policy = snapshot.barrier_policy;
  document.querySelector("#barrierPolicy").textContent =
    snapshot.barrier_state === "open"
      ? `Device: open · ${snapshot.pending_vehicles ?? 0} queued · ${snapshot.window_seconds_remaining ?? 0}s left`
      : `Device: closed · ${policy.reason.replaceAll("_", " ")}`;
  renderGateStatus(snapshot);
  updateGateButtons();

  const observed = snapshot.last_observed_at
    ? new Date(snapshot.last_observed_at).toLocaleTimeString()
    : "not received";
  document.querySelector("#lastUpdated").textContent = `Last state received: ${observed}`;
}

function updateGateButtons() {
  const unavailable =
    !dashboardApiAvailable ||
    !latestSnapshot?.device_online ||
    gateCommandInProgress;
  const unavailableReason = !dashboardApiAvailable
    ? "The dashboard API is unavailable."
    : !latestSnapshot?.device_online
      ? "Start Wokwi and wait for a fresh ESP32 state before sending gate commands."
      : gateCommandInProgress
        ? "Wait for the current gate command to finish."
        : "";
  const openButton = document.querySelector("#openGateButton");
  openButton.disabled = unavailable || latestSnapshot?.available === 0;
  openButton.title =
    latestSnapshot?.available === 0 && !unavailable
      ? "The lot is full; an authorized entry cannot be opened."
      : unavailableReason;
  const closeButton = document.querySelector("#closeGateButton");
  closeButton.disabled = unavailable;
  closeButton.title = unavailableReason;
  const vehicleCountInput = document.querySelector("#vehiclesToAdmit");
  vehicleCountInput.disabled = unavailable || latestSnapshot?.available === 0;
  vehicleCountInput.max = Math.max(1, Math.min(6, latestSnapshot?.available ?? 6));
}

function renderGateStatus(snapshot) {
  const pending = snapshot.pending_vehicles ?? 0;
  const remaining = snapshot.window_seconds_remaining ?? 0;
  document.querySelector("#activeGateVehicle").textContent =
    snapshot.barrier_state === "open"
      ? `Vehicle window · ${remaining}s remaining`
      : "No active vehicle";
  document.querySelector("#pendingVehicleCount").textContent = pending;

  const availableSlots = snapshot.map.slots.filter((slot) => slot.status === "free");
  const slotList = document.querySelector("#gateAvailableSlots");
  if (availableSlots.length === 0) {
    slotList.textContent = "None";
  } else {
    slotList.replaceChildren(
      ...availableSlots.map((slot) => {
        const chip = document.createElement("span");
        chip.className = "gate-slot-chip";
        chip.textContent = slot.id;
        return chip;
      }),
    );
  }

  const vehicleList = document.querySelector("#incomingVehicleList");
  if (pending === 0) {
    vehicleList.textContent = "No cars waiting for a gate window.";
    return;
  }
  const displayedCount = Math.min(pending, 6);
  const cars = Array.from({ length: displayedCount }, (_, index) => {
    const item = document.createElement("span");
    item.className = "incoming-vehicle";
    item.textContent = `Car ${index + 1} · queued`;
    return item;
  });
  if (pending > displayedCount) {
    const overflow = document.createElement("span");
    overflow.className = "incoming-vehicle";
    overflow.textContent = `+${pending - displayedCount} more`;
    cars.push(overflow);
  }
  vehicleList.replaceChildren(...cars);
}

function createSlotCard(slot, interactive = false) {
  const card = document.createElement("article");
  card.className = `slot-card ${slot.status}`;

  const head = document.createElement("div");
  head.className = "slot-head";
  const name = document.createElement("span");
  name.className = "slot-name";
  name.textContent = slot.id;
  const status = document.createElement("span");
  status.className = "slot-status";
  status.textContent = slot.status.replaceAll("_", " ");
  head.append(name, status);

  const coordinate = document.createElement("span");
  coordinate.className = "slot-coordinate";
  coordinate.textContent = `Grid ${slot.row + 1}, ${slot.column + 1}`;
  card.append(head, coordinate);

  if (interactive && slot.status !== "out_of_service") {
    const action = document.createElement("button");
    action.className = "slot-action";
    action.type = "button";
    action.textContent = slot.occupied ? "Mark free" : "Mark occupied";
    action.setAttribute("aria-label", `${action.textContent} ${slot.id}`);
    action.addEventListener("click", () => updateSlot(slot.id, !slot.occupied, action));
    card.append(action);
  }

  return card;
}

function renderMap(snapshot) {
  const map = document.querySelector("#parkingMap");
  map.replaceChildren(...snapshot.map.slots.map((slot) => createSlotCard(slot, true)));

  const guidance = document.querySelector("#guidance");
  if (snapshot.nearest_free_slot) {
    const slot = snapshot.nearest_free_slot;
    guidance.textContent =
      `Nearest available: ${slot.id} · ${slot.distance} grid step${slot.distance === 1 ? "" : "s"} from the entrance.`;
  } else {
    guidance.textContent = "No operational spaces are available. Keep the entry barrier closed.";
  }
}

function renderEvents(events) {
  const list = document.querySelector("#eventList");
  if (events.length === 0) {
    const empty = document.createElement("li");
    empty.className = "empty-state";
    empty.textContent = "No events received yet.";
    list.replaceChildren(empty);
    return;
  }

  const items = events.map((event) => {
    const item = document.createElement("li");
    item.className = "event-item";
    const marker = document.createElement("span");
    marker.className = `event-marker ${event.type}`;
    marker.setAttribute("aria-hidden", "true");
    const body = document.createElement("div");
    const title = document.createElement("p");
    title.className = "event-title";
    title.textContent = `${event.type.replaceAll("_", " ")}${event.slot ? ` · S${event.slot}` : ""}`;
    const time = document.createElement("time");
    time.className = "event-time";
    time.textContent = new Date(event.received_at).toLocaleString();
    time.dateTime = event.received_at;
    body.append(title, time);
    item.append(marker, body);
    return item;
  });
  list.replaceChildren(...items);
}

function drawChart(forecast, capacity) {
  const context = chartCanvas.getContext("2d");
  if (!context) return;

  const ratio = window.devicePixelRatio || 1;
  const width = chartCanvas.clientWidth;
  const height = chartCanvas.clientHeight;
  chartCanvas.width = Math.max(1, Math.floor(width * ratio));
  chartCanvas.height = Math.max(1, Math.floor(height * ratio));
  context.setTransform(ratio, 0, 0, ratio, 0, 0);
  context.clearRect(0, 0, width, height);

  const padding = { top: 12, right: 16, bottom: 32, left: 36 };
  const plotWidth = width - padding.left - padding.right;
  const plotHeight = height - padding.top - padding.bottom;
  const maximum = Math.max(1, capacity);
  const points = forecast.points;
  if (points.length === 0) {
    context.fillStyle = "#667085";
    context.font = "12px system-ui";
    context.fillText("Waiting for occupancy history", padding.left, height / 2);
    return;
  }

  context.font = "10px system-ui";
  context.textAlign = "right";
  for (let tick = 0; tick <= maximum; tick += 1) {
    const y = padding.top + plotHeight - (tick / maximum) * plotHeight;
    context.strokeStyle = "#edf0f5";
    context.beginPath();
    context.moveTo(padding.left, y);
    context.lineTo(width - padding.right, y);
    context.stroke();
    context.fillStyle = "#7a8494";
    context.fillText(String(tick), padding.left - 8, y + 3);
  }

  const xFor = (index) =>
    padding.left + (points.length < 2 ? plotWidth / 2 : (index / (points.length - 1)) * plotWidth);
  const yFor = (value) => padding.top + plotHeight - (value / maximum) * plotHeight;
  const drawSeries = (key, color, dashed) => {
    context.strokeStyle = color;
    context.lineWidth = 2;
    context.setLineDash(dashed ? [5, 4] : []);
    context.beginPath();
    let active = false;
    points.forEach((point, index) => {
      const value = point[key];
      if (value === null || value === undefined) {
        active = false;
        return;
      }
      const x = xFor(index);
      const y = yFor(value);
      if (active) context.lineTo(x, y);
      else context.moveTo(x, y);
      active = true;
    });
    context.stroke();
    context.setLineDash([]);
    if (key === "actual_occupied") {
      context.fillStyle = color;
      points.forEach((point, index) => {
        const value = point[key];
        if (value === null || value === undefined) return;
        context.beginPath();
        context.arc(xFor(index), yFor(value), 3.5, 0, Math.PI * 2);
        context.fill();
      });
    }
  };

  drawSeries("actual_occupied", "#3056d3", false);
  drawSeries("forecast_occupied", "#e28a2f", true);

  const labels = [
    { index: 0, text: new Date(points[0].hour).toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" }) },
    {
      index: points.length - 1,
      text: new Date(points[points.length - 1].hour).toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" }),
    },
  ];
  context.fillStyle = "#7a8494";
  context.textAlign = "center";
  for (const label of labels) {
    context.fillText(label.text, xFor(label.index), height - 8);
  }
}

async function refreshDashboard() {
  try {
    const [snapshot, events, forecast] = await Promise.all([
      requestJSON("/api/state"),
      requestJSON("/api/events?limit=30"),
      requestJSON("/api/forecast?horizon_hours=24&window_hours=3"),
    ]);
    latestSnapshot = snapshot;
    latestForecast = forecast;
    dashboardApiAvailable = true;
    renderMetrics(snapshot);
    renderMap(snapshot);
    renderEvents(events.events);
    drawChart(forecast, snapshot.capacity);
    const currentOccupancy = `${snapshot.occupied_count}/${snapshot.capacity} occupied now`;
    document.querySelector("#forecastNote").textContent =
      `${forecast.method.replaceAll("_", " ")} · ${forecast.history_hours} actual hour(s) · ${currentOccupancy} · ${forecast.horizon_hours}-hour forecast`;
    setConnectionStatus(
      snapshot.device_online,
      snapshot.device_online
        ? "ESP32 online"
        : snapshot.mqtt_connected
          ? "Broker connected · ESP32 offline"
          : "MQTT broker offline",
    );
  } catch (error) {
    dashboardApiAvailable = false;
    updateGateButtons();
    setConnectionStatus(false, "API unavailable");
    showFeedback(error.message, true);
  }
}

function showFeedback(message, isError = false) {
  const output = document.querySelector("#commandFeedback");
  output.textContent = message;
  output.classList.toggle("error", isError);
}

async function updateSlot(slotId, occupied, button) {
  button.disabled = true;
  try {
    await requestJSON("/api/commands/slot", {
      method: "POST",
      body: JSON.stringify({ slot: Number(slotId.slice(1)), occupied }),
    });
    showFeedback(`Sent ${slotId} ${occupied ? "occupied" : "free"} command.`);
    window.setTimeout(refreshDashboard, 300);
  } catch (error) {
    showFeedback(error.message, true);
  } finally {
    button.disabled = !latestSnapshot?.device_online;
  }
}

async function sendGateCommand(action, vehicleCount = 1) {
  if (gateCommandInProgress || !dashboardApiAvailable || !latestSnapshot?.device_online) return;
  const label =
    action === "open"
      ? `Authorized entry for ${vehicleCount} car${vehicleCount === 1 ? "" : "s"}`
      : "Close barrier";
  gateCommandInProgress = true;
  updateGateButtons();
  showFeedback(`Sending ${label.toLowerCase()} command to the ESP32...`);
  try {
    const result = await requestJSON("/api/commands/gate", {
      method: "POST",
      body: JSON.stringify({
        action,
        authorized: action === "open",
        ...(action === "open" ? { vehicles: vehicleCount } : {}),
      }),
    });
    if (result.succeeded) {
      const state = result.device_event.barrier;
      const accepted = result.device_event.accepted_vehicles ?? vehicleCount;
      const waiting = result.device_event.pending_vehicles ?? 0;
      showFeedback(
        `${accepted} car${accepted === 1 ? "" : "s"} accepted; ${waiting} waiting; barrier ${state}.`,
      );
    } else if (
      result.acknowledged &&
      action === "open" &&
      vehicleCount > 1 &&
      result.device_event.type === "remote_gate_open" &&
      result.device_event.accepted_vehicles !== vehicleCount
    ) {
      showFeedback(
        `The ESP32 did not confirm all ${vehicleCount} cars. Update and restart the Wokwi firmware, then retry.`,
        true,
      );
    } else if (result.acknowledged) {
      const state = result.device_event.barrier || "unknown";
      const reason = result.device_event.type.replaceAll("_", " ");
      showFeedback(
        `${label} was not completed; ESP32 reported ${reason} and barrier ${state}.`,
        true,
      );
    } else if (!result.device_online) {
      showFeedback(
        `${label} was published, but the ESP32 has gone offline. Check the Wokwi gateway and restart the simulation.`,
        true,
      );
    } else {
      showFeedback(`${label} was published, but the ESP32 did not acknowledge it. Save and restart Wokwi with the latest sketch.`, true);
    }
  } catch (error) {
    showFeedback(error.message, true);
  } finally {
    await refreshDashboard();
    gateCommandInProgress = false;
    updateGateButtons();
  }
}

document.querySelector("#openGateButton").addEventListener("click", () => {
  const input = document.querySelector("#vehiclesToAdmit");
  const vehicleCount = Number(input.value);
  const maximum = Math.min(6, latestSnapshot?.available ?? 6);
  if (!Number.isInteger(vehicleCount) || vehicleCount < 1 || vehicleCount > maximum) {
    showFeedback(`Enter between 1 and ${maximum} cars, based on currently available spaces.`, true);
    return;
  }
  sendGateCommand("open", vehicleCount);
});

document.querySelector("#closeGateButton").addEventListener("click", () => {
  sendGateCommand("close");
});

document.querySelector("#whatIfForm").addEventListener("submit", async (event) => {
  event.preventDefault();
  const blockedSlots = [...document.querySelectorAll(".blocked-slots input:checked")].map(
    (input) => input.value,
  );
  const incomingVehicles = Number(document.querySelector("#incomingVehicles").value);
  const authorized = document.querySelector("#scenarioAuthorized").checked;

  try {
    const scenario = await requestJSON("/api/what-if", {
      method: "POST",
      body: JSON.stringify({ incoming_vehicles: incomingVehicles, blocked_slots: blockedSlots, authorized }),
    });
    const summary = document.createElement("div");
    summary.className = "scenario-summary";
    const values = [
      `Admitted ${scenario.admitted}`,
      `Denied ${scenario.denied}`,
      `Available ${scenario.available}/${scenario.capacity}`,
      `Occupancy ${Math.round(scenario.occupancy_rate * 100)}%`,
      `Gate ${scenario.barrier_state.replaceAll("_", " ")}`,
      scenario.barrier_decision.replaceAll("_", " "),
    ];
    for (const value of values) {
      const badge = document.createElement("span");
      badge.textContent = value;
      summary.append(badge);
    }
    document.querySelector("#scenarioOutput").replaceChildren(summary);
    document.querySelector("#scenarioMap").replaceChildren(
      ...scenario.map.map((slot) => createSlotCard(slot)),
    );
  } catch (error) {
    document.querySelector("#scenarioOutput").textContent = error.message;
  }
});

window.addEventListener("resize", () => {
  if (latestForecast && latestSnapshot) {
    drawChart(latestForecast, latestSnapshot.capacity);
  }
});

refreshDashboard();
window.setInterval(refreshDashboard, refreshIntervalMs);
