#include "pcm_rechunk.h"

#include <stddef.h>

#include "pcm_pool.h"
#include "player.h"

// Timestamps have µs resolution. A larger step is a gap or a jump of the
// server's timeline; a smaller one is taken over with the next chunk.
#define PCM_RECHUNK_MAX_STEP_US 500

static pcm_chunk_message_t *chunk = NULL;  // partly filled
static uint32_t filled = 0;                // frames in it
static int64_t chunkUs = 0;                // server time of its first frame

static int64_t frames_to_us(uint32_t frames, int32_t sr) {
  return (int64_t)frames * 1000000LL / sr;
}

void pcm_rechunk_add(const int16_t *samples, uint32_t frames, int64_t startUs,
                     int32_t sr) {
  uint32_t done = 0;

  if (chunk != NULL) {
    int64_t step = startUs - (chunkUs + frames_to_us(filled, sr));
    if ((step > PCM_RECHUNK_MAX_STEP_US) || (step < -PCM_RECHUNK_MAX_STEP_US)) {
      filled = 0;
      chunkUs = startUs;
    }
  }

  while (done < frames) {
    if (chunk == NULL) {
      chunk = player_chunk_get();
      if (chunk == NULL) {
        return;
      }
      filled = 0;
      chunkUs = startUs + frames_to_us(done, sr);
    }

    uint32_t slotFrames = pcm_pool_slot_bytes() / 4;
    uint32_t n = slotFrames - filled;
    if (n > frames - done) {
      n = frames - done;
    }

    // chunks may be in IRAM: 32-bit writes only, left channel in the lower
    // half
    volatile uint32_t *dest = (volatile uint32_t *)chunk->payload + filled;
    const int16_t *src = samples + 2 * done;
    for (uint32_t i = 0; i < n; i++) {
      dest[i] = ((uint32_t)src[2 * i] & 0xFFFF) |
                ((uint32_t)src[2 * i + 1] << 16);
    }
    filled += n;
    done += n;

    if (filled == slotFrames) {
      chunk->totalSize = filled * 4;
      chunk->timestamp.sec = chunkUs / 1000000LL;
      chunk->timestamp.usec = chunkUs % 1000000LL;
      player_chunk_submit(chunk);
      chunk = NULL;
    }
  }
}

void pcm_rechunk_discard(void) {
  player_chunk_discard(chunk);  // ignores NULL
  chunk = NULL;
}
