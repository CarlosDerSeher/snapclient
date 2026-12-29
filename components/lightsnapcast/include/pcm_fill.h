#ifndef __PCM_FILL_H__
#define __PCM_FILL_H__

#include <stdint.h>

// Fills pcm chunks of the pool from pieces of audio of any length. For a codec
// whose packets change their length: the pool's slots stay the same, a long
// piece takes several chunks and short ones share one. Only for the http task.

// Adds frames of 16-bit stereo audio, whose first one has the server time
// startUs, and queues each chunk that is full. The audio is dropped if the
// player can't take a chunk now. If it doesn't continue the chunk that is being
// filled, that chunk starts again with it.
void pcm_fill_add(const int16_t *samples, uint32_t frames, int64_t startUs,
                  int32_t sr);

// Gives a partly filled chunk back. Needed before the pool is destroyed and
// when the stream ends.
void pcm_fill_discard(void);

#endif  // __PCM_FILL_H__
