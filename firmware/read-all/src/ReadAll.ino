/*
  YGC-CSM MINI / SMS-64 — полный опрос всех регистров Modbus.

  Читает блок 0x0000..0x0010 (17 регистров) одним запросом,
  затем отдельно 0x0014 (протокол) и 0x0020 (адрес устройства).
  Каждые 5 секунд печатает таблицу: регистр, HEX, DEC, расшифровка.

  ESP32-C3 + MAX13487 (автонаправление, EN не нужен)
  RX = 4, TX = 5
*/

#include <Arduino.h>

#define RX_PIN 4
#define TX_PIN 5

static const uint8_t DEV_ADDR = 1;
static const uint8_t BLOCK_START = 0x00;
static const uint8_t BLOCK_COUNT = 17;   // 0x0000..0x0010

// ---- CRC16 Modbus ----
uint16_t crc16(const uint8_t *buf, size_t len) {
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < len; i++) {
    crc ^= buf[i];
    for (uint8_t b = 0; b < 8; b++)
      crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : (crc >> 1);
  }
  return crc;
}

// ---- Запрос чтения регистров, возвращает число прочитанных регистров или -1 ----
int readRegs(uint8_t start, uint8_t count, uint16_t *out) {
  uint8_t req[8] = {DEV_ADDR, 0x03, 0x00, start, 0x00, count, 0, 0};
  uint16_t c = crc16(req, 6);
  req[6] = c & 0xFF;
  req[7] = c >> 8;

  while (Serial1.available()) Serial1.read();      // очистка
  Serial1.write(req, sizeof(req));
  Serial1.flush();

  // ждём заголовок: addr, func, bytecount
  uint8_t hdr[3];
  int got = 0;
  uint32_t t0 = millis();
  while (got < 3 && millis() - t0 < 300) {
    if (Serial1.available()) hdr[got++] = Serial1.read();
  }
  if (got < 3) return -1;
  if (hdr[0] != DEV_ADDR || hdr[1] != 0x03) {
    Serial.printf("  !! bad header %02X %02X %02X\n", hdr[0], hdr[1], hdr[2]);
    return -1;
  }

  uint8_t bc = hdr[2];
  if (bc != count * 2) {
    Serial.printf("  !! byte count %u != expected %u\n", bc, count * 2);
    return -1;
  }

  uint8_t body[64];
  got = 0;
  t0 = millis();
  while (got < bc + 2 && millis() - t0 < 300) {
    if (Serial1.available() && got < (int)sizeof(body)) body[got++] = Serial1.read();
  }
  if (got < bc + 2) {
    Serial.printf("  !! short body %d/%u\n", got, bc + 2);
    return -1;
  }

  // CRC
  uint8_t frame[70];
  frame[0] = hdr[0]; frame[1] = hdr[1]; frame[2] = hdr[2];
  memcpy(frame + 3, body, bc);
  uint16_t crcCalc = crc16(frame, 3 + bc);
  uint16_t crcRecv = body[bc] | (body[bc + 1] << 8);
  if (crcCalc != crcRecv) {
    Serial.printf("  !! CRC calc %04X recv %04X\n", crcCalc, crcRecv);
    return -1;
  }

  for (int i = 0; i < count; i++)
    out[i] = (body[i * 2] << 8) | body[i * 2 + 1];
  return count;
}

// ---- Расшифровка регистра ----
void describe(uint8_t reg, uint16_t v) {
  if (v == 0x7FFF) { Serial.print("  <- нет данных (0x7FFF)"); return; }

  switch (reg) {
    case 0x00: Serial.printf("  Температура: %.1f C", (int16_t)v / 10.0); break;
    case 0x01: Serial.printf("  Влажность: %.1f %%RH", v / 10.0); break;
    case 0x02: Serial.printf("  Освещённость (ул): %u Lux", v * 10); break;
    case 0x03: Serial.printf("  Освещённость (нар/вн): %u Lux", v); break;
    case 0x04: Serial.printf("  Освещённость (внутр): %u Lux", v * 10); break;
    case 0x06: Serial.printf("  Давление: %.1f hPa", v / 10.0); break;
    case 0x07: Serial.printf("  Радиация: %u W/m2", v); break;
    case 0x09: Serial.printf("  Интенсивность дождя: %.2f mm/min", v * 0.03); break;
    case 0x0A: Serial.printf("  Осадки суммарно: %.1f mm", v / 10.0); break;
    case 0x0B: Serial.printf("  СКОРОСТЬ ВЕТРА: %.2f м/с", v * 0.01); break;
    case 0x0C: Serial.printf("  НАПРАВЛЕНИЕ (факт): %u°", v); break;
    case 0x0D: Serial.printf("  Направление (УЗ): %u°", v); break;
    case 0x0E: Serial.printf("  Компас: %u°", v); break;
    case 0x10: Serial.printf("  Множитель baud: %u (=> %u bps)", v, v * 4800); break;
    case 0x14: Serial.printf("  Протокол: %u (0=YG, 1=MODBUS-RTU, 2=YG)", v); break;
    case 0x20: Serial.printf("  Адрес устройства: %u", v); break;
    default: break;
  }
}

void dumpBlock() {
  uint16_t regs[BLOCK_COUNT];
  int n = readRegs(BLOCK_START, BLOCK_COUNT, regs);
  if (n < 0) {
    Serial.println("  блок 0x00..0x10: НЕТ ОТВЕТА");
  } else {
    for (int i = 0; i < n; i++) {
      Serial.printf("  0x%04X = 0x%04X (%5u)", BLOCK_START + i, regs[i], regs[i]);
      describe(BLOCK_START + i, regs[i]);
      Serial.println();
    }
  }

  uint16_t one;
  if (readRegs(0x14, 1, &one) == 1) {
    Serial.printf("  0x0014 = 0x%04X (%5u)", one, one);
    describe(0x14, one);
    Serial.println();
  }
  delay(500);
  if (readRegs(0x20, 1, &one) == 1) {
    Serial.printf("  0x0020 = 0x%04X (%5u)", one, one);
    describe(0x20, one);
    Serial.println();
  }
}

void setup() {
  Serial.begin(115200);
  delay(1500);
  Serial.println("\n=== YGC-CSM: полный опрос регистров ===");
  Serial1.begin(9600, SERIAL_8N1, RX_PIN, TX_PIN);
  delay(500);
}

void loop() {
  Serial.println("-----------------------------------------");
  dumpBlock();
  Serial.println();
  delay(4500);
}
