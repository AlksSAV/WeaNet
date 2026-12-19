# Хранилище хаба — PostgreSQL 16 + TimescaleDB (этап C2)

Каталог содержит:

- `schema.sql` — схема БД: реестр узлов, гипертаблица сырых 10-секундных
  агрегатов, continuous aggregates (10 мин / 1 час / 1 сутки), политики
  сжатия и хранения. Скрипт идемпотентный — можно применять повторно.
- этот `README.md`.

Смежные файлы развёртывания (каталог `deploy/`):

- `deploy/postgresql-weanet.conf` — тюнинг PostgreSQL под Pi 4 (2 ГБ);
- `deploy/weanet-backup.sh`, `weanet-backup.service`, `weanet-backup.timer` —
  резервное копирование `pg_dump` по расписанию.

## Модель данных

| Объект | Назначение |
|---|---|
| `weanet.nodes` | реестр узлов: тип, IP, `first_seen`/`last_seen`, счётчик сообщений, `online`, последний payload |
| `weanet.measurements` | гипертаблица сырых 10-секундных агрегатов (chunk = 1 сутки), PK `(node_id, time)` |
| `weanet.wind_10min` | 10-минутные суммы ветра: `sv`, `sv2`, `ssin`, `scos`, `dir_samples`, `n`, `min(vmin)`, `max(vmax)`, `max(gust)`, ошибки |
| `weanet.thp_10min` | 10-минутные суммы T/RH/P: `st`, `srh`, `sp`, `min/max` T и P, `n`, ошибки |
| `weanet.wind_hour`, `thp_hour` | те же суммы за час |
| `weanet.wind_day`, `thp_day` | те же суммы за сутки |
| `weanet.node_latest` | представление: последний агрегат каждого узла |

Почему в `measurements` есть **typed-колонки** помимо `payload jsonb`:
continuous aggregate не умеет агрегировать `jsonb`, а точная переагрегация
10 с → 10 мин требует сумм (`sv`, `sv2`, `ssin`, `scos`, `st`, `srh`, `sp`)
в числовых колонках. Полный исходный payload сохраняется целиком — для
отладки и величин, которым витрина не нужна.

Витрины не пересчитывают готовые средние, а складывают достаточные
статистики. Например, средняя скорость за 10 минут на этапе C3 считается
как `sum(sv) / sum(n)`, среднее направление — `atan2(sum(ssin), sum(scos))`
(не нормируя на `n` — знаменатель у `ssin`/`scos` свой, `dir_samples`).

> **Открытый вопрос:** узел пока не шлёт `dirSamples` отдельным полем
> протокола (см. `docs/ARCHITECTURE.md`). Колонка `dir_samples` в БД
> готова, но заполняется `NULL`; для σ направления за 10 мин её значение
> понадобится — решить при доработке прошивки/протокола.

## Политики по умолчанию

| Политика | Значение | Где задаётся |
|---|---|---|
| chunk | 1 сутки | `create_hypertable` |
| compression | через 1 час (`segmentby = node_id, type`, `orderby = time DESC`) | `add_compression_policy` |
| retention сырых данных | 90 дней | `add_retention_policy` |
| refresh cagg 10 мин | окно 30 мин, расписание 1 мин | `add_continuous_aggregate_policy` |
| refresh cagg 1 час | окно 2 ч, расписание 5 мин | — |
| refresh cagg 1 сутки | окно 2 суток, расписание 30 мин | — |

Витрины мелкие и не удаляются — retention только на `measurements`.

## Установка на Raspberry Pi 4 (Pi OS Lite 64-bit, Bookworm)

### 1. PostgreSQL 16 + TimescaleDB

Команды ниже — по официальной инструкции TimescaleDB для Debian.
Проверять на самой Pi: версии пакетов и название кода (`bookworm`)
могут отличаться.

```bash
sudo apt install gnupg postgresql-common apt-transport-https lsb-release wget
sudo /usr/share/postgresql-common/pgdg/apt.postgresql.org.sh
wget --quiet -O - https://packagecloud.io/timescale/timescaledb/gpgkey \
  | sudo gpg --dearmor -o /etc/apt/trusted.gpg.d/timescaledb.gpg
echo "deb https://packagecloud.io/timescale/timescaledb/debian/ $(lsb_release -c -s) main" \
  | sudo tee /etc/apt/sources.list.d/timescaledb.list
sudo apt update
sudo apt install postgresql-16 timescaledb-2-postgresql-16
```

`shared_preload_libraries = 'timescaledb'` должен быть в конфигурации
(см. п. 2 — он есть в `deploy/postgresql-weanet.conf`).

### 2. Тюнинг под 2 ГБ RAM

```bash
sudo cp deploy/postgresql-weanet.conf /etc/postgresql/16/main/conf.d/weanet.conf
sudo systemctl restart postgresql
```

`conf.d` подключается в конце `postgresql.conf` Debian, поэтому значения
из `weanet.conf` перекрывают `timescaledb-tune` (если он запускался).
Ключевое: `shared_buffers = 256MB`, `work_mem = 16MB`,
`max_connections = 30`, `listen_addresses = 'localhost'`,
`shared_preload_libraries = 'timescaledb'`.

### 3. Роль и база

```bash
sudo -u postgres psql <<'SQL'
CREATE ROLE weanet LOGIN PASSWORD 'смените-пароль';
CREATE DATABASE weanet OWNER weanet;
SQL
```

### 4. Схема

```bash
sudo -u postgres psql -d weanet -v ON_ERROR_STOP=1 -f db/schema.sql
```

Или из Python (идемпотентно, удобно при обновлениях):

```bash
python -m hub --pg-dsn "postgresql://weanet:пароль@localhost/weanet" --pg-apply-schema
```

Второй вариант создаёт `EXTENSION timescaledb` от имени `weanet`
(timescaledb — trusted-расширение); если прав не хватит — применить
под `postgres` через `psql`.

### 5. Проверка

```bash
sudo -u postgres psql -d weanet <<'SQL'
SELECT extversion FROM pg_extension WHERE extname = 'timescaledb';
SELECT hypertable_schema, hypertable_name FROM timescaledb_information.hypertables;
SELECT view_name FROM timescaledb_information.continuous_aggregates;
SELECT job_id, proc_name, hypertable_name, schedule_interval
  FROM timescaledb_information.jobs WHERE hypertable_schema = 'weanet';
SQL
```

Ожидается: гипертаблица `weanet.measurements`, шесть continuous aggregates
(`wind_10min`, `thp_10min`, `wind_hour`, `thp_hour`, `wind_day`, `thp_day`)
и задания политик (`policy_compression`, `policy_retention`,
`policy_refresh_continuous_aggregate`).

### 6. Запуск хаба с БД

```bash
python -m hub \
  --pg-dsn "postgresql://weanet:пароль@localhost/weanet" \
  --port 5000
```

Первое сообщение узла появится в `weanet.measurements` и `weanet.nodes`.
Проверка:

```bash
sudo -u postgres psql -d weanet -c "SELECT node_id, time, v, dir FROM weanet.measurements ORDER BY time DESC LIMIT 5;"
```

## Изменение политик

Политики создаются с `if_not_exists => true`, поэтому чтобы поменять
значение, политику нужно удалить и создать заново, например для срока
хранения сырых данных:

```sql
SELECT remove_retention_policy('weanet.measurements');
SELECT add_retention_policy('weanet.measurements', drop_after => INTERVAL '180 days');
```

Аналогично для сжатия:

```sql
SELECT remove_compression_policy('weanet.measurements');
SELECT add_compression_policy('weanet.measurements',
                              compress_after => INTERVAL '6 hours');
```

## Резервное копирование

Скрипт `deploy/weanet-backup.sh` делает `pg_dump --format=custom` в
`/var/backups/weanet/weanet-<UTC-штамп>.dump` и оставляет 14 последних
копий (настраивается переменными `WEANET_BACKUP_DIR`, `WEANET_BACKUP_KEEP`,
`WEANET_DB`).

Установка на Pi:

```bash
sudo cp deploy/weanet-backup.sh /usr/local/sbin/weanet-backup.sh
sudo chmod 755 /usr/local/sbin/weanet-backup.sh
sudo cp deploy/weanet-backup.service deploy/weanet-backup.timer /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now weanet-backup.timer
```

Проверка: `sudo systemctl start weanet-backup.service` (разовый запуск),
`sudo systemctl list-timers weanet-backup.timer`, `ls -lh /var/backups/weanet/`.

### Восстановление

TimescaleDB требует специального обрамления восстановления:

```bash
sudo -u postgres psql -d weanet -c "SELECT timescaledb_pre_restore();"
sudo -u postgres pg_restore --dbname=weanet --clean --if-exists \
  /var/backups/weanet/weanet-20261212T031500Z.dump
sudo -u postgres psql -d weanet -c "SELECT timescaledb_post_restore();"
```

## Проверено / не проверено

- ✅ `schema.sql` проходит синтаксический разбор PostgreSQL (pglast, 23 statement'а).
- ✅ `PostgresSink` проверен unit-тестами с подставным соединением:
  батчи, upsert узлов, `mark_offline`, повторы, переполнение очереди
  (`tests/test_storage.py`).
- ❌ На реальной PostgreSQL/TimescaleDB схема и запись **не выполнялись** —
  на Windows нет PostgreSQL/Docker, проверка отложена до Pi.
  Первый запуск на Pi: `--pg-apply-schema`, затем приём живого узла.