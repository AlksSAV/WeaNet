"""WeaNet hub — приём и хранение телеметрии от узлов по TCP.

Этап C1: транспорт и приём данных — парсинг line-based JSON, метка
времени, реестр узлов, обнаружение пропажи узла (protocol.py, registry.py,
server.py). Этап C2: хранилище PostgreSQL + TimescaleDB — PostgresSink,
apply_schema (storage.py), схема в db/schema.sql. Вычисления — этап C3.
"""

__version__ = "0.2.0"
