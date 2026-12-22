/*
 * S/PDIF BMC encoding adapted from arduino-audio-tools' SPDIFOutput.h.
 * Copyright (C) 2020 AMEDES, 2022 Phil Schatzmann.
 * Licensed under GPLv3; see the repository LICENSE.
 */

#include "spdif_encoder.h"

#include <string.h>

#define SPDIF_BLOCK_FRAMES 192
#define BMC_B 0x33173333U
#define BMC_M 0x331d3333U
#define BMC_W 0x331b3333U

static const uint16_t bmc_table[256] = {
    0x3333, 0xb333, 0xd333, 0x5333, 0xcb33, 0x4b33, 0x2b33, 0xab33, 0xcd33,
    0x4d33, 0x2d33, 0xad33, 0x3533, 0xb533, 0xd533, 0x5533, 0xccb3, 0x4cb3,
    0x2cb3, 0xacb3, 0x34b3, 0xb4b3, 0xd4b3, 0x54b3, 0x32b3, 0xb2b3, 0xd2b3,
    0x52b3, 0xcab3, 0x4ab3, 0x2ab3, 0xaab3, 0xccd3, 0x4cd3, 0x2cd3, 0xacd3,
    0x34d3, 0xb4d3, 0xd4d3, 0x54d3, 0x32d3, 0xb2d3, 0xd2d3, 0x52d3, 0xcad3,
    0x4ad3, 0x2ad3, 0xaad3, 0x3353, 0xb353, 0xd353, 0x5353, 0xcb53, 0x4b53,
    0x2b53, 0xab53, 0xcd53, 0x4d53, 0x2d53, 0xad53, 0x3553, 0xb553, 0xd553,
    0x5553, 0xcccb, 0x4ccb, 0x2ccb, 0xaccb, 0x34cb, 0xb4cb, 0xd4cb, 0x54cb,
    0x32cb, 0xb2cb, 0xd2cb, 0x52cb, 0xcacb, 0x4acb, 0x2acb, 0xaacb, 0x334b,
    0xb34b, 0xd34b, 0x534b, 0xcb4b, 0x4b4b, 0x2b4b, 0xab4b, 0xcd4b, 0x4d4b,
    0x2d4b, 0xad4b, 0x354b, 0xb54b, 0xd54b, 0x554b, 0x332b, 0xb32b, 0xd32b,
    0x532b, 0xcb2b, 0x4b2b, 0x2b2b, 0xab2b, 0xcd2b, 0x4d2b, 0x2d2b, 0xad2b,
    0x352b, 0xb52b, 0xd52b, 0x552b, 0xccab, 0x4cab, 0x2cab, 0xacab, 0x34ab,
    0xb4ab, 0xd4ab, 0x54ab, 0x32ab, 0xb2ab, 0xd2ab, 0x52ab, 0xcaab, 0x4aab,
    0x2aab, 0xaaab, 0xcccd, 0x4ccd, 0x2ccd, 0xaccd, 0x34cd, 0xb4cd, 0xd4cd,
    0x54cd, 0x32cd, 0xb2cd, 0xd2cd, 0x52cd, 0xcacd, 0x4acd, 0x2acd, 0xaacd,
    0x334d, 0xb34d, 0xd34d, 0x534d, 0xcb4d, 0x4b4d, 0x2b4d, 0xab4d, 0xcd4d,
    0x4d4d, 0x2d4d, 0xad4d, 0x354d, 0xb54d, 0xd54d, 0x554d, 0x332d, 0xb32d,
    0xd32d, 0x532d, 0xcb2d, 0x4b2d, 0x2b2d, 0xab2d, 0xcd2d, 0x4d2d, 0x2d2d,
    0xad2d, 0x352d, 0xb52d, 0xd52d, 0x552d, 0xccad, 0x4cad, 0x2cad, 0xacad,
    0x34ad, 0xb4ad, 0xd4ad, 0x54ad, 0x32ad, 0xb2ad, 0xd2ad, 0x52ad, 0xcaad,
    0x4aad, 0x2aad, 0xaaad, 0x3335, 0xb335, 0xd335, 0x5335, 0xcb35, 0x4b35,
    0x2b35, 0xab35, 0xcd35, 0x4d35, 0x2d35, 0xad35, 0x3535, 0xb535, 0xd535,
    0x5535, 0xccb5, 0x4cb5, 0x2cb5, 0xacb5, 0x34b5, 0xb4b5, 0xd4b5, 0x54b5,
    0x32b5, 0xb2b5, 0xd2b5, 0x52b5, 0xcab5, 0x4ab5, 0x2ab5, 0xaab5, 0xccd5,
    0x4cd5, 0x2cd5, 0xacd5, 0x34d5, 0xb4d5, 0xd4d5, 0x54d5, 0x32d5, 0xb2d5,
    0xd2d5, 0x52d5, 0xcad5, 0x4ad5, 0x2ad5, 0xaad5, 0x3355, 0xb355, 0xd355,
    0x5355, 0xcb55, 0x4b55, 0x2b55, 0xab55, 0xcd55, 0x4d55, 0x2d55, 0xad55,
    0x3555, 0xb555, 0xd555, 0x5555,
};

typedef uint32_t pcm_word_t __attribute__((__may_alias__));

static uint32_t encode_sample(uint16_t pcm, bool* odd) {
  const uint16_t low = bmc_table[pcm & 0xffU];
  const uint16_t high = bmc_table[pcm >> 8];

  // The table entries all end on a high cell. When the high byte's entry
  // starts high too, the sign extension of its XOR inverts the low byte's
  // entry, so the cell boundary between the two bytes keeps its transition.
  // An OR leaves a coding violation there and the receiver can't decode.
  const uint32_t cells =
      ((uint32_t)low << 16) ^ (uint32_t)(int32_t)(int16_t)high;
  // The unadjusted first cell is high exactly when the sample parity is
  // odd. Invert all cells to maintain the transition from the preceding aux.
  *odd = (cells >> 31) != 0;
  return *odd ? ~cells : cells;
}

static uint32_t encode_header(uint32_t preamble, uint8_t previous_vucp) {
  return (preamble & 0x00ffffffU) | ((uint32_t)previous_vucp << 24);
}

// BMC cells of V, U, C and P (V = U = 0) of a subframe, which are sent after
// its sample. P makes the subframe parity even. For an odd sample parity the
// sample's cells end low, which decides the cells' polarity; the nibble ends
// high either way, as the next preamble needs.
static uint8_t encode_vucp(bool sample_odd, bool channel_status) {
  static const uint8_t cells[2][2] = {{0x33, 0x35}, {0xcd, 0xcb}};
  return cells[sample_odd][channel_status];
}

static bool channel_status_bit(const spdif_encoder_t* encoder, unsigned frame) {
  return frame < sizeof(encoder->channel_status) * 8 &&
         ((encoder->channel_status[frame / 8] >> (frame % 8)) & 1U) != 0;
}

// The channel status code of the sampling frequencies S/PDIF defines up to the
// 96 kHz the ESP32 I2S clock can generate (MCLK = 256 x 2 x fs), -1 for others
static int sample_rate_code(uint32_t sample_rate) {
  switch (sample_rate) {
    case 44100:
      return 0x00;
    case 48000:
      return 0x02;
    case 32000:
      return 0x03;
    case 88200:
      return 0x08;
    case 96000:
      return 0x0a;
    default:
      return -1;
  }
}

bool spdif_encoder_supports_rate(uint32_t sample_rate) {
  return sample_rate_code(sample_rate) >= 0;
}

// Consumer channel status (IEC 60958-3): PCM audio, copying permitted, no
// pre-emphasis, sampling frequency, 20 bit maximum word length with 16 bit
// samples. The remaining bits are zero.
void spdif_encoder_init(spdif_encoder_t* encoder, uint32_t sample_rate) {
  if (encoder == NULL) {
    return;
  }
  memset(encoder->channel_status, 0, sizeof(encoder->channel_status));
  encoder->channel_status[0] = 0x04;
  const int rate_code = sample_rate_code(sample_rate);
  encoder->channel_status[3] = rate_code >= 0 ? (uint8_t)rate_code : 0x01;
  encoder->channel_status[4] = 0x02;
  spdif_encoder_reset(encoder);
}

void spdif_encoder_reset(spdif_encoder_t* encoder) {
  if (encoder != NULL) {
    encoder->frame_in_block = 0;
    encoder->pending_vucp = encode_vucp(false, false);
  }
}

bool spdif_encoder_encode(spdif_encoder_t* encoder, const uint8_t* pcm,
                          size_t pcm_size, uint32_t* output,
                          size_t output_capacity, size_t* output_size) {
  if (output_size == NULL) {
    return false;
  }
  *output_size = 0;

  if (encoder == NULL || (pcm_size > 0 && (pcm == NULL || output == NULL)) ||
      pcm_size % SPDIF_ENCODER_PCM_FRAME_BYTES != 0 ||
      (pcm_size > 0 && (uintptr_t)pcm % sizeof(uint32_t) != 0) ||
      encoder->frame_in_block >= SPDIF_BLOCK_FRAMES) {
    return false;
  }

  const size_t frames = pcm_size / SPDIF_ENCODER_PCM_FRAME_BYTES;
  if (frames > output_capacity / SPDIF_ENCODER_OUTPUT_BYTES_PER_FRAME) {
    return false;
  }

  size_t word_index = 0;
  for (size_t frame = 0; frame < frames; ++frame) {
    const uint32_t samples = *(const volatile pcm_word_t*)pcm;
    const uint32_t left_preamble = encoder->frame_in_block == 0 ? BMC_B : BMC_M;
    const bool channel_status =
        channel_status_bit(encoder, encoder->frame_in_block);
    bool odd;
    output[word_index++] = encode_header(left_preamble, encoder->pending_vucp);
    output[word_index++] = encode_sample((uint16_t)samples, &odd);
    output[word_index++] =
        encode_header(BMC_W, encode_vucp(odd, channel_status));
    output[word_index++] = encode_sample((uint16_t)(samples >> 16), &odd);
    encoder->pending_vucp = encode_vucp(odd, channel_status);

    pcm += SPDIF_ENCODER_PCM_FRAME_BYTES;
    encoder->frame_in_block =
        (encoder->frame_in_block + 1) % SPDIF_BLOCK_FRAMES;
  }

  *output_size = word_index * sizeof(*output);
  return true;
}
