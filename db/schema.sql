-- WeaNet hub — схема хранилища (этап C2).
--
-- PostgreSQL 16 + TimescaleDB. Применяется к базе хаба:
--   psql -d weanet -f db/schema.sql
-- или из Python: hub.storage.apply_schema(path).
--
-- Скрипт идемпотентный: повторный запуск не ломает существующие объекты
-- (везде IF NOT EXISTS / if_not_exists => true).
--
-- Модель данных:
--   nodes        — реестр узлов (текущее состояние, одна строка на узел);
--   measurements — гипертаблица сырых 10-секундных агрегатов;
--   wind_10min / thp_10min / wind_hour / thp_hour / wind_day / thp_day —
--                  continuous aggregates (витрины свёрток).
--
-- Почему typed-колонки, а не только jsonb: continuous aggregate не умеет
-- агрегировать jsonb, а точная переагрегация 10 с → 10 мин требует сумм
-- (sv, sv2, ssin, scos) в числовых колонках. Полный payload сохранён
-- рядом в jsonb — для отладки и величин, которым витрина не нужна.
--
-- Параметры политик (заданы значениями по умолчанию; на Pi при желании
-- меняются через alter_job или пересозданием политики):
--   chunk_time_interval  = 1 day
--   compress_after       = 1 hour
--   raw_retention        = 90 days
--   refresh_window       = 30 minutes (3 интервала по 10 минут)

CREATE EXTENSION IF NOT EXISTS timescaledb;

CREATE SCHEMA IF NOT EXISTS weanet;

-- ==== реестр узлов ======================================================

CREATE TABLE IF NOT EXISTS weanet.nodes (
    node_id      text PRIMARY KEY,
    type         text NOT NULL,
    ip           inet,
    first_seen   timestamptz NOT NULL DEFAULT now(),
    last_seen    timestamptz NOT NULL DEFAULT now(),
    messages     bigint  NOT NULL DEFAULT 0,
    online       boolean NOT NULL DEFAULT true,
    last_payload jsonb   NOT NULL DEFAULT '{}'::jsonb
);

COMMENT ON TABLE weanet.nodes IS
    'Реестр узлов: текущее состояние, обновляется хабом при приёме пакетов';

-- ==== гипертаблица сырых данных =========================================

CREATE TABLE IF NOT EXISTS weanet.measurements (
    time        timestamptz NOT NULL,
    node_id     text        NOT NULL,
    type        text        NOT NULL,
    ip          inet,

    -- --- ветровые поля (type = 'wind') ---
    v           double precision,  -- средняя скорость, м/с
    dir         double precision,  -- среднее направление, °
    sd          double precision,  -- σ скорости, м/с
    sig         double precision,  -- σ направления, °
    gust        double precision,  -- макс. порыв (3 с), м/с
    gdir        double precision,  -- направление при макс. порыве, °
    vmin        double precision,
    vmax        double precision,
    gf          double precision,  -- gust factor = gust / v
    calm        double precision,  -- доля штилей (V < 0.5 м/с), %
    bft         smallint,          -- класс Бофорта, 0..12

    -- достаточные статистики для точной переагрегации 10 с → 10 мин
    sv          double precision,  -- Σ V
    sv2         double precision,  -- Σ V²
    ssin        double precision,  -- Σ sin φ
    scos        double precision,  -- Σ cos φ
    dir_samples integer,           -- число отсчётов с валидным направлением

    -- --- T/RH/P поля (type = 'thp') ---
    tc          double precision,
    rh          double precision,
    p           double precision,
    tmin        double precision,
    tmax        double precision,
    pmin        double precision,
    pmax        double precision,
    st          double precision,  -- Σ T
    srh         double precision,  -- Σ RH
    sp          double precision,  -- Σ P

    -- --- служебные ---
    n           integer,           -- число отсчётов за период
    tout        integer,           -- ошибок таймаут/недобор байт
    crc         integer,           -- ошибок CRC/битый кадр
    uptime      integer,           -- uptime узла, с
    payload     jsonb   NOT NULL,  -- исходная строка протокола целиком

    PRIMARY KEY (node_id, time)
);

-- Гипертаблица. if_not_exists => TRUE делает вызов идемпотентным.
SELECT create_hypertable(
    'weanet.measurements', 'time',
    chunk_time_interval => INTERVAL '1 day',
    if_not_exists       => TRUE
);

-- Выборки «по узлу за период» покрыты PK (node_id, time); отдельный индекс
-- по time не создаём — экономим RAM на Pi.

-- ==== compression ========================================================
-- segmentby — низкая кардинальность (узел, тип), orderby — время.
-- jsonb намеренно не включён: в segmentby он плохо окупается, а нужные
-- величины уже лежат в native-колонках.

ALTER TABLE weanet.measurements SET (
    timescaledb.compress,
    timescaledb.compress_segmentby = 'node_id, type',
    timescaledb.compress_orderby   = 'time DESC'
);

SELECT add_compression_policy(
    'weanet.measurements',
    compress_after => INTERVAL '1 hour',
    if_not_exists  => TRUE
);

-- ==== retention ==========================================================
-- Сырые данные хранятся 90 дней; витрины мелкие и живут вечно.

SELECT add_retention_policy(
    'weanet.measurements',
    drop_after    => INTERVAL '90 days',
    if_not_exists => TRUE
);

-- ==== continuous aggregates ==============================================
-- Витрины читаются веб-интерфейсом (этап C4); расчёт WMO-периодов, розы
-- ветров, TI и прочих величин — этап C3, поверх этих витрин.
--
-- Ограничение TimescaleDB: continuous aggregate нельзя строить поверх
-- другого continuous aggregate (в старых версиях; иерархические cagg
-- появились позже). Поэтому часовые и суточные витрины строятся напрямую
-- из measurements, а не поверх wind_10min / thp_10min.
--
-- WHERE по колонке type допустим в определении cagg: ветровые витрины
-- берут только type = 'wind', витрины T/RH/P — только type = 'thp'.
-- Витрины не пересчитывают готовые средние, а складывают достаточные
-- статистики (sv, sv2, ssin, scos, dir_samples, st, srh, sp, n) — так
-- точность не теряется на любом уровне агрегации.

-- --- 10 минут: ветер ----------------------------------------------------

CREATE MATERIALIZED VIEW IF NOT EXISTS weanet.wind_10min
WITH (timescaledb.continuous) AS
SELECT
    time_bucket(INTERVAL '10 minutes', time) AS bucket,
    node_id,
    sum(sv)          AS sv,
    sum(sv2)         AS sv2,
    sum(ssin)        AS ssin,
    sum(scos)        AS scos,
    sum(dir_samples) AS dir_samples,
    sum(n)           AS n,
    min(vmin)        AS vmin,
    max(vmax)        AS vmax,
    max(gust)        AS gust,
    sum(tout)        AS tout,
    sum(crc)         AS crc
FROM weanet.measurements
WHERE type = 'wind'
GROUP BY bucket, node_id
WITH NO DATA;

SELECT add_continuous_aggregate_policy(
    'weanet.wind_10min',
    start_offset      => INTERVAL '30 minutes',
    end_offset        => INTERVAL '0',
    schedule_interval => INTERVAL '1 minute',
    if_not_exists     => TRUE
);

-- --- 10 минут: T/RH/P ---------------------------------------------------

CREATE MATERIALIZED VIEW IF NOT EXISTS weanet.thp_10min
WITH (timescaledb.continuous) AS
SELECT
    time_bucket(INTERVAL '10 minutes', time) AS bucket,
    node_id,
    sum(st)   AS st,
    sum(srh)  AS srh,
    sum(sp)   AS sp,
    min(tmin) AS tmin,
    max(tmax) AS tmax,
    min(pmin) AS pmin,
    max(pmax) AS pmax,
    sum(n)    AS n,
    sum(tout) AS tout,
    sum(crc)  AS crc
FROM weanet.measurements
WHERE type = 'thp'
GROUP BY bucket, node_id
WITH NO DATA;

SELECT add_continuous_aggregate_policy(
    'weanet.thp_10min',
    start_offset      => INTERVAL '30 minutes',
    end_offset        => INTERVAL '0',
    schedule_interval => INTERVAL '1 minute',
    if_not_exists     => TRUE
);

-- --- 1 час: ветер -------------------------------------------------------

CREATE MATERIALIZED VIEW IF NOT EXISTS weanet.wind_hour
WITH (timescaledb.continuous) AS
SELECT
    time_bucket(INTERVAL '1 hour', time) AS bucket,
    node_id,
    sum(sv)          AS sv,
    sum(sv2)         AS sv2,
    sum(ssin)        AS ssin,
    sum(scos)        AS scos,
    sum(dir_samples) AS dir_samples,
    sum(n)           AS n,
    min(vmin)        AS vmin,
    max(vmax)        AS vmax,
    max(gust)        AS gust,
    sum(tout)        AS tout,
    sum(crc)         AS crc
FROM weanet.measurements
WHERE type = 'wind'
GROUP BY bucket, node_id
WITH NO DATA;

SELECT add_continuous_aggregate_policy(
    'weanet.wind_hour',
    start_offset      => INTERVAL '2 hours',
    end_offset        => INTERVAL '0',
    schedule_interval => INTERVAL '5 minutes',
    if_not_exists     => TRUE
);

-- --- 1 час: T/RH/P ------------------------------------------------------

CREATE MATERIALIZED VIEW IF NOT EXISTS weanet.thp_hour
WITH (timescaledb.continuous) AS
SELECT
    time_bucket(INTERVAL '1 hour', time) AS bucket,
    node_id,
    sum(st)   AS st,
    sum(srh)  AS srh,
    sum(sp)   AS sp,
    min(tmin) AS tmin,
    max(tmax) AS tmax,
    min(pmin) AS pmin,
    max(pmax) AS pmax,
    sum(n)    AS n,
    sum(tout) AS tout,
    sum(crc)  AS crc
FROM weanet.measurements
WHERE type = 'thp'
GROUP BY bucket, node_id
WITH NO DATA;

SELECT add_continuous_aggregate_policy(
    'weanet.thp_hour',
    start_offset      => INTERVAL '2 hours',
    end_offset        => INTERVAL '0',
    schedule_interval => INTERVAL '5 minutes',
    if_not_exists     => TRUE
);

-- --- 1 сутки: ветер -----------------------------------------------------

CREATE MATERIALIZED VIEW IF NOT EXISTS weanet.wind_day
WITH (timescaledb.continuous) AS
SELECT
    time_bucket(INTERVAL '1 day', time) AS bucket,
    node_id,
    sum(sv)          AS sv,
    sum(sv2)         AS sv2,
    sum(ssin)        AS ssin,
    sum(scos)        AS scos,
    sum(dir_samples) AS dir_samples,
    sum(n)           AS n,
    min(vmin)        AS vmin,
    max(vmax)        AS vmax,
    max(gust)        AS gust,
    sum(tout)        AS tout,
    sum(crc)         AS crc
FROM weanet.measurements
WHERE type = 'wind'
GROUP BY bucket, node_id
WITH NO DATA;

SELECT add_continuous_aggregate_policy(
    'weanet.wind_day',
    start_offset      => INTERVAL '2 days',
    end_offset        => INTERVAL '0',
    schedule_interval => INTERVAL '30 minutes',
    if_not_exists     => TRUE
);

-- --- 1 сутки: T/RH/P ----------------------------------------------------

CREATE MATERIALIZED VIEW IF NOT EXISTS weanet.thp_day
WITH (timescaledb.continuous) AS
SELECT
    time_bucket(INTERVAL '1 day', time) AS bucket,
    node_id,
    sum(st)   AS st,
    sum(srh)  AS srh,
    sum(sp)   AS sp,
    min(tmin) AS tmin,
    max(tmax) AS tmax,
    min(pmin) AS pmin,
    max(pmax) AS pmax,
    sum(n)    AS n,
    sum(tout) AS tout,
    sum(crc)  AS crc
FROM weanet.measurements
WHERE type = 'thp'
GROUP BY bucket, node_id
WITH NO DATA;

SELECT add_continuous_aggregate_policy(
    'weanet.thp_day',
    start_offset      => INTERVAL '2 days',
    end_offset        => INTERVAL '0',
    schedule_interval => INTERVAL '30 minutes',
    if_not_exists     => TRUE
);

-- ==== полезное представление ==============================================
-- Последние значения по каждому узлу — для «сейчас» в API и на дисплее.

CREATE OR REPLACE VIEW weanet.node_latest AS
SELECT DISTINCT ON (node_id)
    node_id, time, type, v, dir, sd, sig, gust, gdir, vmin, vmax, gf,
    calm, bft, tc, rh, p, tmin, tmax, pmin, pmax, n, tout, crc, uptime
FROM weanet.measurements
ORDER BY node_id, time DESC;

COMMENT ON VIEW weanet.node_latest IS
    'Последний принятый агрегат каждого узла';