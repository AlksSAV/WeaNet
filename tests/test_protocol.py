"""Тесты разбора протокола (этап C1)."""

from __future__ import annotations

import json

import pytest

from hub.protocol import MAX_LINE, ProtocolError, parse_line


def _wind(**over: object) -> str:
    msg = {"id": "wind-01", "type": "wind", "v": 2.25, "dir": 21}
    msg.update(over)
    return json.dumps(msg)


def _thp(**over: object) -> str:
    msg = {"id": "thp-01", "type": "thp", "tc": 21.5, "rh": 45.2, "p": 1013.2}
    msg.update(over)
    return json.dumps(msg)


def test_wind_minimal() -> None:
    reading = parse_line(_wind())
    assert reading.node_id == "wind-01"
    assert reading.type == "wind"
    assert reading.payload["v"] == 2.25


def test_thp_minimal() -> None:
    reading = parse_line(_thp())
    assert reading.node_id == "thp-01"
    assert reading.type == "thp"


def test_accepts_bytes() -> None:
    reading = parse_line(_wind().encode("utf-8") + b"\n")
    assert reading.node_id == "wind-01"


def test_wind_full_payload() -> None:
    reading = parse_line(
        _wind(
            sd=0.41,
            gust=3.4,
            min=0.1,
            max=4.2,
            gdir=25,
            gf=1.51,
            calm=10,
            bft=2,
            sig=8.5,
            sv=22.5,
            sv2=58.1,
            ssin=3.21,
            scos=-8.75,
            dir_samples=8,
            tout=0,
            crc=0,
            n=10,
            t=12345,
        )
    )
    assert reading.payload["sv"] == 22.5
    assert reading.payload["n"] == 10
    assert reading.payload["dir_samples"] == 8


def test_rejects_invalid_json() -> None:
    with pytest.raises(ProtocolError):
        parse_line("{not json}")


def test_rejects_non_object() -> None:
    with pytest.raises(ProtocolError):
        parse_line("[1, 2, 3]")


def test_rejects_empty() -> None:
    with pytest.raises(ProtocolError):
        parse_line("   ")


def test_rejects_unknown_type() -> None:
    with pytest.raises(ProtocolError):
        parse_line(json.dumps({"id": "x", "type": "rain", "v": 1}))


def test_rejects_missing_type() -> None:
    with pytest.raises(ProtocolError):
        parse_line(json.dumps({"id": "x", "v": 1}))


def test_rejects_missing_id() -> None:
    with pytest.raises(ProtocolError):
        parse_line(json.dumps({"type": "wind", "v": 1, "dir": 2}))


def test_rejects_empty_id() -> None:
    with pytest.raises(ProtocolError):
        parse_line(json.dumps({"id": "", "type": "wind", "v": 1, "dir": 2}))


def test_rejects_missing_required_field() -> None:
    with pytest.raises(ProtocolError):
        parse_line(json.dumps({"id": "x", "type": "wind", "v": 1}))


@pytest.mark.parametrize("value", ["NaN", "Infinity", "-Infinity"])
def test_rejects_non_finite(value: str) -> None:
    raw = '{"id":"x","type":"wind","v":%s,"dir":10}' % value
    with pytest.raises(ProtocolError):
        parse_line(raw)


def test_rejects_non_numeric_field() -> None:
    with pytest.raises(ProtocolError):
        parse_line(_wind(v="2.25"))


def test_rejects_bool_as_number() -> None:
    with pytest.raises(ProtocolError):
        parse_line(_wind(v=True))


def test_rejects_out_of_range_direction() -> None:
    with pytest.raises(ProtocolError):
        parse_line(_wind(dir=361))


def test_rejects_out_of_range_beaufort() -> None:
    with pytest.raises(ProtocolError):
        parse_line(_wind(bft=13))


def test_rejects_out_of_range_humidity() -> None:
    with pytest.raises(ProtocolError):
        parse_line(_thp(rh=101))


def test_accepts_integral_float_for_int_field() -> None:
    reading = parse_line(_wind(n=10.0))
    assert reading.payload["n"] == 10.0


def test_rejects_fractional_int_field() -> None:
    with pytest.raises(ProtocolError):
        parse_line(_wind(n=10.5))


def test_rejects_overlong_line() -> None:
    with pytest.raises(ProtocolError):
        parse_line("x" * (MAX_LINE + 1))


def test_rejects_overlong_utf8_line_by_bytes() -> None:
    with pytest.raises(ProtocolError):
        parse_line('{"id":"' + ("ж" * 1100) + '"}')


def test_rejects_unpaired_utf8_surrogate() -> None:
    with pytest.raises(ProtocolError):
        parse_line('{"id":"\\ud800"}')


# ---- Строки ровно в том виде, в каком их печатают прошивки узлов ----
# (snprintf в firmware/rp2040-eth-node и firmware/rp2040-eth-node-thp).
# Если формат прошивки разъедется с парсером — тест упадёт здесь, а не
# на живой сети.


def test_device_line_wind_exact() -> None:
    line = (
        '{"id":"wind-01","type":"wind","v":2.25,"dir":21,"sd":0.41,'
        '"gust":3.40,"min":0.10,"max":4.20,"gdir":25,"gf":1.51,"calm":10,'
        '"bft":2,"sig":8.5,"sv":22.50,"sv2":58.10,"ssin":3.210000,'
        '"scos":-8.750000,"dir_samples":8,"tout":0,"crc":0,"n":10,"t":12345}'
    )
    reading = parse_line(line)
    assert reading.type == "wind"
    assert reading.payload["sv"] == 22.5


def test_device_line_wind_calm_period() -> None:
    """Период без ответа датчика: n=0, ошибки ненулевые — сообщение валидно."""
    line = (
        '{"id":"wind-01","type":"wind","v":0.00,"dir":210,"sd":0.00,'
        '"gust":0.00,"min":0.00,"max":0.00,"gdir":0.00,"gf":0.00,"calm":0,'
        '"bft":0,"sig":180.0,"sv":0.00,"sv2":0.00,"ssin":0.000000,'
        '"scos":0.000000,"dir_samples":0,"tout":30,"crc":0,"n":0,"t":12345}'
    )
    reading = parse_line(line)
    assert reading.payload["n"] == 0
    assert reading.payload["tout"] == 30


def test_device_line_thp_exact() -> None:
    line = (
        '{"id":"thp-01","type":"thp","tc":21.50,"rh":45.2,"p":1013.20,'
        '"tmin":21.10,"tmax":21.90,"pmin":1012.90,"pmax":1013.50,'
        '"st":215.000,"srh":452.000,"sp":10132.000,"tout":0,"crc":0,'
        '"n":10,"t":12345}'
    )
    reading = parse_line(line)
    assert reading.type == "thp"
    assert reading.payload["sp"] == 10132.0
