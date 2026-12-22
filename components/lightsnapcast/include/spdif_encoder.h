#ifndef SPDIF_ENCODER_H
#define SPDIF_ENCODER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SPDIF_ENCODER_PCM_FRAME_BYTES 4
#define SPDIF_ENCODER_OUTPUT_BYTES_PER_FRAME 16

typedef struct {
  uint16_t frame_in_block;
  bool previous_sample_odd;
} spdif_encoder_t;

void spdif_encoder_reset(spdif_encoder_t* encoder);

// PCM is little-endian stereo 16-bit, with a 4-byte aligned start.
bool spdif_encoder_encode(spdif_encoder_t* encoder, const uint8_t* pcm,
                          size_t pcm_size, uint32_t* output,
                          size_t output_capacity, size_t* output_size);

#endif
