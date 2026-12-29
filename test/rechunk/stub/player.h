// Stand-in for the firmware's player.h and pcm_pool.h, see ../host_test.c
#pragma once
#include <stdint.h>
typedef struct {
  int32_t sec;
  int32_t usec;
} tv_t;
typedef struct {
  tv_t timestamp;
  uint32_t totalSize;
  char *payload;
} pcm_chunk_message_t;
uint32_t pcm_pool_slot_bytes(void);
pcm_chunk_message_t *player_chunk_get(void);
void player_chunk_submit(pcm_chunk_message_t *chunk);
void player_chunk_discard(pcm_chunk_message_t *chunk);
