"""Тесты реестра узлов (этап C1)."""

from __future__ import annotations

import json
from datetime import timedelta

from hub.protocol import Reading, parse_line
from hub.registry import NodeRegistry, utcnow


def _reading(node_id: str = "wind-01", msg_type: str = "wind") -> Reading:
    if msg_type == "wind":
        raw = json.dumps({"id": node_id, "type": "wind", "v": 1.0, "dir": 10})
    else:
        raw = json.dumps({"id": node_id, "type": "thp", "tc": 20.0, "rh": 40.0, "p": 1000.0})
    return parse_line(raw)


def test_first_message_registers_online() -> None:
    reg = NodeRegistry()
    state, became_online = reg.update(_reading(), "192.168.50.11")
    assert state.online is True
    assert became_online is False
    assert state.messages == 1
    assert len(reg) == 1


def test_repeat_message_increments_counter() -> None:
    reg = NodeRegistry()
    reg.update(_reading(), "192.168.50.11")
    state, _ = reg.update(_reading(), "192.168.50.11")
    assert state.messages == 2


def test_sweep_marks_offline_after_timeout() -> None:
    reg = NodeRegistry(offline_timeout=10.0)
    t0 = utcnow()
    reg.update(_reading(), "192.168.50.11", now=t0)

    assert reg.sweep(now=t0 + timedelta(seconds=5)) == []
    dropped = reg.sweep(now=t0 + timedelta(seconds=11))
    assert [s.node_id for s in dropped] == ["wind-01"]
    assert reg.get("wind-01").online is False


def test_sweep_reports_transition_once() -> None:
    reg = NodeRegistry(offline_timeout=10.0)
    t0 = utcnow()
    reg.update(_reading(), "192.168.50.11", now=t0)

    assert len(reg.sweep(now=t0 + timedelta(seconds=11))) == 1
    assert reg.sweep(now=t0 + timedelta(seconds=20)) == []


def test_node_comes_back_online() -> None:
    reg = NodeRegistry(offline_timeout=10.0)
    t0 = utcnow()
    reg.update(_reading(), "192.168.50.11", now=t0)
    reg.sweep(now=t0 + timedelta(seconds=11))

    state, became_online = reg.update(
        _reading(), "192.168.50.11", now=t0 + timedelta(seconds=12)
    )
    assert became_online is True
    assert state.online is True


def test_multiple_nodes_independent() -> None:
    reg = NodeRegistry(offline_timeout=10.0)
    t0 = utcnow()
    reg.update(_reading("wind-01"), "192.168.50.11", now=t0)
    reg.update(_reading("thp-01", "thp"), "192.168.50.21", now=t0)

    dropped = reg.sweep(now=t0 + timedelta(seconds=11))
    assert {s.node_id for s in dropped} == {"wind-01", "thp-01"}
    assert len(reg) == 2
    assert reg.online(now=t0 + timedelta(seconds=11)) == []


def test_update_refreshes_last_seen() -> None:
    reg = NodeRegistry(offline_timeout=10.0)
    t0 = utcnow()
    reg.update(_reading(), "192.168.50.11", now=t0)
    reg.update(_reading(), "192.168.50.11", now=t0 + timedelta(seconds=8))
    # 15 секунд от первого пакета, но только 7 от последнего — узел жив.
    assert reg.sweep(now=t0 + timedelta(seconds=15)) == []


def test_invalid_timeout_rejected() -> None:
    try:
        NodeRegistry(offline_timeout=0)
    except ValueError:
        return
    raise AssertionError("ожидался ValueError")
