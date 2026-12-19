#ifndef __PCM_POOL_H__
#define __PCM_POOL_H__

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"
#include "snapcast.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Fixed pool of equal-size PCM chunk slots between the decoder (http task)
 * and the player task.
 *
 * The slots are allocated once per stream format and server buffer, so there
 * is no heap allocation from decoding to playback. Slots may live in IRAM:
 * access a payload only with aligned 32-bit reads and writes.
 *
 * Empty chunks wait in a free queue, filled ones in the play queue. The
 * decoder takes a free chunk, fills it and puts it into the play queue; the
 * player takes it from there and gives it back to the free queue.
 *
 * Build and destroy only from the decoder task, while the player is stopped.
 */

typedef struct pcmData {
  tv_t timestamp;
  uint32_t totalSize;  // bytes of PCM in payload
  char *payload;       // slot of pcm_pool_slot_bytes(), 32-bit access only
#if CONFIG_SNAPCLIENT_PLAYER_CHUNK_TAP
  // level of the decoded audio, before DSP and volume: mean square of the
  // samples (0 to 2^30), see pcm_chunk_measure_level()
  uint32_t level;
#endif
} pcm_chunk_message_t;

/**
 * Allocates slots chunks of slotBytes each. All or nothing: if not all of
 * them fit, nothing stays allocated and ESP_ERR_NO_MEM is returned.
 * fit (may be NULL) receives how many slots could be allocated.
 */
esp_err_t pcm_pool_build(uint32_t slotBytes, uint32_t slots, uint32_t *fit);

/**
 * Frees all slots. Returns chunks waiting for playback to the free queue
 * first; fails if a chunk is still held by the decoder or the player.
 */
esp_err_t pcm_pool_destroy(void);

bool pcm_pool_ready(void);
uint32_t pcm_pool_slot_bytes(void);
uint32_t pcm_pool_slots(void);

// a free chunk, or NULL if none got free within wait (buffer full) or there
// is no pool
pcm_chunk_message_t *pcm_pool_get_free(TickType_t wait);
void pcm_pool_put_free(pcm_chunk_message_t *chunk);

// queue a filled chunk for playback
void pcm_pool_put_filled(pcm_chunk_message_t *chunk);
// next chunk to play, or NULL after wait
pcm_chunk_message_t *pcm_pool_get_filled(TickType_t wait);

// moves all chunks waiting for playback back to the free queue
void pcm_pool_flush(void);

uint32_t pcm_pool_filled_count(void);

#if CONFIG_SNAPCLIENT_PLAYER_CHUNK_TAP
/**
 * Sets chunk->level from its payload (16 bit samples, totalSize bytes).
 * The decoder calls it right after decoding, before the DSP and the software
 * volume, so the level doesn't depend on the volume setting. Aligned 32-bit
 * reads only.
 */
void pcm_chunk_measure_level(pcm_chunk_message_t *chunk);
#endif

// how often no chunk was free since the pool was built; only the decoder task
// counts, so read it as a running total and compare
uint32_t pcm_pool_dropped(void);

// diagnostics: slots in IRAM only and in DRAM (incl. D/IRAM, SPIRAM), the
// fewest free slots seen and how often no chunk was free, since the pool was
// built
void pcm_pool_get_info(uint32_t *slots, uint32_t *slotBytes,
                       uint32_t *iramSlots, uint32_t *dramSlots,
                       uint32_t *minFreeSlots, uint32_t *droppedChunks);

#ifdef __cplusplus
}
#endif

#endif  // __PCM_POOL_H__
