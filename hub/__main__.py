"""Точка входа хаба: `python -m hub` (этапы C1–C2).

Запускает TCP-сервер приёма телеметрии. Хранение истории: JSONL-файл
(`--jsonl`) или PostgreSQL + TimescaleDB (`--pg-dsn`, этап C2).
Схему БД можно применить при старте через `--pg-apply-schema`.
"""

from __future__ import annotations

import argparse
import asyncio
import logging
import signal

from .server import HubServer, JsonlSink
from .storage import DEFAULT_SCHEMA_PATH, PostgresSink, apply_schema


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="hub", description="WeaNet hub — приём телеметрии узлов по TCP"
    )
    parser.add_argument("--host", default="0.0.0.0", help="адрес прослушивания")
    parser.add_argument("--port", type=int, default=5000, help="TCP-порт (по умолчанию 5000)")
    parser.add_argument(
        "--offline-timeout",
        type=float,
        default=30.0,
        help="секунд без пакетов до пометки узла offline (по умолчанию 30)",
    )
    parser.add_argument(
        "--sweep-interval",
        type=float,
        default=5.0,
        help="период проверки пропавших узлов, с (по умолчанию 5)",
    )
    parser.add_argument(
        "--jsonl",
        default=None,
        metavar="PATH",
        help="писать принятые записи в JSONL-файл (по умолчанию не писать)",
    )
    parser.add_argument(
        "--pg-dsn",
        default=None,
        metavar="DSN",
        help=(
            "DSN PostgreSQL/TimescaleDB, например "
            "postgresql://weanet@localhost/weanet"
        ),
    )
    parser.add_argument(
        "--pg-apply-schema",
        nargs="?",
        const=str(DEFAULT_SCHEMA_PATH),
        default=None,
        metavar="PATH",
        help="применить db/schema.sql к базе перед стартом (идемпотентно)",
    )
    parser.add_argument(
        "--log-level",
        default="INFO",
        choices=["DEBUG", "INFO", "WARNING", "ERROR"],
        help="уровень логирования",
    )
    return parser


async def _run(args: argparse.Namespace) -> None:
    if args.pg_dsn:
        sink = PostgresSink(args.pg_dsn)
    elif args.jsonl:
        sink = JsonlSink(args.jsonl)
    else:
        sink = None

    server = HubServer(
        host=args.host,
        port=args.port,
        offline_timeout=args.offline_timeout,
        sweep_interval=args.sweep_interval,
        sink=sink,
    )

    stop = asyncio.Event()

    loop = asyncio.get_running_loop()
    for sig in (signal.SIGINT, signal.SIGTERM):
        try:
            loop.add_signal_handler(sig, stop.set)
        except NotImplementedError:
            # Windows: add_signal_handler не поддерживается, полагаемся на
            # KeyboardInterrupt вокруг asyncio.run.
            pass

    await server.start()
    try:
        await stop.wait()
    finally:
        await server.stop()
        if sink is not None:
            sink.close()
        logging.getLogger("weanet.hub").info(
            "остановлено: сообщений %d, ошибок разбора %d",
            server.messages_received,
            server.parse_errors,
        )


def main(argv: list[str] | None = None) -> None:
    parser = build_parser()
    args = parser.parse_args(argv)
    logging.basicConfig(
        level=getattr(logging, args.log_level),
        format="%(asctime)s %(levelname)-7s %(name)s: %(message)s",
    )
    if args.pg_apply_schema:
        if not args.pg_dsn:
            parser.error("--pg-apply-schema требует --pg-dsn")
        apply_schema(args.pg_dsn, args.pg_apply_schema)
    try:
        asyncio.run(_run(args))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
