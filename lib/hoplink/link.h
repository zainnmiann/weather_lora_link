// Hop link frames. FWD and HACK are byte-identical to tools/hopnet.py:
//   FWD    : 'L' | 0x10 | src | dst | lseq (u16 LE) | hops | payload | mac4
//   HACK   : 'L' | 0x11 | src | dst | lseq (u16 LE) | 0    | mac4
// Routing (lib/hoplink/route.h; not known to the Python tools, which ignore them):
//   BEACON : 'L' | 0x12 | src | 0xFF | 0 (u16) | hops | epoch (u32 LE) | cost (u16 LE) | parent | mac4
//   SOLICIT: 'L' | 0x13 | src | 0xFF | nonce (u16 LE) | 0 | mac4
// mac4 = first 4 bytes of HMAC-SHA256(key, "LINK" + header + payload).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace hoplink {

constexpr uint8_t kMagic = 0x4C;
constexpr uint8_t kFwd = 0x10;
constexpr uint8_t kHack = 0x11;
constexpr uint8_t kBeacon = 0x12;
constexpr uint8_t kSolicit = 0x13;
constexpr uint8_t kBroadcast = 0xFF;  // dst of BEACON / SOLICIT; never a node id
constexpr size_t kBeaconPayload = 7;
constexpr uint16_t kNoRoute = 0xFFFF;  // BEACON cost of a node that has lost its route (retraction)
constexpr size_t kHdr = 7;
constexpr size_t kMac = 4;
constexpr size_t kMaxPayload = 64;  // end-to-end reading is 33 bytes; room for future fields
constexpr size_t kMaxFrame = kHdr + kMaxPayload + kMac;
// A reading forwarded this many times is dropped (only a looping one gets there; a route change while a
// reading waits in a queue can add a hop or two). Routes deeper than kMaxRouteHops are not used.
constexpr uint8_t kMaxHops = 32;
constexpr uint8_t kMaxRouteHops = 8;

struct Frame {
  uint8_t type, src, dst, hops;
  uint16_t lseq;
  uint8_t payload[kMaxPayload];
  size_t payloadLen;
};

size_t encodeFwd(uint8_t src, uint8_t dst, uint16_t lseq, uint8_t hops, const uint8_t* payload, size_t payloadLen,
                 const uint8_t* key, size_t keyLen, uint8_t* out, size_t cap);
size_t encodeHack(uint8_t src, uint8_t dst, uint16_t lseq, const uint8_t* key, size_t keyLen, uint8_t* out, size_t cap);

// A router's offer: "I reach the gateway at `cost` (tenths of a hop) in `hops` hops, through `parent`,
// as of gateway epoch `epoch`". cost kNoRoute = no route.
struct Beacon {
  uint8_t src = 0, hops = 0, parent = 0;
  uint32_t epoch = 0;
  uint16_t cost = kNoRoute;
};
size_t encodeBeacon(const Beacon& b, const uint8_t* key, size_t keyLen, uint8_t* out, size_t cap);
size_t encodeSolicit(uint8_t src, uint16_t nonce, const uint8_t* key, size_t keyLen, uint8_t* out, size_t cap);
// Reads the BEACON fields of a decoded frame; false if it is not a well-formed BEACON.
bool parseBeacon(const Frame& f, Beacon& out);
// Returns false for anything that is not a valid link frame for this key (wrong magic, type, length or MAC).
bool decode(const uint8_t* buf, size_t len, const uint8_t* key, size_t keyLen, Frame& out);

// First 8 bytes of SHA-256(payload), used to recognise repeats.
void digest8(const uint8_t* payload, size_t len, uint8_t out[8]);

}  // namespace hoplink
