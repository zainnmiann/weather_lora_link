// Automatic next-hop selection for the hop network: a collection tree towards the one gateway.
// Pure C++ (no Arduino), shared by the ESP32 firmware (src/hop_node) and the Wio-E5 firmware (relay_fw);
// tested on the host by test/native/test_route.cpp.
//
// How it works
//   - The gateway starts a new routing epoch every beacon period and broadcasts BEACON(epoch, cost 0).
//   - A relay that moves to a newer epoch re-broadcasts its own BEACON (its cost to the gateway) a few
//     seconds later, so each epoch spreads outwards hop by hop. Stations are leaves: they listen, never
//     beacon and never forward.
//   - Every node keeps a table of the routers it hears and uses as parent (= next hop for data) the one
//     with the lowest path cost:
//         path cost = the router's advertised cost + the cost of the link to it
//         link cost = 10 per hop, times the expected number of tries (ETX: from acknowledgements and from
//                     the share of the neighbour's beacons we hear), plus a penalty for a weak signal (SNR)
//     A new parent must be better by half a hop (hysteresis); routers two epochs behind the newest one
//     heard are only used when nothing fresher is available (their own upstream may be broken).
//   - A run of unacknowledged transmissions that is unlikely for that link (under 1 %: 3 in a row on a
//     good link, up to 16 on a poor one) puts the neighbour on hold for a minute and data moves to the
//     next best parent at once, if one is at most twice as costly as the held one was before the run. With no other parent, a relay keeps trying to empty its queue but
//     takes no new readings. A router that loses its route (or is in that state) says so (BEACON with cost
//     kNoRoute), so the nodes behind it move too. A node without a route sends SOLICIT (backing off 5 s .. 5 min); a
//     router answers with a BEACON, the gateway with a new epoch.
//
// Loops: relays forward, so they must never pick a parent that (indirectly) routes through them. They use
// Babel's feasibility condition (RFC 8966, section 3.5) with the epoch as sequence number: a router is an
// acceptable parent only if its epoch is newer than the last one we advertised, or it is that same epoch
// and its advertised cost is strictly below the lowest cost we advertised in it. Every node behind us
// advertised more than we did, so it can never qualify. A stranded relay waits for the next epoch.
// Stations never forward, so any router will do for them.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "link.h"

namespace hoplink {

class Router {
 public:
  enum Role : uint8_t { kStation, kRelay, kGateway };
  struct Config {
    uint8_t self = 0;
    Role role = kStation;
    uint32_t beaconPeriodMs = 120000;  // gateway: one epoch per period
    int fixedParent = -1;              // >= 0: static next hop, no selection (routers still beacon)
    uint32_t gatewayBoot = 0;          // gateway only: boot counter kept across restarts (orders epochs)
  };
  struct Neighbor {
    bool used = false;
    uint8_t id = 0, hops = 0, parent = 0;
    uint32_t epoch = 0;
    uint16_t cost = kNoRoute;  // as advertised
    int16_t snrQ = 0;          // smoothed SNR, quarter dB
    uint8_t ackQ = 230;        // smoothed share of acknowledged transmissions, 0..255
    uint16_t rxBits = 0;       // which of its last 16 epochs we heard a BEACON for (bit 0 = latest)
    uint8_t rxSeen = 0;        // how many of those 16 epochs we have followed
    uint8_t fails = 0;         // unacknowledged transmissions in a row
    uint8_t failLimit = 3;     // how many in a row count as "stopped acknowledging" (set from ackQ)
    uint16_t runCost = 0;      // its path cost when the current run of failures began
    uint64_t heardMs = 0;      // last BEACON or acknowledgement
    uint64_t holdUntilMs = 0;  // not used as parent before this
  };
  static const int kMaxNeighbors = 16;
  static const uint16_t kHop = 10;  // cost of one perfect hop

  void begin(const Config& c, uint32_t seed);

  // ---- inputs ----
  void onBeacon(const Beacon& b, float snr, uint64_t now);
  void onSolicit(uint8_t src, uint64_t now);
  // Outcome of one data transmission to neighbour `nb` (acknowledged or timed out).
  void onAttempt(uint8_t nb, bool acked, uint64_t now);
  // A relay received data from its own parent: the two disagree about the tree. Drop that parent.
  void onDataFromParent(uint64_t now);

  // ---- outputs ----
  // Next hop for data, or -1 while there is no route (data waits in the queue). Gateway: -1.
  int parent() const { return parent_; }
  // Whether to take readings from others (acknowledge a FWD). A relay whose only parent stopped
  // acknowledging keeps trying to empty its own queue but takes nothing new and advertises no route,
  // so the nodes behind it look elsewhere instead of handing it readings it cannot pass on.
  bool acceptsData() const { return c_.role == kGateway || (parent_ >= 0 && !degraded_); }
  uint16_t cost() const { return cost_; }  // path cost to the gateway (kNoRoute without a route)
  uint8_t hops() const { return hops_; }
  uint32_t epoch() const { return epoch_; }
  // Call often. Returns the length of a BEACON or SOLICIT to transmit now, 0 for nothing.
  size_t poll(uint64_t now, const uint8_t* key, size_t keyLen, uint8_t* out, size_t cap);
  // Why the parent last changed (for logs).
  enum Reason : uint8_t { kJoined, kNoParent, kParentSilent, kParentHeld, kParentLostRoute, kParentInfeasible,
                          kParentStale, kParentTooDeep, kBetterParent };
  static const char* reasonName(Reason r);
  Reason reason() const { return reason_; }
  // True once after the parent changed (for logs).
  bool takeChange() {
    bool c = changed_;
    changed_ = false;
    return c;
  }
  int neighbors(uint64_t now) const;
  const Neighbor* table() const { return nb_; }
  uint16_t linkCost(const Neighbor& n) const;
  static uint8_t beaconShare(const Neighbor& n);  // share of its beacons heard, 0..255 (prior 1 of 2)
  uint16_t pathCost(const Neighbor& n) const;

 private:
  Neighbor* find(uint8_t id);
  Neighbor* slotFor(uint8_t id, uint64_t now);
  bool expired(const Neighbor& n, uint64_t now) const;
  bool usable(const Neighbor& n, uint64_t now) const;
  bool feasible(const Neighbor& n) const;
  void select(uint64_t now);
  void scheduleBeacon(uint64_t at);
  uint32_t rnd(uint32_t lo, uint32_t hi);
  static bool newer(uint32_t a, uint32_t b) { return int32_t(a - b) > 0; }

  Config c_;
  Neighbor nb_[kMaxNeighbors];
  int parent_ = -1;
  uint16_t cost_ = kNoRoute;
  uint8_t hops_ = 0;
  uint32_t epoch_ = 0;
  bool changed_ = false;
  bool degraded_ = false;  // the parent stopped acknowledging and there is no other one
  Reason reason_ = kJoined;
  // Feasibility distance: lowest cost advertised in epoch fdEpoch_ (routers only).
  bool haveFd_ = false;
  uint32_t fdEpoch_ = 0;
  uint16_t fd_ = kNoRoute;
  uint64_t lastRouteAdvertMs_ = 0;
  // What was last advertised (relays re-beacon when their epoch moves or the route is lost).
  bool advertisedRoute_ = false;
  uint32_t advertisedEpoch_ = 0;
  uint64_t nextBeaconMs_ = 0;  // 0 = none scheduled
  uint64_t lastSolicitAnswerMs_ = 0;
  uint64_t nextSolicitMs_ = 0;
  uint32_t solicitBackoffMs_ = 5000;
  uint64_t nextSelectMs_ = 0;
  uint32_t gwCounter_ = 0;
  uint64_t lastNewEpochMs_ = 0;
  bool started_ = false;
  uint32_t rng_ = 1;
};

}  // namespace hoplink
