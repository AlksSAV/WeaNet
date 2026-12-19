"""Asyncio TCP-сервер приёма телеметрии (этап C1).

Один сервер принимает несколько узлов одновременно. Каждое сообщение —
одна JSON-строка, разделитель `\\n` (см. docs/ARCHITECTURE.md).
Сервер:

* разбирает и валидирует сообщение (hub.protocol);
* ставит метку времени приёма (системные часы, синхронизированные chrony);
* обновляет реестр узлов (hub.registry);
* передаёт принятую запись в приёмник (sink) — по умолчанию JSONL-файл.

Хранение истории в БД и вычисления — этапы C2/C3; здесь только приём.
"""

from __future__ import annotations

import asyncio
import json
import logging
from datetime import datetime
from pathlib import Path
from typing import Any, Protocol

from .protocol import MAX_LINE, ProtocolError, Reading, parse_line
from .registry import NodeRegistry, NodeState, utcnow

log = logging.getLogger("weanet.hub")


class MessageSink(Protocol):
    """Приёмник принятых записей. C2 заменит его на запись в TimescaleDB."""

    def write(
        self,
        reading: Reading,
        state: NodeState,
        received_at: datetime,
        ip: str,
    ) -> None: ...

    def mark_offline(self, state: NodeState) -> None: ...


class NullSink:
    """Ничего не делает — для тестов и запуска «вхолостую»."""

    def write(
        self,
        reading: Reading,
        state: NodeState,
        received_at: datetime,
        ip: str,
    ) -> None:
        return None

    def mark_offline(self, state: NodeState) -> None:
        return None


class JsonlSink:
    """Пишет каждую принятую запись отдельной строкой JSON в файл.

    Временное хранилище до появления PostgreSQL/TimescaleDB (C2).
    Строка содержит исходный payload и служебные поля `_received_at`,
    `_ip`, `_node_type`.
    """

    def __init__(self, path: str | Path) -> None:
        self.path = Path(path)
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self._fh = self.path.open("a", encoding="utf-8")

    def write(
        self,
        reading: Reading,
        state: NodeState,
        received_at: datetime,
        ip: str,
    ) -> None:
        record: dict[str, Any] = {
            **reading.payload,
            "_node_type": reading.type,
            "_received_at": received_at.isoformat(),
            "_ip": ip,
        }
        self._fh.write(json.dumps(record, ensure_ascii=False) + "\n")
        self._fh.flush()

    def mark_offline(self, state: NodeState) -> None:
        """JSONL-файл хранит только поток сообщений; offline не пишем."""
        return None

    def close(self) -> None:
        if not self._fh.closed:
            self._fh.close()


class HubServer:
    """TCP-сервер хаба: приём узлов, реестр, детект пропажи."""

    def __init__(
        self,
        host: str = "0.0.0.0",
        port: int = 5000,
        *,
        offline_timeout: float = 30.0,
        sweep_interval: float = 5.0,
        sink: MessageSink | None = None,
        registry: NodeRegistry | None = None,
    ) -> None:
        self.host = host
        self.port = port
        self.registry = registry or NodeRegistry(offline_timeout=offline_timeout)
        self.sink: MessageSink = sink or NullSink()
        self.sweep_interval = sweep_interval
        self._server: asyncio.AbstractServer | None = None
        self._sweeper: asyncio.Task[None] | None = None
        self.messages_received = 0
        self.parse_errors = 0

    # ---- жизненный цикл ----

    @property
    def bound_port(self) -> int:
        """Фактический TCP-порт (важен при port=0)."""
        if self._server is None or not self._server.sockets:
            raise RuntimeError("сервер не запущен")
        return int(self._server.sockets[0].getsockname()[1])

    async def start(self) -> None:
        self._server = await asyncio.start_server(
            self._handle_client,
            self.host,
            self.port,
            limit=MAX_LINE * 2,
        )
        self._sweeper = asyncio.create_task(self._sweep_loop())
        sockets = ", ".join(str(s.getsockname()) for s in self._server.sockets or [])
        log.info("TCP-сервер слушает %s", sockets)

    async def serve_forever(self) -> None:
        if self._server is None:
            await self.start()
        assert self._server is not None
        async with self._server:
            await self._server.serve_forever()

    async def stop(self) -> None:
        if self._sweeper is not None:
            self._sweeper.cancel()
            try:
                await self._sweeper
            except asyncio.CancelledError:
                pass
            self._sweeper = None
        if self._server is not None:
            self._server.close()
            await self._server.wait_closed()
            self._server = None

    # ---- обработка ----

    async def _handle_client(
        self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter
    ) -> None:
        peer = writer.get_extra_info("peername")
        ip = peer[0] if peer else "?"
        log.info("узел подключился: %s", ip)
        try:
            while True:
                try:
                    line = await reader.readline()
                except (ValueError, asyncio.LimitOverrunError):
                    log.warning("%s: строка длиннее лимита, соединение закрыто", ip)
                    break
                if not line:
                    break  # EOF
                if not line.strip():
                    continue  # пустые строки между сообщениями допустимы

                received_at = utcnow()
                try:
                    reading = parse_line(line)
                except ProtocolError as exc:
                    self.parse_errors += 1
                    log.warning("%s: отброшено сообщение: %s", ip, exc)
                    continue

                state, became_online = self.registry.update(reading, ip, received_at)
                self.messages_received += 1
                if became_online:
                    log.info("узел снова online: %s (%s)", reading.node_id, ip)

                try:
                    self.sink.write(reading, state, received_at, ip)
                except Exception:  # приёмник не должен ронять соединение
                    log.exception("ошибка приёмника при записи от %s", reading.node_id)
        except (ConnectionError, asyncio.IncompleteReadError) as exc:
            log.info("узел %s отключился: %s", ip, exc)
        finally:
            writer.close()
            try:
                await writer.wait_closed()
            except (ConnectionError, OSError):
                pass
            log.info("соединение закрыто: %s", ip)

    async def _sweep_loop(self) -> None:
        while True:
            await asyncio.sleep(self.sweep_interval)
            for state in self.registry.sweep():
                log.warning(
                    "узел offline: %s (последний пакет %.0f c назад)",
                    state.node_id,
                    state.age_seconds(utcnow()),
                )
                try:
                    self.sink.mark_offline(state)
                except Exception:  # приёмник не должен ронять sweeper
                    log.exception(
                        "ошибка приёмника при пометке offline %s", state.node_id
                    )
