#include "route.h"

namespace hoplink {

namespace {
const uint32_t kSettleMinMs = 2000, kSettleMaxMs = 4500;  // a relay re-beacons this long after its epoch moved
const uint32_t kHoldMs = 60000;                           // a neighbour that stopped acknowledging
const uint16_t kHysteresis = Router::kHop / 2;
const uint32_t kSolicitFirstMs = 5000, kSolicitMaxMs = 300000;
const uint32_t kSolicitAnswerGapMs = 15000;  // a router answers SOLICITs at most this often
const uint32_t kNewEpochGapMs = 30000;       // extra epochs (answers to SOLICIT) at most this often
}  // namespace

void Router::begin(const Config& c, uint32_t seed) {
  *this = Router();
  c_ = c;
  rng_ = seed ? seed : 0x9E3779B9u;
  if (c_.role == kGateway) {
    cost_ = 0;
    epoch_ = (c_.gatewayBoot & 0xFFF) << 20;
  } else if (c_.fixedParent >= 0) {
    parent_ = c_.fixedParent;
    cost_ = kHop;
    hops_ = 1;
    changed_ = true;
  }
}

const char* Router::reasonName(Reason r) {
  switch (r) {
    case kJoined: return "joined";
    case kNoParent: return "no usable parent";
    case kParentSilent: return "parent silent";
    case kParentHeld: return "parent stopped acknowledging";
    case kParentLostRoute: return "parent lost its route";
    case kParentInfeasible: return "parent no longer loop-free";
    case kParentStale: return "parent behind on epochs";
    case kParentTooDeep: return "parent too deep";
    case kBetterParent: return "better parent";
  }
  return "?";
}

uint32_t Router::rnd(uint32_t lo, uint32_t hi) {
  rng_ ^= rng_ << 13;
  rng_ ^= rng_ >> 17;
  rng_ ^= rng_ << 5;
  return hi > lo ? lo + rng_ % (hi - lo + 1) : lo;
}

Router::Neighbor* Router::find(uint8_t id) {
  for (Neighbor& n : nb_)
    if (n.used && n.id == id) return &n;
  return nullptr;
}

// The entry for `id`; else a free or expired entry; else the worst one that is not our parent.
// A recycled entry comes back with used = false.
Router::Neighbor* Router::slotFor(uint8_t id, uint64_t now) {
  if (Neighbor* n = find(id)) return n;
  for (Neighbor& n : nb_)
    if (!n.used) return &n;
  Neighbor* worst = nullptr;
  for (Neighbor& n : nb_) {
    if (parent_ >= 0 && n.id == uint8_t(parent_)) continue;
    if (expired(n, now)) {
      n.used = false;
      return &n;
    }
    if (!worst || pathCost(n) > pathCost(*worst)) worst = &n;
  }
  if (worst) worst->used = false;
  return worst;
}

// Route information is only as fresh as the last BEACON (acknowledgements do not refresh it).
bool Router::expired(const Neighbor& n, uint64_t now) const {
  return now - n.heardMs > uint64_t(c_.beaconPeriodMs) * 7 / 2;
}

bool Router::usable(const Neighbor& n, uint64_t now) const {
  return n.used && n.id != c_.self && !expired(n, now) && n.cost != kNoRoute && now >= n.holdUntilMs &&
         n.parent != c_.self && n.hops < kMaxRouteHops;
}

bool Router::feasible(const Neighbor& n) const {
  if (c_.role != kRelay || !haveFd_) return true;  // stations never forward; no advertisement = no dependants
  return newer(n.epoch, fdEpoch_) || (n.epoch == fdEpoch_ && n.cost < fd_);
}

uint16_t Router::linkCost(const Neighbor& n) const {
  // SF9 decodes down to about -12.5 dB SNR; below -10 dB a little fading loses packets.
  uint32_t base = kHop;
  if (n.snrQ < -5 * 4) base += 5;
  if (n.snrQ < -8 * 4) base += 10;
  if (n.snrQ < -10 * 4) base += 40;
  if (n.snrQ < -11 * 4) base += 100;
  // Delivery estimate: the worse of the acknowledgement record and (beacons heard)^2, i.e. a link
  // assumed equally good both ways until data has been sent over it.
  const uint32_t rx = beaconShare(n), fromBeacons = rx * rx / 255;
  uint32_t q = n.ackQ < fromBeacons ? n.ackQ : fromBeacons;
  if (q < 20) q = 20;
  const uint32_t c = base * 255 / q;
  return uint16_t(c > 2000 ? 2000 : c);
}

uint8_t Router::beaconShare(const Neighbor& n) {
  int heard = 0;
  for (int i = 0; i < n.rxSeen; i++) heard += (n.rxBits >> i) & 1;
  return uint8_t(255 * (heard + 1) / (n.rxSeen + 2));
}

uint16_t Router::pathCost(const Neighbor& n) const {
  if (n.cost == kNoRoute) return kNoRoute;
  const uint32_t c = uint32_t(n.cost) + linkCost(n);
  return c >= kNoRoute ? uint16_t(kNoRoute - 1) : uint16_t(c);
}

int Router::neighbors(uint64_t now) const {
  int k = 0;
  for (const Neighbor& n : nb_)
    if (n.used && !expired(n, now)) k++;
  return k;
}

void Router::scheduleBeacon(uint64_t at) {
  if (!nextBeaconMs_ || at < nextBeaconMs_) nextBeaconMs_ = at;
}

void Router::select(uint64_t now) {
  if (c_.role == kGateway) return;
  if (c_.fixedParent >= 0) {
    const Neighbor* n = find(uint8_t(c_.fixedParent));
    if (n && !expired(*n, now) && n->cost != kNoRoute) {
      cost_ = pathCost(*n);
      hops_ = n->hops + 1;
      epoch_ = n->epoch;
    }
    return;
  }
  bool any = false;
  uint32_t newest = 0;
  for (const Neighbor& n : nb_)
    if (usable(n, now) && (!any || newer(n.epoch, newest))) newest = n.epoch, any = true;
  // Fresh = at most two epochs behind the newest heard (a beacon or two can be missed on a weak link);
  // staler routers may have lost their own way out.
  auto fresh = [&](const Neighbor& n) { return !newer(newest, n.epoch + 2); };
  int best = -1;
  uint16_t bestCost = kNoRoute;
  for (int i = 0; i < kMaxNeighbors; i++) {
    const Neighbor& n = nb_[i];
    if (!usable(n, now) || !feasible(n)) continue;
    const uint16_t pc = pathCost(n);
    if (best < 0 || (fresh(n) && !fresh(nb_[best])) || (fresh(n) == fresh(nb_[best]) && pc < bestCost))
      best = i, bestCost = pc;
  }
  // Hysteresis: keep the current parent unless the best one is clearly better.
  Neighbor* cur = parent_ >= 0 ? find(uint8_t(parent_)) : nullptr;
  if (cur && best >= 0 && cur != &nb_[best] && usable(*cur, now) && feasible(*cur) &&
      fresh(*cur) == fresh(nb_[best]) && pathCost(*cur) <= bestCost + kHysteresis) {
    best = int(cur - nb_);
    bestCost = pathCost(*cur);
  }
  const int was = parent_;
  parent_ = best >= 0 ? nb_[best].id : -1;
  if (parent_ != was) {
    changed_ = true;
    degraded_ = false;
    if (was < 0) reason_ = kJoined;
    else if (!cur || expired(*cur, now)) reason_ = kParentSilent;
    else if (now < cur->holdUntilMs) reason_ = kParentHeld;
    else if (cur->cost == kNoRoute || cur->parent == c_.self) reason_ = kParentLostRoute;
    else if (cur->hops >= kMaxRouteHops) reason_ = kParentTooDeep;
    else if (!feasible(*cur)) reason_ = kParentInfeasible;
    else if (best >= 0 && !fresh(*cur) && fresh(nb_[best])) reason_ = kParentStale;
    else reason_ = kBetterParent;
    if (parent_ < 0 && reason_ == kBetterParent) reason_ = kNoParent;
  }
  if (best >= 0) {
    cost_ = bestCost;
    hops_ = nb_[best].hops + 1;
    epoch_ = nb_[best].epoch;
    solicitBackoffMs_ = kSolicitFirstMs;
  } else {
    cost_ = kNoRoute;
    if (was >= 0) nextSolicitMs_ = now + rnd(1000, 4000);  // lost the route: ask around soon
  }
  if (c_.role == kRelay) {
    if (parent_ >= 0 && !degraded_ && (!advertisedRoute_ || epoch_ != advertisedEpoch_))
      scheduleBeacon(now + rnd(kSettleMinMs, kSettleMaxMs));
    else if ((parent_ < 0 || degraded_) && advertisedRoute_)
      scheduleBeacon(now + rnd(200, 1000));  // tell the nodes behind us (retraction)
  }
}

void Router::onBeacon(const Beacon& b, float snr, uint64_t now) {
  if (b.src == c_.self || b.src == kBroadcast || c_.role == kGateway) return;
  Neighbor* n = slotFor(b.src, now);
  if (!n) return;
  const int16_t q = int16_t(snr * 4);
  if (!n->used) {
    *n = Neighbor();
    n->used = true;
    n->id = b.src;
    n->snrQ = q;
    n->rxBits = 1;
    n->rxSeen = 1;
  } else {
    n->snrQ = int16_t((n->snrQ * 3 + q) / 4);
    n->ackQ = uint8_t(n->ackQ + (255 - n->ackQ) / 16);  // it is on the air: let a bad estimate recover slowly
    if (newer(b.epoch, n->epoch)) {
      const uint32_t gap = b.epoch - n->epoch;  // a router beacons once per epoch: gap - 1 beacons missed
      if (gap > 16) {
        n->rxBits = 1, n->rxSeen = 1;
      } else {
        n->rxBits = uint16_t((n->rxBits << gap) | 1);
        n->rxSeen = uint8_t(n->rxSeen + gap > 16 ? 16 : n->rxSeen + gap);
      }
    }
  }
  n->hops = b.hops;
  n->parent = b.parent;
  n->epoch = b.epoch;
  n->cost = b.cost;
  n->heardMs = now;
  select(now);
}

void Router::onSolicit(uint8_t src, uint64_t now) {
  if (src == c_.self || c_.role == kStation) return;
  if (lastSolicitAnswerMs_ && now - lastSolicitAnswerMs_ < kSolicitAnswerGapMs) return;
  if (c_.role == kGateway) {
    if (lastNewEpochMs_ && now - lastNewEpochMs_ < kNewEpochGapMs) return;  // an epoch just went out
    scheduleBeacon(now + rnd(200, 1500));
  } else if (parent_ >= 0) {
    scheduleBeacon(now + rnd(300, 2500));
  } else {
    return;
  }
  lastSolicitAnswerMs_ = now;
}

void Router::onAttempt(uint8_t id, bool acked, uint64_t now) {
  Neighbor* n = find(id);
  if (!n) return;
  if (!acked && n->fails == 0) {
    // A new run of failures: how many in a row would be unusual (< 1 %) for this link's record?
    const float miss = 1.0f - n->ackQ / 255.0f;
    float p = 1.0f;
    uint8_t k = 0;
    while (p > 0.01f && k < 16) p *= miss, k++;
    n->failLimit = k < 3 ? 3 : k;
    n->runCost = pathCost(*n);
  }
  n->ackQ = uint8_t((n->ackQ * 7u + (acked ? 255u : 0u)) / 8u);
  if (acked) {
    n->fails = 0;
    if (degraded_ && parent_ == int(n->id)) {
      degraded_ = false;
      scheduleBeacon(now + rnd(kSettleMinMs, kSettleMaxMs));  // the route works again
    }
    return;
  }
  if (++n->fails >= n->failLimit) {
    n->fails = 0;
    // Put it on hold only if there is a comparable place to go; otherwise keep it (the sender's backoff
    // paces the retries) rather than hand readings to a far worse route, or drop the route and make
    // everything behind us drop theirs too.
    bool alternative = false;
    for (const Neighbor& o : nb_)
      if (&o != n && usable(o, now) && feasible(o) && pathCost(o) <= 2u * n->runCost) alternative = true;
    if (alternative) n->holdUntilMs = now + kHoldMs;
    else if (c_.role == kRelay && parent_ == int(n->id) && !degraded_) {
      degraded_ = true;
      if (advertisedRoute_) scheduleBeacon(now + rnd(200, 1000));  // retraction
    }
  }
  select(now);
}

void Router::onDataFromParent(uint64_t now) {
  if (parent_ < 0 || c_.fixedParent >= 0) return;
  if (Neighbor* n = find(uint8_t(parent_))) n->holdUntilMs = now + kHoldMs;
  select(now);
}

size_t Router::poll(uint64_t now, const uint8_t* key, size_t keyLen, uint8_t* out, size_t cap) {
  if (!started_) {
    started_ = true;
    if (c_.role == kGateway) nextBeaconMs_ = now + rnd(500, 3000);
    else nextSolicitMs_ = now + rnd(1000, 4000);
  }
  if (c_.role != kGateway && now >= nextSelectMs_) {
    nextSelectMs_ = now + 1000;  // expiries and holds take effect without new input
    select(now);
  }
  // Forget the feasibility distance once every route through us has expired at our neighbours.
  if (c_.role == kRelay && haveFd_ && parent_ < 0 && now - lastRouteAdvertMs_ > uint64_t(c_.beaconPeriodMs) * 9 / 2)
    haveFd_ = false;

  if (c_.role != kStation && nextBeaconMs_ && now >= nextBeaconMs_) {
    nextBeaconMs_ = 0;
    Beacon b;
    b.src = c_.self;
    if (c_.role == kGateway) {
      gwCounter_ = (gwCounter_ + 1) & 0xFFFFF;
      epoch_ = ((c_.gatewayBoot & 0xFFF) << 20) | gwCounter_;
      lastNewEpochMs_ = now;
      const uint32_t p = c_.beaconPeriodMs;
      nextBeaconMs_ = now + rnd(p - p / 10, p + p / 10);
      b.epoch = epoch_;
      b.cost = 0;
      b.hops = 0;
      b.parent = c_.self;
    } else {
      select(now);
      b.epoch = epoch_;
      b.hops = hops_;
      b.parent = parent_ >= 0 ? uint8_t(parent_) : c_.self;
      if (parent_ >= 0 && !degraded_) {
        b.cost = cost_;
        if (!haveFd_ || epoch_ != fdEpoch_) {
          haveFd_ = true;
          fdEpoch_ = epoch_;
          fd_ = cost_;
        } else if (cost_ < fd_) {
          fd_ = cost_;
        }
        lastRouteAdvertMs_ = now;
        advertisedRoute_ = true;
        advertisedEpoch_ = epoch_;
      } else {
        b.cost = kNoRoute;
        advertisedRoute_ = false;
      }
    }
    return encodeBeacon(b, key, keyLen, out, cap);
  }

  if (c_.role != kGateway && c_.fixedParent < 0 && parent_ < 0 && now >= nextSolicitMs_) {
    nextSolicitMs_ = now + solicitBackoffMs_ + rnd(0, solicitBackoffMs_ / 4);
    solicitBackoffMs_ = solicitBackoffMs_ * 2 > kSolicitMaxMs ? kSolicitMaxMs : solicitBackoffMs_ * 2;
    return encodeSolicit(c_.self, uint16_t(rnd(0, 0xFFFF)), key, keyLen, out, cap);
  }
  return 0;
}

}  // namespace hoplink
