"""Хранилище хаба: PostgreSQL + TimescaleDB (этап C2).

Содержит:

* `PostgresSink` — приёмник сообщений для `hub.server.HubServer`: пишет
  сырые 10-секундные агрегаты в гипертаблицу `weanet.measurements`,
  обновляет реестр узлов `weanet.nodes` и помечает узел offline;
* `reading_row()` — отображение разобранного сообщения в строку таблицы;
* `apply_schema()` — применение `db/schema.sql` (идемпотентно).

Запись выполняется фоновым потоком: `write()` только кладёт запись в
очередь и не блокирует asyncio-цикл сервера даже при недоступной БД.
Поток пишет батчами (не чаще `flush_interval`), при ошибке переподключается
и повторяет неуспешный батч без потери записей. При переполнении очереди
новые записи отбрасываются со счётчиком `dropped`. При завершении работы
принятые из очереди записи сбрасываются в БД до остановки потока.
"""

from __future__ import annotations

import logging
import queue
import threading
import time
from dataclasses import dataclass
from datetime import datetime
from pathlib import Path
from typing import Any, Callable

from .protocol import Reading
from .registry import NodeState

log = logging.getLogger("weanet.hub.storage")

DEFAULT_SCHEMA_PATH = Path(__file__).resolve().parent.parent / "db" / "schema.sql"

# Колонки weanet.measurements в порядке вставки (кроме ip — у неё
# явное приведение ::inet в SQL).
COLUMNS: tuple[str, ...] = (
    "time", "node_id", "type", "ip",
    "v", "dir", "sd", "sig", "gust", "gdir", "vmin", "vmax", "gf", "calm", "bft",
    "sv", "sv2", "ssin", "scos", "dir_samples",
    "tc", "rh", "p", "tmin", "tmax", "pmin", "pmax", "st", "srh", "sp",
    "n", "tout", "crc", "uptime", "payload",
)

# Переименования «поле протокола → колонка БД».
RENAMES: dict[str, str] = {
    "min": "vmin",
    "max": "vmax",
    "t": "uptime",
}

# ON CONFLICT DO NOTHING делает повтор батча после неясного обрыва
# соединения безопасным (ключ — node_id + время приёма).
_INSERT_MEASUREMENTS = (
    "INSERT INTO {schema}.measurements ({columns}) VALUES ({values}) "
    "ON CONFLICT (node_id, time) DO NOTHING"
)

_NODES_UPSERT = """
INSERT INTO {schema}.nodes
    (node_id, type, ip, first_seen, last_seen, messages, online, last_payload)
VALUES (%s, %s, %s::inet, %s, %s, %s, %s, %s)
ON CONFLICT (node_id) DO UPDATE SET
    type         = EXCLUDED.type,
    ip           = EXCLUDED.ip,
    last_seen    = EXCLUDED.last_seen,
    messages     = EXCLUDED.messages,
    online       = EXCLUDED.online,
    last_payload = EXCLUDED.last_payload
"""

_NODE_OFFLINE = "UPDATE {schema}.nodes SET online = false WHERE node_id = %s"


def reading_row(
    reading: Reading, received_at: datetime, ip: str
) -> tuple[Any, ...]:
    """Строка таблицы measurements для разобранного сообщения.

    Поля, которых нет в сообщении, остаются NULL — так wind- и thp-строки
    живут в одной гипертаблице. Полный payload сохраняется целиком.
    """
    values: dict[str, Any] = {col: None for col in COLUMNS}
    values["time"] = received_at
    values["node_id"] = reading.node_id
    values["type"] = reading.type
    values["ip"] = ip or None
    values["payload"] = reading.payload

    for field, value in reading.payload.items():
        if field in ("id", "type"):
            continue
        column = RENAMES.get(field, field)
        if column in values:
            values[column] = value

    return tuple(values[col] for col in COLUMNS)


@dataclass(slots=True)
class _Job:
    kind: str  # "reading" | "offline"
    row: tuple[Any, ...] = ()
    node_row: tuple[Any, ...] = ()
    node_id: str = ""


_STOP = object()


class PostgresSink:
    """Приёмник сообщений хаба в PostgreSQL + TimescaleDB."""

    def __init__(
        self,
        dsn: str,
        *,
        schema: str = "weanet",
        batch_size: int = 100,
        flush_interval: float = 1.0,
        connect_timeout: float = 5.0,
        max_queue: int = 10_000,
        retry_delays: tuple[float, ...] = (2.0, 4.0),
        connect_factory: Callable[[], Any] | None = None,
    ) -> None:
        self.dsn = dsn
        self.schema = schema
        self.batch_size = batch_size
        self.flush_interval = flush_interval
        self.connect_timeout = connect_timeout
        self.retry_delays = retry_delays
        self._connect_factory = connect_factory

        placeholders = ", ".join(
            "%s::inet" if col == "ip" else "%s" for col in COLUMNS
        )
        self._insert_sql = _INSERT_MEASUREMENTS.format(
            schema=schema,
            columns=", ".join(COLUMNS),
            values=placeholders,
        )
        self._nodes_sql = _NODES_UPSERT.format(schema=schema)
        self._offline_sql = _NODE_OFFLINE.format(schema=schema)

        self._queue: queue.Queue[Any] = queue.Queue(maxsize=max_queue)
        self._conn: Any = None
        self._closed = False
        self._closing = threading.Event()

        # Счётчики для наблюдаемости и тестов.
        self.written = 0      # успешно записанных строк measurements
        self.offline_marks = 0
        self.dropped = 0      # отброшено из-за переполнения очереди
        self.failed_batches = 0
        self.last_error: Exception | None = None

        self._thread = threading.Thread(
            target=self._run, name="weanet-pg-writer", daemon=True
        )
        self._thread.start()

    # ---- интерфейс MessageSink ----

    def write(
        self,
        reading: Reading,
        state: NodeState,
        received_at: datetime,
        ip: str,
    ) -> None:
        node_row = (
            state.node_id,
            state.type,
            ip or None,
            state.first_seen,
            state.last_seen,
            state.messages,
            state.online,
            reading.payload,
        )
        self._put(_Job("reading", row=reading_row(reading, received_at, ip), node_row=node_row))

    def mark_offline(self, state: NodeState) -> None:
        self._put(_Job("offline", node_id=state.node_id))

    def close(self, timeout: float = 10.0) -> None:
        if self._closed:
            return
        self._closed = True
        self._closing.set()

        # Сигнал остановки ставится в конец очереди без вытеснения записей:
        # поток успевает обработать все уже принятые записи до завершения.
        try:
            self._queue.put(_STOP, timeout=max(0.0, timeout))
        except queue.Full:
            log.warning("не удалось поставить PostgreSQL-поток на остановку: очередь переполнена")
        self._thread.join(timeout=timeout)

    # ---- фоновая запись ----

    def _put(self, job: _Job) -> None:
        if self._closed:
            self.dropped += 1
            return
        try:
            self._queue.put_nowait(job)
        except queue.Full:
            self.dropped += 1
            if self.dropped == 1 or self.dropped % 100 == 0:
                log.warning(
                    "очередь PostgreSQL переполнена: отброшено %d записей",
                    self.dropped,
                )

    def _connect(self) -> Any:
        if self._connect_factory is not None:
            return self._connect_factory()
        import psycopg  # ленивый импорт: модуль работает и без psycopg

        return psycopg.connect(self.dsn, connect_timeout=self.connect_timeout)

    def _ensure_conn(self) -> Any:
        if self._conn is None:
            self._conn = self._connect()
        return self._conn

    def _reset_conn(self) -> None:
        conn, self._conn = self._conn, None
        if conn is not None:
            try:
                conn.close()
            except Exception:  # соединение уже сломано
                pass

    def _run(self) -> None:
        try:
            pending: list[_Job] = []
            while True:
                if pending:
                    batch = pending
                else:
                    item = self._queue.get()
                    if item is _STOP:
                        break

                    batch = [item]
                stopping = False
                deadline = time.monotonic() + self.flush_interval
                while not pending and len(batch) < self.batch_size:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        break
                    try:
                        nxt = self._queue.get(timeout=remaining)
                    except queue.Empty:
                        break
                    if nxt is _STOP:
                        stopping = True
                        break
                    batch.append(nxt)

                if not self._write_batch(batch):
                    pending = batch
                    self._wait_before_retry()
                    continue
                pending = []
                if self._closing.is_set() and self._queue.empty():
                    break
                if stopping:
                    break
        finally:
            self._reset_conn()

    def _wait_before_retry(self) -> None:
        delay = self.retry_delays[0] if self.retry_delays else 1.0
        time.sleep(delay)

    def _write_batch(self, batch: list[_Job]) -> bool:
        readings = [job for job in batch if job.kind == "reading"]
        offline = [job for job in batch if job.kind == "offline"]

        for attempt in (1, 2, 3):
            try:
                conn = self._ensure_conn()
                with conn.cursor() as cur:
                    if readings:
                        cur.executemany(
                            self._insert_sql, [job.row for job in readings]
                        )
                        cur.executemany(
                            self._nodes_sql, [job.node_row for job in readings]
                        )
                    for job in offline:
                        cur.execute(self._offline_sql, (job.node_id,))
                conn.commit()
                self.written += len(readings)
                self.offline_marks += len(offline)
                return True
            except Exception as exc:  # noqa: BLE001 — поток не должен умирать
                self.last_error = exc
                log.warning(
                    "запись в PostgreSQL не удалась (попытка %d/3): %s",
                    attempt,
                    exc,
                )
                self._reset_conn()
                if attempt < 3:
                    delay = self.retry_delays[min(attempt - 1, len(self.retry_delays) - 1)]
                    time.sleep(delay)

        self.failed_batches += 1
        log.error(
            "батч из %d записей не записан после 3 попыток; будет удержан и повторён: %s",
            len(batch),
            self.last_error,
        )
        return False


def apply_schema(dsn: str, schema_path: str | Path | None = None) -> None:
    """Применить db/schema.sql к базе (скрипт идемпотентный).

    Требует прав на CREATE EXTENSION timescaledb и CREATE SCHEMA.
    """
    path = Path(schema_path) if schema_path else DEFAULT_SCHEMA_PATH
    sql = path.read_text(encoding="utf-8")

    import psycopg

    with psycopg.connect(dsn, autocommit=True) as conn:
        conn.execute(sql)
    log.info("схема применена из %s", path)