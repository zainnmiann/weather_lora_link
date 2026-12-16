#include "cell_uplink.h"

#include "sim800.h"
#include "upload_batch.h"
#include "upload_queue.h"

#if defined(ARDUINO_ARCH_ESP32)
#include <esp_random.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#endif

namespace celluplink {

#if defined(ARDUINO_ARCH_ESP32)
static uint64_t nowMs() { return uint64_t(esp_timer_get_time() / 1000); }
static uint32_t rnd() { return esp_random(); }
static SemaphoreHandle_t qLock;
struct Lock {  // the queue is shared with the main task
  Lock() { xSemaphoreTake(qLock, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(qLock); }
};
#else
static uint64_t nowMs() {  // millis() wraps after 49 days
  static uint32_t last = 0, high = 0;
  const uint32_t m = millis();
  if (m < last) high++;
  last = m;
  return (uint64_t(high) << 32) | m;
}
static uint32_t rnd() { return uint32_t(random(0x7FFFFFFF)); }
struct Lock {};  // one thread: tick() only appends, and removal is by id
#endif

static const int kBatchMax = 16;  // ~1.2 KB per POST: small enough for a weak 2G link
static upload::Queue<kQueueMax> q;
static Config cfg;
static Sim800* modem;
static uint32_t upOk = 0, upFail = 0, readingsSent = 0;

void enqueue(const uint8_t* frame, uint8_t station, uint32_t ageS) {
  Lock l;
  const uint32_t now = uint32_t(nowMs() / 1000);
  q.push(frame, station, ageS < now ? now - ageS : 0);
}

int queued() {
  Lock l;
  return q.count();
}

static uint32_t droppedCount() {
  Lock l;
  return q.dropped();
}

// One round of the upload loop. Returns how long to wait before the next round (ms).
static uint32_t step() {
  static upload::Item batch[kBatchMax];
  static uint8_t frames[kBatchMax][upload::kFrameLen];
  static uint32_t ages[kBatchMax];
  static char body[upload::capacityFor(kBatchMax)];
  static bool modemOk = false, bearer = false;
  static int failures = 0;
  static uint32_t backoffMs = 30000;
  static uint64_t lastStatus = 0;
  char resp[96];

  if (!modemOk || modem->powerLost()) {
    modem->clearPowerLost();
    modemOk = modem->probe();
    bearer = false;
    if (!modemOk) {
      Serial.println("[cell] modem does not answer (power? wiring?); retrying in 60 s");
      return 60000;
    }
  }
  if (!lastStatus || nowMs() - lastStatus > 60000) {
    lastStatus = nowMs();
    const bool sim = modem->simReady();
    const int reg = modem->registration(), csq = modem->signal();
    Serial.printf("[cell] sim %s, registration %d, signal %d/31, bearer %s, queue %d, uploads ok %lu fail %lu, "
                  "readings sent %lu, dropped %lu\n",
                  sim ? "ready" : "NOT READY", reg, csq, bearer ? "up" : "down", queued(), (unsigned long)upOk,
                  (unsigned long)upFail, (unsigned long)readingsSent, (unsigned long)droppedCount());
  }
  if (!queued() || strlen(cfg.url) == 0) return 1000;
  const int reg = modem->registration();
  if (reg != 1 && reg != 5) {
    Serial.printf("[cell] not registered on the network (%d); waiting\n", reg);
    return 15000;
  }
  if (!bearer && !(bearer = modem->bearerOpen(cfg.apn))) {
    failures++;
    Serial.printf("[cell] GPRS bearer failed (%d in a row); retry in %lu s\n", failures,
                  (unsigned long)(backoffMs / 1000));
  } else {
    int n;
    {
      Lock l;
      n = q.take(kBatchMax, batch);
    }
    const uint32_t now = uint32_t(nowMs() / 1000);
    for (int i = 0; i < n; i++) {
      memcpy(frames[i], batch[i].frame, upload::kFrameLen);
      ages[i] = now - batch[i].measuredS;
    }
    const size_t len = n ? upload::build(batch[0].station, frames, ages, n, cfg.key, cfg.keyLen, body, sizeof(body)) : 0;
    const int status = len ? modem->post(cfg.url, "text/plain", body, len, resp, sizeof(resp)) : -1;
    if (status == 200 && strncmp(resp, "OK", 2) == 0) {
      {
        Lock l;
        q.remove(batch, n);
      }
      upOk++;
      readingsSent += n;
      failures = 0;
      backoffMs = 30000;
      Serial.printf("[cell] uploaded %d readings of station %u: %s", n, batch[0].station, resp);
      if (!strchr(resp, '\n')) Serial.println();
      return 0;  // more queued? send the next batch right away
    }
    failures++;
    upFail++;
    bearer = false;  // re-check the bearer before the next try
    Serial.printf("[cell] upload of %d readings failed: HTTP %d %s (%d in a row); retry in %lu s\n", n, status, resp,
                  failures, (unsigned long)(backoffMs / 1000));
    if (status == 403) Serial.println("[cell] server rejected the signature: station key does not match the server");
  }
  if (failures % 3 == 0) modem->bearerClose();
  if (failures >= 6) {
    modemOk = modem->restart();
    failures = 0;
  }
  const uint32_t wait = backoffMs + rnd() % 5000;
  backoffMs = min<uint32_t>(backoffMs * 2, 300000);
  return wait;
}

#if defined(ARDUINO_ARCH_ESP32)
static void feedWdt() { esp_task_wdt_reset(); }

static void task(void*) {
  esp_task_wdt_add(NULL);
  modem->setLog(&Serial);
  modem->setTick(feedWdt);
  for (;;) {
    feedWdt();
    const uint32_t until = millis() + step();
    while (int32_t(until - millis()) > 0) {
      feedWdt();
      delay(200);
    }
  }
}

void begin(const Config& c) {
  cfg = c;
  qLock = xSemaphoreCreateMutex();
  modem = new Sim800(Serial1, cfg.rxPin, cfg.txPin);
  xTaskCreatePinnedToCore(task, "cell", 8192, nullptr, 1, nullptr, cfg.core);
}
#else
void begin(const Config& c) {
  cfg = c;
  modem = new Sim800(*cfg.serial, -1, -1);
  modem->setLog(&Serial);
  modem->setTick(cfg.tick);
}

void service() {
  static uint64_t nextAt = 0;
  static bool busy = false;
  if (busy || !modem || nowMs() < nextAt) return;
  busy = true;  // tick() must not come back in here
  const uint32_t wait = step();
  busy = false;
  nextAt = nowMs() + wait;
}
#endif

}  // namespace celluplink
