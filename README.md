# WeaNet — метеостанция ветра

Проект метеостанции на базе ультразвукового датчика ветра **YGC-CSM MINI (SMS-64)**
и микроконтроллера **ESP32-C3** с интерфейсом RS-485.

## Что уже проверено на железе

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
│   ├── SENSOR.md          полная справка по датчику: параметры, регистры, команды
│   ├── HARDWARE.md        схема подключения, пины, RS-485 модуль
│   ├── TESTS.md           журнал живых испытаний с датами и результатами
│   └── ROADMAP.md         состояние проекта и дальнейшие шаги
├── datasheet/
│   ├── SMS-64 ... V.03.docx   заводской даташит (EN)
│   └── _datasheet.txt         извлечённый текст даташита (для поиска)
├── firmware/
│   ├── read-all/          PlatformIO (ESP32-C3): опрос всех регистров
│   ├── rp2040-eth/        PlatformIO (RP2040-ETH): опрос регистров датчика
│   ├── rp2040-eth-net/    PlatformIO (RP2040-ETH): тест сети CH9120 (TCP-сервер)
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

## Аппаратная конфигурация (текущая)

- МК: **Waveshare RP2040-ETH**, 4 МБ Flash, RP2040 133 МГц, 264 КБ RAM
- Сеть: **CH9120** (UART↔Ethernet мост, TCP/IP стек внутри чипа)
- RS-485: модуль на **MAX13487** (автонаправление, пин DE не требуется)
- Пины датчика: `TX = GP0`, `RX = GP1` (UART0)
- Свободно под расширение: **I2C1 на GP2/GP3** (дисплей, RTC), UART1, SPI0/SPI1
- Питание датчика: по даташиту **DC 9–30 В или 5 В** (не 3.3 В!)

Подробнее — `docs/HARDWARE.md`.

## Статус

Датчик изучен и проверен на ESP32-C3, проект переведён на RP2040-ETH.
Прошивка на RP2040 собирается и работает (опрос регистров, тест сети).
Прикладная прошивка (статистика WMO за 10 минут) существует в виде
ранних скетчей в `firmware/legacy/` и требует доработки.
См. `docs/ROADMAP.md`.
