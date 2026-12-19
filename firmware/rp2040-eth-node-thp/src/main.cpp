/*
  WeaNet — прикладная прошивка узла T/RH/P (тип "thp").

  Железо: Waveshare RP2040-ETH
    I2C0 (датчики):     SDA = GP4, SCL = GP5   (Wire)
    I2C1 (OLED):        SDA = GP2, SCL = GP3   (Wire1)
    CH9120 (сеть):      TX = GP20, RX = GP21   (UART1 = Serial2)

  Периферия (опциональна — прошивка не виснет без неё):
    - SHT45 (Sensirion SHT4x), I2C 0x44 — температура + влажность
    - BMP581 (Bosch), I2C 0x46/0x47 — атмосферное давление
    - OLED SSD1306 128x64, I2C 0x3C/0x3D
    - CH9120 в режиме TCP Client → хаб

  Логика:
    1. Опрос SHT45 + BMP581 раз в 1 с (документация: 0.2…1 Гц).
    2. Статистика за 10 секунд:
         - средние T/RH/P;
         - min/max температуры и давления;
         - суммы (st, srh, sp) для точной переагрегации на хабе.
    3. При ошибке датчика удерживаются последние валидные значения,
       счётчики ошибок уходят в телеметрию.
    4. Каждые 10 секунд — отправка строки JSON на хаб по TCP.
    5. Дисплей: T, RH, P + статус соединения, обновление 2 Гц.

  Датчики (сверено с даташитами):
    SHT45: команда 0xFD (высокая повторяемость), 6 байт, CRC8 poly 0x31/init 0xFF.
           T = -45 + 175*S_T/65535 (°C), RH = -6 + 125*S_RH/65535 (%).
    BMP581 (официальный BMP5 Sensor API Bosch):
           CHIP_ID (0x01) = 0x50/0x51; CMD (0x7E) = 0xB6 soft reset;
           OSR_CONFIG (0x36): osr_t/osr_p = 4x, press_en = 1;
           ODR_CONFIG (0x37): normal mode, ODR 1 Гц, deep_dis = 1;
           данные 0x1D..0x22 (6 байт): T = raw/65536 °C, P = raw/64 Па.

  Протокол на хаб (одна строка, '\n'):
    {"id":"thp-01","type":"thp","tc":21.5,"rh":45.2,"p":1013.2,
     "tmin":21.1,"tmax":21.9,"pmin":1012.9,"pmax":1013.5,
     "st":215.0,"srh":452.0,"sp":10132.0,"tout":0,"crc":0,"n":10,"t":12345}
*/

#include <Arduino.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// ======================= НАСТРОЙКИ =======================

// ---- Идентификация узла ----
static const char *NODE_ID = "thp-01";

// ---- Пины ----
static const int I2C0_SDA_PIN = 4;   // датчики SHT45 + BMP581
static const int I2C0_SCL_PIN = 5;
static const int I2C1_SDA_PIN = 2;   // OLED
static const int I2C1_SCL_PIN = 3;

// CH9120 (внутренние пины платы)
static const int ETH_TX_PIN = 20;
static const int ETH_RX_PIN = 21;
static const int ETH_CFG_PIN = 18;
static const int ETH_RST_PIN = 19;
static const int ETH_TCPCS_PIN = 17;  // LOW = TCP-соединение установлено

// ---- Сеть (хаб) ----
static const uint8_t HUB_IP[4] = {192, 168, 50, 10};
static const uint16_t HUB_PORT = 5000;
static const uint8_t NODE_IP[4] = {192, 168, 50, 21};
static const uint8_t NETMASK[4] = {255, 255, 255, 0};
static const uint8_t GATEWAY[4] = {192, 168, 50, 1};
static const uint32_t ETH_BAUD = 115200;

// ---- Датчики ----
static const uint8_t SHT45_ADDR = 0x44;
static const uint8_t SHT45_CMD_MEASURE = 0xFD;  // высокая повторяемость
static const uint8_t BMP_ADDR_PRIMARY = 0x46;
static const uint8_t BMP_ADDR_SECONDARY = 0x47;
static const uint8_t BMP_CHIP_ID = 0x50;
static const uint8_t BMP_REG_CHIP_ID = 0x01;
static const uint8_t BMP_REG_CMD = 0x7E;
static const uint8_t BMP_CMD_SOFT_RESET = 0xB6;
static const uint8_t BMP_REG_OSR_CONFIG = 0x36;
static const uint8_t BMP_REG_ODR_CONFIG = 0x37;
static const uint8_t BMP_REG_DATA_START = 0x1D;

// OSR_CONFIG: osr_t = 4x (0x02), osr_p = 4x (0x02), press_en = 1 (бит 6)
static const uint8_t BMP_OSR_VALUE = 0x02 | (0x02 << 3) | 0x40;  // 0x52
// ODR_CONFIG: normal mode (биты 0..1 = 1), ODR 1 Гц (0x1C в битах 2..6),
// deep_dis = 1 (бит 7) — глубокий сон отключён.
static const uint8_t BMP_ODR_VALUE = 0x01 | (0x1C << 2) | 0x80;  // 0xF1

// ---- Временные параметры ----
static const uint32_t POLL_INTERVAL_MS = 1000;     // опрос 1 Гц
static const uint32_t SEND_INTERVAL_MS = 10000;    // отправка на хаб 10 с
static const uint32_t DISPLAY_INTERVAL_MS = 500;   // обновление экрана 2 Гц
static const uint32_t SHT45_MEAS_MS = 12;          // пауза после 0xFD (>8.2 мс)
static const uint8_t I2C_RETRIES = 3;

// ---- Физические пределы (защита от мусора в данных) ----
static const float T_MIN = -45.0f;
static const float T_MAX = 125.0f;
static const float RH_MIN = 0.0f;
static const float RH_MAX = 100.0f;
static const float P_MIN_HPA = 300.0f;
static const float P_MAX_HPA = 1100.0f;

// ======================= СОСТОЯНИЕ =======================

Adafruit_SSD1306 display(128, 64, &Wire1, -1);

static bool displayReady = false;
static uint8_t displayAddr = 0;
static bool ethConfigured = false;

// Датчики: адрес BMP и признак готовности
static uint8_t bmpAddr = 0;
static bool shtReady = false;
static bool bmpReady = false;

// Текущие показания и последние валидные
static float curT = 0.0f;
static float curRH = 0.0f;
static float curP = 0.0f;
static float lastT = 0.0f;
static float lastRH = 0.0f;
static float lastP = 0.0f;
static bool haveT = false;
static bool haveRH = false;
static bool haveP = false;
static bool sensorsOk = false;

// Счётчики ошибок I2C за период
static uint32_t errTimeouts = 0;  // NACK / нет ответа / недобор байт
static uint32_t errCrc = 0;       // CRC fail / неверный CHIP_ID / мусор

// Статистика за период
struct Stats {
  uint32_t samples = 0;
  double sumT = 0.0;
  double sumRH = 0.0;
  double sumP = 0.0;
  float minT = 999.0f;
  float maxT = -999.0f;
  float minP = 9999.0f;
  float maxP = 0.0f;

  void reset() {
    samples = 0;
    sumT = 0.0;
    sumRH = 0.0;
    sumP = 0.0;
    minT = 999.0f;
    maxT = -999.0f;
    minP = 9999.0f;
    maxP = 0.0f;
  }

  void add(float t, float rh, float p) {
    samples++;
    sumT += t;
    sumRH += rh;
    sumP += p;
    if (t < minT) minT = t;
    if (t > maxT) maxT = t;
    if (p < minP) minP = p;
    if (p > maxP) maxP = p;
  }

  float avgT() const { return samples ? (float)(sumT / samples) : 0.0f; }
  float avgRH() const { return samples ? (float)(sumRH / samples) : 0.0f; }
  float avgP() const { return samples ? (float)(sumP / samples) : 0.0f; }
};

static Stats stats;

// ======================= I2C: БАЗОВЫЕ ОПЕРАЦИИ =======================

static bool i2cProbe(TwoWire &bus, uint8_t addr) {
  bus.beginTransmission(addr);
  return bus.endTransmission() == 0;
}

// Запись одного байта в регистр (регистровые датчики Bosch).
static bool regWrite(TwoWire &bus, uint8_t addr, uint8_t reg, uint8_t val) {
  bus.beginTransmission(addr);
  bus.write(reg);
  bus.write(val);
  if (bus.endTransmission() != 0) {
    errTimeouts++;
    return false;
  }
  return true;
}

// Чтение len байт из регистра (регистровые датчики Bosch).
static bool regRead(TwoWire &bus, uint8_t addr, uint8_t reg, uint8_t *buf, size_t len) {
  bus.beginTransmission(addr);
  bus.write(reg);
  if (bus.endTransmission(false) != 0) {  // repeated start
    errTimeouts++;
    return false;
  }
  size_t got = bus.requestFrom((int)addr, (int)len);
  if (got != len) {
    errTimeouts++;
    return false;
  }
  for (size_t i = 0; i < len; i++) buf[i] = (uint8_t)bus.read();
  return true;
}

// ======================= SHT45 =======================

// CRC8 Sensirion: полином 0x31, начальное значение 0xFF.
static uint8_t shtCrc(const uint8_t *data, size_t len) {
  uint8_t crc = 0xFF;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (uint8_t b = 0; b < 8; b++)
      crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
  }
  return crc;
}

static bool initSht45() {
  if (!i2cProbe(Wire, SHT45_ADDR)) {
    Serial.println("[i2c] SHT45: not found");
    return false;
  }
  // Пробное измерение: если CRC и данные вменяемы — датчик готов.
  Wire.beginTransmission(SHT45_ADDR);
  Wire.write(SHT45_CMD_MEASURE);
  if (Wire.endTransmission() != 0) {
    Serial.println("[i2c] SHT45: command failed");
    return false;
  }
  delay(SHT45_MEAS_MS);
  if (Wire.requestFrom((int)SHT45_ADDR, 6) != 6) {
    Serial.println("[i2c] SHT45: read failed");
    return false;
  }
  uint8_t buf[6];
  for (int i = 0; i < 6; i++) buf[i] = (uint8_t)Wire.read();
  bool ok = (shtCrc(buf, 2) == buf[2]) && (shtCrc(buf + 3, 2) == buf[5]);
  Serial.printf("[i2c] SHT45: %s\n", ok ? "OK" : "CRC failed");
  return ok;
}

static bool readSht45(float &t, float &rh) {
  Wire.beginTransmission(SHT45_ADDR);
  Wire.write(SHT45_CMD_MEASURE);
  if (Wire.endTransmission() != 0) {
    errTimeouts++;
    return false;
  }
  delay(SHT45_MEAS_MS);

  if (Wire.requestFrom((int)SHT45_ADDR, 6) != 6) {
    errTimeouts++;
    return false;
  }
  uint8_t buf[6];
  for (int i = 0; i < 6; i++) buf[i] = (uint8_t)Wire.read();

  if (shtCrc(buf, 2) != buf[2] || shtCrc(buf + 3, 2) != buf[5]) {
    errCrc++;
    return false;
  }

  uint16_t rawT = (uint16_t)((buf[0] << 8) | buf[1]);
  uint16_t rawRH = (uint16_t)((buf[3] << 8) | buf[4]);

  t = -45.0f + 175.0f * (float)rawT / 65535.0f;
  rh = -6.0f + 125.0f * (float)rawRH / 65535.0f;
  if (rh < RH_MIN) rh = RH_MIN;
  if (rh > RH_MAX) rh = RH_MAX;

  if (t < T_MIN || t > T_MAX) {
    errCrc++;
    return false;
  }
  return true;
}

// ======================= BMP581 =======================

static bool initBmp581() {
  if (i2cProbe(Wire, BMP_ADDR_PRIMARY)) bmpAddr = BMP_ADDR_PRIMARY;
  else if (i2cProbe(Wire, BMP_ADDR_SECONDARY)) bmpAddr = BMP_ADDR_SECONDARY;

  if (bmpAddr == 0) {
    Serial.println("[i2c] BMP581: not found");
    return false;
  }

  uint8_t id = 0;
  if (!regRead(Wire, bmpAddr, BMP_REG_CHIP_ID, &id, 1)) {
    Serial.println("[i2c] BMP581: chip id read failed");
    return false;
  }
  if (id != BMP_CHIP_ID && id != 0x51) {
    Serial.printf("[i2c] BMP581: unexpected chip id 0x%02X\n", id);
    errCrc++;
    return false;
  }

  // Soft reset (2 мс по даташиту, берём с запасом).
  regWrite(Wire, bmpAddr, BMP_REG_CMD, BMP_CMD_SOFT_RESET);
  delay(5);

  // Перечитать CHIP_ID после сброса — проверка, что датчик ожил.
  if (!regRead(Wire, bmpAddr, BMP_REG_CHIP_ID, &id, 1) || (id != BMP_CHIP_ID && id != 0x51)) {
    Serial.println("[i2c] BMP581: no response after reset");
    return false;
  }

  if (!regWrite(Wire, bmpAddr, BMP_REG_OSR_CONFIG, BMP_OSR_VALUE)) {
    Serial.println("[i2c] BMP581: OSR config failed");
    return false;
  }
  if (!regWrite(Wire, bmpAddr, BMP_REG_ODR_CONFIG, BMP_ODR_VALUE)) {
    Serial.println("[i2c] BMP581: ODR config failed");
    return false;
  }

  Serial.printf("[i2c] BMP581: OK at 0x%02X\n", bmpAddr);
  return true;
}

static bool readBmp581(float &t, float &p_hpa) {
  uint8_t b[6];
  if (!regRead(Wire, bmpAddr, BMP_REG_DATA_START, b, 6)) return false;

  // Температура: 24-бит, знаковая, разрешение 1/2^16 °C.
  int32_t rawT = (int32_t)(((uint32_t)b[2] << 16) | ((uint32_t)b[1] << 8) | b[0]);
  if (rawT & 0x800000) rawT |= 0xFF000000;
  t = (float)rawT / 65536.0f;

  // Давление: 24-бит, беззнаковое, разрешение 1/2^6 Па.
  uint32_t rawP = ((uint32_t)b[5] << 16) | ((uint32_t)b[4] << 8) | b[3];
  p_hpa = (float)rawP / 64.0f / 100.0f;

  if (p_hpa < P_MIN_HPA || p_hpa > P_MAX_HPA) {
    errCrc++;
    return false;
  }
  return true;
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

  digitalWrite(ETH_CFG_PIN, LOW);
  digitalWrite(ETH_RST_PIN, HIGH);
  delay(500);

  Serial2.begin(9600);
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

  uint8_t end1[3] = {0x57, 0xAB, 0x0D};
  Serial2.write(end1, 3);
  delay(200);
  uint8_t end2[3] = {0x57, 0xAB, 0x0E};
  Serial2.write(end2, 3);
  delay(200);
  uint8_t end3[3] = {0x57, 0xAB, 0x5E};
  Serial2.write(end3, 3);
  delay(500);

  digitalWrite(ETH_CFG_PIN, HIGH);
  delay(100);

  Serial2.begin(ETH_BAUD);
  while (Serial2.available()) Serial2.read();

  pinMode(ETH_TCPCS_PIN, INPUT_PULLUP);
  return true;
}

static bool ethConnected() {
  return digitalRead(ETH_TCPCS_PIN) == LOW;
}

// ======================= ДИСПЛЕЙ =======================

static void initDisplay() {
  if (i2cProbe(Wire1, 0x3C)) displayAddr = 0x3C;
  else if (i2cProbe(Wire1, 0x3D)) displayAddr = 0x3D;

  if (displayAddr == 0) {
    Serial.println("[i2c] SSD1306: not found");
    return;
  }
  displayReady = display.begin(SSD1306_SWITCHCAPVCC, displayAddr);
  Serial.printf("[i2c] SSD1306: %s at 0x%02X\n",
                displayReady ? "OK" : "init failed", displayAddr);
}

// Вывод float без %f (newlib-nano может не поддерживать float в printf).
static void printFixed(float value, int decimals, int width) {
  long scale = (decimals == 1) ? 10 : 100;
  long v = (long)(value * (float)scale + (value >= 0 ? 0.5f : -0.5f));
  long whole = v / scale;
  long frac = labs(v % scale);
  if (decimals == 1) display.printf("%*ld.%ld", width, whole, frac);
  else display.printf("%*ld.%02ld", width, whole, frac);
}

static void drawDisplay() {
  if (!displayReady) return;

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  display.setTextSize(1);
  display.setCursor(0, 0);
  display.printf("WeaNet %s", NODE_ID);
  bool conn = ethConfigured && ethConnected();
  display.setCursor(96, 0);
  display.print(conn ? "TCP+" : "TCP-");
  display.drawLine(0, 8, 127, 8, SSD1306_WHITE);

  float t = haveT ? (sensorsOk ? curT : lastT) : 0.0f;
  float rh = haveRH ? (sensorsOk ? curRH : lastRH) : 0.0f;
  float p = haveP ? (sensorsOk ? curP : lastP) : 0.0f;

  // Температура (крупно) + влажность
  display.setTextSize(2);
  display.setCursor(0, 12);
  if (haveT) printFixed(t, 1, 0);
  else display.print(" -- ");
  display.setTextSize(1);
  display.setCursor(66, 18);
  display.print("C");
  display.setCursor(78, 18);
  if (haveRH) printFixed(rh, 1, 0);
  else display.print("--");
  display.print("%");

  // Давление (крупно)
  display.setTextSize(2);
  display.setCursor(0, 30);
  if (haveP) printFixed(p, 1, 0);
  else display.print(" -- ");
  display.setTextSize(1);
  display.setCursor(78, 36);
  display.print("hPa");

  // Нижняя строка: min/max T и P, либо ошибки при потере датчиков
  display.setCursor(0, 52);
  if (sensorsOk) {
    display.print("T");
    printFixed(stats.minT > 900.0f ? 0.0f : stats.minT, 1, 0);
    display.print("..");
    printFixed(stats.maxT < -900.0f ? 0.0f : stats.maxT, 1, 0);
    display.print(" P");
    printFixed(stats.maxP, 1, 0);
  } else {
    display.printf("NO SENSOR %lu/%lu",
                   (unsigned long)errTimeouts, (unsigned long)errCrc);
  }

  display.display();
}

// ======================= ОТПРАВКА НА ХАБ =======================

static void sendTelemetry() {
  float meanT = stats.avgT();
  float meanRH = stats.avgRH();
  float meanP = stats.avgP();
  float mnT = stats.minT > 900.0f ? 0.0f : stats.minT;
  float mxT = stats.maxT < -900.0f ? 0.0f : stats.maxT;
  float mnP = stats.minP > 9000.0f ? 0.0f : stats.minP;
  float mxP = stats.maxP;

  char line[512];
  int n = snprintf(line, sizeof(line),
                   "{\"id\":\"%s\",\"type\":\"thp\",\"tc\":%.2f,\"rh\":%.1f,"
                   "\"p\":%.2f,\"tmin\":%.2f,\"tmax\":%.2f,\"pmin\":%.2f,"
                   "\"pmax\":%.2f,\"st\":%.3f,\"srh\":%.3f,\"sp\":%.3f,"
                   "\"tout\":%lu,\"crc\":%lu,\"n\":%lu,\"t\":%lu}\n",
                   NODE_ID,
                   meanT,
                   meanRH,
                   meanP,
                   mnT,
                   mxT,
                   mnP,
                   mxP,
                   stats.sumT,
                   stats.sumRH,
                   stats.sumP,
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

  Serial.println("\n=== WeaNet node thp: SHT45 + BMP581 + display + TCP ===");
  Serial.printf("Node ID: %s\n", NODE_ID);

  // I2C0 — датчики
  Wire.setSDA(I2C0_SDA_PIN);
  Wire.setSCL(I2C0_SCL_PIN);
  Wire.begin();
  Wire.setClock(400000);

  // I2C1 — дисплей
  Wire1.setSDA(I2C1_SDA_PIN);
  Wire1.setSCL(I2C1_SCL_PIN);
  Wire1.begin();
  Wire1.setClock(400000);

  shtReady = initSht45();
  bmpReady = initBmp581();
  initDisplay();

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

  // ---- Опрос датчиков 1 Гц ----
  if (now - lastPoll >= POLL_INTERVAL_MS) {
    lastPoll = now;

    bool tOk = false, rhOk = false, pOk = false;
    float t = 0.0f, rh = 0.0f, p = 0.0f;

    if (shtReady) {
      float sT = 0.0f, sRH = 0.0f;
      if (readSht45(sT, sRH)) {
        t = sT;
        rh = sRH;
        tOk = rhOk = true;
      }
    }

    if (bmpReady) {
      float bT = 0.0f, bP = 0.0f;
      if (readBmp581(bT, bP)) {
        // BMP581 даёт и температуру кристалла, но точнее — SHT45.
        // Если SHT45 нет, используем температуру BMP581 как запасную.
        if (!tOk && bT >= T_MIN && bT <= T_MAX) {
          t = bT;
          tOk = true;
        }
        p = bP;
        pOk = true;
      }
    }

    sensorsOk = tOk || rhOk || pOk;

    if (tOk) { curT = t; lastT = t; haveT = true; }
    if (rhOk) { curRH = rh; lastRH = rh; haveRH = true; }
    if (pOk) { curP = p; lastP = p; haveP = true; }

    // В статистику добавляем только полные отсчёты.
    if (tOk && rhOk && pOk) {
      stats.add(t, rh, p);
    }
  }

  // ---- Отправка на хаб раз в 10 с ----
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
    Serial.printf("[node] T=%.2f RH=%.1f P=%.2f n=%lu err=%lu/%lu "
                  "sht=%s bmp=%s tcp=%s\n",
                  curT, curRH, curP,
                  (unsigned long)stats.samples,
                  (unsigned long)errTimeouts, (unsigned long)errCrc,
                  shtReady ? "OK" : "no",
                  bmpReady ? "OK" : "no",
                  ethConnected() ? "up" : "down");
  }
}
