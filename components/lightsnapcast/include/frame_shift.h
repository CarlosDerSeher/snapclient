/**
 * Drops or adds one frame of a PCM chunk without a step in the waveform.
 *
 * Leaving out or repeating a frame (a sync correction) shifts the audio by one
 * frame at once, which is heard as a faint click on high tones. frame_shift()
 * spreads the shift over the whole chunk instead: every output frame is
 * interpolated from 8 input frames at a position that moves by one frame from
 * the start to the end of the chunk.
 */
#ifndef __FRAME_SHIFT_H__
#define __FRAME_SHIFT_H__

#include <stdbool.h>
#include <stdint.h>

// chunks shorter than this are left alone
#define FRAME_SHIFT_MIN_FRAMES 64

/**
 * Works in place on 16 bit stereo, one 32-bit word per frame. The words are only
 * read and written as a whole, so the chunk may be in IRAM.
 *
 * @param pcm     the chunk
 * @param frames  its length
 * @param dir     1: drop a frame. The audio is in the first frames - 1 frames
 *                then, the last one is repeated.
 *                -1: add a frame. The chunk holds the first `frames` frames
 *                then, *extra is the one to play after it.
 * @param extra   for dir -1 (also set if the chunk is too short: the last frame)
 * @return false if the chunk is unchanged because of its length
 */
bool frame_shift(volatile uint32_t *pcm, uint32_t frames, int dir,
                 uint32_t *extra);

#endif  // __FRAME_SHIFT_H__
