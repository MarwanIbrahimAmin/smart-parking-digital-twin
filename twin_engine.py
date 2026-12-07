from collections import deque
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass
from datetime import datetime, timedelta, timezone
from typing import Any


SLOT_COUNT = 6
GRID_ROWS = 2
GRID_COLUMNS = 3
ENTRANCE_COORDINATE = (1, -1)
EVENT_HISTORY_LIMIT = 500
HOURLY_HISTORY_LIMIT = 24 * 14


def _as_utc(value: datetime | str | None) -> datetime:
    if value is None:
        return datetime.now(timezone.utc)
    if isinstance(value, str):
        value = datetime.fromisoformat(value.replace("Z", "+00:00"))
    if value.tzinfo is None:
        value = value.replace(tzinfo=timezone.utc)
    return value.astimezone(timezone.utc)


def _hour_key(value: datetime) -> str:
    start = value.replace(minute=0, second=0, microsecond=0)
    return start.isoformat()


@dataclass
class ParkingSlot:
    slot_id: str
    row: int
    column: int
    occupied: bool = False
    out_of_service: bool = False

    @property
    def status(self) -> str:
        if self.out_of_service:
            return "out_of_service"
        return "occupied" if self.occupied else "free"

    def to_dict(self) -> dict[str, Any]:
        return {
            "id": self.slot_id,
            "row": self.row,
            "column": self.column,
            "x": self.column,
            "y": self.row,
            "occupied": self.occupied,
            "out_of_service": self.out_of_service,
            "status": self.status,
        }


class ParkingTwinEngine:
    def __init__(self) -> None:
        self.slots = {
            f"S{index + 1}": ParkingSlot(
                slot_id=f"S{index + 1}",
                row=index // GRID_COLUMNS,
                column=index % GRID_COLUMNS,
            )
            for index in range(SLOT_COUNT)
        }
        self.barrier_state = "closed"
        self.pending_vehicles = 0
        self.window_seconds_remaining = 0
        self.events: deque[dict[str, Any]] = deque(maxlen=EVENT_HISTORY_LIMIT)
        self._hourly_samples: dict[str, dict[str, float]] = {}
        self._last_observed_at: datetime | None = None

    @property
    def capacity(self) -> int:
        return sum(not slot.out_of_service for slot in self.slots.values())

    @property
    def occupied_count(self) -> int:
        return sum(
            slot.occupied and not slot.out_of_service
            for slot in self.slots.values()
        )

    @property
    def available(self) -> int:
        return sum(
            not slot.occupied and not slot.out_of_service
            for slot in self.slots.values()
        )

    @property
    def occupancy_rate(self) -> float:
        if self.capacity == 0:
            return 0.0
        return self.occupied_count / self.capacity

    @property
    def full(self) -> bool:
        return self.available == 0

    @property
    def last_observed_at(self) -> str | None:
        if self._last_observed_at is None:
            return None
        return self._last_observed_at.isoformat()

    @staticmethod
    def _normalize_slot_id(slot: str | int) -> str:
        if isinstance(slot, bool):
            raise ValueError("slot must identify a slot from S1 to S6")
        if isinstance(slot, int):
            slot_id = f"S{slot}"
        elif isinstance(slot, str):
            slot_id = slot.upper()
        else:
            raise ValueError("slot must identify a slot from S1 to S6")
        if slot_id not in {f"S{index}" for index in range(1, SLOT_COUNT + 1)}:
            raise ValueError("slot must identify a slot from S1 to S6")
        return slot_id

    def update_state(
        self,
        occupied_slots: Sequence[bool],
        barrier: str,
        observed_at: datetime | str | None = None,
        pending_vehicles: int = 0,
        window_seconds_remaining: int = 0,
    ) -> dict[str, Any]:
        if len(occupied_slots) != SLOT_COUNT or any(
            not isinstance(value, bool) for value in occupied_slots
        ):
            raise ValueError("occupied_slots must contain six boolean values")
        if barrier not in {"open", "closed"}:
            raise ValueError("barrier must be 'open' or 'closed'")
        if (
            isinstance(pending_vehicles, bool)
            or not isinstance(pending_vehicles, int)
            or pending_vehicles < 0
        ):
            raise ValueError("pending_vehicles must be a non-negative integer")
        if (
            isinstance(window_seconds_remaining, bool)
            or not isinstance(window_seconds_remaining, int)
            or window_seconds_remaining < 0
        ):
            raise ValueError("window_seconds_remaining must be a non-negative integer")

        observed = _as_utc(observed_at)
        self.barrier_state = barrier
        self.pending_vehicles = pending_vehicles
        self.window_seconds_remaining = window_seconds_remaining
        for index, occupied in enumerate(occupied_slots):
            self.slots[f"S{index + 1}"].occupied = occupied
        self._last_observed_at = observed
        self._record_hourly_sample(observed)
        return self.snapshot()

    def _record_hourly_sample(self, observed_at: datetime) -> None:
        key = _hour_key(observed_at)
        bucket = self._hourly_samples.setdefault(
            key,
            {"occupied_sum": 0.0, "rate_sum": 0.0, "samples": 0.0},
        )
        bucket["occupied_sum"] += self.occupied_count
        bucket["rate_sum"] += self.occupancy_rate
        bucket["samples"] += 1
        self._trim_hourly_history()

    def _trim_hourly_history(self) -> None:
        if len(self._hourly_samples) <= HOURLY_HISTORY_LIMIT:
            return
        oldest_keys = sorted(self._hourly_samples)[:-HOURLY_HISTORY_LIMIT]
        for key in oldest_keys:
            del self._hourly_samples[key]

    def record_event(
        self,
        event_type: str,
        slot_id: str | int | None = None,
        timestamp: datetime | str | None = None,
        details: Mapping[str, Any] | None = None,
    ) -> dict[str, Any]:
        if not isinstance(event_type, str) or not event_type.strip():
            raise ValueError("event_type must be a non-empty string")
        normalized_slot = (
            self._normalize_slot_id(slot_id) if slot_id is not None else None
        )
        normalized_details = {
            key: value
            for key, value in (details or {}).items()
            if key not in {"type", "timestamp", "slot_id"}
        }
        event = {
            "type": event_type,
            "timestamp": _as_utc(timestamp).isoformat(),
            "slot_id": normalized_slot,
            **normalized_details,
        }
        self.events.append(event)
        return event.copy()

    def decide_barrier(self, authorized_entry: bool) -> dict[str, str]:
        if self.full:
            return {"command": "close", "reason": "lot_full"}
        if not authorized_entry:
            return {"command": "close", "reason": "entry_not_authorized"}
        return {"command": "open", "reason": "authorized_entry_with_space"}

    def _ordered_free_slots(
        self,
        coordinate: tuple[int, int],
        excluded: set[str] | None = None,
    ) -> list[ParkingSlot]:
        excluded_ids = excluded or set()
        candidates = [
            slot
            for slot in self.slots.values()
            if not slot.occupied
            and not slot.out_of_service
            and slot.slot_id not in excluded_ids
        ]
        x, y = coordinate
        return sorted(
            candidates,
            key=lambda slot: (
                abs(slot.column - x) + abs(slot.row - y),
                slot.row,
                slot.column,
                slot.slot_id,
            ),
        )

    def nearest_free_slot(
        self,
        from_coordinate: tuple[int, int] = ENTRANCE_COORDINATE,
    ) -> dict[str, Any] | None:
        if (
            len(from_coordinate) != 2
            or any(
                isinstance(value, bool) or not isinstance(value, int)
                for value in from_coordinate
            )
        ):
            raise ValueError("from_coordinate must contain integer x and y values")
        ordered = self._ordered_free_slots(from_coordinate)
        if not ordered:
            return None
        slot = ordered[0]
        distance = abs(slot.column - from_coordinate[0]) + abs(
            slot.row - from_coordinate[1]
        )
        return {**slot.to_dict(), "distance": distance}

    def map_snapshot(self) -> dict[str, Any]:
        return {
            "rows": GRID_ROWS,
            "columns": GRID_COLUMNS,
            "entrance": {"x": ENTRANCE_COORDINATE[0], "y": ENTRANCE_COORDINATE[1]},
            "slots": [slot.to_dict() for slot in self.slots.values()],
        }

    def snapshot(self) -> dict[str, Any]:
        if self.barrier_state == "open":
            barrier_policy = {"command": "open", "reason": "authorized_entry"}
        elif self.full:
            barrier_policy = {"command": "close", "reason": "lot_full"}
        else:
            barrier_policy = {
                "command": "close",
                "reason": "awaiting_authorized_entry",
            }
        return {
            "map": self.map_snapshot(),
            "capacity": self.capacity,
            "occupied_count": self.occupied_count,
            "available": self.available,
            "occupancy_rate": self.occupancy_rate,
            "full": self.full,
            "barrier_state": self.barrier_state,
            "pending_vehicles": self.pending_vehicles,
            "window_seconds_remaining": self.window_seconds_remaining,
            "barrier_policy": barrier_policy,
            "nearest_free_slot": self.nearest_free_slot(),
            "last_observed_at": self.last_observed_at,
        }

    def forecast_vs_actual(
        self,
        horizon_hours: int = 24,
        window_hours: int = 3,
        now: datetime | str | None = None,
    ) -> dict[str, Any]:
        if horizon_hours < 1:
            raise ValueError("horizon_hours must be at least one")
        if window_hours < 1:
            raise ValueError("window_hours must be at least one")

        origin = _as_utc(now).replace(minute=0, second=0, microsecond=0)
        actuals: list[tuple[datetime, float, float]] = []
        for key, bucket in sorted(self._hourly_samples.items()):
            hour = datetime.fromisoformat(key)
            if hour > origin:
                continue
            samples = bucket["samples"]
            if samples == 0:
                continue
            actuals.append(
                (
                    hour,
                    bucket["occupied_sum"] / samples,
                    bucket["rate_sum"] / samples,
                )
            )

        points: list[dict[str, Any]] = []
        previous_counts: list[float] = []
        previous_rates: list[float] = []
        for hour, actual_count, actual_rate in actuals:
            forecast_count = (
                sum(previous_counts[-window_hours:]) / min(len(previous_counts), window_hours)
                if previous_counts
                else None
            )
            forecast_rate = (
                sum(previous_rates[-window_hours:]) / min(len(previous_rates), window_hours)
                if previous_rates
                else None
            )
            points.append(
                {
                    "hour": hour.isoformat(),
                    "forecast_occupied": (
                        round(forecast_count, 2)
                        if forecast_count is not None
                        else None
                    ),
                    "actual_occupied": round(actual_count, 2),
                    "forecast_occupancy_rate": (
                        round(forecast_rate, 4)
                        if forecast_rate is not None
                        else None
                    ),
                    "actual_occupancy_rate": round(actual_rate, 4),
                    "kind": "historical",
                }
            )
            previous_counts.append(actual_count)
            previous_rates.append(actual_rate)

        latest_count = previous_counts[-window_hours:]
        latest_rate = previous_rates[-window_hours:]
        fallback_count = float(self.occupied_count)
        fallback_rate = self.occupancy_rate
        for offset in range(1, horizon_hours + 1):
            predicted_count = (
                sum(latest_count) / len(latest_count)
                if latest_count
                else fallback_count
            )
            predicted_rate = (
                sum(latest_rate) / len(latest_rate)
                if latest_rate
                else fallback_rate
            )
            predicted_count = min(float(self.capacity), max(0.0, predicted_count))
            predicted_rate = min(1.0, max(0.0, predicted_rate))
            points.append(
                {
                    "hour": (origin + timedelta(hours=offset)).isoformat(),
                    "forecast_occupied": round(predicted_count, 2),
                    "actual_occupied": None,
                    "forecast_occupancy_rate": round(predicted_rate, 4),
                    "actual_occupancy_rate": None,
                    "kind": "future",
                }
            )
            latest_count.append(predicted_count)
            latest_rate.append(predicted_rate)
            latest_count = latest_count[-window_hours:]
            latest_rate = latest_rate[-window_hours:]

        return {
            "method": "moving_average",
            "window_hours": window_hours,
            "history_hours": len(actuals),
            "horizon_hours": horizon_hours,
            "points": points,
        }

    def simulate_what_if(
        self,
        incoming_vehicles: int,
        blocked_slots: Iterable[str | int] = (),
        authorized: bool = True,
    ) -> dict[str, Any]:
        if isinstance(incoming_vehicles, bool) or not isinstance(incoming_vehicles, int):
            raise ValueError("incoming_vehicles must be a non-negative integer")
        if incoming_vehicles < 0:
            raise ValueError("incoming_vehicles must be a non-negative integer")
        if not isinstance(authorized, bool):
            raise ValueError("authorized must be a boolean")

        blocked_ids = {self._normalize_slot_id(slot) for slot in blocked_slots}
        occupied_blocked = [
            slot_id for slot_id in blocked_ids if self.slots[slot_id].occupied
        ]
        if occupied_blocked:
            raise ValueError(
                "occupied slots cannot be marked out of service: "
                + ", ".join(sorted(occupied_blocked))
            )

        statuses = {
            slot_id: (
                "occupied"
                if slot.occupied
                else "out_of_service"
                if slot_id in blocked_ids or slot.out_of_service
                else "free"
            )
            for slot_id, slot in self.slots.items()
        }
        operating_capacity = sum(
            status != "out_of_service" for status in statuses.values()
        )
        assignments: list[dict[str, Any]] = []
        if authorized:
            ordered = self._ordered_free_slots(ENTRANCE_COORDINATE, blocked_ids)
            for vehicle_number, slot in enumerate(
                ordered[:incoming_vehicles], start=1
            ):
                statuses[slot.slot_id] = "occupied"
                assignments.append(
                    {"vehicle": vehicle_number, "slot_id": slot.slot_id}
                )

        denied = incoming_vehicles - len(assignments)
        occupied_after = sum(status == "occupied" for status in statuses.values())
        available_after = sum(status == "free" for status in statuses.values())
        if assignments:
            barrier_decision = "open_for_authorized_entries_then_close"
        elif incoming_vehicles and not authorized:
            barrier_decision = "closed_unauthorized"
        elif incoming_vehicles and available_after == 0:
            barrier_decision = "closed_full"
        else:
            barrier_decision = "closed_no_demand"

        return {
            "incoming_vehicles": incoming_vehicles,
            "authorized": authorized,
            "blocked_slots": sorted(blocked_ids),
            "assignments": assignments,
            "admitted": len(assignments),
            "denied": denied,
            "capacity": operating_capacity,
            "occupied_count": occupied_after,
            "available": available_after,
            "occupancy_rate": (
                occupied_after / operating_capacity if operating_capacity else 0.0
            ),
            "full": available_after == 0,
            "barrier_state": "closed",
            "barrier_decision": barrier_decision,
            "map": [
                {
                    **self.slots[slot_id].to_dict(),
                    "status": statuses[slot_id],
                    "occupied": statuses[slot_id] == "occupied",
                    "out_of_service": statuses[slot_id] == "out_of_service",
                }
                for slot_id in self.slots
            ],
        }
