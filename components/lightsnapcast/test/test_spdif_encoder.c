#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "spdif_encoder.h"

int main(void) {
  spdif_encoder_t encoder;
  uint8_t pcm[193 * SPDIF_ENCODER_PCM_FRAME_BYTES] = {0};
  uint32_t
      output[193 * SPDIF_ENCODER_OUTPUT_BYTES_PER_FRAME / sizeof(uint32_t)];
  size_t output_size = 0;

  spdif_encoder_reset(&encoder);
  assert(spdif_encoder_encode(&encoder, pcm, sizeof(pcm), output,
                              sizeof(output), &output_size));
  assert(output_size == sizeof(output));

  assert(output[0] == 0x33173333U);
  assert(output[1] == 0x33333333U);
  assert(output[2] == 0x331b3333U);
  assert(output[3] == 0x33333333U);
  assert(output[4] == 0x331d3333U);
  assert(output[6] == 0x331b3333U);
  assert(output[192 * 4] == 0x33173333U);
  assert(encoder.frame_in_block == 1);

  uint32_t split_output[sizeof(output) / sizeof(output[0])];
  size_t split_size = 0;
  spdif_encoder_reset(&encoder);
  for (size_t frame = 0; frame < 193;) {
    size_t frames = 193 - frame;
    if (frames > 96) {
      frames = 96;
    }
    size_t part_size = 0;
    assert(spdif_encoder_encode(
        &encoder, pcm + frame * SPDIF_ENCODER_PCM_FRAME_BYTES,
        frames * SPDIF_ENCODER_PCM_FRAME_BYTES,
        split_output + split_size / sizeof(split_output[0]),
        sizeof(split_output) - split_size, &part_size));
    split_size += part_size;
    frame += frames;
  }
  assert(split_size == sizeof(output));
  assert(memcmp(output, split_output, sizeof(output)) == 0);

  const uint8_t sample_pcm[] = {0x34, 0x12, 0xff, 0x80};
  uint32_t sample_output[4];
  spdif_encoder_reset(&encoder);
  assert(spdif_encoder_encode(&encoder, sample_pcm, sizeof(sample_pcm),
                              sample_output, sizeof(sample_output),
                              &output_size));
  assert(output_size == sizeof(sample_output));
  assert(sample_output[1] == 0x4b532cb3U);
  assert(sample_output[3] == 0x2aaacccdU);

  // biphase mark: every bit-time starts with a transition, also where the
  // low byte's and the high byte's cells meet (cells 15 and 16 of a word)
  for (uint32_t s = 0; s < 0x10000; s++) {
    const uint8_t one[] = {(uint8_t)s, (uint8_t)(s >> 8), 0, 0};
    uint32_t word[4];
    spdif_encoder_reset(&encoder);
    assert(spdif_encoder_encode(&encoder, one, sizeof(one), word,
                                sizeof(word), &output_size));
    assert(((word[1] >> 16) & 1U) != ((word[1] >> 15) & 1U));
  }

  spdif_encoder_reset(&encoder);
  output_size = 123;
  assert(!spdif_encoder_encode(&encoder, pcm, sizeof(pcm) - 1, output,
                               sizeof(output), &output_size));
  assert(output_size == 0);

  output_size = 123;
  assert(!spdif_encoder_encode(&encoder, pcm, sizeof(pcm), output,
                               sizeof(output) - sizeof(uint32_t),
                               &output_size));
  assert(output_size == 0);
  assert(encoder.frame_in_block == 0);

  return EXIT_SUCCESS;
}
