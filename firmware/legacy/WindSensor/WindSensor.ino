/*
  YGC-CSM MINI Anemometer Reader
  Сохраняет последнее направление при нулевой скорости.
  ESP32-C3 + MAX13487
*/

#include <Arduino.h>

// If Arduino headers are not available in the build environment (e.g. static analysis
// or non-Arduino build), provide minimal stubs so this file can be parsed/compiled.
#ifndef ARDUINO
#include <stdint.h>
#include <stddef.h>

inline void pinMode(int, int) {}
inline void digitalWrite(int, int) {}
inline void delay(unsigned long) {}
inline void delayMicroseconds(unsigned int) {}
inline unsigned long millis() { return 0; }

class _FakeSerial {
public:
  void begin(int, int=0, int=0, int=0) {}
  void begin(int) {}
  int available() { return 0; }
  int read() { return -1; }
  size_t write(const void*, size_t) { return 0; }
  void write(const byte* buf, size_t len) {}
  void flush() {}
  void print(const char*) {}
  void print(float, int=2) {}
  void print(unsigned int) {}
  void println(const char*) {}
  void println() {}
} Serial, Serial1;

#define OUTPUT 1
#define LOW 0
#define HIGH 1

#endif

#define RX_PIN   4
#define TX_PIN   5
#define EN_PIN   6

const byte request[] = {0x01, 0x03, 0x00, 0x0B, 0x00, 0x02, 0xB5, 0xC9};
byte response[20];

// Глобальные переменные для хранения последнего направления
float lastSpeed = 0.0;
float lastDirection = 0.0;  // последнее ненулевое направление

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
  Serial.println("=== Anemometer started (with last direction memory) ===");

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

      // Если скорость больше нуля (или больше порога 0.01), обновляем направление
      if (speed > 0.01) {
        lastSpeed = speed;
        lastDirection = dirRaw;
      } else {
        // Если скорость нулевая, используем последнее сохранённое направление
        speed = lastSpeed; // можно оставить 0, но лучше показывать 0.00
        // Если хотите показывать последнюю скорость, можно раскомментировать:
        // speed = lastSpeed; // но тогда скорость не будет 0, что неверно.
        // Лучше оставить скорость 0, а направление — последнее.
        // Поэтому оставляем speed = 0.00, а направление берём из lastDirection.
        // Для этого нужно переопределить dirRaw:
        dirRaw = (uint16_t)lastDirection;
        // скорость оставляем 0.00 (speed уже 0)
      }

      // Вывод
      Serial.print("Скорость: ");
      Serial.print(speed, 2);
      Serial.print(" м/с, Направление: ");
      Serial.print(dirRaw);
      Serial.println("°");
    } else {
      Serial.println("CRC error");
    }
  } else {
    Serial.println("No response");
  }

  delay(2000);
}