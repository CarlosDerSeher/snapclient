#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "spdif_encoder.h"

static unsigned decode_cells(uint32_t cells, unsigned count, unsigned* level) {
  unsigned decoded = 0;
  for (unsigned bit = 0; bit < count; ++bit) {
    const unsigned first = (cells >> (2 * (count - bit) - 1)) & 1U;
    const unsigned second = (cells >> (2 * (count - bit) - 2)) & 1U;
    assert(first != *level);
    decoded |= (first ^ second) << bit;
    *level = second;
  }
  return decoded;
}

// Expected channel status bit of a frame for 44.1 kHz: copying permitted
// (byte 0 bit 2), 16 bit in 20 (byte 4 bit 1), the rest zero
static unsigned expected_channel_status(size_t frame) {
  frame %= 192;
  return frame == 2 || frame == 33;
}

static void check_header(uint32_t header, unsigned preamble,
                         uint16_t previous_sample, unsigned channel_status,
                         unsigned* level) {
  const unsigned vucp = decode_cells(header >> 24, 4, level);
  unsigned parity = channel_status;
  for (unsigned bit = 0; bit < 16; ++bit) {
    parity ^= (previous_sample >> bit) & 1U;
  }
  assert(vucp == ((parity << 3) | (channel_status << 2)));
  assert(((header >> 16) & 0xffU) == preamble);
  *level = preamble & 1U;
  assert(decode_cells(header & 0xffffU, 8, level) == 0);
}

int main(void) {
  spdif_encoder_t encoder;
  _Alignas(uint32_t) uint8_t pcm[193 * SPDIF_ENCODER_PCM_FRAME_BYTES] = {0};
  uint32_t
      output[193 * SPDIF_ENCODER_OUTPUT_BYTES_PER_FRAME / sizeof(uint32_t)];
  size_t output_size = 0;

  spdif_encoder_init(&encoder, 44100);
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

  _Alignas(uint32_t) const uint8_t sample_pcm[] = {0x34, 0x12, 0xff, 0x80};
  uint32_t sample_output[4];
  spdif_encoder_reset(&encoder);
  assert(spdif_encoder_encode(&encoder, sample_pcm, sizeof(sample_pcm),
                              sample_output, sizeof(sample_output),
                              &output_size));
  assert(output_size == sizeof(sample_output));
  assert(sample_output[1] == 0x34acd34cU);
  assert(sample_output[2] == 0xcd1b3333U);
  assert(sample_output[3] == 0x55553332U);

  // Decode both channels and the following parity cells for every sample.
  for (uint32_t s = 0; s < 0x10000; s++) {
    const uint16_t right = (uint16_t)~s;
    _Alignas(uint32_t) const uint8_t samples[] = {(uint8_t)s,
                                                  (uint8_t)(s >> 8),
                                                  (uint8_t)right,
                                                  (uint8_t)(right >> 8),
                                                  0,
                                                  0,
                                                  0,
                                                  0};
    uint32_t words[8];
    spdif_encoder_reset(&encoder);
    assert(spdif_encoder_encode(&encoder, samples, 4, words, 16, &output_size));
    assert(spdif_encoder_encode(&encoder, samples + 4, 4, words + 4, 16,
                                &output_size));
    unsigned level = 1;
    check_header(words[0], 0x17, 0, 0, &level);
    assert(decode_cells(words[1], 16, &level) == s);
    check_header(words[2], 0x1b, (uint16_t)s, 0, &level);
    assert(decode_cells(words[3], 16, &level) == right);
    check_header(words[4], 0x1d, right, 0, &level);
  }

  for (size_t frame = 0; frame < 193; ++frame) {
    pcm[frame * 4] = (uint8_t)frame;
    pcm[frame * 4 + 1] = (uint8_t)(frame * 3);
    pcm[frame * 4 + 2] = 1;
    pcm[frame * 4 + 3] = 0;
  }
  spdif_encoder_reset(&encoder);
  assert(spdif_encoder_encode(&encoder, pcm, sizeof(pcm), output,
                              sizeof(output), &output_size));
  spdif_encoder_reset(&encoder);
  size_t part_size = 0;
  assert(spdif_encoder_encode(&encoder, pcm, 192 * 4, split_output, 192 * 16,
                              &part_size));
  assert(part_size == 192 * 16);
  assert(spdif_encoder_encode(&encoder, pcm + 192 * 4, 4,
                              split_output + 192 * 4, 16, &part_size));
  assert(part_size == 16);
  assert(memcmp(output, split_output, sizeof(output)) == 0);

  unsigned level = 1;
  uint16_t previous_sample = 0;
  for (size_t frame = 0; frame < 193; ++frame) {
    const uint16_t left =
        (uint16_t)(pcm[frame * 4] | ((uint16_t)pcm[frame * 4 + 1] << 8));
    const unsigned previous_status =
        frame == 0 ? 0 : expected_channel_status(frame - 1);
    check_header(output[frame * 4], frame % 192 == 0 ? 0x17 : 0x1d,
                 previous_sample, previous_status, &level);
    assert(decode_cells(output[frame * 4 + 1], 16, &level) == left);
    check_header(output[frame * 4 + 2], 0x1b, left,
                 expected_channel_status(frame), &level);
    assert(decode_cells(output[frame * 4 + 3], 16, &level) == 1);
    previous_sample = 1;
  }

  // The channel status of other sample rates: the code is in byte 3
  static const struct {
    uint32_t rate;
    unsigned code;
  } rates[] = {{48000, 2}, {96000, 10}, {88200, 8}, {32000, 3}, {16000, 1}};
  for (size_t r = 0; r < sizeof(rates) / sizeof(rates[0]); ++r) {
    assert(spdif_encoder_supports_rate(rates[r].rate) == (rates[r].code != 1));
    spdif_encoder_init(&encoder, rates[r].rate);
    assert(spdif_encoder_encode(&encoder, pcm, 192 * 4, split_output, 192 * 16,
                                &part_size));
    unsigned code = 0;
    for (size_t frame = 24; frame < 28; ++frame) {
      const uint32_t nibble = split_output[frame * 4 + 2] >> 24;
      code |= (unsigned)(nibble == 0x35 || nibble == 0xcb) << (frame - 24);
    }
    assert(code == rates[r].code);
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

  output_size = 123;
  assert(!spdif_encoder_encode(&encoder, pcm + 1, 4, output, sizeof(output),
                               &output_size));
  assert(output_size == 0);
  assert(encoder.frame_in_block == 0);
  assert(encoder.pending_vucp == 0x33);

  return EXIT_SUCCESS;
}
