#include <Arduino.h>

#define RX_PIN   4
#define TX_PIN   5
#define EN_PIN   6

const byte request[] = {0x01, 0x03, 0x00, 0x0B, 0x00, 0x02, 0xB5, 0xC9};
byte response[20];

float lastDirection = 0.0;      // последнее достоверное направление
bool hasValidDirection = false; // флаг, было ли хоть одно измерение >0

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

void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("=== Anemometer (last direction memory) ===");
  Serial1.begin(9600, SERIAL_8N1, RX_PIN, TX_PIN);
  pinMode(EN_PIN, OUTPUT);
  digitalWrite(EN_PIN, LOW);
}

void loop() {
  // Отправка запроса
  digitalWrite(EN_PIN, HIGH);
  delayMicroseconds(10);
  Serial1.write(request, sizeof(request));
  Serial1.flush();
  digitalWrite(EN_PIN, LOW);
  delay(20);

  // Приём ответа
  int idx = 0;
  unsigned long start = millis();
  while (millis() - start < 200) {
    while (Serial1.available() && idx < sizeof(response)) {
      response[idx++] = Serial1.read();
      start = millis();
    }
    if (idx >= 9) break;
  }

  // Обработка
  if (idx >= 9 && response[0] == 0x01 && response[1] == 0x03 && response[2] == 0x04) {
    uint16_t crcCalc = calcCRC(response, idx - 2);
    uint16_t crcRecv = (response[idx - 1] << 8) | response[idx - 2];
    if (crcCalc == crcRecv) {
      uint16_t speedRaw = (response[3] << 8) | response[4];
      uint16_t dirRaw   = (response[5] << 8) | response[6];
      float speed = speedRaw * 0.01;

      // Если скорость больше порога (0.01 м/с), обновляем направление
      if (speed > 0.01) {
        lastDirection = dirRaw;
        hasValidDirection = true;
      }

      // Определяем, что выводить
      float displaySpeed = speed;
      uint16_t displayDir;
      if (speed > 0.01) {
        displayDir = dirRaw;             // текущее направление
      } else {
        // Если скорость нулевая, но было валидное направление – показываем его
        if (hasValidDirection) {
          displayDir = (uint16_t)lastDirection;
        } else {
          displayDir = 0;                // или прочерк, если ещё не было данных
        }
      }

      Serial.print("Скорость: ");
      Serial.print(displaySpeed, 2);
      Serial.print(" м/с, Направление: ");
      Serial.print(displayDir);
      Serial.println("°");
    } else {
      Serial.println("CRC error");
    }
  } else {
    Serial.println("No response");
  }

  delay(2000);
}
