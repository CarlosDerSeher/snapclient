/* PC test for components/lightsnapcast/frame_shift.c, see README.md */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "frame_shift.h"

#define MAX 5000
#define CANARY 0xdeadbeef
#define FS 44100.0

static int fails;
#define CHECK(c, ...)              \
  do {                             \
    if (!(c)) {                    \
      if (fails++ < 20) {          \
        printf("FAIL: ");          \
        printf(__VA_ARGS__);       \
        printf("\n");              \
      }                            \
    }                              \
  } while (0)

static uint32_t frame(int l, int r) {
  return ((uint32_t)(uint16_t)r << 16) | (uint16_t)l;
}
static int left(uint32_t v) { return (int16_t)(v & 0xffff); }
static int right(uint32_t v) { return (int16_t)(v >> 16); }

/* buffer with canaries, exactly as long as the chunk (for ASan) */
static uint32_t *run(const uint32_t *in, uint32_t n, int dir, uint32_t *extra,
                     int *done) {
  uint32_t *b = malloc((n + 2) * 4);
  b[0] = b[n + 1] = CANARY;
  memcpy(b + 1, in, n * 4);
  *extra = CANARY;
  *done = frame_shift(b + 1, n, dir, extra);
  CHECK(b[0] == CANARY && b[n + 1] == CANARY, "%u %d: write outside", n, dir);
  return b;
}

/* where output frame i is in the input, as frame_shift.c defines it */
static double position(uint32_t i, uint32_t n, int dir) {
  double p = ((double)i - 3) / (n - 8);
  if (i < 4) p = 0;
  if (p > 1 || i >= n - 5) p = 1;
  return dir > 0 ? i + p : i - p;
}

/* largest error against a sine at the exact position, in dB of the tone */
static double tone_error(double f, uint32_t n, int dir) {
  static uint32_t in[MAX];
  double worst = 0, A = 16000;
  for (int ph = 0; ph < 8; ph++) {
    for (uint32_t i = 0; i < n; i++) {
      double a = 2 * M_PI * f * i / FS + ph;
      in[i] = frame((int)lrint(A * sin(a)), (int)lrint(A * cos(a)));
    }
    uint32_t extra;
    int done;
    uint32_t *b = run(in, n, dir, &extra, &done);
    CHECK(done, "%u frames refused", n);
    for (uint32_t i = 0; i < n - (dir > 0); i++) {
      double a = 2 * M_PI * f * position(i, n, dir) / FS + ph;
      double e = fmax(fabs(left(b[i + 1]) - A * sin(a)),
                      fabs(right(b[i + 1]) - A * cos(a)));
      if (e > worst) worst = e;
    }
    if (dir > 0) {
      CHECK(b[n - 1] == in[n - 1], "drop %u: last frame", n);
      CHECK(b[n] == in[n - 1], "drop %u: rest", n);
    } else {
      CHECK(b[n] == in[n - 2], "add %u: last frame", n);
      CHECK(extra == in[n - 1], "add %u: extra", n);
    }
    CHECK(b[1] == in[0], "%u %d: first frame", n, dir);
    free(b);
  }
  return 20 * log10(worst / A);
}

int main(void) {
  static uint32_t in[MAX];
  uint32_t extra;
  int done;

  /* The limits are the accuracy of the 8 tap filter itself (its gain changes
   * slightly with the position, -59.9 dB at 1 kHz). A dropped frame without
   * frame_shift() has -17 / -3 / +3 dB here. */
  for (int dir = -1; dir <= 1; dir += 2) {
    for (uint32_t n = FRAME_SHIFT_MIN_FRAMES; n < 400; n++) {
      double e = tone_error(1000, n, dir);
      CHECK(e < -59, "%u frames, %d: error %.1f dB", n, dir, e);
    }
    const uint32_t sizes[] = {882, 960, 1152, 2880, 4608};
    for (int i = 0; i < 5; i++) {
      double e1 = tone_error(1000, sizes[i], dir);
      double e5 = tone_error(5000, sizes[i], dir);
      double e10 = tone_error(10000, sizes[i], dir);
      printf("%-4s %4u frames: largest error %.1f / %.1f / %.1f dB "
             "(1, 5, 10 kHz)\n", dir > 0 ? "drop" : "add", sizes[i], e1, e5,
             e10);
      CHECK(e1 < -59 && e5 < -55 && e10 < -45, "%u: too large", sizes[i]);
    }
  }

  /* too short: unchanged, but the extra frame is set */
  for (uint32_t n = 1; n < FRAME_SHIFT_MIN_FRAMES; n++) {
    for (uint32_t i = 0; i < n; i++) in[i] = frame((int)i, -(int)i);
    for (int dir = -1; dir <= 1; dir++) {
      uint32_t *b = run(in, n, dir, &extra, &done);
      CHECK(!done && memcmp(b + 1, in, n * 4) == 0, "%u changed", n);
      CHECK(extra == (dir < 0 ? in[n - 1] : CANARY), "%u extra", n);
      free(b);
    }
  }

  /* DC stays (to 0.03 %), silence exactly, full scale doesn't wrap around */
  for (int dir = -1; dir <= 1; dir += 2) {
    const int dc[] = {0, 1, -1, 32767, -32768};
    for (int k = 0; k < 5; k++) {
      for (uint32_t i = 0; i < 1152; i++) in[i] = frame(dc[k], -dc[k] / 2);
      uint32_t *b = run(in, 1152, dir, &extra, &done);
      for (uint32_t i = 0; i < 1152; i++) {
        int dl = abs(left(b[i + 1]) - dc[k]);
        int dr = abs(right(b[i + 1]) - left(frame(-dc[k] / 2, 0)));
        int max = abs(dc[k]) / 3000;
        CHECK(dl <= max && dr <= max, "DC %d changed by %d, %d", dc[k], dl, dr);
      }
      free(b);
    }
    for (uint32_t i = 0; i < 1152; i++) {
      int hi = (i / 20) % 2;
      in[i] = frame(hi ? 32767 : -32768, hi ? -32768 : 32767);
    }
    uint32_t *b = run(in, 1152, dir, &extra, &done);
    for (uint32_t i = 0; i < 1152; i++) {
      double p = position(i, 1152, dir);
      uint32_t at = (uint32_t)(p + 0.5);
      if (at % 20 < 5 || at % 20 > 14) continue; /* near an edge */
      int hi = (at / 20) % 2;
      CHECK((left(b[i + 1]) > 0) == hi && (right(b[i + 1]) < 0) == hi,
            "full scale wraps at %u", i);
    }
    free(b);
  }

  printf(fails ? "%d checks failed\n" : "all checks passed\n", fails);
  return fails != 0;
}
