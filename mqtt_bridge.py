import argparse
import json
import logging
import signal
from collections import deque
from dataclasses import asdict, dataclass, field
from datetime import datetime, timezone
from pathlib import Path
from threading import Condition, Event, RLock
from time import monotonic
from typing import Any
from uuid import uuid4

import paho.mqtt.client as mqtt

from twin_engine import ParkingTwinEngine


DEFAULT_HOST = "broker.hivemq.com"
DEFAULT_PORT = 1883
DEFAULT_TOPIC_PREFIX = "smartparking/wokwi/lot6-2c91a7"
SLOT_COUNT = 6


def utc_now() -> str:
    return datetime.now(timezone.utc).isoformat()


@dataclass
class ParkingState:
    slots: list[bool] = field(default_factory=lambda: [False] * SLOT_COUNT)
    barrier: str = "closed"
    pending_vehicles: int = 0
    window_seconds_remaining: int = 0
    device_ms: int | None = None
    received_at: str | None = None

    @property
    def available(self) -> int:
        return sum(not occupied for occupied in self.slots)

    @property
    def occupancy_rate(self) -> float:
        return (SLOT_COUNT - self.available) / SLOT_COUNT

    @property
    def full(self) -> bool:
        return self.available == 0

    @classmethod
    def from_payload(cls, payload: bytes) -> "ParkingState":
        data: Any = json.loads(payload)
        if not isinstance(data, dict):
            raise ValueError("state payload must be a JSON object")
        slots = data.get("slots")
        if (
            not isinstance(slots, list)
            or len(slots) != SLOT_COUNT
            or any(not isinstance(value, bool) for value in slots)
        ):
            raise ValueError("state payload must contain six boolean slot values")
        barrier = data.get("barrier")
        if barrier not in {"open", "closed"}:
            raise ValueError("barrier must be 'open' or 'closed'")
        pending_vehicles = data.get("pending_vehicles", 0)
        if (
            isinstance(pending_vehicles, bool)
            or not isinstance(pending_vehicles, int)
            or pending_vehicles < 0
        ):
            raise ValueError("pending_vehicles must be a non-negative integer")
        window_seconds_remaining = data.get("window_seconds_remaining", 0)
        if (
            isinstance(window_seconds_remaining, bool)
            or not isinstance(window_seconds_remaining, int)
            or window_seconds_remaining < 0
        ):
            raise ValueError(
                "window_seconds_remaining must be a non-negative integer"
            )
        device_ms = data.get("device_ms")
        if device_ms is not None and (not isinstance(device_ms, int) or device_ms < 0):
            raise ValueError("device_ms must be a non-negative integer")
        return cls(
            slots=slots.copy(),
            barrier=barrier,
            pending_vehicles=pending_vehicles,
            window_seconds_remaining=window_seconds_remaining,
            device_ms=device_ms,
            received_at=utc_now(),
        )

    def to_dict(self) -> dict[str, Any]:
        result = asdict(self)
        result.update(
            available=self.available,
            occupied_count=SLOT_COUNT - self.available,
            occupancy_rate=self.occupancy_rate,
            full=self.full,
        )
        return result


class ParkingMQTTBridge:
    def __init__(
        self,
        host: str,
        port: int,
        topic_prefix: str,
        event_log: Path,
    ) -> None:
        self.topic_prefix = topic_prefix.rstrip("/")
        self.state_topic = f"{self.topic_prefix}/state"
        self.events_topic = f"{self.topic_prefix}/events"
        self.command_topic = f"{self.topic_prefix}/commands"
        self.event_log = event_log
        self.state = ParkingState()
        self.last_state_was_retained = False
        self.twin = ParkingTwinEngine()
        self.events: deque[dict[str, Any]] = deque(maxlen=500)
        self.lock = RLock()
        self.event_condition = Condition(self.lock)
        self._load_event_history()
        self.client = mqtt.Client(
            callback_api_version=mqtt.CallbackAPIVersion.VERSION2,
            client_id=f"parking-bridge-{uuid4().hex}",
        )
        self.client.on_connect = self.on_connect
        self.client.on_connect_fail = self.on_connect_fail
        self.client.on_subscribe = self.on_subscribe
        self.client.on_message = self.on_message
        self.client.on_disconnect = self.on_disconnect
        self.client.on_log = self.on_mqtt_log
        self.client.reconnect_delay_set(min_delay=1, max_delay=10)
        self.host = host
        self.port = port

    def _load_event_history(self) -> None:
        if not self.event_log.exists():
            return
        try:
            with self.event_log.open(encoding="utf-8", errors="replace") as file:
                for line_number, line in enumerate(file, start=1):
                    try:
                        event: Any = json.loads(line)
                    except json.JSONDecodeError as error:
                        logging.warning(
                            "Skipping malformed event log line %s: %s",
                            line_number,
                            error,
                        )
                        continue
                    if not isinstance(event, dict) or not isinstance(
                        event.get("type"), str
                    ):
                        logging.warning(
                            "Skipping event log line %s without a string 'type'",
                            line_number,
                        )
                        continue
                    received_at = event.get("received_at")
                    slot_id = event.get("slot")
                    if received_at is not None and not isinstance(received_at, str):
                        logging.warning(
                            "Skipping event log line %s with an invalid timestamp",
                            line_number,
                        )
                        continue
                    if slot_id is not None and (
                        isinstance(slot_id, bool)
                        or not isinstance(slot_id, (int, str))
                    ):
                        logging.warning(
                            "Skipping event log line %s with an invalid slot",
                            line_number,
                        )
                        continue
                    try:
                        self.twin.record_event(
                            event_type=event["type"],
                            slot_id=slot_id,
                            timestamp=received_at,
                            details=event,
                        )
                    except ValueError as error:
                        logging.warning(
                            "Skipping invalid event log line %s: %s",
                            line_number,
                            error,
                        )
                        continue
                    self.events.append(event)
        except OSError as error:
            logging.error(
                "Unable to load event history from %s: %s",
                self.event_log,
                error,
            )

    def on_connect(
        self,
        client: mqtt.Client,
        userdata: Any,
        flags: mqtt.ConnectFlags,
        reason_code: mqtt.ReasonCode,
        properties: mqtt.Properties | None,
    ) -> None:
        del userdata, flags, properties
        if reason_code.is_failure:
            logging.error(
                "MQTT broker %s:%s refused the connection: %s",
                self.host,
                self.port,
                reason_code,
            )
            return
        logging.info("Connected to %s:%s", self.host, self.port)
        result, message_id = client.subscribe(
            [(self.state_topic, 1), (self.events_topic, 1)],
        )
        if result != mqtt.MQTT_ERR_SUCCESS:
            logging.error(
                "MQTT subscription request failed (rc=%s) for %s and %s",
                result,
                self.state_topic,
                self.events_topic,
            )
            return
        logging.info(
            "MQTT subscription requested (mid=%s) for %s and %s",
            message_id,
            self.state_topic,
            self.events_topic,
        )

    def on_connect_fail(self, client: mqtt.Client, userdata: Any) -> None:
        del client, userdata
        logging.error(
            "Could not connect to MQTT broker %s:%s; retrying automatically "
            "(backoff capped at 10 seconds)",
            self.host,
            self.port,
        )

    def on_mqtt_log(
        self,
        client: mqtt.Client,
        userdata: Any,
        level: int,
        message: str,
    ) -> None:
        del client, userdata
        if level == mqtt.MQTT_LOG_ERR:
            logging.error("MQTT client error: %s", message)
        elif level == mqtt.MQTT_LOG_WARNING:
            logging.warning("MQTT client warning: %s", message)

    def on_subscribe(
        self,
        client: mqtt.Client,
        userdata: Any,
        message_id: int,
        reason_codes: list[mqtt.ReasonCode],
        properties: mqtt.Properties,
    ) -> None:
        del client, userdata, properties
        rejected = [str(code) for code in reason_codes if code.is_failure]
        if rejected:
            logging.error(
                "MQTT subscription rejected (mid=%s): %s",
                message_id,
                ", ".join(rejected),
            )
        else:
            logging.info("MQTT subscriptions confirmed (mid=%s)", message_id)

    def on_disconnect(
        self,
        client: mqtt.Client,
        userdata: Any,
        disconnect_flags: mqtt.DisconnectFlags,
        reason_code: mqtt.ReasonCode,
        properties: mqtt.Properties | None,
    ) -> None:
        del client, userdata, disconnect_flags, properties
        if reason_code.is_failure:
            logging.warning("MQTT connection lost: %s", reason_code)
        else:
            logging.info("MQTT connection closed: %s", reason_code)

    def on_message(
        self,
        client: mqtt.Client,
        userdata: Any,
        message: mqtt.MQTTMessage,
    ) -> None:
        del client, userdata
        if message.topic == self.state_topic:
            self.handle_state(message.payload, retained=message.retain)
        elif message.topic == self.events_topic:
            self.handle_event(message.payload)

    def handle_state(self, payload: bytes, retained: bool = False) -> None:
        try:
            state = ParkingState.from_payload(payload)
        except (json.JSONDecodeError, UnicodeDecodeError, ValueError) as error:
            logging.error("Rejected invalid state message: %s", error)
            return
        try:
            with self.lock:
                self.state = state
                self.last_state_was_retained = retained
                snapshot = self.twin.update_state(
                    self.state.slots,
                    self.state.barrier,
                    self.state.received_at,
                    self.state.pending_vehicles,
                    self.state.window_seconds_remaining,
                )
        except ValueError as error:
            logging.error("Rejected state for digital twin: %s", error)
            return
        logging.info("Live digital twin: %s", json.dumps(snapshot, sort_keys=True))

    def handle_event(self, payload: bytes) -> None:
        try:
            event: Any = json.loads(payload)
        except (json.JSONDecodeError, UnicodeDecodeError) as error:
            logging.error("Rejected invalid event message: %s", error)
            return
        if not isinstance(event, dict) or not isinstance(event.get("type"), str):
            logging.error("Rejected event without a string 'type'")
            return
        pending_vehicles = event.get("pending_vehicles")
        if pending_vehicles is not None and (
            isinstance(pending_vehicles, bool)
            or not isinstance(pending_vehicles, int)
            or pending_vehicles < 0
        ):
            logging.error("Rejected event with invalid pending vehicle count")
            return
        window_seconds_remaining = event.get("window_seconds_remaining")
        if window_seconds_remaining is not None and (
            isinstance(window_seconds_remaining, bool)
            or not isinstance(window_seconds_remaining, int)
            or window_seconds_remaining < 0
        ):
            logging.error("Rejected event with invalid gate-window countdown")
            return

        record = {**event, "received_at": utc_now()}
        try:
            with self.event_condition:
                self.twin.record_event(
                    event_type=record["type"],
                    slot_id=record.get("slot"),
                    timestamp=record["received_at"],
                    details=event,
                )
                slot_id = record.get("slot")
                occupied = record.get("occupied")
                if (
                    isinstance(slot_id, int)
                    and not isinstance(slot_id, bool)
                    and 1 <= slot_id <= SLOT_COUNT
                    and isinstance(occupied, bool)
                ):
                    self.state.slots[slot_id - 1] = occupied
                if record.get("barrier") in {"open", "closed"}:
                    self.state.barrier = record["barrier"]
                    self.state.received_at = record["received_at"]
                    if pending_vehicles is not None:
                        self.state.pending_vehicles = pending_vehicles
                    if window_seconds_remaining is not None:
                        self.state.window_seconds_remaining = window_seconds_remaining
                    elif self.state.barrier == "closed":
                        self.state.window_seconds_remaining = 0
                    self.last_state_was_retained = False
                    self.twin.update_state(
                        self.state.slots,
                        self.state.barrier,
                        self.state.received_at,
                        self.state.pending_vehicles,
                        self.state.window_seconds_remaining,
                    )
                self.events.append(record)
                self.event_condition.notify_all()
        except ValueError as error:
            logging.error("Rejected event for digital twin: %s", error)
            return
        self.event_log.parent.mkdir(parents=True, exist_ok=True)
        with self.event_log.open("a", encoding="utf-8") as file:
            file.write(json.dumps(record, sort_keys=True) + "\n")
        logging.info("Parking event: %s", json.dumps(record, sort_keys=True))

    def wait_for_command_ack(
        self,
        request_id: str,
        timeout: float = 6.0,
        legacy_event_type: str | None = None,
        after: str | None = None,
    ) -> dict[str, Any] | None:
        deadline = monotonic() + timeout
        with self.event_condition:
            while True:
                for event in reversed(self.events):
                    if event.get("request_id") == request_id:
                        return event.copy()
                    if (
                        legacy_event_type is not None
                        and after is not None
                        and not event.get("request_id")
                        and event.get("type") == legacy_event_type
                        and event.get("received_at", "") >= after
                    ):
                        return event.copy()
                remaining = deadline - monotonic()
                if remaining <= 0:
                    return None
                self.event_condition.wait(remaining)

    def run(self) -> None:
        logging.info("Connecting to MQTT broker %s:%s", self.host, self.port)
        self.client.connect_async(self.host, self.port, keepalive=60)
        self.client.loop_forever()

    def publish_command(
        self,
        command: dict[str, Any],
        *,
        require_persistent_connection: bool = False,
    ) -> None:
        payload = json.dumps(command)
        if self.client.is_connected():
            self._publish_command_payload(self.client, payload)
            logging.info("Published command to %s: %s", self.command_topic, command)
            return
        if require_persistent_connection:
            raise ConnectionError(
                "Persistent MQTT bridge disconnected before command publish"
            )

        command_client = mqtt.Client(
            callback_api_version=mqtt.CallbackAPIVersion.VERSION2,
            client_id=f"parking-command-{uuid4().hex}",
        )
        connected = Event()
        connection_error: list[str] = []

        def on_command_connect(
            client: mqtt.Client,
            userdata: Any,
            flags: mqtt.ConnectFlags,
            reason_code: mqtt.ReasonCode,
            properties: mqtt.Properties | None,
        ) -> None:
            del client, userdata, flags, properties
            if reason_code.is_failure:
                connection_error.append(str(reason_code))
            connected.set()

        command_client.on_connect = on_command_connect
        command_client.connect(self.host, self.port, keepalive=30)
        command_client.loop_start()
        try:
            if not connected.wait(timeout=10):
                raise TimeoutError("MQTT connection timed out")
            if connection_error:
                raise ConnectionError(
                    f"MQTT connection was refused: {connection_error[0]}"
                )
            if not command_client.is_connected():
                raise TimeoutError("MQTT connection timed out")
            self._publish_command_payload(command_client, payload)
            logging.info("Published command to %s: %s", self.command_topic, command)
        finally:
            command_client.disconnect()
            command_client.loop_stop()

    def _publish_command_payload(self, client: mqtt.Client, payload: str) -> None:
        result = client.publish(self.command_topic, payload, qos=1)
        if result.rc != mqtt.MQTT_ERR_SUCCESS:
            raise RuntimeError(
                f"MQTT command publish failed (rc={result.rc}) to {self.command_topic}"
            )
        result.wait_for_publish(timeout=10)
        if not result.is_published():
            raise TimeoutError(
                f"MQTT command was not acknowledged by the broker for {self.command_topic}"
            )


def build_command(args: argparse.Namespace) -> dict[str, Any]:
    if args.command == "gate-open":
        return {
            "action": "gate_open",
            "authorized": args.authorized,
            "vehicles": args.vehicles,
        }
    if args.command == "gate-close":
        return {"action": "gate_close"}
    if args.command == "set-slot":
        if args.slot is None or args.occupied is None:
            raise ValueError("set-slot requires --slot and --occupied")
        return {
            "action": "set_slot",
            "slot": args.slot,
            "occupied": args.occupied == "true",
        }
    raise ValueError(f"unsupported command: {args.command}")


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Smart parking MQTT bridge")
    parser.add_argument("--host", default=DEFAULT_HOST)
    parser.add_argument("--port", type=int, default=DEFAULT_PORT)
    parser.add_argument("--topic-prefix", default=DEFAULT_TOPIC_PREFIX)
    parser.add_argument("--event-log", type=Path, default=Path("parking_events.jsonl"))
    parser.add_argument(
        "--command",
        choices=("gate-open", "gate-close", "set-slot"),
        help="publish a remote command and exit",
    )
    parser.add_argument(
        "--authorized",
        action="store_true",
        help="include the authorization flag required by gate-open",
    )
    parser.add_argument(
        "--vehicles",
        type=int,
        choices=range(1, SLOT_COUNT + 1),
        default=1,
        help="number of authorized cars for gate-open (default: 1)",
    )
    parser.add_argument("--slot", type=int, choices=range(1, SLOT_COUNT + 1))
    parser.add_argument("--occupied", choices=("true", "false"))
    return parser.parse_args()


def main() -> None:
    logging.basicConfig(
        level=logging.INFO,
        format="%(asctime)s %(levelname)s %(message)s",
    )
    args = parse_args()
    bridge = ParkingMQTTBridge(args.host, args.port, args.topic_prefix, args.event_log)
    if args.command:
        bridge.publish_command(build_command(args))
        return
    signal.signal(signal.SIGINT, signal.default_int_handler)
    bridge.run()


if __name__ == "__main__":
    main()
