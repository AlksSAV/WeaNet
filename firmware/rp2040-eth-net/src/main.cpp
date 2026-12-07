/*
  WeaNet — тест сети на Waveshare RP2040-ETH (CH9120).

  CH9120 настраивается как TCP-сервер:
    IP:   192.168.5.200
    Порт: 5000
    Baud: 115200 (UART2 между RP2040 и CH9120)

  Что делает:
    - раз в секунду отправляет в TCP строку "WeaNet tick N"
    - всё, что приходит из TCP, печатает в USB-порт
    - раз в 2 сек печатает статус подключения клиента (пин TCPCS = GP17)

  Проверка с ПК:
    telnet 192.168.5.200 5000
    или  ncat 192.168.5.200 5000

  Пины CH9120 (внутренние, на гребёнку не выведены):
    GP20 = UART2 TX, GP21 = UART2 RX, GP18 = CFG, GP19 = RESET, GP17 = TCPCS
*/

#include <Arduino.h>
#include "CH9120.h"

static const int TCPCS_PIN = 17;      // низкий уровень = клиент подключён
static uint32_t lastSend = 0;
static uint32_t lastStatus = 0;
static uint32_t counter = 0;
static bool lastConnected = false;

void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 3000) delay(10);

  Serial.println("\n=== WeaNet / CH9120 network test ===");

  pinMode(TCPCS_PIN, INPUT_PULLUP);

  CH9120_init();

  Serial.println("CH9120 configured:");
  Serial.println("  mode : TCP server");
  Serial.println("  ip   : 192.168.5.200");
  Serial.println("  port : 5000");
  Serial.println("  baud : 115200");
  Serial.println("Connect from PC: telnet 192.168.5.200 5000");
  Serial.println();
}

void loop() {
  // 1. Всё из сети -> в USB
  while (Serial2.available()) {
    int c = Serial2.read();
    if (c >= 0) Serial.write((uint8_t)c);
  }

  // 2. Раз в секунду шлём в сеть
  if (millis() - lastSend >= 1000) {
    lastSend = millis();
    Serial2.printf("WeaNet tick %lu\r\n", (unsigned long)counter++);
  }

  // 3. Раз в 2 сек — статус TCP-соединения
  if (millis() - lastStatus >= 2000) {
    lastStatus = millis();
    bool connected = (digitalRead(TCPCS_PIN) == LOW);
    if (connected != lastConnected) {
      lastConnected = connected;
      Serial.println(connected ? "[net] client CONNECTED"
                               : "[net] client DISCONNECTED");
    }
  }
}
