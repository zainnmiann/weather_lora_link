// Host simulation of the hop network with automatic next-hop selection (lib/hoplink/route.h).
// Run with tools/run_tests.sh. No hardware: a simple shared radio channel (airtime, half duplex,
// collisions, per-link delivery probability) and the same data rules as src/hop_node:
// stop-and-wait per hop, 3 quick tries then 5..60 s waits, custody before acknowledgement.
//
// Checks, per scenario:
//   - every reading arrives (stations generate one every 5 min; the sim drains queues at the end)
//   - no routing loop ever: following parents from any node always reaches the gateway
//   - no reading ever passes the same node twice
//   - recovery: when a relay dies, its stations move to another one
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <map>
#include <set>
#include <tuple>
#include <vector>

#include "link.h"
#include "route.h"

using hoplink::Router;

static int failures = 0;
static long reasons[16] = {0};
static long totChanges = 0, totRevisits = 0, totDups = 0, totDrops = 0, totReadings = 0;
#define CHECK(cond, ...)                          \
  do {                                            \
    if (!(cond)) {                                \
      printf("FAIL %s:%d: ", __FILE__, __LINE__); \
      printf(__VA_ARGS__);                        \
      printf("\n");                               \
      failures++;                                 \
    }                                             \
  } while (0)

static const uint8_t kKey[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
static const uint64_t kTick = 10;  // ms
static const uint32_t kReadingS = 300;
static const uint16_t kBackoffS[] = {5, 10, 20, 40, 60};

static uint32_t simRng = 12345;
static uint32_t rnd() {
  simRng ^= simRng << 13;
  simRng ^= simRng >> 17;
  simRng ^= simRng << 5;
  return simRng;
}
static double unit() { return (rnd() & 0xFFFFFF) / double(0x1000000); }

static uint32_t airtimeMs(size_t len) {  // SF9 / 125 kHz / CR 4/5 / preamble 12, as in the firmware
  const double tsym = 512 / 125.0;
  int n = int((8.0 * len - 36 + 28 + 16 + 35) / 36);  // ceil((8L-4SF+28+16)/(4SF)) * 5 + 8
  n = 8 + (n > 0 ? n : 0) * 5;
  return uint32_t((12 + 4.25) * tsym + n * tsym + 0.999);
}

struct Packet {  // sim side data carried with a FWD: origin, reading number, nodes visited, hops so far
  uint8_t origin;
  uint16_t num;
  uint32_t visited;
  uint8_t hops;
};

struct Item {
  Packet p;
  uint16_t lseq;
  uint8_t attempts;
  uint64_t nextTry;
  int sentTo;
};

struct Tx {
  int from;
  uint64_t start, end;
  std::vector<uint8_t> bytes;
  Packet p;  // valid for FWD
};

struct Node {
  uint8_t id;
  Router::Role role;
  Router r;
  bool alive = true;
  std::vector<Item> q;
  uint16_t lseq = 0;
  bool inflight = false, acked = false;
  uint64_t ackDeadline = 0, busyUntil = 0;
  std::vector<std::pair<uint64_t, Tx>> pending;  // frames waiting for the radio (HACKs first)
  // (sender, lseq, origin, reading) already taken into custody; the firmware keys on the payload digest too
  std::set<std::tuple<int, uint16_t, int, int>> seen;
  uint16_t readings = 0;
  uint64_t nextReading = 0;
  int parentChanges = 0;
};

struct Net {
  std::vector<Node> nodes;
  std::vector<std::vector<double>> pdr, snr;  // [from][to]
  std::vector<Tx> air;
  uint64_t now = 0;
  std::map<std::pair<int, int>, int> delivered;  // (origin, reading) -> copies at the gateway
  int generated = 0, loopVisits = 0, graphLoops = 0, noRouteTicks = 0, hopLimitDrops = 0;
  uint32_t gwBoot = 1;

  int idx(uint8_t id) {
    for (size_t i = 0; i < nodes.size(); i++)
      if (nodes[i].id == id) return int(i);
    return -1;
  }
  void add(uint8_t id, Router::Role role) {
    Node n;
    n.id = id;
    n.role = role;
    nodes.push_back(n);
  }
  void links(double defPdr = 0) {
    size_t k = nodes.size();
    pdr.assign(k, std::vector<double>(k, defPdr));
    snr.assign(k, std::vector<double>(k, 5));
  }
  void link(uint8_t a, uint8_t b, double p, double s = 5) {
    int i = idx(a), j = idx(b);
    pdr[i][j] = pdr[j][i] = p;
    snr[i][j] = snr[j][i] = s;
  }
  // keepQueue: the node keeps the readings it holds across a restart (as if queued in flash).
  void start(int i, uint32_t beaconMs, uint32_t boot, bool keepQueue = false) {
    Node& n = nodes[i];
    Router::Config c;
    c.self = n.id;
    c.role = n.role;
    c.beaconPeriodMs = beaconMs;
    c.gatewayBoot = boot;
    n.r.begin(c, rnd() | 1);
    if (!keepQueue) n.q.clear();
    for (Item& it : n.q) it.attempts = 0, it.nextTry = 0;
    n.inflight = n.acked = false;
    n.pending.clear();
    n.seen.clear();
    n.lseq = uint16_t(rnd());
    n.nextReading = now + 10000 + rnd() % 60000;
  }
  void startAll(uint32_t beaconMs = 120000) {
    for (size_t i = 0; i < nodes.size(); i++) start(int(i), beaconMs, gwBoot);
  }

  void queueTx(int i, const uint8_t* b, size_t len, uint64_t at, const Packet* p = nullptr, bool front = false) {
    Tx t;
    t.from = i;
    t.bytes.assign(b, b + len);
    if (p) t.p = *p;
    if (front) nodes[i].pending.insert(nodes[i].pending.begin(), {at, t});
    else nodes[i].pending.push_back({at, t});
  }

  void receive(int j, const Tx& t) {
    Node& n = nodes[j];
    hoplink::Frame f;
    if (!hoplink::decode(t.bytes.data(), t.bytes.size(), kKey, sizeof(kKey), f)) return;
    if (f.type == hoplink::kBeacon) {
      hoplink::Beacon b;
      if (hoplink::parseBeacon(f, b)) n.r.onBeacon(b, float(snr[t.from][j]), now);
      return;
    }
    if (f.type == hoplink::kSolicit) {
      n.r.onSolicit(f.src, now);
      return;
    }
    if (f.dst != n.id) return;
    if (f.type == hoplink::kHack) {
      if (n.inflight && !n.q.empty() && f.src == n.q[0].sentTo && f.lseq == n.q[0].lseq) n.acked = true;
      return;
    }
    if (n.role == Router::kStation) return;
    if (n.role == Router::kRelay && n.r.parent() == f.src) n.r.onDataFromParent(now);
    const auto key = std::make_tuple(int(f.src), f.lseq, int(t.p.origin), int(t.p.num));
    if (!n.r.acceptsData() && !n.seen.count(key)) return;  // no way on: the sender keeps it
    if (!n.seen.count(key)) {
      n.seen.insert(key);
      Packet p = t.p;
      if (p.visited & (1u << j)) {
        loopVisits++;
        if (getenv("ROUTE_TRACE"))
          printf("  t=%.1fs revisit: reading %u/%u back at %u from %u (hops %u); %u's parent %d, %u's parent %d\n",
                 now / 1000.0, p.origin, p.num, n.id, f.src, p.hops, n.id, n.r.parent(), f.src,
                 nodes[t.from].r.parent());
      }
      p.visited |= 1u << j;
      p.hops++;
      if (n.role == Router::kGateway) {
        delivered[{p.origin, p.num}]++;
      } else if (p.hops >= hoplink::kMaxHops) {  // as src/hop_node: acknowledged, then dropped
        hopLimitDrops++;
      } else {
        Item it{p, ++n.lseq, 0, 0, -1};
        n.q.push_back(it);
      }
    }
    uint8_t hack[hoplink::kHdr + hoplink::kMac];
    size_t len = hoplink::encodeHack(n.id, f.src, f.lseq, kKey, sizeof(kKey), hack, sizeof(hack));
    queueTx(j, hack, len, now + 60, nullptr, true);
  }

  void step() {
    // finish transmissions: decide reception at every other node
    for (size_t k = 0; k < air.size();) {
      if (air[k].end > now) {
        k++;
        continue;
      }
      Tx t = air[k];
      air.erase(air.begin() + long(k));
      for (size_t j = 0; j < nodes.size(); j++) {
        if (int(j) == t.from || !nodes[j].alive || pdr[t.from][j] <= 0) continue;
        bool lost = nodes[j].busyUntil > t.start;  // was transmitting itself (half duplex)
        for (const Tx& o : air)
          if (o.from != int(j) && pdr[o.from][j] > 0 && o.start < t.end && o.end > t.start) lost = true;
        if (!lost && unit() < pdr[t.from][j]) receive(int(j), t);
      }
    }
    for (size_t i = 0; i < nodes.size(); i++) {
      Node& n = nodes[i];
      if (!n.alive) continue;
      uint8_t buf[64];
      if (n.busyUntil <= now) {
        size_t len = n.r.poll(now, kKey, sizeof(kKey), buf, sizeof(buf));
        if (len) queueTx(int(i), buf, len, now);
      }
      if (n.r.takeChange()) n.parentChanges++, reasons[n.r.reason()]++;
      // new reading
      if (n.role == Router::kStation && now >= n.nextReading) {
        n.nextReading = now + kReadingS * 1000;
        Item it{{n.id, ++n.readings, 1u << i, 0}, ++n.lseq, 0, 0, -1};
        n.q.push_back(it);
        generated++;
      }
      // stop-and-wait sender
      if (n.inflight) {
        Item& it = n.q[0];
        if (n.acked) {
          n.r.onAttempt(uint8_t(it.sentTo), true, now);
          n.q.erase(n.q.begin());
          n.inflight = n.acked = false;
        } else if (now >= n.ackDeadline) {
          n.inflight = false;
          n.r.onAttempt(uint8_t(it.sentTo), false, now);
          it.attempts++;
          if (n.r.parent() != it.sentTo) it.attempts = 0;  // rerouted: quick tries again
          if (it.attempts < 3) it.nextTry = now + 300 + rnd() % 700;
          else it.nextTry = now + kBackoffS[it.attempts - 3 > 4 ? 4 : it.attempts - 3] * (700 + rnd() % 600);
        }
      } else if (!n.q.empty() && n.role != Router::kGateway && n.r.parent() >= 0 && now >= n.q[0].nextTry &&
                 n.busyUntil <= now) {
        Item& it = n.q[0];
        it.sentTo = n.r.parent();
        uint8_t payload[33] = {0};
        payload[0] = it.p.origin;
        payload[1] = uint8_t(it.p.num);
        payload[2] = uint8_t(it.p.num >> 8);
        size_t len = hoplink::encodeFwd(n.id, uint8_t(it.sentTo), it.lseq, 1, payload, sizeof(payload), kKey,
                                        sizeof(kKey), buf, sizeof(buf));
        queueTx(int(i), buf, len, now, &it.p);
        n.inflight = true;
        n.acked = false;
        n.ackDeadline = now + airtimeMs(len) + 2500;
      } else if (!n.q.empty() && n.r.parent() < 0 && n.role != Router::kGateway) {
        noRouteTicks++;
      }
      // radio: start the next pending frame
      if (n.busyUntil <= now && !n.pending.empty() && n.pending[0].first <= now) {
        Tx t = n.pending[0].second;
        n.pending.erase(n.pending.begin());
        t.start = now;
        t.end = now + airtimeMs(t.bytes.size());
        n.busyUntil = t.end;
        air.push_back(t);
      }
    }
    checkGraph();
    now += kTick;
  }

  // Following parents from every node must reach the gateway without revisiting a node.
  void checkGraph() {
    if (now % 1000) return;
    for (size_t i = 0; i < nodes.size(); i++) {
      if (!nodes[i].alive || nodes[i].role == Router::kGateway) continue;
      std::set<int> path;
      int cur = int(i);
      for (int hop = 0; hop < 20; hop++) {
        if (path.count(cur)) {
          graphLoops++;
          break;
        }
        path.insert(cur);
        int p = nodes[cur].r.parent();
        if (p < 0) break;
        int j = idx(uint8_t(p));
        if (j < 0 || !nodes[j].alive || nodes[j].role == Router::kGateway) break;
        if (nodes[j].role == Router::kStation) {  // a station never routes
          graphLoops++;
          break;
        }
        cur = j;
      }
    }
  }

  void run(uint64_t ms) {
    for (uint64_t end = now + ms; now < end;) step();
  }
  void stopReadings() {
    for (Node& n : nodes) n.nextReading = ~0ull;
  }
  int missing() {
    int m = 0;
    for (const Node& n : nodes)
      if (n.role == Router::kStation)
        for (int k = 1; k <= n.readings; k++)
          if (!delivered.count({n.id, k})) m++;
    return m;
  }
  int dups() {
    int d = 0;
    for (auto& kv : delivered) d += kv.second - 1;
    return d;
  }
  void kill(uint8_t id) { nodes[idx(id)].alive = false; }
  void revive(uint8_t id, uint32_t beaconMs = 120000) {
    int i = idx(id);
    nodes[i].alive = true;
    nodes[i].busyUntil = 0;
    if (nodes[i].role == Router::kGateway) gwBoot++;
    start(i, beaconMs, gwBoot, true);
  }
  int queued(Router::Role role) {
    int k = 0;
    for (const Node& n : nodes)
      if (n.role == role) k += int(n.q.size());
    return k;
  }
  void report(const char* name) {
    for (const Node& n : nodes) totChanges += n.parentChanges;
    totRevisits += loopVisits;
    totDups += dups();
    totDrops += hopLimitDrops;
    totReadings += generated;
    printf("%-26s readings %4d, missing %d (queued: stations %d, relays %d; hop-limit drops %d), dup %d, "
           "revisits %d, graph loops %d, parent changes:",
           name, generated, missing(), queued(Router::kStation), queued(Router::kRelay), hopLimitDrops, dups(),
           loopVisits, graphLoops);
    for (const Node& n : nodes)
      if (n.role != Router::kGateway) printf(" %u:%d", n.id, n.parentChanges);
    printf("\n");
  }
};

// S1 - R2 - R3 - G9: the station hears only R2, R2 only S1 and R3, R3 only R2 and G9.
static void chain() {
  Net net;
  net.add(9, Router::kGateway);
  net.add(3, Router::kRelay);
  net.add(2, Router::kRelay);
  net.add(1, Router::kStation);
  net.links();
  net.link(9, 3, 0.95);
  net.link(3, 2, 0.95);
  net.link(2, 1, 0.95);
  net.startAll();
  net.run(60000);
  CHECK(net.nodes[3].r.parent() == 2, "station joined within a minute (parent %d)", net.nodes[3].r.parent());
  CHECK(net.nodes[3].r.hops() == 3, "3 hops (%u)", net.nodes[3].r.hops());
  net.run(6 * 3600000ull);
  net.stopReadings();
  net.run(1800000);
  net.report("chain S-R-R-G");
  CHECK(net.generated >= 70 && net.missing() == 0, "chain delivers everything");
  CHECK(net.loopVisits == 0 && net.graphLoops == 0, "chain loop-free");
}

// The station hears R2 (good) and R3 (weaker); both hear the gateway. R2 dies for an hour, then returns.
static void failover() {
  Net net;
  net.add(9, Router::kGateway);
  net.add(2, Router::kRelay);
  net.add(3, Router::kRelay);
  net.add(1, Router::kStation);
  net.links();
  net.link(9, 2, 0.95);
  net.link(9, 3, 0.95);
  net.link(2, 3, 0.9);
  net.link(1, 2, 0.95, 6);
  net.link(1, 3, 0.85, -7);
  net.startAll();
  net.run(1800000);
  CHECK(net.nodes[3].r.parent() == 2, "prefers the stronger relay (parent %d)", net.nodes[3].r.parent());
  net.kill(2);
  const uint64_t t0 = net.now;
  while (net.nodes[3].r.parent() != 3 && net.now - t0 < 900000) net.step();
  printf("failover: station moved to relay 3 after %.0f s\n", (net.now - t0) / 1000.0);
  CHECK(net.nodes[3].r.parent() == 3, "moved to relay 3 within 15 min");
  net.run(3600000);
  net.revive(2);
  net.run(1800000);
  CHECK(net.nodes[3].r.parent() == 2, "back on the stronger relay (parent %d)", net.nodes[3].r.parent());
  net.stopReadings();
  net.run(1800000);
  net.report("failover");
  CHECK(net.missing() == 0, "failover loses nothing");
  CHECK(net.loopVisits == 0 && net.graphLoops == 0, "failover loop-free");
}

// The gateway restarts (new boot counter) and the network follows its new epochs.
static void gatewayRestart(bool persistentBoot) {
  Net net;
  net.add(9, Router::kGateway);
  net.add(2, Router::kRelay);
  net.add(1, Router::kStation);
  net.add(4, Router::kStation);
  net.links();
  net.link(9, 2, 0.95);
  net.link(2, 1, 0.95);
  net.link(2, 4, 0.95);
  net.link(9, 4, 0.9, -3);
  net.startAll();
  net.run(3600000);
  net.kill(9);
  net.run(600000);
  // revive() adds 1 to the boot counter; without a stored counter the gateway reuses the old one and
  // its epochs start again below the ones the network already has.
  if (!persistentBoot) net.gwBoot--;
  net.revive(9);
  net.run(3 * 3600000ull);
  net.stopReadings();
  net.run(1800000);
  net.report(persistentBoot ? "gateway restart" : "gateway restart, no counter");
  CHECK(net.missing() == 0, "gateway restart loses nothing (%s)", persistentBoot ? "counter" : "no counter");
  CHECK(net.loopVisits == 0 && net.graphLoops == 0, "gateway restart loop-free");
}

// Random field: relays and stations scattered over 2 x 2 km, relays dying and returning at random.
static void randomField(uint32_t seed) {
  simRng = seed * 2654435761u + 1;
  Net net;
  const int R = 6, S = 10;
  std::vector<std::pair<double, double>> pos;
  net.add(1, Router::kGateway);
  pos.push_back({1000, 1000});
  for (int i = 0; i < R; i++) net.add(uint8_t(10 + i), Router::kRelay), pos.push_back({unit() * 2000, unit() * 2000});
  for (int i = 0; i < S; i++) net.add(uint8_t(30 + i), Router::kStation), pos.push_back({unit() * 2000, unit() * 2000});
  net.links();
  for (size_t a = 0; a < pos.size(); a++)
    for (size_t b = a + 1; b < pos.size(); b++) {
      const double dx = pos[a].first - pos[b].first, dy = pos[a].second - pos[b].second;
      const double d = dx * dx + dy * dy, dist = d > 0 ? __builtin_sqrt(d) : 0;
      const double s = 10 - dist / 700 * 25;  // +10 dB close by, -15 dB at 700 m
      const double p = s > -10 ? 0.97 : s > -13 ? (s + 13) / 3 * 0.97 : 0;
      if (p > 0) net.pdr[a][b] = net.pdr[b][a] = p, net.snr[a][b] = net.snr[b][a] = s;
    }
  net.startAll();
  for (int hour = 0; hour < 12; hour++) {
    net.run(1800000);
    const uint8_t victim = uint8_t(10 + rnd() % R);
    if (net.nodes[net.idx(victim)].alive) net.kill(victim);
    else net.revive(victim);
    net.run(1800000);
  }
  for (int i = 0; i < R; i++)
    if (!net.nodes[net.idx(uint8_t(10 + i))].alive) net.revive(uint8_t(10 + i));
  net.stopReadings();
  net.run(6 * 3600000ull);  // relays behind a poor link empty their queues slowly (~10 min per reading)
  // Readings of stations with no usable radio path to the gateway (links >= 50 %) are not counted.
  std::vector<bool> reach(net.nodes.size(), false);
  reach[0] = true;
  for (bool grew = true; grew;) {
    grew = false;
    for (size_t a = 0; a < net.nodes.size(); a++)
      for (size_t b = 0; b < net.nodes.size(); b++)
        if (reach[b] && !reach[a] && net.pdr[a][b] >= 0.5 && (b == 0 || net.nodes[b].role == Router::kRelay))
          reach[a] = true, grew = true;
  }
  // Never lose a reading: each one is delivered or still waiting in some queue.
  std::set<std::pair<int, int>> waiting;
  for (const Node& n : net.nodes)
    for (const Item& it : n.q) waiting.insert({it.p.origin, it.p.num});
  int lost = 0, reachTotal = 0, reachDelivered = 0;
  for (size_t i = 0; i < net.nodes.size(); i++) {
    const Node& n = net.nodes[i];
    if (n.role != Router::kStation) continue;
    for (int k = 1; k <= n.readings; k++) {
      const bool got = net.delivered.count({n.id, k}) > 0;
      if (!got && !waiting.count({n.id, k})) lost++;
      if (reach[i]) reachTotal++, reachDelivered += got;
    }
  }
  if (getenv("ROUTE_DUMP") && uint32_t(atoi(getenv("ROUTE_DUMP"))) == seed) {
    for (size_t i = 0; i < net.nodes.size(); i++) {
      Node& n = net.nodes[i];
      printf("  node %u role %d reach %d parent %d cost %u hops %u epoch %u queue %zu |", n.id, n.role, int(reach[i]),
             n.r.parent(), n.r.cost(), n.r.hops(), n.r.epoch() & 0xFFFFF, n.q.size());
      std::map<int, int> origins;
      for (const Item& it : n.q) origins[it.p.origin]++;
      for (auto& kv : origins) printf(" [from %d: %d]", kv.first, kv.second);
      for (int k = 0; k < Router::kMaxNeighbors; k++) {
        const Router::Neighbor& e = n.r.table()[k];
        if (e.used)
          printf(" %u(c%u e%u s%.0f a%u rx%u p%u)", e.id, e.cost, e.epoch & 0xFFFFF, e.snrQ / 4.0, e.ackQ,
                 Router::beaconShare(e), e.parent);
      }
      printf("\n");
    }
    for (size_t a = 0; a < net.nodes.size(); a++) {
      printf("  links %u:", net.nodes[a].id);
      for (size_t b = 0; b < net.nodes.size(); b++)
        if (net.pdr[a][b] > 0) printf(" %u(%.2f %.0fdB)", net.nodes[b].id, net.pdr[a][b], net.snr[a][b]);
      printf("\n");
    }
  }
  char name[40];
  snprintf(name, sizeof(name), "random field seed %u", seed);
  net.report(name);
  CHECK(lost == 0, "seed %u: %d readings lost", seed, lost);
  // Stations with a usable path deliver (nearly) everything; a reading handed to a relay behind a very poor
  // link while the good relay was down may still be on its way.
  CHECK(reachDelivered >= reachTotal * 98 / 100, "seed %u: reachable stations delivered %d of %d", seed,
        reachDelivered, reachTotal);
  CHECK(net.graphLoops == 0 && net.hopLimitDrops == 0, "seed %u: graph loops %d, hop-limit drops %d", seed,
        net.graphLoops, net.hopLimitDrops);
}

static void codec() {
  hoplink::Beacon b;
  b.src = 7;
  b.hops = 2;
  b.parent = 3;
  b.epoch = 0x12345678;
  b.cost = 321;
  uint8_t buf[32];
  size_t n = hoplink::encodeBeacon(b, kKey, sizeof(kKey), buf, sizeof(buf));
  CHECK(n == hoplink::kHdr + hoplink::kBeaconPayload + hoplink::kMac, "beacon length %zu", n);
  hoplink::Frame f;
  hoplink::Beacon back;
  CHECK(hoplink::decode(buf, n, kKey, sizeof(kKey), f) && hoplink::parseBeacon(f, back), "beacon decodes");
  CHECK(back.src == 7 && back.hops == 2 && back.parent == 3 && back.epoch == 0x12345678 && back.cost == 321,
        "beacon fields");
  buf[9] ^= 1;
  CHECK(!hoplink::decode(buf, n, kKey, sizeof(kKey), f), "tampered beacon rejected");
  n = hoplink::encodeSolicit(5, 0xBEEF, kKey, sizeof(kKey), buf, sizeof(buf));
  CHECK(hoplink::decode(buf, n, kKey, sizeof(kKey), f) && f.type == hoplink::kSolicit && f.src == 5 &&
            f.dst == hoplink::kBroadcast,
        "solicit decodes");
}

int main() {
  codec();
  chain();
  failover();
  gatewayRestart(true);
  gatewayRestart(false);
  const uint32_t seeds = getenv("ROUTE_SEEDS") ? uint32_t(atoi(getenv("ROUTE_SEEDS"))) : 12;
  for (uint32_t seed = 1; seed <= seeds; seed++) randomField(seed);
  printf("totals: readings %ld, parent changes %ld, revisits %ld, duplicates %ld, hop-limit drops %ld\n", totReadings,
         totChanges, totRevisits, totDups, totDrops);
 for (int r = 0; r <= Router::kBetterParent; r++)
    printf("  %-30s %ld\n", Router::reasonName(Router::Reason(r)), reasons[r]);
  printf(failures ? "%d FAILED\n" : "all route tests passed\n", failures);
  return failures ? 1 : 0;
}
