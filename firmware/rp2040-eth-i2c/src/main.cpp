/*
  WeaNet — тест I2C-периферии на Waveshare RP2040-ETH.

  Проверяет и демонстрирует работу:
    - OLED SSD1306 128x64 (I2C 0x3C, реже 0x3D)
    - RTC DS3231          (I2C 0x68)

  Оба устройства на шине I2C1:
    GP2 = SDA, GP3 = SCL

  Поведение:
    - сканирует шину I2C и печатает найденные адреса;
    - если найден SSD1306 — инициализирует и выводит экран;
    - если найден DS3231 — читает время и температуру;
    - если RTC потерял питание (нет батарейки) — ставит время компиляции;
    - если устройство не найдено — сообщает в Serial, прошивка продолжает
      работать (важно: сейчас дисплея и RTC на столе может не быть).

  Прошивка не блокируется на отсутствующей периферии.
*/

#include <Arduino.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <RTClib.h>

// ---- Пины I2C1 ----
static const int I2C_SDA_PIN = 2;
static const int I2C_SCL_PIN = 3;

// ---- Адреса устройств ----
static const uint8_t SSD1306_ADDR_1 = 0x3C;
static const uint8_t SSD1306_ADDR_2 = 0x3D;
static const uint8_t DS3231_ADDR = 0x68;

// ---- Устройства ----
Adafruit_SSD1306 display(128, 64, &Wire1, -1);
RTC_DS3231 rtc;

static bool displayReady = false;
static bool rtcReady = false;
static uint8_t displayAddr = 0;

// ---- Проверка наличия устройства на шине ----
static bool i2cProbe(uint8_t addr) {
  Wire1.beginTransmission(addr);
  return Wire1.endTransmission() == 0;
}

// ---- Сканирование шины ----
static void scanI2C() {
  Serial.println("I2C scan (GP2=SDA, GP3=SCL):");
  uint8_t found = 0;
  for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
    if (i2cProbe(addr)) {
      Serial.printf("  found 0x%02X\n", addr);
      found++;
    }
  }
  if (found == 0) Serial.println("  no devices found");
}

// ---- Инициализация дисплея ----
static void initDisplay() {
  if (i2cProbe(SSD1306_ADDR_1)) displayAddr = SSD1306_ADDR_1;
  else if (i2cProbe(SSD1306_ADDR_2)) displayAddr = SSD1306_ADDR_2;

  if (displayAddr == 0) {
    Serial.println("SSD1306: not found (0x3C/0x3D)");
    return;
  }

  displayReady = display.begin(SSD1306_SWITCHCAPVCC, displayAddr);
  Serial.printf("SSD1306: %s at 0x%02X\n",
                displayReady ? "OK" : "init failed", displayAddr);

  if (displayReady) {
    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);
    display.display();
  }
}

// ---- Инициализация RTC ----
static void initRTC() {
  if (!i2cProbe(DS3231_ADDR)) {
    Serial.println("DS3231: not found (0x68)");
    return;
  }

  rtcReady = rtc.begin(&Wire1);
  if (!rtcReady) {
    Serial.println("DS3231: init failed");
    return;
  }

  if (rtc.lostPower()) {
    Serial.println("DS3231: lost power, setting compile time");
    rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));
  }

  DateTime now = rtc.now();
  Serial.printf("DS3231: OK, %02u.%02u.%04u %02u:%02u:%02u\n",
                now.day(), now.month(), now.year(),
                now.hour(), now.minute(), now.second());
}

// ---- Экран ----
static void drawScreen() {
  if (!displayReady) return;

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  // Заголовок
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print("WeaNet node");
  display.drawLine(0, 10, 127, 10, SSD1306_WHITE);

  if (rtcReady) {
    DateTime now = rtc.now();

    display.setCursor(0, 14);
    display.printf("%02u.%02u.%04u", now.day(), now.month(), now.year());

    display.setTextSize(2);
    display.setCursor(0, 24);
    display.printf("%02u:%02u:%02u", now.hour(), now.minute(), now.second());

    display.setTextSize(1);
    display.setCursor(0, 44);
    display.printf("T: %.1f C", rtc.getTemperature());
  } else {
    display.setCursor(0, 22);
    display.print("RTC not found");
  }

  // Нижняя строка — uptime
  uint32_t s = millis() / 1000;
  char buf[24];
  snprintf(buf, sizeof(buf), "up %02lu:%02lu:%02lu",
           (unsigned long)(s / 3600),
           (unsigned long)((s / 60) % 60),
           (unsigned long)(s % 60));
  display.setCursor(0, 54);
  display.print(buf);

  display.display();
}

void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 3000) delay(10);

  Serial.println("\n=== WeaNet / I2C test: SSD1306 + DS3231 ===");

  Wire1.setSDA(I2C_SDA_PIN);
  Wire1.setSCL(I2C_SCL_PIN);
  Wire1.begin();
  Wire1.setClock(400000);

  scanI2C();
  initDisplay();
  initRTC();

  Serial.println("ready\n");
}

void loop() {
  static uint32_t lastDraw = 0;
  static uint32_t lastReport = 0;

  // Экран обновляем раз в секунду
  if (millis() - lastDraw >= 1000) {
    lastDraw = millis();
    drawScreen();
  }

  // В Serial — раз в 5 секунд
  if (millis() - lastReport >= 5000) {
    lastReport = millis();
    uint32_t s = millis() / 1000;

    Serial.printf("[%lus] ", (unsigned long)s);
    if (rtcReady) {
      DateTime now = rtc.now();
      Serial.printf("RTC %02u.%02u.%04u %02u:%02u:%02u, T=%.1f C",
                    now.day(), now.month(), now.year(),
                    now.hour(), now.minute(), now.second(),
                    rtc.getTemperature());
    } else {
      Serial.print("RTC not found");
    }
    Serial.printf(" | display %s\n", displayReady ? "OK" : "not found");
  }
}
