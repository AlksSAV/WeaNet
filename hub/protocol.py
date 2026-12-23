"""Разбор и валидация line-based JSON от узлов (этап C1).

Протокол описан в docs/ARCHITECTURE.md: одна JSON-строка на сообщение,
разделитель `\\n`. Поле `type` определяет набор полей: `wind`, `thp`.

Модуль намеренно не зависит от сети и времени: на вход — строка,
на выход — разобранное сообщение или ProtocolError. Это делает его
удобным для unit-тестов.
"""

from __future__ import annotations

import json
import math
from dataclasses import dataclass
from typing import Any

# Максимальная длина одной строки сообщения. Защита от мусора и
# случайного потока без переводов строк.
MAX_LINE = 2048

# Типы узлов и обязательные поля каждого типа.
REQUIRED_FIELDS: dict[str, tuple[str, ...]] = {
    "wind": ("v", "dir"),
    "thp": ("tc", "rh", "p"),
}

# Вещественные и целочисленные поля по типам. Необязательные поля
# проверяются на тип, только если присутствуют.
FLOAT_FIELDS: dict[str, tuple[str, ...]] = {
    "wind": ("v", "sd", "gust", "min", "max", "gf", "sig", "sv", "sv2", "ssin", "scos"),
    "thp": ("tc", "rh", "p", "tmin", "tmax", "pmin", "pmax", "st", "srh", "sp"),
}
INT_FIELDS: dict[str, tuple[str, ...]] = {
    "wind": ("dir", "gdir", "calm", "bft", "tout", "crc", "n", "t", "dir_samples"),
    "thp": ("tout", "crc", "n", "t"),
}

# Допустимые диапазоны для полей, где ошибка в единицах измерения
# означала бы испорченные данные.
RANGES: dict[str, tuple[float, float]] = {
    "dir": (0.0, 360.0),
    "gdir": (0.0, 360.0),
    "calm": (0.0, 100.0),
    "bft": (0.0, 12.0),
    "rh": (0.0, 100.0),
}


class ProtocolError(ValueError):
    """Сообщение не соответствует протоколу."""


@dataclass(frozen=True, slots=True)
class Reading:
    """Разобранное и провалидированное сообщение узла."""

    node_id: str
    type: str
    payload: dict[str, Any]


def _is_number(value: Any) -> bool:
    # bool — подкласс int, но это не число измерения.
    if isinstance(value, bool):
        return False
    return isinstance(value, (int, float))


def _check_fields(msg_type: str, data: dict[str, Any]) -> None:
    for field in REQUIRED_FIELDS[msg_type]:
        if field not in data:
            raise ProtocolError(f"{msg_type}: отсутствует обязательное поле {field!r}")

    for field in FLOAT_FIELDS[msg_type]:
        if field in data:
            value = data[field]
            if not _is_number(value):
                raise ProtocolError(f"{msg_type}: поле {field!r} должно быть числом")
            if not math.isfinite(float(value)):
                raise ProtocolError(f"{msg_type}: поле {field!r} не конечно ({value!r})")

    for field in INT_FIELDS[msg_type]:
        if field in data:
            value = data[field]
            if not _is_number(value):
                raise ProtocolError(f"{msg_type}: поле {field!r} должно быть числом")
            if isinstance(value, float) and not value.is_integer():
                raise ProtocolError(f"{msg_type}: поле {field!r} должно быть целым")

    for field, (low, high) in RANGES.items():
        if field in data:
            value = float(data[field])
            if not (low <= value <= high):
                raise ProtocolError(
                    f"{msg_type}: поле {field!r} вне диапазона {low}..{high} ({value})"
                )


def parse_line(raw: bytes | str) -> Reading:
    """Разобрать одну строку сообщения.

    Принимает bytes (как приходит из сокета) или str. Пустые строки и
    строки из одних пробелов игнорируются вызывающей стороной; здесь
    они считаются ошибкой протокола.
    """
    if isinstance(raw, (bytes, bytearray)):
        try:
            text = bytes(raw).decode("utf-8")
        except UnicodeDecodeError as exc:
            raise ProtocolError(f"не UTF-8: {exc}") from exc
    else:
        text = raw

    text = text.strip()
    if not text:
        raise ProtocolError("пустая строка")
    try:
        byte_length = len(text.encode("utf-8"))
    except UnicodeEncodeError as exc:
        raise ProtocolError(f"не UTF-8: {exc}") from exc
    if byte_length > MAX_LINE:
        raise ProtocolError(f"строка длиннее {MAX_LINE} байт")

    try:
        data = json.loads(text)
    except json.JSONDecodeError as exc:
        raise ProtocolError(f"невалидный JSON: {exc}") from exc

    if not isinstance(data, dict):
        raise ProtocolError("сообщение должно быть JSON-объектом")

    msg_type = data.get("type")
    if not isinstance(msg_type, str) or msg_type not in REQUIRED_FIELDS:
        raise ProtocolError(f"неизвестный или отсутствующий type: {msg_type!r}")

    node_id = data.get("id")
    if not isinstance(node_id, str) or not node_id:
        raise ProtocolError("отсутствует или пустой id узла")

    _check_fields(msg_type, data)

    return Reading(node_id=node_id, type=msg_type, payload=data)
