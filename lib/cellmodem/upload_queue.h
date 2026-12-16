// Readings waiting for the cellular upload. Plain C++ (no Arduino), host-tested (test/host_queue.cpp).
//
// A batch carries one station id (WXB1 <station>), so take() collects the oldest readings of the station
// whose reading is oldest, wherever they sit in the queue: with ten stations interleaved, a POST still
// carries up to `max` readings instead of one. remove() takes back exactly what was uploaded (by id), even
// if readings were added or the oldest were dropped meanwhile. When full, the oldest reading is dropped.
#pragma once
#include <stdint.h>
#include <string.h>

#include "upload_batch.h"

namespace upload {

struct Item {
  uint32_t id;
  uint8_t station;
  uint8_t frame[kFrameLen];
  uint32_t measuredS;  // uptime in seconds when it was measured
};

template <int N>
class Queue {
 public:
  // Returns false if the oldest reading had to be dropped to make room.
  bool push(const uint8_t* frame, uint8_t station, uint32_t measuredS) {
    const bool room = count_ < N;
    if (!room) {
      head_ = (head_ + 1) % N;
      count_--;
      dropped_++;
    }
    Item& it = items_[(head_ + count_) % N];
    it.id = nextId_++;
    it.station = station;
    memcpy(it.frame, frame, kFrameLen);
    it.measuredS = measuredS;
    count_++;
    return room;
  }

  int take(int max, Item* out) const {
    if (!count_) return 0;
    const uint8_t station = items_[head_].station;
    int n = 0;
    for (int i = 0; i < count_ && n < max; i++) {
      const Item& it = items_[(head_ + i) % N];
      if (it.station == station) out[n++] = it;
    }
    return n;
  }

  void remove(const Item* done, int n) {
    int w = 0;
    for (int r = 0; r < count_; r++) {
      const Item& it = items_[(head_ + r) % N];
      bool gone = false;
      for (int k = 0; k < n && !gone; k++) gone = done[k].id == it.id;
      if (gone) continue;
      if (w != r) items_[(head_ + w) % N] = it;
      w++;
    }
    count_ = w;
  }

  int count() const { return count_; }
  uint32_t dropped() const { return dropped_; }

 private:
  Item items_[N];
  int head_ = 0, count_ = 0;
  uint32_t nextId_ = 1, dropped_ = 0;
};

}  // namespace upload
