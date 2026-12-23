"""Тесты хранилища PostgreSQL/TimescaleDB (этап C2).

PostgreSQL в тестовом окружении нет, поэтому проверяются:

* отображение сообщения протокола в строку таблицы (`reading_row`);
* работа `PostgresSink` с подставным соединением (батчи, upsert узлов,
  пометка offline, повторы после ошибки, переполнение очереди);
* вызов `mark_offline` сервером при пропаже узла;
* состав `db/schema.sql` (объекты TimescaleDB на месте).
"""

from __future__ import annotations

import asyncio
import json
import threading
from datetime import datetime, timezone
from pathlib import Path

from hub.protocol import Reading, parse_line
from hub.registry import NodeRegistry, NodeState
from hub.server import HubServer
from hub.storage import (
    COLUMNS,
    DEFAULT_SCHEMA_PATH,
    PostgresSink,
    reading_row,
)

DT = datetime(2026, 12, 12, 10, 0, tzinfo=timezone.utc)


class FakeCursor:
    def __init__(self, conn: "FakeConnection") -> None:
        self.conn = conn

    def __enter__(self) -> "FakeCursor":
        return self

    def __exit__(self, *exc: object) -> bool:
        return False

    def executemany(self, sql: str, params: list[tuple]) -> None:
        self.conn.log.append(("executemany", sql, [tuple(p) for p in params]))

    def execute(self, sql: str, params: tuple | None = None) -> None:
        self.conn.log.append(("execute", sql, params))


class FakeConnection:
    def __init__(self) -> None:
        self.log: list[tuple[str, str, object]] = []
        self.commits = 0
        self.closed = False

    def cursor(self) -> FakeCursor:
        return FakeCursor(self)

    def commit(self) -> None:
        self.commits += 1

    def close(self) -> None:
        self.closed = True


def _wind_reading(node_id: str = "wind-01") -> Reading:
    return parse_line(
        json.dumps(
            {
                "id": node_id,
                "type": "wind",
                "v": 2.5,
                "dir": 180,
                "min": 0.1,
                "max": 4.2,
                "t": 12345,
                "n": 10,
                "dir_samples": 8,
            }
        )
    )


def _state(reading: Reading, ip: str = "192.168.50.11") -> NodeState:
    reg = NodeRegistry()
    state, _ = reg.update(reading, ip, now=DT)
    return state


# ---- reading_row ----


def test_reading_row_maps_wind_fields() -> None:
    reading = _wind_reading()
    row = reading_row(reading, DT, "192.168.50.11")
    data = dict(zip(COLUMNS, row))

    assert data["time"] == DT
    assert data["node_id"] == "wind-01"
    assert data["type"] == "wind"
    assert data["ip"] == "192.168.50.11"
    assert data["v"] == 2.5
    assert data["dir"] == 180
    assert data["vmin"] == 0.1  # протокол: min
    assert data["vmax"] == 4.2  # протокол: max
    assert data["uptime"] == 12345  # протокол: t
    assert data["n"] == 10
    assert data["dir_samples"] == 8
    assert data["tc"] is None  # thp-поля пустые
    assert data["payload"]["id"] == "wind-01"


def test_reading_row_maps_thp_fields() -> None:
    reading = parse_line(
        json.dumps(
            {
                "id": "thp-01",
                "type": "thp",
                "tc": 21.5,
                "rh": 45.2,
                "p": 1013.2,
                "tmin": 21.1,
                "tmax": 21.9,
                "st": 215.0,
                "t": 100,
                "n": 10,
            }
        )
    )
    row = reading_row(reading, DT, "192.168.50.21")
    data = dict(zip(COLUMNS, row))

    assert data["tc"] == 21.5
    assert data["rh"] == 45.2
    assert data["p"] == 1013.2
    assert data["tmin"] == 21.1
    assert data["st"] == 215.0
    assert data["uptime"] == 100
    assert data["v"] is None  # wind-поля пустые


# ---- PostgresSink ----


def test_sink_writes_measurement_and_node_upsert() -> None:
    fake = FakeConnection()
    sink = PostgresSink(
        "postgresql://unused",
        flush_interval=0.01,
        connect_factory=lambda: fake,
    )
    try:
        reading = _wind_reading()
        state = _state(reading)
        sink.write(reading, state, DT, "192.168.50.11")
    finally:
        sink.close()

    assert sink.written == 1
    assert sink.failed_batches == 0
    assert fake.commits == 1
    assert fake.closed is True

    executemany = [e for e in fake.log if e[0] == "executemany"]
    assert len(executemany) == 2

    insert_sql, rows = executemany[0][1], executemany[0][2]
    assert "weanet.measurements" in insert_sql
    assert "%s::inet" in insert_sql
    assert len(rows) == 1
    data = dict(zip(COLUMNS, rows[0]))
    assert data["node_id"] == "wind-01"
    assert data["v"] == 2.5
    assert data["vmin"] == 0.1
    assert data["uptime"] == 12345

    nodes_sql, node_rows = executemany[1][1], executemany[1][2]
    assert "weanet.nodes" in nodes_sql
    assert "ON CONFLICT (node_id)" in nodes_sql
    assert node_rows[0][0] == "wind-01"


def test_sink_marks_node_offline() -> None:
    fake = FakeConnection()
    sink = PostgresSink(
        "postgresql://unused",
        flush_interval=0.01,
        connect_factory=lambda: fake,
    )
    try:
        state = _state(_wind_reading())
        sink.mark_offline(state)
    finally:
        sink.close()

    assert sink.offline_marks == 1
    updates = [
        e
        for e in fake.log
        if e[0] == "execute" and "UPDATE" in e[1] and "online = false" in e[1]
    ]
    assert len(updates) == 1
    assert updates[0][2] == ("wind-01",)


def test_sink_retries_after_connect_error() -> None:
    fake = FakeConnection()
    attempts = {"n": 0}

    def factory() -> FakeConnection:
        attempts["n"] += 1
        if attempts["n"] < 3:
            raise ConnectionError("db down")
        return fake

    sink = PostgresSink(
        "postgresql://unused",
        flush_interval=0.01,
        retry_delays=(0.01, 0.01),
        connect_factory=factory,
    )
    try:
        reading = _wind_reading()
        sink.write(reading, _state(reading), DT, "192.168.50.11")
    finally:
        sink.close()

    assert attempts["n"] == 3
    assert sink.written == 1
    assert sink.failed_batches == 0
    assert sink.last_error is not None


def test_sink_keeps_batch_until_database_recovers() -> None:
    fake = FakeConnection()
    attempts = {"n": 0}

    def factory() -> FakeConnection:
        attempts["n"] += 1
        if attempts["n"] <= 6:
            raise ConnectionError("db unavailable")
        return fake

    sink = PostgresSink(
        "postgresql://unused",
        flush_interval=0.01,
        retry_delays=(0.01, 0.01),
        connect_factory=factory,
    )
    try:
        reading = _wind_reading()
        sink.write(reading, _state(reading), DT, "192.168.50.11")
    finally:
        sink.close(timeout=2.0)

    assert sink.written == 1
    assert sink.failed_batches >= 1
    assert sink.last_error is not None


def test_sink_drops_when_queue_overflows() -> None:
    gate = threading.Event()
    started = threading.Event()
    fake = FakeConnection()

    def factory() -> FakeConnection:
        started.set()
        gate.wait(5.0)
        return fake

    sink = PostgresSink(
        "postgresql://unused",
        max_queue=1,
        batch_size=1,  # поток сразу уходит в factory и там блокируется
        flush_interval=0.01,
        connect_factory=factory,
    )
    try:
        reading = _wind_reading()
        state = _state(reading)
        # Первая запись уходит в поток, который зависает в factory.
        sink.write(reading, state, DT, "192.168.50.11")
        assert started.wait(2.0)

        # Очередь на 1 запись: первая влезает, последующие отбрасываются.
        for _ in range(5):
            sink.write(reading, state, DT, "192.168.50.11")
        assert sink.dropped > 0
    finally:
        gate.set()
        sink.close()

    assert sink.written >= 1


def test_sink_close_flushes_queued_readings() -> None:
    fake = FakeConnection()
    sink = PostgresSink(
        "postgresql://unused",
        flush_interval=0.01,
        connect_factory=lambda: fake,
    )

    reading = _wind_reading()
    state = _state(reading)
    for _ in range(3):
        sink.write(reading, state, DT, "192.168.50.11")

    sink.close(timeout=2.0)

    assert sink.written == 3
    assert sink.failed_batches == 0
    assert sink.dropped == 0

    sink.write(reading, state, DT, "192.168.50.11")
    assert sink.dropped == 1


# ---- интеграция с сервером ----


def test_hub_calls_mark_offline_on_sweep() -> None:
    class RecordingSink:
        def __init__(self) -> None:
            self.written = 0
            self.offline: list[str] = []

        def write(self, reading, state, received_at, ip) -> None:
            self.written += 1

        def mark_offline(self, state) -> None:
            self.offline.append(state.node_id)

    async def scenario() -> RecordingSink:
        sink = RecordingSink()
        server = HubServer(
            host="127.0.0.1",
            port=0,
            offline_timeout=0.1,
            sweep_interval=0.03,
            sink=sink,
        )
        await server.start()
        try:
            _, writer = await asyncio.open_connection("127.0.0.1", server.bound_port)
            writer.write(
                json.dumps({"id": "wind-01", "type": "wind", "v": 1.0, "dir": 10}).encode()
                + b"\n"
            )
            await writer.drain()
            loop = asyncio.get_running_loop()
            start = loop.time()
            while not sink.offline:
                if loop.time() - start > 3.0:
                    raise AssertionError("mark_offline не вызван")
                await asyncio.sleep(0.01)
            writer.close()
            await writer.wait_closed()
        finally:
            await server.stop()
        return sink

    sink = asyncio.run(scenario())
    assert sink.written == 1
    assert sink.offline == ["wind-01"]


# ---- схема ----


def test_schema_sql_contains_required_objects() -> None:
    sql = Path(DEFAULT_SCHEMA_PATH).read_text(encoding="utf-8")

    assert "CREATE EXTENSION IF NOT EXISTS timescaledb" in sql
    assert "create_hypertable(" in sql
    assert "timescaledb.continuous" in sql
    assert "add_compression_policy(" in sql
    assert "add_retention_policy(" in sql
    for name in (
        "wind_10min",
        "thp_10min",
        "wind_hour",
        "thp_hour",
        "wind_day",
        "thp_day",
    ):
        assert f"weanet.{name}" in sql
    assert "PRIMARY KEY (node_id, time)" in sql


def test_apply_schema_executes_file(monkeypatch, tmp_path) -> None:
    import pytest

    pytest.importorskip("psycopg")
    from hub.storage import apply_schema

    schema = tmp_path / "schema.sql"
    schema.write_text("SELECT 1;", encoding="utf-8")
    calls: list[str] = []

    class Conn:
        def __enter__(self) -> "Conn":
            return self

        def __exit__(self, *exc: object) -> bool:
            return False

        def execute(self, sql: str) -> None:
            calls.append(sql)

    monkeypatch.setattr("psycopg.connect", lambda *a, **kw: Conn())
    apply_schema("postgresql://unused", schema)
    assert calls == ["SELECT 1;"]