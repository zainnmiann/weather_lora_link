// LakeLink node on the Wio-E5 / LoRa-E5 mini's own STM32WLE5JC (no ESP32, no AT firmware). Two roles:
//
//   relay   (ROLE 2): accepts readings addressed to it, acknowledges them and forwards them towards the
//                     gateway.
//   gateway (ROLE 3): the one sink of the network. Accepts readings, checks each station's signature, drops
//                     repeats and prints one `DELIVERED {json}` line per reading on the USB serial. Built with
//                     CELL_URL it uploads them itself through a SIM800L on its second UART (lib/cellmodem):
//                     the modem is driven from loop() and keeps the radio running while it waits, so a
//                     one-minute 2G upload never stops the network.
// Stations are ESP32 + LoRa radio (src/hop_node, ROLE 1); they speak the same protocol.
//
// Same rules as src/hop_node (lib/hoplink):
//   - every hop is acknowledged (HACK); a node keeps a packet until the next hop acknowledged it: 3 quick
//     tries, then waits of 5, 10, 20, 40, 60 s (jittered, never given up); repeats (same sender, link seq
//     and payload) are re-acknowledged but forwarded once
//   - every transmission, acknowledgements and beacons included, is checked against the duty-cycle budget
//     (90 % of the legal limit, sliding hour); with no airtime left a node does not acknowledge, so the
//     sender keeps the packet
//   - next hop chosen automatically (lib/hoplink/route.h): the gateway starts a routing epoch (BEACON)
//     every HOP_BEACON_S seconds, relays pass it on, every node sends to the neighbour with the cheapest
//     way to the gateway and moves on by itself when that neighbour stops answering. NEXT_HOP fixes it.
//   - the gateway keeps a boot counter in flash so its epochs after a restart are recognised as newer;
//     it is written once the gateway has run for a minute, so a reset loop cannot wear the flash out
//   - an 8 s watchdog resets the chip if the loop ever hangs
// Not yet: queue persistence in flash (a power loss loses queued packets) and sleep between packets (the
// radio listens continuously, ~6-7 mA).
#include <Arduino.h>
#include <IWatchdog.h>
#include <RadioLib.h>

#include "hmac_sha256.h"
#include "link.h"
#include "route.h"
#include "wx_config.h"  // WX_HMAC_KEY (from include/secrets.h or the placeholder)
#if ROLE == 3
#include <EEPROM.h>
#endif
#if ROLE == 3 && defined(CELL_URL)
#include "cell_uplink.h"
#ifndef CELL_APN
#define CELL_APN "internet"
#endif
#ifndef CELL_RX_PIN
#define CELL_RX_PIN PA3_ALT1  // header RX2 (USART2) <- modem TXD
#endif
#ifndef CELL_TX_PIN
#define CELL_TX_PIN PA2_ALT1  // header TX2 (USART2) -> modem RXD (through a divider: the SIM800L takes 2.8 V)
#endif
#endif

#ifndef ROLE
#error "ROLE must be 2 (relay) or 3 (gateway)"
#endif
#if ROLE != 2 && ROLE != 3
#error "relay_fw runs relays (ROLE 2) and the gateway (ROLE 3); stations are src/hop_node"
#endif
#ifndef NODE_ID
#error "NODE_ID must be set"
#endif
#ifndef HOP_BEACON_S
#define HOP_BEACON_S 120  // gateway: one routing epoch every 2 minutes
#endif

static const uint8_t kKey[] = WX_HMAC_KEY;
static const char* kRoleName = ROLE == 2 ? "relay" : "gateway";

static uint64_t nowMs() {  // millis() wraps after 49 days
  static uint32_t last = 0, high = 0;
  const uint32_t m = millis();
  if (m < last) high++;
  last = m;
  return (uint64_t(high) << 32) | m;
}

static void logf(const char* fmt, ...) {
  char buf[220];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  Serial.printf("%lus [%s %d] %s\n", (unsigned long)(nowMs() / 1000), kRoleName, NODE_ID, buf);
}

// ---- radio --------------------------------------------------------------------------------------
STM32WLx radio = new STM32WLx_Module();

// Antenna switch on the LoRa-E5 mini: PA4/PA5. Which TX path the Wio-E5-LE uses is NOT YET VERIFIED.
static const uint32_t kRfSwitchPins[] = {PA4, PA5, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC};
static const Module::RfSwitchMode_t kRfSwitchTable[] = {
    {STM32WLx::MODE_IDLE, {LOW, LOW}},
    {STM32WLx::MODE_RX, {HIGH, LOW}},
#if RFSW_USE_LP
    {STM32WLx::MODE_TX_LP, {HIGH, HIGH}},
#else
    {STM32WLx::MODE_TX_HP, {LOW, HIGH}},
#endif
    END_OF_MODE_TABLE,
};

static volatile bool rxFlag = false;
static void onRadioIrq() { rxFlag = true; }
static bool radioReady = false;

struct Stats {
  uint32_t in, dupIn, sent, acked, retries, refusedDuty, refusedNoRoute, dropped, bad, crc, radioErrors, delivered,
      rejected;
} stats;

static uint32_t airMs(size_t len) { return uint32_t(radio.getTimeOnAir(len) / 1000) + 1; }

static bool startRx() {
  const int st = radio.startReceive();
  if (st == RADIOLIB_ERR_NONE) return true;
  stats.radioErrors++;
  logf("startReceive failed (%d)", st);
  return false;
}

static bool radioInit() {
  // 125 kHz, CR 4/5, private sync word 0x12 (= SX127x 0x12 and the AT firmware's NET OFF), preamble 12,
  // TCXO 1.7 V. Same settings as the ESP32 nodes (WX_FREQ_MHZ / WX_SF / WX_TX_POWER_DBM).
  int st = radio.begin(RADIO_FREQ_MHZ, 125.0, RADIO_SF, 5, RADIOLIB_SX126X_SYNC_WORD_PRIVATE, RADIO_POWER_DBM, 12, 1.7);
  if (st != RADIOLIB_ERR_NONE) {
    logf("radio init failed (%d); retrying without TCXO", st);
    st = radio.begin(RADIO_FREQ_MHZ, 125.0, RADIO_SF, 5, RADIOLIB_SX126X_SYNC_WORD_PRIVATE, RADIO_POWER_DBM, 12, 0);
  }
  if (st != RADIOLIB_ERR_NONE) {
    logf("radio init failed (%d)", st);
    return false;
  }
  radio.setCRC(2);
  radio.setDio1Action(onRadioIrq);
  return startRx();
}

// ---- duty cycle: one-minute buckets, 61 summed so the window always covers a full hour ----------------
struct DutyCycle {
  static const int kBuckets = 61;
  uint32_t budgetMs = 0;
  uint64_t minute[kBuckets] = {0};
  uint32_t usedMs[kBuckets] = {0};
  void begin(float f) {
    struct Band {
      float lo, hi, duty;
    };
    static const Band bands[] = {{863.0f, 865.0f, 0.001f}, {865.0f, 868.0f, 0.01f},  {868.0f, 868.6f, 0.01f},
                                 {868.7f, 869.2f, 0.001f}, {869.4f, 869.65f, 0.10f}, {869.7f, 870.0f, 0.01f}};
    for (const Band& b : bands)
      if (b.lo <= f - 0.0625f && f + 0.0625f <= b.hi) budgetMs = uint32_t(3600000.0f * b.duty * 0.9f);
  }
  uint32_t used() {
    const uint64_t now = nowMs() / 60000;
    uint32_t s = 0;
    for (int i = 0; i < kBuckets; i++)
      if (now - minute[i] < uint64_t(kBuckets)) s += usedMs[i];
    return s;
  }
  bool allows(uint32_t ms) { return used() + ms <= budgetMs; }
  void record(uint32_t ms) {
    const uint64_t now = nowMs() / 60000;
    const int i = int(now % kBuckets);
    if (minute[i] != now) minute[i] = now, usedMs[i] = 0;
    usedMs[i] += ms;
  }
} duty;

static bool send(const uint8_t* frame, size_t len) {
  duty.record(airMs(len));  // counted even on failure: the chip may still have transmitted
  const int st = radio.transmit(frame, len);
  rxFlag = false;  // the TX-done interrupt also lands in onRadioIrq; it is not a received packet
  if (!startRx()) radioReady = radioInit();
  if (st != RADIOLIB_ERR_NONE) {
    stats.radioErrors++;
    logf("transmit failed (%d)", st);
    return false;
  }
  return true;
}

// ---- routing ------------------------------------------------------------------------------------
static hoplink::Router router;

#if ROLE == 3
// Boot counter in the emulated EEPROM (last flash page): 4 bytes "HOP1", then the counter (LE).
static uint32_t storedBoot() {
  eeprom_buffer_fill();
  if (eeprom_buffered_read_byte(0) != 'H' || eeprom_buffered_read_byte(1) != 'O' ||
      eeprom_buffered_read_byte(2) != 'P' || eeprom_buffered_read_byte(3) != '1')
    return 0;
  uint32_t v = 0;
  for (int i = 0; i < 4; i++) v |= uint32_t(eeprom_buffered_read_byte(4 + i)) << (8 * i);
  return v;
}

static void storeBoot(uint32_t v) {
  eeprom_buffer_fill();
  const char magic[] = "HOP1";
  for (int i = 0; i < 4; i++) eeprom_buffered_write_byte(i, uint8_t(magic[i]));
  for (int i = 0; i < 4; i++) eeprom_buffered_write_byte(4 + i, uint8_t(v >> (8 * i)));
  eeprom_buffer_flush();
}
static uint32_t bootCounter = 0;
#endif

static void routeBegin() {
  hoplink::Router::Config c;
  c.self = NODE_ID;
  c.role = ROLE == 2 ? hoplink::Router::kRelay : hoplink::Router::kGateway;
  c.beaconPeriodMs = uint32_t(HOP_BEACON_S) * 1000;
#ifdef NEXT_HOP
  c.fixedParent = NEXT_HOP;
#endif
#if ROLE == 3
  bootCounter = storedBoot() + 1;
  c.gatewayBoot = bootCounter;
#endif
  router.begin(c, uint32_t(random(0x7FFFFFFF)) | 1);
}

static void routePoll() {
  uint8_t frame[hoplink::kHdr + hoplink::kBeaconPayload + hoplink::kMac];
  const size_t n = router.poll(nowMs(), kKey, sizeof(kKey), frame, sizeof(frame));
  if (n && radioReady && duty.allows(airMs(n))) send(frame, n);
  if (router.takeChange()) {
    if (router.parent() >= 0)
      logf("route: next hop %d, cost %u, %u hops (%s)", router.parent(), router.cost(), router.hops(),
           hoplink::Router::reasonName(router.reason()));
    else
      logf("route: none (%s); readings wait, asking neighbours", hoplink::Router::reasonName(router.reason()));
  }
#if ROLE == 3
  static bool stored = false;
  if (!stored && nowMs() > 60000) {
    stored = true;
    storeBoot(bootCounter);
  }
#endif
}

// ---- outgoing queue (relay) ---------------------------------------------------------------------
#if ROLE == 2
struct Item {
  uint8_t payload[hoplink::kMaxPayload];
  uint8_t len, hops, attempts;
  uint16_t lseq;
  uint64_t nextTry;
  int sentTo;  // the next hop of the latest transmission
};
static const int kQueueMax = 64;
static Item queue[kQueueMax];
static int qHead = 0, qCount = 0;
static uint16_t myLseq;
static bool inflight = false, acked = false;
static uint64_t ackDeadline = 0;
static const uint16_t kBackoffS[] = {5, 10, 20, 40, 60};

static void enqueue(const uint8_t* payload, size_t len, uint8_t hops) {
  if (qCount == kQueueMax) {  // keep the newest: drop the oldest packet that is not in flight
    const int victim = (inflight && qCount > 1) ? 1 : 0;
    for (int i = victim; i < qCount - 1; i++) queue[(qHead + i) % kQueueMax] = queue[(qHead + i + 1) % kQueueMax];
    qCount--;
    stats.dropped++;
    logf("queue full: dropped the oldest waiting packet");
  }
  Item& it = queue[(qHead + qCount) % kQueueMax];
  memcpy(it.payload, payload, len);
  it.len = uint8_t(len);
  it.hops = hops;
  it.attempts = 0;
  it.lseq = ++myLseq;
  it.nextTry = 0;
  it.sentTo = -1;
  qCount++;
}

static void pump() {
  const uint64_t now = nowMs();
  if (inflight) {
    Item& it = queue[qHead];
    if (acked) {
      inflight = acked = false;
      stats.acked++;
      router.onAttempt(uint8_t(it.sentTo), true, now);
      logf("-> %d ok (lseq %u, try %u, queue %d)", it.sentTo, it.lseq, it.attempts + 1, qCount - 1);
      qHead = (qHead + 1) % kQueueMax;
      qCount--;
    } else if (now >= ackDeadline) {
      inflight = false;
      if (it.attempts < 255) it.attempts++;
      stats.retries++;
      router.onAttempt(uint8_t(it.sentTo), false, now);
      if (router.parent() >= 0 && router.parent() != it.sentTo) {
        it.attempts = 0;  // moved to another next hop: quick tries again
        it.nextTry = now + 300 + random(700);
      } else if (it.attempts < 3) {
        it.nextTry = now + 300 + random(700);
      } else {
        const int last = int(sizeof(kBackoffS) / sizeof(kBackoffS[0])) - 1;
        const uint32_t wait = kBackoffS[min(int(it.attempts) - 3, last)] * uint32_t(700 + random(600));
        it.nextTry = now + wait;
        logf("-> %d unreachable after %u tries; kept, retry in %lu s (queue %d)", it.sentTo, it.attempts,
             (unsigned long)(wait / 1000), qCount);
      }
    }
    return;
  }
  const int nextHop = router.parent();
  if (!qCount || !radioReady || nextHop < 0) return;
  Item& it = queue[qHead];
  if (now < it.nextTry) return;
  uint8_t frame[hoplink::kMaxFrame];
  const size_t n = hoplink::encodeFwd(NODE_ID, uint8_t(nextHop), it.lseq, it.hops, it.payload, it.len, kKey,
                                      sizeof(kKey), frame, sizeof(frame));
  if (!n) {
    logf("BUG: could not encode a frame; dropped");
    qHead = (qHead + 1) % kQueueMax;
    qCount--;
    stats.dropped++;
    return;
  }
  if (!duty.allows(airMs(n))) {
    it.nextTry = now + 5000;
    return;
  }
  it.sentTo = nextHop;
  stats.sent++;
  acked = false;
  if (send(frame, n)) {
    inflight = true;
    ackDeadline = nowMs() + WX_ACK_TIMEOUT_MS;
  } else {
    it.nextTry = nowMs() + 1000;
  }
}
#endif

#if ROLE == 2 && defined(TEST_SOURCE_S)
// Desk tests only: this relay also originates a signed fake reading (same 33-byte format as a station's,
// lib/wxlink/wx_frame.h) every TEST_SOURCE_S seconds, so a chain can be tested without a weather station.
#ifndef TEST_STATION_ID
#define TEST_STATION_ID NODE_ID
#endif
static void testSource() {
  static uint64_t next = 20000;  // first one after the routes had time to form
  static uint16_t boot = 0, seq = 0;
  const uint64_t now = nowMs();
  if (now < next) return;
  next = now + uint64_t(TEST_SOURCE_S) * 1000;
  if (!boot) boot = uint16_t(random(1, 65536));
  seq++;
  uint8_t p[33];
  memset(p, 0xA5, sizeof(p));
  p[0] = 2;
  p[1] = 0;
  p[2] = TEST_STATION_ID;
  p[3] = uint8_t(boot);
  p[4] = uint8_t(boot >> 8);
  p[5] = uint8_t(seq);
  p[6] = uint8_t(seq >> 8);
  uint8_t mac[32];
  const uint8_t* parts[] = {p};
  const size_t lens[] = {29};
  crypto::hmacSha256(kKey, sizeof(kKey), parts, lens, 1, mac);
  memcpy(p + 29, mac, 4);
  enqueue(p, sizeof(p), 0);
  logf("test reading: station %u boot %u seq %u queued (queue %d)", TEST_STATION_ID, boot, seq, qCount);
}
#endif

// ---- incoming -----------------------------------------------------------------------------------
struct Seen {
  uint8_t src;
  uint16_t lseq;
  uint8_t digest[8];
  uint64_t at;
  bool used;
};
static const int kSeenMax = 64;
static const uint64_t kSeenTtlMs = 600000;
static Seen seen[kSeenMax];
static int seenNext = 0;

static bool seenBefore(const hoplink::Frame& f, const uint8_t d[8]) {
  for (const Seen& s : seen)
    if (s.used && nowMs() - s.at < kSeenTtlMs && s.src == f.src && s.lseq == f.lseq && !memcmp(s.digest, d, 8))
      return true;
  return false;
}

static void remember(const hoplink::Frame& f, const uint8_t d[8]) {
  Seen& s = seen[seenNext];
  seenNext = (seenNext + 1) % kSeenMax;
  s.src = f.src;
  s.lseq = f.lseq;
  memcpy(s.digest, d, 8);
  s.at = nowMs();
  s.used = true;
}

#if ROLE == 3
// The station's signed reading (lib/wxlink/wx_frame.h, DATA version 2, 33 bytes): station id at 2, boot
// id at 3-4, seq at 5-6 (little-endian), mac at 29-32 = first 4 bytes of HMAC-SHA256(key, bytes 0-28).
static bool readingId(const uint8_t* p, size_t len, uint8_t& station, uint16_t& boot, uint16_t& seq) {
  if (len != 33 || p[0] != 2 || p[1] != 0) return false;
  uint8_t mac[32];
  const uint8_t* parts[] = {p};
  const size_t lens[] = {29};
  crypto::hmacSha256(kKey, sizeof(kKey), parts, lens, 1, mac);
  if (memcmp(mac, p + 29, 4) != 0) return false;
  station = p[2];
  boot = uint16_t(p[3] | p[4] << 8);
  seq = uint16_t(p[5] | p[6] << 8);
  return true;
}

// End-to-end repeats: the highest seq delivered per (station, boot), for the last 32 boots.
struct BootSeen {
  uint8_t station;
  uint16_t boot, top;
  uint32_t order;
  bool used;
};
static BootSeen boots[32];
static uint32_t bootOrder = 0;

static bool alreadyDelivered(uint8_t station, uint16_t boot, uint16_t seq) {
  for (BootSeen& b : boots)
    if (b.used && b.station == station && b.boot == boot) {
      if (seq == b.top || uint16_t(seq - b.top) >= 0x8000) return true;
      b.top = seq;
      b.order = ++bootOrder;
      return false;
    }
  BootSeen* slot = &boots[0];  // a free slot, else the boot heard from least recently
  for (BootSeen& b : boots) {
    if (!b.used) {
      slot = &b;
      break;
    }
    if (b.order < slot->order) slot = &b;
  }
  *slot = {station, boot, seq, ++bootOrder, true};
  return false;
}

static void deliver(const hoplink::Frame& f, float rssi, float snr) {
  uint8_t station;
  uint16_t boot, seq;
  if (!readingId(f.payload, f.payloadLen, station, boot, seq)) {
    stats.rejected++;
    logf("<- %d payload REJECTED (not a reading signed with our key)", f.src);
    return;
  }
  if (alreadyDelivered(station, boot, seq)) {
    logf("<- station %u boot %u seq %u: already have it, ignored", station, boot, seq);
    return;
  }
  stats.delivered++;
#if defined(CELL_URL)
  celluplink::enqueue(f.payload, station, 0);  // a few seconds old, more only after link retries
#endif
  char hex[2 * hoplink::kMaxPayload + 1];
  for (size_t i = 0; i < f.payloadLen; i++) snprintf(hex + 2 * i, 3, "%02x", f.payload[i]);
  Serial.printf("DELIVERED {\"station\":%u,\"boot\":%u,\"seq\":%u,\"hops\":%u,\"last_hop_from\":%u,\"rssi\":%d,"
                "\"snr\":%.1f,\"frame\":\"%s\"}\n",
                station, boot, seq, f.hops, f.src, int(rssi), snr, hex);
}
#endif

static void onFrame(const uint8_t* buf, size_t len, float rssi, float snr) {
  hoplink::Frame f;
  if (!hoplink::decode(buf, len, kKey, sizeof(kKey), f)) {
    stats.bad++;
    return;
  }
#ifdef BLOCK_IDS
  // Desk tests only: pretend not to hear these nodes, so a chain can be forced although every board is in range.
  static const uint8_t kBlocked[] = {BLOCK_IDS};
  for (uint8_t b : kBlocked)
    if (f.src == b) return;
#endif
  if (f.type == hoplink::kBeacon) {
    hoplink::Beacon b;
    if (hoplink::parseBeacon(f, b)) router.onBeacon(b, snr, nowMs());
    return;
  }
  if (f.type == hoplink::kSolicit) {
    router.onSolicit(f.src, nowMs());
    return;
  }
  if (f.dst != NODE_ID) return;
  if (f.type == hoplink::kHack) {
#if ROLE == 2
    if (inflight && qCount && f.src == queue[qHead].sentTo && f.lseq == queue[qHead].lseq) acked = true;
#endif
    return;
  }
  if (!duty.allows(airMs(hoplink::kHdr + hoplink::kMac))) {
    stats.refusedDuty++;
    logf("<- %d lseq %u refused: duty budget used up (sender keeps it)", f.src, f.lseq);
    return;
  }
  uint8_t d[8];
  hoplink::digest8(f.payload, f.payloadLen, d);
  const bool repeat = seenBefore(f, d);
#if ROLE == 2
  if (f.src == router.parent()) router.onDataFromParent(nowMs());  // we disagree about the tree
  if (!repeat && !router.acceptsData()) {
    stats.refusedNoRoute++;
    logf("<- %d lseq %u refused: no working route to the gateway (sender keeps it)", f.src, f.lseq);
    return;
  }
#endif
  if (repeat) {
    stats.dupIn++;
    logf("<- %d repeat lseq %u, re-acked", f.src, f.lseq);
  } else {
    remember(f, d);
    stats.in++;
#if ROLE == 2
    if (f.hops >= hoplink::kMaxHops) {
      logf("<- %d dropped: hop limit", f.src);
    } else {
      enqueue(f.payload, f.payloadLen, f.hops + 1);
      logf("<- %d lseq %u rssi %d snr %.1f, queued (%d)", f.src, f.lseq, int(rssi), snr, qCount);
    }
#else
    logf("<- %d lseq %u hops %u rssi %d snr %.1f", f.src, f.lseq, f.hops, int(rssi), snr);
    deliver(f, rssi, snr);
#endif
  }
  uint8_t hack[hoplink::kHdr + hoplink::kMac];
  const size_t n = hoplink::encodeHack(NODE_ID, f.src, f.lseq, kKey, sizeof(kKey), hack, sizeof(hack));
  send(hack, n);
}

// ---- the radio side: called from loop() and, on the gateway, while the modem works ----------------
static void status() {
  static uint64_t last = 0;
  if (nowMs() - last < 60000) return;
  last = nowMs();
  logf("route: next hop %d, cost %u, %u hops, epoch %lu, %d neighbours", router.parent(), router.cost(), router.hops(),
       (unsigned long)(router.epoch() & 0xFFFFF), router.neighbors(nowMs()));
  logf("status: in %lu (dup %lu), sent %lu, acked %lu, retries %lu, delivered %lu, rejected %lu, refused %lu+%lu, "
       "dropped %lu, bad %lu, crc %lu, radio errors %lu, airtime %lu/%lu ms/h, queue %d",
       (unsigned long)stats.in, (unsigned long)stats.dupIn, (unsigned long)stats.sent, (unsigned long)stats.acked,
       (unsigned long)stats.retries, (unsigned long)stats.delivered, (unsigned long)stats.rejected,
       (unsigned long)stats.refusedDuty, (unsigned long)stats.refusedNoRoute, (unsigned long)stats.dropped,
       (unsigned long)stats.bad, (unsigned long)stats.crc, (unsigned long)stats.radioErrors,
       (unsigned long)duty.used(), (unsigned long)duty.budgetMs,
#if ROLE == 2
       qCount
#elif defined(CELL_URL)
       celluplink::queued()
#else
       0
#endif
  );
}

static void radioSide() {
  IWatchdog.reload();
  if (radioReady && rxFlag) {
    rxFlag = false;
    uint8_t buf[hoplink::kMaxFrame + 8];
    size_t len = radio.getPacketLength();
    if (len > sizeof(buf)) len = sizeof(buf);
    const int st = radio.readData(buf, len);
    const float rssi = radio.getRSSI(), snr = radio.getSNR();
    if (!startRx()) radioReady = radioInit();
    if (st == RADIOLIB_ERR_NONE) onFrame(buf, len, rssi, snr);
    else if (st == RADIOLIB_ERR_CRC_MISMATCH) stats.crc++;
    else stats.radioErrors++;
  }
  static uint64_t lastInit = 0;
  if (!radioReady && nowMs() - lastInit > 10000) {
    lastInit = nowMs();
    radioReady = radioInit();
    logf("radio %s", radioReady ? "answers again" : "still NOT RESPONDING");
  }
  routePoll();
#if ROLE == 2
#ifdef TEST_SOURCE_S
  testSource();
#endif
  pump();
#endif
  status();
}

#if ROLE == 3 && defined(CELL_URL)
static Uart CellSerial(CELL_RX_PIN, CELL_TX_PIN);  // STM32 core 3: HardwareSerial is abstract
#endif

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println();
  duty.begin(RADIO_FREQ_MHZ);
  radio.setRfSwitchTable(kRfSwitchPins, kRfSwitchTable);
  radioReady = radioInit();
  if (radioReady) randomSeed(uint32_t(radio.randomByte()) << 8 | radio.randomByte());
#if ROLE == 2
  myLseq = uint16_t(random(65536));
#endif
  routeBegin();
#ifdef NEXT_HOP
  char hopText[24];
  snprintf(hopText, sizeof(hopText), "next hop %d (fixed)", NEXT_HOP);
#elif ROLE == 3
  char hopText[40];
  snprintf(hopText, sizeof(hopText), "boot %lu, beacon every %d s", (unsigned long)bootCounter, HOP_BEACON_S);
#else
  const char* hopText = "next hop chosen automatically";
#endif
  logf("LakeLink %s on the Wio-E5: %s, %.3f MHz SF%d %d dBm, TX path %s, radio %s, duty budget %lu ms/h", kRoleName,
       hopText, RADIO_FREQ_MHZ, RADIO_SF, RADIO_POWER_DBM, RFSW_USE_LP ? "LP" : "HP",
       radioReady ? "ready" : "NOT RESPONDING", (unsigned long)duty.budgetMs);
  if (!duty.budgetMs) {
    logf("FATAL: %.3f MHz is not inside an EU868 sub-band; refusing to transmit", RADIO_FREQ_MHZ);
    while (true) delay(1000);
  }
#if ROLE == 3 && defined(CELL_URL)
  celluplink::Config cell;
  cell.url = CELL_URL;
  cell.apn = CELL_APN;
  cell.key = kKey;
  cell.keyLen = sizeof(kKey);
  cell.serial = &CellSerial;
  cell.tick = radioSide;
  celluplink::begin(cell);
  logf("uploading to %s over the SIM800L (APN %s)", CELL_URL, CELL_APN);
#endif
  IWatchdog.begin(8000000);  // 8 s: resets the chip if the loop ever hangs
}

void loop() {
  radioSide();
#if ROLE == 3 && defined(CELL_URL)
  celluplink::service();  // may take minutes; radioSide() keeps running inside it
#endif
  delay(1);
}
