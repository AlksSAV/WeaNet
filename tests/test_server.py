"""Тесты TCP-сервера хаба (этап C1)."""

from __future__ import annotations

import asyncio
import json

from hub.server import HubServer, JsonlSink


async def _wait_until(predicate, timeout: float = 3.0) -> None:
    loop = asyncio.get_running_loop()
    start = loop.time()
    while not predicate():
        if loop.time() - start > timeout:
            raise AssertionError("условие не выполнилось за отведённое время")
        await asyncio.sleep(0.01)


def _wind_line(node_id: str = "wind-01", v: float = 2.5, direction: int = 180) -> bytes:
    msg = {"id": node_id, "type": "wind", "v": v, "dir": direction}
    return (json.dumps(msg) + "\n").encode()


def test_accepts_message_and_counts_errors() -> None:
    async def scenario() -> None:
        server = HubServer(host="127.0.0.1", port=0)
        await server.start()
        try:
            _, writer = await asyncio.open_connection("127.0.0.1", server.bound_port)
            writer.write(_wind_line())
            writer.write(b"garbage\n")
            writer.write(b"\n")  # пустая строка допустима
            await writer.drain()
            await _wait_until(
                lambda: server.messages_received == 1 and server.parse_errors == 1
            )
            writer.close()
            await writer.wait_closed()
        finally:
            await server.stop()

        state = server.registry.get("wind-01")
        assert state is not None
        assert state.messages == 1
        assert state.online is True
        assert state.ip == "127.0.0.1"

    asyncio.run(scenario())


def test_two_nodes_in_parallel() -> None:
    async def scenario() -> None:
        server = HubServer(host="127.0.0.1", port=0)
        await server.start()
        try:
            _, w1 = await asyncio.open_connection("127.0.0.1", server.bound_port)
            _, w2 = await asyncio.open_connection("127.0.0.1", server.bound_port)
            w1.write(_wind_line("wind-01"))
            thp = {"id": "thp-01", "type": "thp", "tc": 20.0, "rh": 50.0, "p": 1005.0}
            w2.write((json.dumps(thp) + "\n").encode())
            await w1.drain()
            await w2.drain()
            await _wait_until(lambda: server.messages_received == 2)
            w1.close()
            w2.close()
            await w1.wait_closed()
            await w2.wait_closed()
        finally:
            await server.stop()

        assert len(server.registry) == 2
        assert server.registry.get("thp-01").type == "thp"

    asyncio.run(scenario())


def test_jsonl_sink_writes_records(tmp_path) -> None:
    path = tmp_path / "data" / "measurements.jsonl"

    async def scenario() -> None:
        sink = JsonlSink(path)
        server = HubServer(host="127.0.0.1", port=0, sink=sink)
        await server.start()
        try:
            _, writer = await asyncio.open_connection("127.0.0.1", server.bound_port)
            writer.write(_wind_line())
            await writer.drain()
            await _wait_until(lambda: server.messages_received == 1)
            writer.close()
            await writer.wait_closed()
        finally:
            await server.stop()
            sink.close()

    asyncio.run(scenario())

    lines = path.read_text(encoding="utf-8").splitlines()
    assert len(lines) == 1
    record = json.loads(lines[0])
    assert record["id"] == "wind-01"
    assert record["_node_type"] == "wind"
    assert record["_ip"] == "127.0.0.1"
    assert "_received_at" in record


def test_node_goes_offline_after_timeout() -> None:
    async def scenario() -> None:
        server = HubServer(
            host="127.0.0.1", port=0, offline_timeout=0.1, sweep_interval=0.03
        )
        await server.start()
        try:
            _, writer = await asyncio.open_connection("127.0.0.1", server.bound_port)
            writer.write(_wind_line())
            await writer.drain()
            await _wait_until(lambda: server.messages_received == 1)
            writer.close()
            await writer.wait_closed()

            await _wait_until(lambda: server.registry.get("wind-01").online is False)
        finally:
            await server.stop()

    asyncio.run(scenario())
