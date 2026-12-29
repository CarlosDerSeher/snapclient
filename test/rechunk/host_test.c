// Test of components/lightsnapcast/pcm_rechunk.c on a PC, see README.md
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pcm_rechunk.h"
#include "player.h"

#define SR 48000
#define SLOT 960  // 20 ms

static uint32_t data[SLOT];
static pcm_chunk_message_t slot = {.payload = (char *)data};
static int held, noChunk, submitted, errors;
static int64_t firstUs;       // time of frame number 0
static uint32_t expectFrame;  // number of the next chunk's first frame

#define CHECK(c)                                          \
  do {                                                    \
    if (!(c)) {                                           \
      printf("line %d: %s failed\n", __LINE__, #c);       \
      errors++;                                           \
    }                                                     \
  } while (0)

uint32_t pcm_pool_slot_bytes(void) { return sizeof(data); }
pcm_chunk_message_t *player_chunk_get(void) {
  if (noChunk) return NULL;
  CHECK(held == 0);
  held++;
  memset(data, 0xEE, sizeof(data));
  return &slot;
}
void player_chunk_discard(pcm_chunk_message_t *c) {
  if (c) held--;
}
// each frame holds its number: 15 bit left, the bits above right (negated, to
// check the sign handling)
void player_chunk_submit(pcm_chunk_message_t *c) {
  held--;
  submitted++;
  CHECK(c->totalSize == sizeof(data));
  int64_t us = c->timestamp.sec * 1000000LL + c->timestamp.usec;
  int64_t want = firstUs + expectFrame * 1000000LL / SR;
  CHECK(llabs(us - want) <= 2);
  for (uint32_t i = 0; i < SLOT; i++) {
    uint32_t n = expectFrame + i;
    uint32_t v = (n & 0x7FFF) | ((uint32_t)(uint16_t)(-(int)(n >> 15) - 1) << 16);
    if (data[i] != v) {
      printf("frame %u: %08x, not %08x\n", n, data[i], v);
      errors++;
      break;
    }
  }
  expectFrame += SLOT;
}

static void add(uint32_t frame, uint32_t cnt, int64_t shiftUs) {
  static int16_t s[2 * 5760];
  for (uint32_t i = 0; i < cnt; i++) {
    s[2 * i] = (frame + i) & 0x7FFF;
    s[2 * i + 1] = -(int)((frame + i) >> 15) - 1;
  }
  pcm_rechunk_add(s, cnt, firstUs + frame * 1000000LL / SR + shiftUs, SR);
}

static void start(int64_t us) {
  pcm_rechunk_discard();
  CHECK(held == 0);
  firstUs = us;
  expectFrame = 0;
  submitted = 0;
}

int main(void) {
  // one length: 2.5 to 120 ms
  const uint32_t len[] = {120, 240, 480, 960, 1920, 2880, 5760};
  for (int k = 0; k < 7; k++) {
    start(1234567890123LL);
    uint32_t f = 0;
    for (; f < 960000; f += len[k]) add(f, len[k], 0);
    CHECK(submitted == (int)(f / SLOT));
  }

  // random lengths, timestamps 1 µs off now and then
  srand(1);
  start(5999999);
  uint32_t f = 0;
  while (f < 5000000) {
    uint32_t n = (rand() % 4) ? len[rand() % 7] : 1u + rand() % 5760;
    add(f, n, rand() % 3 - 1);
    f += n;
  }
  CHECK(submitted == (int)(f / SLOT));

  // a gap: the started chunk begins again with the audio after it
  start(0);
  add(0, 480, 0);
  expectFrame = 4800;
  add(4800, 480, 0);
  CHECK(submitted == 0);
  add(5280, 480, 0);
  CHECK(submitted == 1);

  // a jump of the timeline by 7.5 ms, without missing audio
  start(0);
  add(0, 480, 0);
  firstUs += 7500;
  expectFrame = 480;
  add(480, 960, 0);
  CHECK(submitted == 1);

  // no chunk for a while: dropped, then it goes on with the right time
  start(0);
  add(0, 960, 0);
  noChunk = 1;
  add(960, 2880, 0);
  noChunk = 0;
  expectFrame = 3840;
  add(3840, 2880, 0);
  CHECK(submitted == 4);

  start(0);
  printf(errors ? "%d errors\n" : "all tests passed\n", errors);
  return errors != 0;
}
