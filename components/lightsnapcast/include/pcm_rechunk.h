#ifndef __PCM_RECHUNK_H__
#define __PCM_RECHUNK_H__

#include <stdint.h>

// Splits and joins decoded audio into pcm chunks of one size, that of the
// pool's slots. For a codec whose packets change their length (Opus): a long
// packet is split over several chunks, short ones are joined in one. The pool
// needn't be rebuilt then. FLAC and PCM write their chunks directly.
// Only for the http task.

// Adds frames of 16-bit stereo audio, whose first one has the server time
// startUs, and queues each chunk that is full. A chunk that isn't full waits
// for the next call. The audio is dropped if the player can't take a chunk now.
// If it doesn't continue the waiting chunk, that one starts again with it.
void pcm_rechunk_add(const int16_t *samples, uint32_t frames, int64_t startUs,
                     int32_t sr);

// Gives a partly filled chunk back. Needed before the pool is destroyed and
// when the stream ends.
void pcm_rechunk_discard(void);

#endif  // __PCM_RECHUNK_H__
