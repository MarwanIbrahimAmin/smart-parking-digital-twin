import logging
import os
from collections.abc import AsyncGenerator
from contextlib import asynccontextmanager
from datetime import datetime, timezone
from pathlib import Path
from typing import Literal
from uuid import uuid4

import uvicorn
from fastapi import FastAPI, HTTPException, Query
from fastapi.responses import FileResponse
from fastapi.staticfiles import StaticFiles
from pydantic import BaseModel, Field

from mqtt_bridge import (
    DEFAULT_HOST,
    DEFAULT_PORT,
    DEFAULT_TOPIC_PREFIX,
    ParkingMQTTBridge,
)


PROJECT_DIR = Path(__file__).resolve().parent
WEB_DIR = PROJECT_DIR / "web"
DEVICE_STATE_TIMEOUT_SECONDS = 45
bridge = ParkingMQTTBridge(
    DEFAULT_HOST,
    DEFAULT_PORT,
    DEFAULT_TOPIC_PREFIX,
    PROJECT_DIR / "parking_events.jsonl",
)


def device_is_online(last_state_at: str | None, retained: bool) -> bool:
    if last_state_at is None or retained:
        return False
    observed_at = datetime.fromisoformat(last_state_at).astimezone(timezone.utc)
    age_seconds = (datetime.now(timezone.utc) - observed_at).total_seconds()
    return 0 <= age_seconds <= DEVICE_STATE_TIMEOUT_SECONDS


class GateCommand(BaseModel):
    action: Literal["open", "close"]
    authorized: bool = False
    vehicles: int = Field(default=1, ge=1, le=6, strict=True)


class SlotCommand(BaseModel):
    slot: int = Field(ge=1, le=6)
    occupied: bool


class WhatIfRequest(BaseModel):
    incoming_vehicles: int = Field(ge=0, le=50)
    blocked_slots: list[str] = Field(default_factory=list)
    authorized: bool = True


@asynccontextmanager
async def lifespan(_: FastAPI) -> AsyncGenerator[None, None]:
    logging.info(
        "Connecting dashboard MQTT bridge to %s:%s",
        bridge.host,
        bridge.port,
    )
    bridge.client.connect_async(bridge.host, bridge.port, keepalive=60)
    bridge.client.loop_start()
    try:
        yield
    finally:
        logging.info("Stopping dashboard MQTT bridge")
        bridge.client.disconnect()
        bridge.client.loop_stop()


app = FastAPI(
    title="Smart Parking Digital Twin",
    version="1.0.0",
    lifespan=lifespan,
)
app.mount("/static", StaticFiles(directory=WEB_DIR), name="static")


@app.get("/")
def dashboard() -> FileResponse:
    return FileResponse(WEB_DIR / "index.html")


@app.get("/api/state")
def read_state() -> dict:
    with bridge.lock:
        snapshot = bridge.twin.snapshot()
        snapshot["mqtt_connected"] = bridge.client.is_connected()
        snapshot["device_online"] = device_is_online(
            snapshot["last_observed_at"],
            bridge.last_state_was_retained,
        )
        return snapshot


@app.get("/api/events")
def read_events(limit: int = Query(default=50, ge=1, le=500)) -> dict:
    with bridge.lock:
        events = list(bridge.events)[-limit:][::-1]
    return {"events": events}


@app.get("/api/forecast")
def read_forecast(
    horizon_hours: int = Query(default=24, ge=1, le=168),
    window_hours: int = Query(default=3, ge=1, le=24),
) -> dict:
    with bridge.lock:
        return bridge.twin.forecast_vs_actual(
            horizon_hours=horizon_hours,
            window_hours=window_hours,
        )


@app.post("/api/what-if")
def run_what_if(request: WhatIfRequest) -> dict:
    with bridge.lock:
        try:
            return bridge.twin.simulate_what_if(
                incoming_vehicles=request.incoming_vehicles,
                blocked_slots=request.blocked_slots,
                authorized=request.authorized,
            )
        except ValueError as error:
            raise HTTPException(status_code=422, detail=str(error)) from error


@app.post("/api/commands/gate")
def send_gate_command(request: GateCommand) -> dict:
    if request.action == "open" and not request.authorized:
        raise HTTPException(status_code=403, detail="Gate opening requires authorization")
    with bridge.lock:
        if not bridge.client.is_connected():
            raise HTTPException(
                status_code=503,
                detail="MQTT bridge is disconnected; wait for its connection to recover",
            )
        snapshot = bridge.twin.snapshot()
        if not device_is_online(
            snapshot["last_observed_at"],
            bridge.last_state_was_retained,
        ):
            raise HTTPException(
                status_code=503,
                detail="ESP32 is offline; start Wokwi and wait for a fresh device state",
            )
        if request.action == "open":
            decision = bridge.twin.decide_barrier(request.authorized)
            if decision["command"] != "open":
                raise HTTPException(status_code=409, detail=decision["reason"])
            if request.vehicles > snapshot["available"]:
                raise HTTPException(
                    status_code=409,
                    detail=(
                        f"Requested {request.vehicles} vehicles, but only "
                        f"{snapshot['available']} spaces are available"
                    ),
                )
            command = {
                "action": "gate_open",
                "authorized": request.authorized,
                "vehicles": request.vehicles,
            }
            legacy_event_type = "remote_gate_open"
        else:
            command = {"action": "gate_close"}
            legacy_event_type = "remote_gate_close"
    request_id = uuid4().hex
    command["request_id"] = request_id
    sent_at = datetime.now(timezone.utc).isoformat()

    try:
        bridge.publish_command(command, require_persistent_connection=True)
    except (OSError, RuntimeError, TimeoutError) as error:
        logging.error("Unable to publish gate command: %s", error)
        raise HTTPException(status_code=503, detail="MQTT command publish failed") from error
    device_event = bridge.wait_for_command_ack(
        request_id,
        legacy_event_type=legacy_event_type,
        after=sent_at,
    )
    with bridge.lock:
        latest_snapshot = bridge.twin.snapshot()
        device_online = device_is_online(
            latest_snapshot["last_observed_at"],
            bridge.last_state_was_retained,
        )
    target_barrier_state = "open" if request.action == "open" else "closed"
    batch_size_confirmed = (
        request.action != "open"
        or (
            device_event is not None
            and device_event.get("accepted_vehicles") == request.vehicles
        )
        or (
            request.action == "open"
            and request.vehicles == 1
            and device_event is not None
            and "accepted_vehicles" not in device_event
        )
    )
    succeeded = (
        device_event is not None
        and device_event.get("barrier") == target_barrier_state
        and device_event.get("type") == legacy_event_type
        and batch_size_confirmed
    )
    logging.info(
        "Gate command action=%s vehicles=%s request_id=%s acknowledged=%s "
        "succeeded=%s accepted=%s barrier=%s event=%s",
        request.action,
        request.vehicles if request.action == "open" else 0,
        request_id,
        device_event is not None,
        succeeded,
        device_event.get("accepted_vehicles") if device_event else None,
        device_event.get("barrier") if device_event else None,
        device_event.get("type") if device_event else None,
    )
    return {
        "published": True,
        "acknowledged": device_event is not None,
        "succeeded": succeeded,
        "command": command,
        "device_event": device_event,
        "device_online": device_online,
    }


@app.post("/api/commands/slot")
def send_slot_command(request: SlotCommand) -> dict:
    if not bridge.client.is_connected():
        raise HTTPException(
            status_code=503,
            detail="MQTT bridge is disconnected; wait for its connection to recover",
        )
    command = {
        "action": "set_slot",
        "slot": request.slot,
        "occupied": request.occupied,
    }
    try:
        bridge.publish_command(command, require_persistent_connection=True)
    except (OSError, RuntimeError, TimeoutError) as error:
        logging.error("Unable to publish slot command: %s", error)
        raise HTTPException(status_code=503, detail="MQTT command publish failed") from error
    return {"published": True, "command": command}


if __name__ == "__main__":
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    uvicorn.run(app, host=os.environ.get("DASHBOARD_HOST", "127.0.0.1"), port=8000)
