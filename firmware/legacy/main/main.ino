#include <Arduino.h>
#include <math.h>

// ===== Пины и Modbus =====
#define RX_PIN   4
#define TX_PIN   5
#define EN_PIN   6

const byte request[] = {0x01, 0x03, 0x00, 0x0B, 0x00, 0x02, 0xB5, 0xC9};
byte response[20];

// ===== Параметры статистики =====
const int PERIOD_MEASUREMENTS = 300;   // 10 мин / 2 сек = 300
const int GUST_WINDOW = 2;             // 2 измерения ≈ 4 сек (близко к 3 сек)
float speedHistory[PERIOD_MEASUREMENTS];
float dirHistory[PERIOD_MEASUREMENTS];
int historyCount = 0;

float gustWindow[GUST_WINDOW];
int gustIndex = 0;
int gustFilled = 0;

float maxGust = 0.0;                  // максимальное 3‑сек среднее за период

unsigned long periodStart = 0;
bool periodReady = false;

// ===== Последнее направление для нулевой скорости =====
float lastDirection = 0.0;
bool hasValidDirection = false;

// ===== Вспомогательные функции =====

// CRC16 Modbus
uint16_t calcCRC(const byte* data, size_t len) {
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (uint8_t bit = 0; bit < 8; bit++) {
      if (crc & 0x0001) crc = (crc >> 1) ^ 0xA001;
      else crc >>= 1;
    }
  }
  return crc;
}

// Круговая статистика – среднее направление и R
void circularStats(float* anglesDeg, int n, float& meanDeg, float& R) {
  double sumSin = 0.0, sumCos = 0.0;
  for (int i = 0; i < n; i++) {
    double rad = anglesDeg[i] * PI / 180.0;
    sumSin += sin(rad);
    sumCos += cos(rad);
  }
  double meanSin = sumSin / n;
  double meanCos = sumCos / n;
  R = sqrt(meanSin*meanSin + meanCos*meanCos);
  meanDeg = atan2(meanSin, meanCos) * 180.0 / PI;
  if (meanDeg < 0) meanDeg += 360.0;
}

// Круговое стандартное отклонение (в градусах) через R
float circularStdDev(float R) {
  if (R > 0.9999) return 0.0;
  return sqrt(-2.0 * log(R)) * 180.0 / PI;
}

// Обычное стандартное отклонение
float stdDev(float* arr, int n, float mean) {
  if (n < 2) return 0.0;
  float sqSum = 0.0;
  for (int i = 0; i < n; i++) {
    float diff = arr[i] - mean;
    sqSum += diff * diff;
  }
  return sqrt(sqSum / (n - 1));
}

// ===== Setup =====
void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("=== WMO Wind Statistics (10-min period) ===");
  Serial1.begin(9600, SERIAL_8N1, RX_PIN, TX_PIN);
  pinMode(EN_PIN, OUTPUT);
  digitalWrite(EN_PIN, LOW);

  periodStart = millis();
}

// ===== Основной цикл =====
void loop() {
  // ---- Запрос к датчику ----
  digitalWrite(EN_PIN, HIGH);
  delayMicroseconds(10);
  Serial1.write(request, sizeof(request));
  Serial1.flush();
  digitalWrite(EN_PIN, LOW);
  delay(20);

  // ---- Чтение ответа ----
  int idx = 0;
  unsigned long start = millis();
  while (millis() - start < 200) {
    while (Serial1.available() && idx < sizeof(response)) {
      response[idx++] = Serial1.read();
      start = millis();
    }
    if (idx >= 9) break;
  }

  // ---- Обработка данных ----
  if (idx >= 9 && response[0] == 0x01 && response[1] == 0x03 && response[2] == 0x04) {
    uint16_t crcCalc = calcCRC(response, idx - 2);
    uint16_t crcRecv = (response[idx - 1] << 8) | response[idx - 2];
    if (crcCalc == crcRecv) {
      uint16_t speedRaw = (response[3] << 8) | response[4];
      uint16_t dirRaw   = (response[5] << 8) | response[6];
      float speed = speedRaw * 0.01;

      // ---- Обновление последнего направления ----
      if (speed > 0.01) {
        lastDirection = dirRaw;
        hasValidDirection = true;
      }

      // ---- Текущее отображение (ежесекундное) ----
      float dispSpeed = speed;
      uint16_t dispDir;
      if (speed > 0.01) dispDir = dirRaw;
      else dispDir = hasValidDirection ? (uint16_t)lastDirection : 0;

      Serial.print("Текущие: Скорость ");
      Serial.print(dispSpeed, 2);
      Serial.print(" м/с, Направление ");
      Serial.print(dispDir);
      Serial.println("°");

      // ---- Накопление статистики за период (только при скорости > 0.01) ----
      if (speed > 0.01 && historyCount < PERIOD_MEASUREMENTS) {
        speedHistory[historyCount] = speed;
        dirHistory[historyCount] = dirRaw;
        historyCount++;

        // ---- Обновление окна для порыва ----
        gustWindow[gustIndex] = speed;
        gustIndex = (gustIndex + 1) % GUST_WINDOW;
        if (gustFilled < GUST_WINDOW) gustFilled++;

        // Вычисляем среднее по окну (если окно заполнено)
        if (gustFilled == GUST_WINDOW) {
          float sum = 0;
          for (int i = 0; i < GUST_WINDOW; i++) sum += gustWindow[i];
          float avg = sum / GUST_WINDOW;
          if (avg > maxGust) maxGust = avg;
        }
      }

      // ---- Проверка таймера 10 минут ----
      if (millis() - periodStart >= 600000UL) {  // 10 минут
        periodReady = true;
      }

      // ---- Если период завершён и есть данные ----
      if (periodReady && historyCount > 0) {
        // 1. Средняя скорость
        float sumSpeed = 0;
        for (int i = 0; i < historyCount; i++) sumSpeed += speedHistory[i];
        float meanSpeed = sumSpeed / historyCount;

        // 2. Среднее направление и R (круговая статистика)
        float meanDir, R;
        circularStats(dirHistory, historyCount, meanDir, R);

        // 3. Стандартное отклонение скорости
        float stdSpeed = stdDev(speedHistory, historyCount, meanSpeed);

        // 4. Стандартное отклонение направления (круговое)
        float stdDir = circularStdDev(R);

        // 5. Порыв (максимальное 3‑сек среднее за период)
        float gust = maxGust;

        // Вывод статистики
        Serial.println("\n===== Статистика за 10 минут =====");
        Serial.print("Средняя скорость: "); Serial.print(meanSpeed, 2); Serial.println(" м/с");
        Serial.print("Среднее направление: "); Serial.print(meanDir, 1); Serial.println("°");
        Serial.print("Порыв (max 3‑сек среднее): "); Serial.print(gust, 2); Serial.println(" м/с");
        Serial.print("Станд. отклонение скорости: "); Serial.print(stdSpeed, 3); Serial.println(" м/с");
        Serial.print("Станд. отклонение направления (круговое): "); Serial.print(stdDir, 1); Serial.println("°");
        Serial.print("Количество измерений: "); Serial.println(historyCount);
        Serial.println("===================================\n");

        // Сброс периода
        periodStart = millis();
        historyCount = 0;
        gustFilled = 0;
        gustIndex = 0;
        maxGust = 0.0;
        periodReady = false;
      }
    } else {
      Serial.println("CRC error");
    }
  } else {
    Serial.println("No response");
  }

  delay(2000);  // интервал опроса 2 секунды
}
