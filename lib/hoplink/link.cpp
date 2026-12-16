#include "link.h"

#include <string.h>

#include "hmac_sha256.h"

namespace hoplink {

namespace {

void mac4(const uint8_t* key, size_t keyLen, const uint8_t* body, size_t len, uint8_t out[kMac]) {
  static const uint8_t kDomain[4] = {'L', 'I', 'N', 'K'};
  const uint8_t* parts[2] = {kDomain, body};
  size_t lens[2] = {sizeof(kDomain), len};
  uint8_t full[32];
  crypto::hmacSha256(key, keyLen, parts, lens, 2, full);
  memcpy(out, full, kMac);
}

size_t header(uint8_t type, uint8_t src, uint8_t dst, uint16_t lseq, uint8_t hops, uint8_t* out) {
  out[0] = kMagic;
  out[1] = type;
  out[2] = src;
  out[3] = dst;
  out[4] = lseq & 0xFF;
  out[5] = lseq >> 8;
  out[6] = hops;
  return kHdr;
}

}  // namespace

size_t encodeFwd(uint8_t src, uint8_t dst, uint16_t lseq, uint8_t hops, const uint8_t* payload, size_t payloadLen,
                 const uint8_t* key, size_t keyLen, uint8_t* out, size_t cap) {
  if (payloadLen > kMaxPayload || cap < kHdr + payloadLen + kMac) return 0;
  size_t n = header(kFwd, src, dst, lseq, hops, out);
  memcpy(out + n, payload, payloadLen);
  n += payloadLen;
  mac4(key, keyLen, out, n, out + n);
  return n + kMac;
}

size_t encodeHack(uint8_t src, uint8_t dst, uint16_t lseq, const uint8_t* key, size_t keyLen, uint8_t* out, size_t cap) {
  if (cap < kHdr + kMac) return 0;
  size_t n = header(kHack, src, dst, lseq, 0, out);
  mac4(key, keyLen, out, n, out + n);
  return n + kMac;
}

size_t encodeBeacon(const Beacon& b, const uint8_t* key, size_t keyLen, uint8_t* out, size_t cap) {
  if (cap < kHdr + kBeaconPayload + kMac) return 0;
  size_t n = header(kBeacon, b.src, kBroadcast, 0, b.hops, out);
  for (int i = 0; i < 4; i++) out[n++] = uint8_t(b.epoch >> (8 * i));
  out[n++] = b.cost & 0xFF;
  out[n++] = b.cost >> 8;
  out[n++] = b.parent;
  mac4(key, keyLen, out, n, out + n);
  return n + kMac;
}

size_t encodeSolicit(uint8_t src, uint16_t nonce, const uint8_t* key, size_t keyLen, uint8_t* out, size_t cap) {
  if (cap < kHdr + kMac) return 0;
  size_t n = header(kSolicit, src, kBroadcast, nonce, 0, out);
  mac4(key, keyLen, out, n, out + n);
  return n + kMac;
}

bool parseBeacon(const Frame& f, Beacon& out) {
  if (f.type != kBeacon || f.dst != kBroadcast || f.payloadLen != kBeaconPayload) return false;
  const uint8_t* p = f.payload;
  out.src = f.src;
  out.hops = f.hops;
  out.epoch = uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
  out.cost = uint16_t(p[4] | (p[5] << 8));
  out.parent = p[6];
  return true;
}

bool decode(const uint8_t* buf, size_t len, const uint8_t* key, size_t keyLen, Frame& out) {
  if (len < kHdr + kMac || len > kMaxFrame || buf[0] != kMagic) return false;
  uint8_t expect[kMac];
  mac4(key, keyLen, buf, len - kMac, expect);
  uint8_t diff = 0;
  for (size_t i = 0; i < kMac; i++) diff |= expect[i] ^ buf[len - kMac + i];
  if (diff) return false;
  if (buf[1] != kFwd && buf[1] != kHack && buf[1] != kBeacon && buf[1] != kSolicit) return false;
  out.type = buf[1];
  out.src = buf[2];
  out.dst = buf[3];
  out.lseq = uint16_t(buf[4] | (buf[5] << 8));
  out.hops = buf[6];
  out.payloadLen = len - kHdr - kMac;
  memcpy(out.payload, buf + kHdr, out.payloadLen);
  return true;
}

void digest8(const uint8_t* payload, size_t len, uint8_t out[8]) {
  crypto::Sha256 s;
  s.init();
  s.update(payload, len);
  uint8_t full[32];
  s.final(full);
  memcpy(out, full, 8);
}

}  // namespace hoplink
