#ifndef SPDIF_ENCODER_H
#define SPDIF_ENCODER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SPDIF_ENCODER_PCM_FRAME_BYTES 4
#define SPDIF_ENCODER_OUTPUT_BYTES_PER_FRAME 16
// Channel status bytes 0-4 are the ones in use; the rest of the 192 bits is 0
#define SPDIF_ENCODER_CHANNEL_STATUS_BYTES 5

typedef struct {
  uint16_t frame_in_block;
  // BMC cells of the previous subframe's V, U, C, P: they follow its sample,
  // so they go out at the start of the next header word
  uint8_t pending_vucp;
  uint8_t channel_status[SPDIF_ENCODER_CHANNEL_STATUS_BYTES];
} spdif_encoder_t;

// Sets the channel status for the sample rate and starts a new block
void spdif_encoder_init(spdif_encoder_t* encoder, uint32_t sample_rate);

// True for the rates S/PDIF defines, 32 to 96 kHz (32, 44.1, 48, 88.2, 96)
bool spdif_encoder_supports_rate(uint32_t sample_rate);

// Starts a new block, keeping the channel status
void spdif_encoder_reset(spdif_encoder_t* encoder);

// PCM is little-endian stereo 16-bit, with a 4-byte aligned start.
bool spdif_encoder_encode(spdif_encoder_t* encoder, const uint8_t* pcm,
                          size_t pcm_size, uint32_t* output,
                          size_t output_capacity, size_t* output_size);

#endif
