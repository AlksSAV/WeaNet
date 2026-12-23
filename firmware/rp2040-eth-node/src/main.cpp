/*
  WeaNet — прикладная прошивка узла датчика ветра.

  Железо: Waveshare RP2040-ETH
    RS-485 (MAX13487):  TX = GP0,  RX = GP1   (UART0 = Serial1)
    I2C1 (OLED+RTC):    SDA = GP2, SCL = GP3  (Wire1)
    CH9120 (сеть):      TX = GP20, RX = GP21  (UART1 = Serial2)

  Периферия (все устройства опциональны — прошивка не виснет без них):
    - YGC-CSM MINI (SMS-64), Modbus-RTU 9600 8N1, адрес 1
    - OLED SSD1306 128x64, I2C 0x3C/0x3D
    - RTC DS3231, I2C 0x68
    - CH9120 в режиме TCP Client → хаб

  Логика:
    1. Опрос датчика 1 Гц (регистры 0x000B + 0x000C, 9-байтовый ответ).
    2. Статистика за 10 секунд:
         - средняя скорость — арифм. среднее по всем отсчётам (вкл. штиль);
         - среднее направление — круговое atan2(Σsin, Σcos);
         - порыв — максимум скользящего 3-сек среднего;
         - σ скорости и σ направления — выборочные.
    3. Направление обновляется только при V >= DIR_MIN_SPEED;
       при штиле удерживается последнее валидное.
    4. При пропадании ответа датчика на дисплее удерживаются последние
       валидные скорость и направление; нижняя строка показывает
       «NO SENSOR» и счётчики ошибок.
    5. Каждые 10 секунд — отправка строки JSON на хаб по TCP, включая
       достаточные статистики и счётчики ошибок Modbus (tout, crc).
    6. Дисплей: текущие значения + статус соединения, обновление 2 Гц.

  Фильтры:
    - 0x7FFF в регистрах = «нет данных» → отсчёт пропускается.
    - Приём Modbus-кадра по точной длине + межсимвольный таймаут.
    - Повторы запроса при ошибке (до 3 попыток).

  Протокол на хаб (одна строка, '\n'), включая достаточные статистики
  (sv, sv2, ssin, scos) для точной переагрегации на хабе и счётчики
  ошибок Modbus (tout, crc):
    {"id":"wind-01","v":2.25,"dir":21,"sd":0.41,"gust":3.40,
     "sv":22.50,"sv2":58.10,"ssin":3.21,"scos":-8.75,"tout":0,"crc":0,
     "t":12345}
*/

#include <Arduino.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <RTClib.h>

// ======================= НАСТРОЙКИ =======================

// ---- Идентификация узла ----
static const char *NODE_ID = "wind-01";

// ---- Пины ----
static const int RS485_TX_PIN = 0;
static const int RS485_RX_PIN = 1;
static const int I2C_SDA_PIN = 2;
static const int I2C_SCL_PIN = 3;

// CH9120 (внутренние пины платы)
static const int ETH_TX_PIN = 20;
static const int ETH_RX_PIN = 21;
static const int ETH_CFG_PIN = 18;
static const int ETH_RST_PIN = 19;
static const int ETH_TCPCS_PIN = 17;  // LOW = TCP-соединение установлено

// ---- Сеть (хаб) ----
static const uint8_t HUB_IP[4] = {192, 168, 50, 10};
static const uint16_t HUB_PORT = 5000;
static const uint8_t NODE_IP[4] = {192, 168, 50, 11};
static const uint8_t NETMASK[4] = {255, 255, 255, 0};
static const uint8_t GATEWAY[4] = {192, 168, 50, 1};
static const uint32_t ETH_BAUD = 115200;

// ---- Датчик ----
static const uint8_t DEV_ADDR = 1;
static const uint16_t REG_WIND_START = 0x000B;  // скорость
static const uint8_t REG_WIND_COUNT = 2;        // скорость + направление
static const uint16_t NO_DATA = 0x7FFF;

// ---- Временные параметры ----
static const uint32_t POLL_INTERVAL_MS = 1000;      // опрос 1 Гц (паспорт ≥500 мс)
static const uint32_t STATS_PERIOD_MS = 10000;      // окно статистики 10 с
static const uint32_t SEND_INTERVAL_MS = 10000;     // отправка на хаб 10 с
static const uint32_t DISPLAY_INTERVAL_MS = 500;    // обновление экрана 2 Гц
static const uint32_t MODBUS_TIMEOUT_MS = 300;      // таймаут ответа
static const uint32_t MODBUS_INTERCHAR_MS = 20;     // межсимвольный таймаут
static const uint8_t MODBUS_RETRIES = 3;

// ---- Математика ветра ----
static const float DIR_MIN_SPEED = 0.6f;   // м/с: ниже — направление недостоверно
static const uint8_t GUST_WINDOW = 3;      // окно порыва: 3 × 1 с = 3 с (WMO)
static const float CALM_THRESHOLD = 0.5f;  // м/с: WMO штиль (calm)

// ---- Класс Бофорта по средней скорости ----
static uint8_t beaufortClass(float avg) {
  if (avg < 0.3f) return 0;
  if (avg < 1.6f) return 1;
  if (avg < 3.4f) return 2;
  if (avg < 5.5f) return 3;
  if (avg < 8.0f) return 4;
  if (avg < 10.8f) return 5;
  if (avg < 13.9f) return 6;
  if (avg < 17.2f) return 7;
  if (avg < 20.8f) return 8;
  if (avg < 24.5f) return 9;
  if (avg < 28.5f) return 10;
  if (avg < 32.7f) return 11;
  return 12;
}

// ======================= СОСТОЯНИЕ =======================

Adafruit_SSD1306 display(128, 64, &Wire1, -1);
RTC_DS3231 rtc;

static bool displayReady = false;
static bool rtcReady = false;
static uint8_t displayAddr = 0;
static bool ethConfigured = false;

// Текущие показания
static float curSpeed = 0.0f;       // м/с
static float curDirection = 0.0f;   // °
static float lastValidDirection = 0.0f;
static bool haveValidDirection = false;
static float lastValidSpeed = 0.0f;  // последняя достоверная скорость
static bool haveValidSpeed = false;
static bool sensorOk = false;

// Счётчики ошибок Modbus за период (сбрасываются вместе с телеметрией)
static uint32_t errTimeouts = 0;   // нет ответа / недобор байт
static uint32_t errCrc = 0;        // CRC fail / битый кадр

// Статистика за период
struct Stats {
  uint32_t samples = 0;      // всего отсчётов скорости (включая штиль)
  double sumSpeed = 0.0;     // Σ V
  double sumSpeed2 = 0.0;    // Σ V²
  double sumSin = 0.0;       // Σ sin(dir)
  double sumCos = 0.0;       // Σ cos(dir)
  uint32_t dirSamples = 0;   // отсчётов направления (V >= DIR_MIN_SPEED)
  float gust = 0.0f;         // максимум скользящего 3-сек среднего

  // Приоритет 1: min / max
  float minSpeed = 999.0f;
  float maxSpeed = 0.0f;
  uint32_t maxSpeedTime = 0;   // uptime, мс, когда был максимум
  float gustDirection = 0.0f;  // направление при макс. порыве

  // Приоритет 1: calm (WMO: V < 0.5 м/с)
  uint32_t calmCount = 0;

  float window[GUST_WINDOW] = {0};
  uint8_t windowIdx = 0;
  uint8_t windowFill = 0;

  void reset() {
    samples = 0;
    sumSpeed = 0.0;
    sumSpeed2 = 0.0;
    sumSin = 0.0;
    sumCos = 0.0;
    dirSamples = 0;
    gust = 0.0f;
    minSpeed = 999.0f;
    maxSpeed = 0.0f;
    maxSpeedTime = 0;
    gustDirection = 0.0f;
    calmCount = 0;
    windowIdx = 0;
    windowFill = 0;
    for (uint8_t i = 0; i < GUST_WINDOW; i++) window[i] = 0.0f;
  }

  void add(float speed, float dir, bool dirValid) {
    samples++;
    sumSpeed += speed;
    sumSpeed2 += (double)speed * speed;

    // Приоритет 1: min / max / направление порыва
    if (speed < minSpeed) minSpeed = speed;
    if (speed > maxSpeed) {
      maxSpeed = speed;
      maxSpeedTime = millis();
    }

    // Приоритет 1: calm
    if (speed < CALM_THRESHOLD) calmCount++;

    if (dirValid) {
      sumSin += sin(dir * DEG_TO_RAD);
      sumCos += cos(dir * DEG_TO_RAD);
      dirSamples++;
    }

    // Скользящее среднее для порыва
    window[windowIdx] = speed;
    windowIdx = (uint8_t)((windowIdx + 1) % GUST_WINDOW);
    if (windowFill < GUST_WINDOW) windowFill++;

    float wsum = 0.0f;
    for (uint8_t i = 0; i < windowFill; i++) wsum += window[i];
    float wavg = wsum / (float)windowFill;
    if (wavg > gust) {
      gust = wavg;
      gustDirection = dir;  // направление при макс. порыве
    }
  }

  float avgSpeed() const {
    return samples ? (float)(sumSpeed / samples) : 0.0f;
  }

  float stdDevSpeed() const {
    if (samples < 2) return 0.0f;
    double mean = sumSpeed / samples;
    double var = (sumSpeed2 - samples * mean * mean) / (samples - 1);
    return var > 0 ? (float)sqrt(var) : 0.0f;
  }

  // Возвращает true, если направление вычислимо (есть данные)
  bool avgDirection(float &dir, float &sigmaDeg) const {
    if (dirSamples == 0) return false;
    double sx = sumSin / dirSamples;
    double sy = sumCos / dirSamples;
    double R = sqrt(sx * sx + sy * sy);
    double ang = atan2(sy, sx) * RAD_TO_DEG;
    if (ang < 0) ang += 360.0;
    dir = (float)ang;

    if (R >= 1.0) sigmaDeg = 0.0f;
    else if (R <= 0.0) sigmaDeg = 180.0f;
    else sigmaDeg = (float)(sqrt(-2.0 * log(R)) * RAD_TO_DEG);
    return true;
  }

  // Приоритет 1: gust factor = gust / mean
  float gustFactor() const {
    float m = avgSpeed();
    return (m > 0.05f) ? (gust / m) : 0.0f;
  }

  // Приоритет 1: доля штилей, %
  float calmPercent() const {
    return samples ? (100.0f * calmCount / samples) : 0.0f;
  }
};

static Stats stats;

// ======================= ПЕРИФЕРИЯ: I2C =======================

static bool i2cProbe(uint8_t addr) {
  Wire1.beginTransmission(addr);
  return Wire1.endTransmission() == 0;
}

static void initI2C() {
  Wire1.setSDA(I2C_SDA_PIN);
  Wire1.setSCL(I2C_SCL_PIN);
  Wire1.begin();
  Wire1.setClock(400000);
}

static void initDisplay() {
  if (i2cProbe(0x3C)) displayAddr = 0x3C;
  else if (i2cProbe(0x3D)) displayAddr = 0x3D;

  if (displayAddr == 0) {
    Serial.println("[i2c] SSD1306: not found");
    return;
  }

  displayReady = display.begin(SSD1306_SWITCHCAPVCC, displayAddr);
  Serial.printf("[i2c] SSD1306: %s at 0x%02X\n",
                displayReady ? "OK" : "init failed", displayAddr);
}

static void initRTC() {
  if (!i2cProbe(0x68)) {
    Serial.println("[i2c] DS3231: not found");
    return;
  }
  rtcReady = rtc.begin(&Wire1);
  if (!rtcReady) {
    Serial.println("[i2c] DS3231: init failed");
    return;
  }
  if (rtc.lostPower()) {
    Serial.println("[i2c] DS3231: lost power, setting compile time");
    rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));
  }
  Serial.println("[i2c] DS3231: OK");
}

// ======================= ДАТЧИК: MODBUS =======================

static uint16_t crc16(const uint8_t *buf, size_t len) {
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < len; i++) {
    crc ^= buf[i];
    for (uint8_t b = 0; b < 8; b++)
      crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0xA001) : (uint16_t)(crc >> 1);
  }
  return crc;
}

// Приём ровно len байт с межсимвольным таймаутом.
// Возвращает число принятых байт.
static int readExact(uint8_t *buf, int len, uint32_t startTimeoutMs) {
  int got = 0;
  uint32_t t0 = millis();
  uint32_t lastByte = 0;

  while (got < len) {
    if (got == 0) {
      if (millis() - t0 > startTimeoutMs) break;
    } else {
      if (millis() - lastByte > MODBUS_INTERCHAR_MS) break;
    }

    if (Serial1.available()) {
      buf[got++] = (uint8_t)Serial1.read();
      lastByte = millis();
    }
  }
  return got;
}

// Чтение двух регистров ветра. Возвращает true при успехе.
static bool readWind(uint16_t &speedRaw, uint16_t &dirRaw) {
  uint8_t req[8] = {DEV_ADDR, 0x03,
                    (uint8_t)(REG_WIND_START >> 8), (uint8_t)(REG_WIND_START & 0xFF),
                    0x00, REG_WIND_COUNT, 0, 0};
  uint16_t c = crc16(req, 6);
  req[6] = (uint8_t)(c & 0xFF);
  req[7] = (uint8_t)(c >> 8);

  for (uint8_t attempt = 0; attempt < MODBUS_RETRIES; attempt++) {
    while (Serial1.available()) Serial1.read();

    Serial1.write(req, sizeof(req));
    Serial1.flush();

    // Заголовок: адрес, функция, число байт
    uint8_t hdr[3];
    if (readExact(hdr, 3, MODBUS_TIMEOUT_MS) != 3) { errTimeouts++; continue; }
    if (hdr[0] != DEV_ADDR || hdr[1] != 0x03) { errCrc++; continue; }

    uint8_t bc = hdr[2];
    if (bc != REG_WIND_COUNT * 2) { errCrc++; continue; }

    // Данные + CRC
    uint8_t body[8];
    int need = bc + 2;
    if (readExact(body, need, MODBUS_TIMEOUT_MS) != need) { errTimeouts++; continue; }

    uint8_t frame[16];
    frame[0] = hdr[0];
    frame[1] = hdr[1];
    frame[2] = hdr[2];
    memcpy(frame + 3, body, bc);

    uint16_t crcCalc = crc16(frame, (size_t)(3 + bc));
    uint16_t crcRecv = (uint16_t)(body[bc] | (body[bc + 1] << 8));
    if (crcCalc != crcRecv) { errCrc++; continue; }

    speedRaw = (uint16_t)((body[0] << 8) | body[1]);
    dirRaw = (uint16_t)((body[2] << 8) | body[3]);
    return true;
  }
  return false;
}

// ======================= СЕТЬ: CH9120 =======================

static void ethSend4(uint8_t data, uint8_t cmd) {
  uint8_t tx[4] = {0x57, 0xAB, cmd, data};
  Serial2.write(tx, 4);
  delay(10);
}

static void ethSend5(uint16_t data, uint8_t cmd) {
  uint8_t tx[5] = {0x57, 0xAB, cmd, (uint8_t)(data & 0xFF), (uint8_t)(data >> 8)};
  Serial2.write(tx, 5);
  delay(10);
}

static void ethSend7(const uint8_t data[4], uint8_t cmd) {
  uint8_t tx[7] = {0x57, 0xAB, cmd, data[0], data[1], data[2], data[3]};
  Serial2.write(tx, 7);
  delay(10);
}

static void ethSendBaud(uint32_t baud, uint8_t cmd) {
  uint8_t tx[7] = {0x57, 0xAB, cmd,
                   (uint8_t)(baud & 0xFF), (uint8_t)((baud >> 8) & 0xFF),
                   (uint8_t)((baud >> 16) & 0xFF), (uint8_t)(baud >> 24)};
  Serial2.write(tx, 7);
  delay(10);
}

// Настройка CH9120 как TCP Client → хаб.
static bool configureEth() {
  pinMode(ETH_CFG_PIN, OUTPUT);
  pinMode(ETH_RST_PIN, OUTPUT);

  // Вход в режим конфигурации
  digitalWrite(ETH_CFG_PIN, LOW);
  digitalWrite(ETH_RST_PIN, HIGH);
  delay(500);

  Serial2.begin(9600);   // конфигурация идёт на 9600
  delay(50);

  ethSend4(0x01, 0x10);              // режим: TCP Client
  delay(100);
  ethSend7(NODE_IP, 0x11);           // локальный IP
  delay(100);
  ethSend7(NETMASK, 0x12);           // маска
  delay(100);
  ethSend7(GATEWAY, 0x13);           // шлюз
  delay(100);
  ethSend5(HUB_PORT, 0x14);          // локальный порт
  delay(100);
  ethSend7(HUB_IP, 0x15);            // IP хаба
  delay(100);
  ethSend5(HUB_PORT, 0x16);          // порт хаба
  delay(100);
  ethSendBaud(ETH_BAUD, 0x21);       // baud UART CH9120
  delay(100);

  // Завершение конфигурации и сохранение
  uint8_t end1[3] = {0x57, 0xAB, 0x0D};
  Serial2.write(end1, 3);
  delay(200);
  uint8_t end2[3] = {0x57, 0xAB, 0x0E};
  Serial2.write(end2, 3);
  delay(200);
  uint8_t end3[3] = {0x57, 0xAB, 0x5E};
  Serial2.write(end3, 3);
  delay(500);

  digitalWrite(ETH_CFG_PIN, HIGH);   // выходим из режима конфигурации
  delay(100);

  Serial2.begin(ETH_BAUD);           // рабочий режим
  while (Serial2.available()) Serial2.read();

  pinMode(ETH_TCPCS_PIN, INPUT_PULLUP);
  return true;
}

static bool ethConnected() {
  return digitalRead(ETH_TCPCS_PIN) == LOW;
}

// ======================= ДИСПЛЕЙ =======================

static void drawDisplay() {
  if (!displayReady) return;

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  // Заголовок + статус сети
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.printf("WeaNet %s", NODE_ID);

  bool conn = ethConfigured && ethConnected();
  display.setCursor(96, 0);
  display.print(conn ? "TCP+" : "TCP-");

  display.drawLine(0, 8, 127, 8, SSD1306_WHITE);

  // Скорость (формат без %f — newlib-nano может не поддерживать float).
  // При пропадании датчика удерживаем последнюю валидную скорость.
  display.setTextSize(2);
  display.setCursor(0, 10);
  float shownSpeed = sensorOk ? curSpeed : lastValidSpeed;
  if (haveValidSpeed) {
    int v10 = (int)(shownSpeed * 10.0f + 0.5f);
    display.printf("%d.%d", v10 / 10, v10 % 10);
  } else {
    display.print(" -- ");
  }
  display.setTextSize(1);
  display.setCursor(78, 18);
  display.print("m/s");

  // Направление (удерживается при штиле и при пропадании датчика)
  display.setTextSize(2);
  display.setCursor(0, 28);
  if (haveValidDirection) {
    display.printf("%d", (int)(curDirection + 0.5f));
  } else {
    display.print(" --");
  }
  display.setTextSize(1);
  display.setCursor(78, 36);
  display.print("deg");

  // Порыв + класс Бофорта (по средней за период)
  int g10 = (int)(stats.gust * 10.0f + 0.5f);
  uint8_t bft = beaufortClass(stats.avgSpeed());
  display.setCursor(0, 46);
  display.printf("gust %d.%d  B:%u", g10 / 10, g10 % 10, (unsigned)bft);

  // Нижняя строка: min..max + calm, либо счётчики ошибок при потере датчика
  display.setCursor(0, 55);
  if (sensorOk) {
    int mn10 = stats.minSpeed > 900.0f ? 0 : (int)(stats.minSpeed * 10.0f + 0.5f);
    int mx10 = (int)(stats.maxSpeed * 10.0f + 0.5f);
    int calm = (int)(stats.calmPercent() + 0.5f);
    display.printf("%d.%d-%d.%d calm:%d%%",
                   mn10 / 10, mn10 % 10, mx10 / 10, mx10 % 10, calm);
  } else {
    // Датчик не отвечает: показываем счётчики ошибок (таймауты/CRC)
    display.printf("NO SENSOR %lu/%lu",
                   (unsigned long)errTimeouts, (unsigned long)errCrc);
  }

  display.display();
}

// ======================= ОТПРАВКА НА ХАБ =======================

static void sendTelemetry() {
  float dirAvg = 0.0f;
  float dirSigma = 0.0f;
  bool haveDir = stats.avgDirection(dirAvg, dirSigma);

  // Если за период не было валидного направления — удерживаем последнее
  if (!haveDir) dirAvg = lastValidDirection;

  float mean = stats.avgSpeed();
  float mn = stats.minSpeed > 900.0f ? 0.0f : stats.minSpeed;
  float gfac = stats.gustFactor();
  float calmPct = stats.calmPercent();
  uint8_t bft = beaufortClass(mean);

  char line[512];
  int n = snprintf(line, sizeof(line),
                   "{\"id\":\"%s\",\"type\":\"wind\",\"v\":%.2f,\"dir\":%.0f,\"sd\":%.2f,"
                   "\"gust\":%.2f,\"min\":%.2f,\"max\":%.2f,\"gdir\":%.0f,"
                   "\"gf\":%.2f,\"calm\":%.0f,\"bft\":%u,\"sig\":%.1f,"
                   "\"sv\":%.2f,\"sv2\":%.2f,\"ssin\":%.6f,\"scos\":%.6f,"
                   "\"dir_samples\":%lu,\"tout\":%lu,\"crc\":%lu,\"n\":%lu,\"t\":%lu}\n",
                   NODE_ID,
                   mean,
                   dirAvg,
                   stats.stdDevSpeed(),
                   stats.gust,
                   mn,
                   stats.maxSpeed,
                   stats.gustDirection,
                   gfac,
                   calmPct,
                   (unsigned)bft,
                   dirSigma,
                   stats.sumSpeed,
                   stats.sumSpeed2,
                   stats.sumSin,
                   stats.sumCos,
                   (unsigned long)stats.dirSamples,
                   (unsigned long)errTimeouts,
                   (unsigned long)errCrc,
                   (unsigned long)stats.samples,
                   (unsigned long)(millis() / 1000));

  if (n > 0) {
    Serial2.write((const uint8_t *)line, (size_t)n);
    Serial.printf("[net] tx: %s", line);
  }

  stats.reset();
  errTimeouts = 0;
  errCrc = 0;
}

// ======================= SETUP / LOOP =======================

static uint32_t lastPoll = 0;
static uint32_t lastSend = 0;
static uint32_t lastDisplay = 0;
static uint32_t lastReport = 0;

void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 3000) delay(10);

  Serial.println("\n=== WeaNet node: wind sensor + display + RTC + TCP ===");
  Serial.printf("Node ID: %s\n", NODE_ID);

  // RS-485
  Serial1.setTX(RS485_TX_PIN);
  Serial1.setRX(RS485_RX_PIN);
  Serial1.begin(9600);

  // I2C
  initI2C();
  initDisplay();
  initRTC();

  // Сеть
  Serial.println("[net] configuring CH9120 (TCP Client)...");
  ethConfigured = configureEth();
  Serial.printf("[net] CH9120 %s, hub %u.%u.%u.%u:%u\n",
                ethConfigured ? "configured" : "failed",
                HUB_IP[0], HUB_IP[1], HUB_IP[2], HUB_IP[3], HUB_PORT);

  stats.reset();
  lastPoll = millis();
  lastSend = millis();
}

void loop() {
  uint32_t now = millis();

  // ---- Опрос датчика 1 Гц ----
  if (now - lastPoll >= POLL_INTERVAL_MS) {
    lastPoll = now;

    uint16_t speedRaw = 0, dirRaw = 0;
    if (readWind(speedRaw, dirRaw)) {
      sensorOk = true;

      // Фильтр «нет данных»
      if (speedRaw == NO_DATA) {
        // пропускаем отсчёт
      } else {
        float speed = speedRaw * 0.01f;
        curSpeed = speed;
        lastValidSpeed = speed;
        haveValidSpeed = true;

        bool dirValid = (dirRaw != NO_DATA) && (speed >= DIR_MIN_SPEED);
        if (dirValid) {
          curDirection = (float)(dirRaw % 360);
          lastValidDirection = curDirection;
          haveValidDirection = true;
        } else if (haveValidDirection) {
          curDirection = lastValidDirection;  // удержание при штиле
        }

        stats.add(speed, curDirection, dirValid);
      }
    } else {
      sensorOk = false;
    }
  }

  // ---- Отправка на хаб раз в 10 с ----
  // Отправляем и при нуле отсчётов, если были ошибки связи с датчиком:
  // хаб должен видеть проблемы, а не тишину.
  if (now - lastSend >= SEND_INTERVAL_MS) {
    lastSend = now;
    bool hasData = stats.samples > 0;
    bool hasErrors = errTimeouts > 0 || errCrc > 0;
    if (ethConfigured && ethConnected() && (hasData || hasErrors)) {
      sendTelemetry();
    } else {
      stats.reset();
      errTimeouts = 0;
      errCrc = 0;
    }
  }

  // ---- Обновление дисплея 2 Гц ----
  if (now - lastDisplay >= DISPLAY_INTERVAL_MS) {
    lastDisplay = now;
    drawDisplay();
  }

  // ---- Отчёт в Serial раз в 10 с ----
  if (now - lastReport >= 10000) {
    lastReport = now;
    float mn = stats.minSpeed > 900.0f ? 0.0f : stats.minSpeed;
    Serial.printf("[node] V=%.2f dir=%.0f gust=%.2f(g%.0f) min=%.2f max=%.2f "
                  "gf=%.2f calm=%d%% B%u n=%lu err=%lu/%lu sensor=%s tcp=%s\n",
                  curSpeed, curDirection, stats.gust, stats.gustDirection,
                  mn, stats.maxSpeed, stats.gustFactor(),
                  (int)(stats.calmPercent() + 0.5f),
                  (unsigned)beaufortClass(stats.avgSpeed()),
                  (unsigned long)stats.samples,
                  (unsigned long)errTimeouts, (unsigned long)errCrc,
                  sensorOk ? "OK" : "no",
                  ethConnected() ? "up" : "down");
  }
}
