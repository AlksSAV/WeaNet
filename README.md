# WeaNet — сеть метеостанций

Проект распределённой метеорологической сети: автономные узлы с датчиками
(ветер, температура, давление, влажность и др.) объединяются в Ethernet-сеть
через роутер. Центральный хаб — **Raspberry Pi** — собирает данные со всех
узлов, выполняет все вычисления, ведёт историю и выводит результат
на локальный дисплей и в веб-интерфейс.

## Архитектура (кратко)

```
Узел ветра 1 ─┐
Узел ветра 2 ─┤
Узел T/RH/P  ─┼── Роутер ── Хаб = Raspberry Pi 4 (2 ГБ)
Узел …       ─┘              (все вычисления, история,
                              HDMI-дисплей, web)
```

- **Узел** — Waveshare RP2040-ETH + датчик + локальный OLED-дисплей SSD1306.
  Ветер: **YGC-CSM MINI (SMS-64)** по RS-485. Второй узел: **SHT45**
  (T/RH) + **BMP581** (давление) по I2C. Узел опрашивает датчики, сводит
  в 10-секундный агрегат и отправляет JSON на хаб по TCP (CH9120 в режиме
  TCP-клиента).
- **Хаб** — **Raspberry Pi 4, 2 ГБ**: TCP-сервер, метки времени (chrony),
  хранилище **PostgreSQL + TimescaleDB**, **все вычисления** (10-мин WMO,
  роза ветров, TI, сводки, совместные величины), **HDMI-дисплей**
  и веб-интерфейс (**FastAPI + React**).
- **Сеть** — все устройства подключены к одному роутеру.

Подробности: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md),
стек хаба: [docs/HUB.md](docs/HUB.md).

## Датчик: что уже проверено на железе

| Проверка | Результат |
|---|---|
| Обмен по RS-485 (Modbus-RTU, 9600 8N1, адрес 1) | ✅ работает, CRC сходится |
| Скорость ветра, регистр `0x000B` | ✅ работает, 0…10.03 м/с зафиксировано |
| Направление ветра, регистр `0x000C` | ✅ работает, полный круг 0…360° |
| Остальные каналы (темп., влажн., давление, дождь, радиация, освещённость) | ❌ физически отсутствуют, отдают `0x7FFF` |
| Электронный компас `0x000E` | ❌ отсутствует (см. `docs/TESTS.md`) |

**Ключевой вывод:** датчик — конфигурация «2 элемента» (скорость + направление).
Больше из него получить нельзя.

## Структура репозитория

```
WeaNet/
├── README.md              этот файл
├── docs/
│   ├── ARCHITECTURE.md    архитектура сети: узлы, хаб, протокол, IP-план
│   ├── HUB.md             стек хаба: Pi 4, TimescaleDB, FastAPI, React, киоск
│   ├── STATS.md           статистические величины и стандарты WMO/IEC
│   ├── SENSOR.md          полная справка по датчику ветра: параметры, регистры, команды
│   ├── SENSOR-SHT45.md    датчик температуры/влажности SHT45: I2C, команды, расчёт
│   ├── SENSOR-BMP581.md   датчик давления BMP581: I2C, регистры, роль
│   ├── HARDWARE.md        схема подключения, пины, RS-485 модуль, дисплей
│   ├── TESTS.md           журнал живых испытаний с датами и результатами
│   └── ROADMAP.md         состояние проекта и дальнейшие шаги
├── datasheet/
│   ├── SMS-64 ... V.03.docx   заводской даташит (EN)
│   └── _datasheet.txt         извлечённый текст даташита (для поиска)
├── hub/                   Python-хаб: TCP-сервер (C1), хранилище PostgreSQL/TimescaleDB (C2)
│   ├── protocol.py        разбор и валидация line-based JSON (лимит 2048 байт)
│   ├── registry.py        реестр узлов, детект offline
│   ├── server.py          asyncio TCP-сервер :5000
│   ├── storage.py         PostgresSink, apply_schema
│   └── __main__.py        CLI: `python -m hub`
├── db/
│   ├── schema.sql         схема TimescaleDB: гипертаблица, витрины, политики
│   └── README.md          установка на Pi, тюнинг, бэкап, восстановление
├── deploy/
│   ├── postgresql-weanet.conf   тюнинг PostgreSQL под Pi 4 (2 ГБ)
│   ├── weanet-backup.sh         pg_dump + ротация
│   └── weanet-backup.service/.timer   бэкап по расписанию
├── tests/                 pytest: протокол, реестр, сервер, хранилище (50 тестов)
├── pyproject.toml         пакет weanet-hub (extra: postgres)
├── firmware/
│   ├── read-all/          PlatformIO (ESP32-C3): опрос всех регистров
│   ├── rp2040-eth/        PlatformIO (RP2040-ETH): опрос регистров датчика
│   ├── rp2040-eth-net/    PlatformIO (RP2040-ETH): тест сети CH9120 (TCP-сервер)
│   ├── rp2040-eth-i2c/    PlatformIO (RP2040-ETH): тест I2C (OLED SSD1306 + RTC DS3231)
│   ├── rp2040-eth-node/   PlatformIO (RP2040-ETH): ПОЛНАЯ прошивка узла
│   │                      (датчик + статистика + дисплей + RTC + TCP-клиент)
│   └── legacy/            ранние скетчи (Arduino IDE): main, sen, WindSensor
└── tools/
    ├── read_port.py       чтение вывода в консоль
    ├── read_wind.py       чтение только регистров ветра, компактная таблица
    ├── extract_pdf.py     извлечение текста из PDF
    └── pdf2png.py         рендер страниц PDF в PNG
```

## Быстрый старт

### Диагностика датчика (опрос всех регистров)

Сборка (из PowerShell, **не** из Git-Bash):

```powershell
cd firmware\read-all
pio run
```

Прошивка — напрямую через `esptool`, потому что PlatformIO перебивает
нужный флаг `--before usb_reset` (подробности в `docs/HARDWARE.md`):

```powershell
cd $env:USERPROFILE\.platformio\packages\tool-esptoolpy
python esptool.py --chip esp32c3 --port COM33 --baud 115200 `
  --before usb_reset --after hard_reset `
  write_flash --flash_mode dio --flash_freq 80m --flash_size 4MB `
  0x0     D:\GitHub\WeaNet\firmware\read-all\.pio\build\esp32-c3\bootloader.bin `
  0x8000  D:\GitHub\WeaNet\firmware\read-all\.pio\build\esp32-c3\partitions.bin `
  0xe000  $env:USERPROFILE\.platformio\packages\framework-arduinoespressif32\tools\partitions\boot_app0.bin `
  0x10000 D:\GitHub\WeaNet\firmware\read-all\.pio\build\esp32-c3\firmware.bin
```

Чтение:

```bash
python tools/read_port.py COM33 115200 20
```

### Чтение только ветра

```bash
python tools/read_wind.py COM33 115200 30
```

### Сборка прошивки RP2040

```powershell
cd firmware\rp2040-eth-node    # или rp2040-eth / rp2040-eth-i2c / rp2040-eth-net
pio run
```

Прошивка — копированием UF2 на диск `RPI-RP2` (см. `docs/HARDWARE.md`).

### Хаб (Python)

```bash
python -m hub --jsonl data/raw.jsonl                    # C1: приём в JSONL-файл
python -m hub --pg-dsn "postgresql://weanet:пароль@localhost/weanet"  # C2: PostgreSQL
python -m hub --pg-dsn "..." --pg-apply-schema          # применить db/schema.sql и запустить
```

Установка PostgreSQL + TimescaleDB на Pi, тюнинг и бэкап — `db/README.md`.

## Проекты прошивок

| Проект | Назначение | Статус |
|---|---|---|
| `firmware/rp2040-eth-node` | **Полная прошивка узла**: датчик, статистика, дисплей, RTC, TCP-клиент | собирается, на железе не проверена |
| `firmware/rp2040-eth-i2c` | Тест I2C: скан шины, SSD1306, DS3231 | прошита, работает (устройства не подключены) |
| `firmware/rp2040-eth` | Диагностика: опрос всех регистров датчика | прошита, работает |
| `firmware/rp2040-eth-net` | Тест сети CH9120 (TCP-сервер) | собирается, вживую не проверен |

## Аппаратная конфигурация узла (текущая)

- МК: **Waveshare RP2040-ETH**, 4 МБ Flash, RP2040 133 МГц, 264 КБ RAM
- Сеть: **CH9120** (UART↔Ethernet мост, TCP/IP стек внутри чипа)
- RS-485: модуль на **MAX13487** (автонаправление, пин DE не требуется)
- Пины датчика: `TX = GP0`, `RX = GP1` (UART0)
- Дисплей: **SSD1306 OLED 128×64**, I2C `0x3C`, `SDA = GP2`, `SCL = GP3`
- Свободно под расширение: UART1, SPI0/SPI1, ADC GP26–GP28
- Питание датчика: по даташиту **DC 9–30 В или 5 В** (не 3.3 В!)

Подробнее — `docs/HARDWARE.md`.

## Статус

Датчик изучен и проверен на ESP32-C3, проект переведён на RP2040-ETH.

- **Прошивка опроса регистров** (`rp2040-eth`) — прошита, работает.
- **Тест I2C** (`rp2040-eth-i2c`) — прошит: без устройств пишет `not found`,
  не виснет. Дисплей и RTC ещё не подключены.
- **Полная прошивка узла** (`rp2040-eth-node`) — написана и собирается
  (RAM 3.6%, Flash 1.6%): опрос 1 Гц, статистика WMO за 10 с, расширенная
  статистика (min/max, направление порыва, gust factor, calm %, Бофорт),
  OLED-дисплей, RTC DS3231, CH9120 в режиме TCP Client → хаб.
  На железе не проверена: нет датчика, RS-485-модуля, дисплея и RTC.
- **Хаб (Raspberry Pi 4, 2 ГБ)** — C1 и C2 реализованы в коде и покрыты
  тестами (`python -m pytest` — 50 passed, 1 skipped): TCP-сервер приёма телеметрии
  (`hub/`), хранилище PostgreSQL + TimescaleDB (`db/schema.sql`,
  `hub/storage.py`, флаги `--pg-dsn`/`--pg-apply-schema`), тюнинг и бэкап
  (`deploy/`). На Pi пока не развёрнуто. Впереди C3 (вычисления),
  C4 (FastAPI + React), C5 (HDMI-киоск).
- **Второй узел (T/RH/P)** — планируется: SHT45 + BMP581 на I2C0.

Подробнее — `docs/ROADMAP.md`.
