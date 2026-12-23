#ifndef __PLAYER_H__
#define __PLAYER_H__

#include "driver/i2s_std.h"
#include "esp_types.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"
#include "pcm_pool.h"
#include "snapcast.h"

#ifdef __cplusplus
extern "C" {
#endif

#define USE_TIMEFILTER  CONFIG_SNAPCLIENT_USE_TIMEFILTER

#define I2S_PORT I2S_NUM_0

//#define LATENCY_MEDIAN_FILTER_LEN 199
#define LATENCY_TIME_FILTER_FULL 29

// How the time filter counts as full (the player starts, time sync drops from
// 10 ms to 1 s). 0: after LATENCY_TIME_FILTER_FULL samples. 1: once the
// filter's own offset uncertainty (square root of its offset covariance, the
// samples weighted by half their round trip) is below
// LATENCY_TIME_FILTER_MAX_STD_US, after at least
// LATENCY_TIME_FILTER_MIN_SAMPLES samples.
#define LATENCY_TIME_FILTER_USE_STD 0
#define LATENCY_TIME_FILTER_MAX_STD_US 400
#define LATENCY_TIME_FILTER_MIN_SAMPLES 5

// set to 0 if you do not wish to be the median an average around actual
// median average will be (LATENCY_MEDIAN_FILTER_LEN /
// LATENCY_MEDIAN_AVG_DIVISOR) + 1 samples around median. e.g. if n=4 then
// 2 samples above and below will be added plus the actual median. So in
// reality n+1 samples will be averaged
#define LATENCY_MEDIAN_AVG_DIVISOR 0

#define LATENCY_MEDIAN_FILTER_LEN 199
#define LATENCY_MEDIAN_FILTER_FULL 19

#define SHORT_BUFFER_LEN 99
#define MINI_BUFFER_LEN 19

typedef enum codec_type_e { NONE = 0, PCM, FLAC, OGG, OPUS } codec_type_t;

typedef struct playerSetting_s {
  uint16_t buf_ms;
  uint16_t chkInFrames;
  int16_t cDacLat_ms;
  int32_t sr;
  uint8_t ch;
  i2s_data_bit_width_t bits;
} playerSetting_t;

int init_player(i2s_std_gpio_config_t pin_config0_, i2s_port_t i2sNum_, void (*set_mute_cb)(bool), void (*cb)(bool),  bool (*lock)(bool, TickType_t));
int deinit_player(void);
int start_player(void);
void pause_player(bool pause);
void stop_player_task(void);
// Stop playback but keep S/PDIF silence transmitting for its configured hold
// time.
void stop_player_task_keepalive(void);
// Wait for a requested S/PDIF hold to release its old chunks. False if no
// hold is active or the player stops before entering it.
bool player_wait_spdif_hold(void);
// True once after the player couldn't start or reconfigure I2S for lack of
// RAM (the pcm pool left too little for the DMA buffers). It doesn't start
// again until this was called: the caller frees the pool first.
bool player_take_start_no_mem(void);

// true: start_player() doesn't start a playback (the I2S pins aren't free
// yet, e.g. MCLK on the console RX pin while Improv listens); false: it
// starts with the next chunk again
void player_hold_start(bool hold);

void stop_player_and_wait(void);

// PCM chunks for buf_ms of audio in chunks of chkInFrames frames, including
// the chunk being decoded and the one being played (see pcm_pool.h)
uint32_t player_chunk_slots(int32_t sr, uint32_t chkInFrames, uint32_t buf_ms);

// decoder side of the pcm pool: get a free chunk (NULL: drop the audio), then
// submit it for playback or discard it
pcm_chunk_message_t *player_chunk_get(void);
void player_chunk_submit(pcm_chunk_message_t *chunk);
void player_chunk_discard(pcm_chunk_message_t *chunk);

// true if a wire chunk with this server timestamp (µs) can't be played in
// time any more: the decoder skips it instead of decoding it for the player
// to drop (HARD 1). Counts and logs (rate limited) the skip.
bool player_chunk_too_late(int64_t chunkStartUs);

#if USE_TIMEFILTER
// returns 1 if the sample was left out as stale (round trip too long)
int32_t player_latency_insert(int64_t newValue, int64_t max_error, int64_t time_added);
#else
int32_t player_latency_insert(int64_t newValue);
#endif

int32_t get_diff_to_server(int64_t *tDiff, int64_t now);
// the own time filter's estimate, ignoring any override
int32_t get_own_diff_to_server(int64_t *tDiff, int64_t now);
// returns true and sets *diff if it has a valid estimate for local time now
typedef bool (*player_diff_override_t)(int64_t now, int64_t *diff);
void player_set_diff_override(player_diff_override_t fn);
int32_t latency_buffer_full(bool *is_full);

int32_t player_send_snapcast_setting(playerSetting_t *setting);

int32_t reset_latency_buffer(void);

int32_t server_now(int64_t *sNow, int64_t *diff2Server);

int32_t pcm_chunk_queue_msg_waiting(void);
void player_get_buffer_fill(uint32_t *waiting, uint32_t *length,
                            uint32_t *chunkUs, uint32_t *dmaUs);

// Events for diagnostics. The callback runs in the task that reports the event
// (player task, or the decoder for the free-chunk events), so it must be short
// and must not block.
typedef enum {
  PLAYER_EVENT_RESYNC_INITIAL,  // playback (re)started, first chunk synced
  PLAYER_EVENT_RESYNC_HARD1,    // first chunk already late, start retried
  PLAYER_EVENT_RESYNC_HARD2,    // queue empty or drifted, playback restarted
  PLAYER_EVENT_FREE_CHUNK_WAIT, // decoder got a free pcm chunk; value: µs waited
  PLAYER_EVENT_FREE_CHUNK_FAIL, // no free pcm chunk, audio dropped; value: µs waited
  PLAYER_EVENT_LATE_SKIP,       // wire chunk too late to play, not decoded; value: age µs
  // control loop, once per played chunk: playback error, its short and mini
  // median (µs, positive = late)
  PLAYER_EVENT_SYNC_AGE,
  PLAYER_EVENT_SYNC_SHORT_MEDIAN,
  PLAYER_EVENT_SYNC_MINI_MEDIAN,
  PLAYER_EVENT_SOFTSYNC_INSERT,  // early: one frame played twice
  PLAYER_EVENT_SOFTSYNC_DROP,    // late: one frame left out
  // the same from the drift term, and its rate once per chunk (ppb, positive:
  // the board plays late)
  PLAYER_EVENT_DRIFT_INSERT,
  PLAYER_EVENT_DRIFT_DROP,
  PLAYER_EVENT_SYNC_DRIFT_PPB,
} player_event_t;

typedef void (*player_event_cb_t)(player_event_t event, int64_t value);

// NULL removes the callback
void player_set_event_cb(player_event_cb_t cb);

// Output delay of the codec from its I2S input to its analog output in ns at
// this sample rate, 0 if unknown. Called at each playback start and settings
// change, and per chunk by player_chunk_too_late(): must be cheap (no I/O).
typedef int32_t (*player_output_delay_cb_t)(uint32_t sample_rate);

// NULL removes the callback (delay 0)
void player_set_output_delay_cb(player_output_delay_cb_t cb);

// Audio processing (DSP: filters, soft volume) of a chunk's PCM, in place.
// The player calls it once per chunk in its own task, right after taking the
// chunk from the pool, so volume and filter changes are heard after the I2S
// DMA buffer instead of after the whole server buffer. The payload may be in
// IRAM: 32-bit aligned access only. Must not allocate. frames: PCM frames.
typedef void (*player_chunk_dsp_cb_t)(char *payload, uint32_t frames,
                                      uint32_t sample_rate, int channels);

// NULL removes the callback (no processing). Set it before start_player().
void player_set_chunk_dsp_cb(player_chunk_dsp_cb_t cb);
#ifdef __cplusplus
}
#endif
#endif  // __PLAYER_H__
