// Cellular uplink: a queue of signed readings (33-byte wx frames) uploaded through a SIM800L to the cloud
// server (POST WXB1 batches, lib/cellmodem/upload_batch.h). Used by the cellular station (its own
// readings) and by the LoRa gateways (readings heard from stations): the ESP32 hop node and the
// standalone Wio-E5 gateway (relay_fw).
//
// The modem never blocks the radio:
//   - ESP32: the modem runs in its own FreeRTOS task; enqueue() only copies into RAM.
//   - STM32 (Wio-E5): there is one thread. Call service() from loop(); while it waits for the modem
//     (an upload can take a minute on a weak 2G link) it calls Config::tick every few milliseconds, which
//     must keep the radio going (receive, acknowledge, beacon) and feed the watchdog. tick may call
//     enqueue() but never service().
// A reading leaves the queue only after the server replied "200 OK ..."; failures back off 30 s -> 5 min,
// repeated failures reopen the bearer, then restart the modem. RAM only: a power loss loses the queue.
#pragma once
#include <Arduino.h>

namespace celluplink {

struct Config {
  const char* url = "";  // empty = the modem is exercised but nothing is sent
  const char* apn = "internet";
  const uint8_t* key = nullptr;  // station HMAC key (signs each batch)
  size_t keyLen = 0;
#if defined(ARDUINO_ARCH_ESP32)
  int rxPin = 16, txPin = 17;  // ESP32 pins wired to the modem's TXD / RXD
  int core = 0;
#else
  HardwareSerial* serial = nullptr;  // UART wired to the modem (pins chosen when it was constructed)
  void (*tick)() = nullptr;          // called while waiting for the modem
#endif
};

#if defined(ARDUINO_ARCH_ESP32)
static const int kQueueMax = 512;  // 42 h at one reading per 5 min
#else
static const int kQueueMax = 320;  // 64 KB of RAM: ~14 KB; 2.7 h for 10 stations at one reading per 5 min
#endif

void begin(const Config& c);
// Queues one signed reading of `station`, measured `ageS` seconds ago.
void enqueue(const uint8_t* frame, uint8_t station, uint32_t ageS = 0);
int queued();
#if !defined(ARDUINO_ARCH_ESP32)
void service();
#endif

}  // namespace celluplink
