// Host check of upload::Queue: per-station batches, removal by id, overflow keeps the newest.
#include <stdio.h>

#include "upload_queue.h"

static int fails = 0;
#define CHECK(c)                                          \
  do {                                                    \
    if (!(c)) {                                           \
      fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
      fails++;                                            \
    }                                                     \
  } while (0)

static void frameFor(int i, uint8_t* f) {
  for (size_t b = 0; b < upload::kFrameLen; b++) f[b] = uint8_t(i + b);
}

int main() {
  upload::Queue<8> q;
  uint8_t f[upload::kFrameLen];
  upload::Item got[8];

  // Interleaved stations 1, 2, 3, 1, 2, 3: a batch gathers station 1's readings from anywhere.
  for (int i = 0; i < 6; i++) {
    frameFor(i, f);
    CHECK(q.push(f, uint8_t(1 + i % 3), uint32_t(100 + i)));
  }
  int n = q.take(16, got);
  CHECK(n == 2 && got[0].station == 1 && got[1].station == 1 && got[0].frame[0] == 0 && got[1].frame[0] == 3);
  CHECK(got[0].measuredS == 100 && got[1].measuredS == 103);

  // Readings arrive while the upload runs; then exactly the uploaded ones leave.
  frameFor(6, f);
  q.push(f, 1, 106);
  q.remove(got, n);
  CHECK(q.count() == 5);
  n = q.take(16, got);
  CHECK(n == 2 && got[0].station == 2 && got[0].frame[0] == 1 && got[1].frame[0] == 4);
  q.remove(got, n);
  n = q.take(16, got);
  CHECK(n == 2 && got[0].station == 3);
  q.remove(got, n);
  n = q.take(16, got);
  CHECK(n == 1 && got[0].station == 1 && got[0].frame[0] == 6);
  q.remove(got, n);
  CHECK(q.count() == 0 && q.take(16, got) == 0);

  // Batch size limit.
  for (int i = 0; i < 5; i++) {
    frameFor(10 + i, f);
    q.push(f, 9, uint32_t(i));
  }
  CHECK(q.take(3, got) == 3 && got[2].frame[0] == 12);
  q.remove(got, 3);
  CHECK(q.count() == 2);
  q.remove(got, 3);  // removing again changes nothing
  CHECK(q.count() == 2);

  // Overflow drops the oldest; an upload taken before the overflow still removes only what is left of it.
  n = q.take(8, got);  // the two readings of station 9 (frames 13, 14)
  for (int i = 0; i < 8; i++) {
    frameFor(20 + i, f);
    q.push(f, 4, uint32_t(i));
  }
  CHECK(q.count() == 8 && q.dropped() == 2);
  q.remove(got, n);  // already dropped: nothing more leaves
  CHECK(q.count() == 8);
  n = q.take(8, got);
  CHECK(n == 8 && got[0].frame[0] == 20 && got[7].frame[0] == 27);
  q.remove(got + 2, 3);  // from the middle
  n = q.take(8, got);
  CHECK(n == 5 && got[0].frame[0] == 20 && got[1].frame[0] == 21 && got[2].frame[0] == 25);

  // Wrap-around: many rounds through the ring.
  upload::Queue<4> r;
  for (int round = 0; round < 50; round++) {
    frameFor(round, f);
    r.push(f, uint8_t(round % 2), uint32_t(round));
    if (round % 3 == 2) {
      n = r.take(4, got);
      r.remove(got, n);
    }
  }
  CHECK(r.count() >= 0 && r.count() <= 4);

  if (fails) return 1;
  printf("upload queue: ok\n");
  return 0;
}
