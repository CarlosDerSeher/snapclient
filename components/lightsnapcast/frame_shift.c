/**
 * see frame_shift.h
 */
#include "frame_shift.h"

#define TAPS 8
#define MAX_FRAMES 65536  // longer ones would make the first steps 0
#define PHASE_BITS 5  // 32 filters between two frames, interpolated linearly
#define COEF_BITS 14

// Windowed sinc: sinc(t) * cos(pi * t / 9)^2 with t = k - 3 - phase / 32,
// scaled to a sum of 1 << COEF_BITS. Sum of the absolute values < 1.7, so the
// 32-bit sums below can't overflow.
static const int16_t coefs[(1 << PHASE_BITS) + 1][TAPS] = {
    {0, 0, 0, 16384, 0, 0, 0, 0},
    {-41, 145, -434, 16358, 470, -155, 45, -4},
    {-77, 279, -832, 16277, 973, -319, 93, -10},
    {-109, 401, -1192, 16138, 1509, -492, 145, -16},
    {-136, 511, -1515, 15942, 2076, -670, 200, -24},
    {-159, 608, -1799, 15694, 2669, -854, 258, -33},
    {-178, 691, -2045, 15393, 3288, -1040, 318, -43},
    {-192, 762, -2253, 15041, 3929, -1228, 379, -54},
    {-203, 820, -2424, 14642, 4588, -1414, 441, -66},
    {-209, 864, -2558, 14198, 5263, -1598, 503, -79},
    {-212, 897, -2657, 13709, 5951, -1776, 564, -92},
    {-212, 917, -2723, 13186, 6646, -1947, 623, -106},
    {-209, 926, -2756, 12625, 7346, -2108, 680, -120},
    {-203, 924, -2759, 12034, 8046, -2257, 733, -134},
    {-195, 912, -2734, 11415, 8744, -2392, 782, -148},
    {-186, 891, -2682, 10774, 9433, -2509, 825, -162},
    {-174, 862, -2606, 10109, 10111, -2606, 862, -174},
    {-162, 825, -2509, 9433, 10774, -2682, 891, -186},
    {-148, 782, -2392, 8744, 11415, -2734, 912, -195},
    {-134, 733, -2257, 8046, 12034, -2759, 924, -203},
    {-120, 680, -2108, 7346, 12625, -2756, 926, -209},
    {-106, 623, -1947, 6646, 13186, -2723, 917, -212},
    {-92, 564, -1776, 5951, 13709, -2657, 897, -212},
    {-79, 503, -1598, 5263, 14198, -2558, 864, -209},
    {-66, 441, -1414, 4588, 14642, -2424, 820, -203},
    {-54, 379, -1228, 3929, 15041, -2253, 762, -192},
    {-43, 318, -1040, 3288, 15393, -2045, 691, -178},
    {-33, 258, -854, 2669, 15694, -1799, 608, -159},
    {-24, 200, -670, 2076, 15942, -1515, 511, -136},
    {-16, 145, -492, 1509, 16138, -1192, 401, -109},
    {-10, 93, -319, 973, 16277, -832, 279, -77},
    {-4, 45, -155, 470, 16358, -434, 145, -41},
    {0, 0, 0, 0, 16384, 0, 0, 0},
};

static inline int32_t clip16(int32_t v) {
  return (v > INT16_MAX) ? INT16_MAX : (v < INT16_MIN) ? INT16_MIN : v;
}

/**
 * Weights for one position (Q30, so the upper halves are the weights in Q14)
 * and what to add to them per frame.
 */
typedef struct {
  int32_t c[TAPS];
  int32_t d[TAPS];
} filter_t;

#define STEP_BITS (28 - PHASE_BITS)  // Q28 position between two filters

static inline void filter_set(filter_t *f, uint32_t pos, int32_t step) {
  const int16_t *a = coefs[pos >> STEP_BITS];
  const int16_t *b = a + TAPS;
  const int32_t frac =
      (int32_t)((pos & ((1u << STEP_BITS) - 1)) >> (STEP_BITS - 16));
  const int32_t inc = step / (1 << (STEP_BITS - 16));

  for (uint32_t k = 0; k < TAPS; k++) {
    int32_t diff = b[k] - a[k];
    f->c[k] = a[k] * 65536 + diff * frac + 0x8000;
    f->d[k] = diff * inc;
  }
}

/**
 * The 8 frames at w through the filter, which moves on to the next position.
 * One loop for all, with 32-bit loads only: 16-bit ones are slow in builds with
 * the workaround for the ESP32's PSRAM cache bug.
 */
static inline uint32_t filter_run(filter_t *f, const uint32_t *w) {
  int32_t lo = 1 << (COEF_BITS - 1);
  int32_t hi = lo;

#pragma GCC unroll 8
  for (uint32_t k = 0; k < TAPS; k++) {
    int32_t c = f->c[k];
    uint32_t v = w[k];
    int16_t weight = (int16_t)(c >> 16);
    f->c[k] = c + f->d[k];
    lo += weight * (int16_t)v;
    hi += weight * (int16_t)(v >> 16);
  }

  lo = clip16(lo >> COEF_BITS);
  hi = clip16(hi >> COEF_BITS);
  return ((uint32_t)hi << 16) | ((uint32_t)lo & 0xffff);
}

bool frame_shift(volatile uint32_t *pcm, uint32_t frames, int dir,
                 uint32_t *extra) {
  if (dir < 0 && frames > 0) {
    *extra = pcm[frames - 1];
  }
  if (dir == 0 || frames < FRAME_SHIFT_MIN_FRAMES || frames > MAX_FRAMES) {
    return false;
  }

  // The first TAPS / 2 frames stay as they are and the last ones are moved by
  // a whole frame, so the filter never needs frames of the neighbour chunks.
  const uint32_t start = TAPS / 2;
  const uint32_t steps = frames - TAPS;
  const uint32_t step = (1u << 28) / steps;  // Q28, rounded down: pos < 1
  // the last 8 input frames, each stored twice: 8 in a row from any `first`
  uint32_t w[2 * TAPS];
  filter_t f;

  // Drop: output n is input n + pos, from input n - 3 to n + 4.
  // Add:  output n is input n - 1 + (1 - pos), from input n - 4 to n + 3.
  uint32_t in = (dir > 0) ? 1 : 0;
  for (uint32_t k = 0; k < TAPS; k++) {
    w[k] = w[k + TAPS] = pcm[in++];
  }

  // position between the 4th and the 5th frame
  uint32_t pos = (dir > 0) ? 0 : 1u << 28;
  const int32_t move = (dir > 0) ? (int32_t)step : -(int32_t)step;
  uint32_t phase = UINT32_MAX;
  uint32_t first = 0;
  uint32_t n = start;
  for (uint32_t i = 0; i < steps - 1; i++) {
    pos += (uint32_t)move;
    if ((pos >> STEP_BITS) != phase) {
      phase = pos >> STEP_BITS;
      filter_set(&f, pos, move);
    }
    pcm[n++] = filter_run(&f, w + first);
    w[first] = w[first + TAPS] = pcm[in++];
    first = (first + 1) % TAPS;
  }

  // the rest, moved by a whole frame: still in w, partly overwritten in pcm
  uint32_t k = first + ((dir > 0) ? 4 : 3);
  while (n < frames) {
    pcm[n++] = w[k];
    if (k < first + TAPS - 1) {
      k++;
    }
  }
  return true;
}
