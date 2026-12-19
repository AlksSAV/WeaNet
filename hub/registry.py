"""Реестр узлов и обнаружение пропажи (этап C1).

Реестр хранит последнее состояние каждого узла в памяти процесса:
тип, IP, время последнего пакета и счётчик сообщений. Узел считается
offline, если с последнего пакета прошло больше `offline_timeout`.

Переходы online → offline отслеживаются методом `sweep()`: он
возвращает только те узлы, которые «пропали» именно сейчас, чтобы
сервер мог один раз залогировать событие.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from datetime import datetime, timezone
from typing import Any

from .protocol import Reading


def utcnow() -> datetime:
    """Текущее время в UTC.

    На хабе системное время синхронизируется chrony (NTP), поэтому
    достаточно системных часов — см. docs/HUB.md.
    """
    return datetime.now(timezone.utc)


@dataclass(slots=True)
class NodeState:
    """Состояние одного узла в реестре."""

    node_id: str
    type: str
    ip: str
    first_seen: datetime
    last_seen: datetime
    messages: int = 1
    last_payload: dict[str, Any] = field(default_factory=dict)
    online: bool = True

    def age_seconds(self, now: datetime) -> float:
        return (now - self.last_seen).total_seconds()


class NodeRegistry:
    """In-memory реестр узлов с детектом пропажи по таймауту."""

    def __init__(self, offline_timeout: float = 30.0) -> None:
        if offline_timeout <= 0:
            raise ValueError("offline_timeout должен быть > 0")
        self.offline_timeout = float(offline_timeout)
        self._nodes: dict[str, NodeState] = {}

    def update(
        self, reading: Reading, ip: str, now: datetime | None = None
    ) -> tuple[NodeState, bool]:
        """Обновить состояние узла по принятому сообщению.

        Возвращает (состояние, became_online) — второй флаг истинен,
        если узел был offline и снова прислал данные.
        """
        now = now or utcnow()
        state = self._nodes.get(reading.node_id)
        became_online = False

        if state is None:
            state = NodeState(
                node_id=reading.node_id,
                type=reading.type,
                ip=ip,
                first_seen=now,
                last_seen=now,
                messages=1,
                last_payload=reading.payload,
                online=True,
            )
            self._nodes[reading.node_id] = state
        else:
            if not state.online:
                became_online = True
            state.type = reading.type
            state.ip = ip
            state.last_seen = now
            state.messages += 1
            state.last_payload = reading.payload
            state.online = True

        return state, became_online

    def sweep(self, now: datetime | None = None) -> list[NodeState]:
        """Пометить пропавшие узлы offline.

        Возвращает узлы, которые были online и только что пропали.
        """
        now = now or utcnow()
        dropped: list[NodeState] = []
        for state in self._nodes.values():
            if state.online and state.age_seconds(now) > self.offline_timeout:
                state.online = False
                dropped.append(state)
        return dropped

    def get(self, node_id: str) -> NodeState | None:
        return self._nodes.get(node_id)

    def all(self) -> list[NodeState]:
        return list(self._nodes.values())

    def online(self, now: datetime | None = None) -> list[NodeState]:
        now = now or utcnow()
        return [s for s in self._nodes.values() if s.age_seconds(now) <= self.offline_timeout]

    def __len__(self) -> int:
        return len(self._nodes)
