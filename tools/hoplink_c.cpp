// C interface to lib/hoplink's automatic next-hop selection (route.h), so tools/e5_node.py drives the
// boards with exactly the routing code the firmware runs. Built and loaded by tools/hoproute.py.
#include <stddef.h>
#include <stdint.h>

#include "link.h"
#include "route.h"

using hoplink::Router;

extern "C" {

void* hl_new(int self, int role, uint32_t beaconPeriodMs, int fixedParent, uint32_t gatewayBoot, uint32_t seed) {
  Router* r = new Router();
  Router::Config c;
  c.self = uint8_t(self);
  c.role = role == 2 ? Router::kGateway : role == 1 ? Router::kRelay : Router::kStation;
  c.beaconPeriodMs = beaconPeriodMs;
  c.fixedParent = fixedParent;
  c.gatewayBoot = gatewayBoot;
  r->begin(c, seed | 1);
  return r;
}

void hl_free(void* r) { delete static_cast<Router*>(r); }

// Feeds a received frame. Returns its type (0x12 BEACON, 0x13 SOLICIT) when routing used it, 0 otherwise.
int hl_frame(void* rp, const uint8_t* buf, size_t len, const uint8_t* key, size_t keyLen, float snr, uint64_t now) {
  Router* r = static_cast<Router*>(rp);
  hoplink::Frame f;
  if (!hoplink::decode(buf, len, key, keyLen, f)) return 0;
  if (f.type == hoplink::kBeacon) {
    hoplink::Beacon b;
    if (hoplink::parseBeacon(f, b)) r->onBeacon(b, snr, now);
    return f.type;
  }
  if (f.type == hoplink::kSolicit) {
    r->onSolicit(f.src, now);
    return f.type;
  }
  return 0;
}

void hl_attempt(void* r, int nb, int acked, uint64_t now) {
  static_cast<Router*>(r)->onAttempt(uint8_t(nb), acked != 0, now);
}
void hl_data_from_parent(void* r, uint64_t now) { static_cast<Router*>(r)->onDataFromParent(now); }
int hl_parent(void* r) { return static_cast<Router*>(r)->parent(); }
int hl_accepts(void* r) { return static_cast<Router*>(r)->acceptsData() ? 1 : 0; }
int hl_cost(void* r) { return static_cast<Router*>(r)->cost(); }
int hl_hops(void* r) { return static_cast<Router*>(r)->hops(); }
uint32_t hl_epoch(void* r) { return static_cast<Router*>(r)->epoch(); }
int hl_neighbors(void* r, uint64_t now) { return static_cast<Router*>(r)->neighbors(now); }
size_t hl_poll(void* r, uint64_t now, const uint8_t* key, size_t keyLen, uint8_t* out, size_t cap) {
  return static_cast<Router*>(r)->poll(now, key, keyLen, out, cap);
}
int hl_take_change(void* r) { return static_cast<Router*>(r)->takeChange() ? 1 : 0; }
const char* hl_reason(void* r) { return Router::reasonName(static_cast<Router*>(r)->reason()); }

}  // extern "C"
