#!/usr/bin/env bash
# WeaNet hub — резервная копия БД (pg_dump по расписанию).
#
# Запускается от пользователя postgres (см. weanet-backup.service):
#   WEANET_DB           имя базы (по умолчанию weanet)
#   WEANET_BACKUP_DIR   каталог копий (по умолчанию /var/backups/weanet)
#   WEANET_BACKUP_KEEP  сколько последних копий хранить (по умолчанию 14)
#
# Формат custom (-Fc): сжатый дамп, восстанавливается pg_restore.
# Внимание: для восстановления TimescaleDB нужны timescaledb_pre_restore()
# и timescaledb_post_restore() — см. db/README.md.

set -euo pipefail

DB="${WEANET_DB:-weanet}"
BACKUP_DIR="${WEANET_BACKUP_DIR:-/var/backups/weanet}"
KEEP="${WEANET_BACKUP_KEEP:-14}"

if ! [[ "$KEEP" =~ ^[0-9]+$ ]] || [ "$KEEP" -lt 1 ]; then
    echo "weanet-backup: WEANET_BACKUP_KEEP должно быть целым >= 1" >&2
    exit 1
fi

mkdir -p "$BACKUP_DIR"

stamp="$(date -u +%Y%m%dT%H%M%SZ)"
tmp="$BACKUP_DIR/.weanet-$stamp.dump.tmp"
out="$BACKUP_DIR/weanet-$stamp.dump"

# Пишем во временный файл и переименовываем только после успеха:
# прерванный дамп не должен выглядеть как готовая копия.
pg_dump --format=custom --dbname="$DB" --file="$tmp"
mv "$tmp" "$out"

# Ротация: оставляем KEEP самых свежих копий.
ls -1t "$BACKUP_DIR"/weanet-*.dump 2>/dev/null \
    | tail -n +$((KEEP + 1)) \
    | xargs -r -d '\n' rm -f --

echo "weanet-backup: $out"
