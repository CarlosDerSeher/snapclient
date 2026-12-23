/**
 *
 */

#include <stdint.h>
#include <string.h>
#include <sys/time.h>

#include "sdkconfig.h"
#include "driver/i2s_common.h"
#include "esp_pm.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

// #include "lwip/stats.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "wifi_interface.h"
#if CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif

#include <math.h>

#include "MedianFilter.h"
#include "TimeFilter.h"
#include "driver/i2s_std.h"
#include "player.h"
#include "snapcast.h"
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
#include "spdif_encoder.h"
#endif

#define SYNC_TASK_PRIORITY 20
#define SYNC_TASK_CORE_ID 1  // tskNO_AFFINITY

static const char *TAG = "PLAYER";

#if CONFIG_PM_ENABLE
esp_pm_lock_handle_t player_pm_lock_handle = NULL;
#endif

#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
// Light sleep since the last playback start, in us (saturates at ~71 min).
// While the chip light-sleeps esp_timer runs ~500-2000 ppm off the server, so
// the time filter learns a wrong offset and rate (see start_player()).
static volatile uint32_t lightSleepUs = 0;
// More than this much light sleep and the filter starts over at playback
// start: 100 ms at ~2000 ppm is ~200 us of offset error
#define LIGHT_SLEEP_RESET_US 100000

// Light sleep exit callback (IDLE task, right after waking): short, IRAM, no
// 64-bit division
static IRAM_ATTR esp_err_t light_sleep_exit_cb(int64_t sleep_time_us,
                                               void *arg) {
  if (sleep_time_us > 0) {
    uint32_t acc = lightSleepUs;
    lightSleepUs = (sleep_time_us >= (int64_t)(UINT32_MAX - acc))
                       ? UINT32_MAX
                       : acc + (uint32_t)sleep_time_us;
  }
  return ESP_OK;
}
#endif

#define INSERT_SAMPLES \
  1  //!< currently only allowed to be 1 or sync algorithm will break

// Soft sync band: one frame is dropped or repeated once the short median, the
// mini median and the current error are all past these (µs). 48/32 against the
// former 128/64 (LyraT and ADAU1961 board on Wi-Fi, test/sync): board-to-board
// sd 34-49 vs. 48-67 µs, the same correction rate (0.5-0.65/s, set by the clock
// difference to the server), no corrections in the opposite direction.
const uint32_t SHORT_OFFSET = 48;
const uint32_t MINI_OFFSET = 32;

// Drift term: the band alone keeps the error just under its threshold, since
// a board's clock runs a few ppm off the server's and the error only grows one
// way. A PI controller on the mini median learns that rate and spreads single
// frame corrections at it, so the error stays around 0 and the band only acts
// after a start, a resync or a jump. Rate in ppm (= µs per s), positive: the
// board plays late, frames are dropped. Natural period ~45 s, damping ~0.7.
#define SOFTSYNC_DRIFT_TERM 1
#define DRIFT_KP 0.2f         // 1/s
#define DRIFT_KI 0.02f        // 1/s²
#define DRIFT_MAX_PPM 200.0f  // limit of the learned rate and of the output

// Learned clock drift (dimensionless) above which the time filter is reset
// at playback start: two crystals differ by a few ppm (+-20 ppm each at
// most), the clock while light sleeping by ~500-2000 ppm, and the filter may
// have learned only part of that after the first idle phase.
#define IDLE_DRIFT_RESET 50e-6

// DMA ring: one descriptor plays while the next is written. More descriptors
// don't give the player task more time: i2s_channel_write() (IDF 5.5) gives
// up a half-filled buffer and takes the next free one as soon as one buffer
// is free (desc_num > 2: queue spaces <= 1), so a task late by one buffer
// (~23 ms) loses the rest of that buffer either way. With 2 descriptors that
// happens exactly when the DMA reaches the half-filled buffer, which
// i2s_starved() detects; with 3 it happens one buffer earlier and isn't seen
// (measured: hidden 2-20 ms offsets after 30-45 ms stalls).
#define I2S_DMA_DESC_NUM 2
_Static_assert(I2S_DMA_DESC_NUM == 2, "i2s_starved() assumes 2 descriptors");
#define I2S_DMA_DESC_FRAMES 1023  // max frames per DMA descriptor
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
#define SPDIF_DMA_DESC_I2S_FRAMES 510
#define SPDIF_ENCODER_BATCH_FRAMES 96
#define SPDIF_ENCODER_BATCH_BYTES \
  (SPDIF_ENCODER_BATCH_FRAMES * SPDIF_ENCODER_OUTPUT_BYTES_PER_FRAME)
#endif

// on_sent fires when a descriptor's last frame has gone into the I2S TX FIFO,
// not when it leaves the pin. Measured on an ESP32 (LyraT, 16 bit stereo,
// scope on a GPIO pulse at the computed play time vs the I2S data line):
// 766 us at 44.1 kHz, ~700 us at 48 kHz, i.e. 34 frames (32-frame FIFO plus
// DMA prefetch). Other targets and data widths are not measured yet: 0.
#if CONFIG_IDF_TARGET_ESP32
#define I2S_TX_LEAD_FRAMES_16BIT 34
#else
#define I2S_TX_LEAD_FRAMES_16BIT 0
#endif

static SemaphoreHandle_t latencyBufSemaphoreHandle = NULL;
static SemaphoreHandle_t latencyBufFullSemaphoreHandle = NULL;

// Silence for I2S; const, so it lives in flash and costs no RAM
static const uint8_t i2sSilence[512] __attribute__((aligned(4))) = {0};

#if USE_TIMEFILTER
static sTimeFilter_t latencyTimeFilter;

static double latencyToServer = 0;
static double latencyDrift = 0;
static int64_t latencyLastUpdate = 0;
#else
static sMedianFilter_t latencyMedianFilter;
static sMedianNode_t latencyMedianLong[LATENCY_MEDIAN_FILTER_LEN];

static int64_t latencyToServer = 0;
#endif

static sMedianFilter_t shortMedianFilter;
static sMedianNode_t shortMedianBuffer[SHORT_BUFFER_LEN];

static sMedianFilter_t miniMedianFilter;
static sMedianNode_t miniMedianBuffer[MINI_BUFFER_LEN];

// The player task lives from init_player() on and sleeps between playbacks,
// with its stack and TCB in .bss: creating it at each start needed ~3.4 KB of
// heap at a moment the pcm pool may have taken nearly all of it, and a failed
// creation ended in an abort (S3 at its largest buffers).
#define PLAYER_TASK_STACK (1024 * 3)
static StackType_t playerTaskStack[PLAYER_TASK_STACK];
static StaticTask_t playerTaskTcb;
static TaskHandle_t playerTaskHandle = NULL;
// given by start_player() to start a playback; notification index 1 stops it
static StaticSemaphore_t playerStartSemBuf;
static SemaphoreHandle_t playerStartSem = NULL;
// set when a start failed for lack of RAM, see player_take_start_no_mem()
static volatile bool playerStartNoMem = false;
// see player_hold_start()
static volatile bool playerStartHeld = false;

static QueueHandle_t snapcastSettingQueueHandle = NULL;

static uint32_t i2sDmaBufCnt;
static uint32_t i2sDmaBufMaxLen;
static playerSetting_t *scSet;  // should be used only from http_task

#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
static spdif_encoder_t spdifEncoder;
static uint32_t spdifOutputBuffer[SPDIF_ENCODER_BATCH_BYTES / sizeof(uint32_t)];
#endif

// For player_get_buffer_fill(): duration of the last played PCM chunk and of
// all I2S DMA buffers
static volatile int64_t diagChunkUs = 0;
static volatile int64_t diagDmaUs = 0;


static player_output_delay_cb_t output_delay_cb = NULL;
static player_chunk_dsp_cb_t chunk_dsp_cb = NULL;

void player_set_chunk_dsp_cb(player_chunk_dsp_cb_t cb) { chunk_dsp_cb = cb; }

void player_set_output_delay_cb(player_output_delay_cb_t cb) {
  output_delay_cb = cb;
}

// Codec's own output delay in us (filter and processing in the chip), from the
// driver, plus the board's adjustment (CONFIG_OUTPUT_DELAY_ADJUST_US).
static int32_t output_delay_us(int32_t sr) {
  int32_t us = CONFIG_OUTPUT_DELAY_ADJUST_US;
  player_output_delay_cb_t cb = output_delay_cb;
  if (cb != NULL && sr > 0) {
    us += cb((uint32_t)sr) / 1000;
  }
  return us;
}

/**
 * Latency between the I2S output and the analog output: the client latency set
 * on the server plus the codec's output delay (output_delay_us()).
 */
static int64_t client_dac_latency_us(const playerSetting_t *set) {
  return (int64_t)set->cDacLat_ms * 1000LL + output_delay_us(set->sr);
}

static void player_task(void *pvParameters);

//player state
bool playerStarted = false;
bool playerPaused = false;
static SemaphoreHandle_t playerStateMux = NULL;

static void (*state_cb)(bool) = NULL;
static volatile player_event_cb_t event_cb = NULL;
static void (*audio_set_mute)(bool mute);
static bool (*lock_i2s)(bool, TickType_t) = NULL;

#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT && \
    CONFIG_AUDIO_HAL_SPDIF_KEEPALIVE_SECONDS != 0
static volatile bool spdifKeepaliveAfterStop;
static bool spdifHolding;
#endif

static i2s_chan_handle_t tx_chan = NULL;  // I2S tx channel handler
static bool i2sEnabled = false;

static uint32_t player_dma_pcm_frames_per_descriptor(void) {
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
  return i2sDmaBufMaxLen / 2;
#else
  return i2sDmaBufMaxLen;
#endif
}

static uint32_t player_dma_frames(void) {
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
  return I2S_DMA_DESC_NUM * (SPDIF_DMA_DESC_I2S_FRAMES / 2);
#else
  return I2S_DMA_DESC_NUM * I2S_DMA_DESC_FRAMES;
#endif
}

#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
static esp_err_t player_write_pcm(const uint8_t* pcm, size_t pcm_size,
                                  size_t* pcm_written, bool preload,
                                  TickType_t timeout) {
  if (pcm_written == NULL) {
    return ESP_ERR_INVALID_ARG;
  }
  *pcm_written = 0;
  if ((pcm_size > 0 && pcm == NULL) ||
      pcm_size % SPDIF_ENCODER_PCM_FRAME_BYTES != 0) {
    ESP_LOGE(TAG, "S/PDIF output requires complete stereo 16-bit PCM frames");
    return ESP_ERR_INVALID_ARG;
  }

  while (*pcm_written < pcm_size) {
    size_t frames = (pcm_size - *pcm_written) / SPDIF_ENCODER_PCM_FRAME_BYTES;
    if (frames > SPDIF_ENCODER_BATCH_FRAMES) {
      frames = SPDIF_ENCODER_BATCH_FRAMES;
    }

    size_t output_size = 0;
    if (!spdif_encoder_encode(&spdifEncoder, pcm + *pcm_written,
                              frames * SPDIF_ENCODER_PCM_FRAME_BYTES,
                              spdifOutputBuffer, sizeof(spdifOutputBuffer),
                              &output_size)) {
      ESP_LOGE(TAG, "Failed to encode S/PDIF PCM frames");
      return ESP_FAIL;
    }

    size_t output_offset = 0;
    while (output_offset < output_size) {
      size_t output_written = 0;
      esp_err_t err;
      if (preload) {
        err = i2s_channel_preload_data(
            tx_chan, (const uint8_t*)spdifOutputBuffer + output_offset,
            output_size - output_offset, &output_written);
      } else {
        err = i2s_channel_write(
            tx_chan, (const uint8_t*)spdifOutputBuffer + output_offset,
            output_size - output_offset, &output_written, timeout);
      }
      if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to write S/PDIF data: %s", esp_err_to_name(err));
        return err;
      }
      if (output_written == 0) {
        ESP_LOGE(TAG, "S/PDIF write made no progress");
        return ESP_FAIL;
      }
      if (output_written % sizeof(uint32_t) != 0) {
        ESP_LOGE(TAG, "S/PDIF I2S write is not word-aligned");
        return ESP_FAIL;
      }
      output_offset += output_written;
    }
    *pcm_written += frames * SPDIF_ENCODER_PCM_FRAME_BYTES;
  }

  return ESP_OK;
}

#if CONFIG_AUDIO_HAL_SPDIF_KEEPALIVE_SECONDS != 0
static esp_err_t player_write_spdif_silence(uint64_t *samples_written) {
  size_t written = 0;
  esp_err_t err = player_write_pcm(i2sSilence, sizeof(i2sSilence), &written,
                                   false, portMAX_DELAY);
  if (err != ESP_OK) {
    return err;
  }
  if (written != sizeof(i2sSilence)) {
    return ESP_FAIL;
  }
  *samples_written += written / SPDIF_ENCODER_PCM_FRAME_BYTES;
  return ESP_OK;
}

static bool player_hold_spdif_output(int64_t duration_seconds,
                                     uint64_t *samples_written) {
  if (tx_chan == NULL || !i2sEnabled) {
    return false;
  }

  const int64_t deadline_us =
      duration_seconds > 0 ? esp_timer_get_time() + duration_seconds * 1000000LL
                           : 0;
  while (spdifKeepaliveAfterStop &&
         (duration_seconds < 0 || esp_timer_get_time() < deadline_us)) {
    esp_err_t err = player_write_spdif_silence(samples_written);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "Failed to maintain S/PDIF silence: %s",
               esp_err_to_name(err));
      return false;
    }
  }
  return true;
}
#endif
#endif

// Real I2S output timing, written by the DMA callbacks: descriptors sent and
// underruns since the last initial sync, and when the last descriptor
// finished. The sync loop takes the playout time from these instead of
// counting written samples: the I2S clock divider is not exact (-5.5 ppm at
// 44.1 kHz from the 160 MHz PLL), and an underrun plays a descriptor of zeros
// the sample count never sees. Both used to add up to a growing offset that
// the loop could not detect (~0.33 ms/min, 141 ms after a night).
#if CONFIG_I2S_ISR_IRAM_SAFE
#define I2S_CB_ATTR IRAM_ATTR
#else
#define I2S_CB_ATTR
#endif

#if CONFIG_SNAPCLIENT_TEST_I2S_NO_CALLBACK > 0
// Test aid: while set, DMA callbacks are ignored, as if none arrived
static volatile bool i2sIgnoreSent = false;
#endif

static uint32_t i2sDescSent = 0;
static uint32_t i2sUnderruns = 0;
static int64_t i2sLastSentUs = 0;
static portMUX_TYPE i2sTimingMux = portMUX_INITIALIZER_UNLOCKED;

static bool I2S_CB_ATTR i2s_on_sent(i2s_chan_handle_t handle,
                                    i2s_event_data_t *event, void *user_ctx) {
#if CONFIG_SNAPCLIENT_TEST_I2S_NO_CALLBACK > 0
  if (i2sIgnoreSent) {
    return false;
  }
#endif
  int64_t now = esp_timer_get_time();
  portENTER_CRITICAL_ISR(&i2sTimingMux);
  i2sDescSent++;
  i2sLastSentUs = now;
  portEXIT_CRITICAL_ISR(&i2sTimingMux);
  return false;
}

// Called after on_sent when the descriptor just sent had not been refilled,
// so it played zeros (auto_clear)
static bool I2S_CB_ATTR i2s_on_send_q_ovf(i2s_chan_handle_t handle,
                                          i2s_event_data_t *event,
                                          void *user_ctx) {
  portENTER_CRITICAL_ISR(&i2sTimingMux);
  i2sUnderruns++;
  portEXIT_CRITICAL_ISR(&i2sTimingMux);
  return false;
}

static void i2s_timing_reset(void) {
  portENTER_CRITICAL(&i2sTimingMux);
  i2sDescSent = 0;
  i2sUnderruns = 0;
  i2sLastSentUs = 0;
  portEXIT_CRITICAL(&i2sTimingMux);
}

static void i2s_timing_get(uint32_t *descs, uint32_t *underruns,
                           int64_t *lastSentUs) {
  portENTER_CRITICAL(&i2sTimingMux);
  *descs = i2sDescSent;
  *underruns = i2sUnderruns;
  *lastSentUs = i2sLastSentUs;
  portEXIT_CRITICAL(&i2sTimingMux);
}

/**
 * Local time at which frame `frame` leaves the I2S data pin. Frames are counted
 * from the I2S start over everything written to the channel (preload and
 * silence included); descriptors of silence the DMA inserted on an underrun
 * don't count. False until the first descriptor has been sent.
 */
static bool i2s_frame_time(int64_t frame, uint32_t sr, uint32_t bits,
                           int64_t *us) {
  uint32_t descs, underruns;
  int64_t lastSentUs;
  i2s_timing_get(&descs, &underruns, &lastSentUs);
  if (descs == 0) {
    return false;
  }
  // on_sent fired at lastSentUs, after (descs - underruns) descriptors of
  // written frames; the frames still in the I2S FIFO then come out first
  int64_t framesSent =
      (int64_t)(descs - underruns) * player_dma_pcm_frames_per_descriptor();
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
  (void)bits;
  int64_t leadFrames = 0;
#else
  int64_t leadFrames = (bits == 16) ? I2S_TX_LEAD_FRAMES_16BIT : 0;
#endif
  *us = lastSentUs + ((frame - framesSent + leadFrames) * 1000000LL) / (int64_t)sr;
  return true;
}

/**
 * True when the DMA got ahead of the writes: the descriptor it plays now was
 * not completely written. It then plays a buffer that is still being filled
 * (zeros and stale audio), and the frames written into it after that go out
 * one ring later. The queue overflow that counts an underrun fires only if
 * the task is still late one descriptor later: the buffer being filled stays
 * claimed, so the descriptor that finishes first goes to the free queue as
 * usual. The output ends up off by an arbitrary amount (2-16 ms measured with
 * the task stalled for 25-40 ms) while i2s_frame_time() still counts every
 * descriptor as written audio, so the sync loop can't see it. `written`
 * counts frames as i2s_frame_time() does.
 */
static bool i2s_starved(uint64_t written) {
  uint32_t descs, underruns;
  int64_t lastSentUs;
  i2s_timing_get(&descs, &underruns, &lastSentUs);
  if (descs == 0) {
    return false;
  }
  // descriptors done plus the one playing now, all with written frames
  return (uint64_t)(descs - underruns + 1) *
             player_dma_pcm_frames_per_descriptor() >
         written;
}

#if CONFIG_SNAPCLIENT_DAC_DELAY_MARKER && !CONFIG_AUDIO_HAL_SPDIF_OUTPUT
#include "driver/gpio.h"
// Test aid (test/dacdelay): with a click stream, pulse a GPIO at the time the
// player computed for each click frame to leave the I2S pin. The time from
// the pulse to the click at the DAC output is the DAC's delay.
static esp_timer_handle_t markerTimer = NULL;
static volatile int64_t markerTargetUs = 0;
static volatile bool markerHigh = false;

static void marker_cb(void *arg) {
  if (markerHigh) {
    gpio_set_level(CONFIG_SNAPCLIENT_DAC_DELAY_MARKER_GPIO, 0);
    markerHigh = false;
    return;
  }
  // woken a little early; spin to the exact time
  while (esp_timer_get_time() < markerTargetUs) {
  }
  gpio_set_level(CONFIG_SNAPCLIENT_DAC_DELAY_MARKER_GPIO, 1);
  markerHigh = true;
  esp_timer_start_once(markerTimer, CONFIG_SNAPCLIENT_DAC_DELAY_MARKER_PULSE_US);
}

static void marker_init(void) {
  if (markerTimer != NULL) {
    return;
  }
  gpio_reset_pin(CONFIG_SNAPCLIENT_DAC_DELAY_MARKER_GPIO);
  gpio_set_direction(CONFIG_SNAPCLIENT_DAC_DELAY_MARKER_GPIO, GPIO_MODE_OUTPUT);
  gpio_set_level(CONFIG_SNAPCLIENT_DAC_DELAY_MARKER_GPIO, 0);
  const esp_timer_create_args_t args = {.callback = marker_cb, .name = "dacmark"};
  ESP_ERROR_CHECK(esp_timer_create(&args, &markerTimer));
  ESP_LOGW(TAG, "DAC delay marker on GPIO%d (test option)",
           CONFIG_SNAPCLIENT_DAC_DELAY_MARKER_GPIO);
}

// buf is about to be written to I2S, its first frame is frame firstFrame of
// this playback. Schedules a pulse for the first click (left sample beyond
// +-4096, 16-bit stereo) in it, one pending at a time. 32-bit reads: the
// buffer may be in IRAM.
static void marker_scan(const void *buf, size_t bytes, int64_t firstFrame,
                        uint32_t sr, uint32_t bits, int64_t leadFrames) {
  if (markerTimer == NULL || bits != 16 || markerHigh ||
      esp_timer_is_active(markerTimer)) {
    return;
  }
  const volatile uint32_t *w = (const volatile uint32_t *)buf;
  for (size_t j = 0; j < bytes / 4; j++) {
    int16_t left = (int16_t)(w[j] & 0xffff);
    if (left > 4096 || left < -4096) {
      uint32_t descs, underruns;
      int64_t lastSentUs;
      i2s_timing_get(&descs, &underruns, &lastSentUs);
      if (descs == 0) {
        return;
      }
      int64_t framesSent = (int64_t)(descs - underruns) * i2sDmaBufMaxLen;
      int64_t t = lastSentUs +
                  ((firstFrame + (int64_t)j - framesSent + leadFrames) *
                   1000000LL) / (int64_t)sr;
      int64_t wait = t - esp_timer_get_time() - 300;
      if (wait > 0) {
        markerTargetUs = t;
        esp_timer_start_once(markerTimer, wait);
      }
      return;
    }
  }
}
#endif

// RESYNCING HARD 1/2 lines: at most one per second, shared by both. While
// catching up, hard resyncs come ~70 times per second; each line blocks this
// high-priority task ~12 ms on the UART, and the Wi-Fi and heap queries in it
// ran on every resync. Based on #234 by W-Floyd.
#define RESYNC_LOG_INTERVAL_US 1000000LL

static int64_t resyncLogLastUs = 0;
static uint32_t resyncLogSuppressed = 0;
// wire chunks skipped as too late, see player_chunk_too_late()
static uint32_t lateSkipped = 0;

/**
 * True if a RESYNCING HARD (or late chunk) line may be printed now; then
 * *suppressed is the number of lines skipped since the last one. Otherwise
 * counts this one as skipped. Called from the player and the http task; a
 * race only shifts a line, so no lock.
 */
static bool resync_log_due(uint32_t *suppressed) {
  int64_t now = esp_timer_get_time();
  if ((resyncLogLastUs != 0) &&
      (now - resyncLogLastUs < RESYNC_LOG_INTERVAL_US)) {
    resyncLogSuppressed++;
    return false;
  }
  resyncLogLastUs = now;
  *suppressed = resyncLogSuppressed;
  resyncLogSuppressed = 0;
  return true;
}

// Whether tx_chan runs. IDF has no call to read a channel's state, and
// i2s_channel_enable()/i2s_channel_disable() log an error when the channel
// already is in that state. Callers here disable without knowing (resync,
// exit, before a restart), so the wrappers below skip calls that would fail.
i2s_std_gpio_config_t pin_config0;
i2s_port_t i2sNum;

/**
 *
 */
static esp_err_t my_i2s_channel_disable(i2s_chan_handle_t handle) {
  if (handle == NULL || !i2sEnabled) {
    return ESP_OK;
  }
  // stopped afterwards either way: on an error it wasn't running
  i2sEnabled = false;
  return i2s_channel_disable(handle);
}

/**
 *
 */
static esp_err_t my_i2s_channel_enable(i2s_chan_handle_t handle) {
  if (handle == NULL || i2sEnabled) {
    return ESP_OK;
  }
  esp_err_t err = i2s_channel_enable(handle);
  // only on success: a stale "running" would skip every later enable
  i2sEnabled = (err == ESP_OK);
  return err;
}

/**
 * Median of n (1..I2S_START_SAMPLES) values; v is left unchanged
 */
#define I2S_START_SAMPLES 15
static int64_t median_i64(const int64_t *v, int n) {
  int64_t s[I2S_START_SAMPLES];
  for (int i = 0; i < n; i++) {
    int j = i;
    for (; j > 0 && s[j - 1] > v[i]; j--) {
      s[j] = s[j - 1];
    }
    s[j] = v[i];
  }
  return s[n / 2];
}

/**
 * Start I2S on silence: fill the DMA ring with zeros (it may still hold data
 * from the last playback) and enable the channel. Afterwards the caller
 * writes more silence until the first audio frame comes out at the right
 * time (see i2s_frame_time()). Returns the frames preloaded.
 */
static int64_t i2s_start_silent(i2s_chan_handle_t tx, size_t frameBytes) {
  my_i2s_channel_disable(tx);
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
  (void)frameBytes;
  const uint32_t totalFrames = player_dma_frames();
  uint32_t preloadedFrames = 0;
  spdif_encoder_reset(&spdifEncoder);
  while (preloadedFrames < totalFrames) {
    size_t frames = totalFrames - preloadedFrames;
    if (frames > sizeof(i2sSilence) / SPDIF_ENCODER_PCM_FRAME_BYTES) {
      frames = sizeof(i2sSilence) / SPDIF_ENCODER_PCM_FRAME_BYTES;
    }
    size_t bytesWritten = 0;
    esp_err_t err =
        player_write_pcm(i2sSilence, frames * SPDIF_ENCODER_PCM_FRAME_BYTES,
                         &bytesWritten, true, 0);
    if (err != ESP_OK ||
        bytesWritten != frames * SPDIF_ENCODER_PCM_FRAME_BYTES) {
      ESP_LOGE(TAG, "Failed to preload S/PDIF silence");
      return -1;
    }
    preloadedFrames += frames;
  }
  i2s_timing_reset();
  my_i2s_channel_enable(tx);
  return preloadedFrames;
#else
  size_t total = 0;
  size_t loaded;
  // The ring needn't be a multiple of sizeof(i2sSilence): the channel is
  // disabled, so the preload starts at descriptor 0, copies across descriptor
  // boundaries and stops when all descriptors are full. The call that loads
  // less than asked (or 0) ends the loop, and total is the whole ring, a whole
  // number of frames. Frames split between two calls are zeros anyway.
  do {
    loaded = 0;
    if (i2s_channel_preload_data(tx, i2sSilence, sizeof(i2sSilence),
                                 &loaded) != ESP_OK) {
      break;
    }
    total += loaded;
  } while (loaded == sizeof(i2sSilence));
  i2s_timing_reset();
  my_i2s_channel_enable(tx);
  return (int64_t)(total / frameBytes);
#endif
}

/**
 * This is a dirty hack to ensure smooth audio output without pops/clicks.
 * It was originally developed to suppress es8388 noise between channel
 * initialization and enabling. But the root cause of the noise was eliminated
 * in es8388 driver. However: this function is still useful to suppress
 * pops/clicks, typically when "pcm chunk queue not created" happens. It streams
 * silence to I2S before starting actual audio playback. It's unclear, why this
 * works, but it does.
 */
#if !CONFIG_AUDIO_HAL_SPDIF_OUTPUT
static void ensure_noiseless(i2s_chan_handle_t tx) {
  // We only need to prime I2S once
  static bool i2s_primed = false;
  if (i2s_primed) {
    return;
  }
  i2s_primed = true;

  ESP_LOGI(TAG, "Priming I2S with silence to avoid noise");
  // enabling I2S channel stops noise
  my_i2s_channel_enable(tx);

  // This could be adjusted size according to sample rate, bits, channels
  size_t silence_size = 44100 * 2 * 2 / 10;
  size_t total_written = 0;

  // Write silence
  // While this is not required to stop noise, it somehow prevents pops later.
  while (total_written < silence_size) {
    size_t bytes_written = 0;
    size_t len = silence_size - total_written;
    if (len > sizeof(i2sSilence)) {
      len = sizeof(i2sSilence);
    }

    if (i2s_channel_write(tx, i2sSilence, len, &bytes_written,
                          pdMS_TO_TICKS(200)) != ESP_OK ||
        bytes_written == 0) {
      break;
    }
    total_written += bytes_written;
  }

  // Wait for DMA to flush
  vTaskDelay(pdMS_TO_TICKS(150));

  ESP_LOGI(TAG, "Audio path primed with %d bytes of silence", total_written);

  // Disable I2S channel again. Leaving it enabled may cause pops later.
  my_i2s_channel_disable(tx);
}
#endif

/**
 *
 */
static esp_err_t player_setup_i2s(playerSetting_t *setting, bool lock) {

  if (lock_i2s != NULL && lock) {
    if (lock_i2s(true, pdMS_TO_TICKS(10)) != pdTRUE) {
      return -1;
    }
  }

  // ensure save setting
  int32_t sr = setting->sr;
  if (sr == 0) {
    sr = 44100;
  }

  // ensure save setting
  int bits = setting->bits;
  if (bits == 0) {
    bits = I2S_DATA_BIT_WIDTH_16BIT;
  }

#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
  if (setting->ch != 2 || bits != I2S_DATA_BIT_WIDTH_16BIT ||
      !spdif_encoder_supports_rate((uint32_t)sr)) {
    ESP_LOGE(TAG,
             "S/PDIF output supports stereo 16-bit PCM at 32, 44.1, 48, 88.2 "
             "and 96 kHz only (got %d ch, %d bits, %ld Hz)",
             setting->ch, bits, (long)sr);
    if (lock_i2s != NULL && lock) {
      lock_i2s(false, 0);
    }
    return ESP_ERR_NOT_SUPPORTED;
  }
  const uint32_t i2sSampleRate = (uint32_t)sr * 2U;
  i2sDmaBufCnt = I2S_DMA_DESC_NUM;
  i2sDmaBufMaxLen = SPDIF_DMA_DESC_I2S_FRAMES;
#else
  const uint32_t i2sSampleRate = (uint32_t)sr;
  // Fixed DMA size for every codec and chunk size; sample insertion
  // adds or drops a frame at the chunk boundaries.
  i2sDmaBufCnt = I2S_DMA_DESC_NUM;
  i2sDmaBufMaxLen = I2S_DMA_DESC_FRAMES;
#endif

  if (tx_chan) {
    my_i2s_channel_disable(tx_chan);
    i2s_del_channel(tx_chan);
    tx_chan = NULL;
  }

  i2s_chan_config_t tx_chan_cfg = {
      .id = i2sNum,
      .role = I2S_ROLE_MASTER,
      .dma_desc_num = i2sDmaBufCnt,
      .dma_frame_num = i2sDmaBufMaxLen,
      .auto_clear = true,
  };
  esp_err_t err = i2s_new_channel(&tx_chan_cfg, &tx_chan, NULL);
  if (err != ESP_OK) {
    goto fail;
  }

  ESP_LOGI(TAG,
           "player_setup_i2s: dma_buf_len is %lu, dma_buf_count is %lu, "
           "sample rate: %lu, bits: %d",
           (unsigned long)i2sDmaBufMaxLen, (unsigned long)i2sDmaBufCnt,
           (unsigned long)i2sSampleRate, bits);

  i2s_std_clk_config_t i2s_clkcfg = I2S_STD_CLK_DEFAULT_CONFIG(i2sSampleRate);

#if CONFIG_SNAPCLIENT_I2S_CLK_APLL
  // per board, see the Kconfig help: a jittery MCLK from the default PLL disturbs the Wi-Fi of
  // some boards (LyraT 4.3 at 48 kHz)
  i2s_clkcfg.clk_src = I2S_CLK_SRC_APLL;
#else
  i2s_clkcfg.clk_src = I2S_CLK_SRC_DEFAULT;
#endif
  ESP_LOGI(TAG, "player_setup_i2s: I2S clock %s",
           i2s_clkcfg.clk_src == I2S_CLK_SRC_DEFAULT ? "default (PLL)" : "APLL");

  // Please set the mclk_multiple to I2S_MCLK_MULTIPLE_384
  // while using 24 bits data width Otherwise the sample rate
  // might be imprecise since the BCLK division is not a integer
  if (bits > I2S_DATA_BIT_WIDTH_16BIT) {
    i2s_clkcfg.mclk_multiple = I2S_MCLK_MULTIPLE_384;
  }

  i2s_std_config_t tx_std_cfg = {
      .clk_cfg = i2s_clkcfg,
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
      .slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT,
                                                  I2S_SLOT_MODE_STEREO),
      .gpio_cfg =
          {
              .mclk = I2S_GPIO_UNUSED,
              .bclk = I2S_GPIO_UNUSED,
              .ws = I2S_GPIO_UNUSED,
              .dout = pin_config0.dout,
              .din = I2S_GPIO_UNUSED,
              .invert_flags =
                  {
                      .mclk_inv = false,
                      .bclk_inv = false,
                      .ws_inv = false,
                  },
          },
#else
#if CONFIG_I2S_USE_MSB_FORMAT
      .slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(bits, I2S_SLOT_MODE_STEREO),
#else
      .slot_cfg =
          I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(bits, I2S_SLOT_MODE_STEREO),
#endif
      .gpio_cfg = pin_config0,
#endif
  };
#if CONFIG_I2S_SLOT_32BIT
  // MA120X0P (and similar) only support 32-bit or 24-bit BCLK frames.
  // Override slot width so the ESP32 sends 32 BCLK pulses per channel;
  // 16-bit samples are zero-padded by the IDF automatically.
  tx_std_cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_32BIT;
#endif

  // allocates the DMA buffers
  err = i2s_channel_init_std_mode(tx_chan, &tx_std_cfg);
  if (err != ESP_OK) {
    goto fail;
  }
#if CONFIG_SNAPCLIENT_DAC_DELAY_MARKER && !CONFIG_AUDIO_HAL_SPDIF_OUTPUT
  marker_init();
#endif

  i2s_event_callbacks_t i2sCbs = {
      .on_sent = i2s_on_sent,
      .on_send_q_ovf = i2s_on_send_q_ovf,
  };
  err = i2s_channel_register_event_callback(tx_chan, &i2sCbs, NULL);
  if (err != ESP_OK) {
    goto fail;
  }
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
  spdif_encoder_init(&spdifEncoder, (uint32_t)sr);
#else
  // This prevents pops/clicks on some I2S codecs
  ensure_noiseless(tx_chan);
#endif

  // my_i2s_channel_enable(tx_chan);

  return 0;

fail:
  // Out of RAM for the DMA buffers if the pcm pool took too much: no abort,
  // main frees the pool (player_take_start_no_mem())
  ESP_LOGE(TAG, "player_setup_i2s: %s, %u B free", esp_err_to_name(err),
           heap_caps_get_free_size(MALLOC_CAP_8BIT));
  if (err == ESP_ERR_NO_MEM) {
    playerStartNoMem = true;
  }
  if (tx_chan != NULL) {
    i2s_del_channel(tx_chan);
    tx_chan = NULL;
  }
  if (lock_i2s != NULL && lock) {
    lock_i2s(false, 0);
  }

  return -1;
}

/**
 * ensure this is called after http_task was killed!
 */
int deinit_player(void) {
  int ret = 0;

  // must disable i2s before stopping player task or it will hang
  my_i2s_channel_disable(tx_chan);

  //don't take playerStateMux here, otherwise we might block player task from stopping
  //if (playerStateMux != NULL) {
  //  xSemaphoreTake(playerStateMux, pdMS_TO_TICKS(10000));
  //}

  stop_player_task();
  //wait max 10s for task to stop itself
  for(int i = 0; i< 100; i++) {
    if (playerStarted) {
      vTaskDelay(pdMS_TO_TICKS(100));
    } else {
      break;
    }
  }

  // the player task itself stays: its stack and TCB are static, and
  // init_player() creates it only once
  if (playerStarted) {
    ESP_LOGE(TAG, "player task didn't stop");
  }

  if (tx_chan) {
    i2s_del_channel(tx_chan);
    tx_chan = NULL;
  }
  if (lock_i2s != NULL) {
    lock_i2s(false, 0);
  }

  if (playerStateMux != NULL) {
    vSemaphoreDelete(playerStateMux);
    playerStateMux = NULL;
  }
  if (snapcastSettingQueueHandle != NULL) {
    // delete the queue
    vQueueDelete(snapcastSettingQueueHandle);
    snapcastSettingQueueHandle = NULL;
  }
  pcm_pool_flush();

  if (latencyBufSemaphoreHandle != NULL) {
    vSemaphoreDelete(latencyBufSemaphoreHandle);
    latencyBufSemaphoreHandle = NULL;
  }

  if (latencyBufFullSemaphoreHandle != NULL) {
    vSemaphoreDelete(latencyBufFullSemaphoreHandle);
    latencyBufFullSemaphoreHandle = NULL;
  }


#if CONFIG_PM_ENABLE
  if (player_pm_lock_handle) {
    esp_pm_lock_delete(player_pm_lock_handle);
    player_pm_lock_handle = NULL;
  }
#endif

  ESP_LOGI(TAG, "deinit player done");

  return ret;
}

void player_set_event_cb(player_event_cb_t cb) { event_cb = cb; }

static void player_event(player_event_t event, int64_t value) {
  player_event_cb_t cb = event_cb;
  if (cb != NULL) {
    cb(event, value);
  }
}

void call_state_cb(void) {
  if (state_cb != NULL) {
    xSemaphoreTake(playerStateMux, portMAX_DELAY);
    bool paused = playerPaused;
    xSemaphoreGive(playerStateMux);
    state_cb(paused);
  }
}

/**
 *  call before http task creation!
 */
int init_player(i2s_std_gpio_config_t pin_config0_, i2s_port_t i2sNum_, void (*set_mute_cb)(bool), void (*cb)(bool), bool (*lock)(bool, TickType_t)) {
  if (set_mute_cb == NULL) {
    ESP_LOGE(TAG, "set_mute_cb is NULL");
    return -1;
  }

  audio_set_mute = set_mute_cb;
  state_cb = cb; // can be NULL
  lock_i2s = lock; // can be NULL


  deinit_player();

  pin_config0 = pin_config0_;
  i2sNum = i2sNum_;

  // create message queue to inform task of changed settings
  snapcastSettingQueueHandle = xQueueCreate(1, sizeof(playerSetting_t));
  if (snapcastSettingQueueHandle == NULL) {
    ESP_LOGE(TAG, "Failed to create snapcast settings queue");
    return -1;
  }

  if (playerStateMux == NULL) {
    playerStateMux = xSemaphoreCreateMutex();
    xSemaphoreGive(playerStateMux);
  }


  // create semaphore for time diff buffer to server
  if (latencyBufSemaphoreHandle == NULL) {
    latencyBufSemaphoreHandle = xSemaphoreCreateMutex();
  }

  if (latencyBufFullSemaphoreHandle == NULL) {
    latencyBufFullSemaphoreHandle = xSemaphoreCreateBinary();
  }
  xSemaphoreTake(latencyBufFullSemaphoreHandle, 0);

#if USE_TIMEFILTER
  // init Kalmann time filter
  TIMEFILTER_Init(&latencyTimeFilter, 0.01, 0.0, 1.001, 0.75, 100, 2.0);
#else
  // init diff buff median filter
  latencyMedianFilter.numNodes = LATENCY_MEDIAN_FILTER_LEN;
  latencyMedianFilter.medianBuffer = latencyMedianLong;
  reset_latency_buffer();
#endif
  shortMedianFilter.numNodes = SHORT_BUFFER_LEN;
  shortMedianFilter.medianBuffer = shortMedianBuffer;
  MEDIANFILTER_Init(&shortMedianFilter);

  miniMedianFilter.numNodes = MINI_BUFFER_LEN;
  miniMedianFilter.medianBuffer = miniMedianBuffer;
  MEDIANFILTER_Init(&miniMedianFilter);

#if CONFIG_PM_ENABLE
  esp_pm_lock_create(ESP_PM_APB_FREQ_MAX, 0, "player", &player_pm_lock_handle);
  #endif
#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
  static bool sleepCbRegistered = false;
  if (!sleepCbRegistered) {
    esp_pm_sleep_cbs_register_config_t cbs = {.exit_cb = light_sleep_exit_cb};
    sleepCbRegistered = (esp_pm_light_sleep_register_cbs(&cbs) == ESP_OK);
  }
#endif

  if (playerStartSem == NULL) {
    playerStartSem = xSemaphoreCreateBinaryStatic(&playerStartSemBuf);
  }
  if (playerTaskHandle == NULL) {
    playerTaskHandle = xTaskCreateStaticPinnedToCore(
        player_task, "player", PLAYER_TASK_STACK, NULL, SYNC_TASK_PRIORITY,
        playerTaskStack, &playerTaskTcb, SYNC_TASK_CORE_ID);
  }

  ESP_LOGI(TAG, "init player done");

  return 0;
}

void player_hold_start(bool hold) { playerStartHeld = hold; }

/**
 * call to start the player task
 */
int start_player() {
  if (xSemaphoreTake(playerStateMux, 0) != pdTRUE) {
    // shutdown in progress, don't start player
    return -1;
  }
  if (playerStarted || playerPaused){
      xSemaphoreGive(playerStateMux);
      return -1;
  }
  // after a start without RAM, wait until main has freed the pool
  if (scSet == NULL || !(( scSet->buf_ms > 0) && (scSet->chkInFrames > 0)) ||
      !pcm_pool_ready() || playerStartNoMem || playerStartHeld) {
      xSemaphoreGive(playerStateMux);
      return -1;
  }
  playerStarted = true;
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT && \
    CONFIG_AUDIO_HAL_SPDIF_KEEPALIVE_SECONDS != 0
  spdifKeepaliveAfterStop = false;
#endif
  int ret = 0;

  ret = player_setup_i2s(scSet, true);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "player_setup_i2s failed: %d", ret);
    playerStarted = false;
    xSemaphoreGive(playerStateMux);
    return -1;
  }
  xSemaphoreGive(playerStateMux);

  // Start the time filter over if the chip light-slept since the last start.
  // With the player's PM lock released (and no other lock held, e.g. Wi-Fi
  // without power save or the internal EMAC) the CPU drops to min_freq and
  // light-sleeps, and esp_timer then runs off the server (ESP32, IDF 5.5.5):
  // about -2070 ppm with the internal RC as RTC clock, -1160 ppm with an
  // external 32 kHz crystal and +520 ppm with the internal 8 MHz oscillator /
  // 256; ~1000 ppm over SPI Ethernet (W5500). With the PM lock taken again the
  // rate is back to normal. The filter is set up with drift_process_std_dev =
  // 0 (drift taken as constant). Without the reset playback started up to
  // 75 ms off and needed 4-22 hard resyncs. Without light sleep (playing, a
  // stream change, Ethernet over the EMAC) the estimate stays within 40 us,
  // so the refill (~0.7 s) is skipped there.
  bool reset = false;
  const char *why = "";
#if USE_TIMEFILTER
  double drift = 0;
  if (xSemaphoreTake(latencyBufSemaphoreHandle, pdMS_TO_TICKS(100)) ==
      pdTRUE) {
    drift = latencyDrift;
    xSemaphoreGive(latencyBufSemaphoreHandle);
  }
#endif
#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
  uint32_t sleptUs = lightSleepUs;
  lightSleepUs = 0;
  if (sleptUs > LIGHT_SLEEP_RESET_US) {
    reset = true;
    why = "light sleep while idle";
  }
  ESP_LOGI(TAG, "light sleep since the last start: %lu ms",
           (unsigned long)(sleptUs / 1000));
#else
  // Without the light sleep callbacks: after an idle phase with Wi-Fi power
  // save (or the first start), or when the filter learned a drift far beyond
  // what two crystals differ by (SPI Ethernet).
  static uint32_t idlePsCount = UINT32_MAX;
  uint32_t psCount = wifi_idle_power_save_count();
  if (wifi_idle_power_save() && (psCount != idlePsCount)) {
    reset = true;
    why = "Wi-Fi power save while idle";
  }
  idlePsCount = psCount;
#if USE_TIMEFILTER
  if (!reset && fabs(drift) > IDLE_DRIFT_RESET) {
    reset = true;
    why = "drift learned while idle";
  }
#endif
#endif
  if (reset) {
#if USE_TIMEFILTER
    ESP_LOGI(TAG, "reset Latency buffer (%s, drift %.0f ppm)", why,
             drift * 1e6);
#else
    ESP_LOGI(TAG, "reset Latency buffer (%s)", why);
#endif
    while (reset_latency_buffer() < 0) {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }
#if USE_TIMEFILTER
  else {
    ESP_LOGI(TAG, "keep Latency buffer (drift %.0f ppm)", drift * 1e6);
  }
#endif

#if CONFIG_PM_ENABLE
  esp_pm_lock_acquire(player_pm_lock_handle);
#endif

  ESP_LOGI(TAG, "Start player_task");

  // The new task starts from the current settings in scSet. A setting still
  // queued was sent to the previous task while it was stopping (e.g. 44.1 kHz
  // before a switch to 48 kHz); applied now it would set I2S to the old rate.
  xQueueReset(snapcastSettingQueueHandle);

  // a stop request from while no playback ran must not end this one
  xTaskNotifyStateClearIndexed(playerTaskHandle, 1);
  ulTaskNotifyValueClearIndexed(playerTaskHandle, 1, UINT32_MAX);
  xSemaphoreGive(playerStartSem);

  call_state_cb();
  ESP_LOGI(TAG, "start player done");

  return 0;
}

static void player_request_stop(bool keepalive) {
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT && \
    CONFIG_AUDIO_HAL_SPDIF_KEEPALIVE_SECONDS != 0
  spdifKeepaliveAfterStop = keepalive;
#else
  (void)keepalive;
#endif
  if (playerTaskHandle != NULL) {
    xTaskNotifyGiveIndexed(playerTaskHandle, 1);
  }
}

void pause_player(bool pause) {
  xSemaphoreTake(playerStateMux, portMAX_DELAY);
  if (pause != playerPaused) {
    playerPaused = pause;
    xSemaphoreGive(playerStateMux);
    if (pause) {
      player_request_stop(true);
    }
    call_state_cb();  // notify state change, e.g. for http task to send pcm
  } else {
    xSemaphoreGive(playerStateMux);
  }
}

bool player_take_start_no_mem(void) {
  if (!playerStartNoMem) {
    return false;
  }
  playerStartNoMem = false;

  return true;
}

void stop_player_task() { player_request_stop(false); }

void stop_player_task_keepalive(void) { player_request_stop(true); }

bool player_wait_spdif_hold(void) {
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT && \
    CONFIG_AUDIO_HAL_SPDIF_KEEPALIVE_SECONDS != 0
  for (int i = 0; i < 500; i++) {
    xSemaphoreTake(playerStateMux, portMAX_DELAY);
    bool requested = playerStarted && spdifKeepaliveAfterStop;
    bool holding = requested && spdifHolding;
    xSemaphoreGive(playerStateMux);
    if (holding) {
      return true;
    }
    if (!requested) {
      return false;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  ESP_LOGW(TAG, "player did not enter S/PDIF hold");
#endif
  return false;
}

#if USE_TIMEFILTER
/**
 *
 */
// Round-trip gate for time samples while the filter fills. A reply that sat
// in a queue (bufferbloat, an AP buffering for a sleeping station) arrives
// seconds late and measures the offset up to rtt/2 off. While the filter is
// full the Kalman gain already weights such a sample down to nothing, but
// while it fills, a burst of them sets the offset and drift seconds off and
// fills it in no time (seen: 4 s and 1.6 s offset jumps, 5-11 s round
// trips). So while filling, a sample counts only if its round trip is close
// to the lowest one of the last 30-60 s.
#define RTT_GATE_WINDOW_US 30000000LL
#define RTT_GATE_FACTOR 2
#define RTT_GATE_SLACK_US 20000LL

// Load gate (once the filter is full): a sample counts only if its round trip
// is close to the quiet round trip of the last hour. Under Wi-Fi load the AP's
// queue delays the replies more than the requests, so the offset of such
// samples is off by part of the excess. The limit adapts to the network:
//   floor  = 5th percentile of the round trips of the last hour
//   spread = median - 5th percentile in the quietest 10 min bucket (lowest
//            5th percentile, at least RTT_PCT_MIN_N samples)
//   limit  = floor + max(RTT_PCT_K * spread, RTT_PCT_MIN_US)
// If nothing passed for RTT_PCT_HOLD_US, the lowest round trip sample of that
// time goes in, so the filter keeps following the clock drift.
// If nothing passed for RTT_PCT_RESET_US, the path itself got slower (another
// AP, another route): the older buckets are dropped and the floor is learned
// again. Round trips over ~8 ms (beyond the histogram) leave the gate open.
// RAM: 6 x 64 x 2 B histogram + 128 B scratch.
#ifndef RTT_PCT_GATE
#define RTT_PCT_GATE 1
#endif
#define RTT_PCT_BIN_US 125
#define RTT_PCT_BINS 64              // 0-8 ms, the last bin takes the rest
#define RTT_PCT_BUCKET_US 600000000LL  // 10 min
#define RTT_PCT_BUCKETS 6              // one hour
#define RTT_PCT_MIN_N 60
#define RTT_PCT_K 2
#define RTT_PCT_MIN_US 200
#define RTT_PCT_HOLD_US 10000000LL     // 10 s
#define RTT_PCT_RESET_US 900000000LL   // 15 min

static int64_t rttMinCur = INT64_MAX, rttMinPrev = INT64_MAX;
static int64_t rttBucketStart = INT64_MIN / 2;
static int64_t filterMaxRtt = 0;  // largest round trip in the filling filter

// lowest round trip of the current and the previous 30 s bucket
static int64_t rtt_window_min(int64_t rtt, int64_t now) {
  if (now - rttBucketStart >= RTT_GATE_WINDOW_US) {
    rttMinPrev =
        (now - rttBucketStart < 2 * RTT_GATE_WINDOW_US) ? rttMinCur : INT64_MAX;
    rttMinCur = INT64_MAX;
    rttBucketStart = now;
  }
  if (rtt < rttMinCur) rttMinCur = rtt;
  return (rttMinCur < rttMinPrev) ? rttMinCur : rttMinPrev;
}

static bool latency_filter_full(void) {
#if LATENCY_TIME_FILTER_USE_STD
  // Stays full until the filter is reset: with the drift still uncertain
  // the offset uncertainty grows again over the first 1 s gaps (292 -> 882 us
  // measured), which would drop back to fast sync.
  static bool full = false;
  if (!TIMEFILTER_isFull(&latencyTimeFilter, LATENCY_TIME_FILTER_MIN_SAMPLES)) {
    full = false;
  } else if (latencyTimeFilter.offset_covariance_ <
             (double)LATENCY_TIME_FILTER_MAX_STD_US *
                 LATENCY_TIME_FILTER_MAX_STD_US) {
    full = true;
  }
  return full;
#else
  return TIMEFILTER_isFull(&latencyTimeFilter, LATENCY_TIME_FILTER_FULL);
#endif
}

#if RTT_PCT_GATE
static uint16_t rttHist[RTT_PCT_BUCKETS][RTT_PCT_BINS];
static int64_t rttHistStart = INT64_MIN / 2;
static int rttHistIdx = 0;

// p-th percentile (0-100) of a histogram in us, linear within the bin
static int32_t hist_pct(const uint16_t *h, uint32_t n, int p) {
  uint32_t target = (n * p + 50) / 100, c = 0;
  for (int i = 0; i < RTT_PCT_BINS; i++) {
    if (h[i] && c + h[i] >= target) {
      return i * RTT_PCT_BIN_US +
             (int32_t)((target - c) * RTT_PCT_BIN_US / h[i]);
    }
    c += h[i];
  }
  return RTT_PCT_BINS * RTT_PCT_BIN_US;
}

// true: leave the sample out (it was queued).
// *value, *max_error and *now may be replaced by a held sample.
static bool rtt_pct_gate(int64_t *value, int64_t *max_error, int64_t *time) {
  const int64_t now = *time;
  static int64_t lastAccepted = 0, lastPass = 0;
  static int64_t bestRtt = INT64_MAX, bestValue, bestErr, bestTime;
  const int64_t rtt = 2 * *max_error;

  if (now - rttHistStart >= RTT_PCT_BUCKET_US) {
    rttHistIdx = (rttHistIdx + 1) % RTT_PCT_BUCKETS;
    memset(rttHist[rttHistIdx], 0, sizeof(rttHist[0]));
    rttHistStart = now;
  }
  int bin = rtt / RTT_PCT_BIN_US;
  if (bin >= RTT_PCT_BINS) bin = RTT_PCT_BINS - 1;
  if (bin < 0) bin = 0;
  if (rttHist[rttHistIdx][bin] < UINT16_MAX) rttHist[rttHistIdx][bin]++;

  if (!latency_filter_full()) {
    lastAccepted = lastPass = now;
    bestRtt = INT64_MAX;
    return false;
  }
  if (now - lastPass >= RTT_PCT_RESET_US) {
    for (int b = 0; b < RTT_PCT_BUCKETS; b++) {
      if (b != rttHistIdx) memset(rttHist[b], 0, sizeof(rttHist[0]));
    }
    lastPass = now;
    ESP_LOGW(TAG, "RTTGATE: nothing passed for %lld s, floor reset",
             (long long)(RTT_PCT_RESET_US / 1000000));
  }

  // static: the caller (http task) may have only 4 KB of stack
  static uint16_t all[RTT_PCT_BINS];
  memset(all, 0, sizeof(all));
  uint32_t nAll = 0;
  int32_t qP5 = INT32_MAX, qSpread = 0;
  for (int b = 0; b < RTT_PCT_BUCKETS; b++) {
    uint32_t n = 0;
    for (int i = 0; i < RTT_PCT_BINS; i++) {
      uint32_t sum = all[i] + rttHist[b][i];
      all[i] = sum > UINT16_MAX ? UINT16_MAX : sum;
      n += rttHist[b][i];
    }
    if (n >= RTT_PCT_MIN_N) {
      int32_t p5 = hist_pct(rttHist[b], n, 5);
      if (p5 < qP5) {
        qP5 = p5;
        qSpread = hist_pct(rttHist[b], n, 50) - p5;
      }
    }
  }
  for (int i = 0; i < RTT_PCT_BINS; i++) nAll += all[i];
  int32_t margin = RTT_PCT_K * qSpread;
  if (margin < RTT_PCT_MIN_US) margin = RTT_PCT_MIN_US;
  const int32_t floorUs = hist_pct(all, nAll, 5);
  const int64_t limit = floorUs + margin;

  // once a minute: what the gate did (with SYNCDIAG on, else debug level)
  static uint32_t nAcc, nHeld, nFb;
  static int64_t lastLog = 0;
  if (now - lastLog >= 60000000LL) {
#if CONFIG_SNAPCLIENT_SYNC_DIAG
    ESP_LOGI(TAG, "RTTGATE: floor %ld spread %ld limit %lld acc %lu held %lu fb %lu",
             (long)floorUs, (long)qSpread, (long long)limit, (unsigned long)nAcc,
             (unsigned long)nHeld, (unsigned long)nFb);
#else
    ESP_LOGD(TAG, "RTTGATE: floor %ld spread %ld limit %lld acc %lu held %lu fb %lu",
             (long)floorUs, (long)qSpread, (long long)limit, (unsigned long)nAcc,
             (unsigned long)nHeld, (unsigned long)nFb);
#endif
    nAcc = nHeld = nFb = 0;
    lastLog = now;
  }

  // a limit in the last bin means round trips beyond the histogram (over ~8 ms):
  // there is no usable floor, so the gate stays open
  if (rtt <= limit || limit >= (RTT_PCT_BINS - 1) * RTT_PCT_BIN_US) {
    lastAccepted = lastPass = now;
    bestRtt = INT64_MAX;
    nAcc++;
    return false;
  }
  if (rtt < bestRtt) {
    bestRtt = rtt;
    bestValue = *value;
    bestErr = *max_error;
    bestTime = now;
  }
  if (now - lastAccepted >= RTT_PCT_HOLD_US) {
    // nothing passed for a while: take the least queued sample of that time
    lastAccepted = now;
    bestRtt = INT64_MAX;
    nFb++;
    *value = bestValue;
    *max_error = bestErr;
    *time = bestTime;
    return false;
  }
  nHeld++;
  return true;
}
#endif

/**
 * max_error: half the round trip. Returns 1 if the sample was left out as
 * stale, 0 if it went into the filter.
 */
int32_t player_latency_insert(int64_t newValue, int64_t max_error, int64_t time_added) {
  const int64_t rtt = 2 * max_error;
  const int64_t limit =
      RTT_GATE_FACTOR * rtt_window_min(rtt, time_added) + RTT_GATE_SLACK_US;

  if (!latency_filter_full()) {
    if (rtt > limit) {
      return 1;
    }
    if (latencyTimeFilter.count_ == 0) {
      filterMaxRtt = 0;
    } else if (filterMaxRtt > limit) {
      // the filter was filled while round trips were worse than now: its
      // samples would count as stale now, so start over
      TIMEFILTER_Reset(&latencyTimeFilter);
      filterMaxRtt = 0;
    }
    if (rtt > filterMaxRtt) filterMaxRtt = rtt;
  }

#if RTT_PCT_GATE
  if (rtt_pct_gate(&newValue, &max_error, &time_added)) {
    return 1;
  }
#endif

  TIMEFILTER_Insert(&latencyTimeFilter, newValue, max_error, time_added);
  int64_t last_update_ = latencyTimeFilter.last_update_;
  double offset_ = latencyTimeFilter.offset_;
  double drift_ = latencyTimeFilter.use_drift_ ? latencyTimeFilter.drift_ : 0.0;
  if (xSemaphoreTake(latencyBufSemaphoreHandle, pdMS_TO_TICKS(0)) == pdTRUE) {
    if (latency_filter_full()) {
      xSemaphoreGive(latencyBufFullSemaphoreHandle);
      //ESP_LOGI(TAG, "offset: %fus, diff: %lld", offset_, newValue - (uint64_t)offset_);
    }
    //else {
      // ESP_LOGI(TAG, "not full: offset: %fus, diff: %lld", offset_, newValue - (uint64_t)offset_);
    //}

    latencyToServer = offset_;
    latencyDrift = drift_;
    latencyLastUpdate = last_update_;
    //ESP_LOGI(TAG, "Timefilter: drift %f, max err %lldus, \n%lldus new val\n%fus offset", drift_, max_error, newValue, offset_);
    xSemaphoreGive(latencyBufSemaphoreHandle);
  } else {
    ESP_LOGW(TAG, "couldn't set latencyToServer = medianValue");
  }

  return 0;
}
#else
/**
 *
 */
int32_t player_latency_insert(int64_t newValue) {
  int64_t medianValue;

  medianValue = MEDIANFILTER_Insert(&latencyMedianFilter, newValue);
  if (xSemaphoreTake(latencyBufSemaphoreHandle, pdMS_TO_TICKS(0)) == pdTRUE) {
    if (MEDIANFILTER_isFull(&latencyMedianFilter, LATENCY_MEDIAN_FILTER_FULL)) {
      xSemaphoreGive(latencyBufFullSemaphoreHandle);

      //      ESP_LOGI(TAG, "(full) latency median: %lldus", medianValue);
    }
    //    else {
    //      ESP_LOGI(TAG, "(not full) latency median: %lldus", medianValue);
    //    }

    latencyToServer = medianValue;

    xSemaphoreGive(latencyBufSemaphoreHandle);
  } else {
    ESP_LOGW(TAG, "couldn't set latencyToServer = medianValue");
  }

  return 0;
}
#endif

/**
 *
 */
int32_t player_send_snapcast_setting(playerSetting_t *setting) {
  int ret;

  // the player task exists from init_player() on, so this can't depend on it
  if (scSet == NULL) {
    scSet = setting;
    ESP_LOGI(TAG,
                "got initial settings");
  } else if (playerStarted && (snapcastSettingQueueHandle != NULL)) {
    // start_player() resets the queue, so a setting sent while stopped is
    // only needed through scSet
    ret = xQueueOverwrite(snapcastSettingQueueHandle, setting);
    if (ret != pdPASS) {
      ESP_LOGE(TAG,
                "player_send_snapcast_setting: couldn't notify "
                "snapcast setting");
    } else {
                ESP_LOGI(TAG,
                "got settings and notified player_task");
    }
  }

  return pdPASS;
}

#if USE_TIMEFILTER
/**
 *
 */
int32_t reset_latency_buffer(void) {
  // init diff buff median filter
  TIMEFILTER_Reset(&latencyTimeFilter);

  if (latencyBufSemaphoreHandle == NULL) {
    ESP_LOGE(TAG, "reset_diff_buffer: latencyBufSemaphoreHandle == NULL");

    return -2;
  }
  xSemaphoreTake(latencyBufFullSemaphoreHandle, pdMS_TO_TICKS(10));
  if (xSemaphoreTake(latencyBufSemaphoreHandle, pdMS_TO_TICKS(100)) == pdTRUE) {
    latencyToServer = 0;
    latencyDrift = 0;
    latencyLastUpdate = 0;

    xSemaphoreGive(latencyBufSemaphoreHandle);
  } else {
    ESP_LOGW(TAG, "reset_diff_buffer: can't take semaphore");

    return -1;
  }

  return 0;
}

/**
 *
 */
int32_t latency_buffer_full(bool *is_full) {
  *is_full = latency_filter_full();
  return 0;
}

/**
 *
 */
int32_t get_own_diff_to_server(int64_t *tDiff, int64_t now) {
  static double lastDiff = 0;
  static double lastDrift = 0;
  static int64_t lastLastUpdate = 0;

  if (latencyBufSemaphoreHandle == NULL) {
    ESP_LOGE(TAG, "get_diff_to_server: latencyBufSemaphoreHandle == NULL");

    return -2;
  }

  double dt;
  int64_t offset;
  if (xSemaphoreTake(latencyBufSemaphoreHandle, 0) == pdFALSE) {
    dt = now - lastLastUpdate;
    offset = round(lastDiff + lastDrift * dt);
    *tDiff = offset;

     // ESP_LOGW(TAG,
     //         "get_diff_to_server: can't take semaphore. Old diff retrieved");

    return -1;
  }

  dt = now - latencyLastUpdate;
  offset = round(latencyToServer + latencyDrift * dt);

  *tDiff = offset;
  lastLastUpdate = latencyLastUpdate;
  lastDrift = latencyDrift;
  lastDiff = latencyToServer;  // store value, so we can return a value if
                               // semaphore couldn't be taken

  xSemaphoreGive(latencyBufSemaphoreHandle);

  return 0;
}

#else

/**
 *
 */
int32_t reset_latency_buffer(void) {
  xSemaphoreTake(latencyBufFullSemaphoreHandle, pdMS_TO_TICKS(10));

  // init diff buff median filter
  if (MEDIANFILTER_Init(&latencyMedianFilter) < 0) {
    ESP_LOGE(TAG, "reset_diff_buffer: couldn't init median filter long. STOP");

    return -2;
  }

  if (latencyBufSemaphoreHandle == NULL) {
    ESP_LOGE(TAG, "reset_diff_buffer: latencyBufSemaphoreHandle == NULL");

    return -2;
  }

  if (xSemaphoreTake(latencyBufSemaphoreHandle, portMAX_DELAY) == pdTRUE) {
    latencyToServer = 0;

    xSemaphoreGive(latencyBufSemaphoreHandle);
  } else {
    ESP_LOGW(TAG, "reset_diff_buffer: can't take semaphore");

    return -1;
  }

  return 0;
}

/**
 *
 */
int32_t latency_buffer_full(bool *is_full) {
  *is_full = MEDIANFILTER_isFull(&latencyMedianFilter, LATENCY_MEDIAN_FILTER_FULL);

  return 0;
}

int32_t get_own_diff_to_server(int64_t *tDiff, int64_t now) {
  static int64_t lastDiff = 0;

  if (latencyBufSemaphoreHandle == NULL) {
    ESP_LOGE(TAG, "get_diff_to_server: latencyBufSemaphoreHandle == NULL");

    return -2;
  }

  if (xSemaphoreTake(latencyBufSemaphoreHandle, 0) == pdFALSE) {
    *tDiff = lastDiff;

    // ESP_LOGW(TAG,
    //          "get_diff_to_server: can't take semaphore. Old diff retrieved");

    return -1;
  }

  *tDiff = latencyToServer;
  lastDiff = latencyToServer;  // store value, so we can return a value if
                               // semaphore couldn't be taken

  xSemaphoreGive(latencyBufSemaphoreHandle);

  return 0;
}
#endif

static player_diff_override_t diffOverride = NULL;

void player_set_diff_override(player_diff_override_t fn) { diffOverride = fn; }

/**
 * Offset to the server (server time = local time + diff): from the override
 * if one is set and valid (stereo pair follower), else from the own filter.
 */
int32_t get_diff_to_server(int64_t *tDiff, int64_t now) {
  if ((diffOverride != NULL) && diffOverride(now, tDiff)) {
    return 0;
  }
  return get_own_diff_to_server(tDiff, now);
}

/**
 *
 */
int32_t server_now(int64_t *sNow, int64_t *diff2Server) {
  int64_t diff, now;

  if (sNow == NULL) {
    return -2;
  }

  now = esp_timer_get_time();

  if (get_diff_to_server(&diff, now) == -1) {
    // ESP_LOGW(TAG,
    //          "server_now: can't get current diff to server. Retrieved old
    //          one");
  }

  if (diff == 0) {
    // ESP_LOGW(TAG, "server_now: diff to server not initialized yet");

    return -1;
  }

  *sNow = now + diff;

  if (diff2Server) {
    *diff2Server = diff;
  }

  // ESP_LOGI(TAG, "now: %lldus", now);
  // ESP_LOGI(TAG, "diff: %lldus", diff);
  // ESP_LOGI(TAG, "serverNow: %lldus", *snow);

  return 0;
}

/**
 * Local time at which the server clock reads sUs, with the offset the time
 * filter extrapolates for that time (not for now: they differ by the clock
 * drift, ~35 us over the 0.7 s an initial sync looks ahead). False while there
 * is no offset yet.
 */
static bool local_time_of_server(int64_t sUs, int64_t *localUs) {
  int64_t diff = 0;
  get_diff_to_server(&diff, esp_timer_get_time());
  if (diff == 0) {
    return false;
  }
  get_diff_to_server(&diff, sUs - diff);
  *localUs = sUs - diff;
  return true;
}

// Chunks on top of the play queue. None: the decoder waits for a free chunk
// (PLAYER_FREE_CHUNK_WAIT_MS), so the chunk being decoded and the one being
// played come out of the queue's share and the rest waits in the TCP window,
// as compressed audio. Measured under bad Wi-Fi: as robust as 2 spare chunks
// at the same buffer, with ~9 KB more heap free.
#define PLAYER_POOL_SPARE_CHUNKS 0

/**
 * Chunks the pool needs for buf_ms: the play queue holds the buffer minus the
 * whole chunks in the I2S DMA buffers (as the old pcm queue did), plus
 * PLAYER_POOL_SPARE_CHUNKS.
 */
uint32_t player_chunk_slots(int32_t sr, uint32_t chkInFrames,
                            uint32_t buf_ms) {
  if ((sr <= 0) || (chkInFrames == 0) || (buf_ms == 0)) {
    return 0;
  }

  uint64_t frames = (uint64_t)sr * buf_ms;
  uint64_t perChunk = (uint64_t)chkInFrames * 1000;
  int64_t queued = (int64_t)((frames + perChunk - 1) / perChunk) -
                   player_dma_frames() / chkInFrames;
  if (queued < 1) {
    queued = 1;
  }

  return (uint32_t)queued + PLAYER_POOL_SPARE_CHUNKS;
}

// How long the decoder waits for a free chunk while the player runs. The
// server sends audio up to its buffer ahead, which can be a bit more than the
// pool holds (time sync offset, network jitter). Waiting leaves the rest in
// the TCP window; dropping would leave a gap and force a hard resync, and a
// full pool would do that again and again.
#define PLAYER_FREE_CHUNK_WAIT_MS 100

/**
 * A free chunk for the decoder, or NULL if the player can't take one now:
 * paused, no pool, time sync not ready yet, or the buffer stays full. The
 * decoder drops the audio then.
 */
pcm_chunk_message_t *player_chunk_get(void) {
  if (playerPaused || !pcm_pool_ready()) {
    return NULL;
  }

  bool isFull = false;
  latency_buffer_full(&isFull);
  if (isFull == false) {
    // wait for initial latency measurement to finish
    return NULL;
  }

  player_event_cb_t cb = event_cb;
  int64_t waitStart = cb ? esp_timer_get_time() : 0;
  pcm_chunk_message_t *chunk = pcm_pool_get_free(
      playerStarted ? pdMS_TO_TICKS(PLAYER_FREE_CHUNK_WAIT_MS) : 0);
  if (cb) {
    cb(chunk ? PLAYER_EVENT_FREE_CHUNK_WAIT : PLAYER_EVENT_FREE_CHUNK_FAIL,
       esp_timer_get_time() - waitStart);
  }
  if (chunk == NULL) {
    ESP_LOGV(TAG, "no free pcm chunk, %lu waiting for playback",
             pcm_pool_filled_count());
  }

  return chunk;
}

/**
 * Queues a filled chunk for playback and starts the player if needed
 */
void player_chunk_submit(pcm_chunk_message_t *chunk) {
  if (chunk == NULL) {
    return;
  }

  if (!playerStarted) {
    // Drop this chunk and what is left from the last playback. Starting the
    // player may reset the latency buffer (Wi-Fi power save), and
    // player_chunk_get() returns no chunks until it is full again: a chunk
    // queued now would be followed by a gap.
    pcm_pool_flush();
    pcm_pool_put_free(chunk);
    if (!playerPaused) {
      start_player();
    }

    return;
  }

  pcm_pool_put_filled(chunk);
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT && \
    CONFIG_AUDIO_HAL_SPDIF_KEEPALIVE_SECONDS != 0
  // The player must see the queued chunk when it observes the hold ending.
  spdifKeepaliveAfterStop = false;
#endif
}

/**
 * Returns an unused chunk to the pool
 */
void player_chunk_discard(pcm_chunk_message_t *chunk) {
  pcm_pool_put_free(chunk);
}

/**
 * Called by the decoder (http task) with a wire chunk's server timestamp
 * before its payload is read. After a network stall the backlog arrives
 * late; decoding each chunk only for the player to drop it with a HARD 1
 * costs the time the backlog needs to drain. A chunk is too late when its
 * play time has already passed: the same rule player_task drops it by
 * (HARD 1). A chunk that is only a little early may still play, and
 * skipping it would leave a gap (HARD 2). Never skips without a time sync.
 */
bool player_chunk_too_late(int64_t chunkStartUs) {
  if ((scSet == NULL) || (scSet->sr <= 0) || playerPaused) {
    return false;
  }

  bool isFull = false;
  latency_buffer_full(&isFull);
  if (!isFull) {
    return false;
  }

  int64_t serverNow, diff2Server;
  if (server_now(&serverNow, &diff2Server) < 0) {
    return false;
  }

  // same as player_task's age: > 0 means the chunk's play time has passed
  int64_t age = serverNow - chunkStartUs - (int64_t)scSet->buf_ms * 1000LL +
                client_dac_latency_us(scSet);
  if (age < 0) {
    return false;
  }

  lateSkipped++;
  player_event(PLAYER_EVENT_LATE_SKIP, age);
  uint32_t suppressed;
  if (resync_log_due(&suppressed)) {
    ESP_LOGW(TAG,
             "late wire chunk skipped: age %lldus, %lu skipped so far "
             "(+%lu suppressed)",
             age, lateSkipped, suppressed);
  }

  return true;
}

/**
 * Stops the player task and waits until it is gone, so the pool can be
 * rebuilt. The task notices a stop request within PLAYER_STOP_POLL_MS.
 */
void stop_player_and_wait(void) {
  stop_player_task();

  // The task notices the stop within ~100 ms, whatever the server buffer:
  // its waits for audio or time sync poll for it every PLAYER_STOP_POLL_MS,
  // the initial sync checks it before each silence write (at most one DMA
  // descriptor, ~23 ms) and playback after each chunk (~26 ms for FLAC).
  // 5 s is only a safety cap; if it runs out, pcm_pool_destroy() keeps the
  // pool while the task still holds a chunk.
  for (int i = 0; (i < 500) && playerStarted; i++) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  if (playerStarted) {
    ESP_LOGE(TAG, "player task didn't stop");
  }
}

/**
 * Diagnostics only: PCM chunks waiting for playback, the pool size, and the
 * duration of one chunk and of the I2S DMA buffers. Not synchronized with the
 * decoder, which may rebuild the pool when the stream changes.
 */
void player_get_buffer_fill(uint32_t *waiting, uint32_t *length,
                            uint32_t *chunkUs, uint32_t *dmaUs) {
  *waiting = pcm_pool_filled_count();
  *length = pcm_pool_slots();
  *chunkUs = (uint32_t)diagChunkUs;
  *dmaUs = (uint32_t)diagDmaUs;
}

/**
 *
 */
int32_t pcm_chunk_queue_msg_waiting(void) {
  return pcm_pool_filled_count();
}

// how often player_task checks for a stop request while it waits for audio,
// and how long it waits before it stops on its own
#define PLAYER_STOP_POLL_MS 100
#define PLAYER_IDLE_TIMEOUT_MS 2000

// true once stop_player_task() asked the task to stop
static bool player_stop_requested(void) {
  return ulTaskNotifyTakeIndexed(1, pdTRUE, 0) == pdTRUE;
}

// The next chunk to play, taken from the pool early and already processed by
// the DSP callback (player_dsp_ahead()). Player task only.
static pcm_chunk_message_t *dspNext = NULL;

static void player_chunk_dsp(pcm_chunk_message_t *chunk,
                             const playerSetting_t *set) {
  player_chunk_dsp_cb_t dsp = chunk_dsp_cb;
  uint32_t frameBytes = (uint32_t)(set->bits >> 3) * (uint32_t)set->ch;
  if (dsp != NULL && frameBytes != 0) {
    dsp(chunk->payload, chunk->totalSize / frameBytes, set->sr, set->ch);
  }
}

/**
 * Takes the next chunk from the pool, if there is one, and runs the DSP on it.
 * The main loop calls this while the DMA has a whole buffer queued (~23 ms at
 * 44.1 kHz): the DSP takes 2-5 ms per chunk, and running it between two writes
 * instead adds to the time the DMA must bridge with what is left of its
 * current buffer. Any delay of the task on top (higher priority tasks, flash
 * writes) then starved the DMA sooner.
 */
static void player_dsp_ahead(const playerSetting_t *set) {
  if (chunk_dsp_cb == NULL || dspNext != NULL) {
    return;
  }
  dspNext = pcm_pool_get_filled(0);
  if (dspNext != NULL) {
    player_chunk_dsp(dspNext, set);
  }
}

// back to the pool, e.g. before a flush
static void player_drop_dsp_next(void) {
  if (dspNext != NULL) {
    pcm_pool_put_free(dspNext);
    dspNext = NULL;
  }
}

/**
 * Next chunk to play, already processed by the DSP callback. NULL on a stop
 * request (*stop is set) or after the configured idle timeout.
 *
 * Every chunk that gets played is taken here (or by player_dsp_ahead()), and
 * exactly once: the main loop keeps a chunk across iterations and initial sync
 * skips into it, so the DSP can't run at the I2S write.
 */
static pcm_chunk_message_t* player_next_chunk(bool* stop, bool* resync,
                                              const playerSetting_t* set,
                                              uint64_t *samples_written) {
  if (dspNext != NULL) {
    pcm_chunk_message_t *chunk = dspNext;
    dspNext = NULL;
    return chunk;
  }
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT && \
    CONFIG_AUDIO_HAL_SPDIF_KEEPALIVE_SECONDS != 0
  const int64_t keepalive_seconds = CONFIG_AUDIO_HAL_SPDIF_KEEPALIVE_SECONDS;
  const int64_t idle_deadline_us =
      keepalive_seconds > 0
          ? esp_timer_get_time() + keepalive_seconds * 1000000LL
          : 0;
  bool silence_sent = false;
  for (;;) {
    pcm_chunk_message_t* chunk = pcm_pool_get_filled(0);
    if (chunk != NULL) {
      player_chunk_dsp(chunk, set);
      if (silence_sent && resync != NULL) {
        *resync = true;
      }
      return chunk;
    }
    if (player_stop_requested()) {
      *stop = true;
      return NULL;
    }
    if (keepalive_seconds > 0 && esp_timer_get_time() >= idle_deadline_us) {
      return NULL;
    }

    if (!i2sEnabled) {
      int64_t preloaded = i2s_start_silent(tx_chan, (set->bits >> 3) * set->ch);
      if (preloaded < 0) {
        ESP_LOGE(TAG, "Failed to start S/PDIF keepalive");
        *stop = true;
        return NULL;
      }
      *samples_written = (uint64_t)preloaded;
    } else {
      esp_err_t err = player_write_spdif_silence(samples_written);
      if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to write S/PDIF keepalive: %s",
                 esp_err_to_name(err));
        *stop = true;
        return NULL;
      }
    }
    silence_sent = true;
  }
#else
  (void)samples_written;
  for (int waited = 0; waited < PLAYER_IDLE_TIMEOUT_MS;
       waited += PLAYER_STOP_POLL_MS) {
    pcm_chunk_message_t *chunk =
        pcm_pool_get_filled(pdMS_TO_TICKS(PLAYER_STOP_POLL_MS));
    if (chunk != NULL) {
      player_chunk_dsp(chunk, set);
      return chunk;
    }
    if (player_stop_requested()) {
      *stop = true;
      return NULL;
    }
  }

  return NULL;
#endif
}

/**
 *
 */
/**
 * One playback, from start_player() until it stops; returns to player_task()
 */
static void player_run(void *pvParameters) {
  pcm_chunk_message_t *chnk = NULL;
  int64_t age;
  int64_t serverNow = 0;
  BaseType_t ret;
  int64_t chunkDuration_us = 24000;
  char *p_payload = NULL;
  size_t size = 0;
  playerSetting_t scSet;
  int initialSync = 0;
  int dir = 0;
  int32_t dir_insert_sample = 0;
  int64_t insertedSamplesCounter = 0;
#if SOFTSYNC_DRIFT_TERM
  // learned drift (integral part, ppm) and the frames the drift term still
  // owes (fraction); kept across resyncs, reset when the sample rate changes
  float driftIntPpm = 0;
  float driftAcc = 0;
#endif
  int64_t buf_us = 0;
  size_t written;
  int64_t clientDacLatency_us = 0;
  int64_t diff2Server = 0;
  int64_t outputBufferDacTime_us = 0;
  int64_t dmaDescDuration_us = 0;
  int64_t playback_start_time_us = 0;
  int64_t ageAtUs = 0;  // esp_timer time at which age was computed
  uint32_t underrunsSeen = 0;
  bool i2sStarved = false;  // i2s_starved() since the last initial sync
  uint64_t samples_written = 0;
  // pcm_pool_dropped() at the last initial sync: drops since then are gaps
  uint32_t droppedAtSync = pcm_pool_dropped();

  memcpy(&scSet, (playerSetting_t*)pvParameters, sizeof(playerSetting_t));

  ESP_LOGI(TAG, "started sync task");

  //  stats_init();

  initialSync = 0;

  //audio_hal_ctrl_codec(audio_hal_handle_t audio_hal, audio_hal_codec_mode_t mode, audio_hal_ctrl_t audio_hal_ctrl)

  audio_set_mute(true);

  buf_us = (int64_t)(scSet.buf_ms) * 1000LL;
  clientDacLatency_us = client_dac_latency_us(&scSet);
  ESP_LOGI(TAG, "output latency %lld us (client %d ms, codec %ld us at %ld Hz)",
           clientDacLatency_us, scSet.cDacLat_ms, output_delay_us(scSet.sr),
           scSet.sr);
  dmaDescDuration_us =
      1000000LL * player_dma_pcm_frames_per_descriptor() / scSet.sr;
  diagDmaUs = 1000000LL * player_dma_frames() / scSet.sr;

  // Stay muted until the initial sync has I2S running: main starts the codec
  // on the first unmute, and some codecs need MCLK for that (ADAU1961: the
  // DAC enable is lost without it, and enabling it unmuted pops).

  TickType_t syncWait;
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT && \
    CONFIG_AUDIO_HAL_SPDIF_KEEPALIVE_SECONDS != 0
player_resume:
#endif
  // wait for early time syncs to be ready
  syncWait = pdMS_TO_TICKS(PLAYER_STOP_POLL_MS);
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT && \
    CONFIG_AUDIO_HAL_SPDIF_KEEPALIVE_SECONDS != 0
  if (i2sEnabled) {
    syncWait = 0;
  }
#endif
  while (xSemaphoreTake(latencyBufFullSemaphoreHandle,
                        syncWait) != pdTRUE) {
    if (player_stop_requested()) {
      goto player_exit;
    }
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT && \
    CONFIG_AUDIO_HAL_SPDIF_KEEPALIVE_SECONDS != 0
    if (i2sEnabled) {
      esp_err_t err = player_write_spdif_silence(&samples_written);
      if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed S/PDIF silence while waiting for time sync: %s",
                 esp_err_to_name(err));
        goto player_exit;
      }
    }
#endif
  }
  xSemaphoreGive(latencyBufFullSemaphoreHandle);
  while (1) {
    int64_t tDiff;
    if (get_diff_to_server(&tDiff, esp_timer_get_time())==0) {
      break;
    }
    if (player_stop_requested()) {
      goto player_exit;
    }
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT && \
    CONFIG_AUDIO_HAL_SPDIF_KEEPALIVE_SECONDS != 0
    if (i2sEnabled) {
      esp_err_t err = player_write_spdif_silence(&samples_written);
      if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed S/PDIF silence while waiting for server time: %s",
                 esp_err_to_name(err));
        goto player_exit;
      }
    } else
#endif
    {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }

  while (1) {
    //ESP_LOGD(TAG, "HIGH: %u", uxTaskGetStackHighWaterMark( NULL ));

    // ESP_LOGW( TAG, "32b f %d b %d", heap_caps_get_free_size
    //(MALLOC_CAP_8BIT), heap_caps_get_largest_free_block (MALLOC_CAP_8BIT));
    // ESP_LOGW (TAG, "stack free: %d", uxTaskGetStackHighWaterMark(NULL));

    // check if we got changed setting available, if so we need to
    // reinitialize
    playerSetting_t __scSet;
    ret = xQueueReceive(snapcastSettingQueueHandle, &__scSet, 0);
    if (ret == pdTRUE) {

      if ((__scSet.buf_ms > 0) && (__scSet.chkInFrames > 0) &&
          (__scSet.sr > 0)) {
        buf_us = (int64_t)(__scSet.buf_ms) * 1000LL;

        clientDacLatency_us = client_dac_latency_us(&__scSet);

        if ((scSet.sr != __scSet.sr) || (scSet.bits != __scSet.bits) ||
            (scSet.ch != __scSet.ch)) {
          ESP_LOGI(TAG, "reinitializing i2s with new settings: sample rate %ld, ch %d, bits %d",
                   __scSet.sr, __scSet.ch, __scSet.bits);
          my_i2s_channel_enable(tx_chan);
          audio_set_mute(true);
          my_i2s_channel_disable(tx_chan);

          ret = player_setup_i2s(&__scSet, false);
          if (ret != ESP_OK) {
            ESP_LOGE(TAG, "player_setup_i2s failed: %d", ret);

            // clean up and end this playback
            goto player_exit;
          }

          dmaDescDuration_us =
              1000000LL * player_dma_pcm_frames_per_descriptor() / __scSet.sr;
          diagDmaUs = 1000000LL * player_dma_frames() / __scSet.sr;

          initialSync = 0;
        }

        if ((scSet.sr != __scSet.sr) || (scSet.bits != __scSet.bits) ||
            (scSet.ch != __scSet.ch) || (scSet.buf_ms != __scSet.buf_ms)) {
          ESP_LOGI(TAG,
                   "snapserver config changed, buffer %dms, chunk %d frames, "
                   "sample rate %ld, ch %d, bits %d latency %d",
                   __scSet.buf_ms, __scSet.chkInFrames, __scSet.sr, __scSet.ch,
                   __scSet.bits, __scSet.cDacLat_ms);
        }
        audio_set_mute(false);

#if SOFTSYNC_DRIFT_TERM
        if (__scSet.sr != scSet.sr) {
          // another I2S divider, so another rate error
          driftIntPpm = 0;
          driftAcc = 0;
        }
#endif
        scSet = __scSet;  // store for next round

      }

    }

    if (chnk == NULL) {
      bool stop = false;
      bool resync = false;

      chnk = player_next_chunk(&stop, &resync, &scSet, &samples_written);
      if (resync) {
        initialSync = 0;
      }
      ret = (chnk != NULL) ? pdPASS : pdFAIL;

      if (ret != pdFAIL) {
        chunkDuration_us =
            1000000LL *
            (int64_t)(chnk->totalSize / ((scSet.bits >> 3) * scSet.ch)) /
            (int64_t)scSet.sr;
        diagChunkUs = chunkDuration_us;

      }
    } else {
      // ESP_LOGW(TAG, "already retrieved chunk needs service");
      ret = pdPASS;
    }

    if (ret != pdFAIL) {
      int64_t chunkStart = (int64_t)chnk->timestamp.sec * 1000000LL +
                           (int64_t)chnk->timestamp.usec;

      if (initialSync == 0) {
        if (server_now(&serverNow, &diff2Server) >= 0) {
          age = serverNow - chunkStart - buf_us + clientDacLatency_us;
          ageAtUs = esp_timer_get_time();
        } else {
          // ESP_LOGW(TAG, "couldn't get server now");

          if (chnk != NULL) {
            pcm_pool_put_free(chnk);
            chnk = NULL;
          }

          vTaskDelay(pdMS_TO_TICKS(1));

          continue;
        }

        if (age < 0) {  // initial sync
          MEDIANFILTER_Init(&shortMedianFilter);
          MEDIANFILTER_Init(&miniMedianFilter);

          // Start I2S on silence, or keep the running S/PDIF output, then
          // write enough silence for the first audio frame to come out when
          // it is due (age 0).
          // The DMA callbacks tell when each written frame plays, so the
          // start doesn't depend on when this task runs.
          const size_t frameBytes = (scSet.bits >> 3) * scSet.ch;
          // skip and pad in steps that keep the payload 4-byte aligned (IRAM)
          const int64_t frameStep = (frameBytes % 4 == 0) ? 1
                                    : (frameBytes % 2 == 0) ? 2 : 4;
          int64_t firstFrameUs = ageAtUs - age;  // when the next audio frame is due
          int64_t chunkTs = chunkStart;
          int64_t skipped = 0;  // frames of chnk skipped (too late)
          int64_t padded = 0;   // frames of silence written after the preload
          int64_t padUs = 0;    // when the next written frame plays
          // When frame 0 played, from each DMA callback seen. On an ESP32-S3
          // on_sent comes at a FIFO level that varies by 4 frames (~90 us),
          // so the median of the callbacks during the silence is used.
          int64_t starts[I2S_START_SAMPLES];
          int nStarts = 0;
          uint32_t lastDescs = 0;
          bool keepRunning = false;
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT && \
    CONFIG_AUDIO_HAL_SPDIF_KEEPALIVE_SECONDS != 0
          keepRunning = i2sEnabled;
#endif
#if CONFIG_SNAPCLIENT_TEST_I2S_NO_CALLBACK > 0
          static int noCallbackRuns = 0;
          i2sIgnoreSent = !keepRunning &&
                          noCallbackRuns < CONFIG_SNAPCLIENT_TEST_I2S_NO_CALLBACK;
          if (i2sIgnoreSent) {
            noCallbackRuns++;
            ESP_LOGW(TAG, "test: ignoring I2S DMA callbacks (%d of %d)",
                     noCallbackRuns, CONFIG_SNAPCLIENT_TEST_I2S_NO_CALLBACK);
          }
#endif
          int64_t preloaded = 0;
          if (!keepRunning) {
            preloaded = i2s_start_silent(tx_chan, frameBytes);
            samples_written = (preloaded > 0) ? (uint64_t)preloaded : 0;
            underrunsSeen = 0;
            i2sStarved = false;
          } else {
            uint32_t descs;
            int64_t lastSentUs;
            i2s_timing_get(&descs, &underrunsSeen, &lastSentUs);
          }

          // the first descriptor tells when the DMA started (~1 descriptor)
          // Without DMA callbacks the start can't be timed: give up this
          // attempt instead of starting at an unknown time (below).
          bool syncFailed = preloaded < 0;
          if (keepRunning && (i2sStarved || i2s_starved(samples_written))) {
            ESP_LOGW(TAG, "initial sync: S/PDIF output starved, retrying");
            syncFailed = true;
          }
          int waitMs = 0;
          while (!syncFailed && !i2s_frame_time((int64_t)samples_written,
                                                scSet.sr, scSet.bits, &padUs)) {
            if (++waitMs > 500) {
              ESP_LOGE(TAG, "initial sync: no I2S DMA callback, retrying");
              syncFailed = true;
              break;
            }
            vTaskDelay(pdMS_TO_TICKS(1));
          }

          p_payload = chnk->payload;
          size = chnk->totalSize;
          while (!syncFailed) {
            // a stream change or disconnect while the silence plays (up to
            // the server buffer, ~0.7 s)
            if (player_stop_requested()) {
              goto player_exit;
            }
            if (keepRunning && i2s_starved(samples_written)) {
              ESP_LOGW(TAG, "initial sync: S/PDIF output starved, retrying");
              syncFailed = true;
              break;
            }
            // when the next audio frame is due, from the current time filter
            local_time_of_server(chunkTs + buf_us - clientDacLatency_us +
                                     (skipped * 1000000LL) / (int64_t)scSet.sr,
                                 &firstFrameUs);
            uint32_t descs, underruns;
            int64_t lastSentUs;
            i2s_timing_get(&descs, &underruns, &lastSentUs);
            if (descs != lastDescs) {
              lastDescs = descs;
              int64_t f0;
              i2s_frame_time(0, scSet.sr, scSet.bits, &f0);
              starts[nStarts % I2S_START_SAMPLES] = f0;
              nStarts++;
            }
            int n = (nStarts < I2S_START_SAMPLES) ? nStarts : I2S_START_SAMPLES;
            padUs = median_i64(starts, n) +
                    ((int64_t)samples_written * 1000000LL) / (int64_t)scSet.sr;
            // frames from the next written frame to the first audio frame
            int64_t gapUs = firstFrameUs - padUs;
            int64_t pad = (gapUs >= 0)
                              ? (gapUs * (int64_t)scSet.sr + 500000) / 1000000
                              : -((-gapUs * (int64_t)scSet.sr + 500000) / 1000000);
            if (pad < 0) {
              // already too late for the head of the audio: skip frames
              int64_t skip = ((-pad + frameStep - 1) / frameStep) * frameStep;
              int64_t inChunk = (int64_t)(size / frameBytes);
              if (skip >= inChunk) {
                // drop the rest of this chunk, continue with the next one
                pcm_pool_put_free(chnk);
                bool stop = false;
                chnk = player_next_chunk(&stop, NULL, &scSet, &samples_written);
                if (chnk == NULL) {
                  goto player_exit;
                }
                int64_t ts = (int64_t)chnk->timestamp.sec * 1000000LL +
                             (int64_t)chnk->timestamp.usec;
                chunkTs = ts;
                skipped = 0;
                p_payload = chnk->payload;
                size = chnk->totalSize;
              } else {
                skipped += skip;
                p_payload += skip * frameBytes;
                size -= skip * frameBytes;
              }
              continue;
            }
            pad = (pad / frameStep) * frameStep;
            if (pad == 0) {
              break;
            }
            size_t len = pad * frameBytes;
            if (len > sizeof(i2sSilence)) {
              len = (sizeof(i2sSilence) / (frameBytes * frameStep)) *
                    (frameBytes * frameStep);
            }
            // a free DMA buffer comes every descriptor (~23 ms); a timeout
            // means I2S was disabled
            size_t wr = 0;
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
            esp_err_t writeErr = player_write_pcm(i2sSilence, len, &wr, false,
                                                  pdMS_TO_TICKS(200));
#else
            esp_err_t writeErr = i2s_channel_write(tx_chan, i2sSilence, len,
                                                   &wr, pdMS_TO_TICKS(200));
#endif
            if (writeErr != ESP_OK || wr == 0) {
              ESP_LOGW(TAG,
                       "initial sync: I2S write of silence failed, retrying");
              syncFailed = true;
              break;
            }
            samples_written += wr / frameBytes;
            padded += wr / frameBytes;
          }

          if (syncFailed) {
            // Mute (as a hard resync does), stay unsynced, stop I2S, and
            // start over with fresh chunks. Flush the queue: while this
            // attempt waited the pool may have filled, and then the decoder
            // dropped the newest chunks. The gap after the queued ones would
            // cost another hard resync a few seconds into playback (seen
            // with test/i2sfault). The delay keeps a write that fails at
            // once from spinning.
            audio_set_mute(true);
            my_i2s_channel_disable(tx_chan);
            pcm_pool_put_free(chnk);
            chnk = NULL;
            size = 0;
            player_drop_dsp_next();
            pcm_pool_flush();
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
          }

          // where the audio now goes, for the first age check
          chunkStart = chunkTs + (skipped * 1000000LL) / (int64_t)scSet.sr;
          if (!i2s_frame_time(0, scSet.sr, scSet.bits,
                              &playback_start_time_us)) {
            playback_start_time_us = esp_timer_get_time();
          }
          age = padUs - firstFrameUs;  // residual start error

          ESP_LOGI(TAG,
                   "initial sync: %lld frames of silence, %lld skipped, "
                   "audio starts in %lld us",
                   padded, skipped, firstFrameUs - esp_timer_get_time());

          initialSync = 1;
          droppedAtSync = pcm_pool_dropped();

          // TODO: use a timer to un-mute non blocking
          vTaskDelay(pdMS_TO_TICKS(2));
          audio_set_mute(false);

          player_event(PLAYER_EVENT_RESYNC_INITIAL, 0);
          ESP_LOGI(TAG, "initial sync age: %lldus, chunk duration: %lldus", age,
                   chunkDuration_us);

          if (size == 0) {
            continue;
          }
        } else if (age >= 0) {
          if (chnk != NULL) {
            pcm_pool_put_free(chnk);
            chnk = NULL;
          }

          player_event(PLAYER_EVENT_RESYNC_HARD1, 0);
          uint32_t suppressed;
          if (resync_log_due(&suppressed)) {
            wifi_ap_record_t ap = {0};
            wifi_get_ap_record(&ap);  // rssi 0 when not on Wi-Fi

            ESP_LOGW(TAG,
                     "RESYNCING HARD 1: age %lldus, server offset %lldus, "
                     "free %d, largest block %d, rssi: %d, left in queue %d, "
                     "dropped %lu (+%lu suppressed)",
                     age, diff2Server,
                     heap_caps_get_free_size(MALLOC_CAP_32BIT),
                     heap_caps_get_largest_free_block(MALLOC_CAP_32BIT),
                     ap.rssi, pcm_pool_filled_count(),
                     pcm_pool_dropped() - droppedAtSync, suppressed);
          }

          // get count of chunks we are late for
          uint32_t c = ceil((float)age / (float)chunkDuration_us);  // round up

          // now clear all those chunks which are probably late too
          while (c--) {
            if (dspNext != NULL) {  // next in line
              chnk = dspNext;
              dspNext = NULL;
            } else {
              chnk = pcm_pool_get_filled(pdMS_TO_TICKS(1));
            }
            if (chnk != NULL) {
              pcm_pool_put_free(chnk);
              chnk = NULL;
            } else {
              break;
            }
          }

          dir = 0;

          insertedSamplesCounter = 0;
#if SOFTSYNC_DRIFT_TERM
          driftAcc = 0;
#endif

          audio_set_mute(true);

#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT && \
    CONFIG_AUDIO_HAL_SPDIF_KEEPALIVE_SECONDS != 0
          if (i2sEnabled) {
            esp_err_t err = player_write_spdif_silence(&samples_written);
            if (err != ESP_OK) {
              ESP_LOGW(TAG, "S/PDIF silence failed while skipping late audio: %s",
                       esp_err_to_name(err));
              my_i2s_channel_disable(tx_chan);
            }
          }
#else
          my_i2s_channel_disable(tx_chan);
#endif

          continue;
        }
      }

      const bool enableControlLoop = true;

      const int64_t shortOffset = SHORT_OFFSET;  // µs, softsync
      const int64_t miniOffset = MINI_OFFSET;    // µs, softsync
      const int64_t hardResyncThreshold = 2000;  // µs, hard sync

      if (initialSync == 1) {
        if (size == 0) {
          p_payload = chnk->payload;
          size = chnk->totalSize;
        }

        do {
            size_t framesToBytes = (scSet.ch * (scSet.bits >> 3));
            uint32_t sampleSizeInBytes =
                framesToBytes * INSERT_SAMPLES;
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
            bool writeFailed = false;
#endif

            if ((dir_insert_sample > 0) && (size >= sampleSizeInBytes)) {
              size -= sampleSizeInBytes;
              dir_insert_sample = 0;
            }
#if CONFIG_SNAPCLIENT_DAC_DELAY_MARKER && !CONFIG_AUDIO_HAL_SPDIF_OUTPUT
            marker_scan(p_payload, size, samples_written, scSet.sr, scSet.bits,
                        (scSet.bits == 16) ? I2S_TX_LEAD_FRAMES_16BIT : 0);
#endif
            // after the gap since the last write (DSP, logs, other tasks)
            if (i2s_starved(samples_written)) {
              i2sStarved = true;
            }
            // Complete the DMA buffer being filled (no wait), then process the
            // next chunk while that buffer is queued, see player_dsp_ahead()
            if ((chunk_dsp_cb != NULL) && (dspNext == NULL)) {
              uint32_t dmaPcmFrames = player_dma_pcm_frames_per_descriptor();
              uint32_t fill = (uint32_t)(samples_written % dmaPcmFrames);
              size_t head = (fill == 0)
                                ? 0
                                : (size_t)(dmaPcmFrames - fill) * framesToBytes;
              if (head < size) {
                if (head > 0) {
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
                  writeFailed = player_write_pcm((const uint8_t*)p_payload,
                                                 head, &written, false,
                                                 portMAX_DELAY) != ESP_OK;
#else
                  i2s_channel_write(tx_chan, p_payload, head, &written,
                                    portMAX_DELAY);
#endif
                  samples_written += (written / framesToBytes);
                  size -= written;
                  p_payload += written;
                  chunkStart +=
                      (1000000ll * (written / framesToBytes) / scSet.sr);
                }
                player_dsp_ahead(&scSet);
                if (i2s_starved(samples_written)) {
                  i2sStarved = true;
                }
              }
            }
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
            if (writeFailed) {
              written = 0;
            } else {
              writeFailed =
                  player_write_pcm((const uint8_t*)p_payload, size, &written,
                                   false, portMAX_DELAY) != ESP_OK;
            }
#else
            i2s_channel_write(tx_chan, p_payload, size, &written,
                              portMAX_DELAY);
#endif

            samples_written += (written / framesToBytes);
            size -= written;
            p_payload += written;
            chunkStart += (1000000ll * (written / framesToBytes) / scSet.sr);

#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
            if (writeFailed) {
              // I2S is disabled or broken: drop the rest of the chunk and
              // let the "starved" check below resync instead of aborting
              i2sStarved = true;
              size = 0;
              dir_insert_sample = 0;
            }
#endif

            if (dir_insert_sample < 0) {
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
              if (player_write_pcm(
                      (const uint8_t*)(p_payload - sampleSizeInBytes),
                      sampleSizeInBytes, &written, false,
                      portMAX_DELAY) != ESP_OK) {
                i2sStarved = true;
              }
              samples_written += (written / framesToBytes);
              dir_insert_sample = 0;
              chunkStart += (1000000ll * (written / framesToBytes) / scSet.sr);
#else
              if (i2s_channel_write(tx_chan, p_payload - sampleSizeInBytes, sampleSizeInBytes, &written, portMAX_DELAY) != ESP_OK) {
                ESP_LOGE(TAG, "i2s_playback_task:  I2S write error %d", 1);
              }
              else {
                samples_written += (written / framesToBytes);
                dir_insert_sample = 0;
                chunkStart += (1000000ll * (written / framesToBytes) / scSet.sr);
              }
#endif
            }
            if (size == 0) {
              pcm_pool_put_free(chnk);
              chnk = NULL;
              dir = 0;

              break;
            }
          } while (1);

          outputBufferDacTime_us = 1000000ULL * player_dma_frames() / scSet.sr;

          if (server_now(&serverNow, &diff2Server) >= 0) {
            {
              // samples written to I2S, minus what is still queued in DMA:
              // the frame that plays now
              int64_t samples_played = samples_written - player_dma_frames();

              // expected play out based on timestamp
              int64_t target_play_local_us = chunkStart - diff2Server + buf_us -
                                             outputBufferDacTime_us -
                                             clientDacLatency_us;

              // when that frame actually plays (DMA callbacks)
              int64_t actual_play_local_us;
              if (!i2s_frame_time(samples_played, scSet.sr, scSet.bits,
                                  &actual_play_local_us)) {
                actual_play_local_us =
                    playback_start_time_us +
                    (samples_played * 1000000LL) / (int64_t)scSet.sr;
              }
              uint32_t descs, underruns;
              int64_t lastSentUs;
              i2s_timing_get(&descs, &underruns, &lastSentUs);  // for underruns
              int64_t error_us = actual_play_local_us - target_play_local_us;

              if (underruns != underrunsSeen) {
                ESP_LOGW(TAG, "I2S underrun: %lu descriptors of silence",
                         underruns - underrunsSeen);
                underrunsSeen = underruns;
              }

              age = error_us;
            }

            int64_t shortMedian, miniMedian;

            shortMedian = MEDIANFILTER_Insert(&shortMedianFilter, age);
            miniMedian = MEDIANFILTER_Insert(&miniMedianFilter, age);
            if (MEDIANFILTER_isFull(&shortMedianFilter, 0)) {
              player_event(PLAYER_EVENT_SYNC_AGE, age);
              player_event(PLAYER_EVENT_SYNC_SHORT_MEDIAN, shortMedian);
              player_event(PLAYER_EVENT_SYNC_MINI_MEDIAN, miniMedian);
            }

            int msgWaiting = pcm_pool_filled_count() + (dspNext != NULL);

            // resync hard if we are getting very late / early.
            // rest gets tuned in through sample insertion
            // why: "starved" = the DMA played past the written audio (see
            // i2s_starved()), "empty" = no chunk queued, "offset" = the short
            // median is beyond hardResyncThreshold
            const char* resyncReason = NULL;
            if (i2sStarved) {
              resyncReason = "starved";
            // With S/PDIF keepalive, player_next_chunk() handles an empty queue.
#if !CONFIG_AUDIO_HAL_SPDIF_OUTPUT || \
    CONFIG_AUDIO_HAL_SPDIF_KEEPALIVE_SECONDS == 0
            } else if (msgWaiting == 0) {
              resyncReason = "empty";
#endif
            } else if (MEDIANFILTER_isFull(&shortMedianFilter, 0) &&
                       ((shortMedian > hardResyncThreshold) ||
                        (shortMedian < -hardResyncThreshold))) {
              resyncReason = "offset";
            }
            if (resyncReason != NULL) {
              if (chnk != NULL) {
                pcm_pool_put_free(chnk);
                chnk = NULL;
              }

              player_event(PLAYER_EVENT_RESYNC_HARD2, 0);
              uint32_t suppressed;
              if (resync_log_due(&suppressed)) {
                wifi_ap_record_t ap = {0};
                wifi_get_ap_record(&ap);  // rssi 0 when not on Wi-Fi

                ESP_LOGW(TAG,
                         "RESYNCING HARD 2 (%s): age %lldus, server offset "
                         "%lldus, free %d, largest block %d, %d, rssi: %d, "
                         "dropped %lu (+%lu suppressed)",
                         resyncReason, age, diff2Server,
                         heap_caps_get_free_size(MALLOC_CAP_32BIT),
                         heap_caps_get_largest_free_block(MALLOC_CAP_32BIT),
                         msgWaiting, ap.rssi,
                         pcm_pool_dropped() - droppedAtSync, suppressed);
              }

              audio_set_mute(true);

              my_i2s_channel_disable(tx_chan);

              initialSync = 0;

              insertedSamplesCounter = 0;
#if SOFTSYNC_DRIFT_TERM
            driftAcc = 0;
#endif

            continue;
          }

          // insert samples to adjust sync
          if ((enableControlLoop == true) &&
              (MEDIANFILTER_isFull(&shortMedianFilter, 0))) {
            if ((shortMedian < -shortOffset) && (miniMedian < -miniOffset) &&
                (age < -miniOffset)) {  // we are early
              dir = -1;
              dir_insert_sample = -1;
              insertedSamplesCounter += INSERT_SAMPLES;
              player_event(PLAYER_EVENT_SOFTSYNC_INSERT, 0);
            } else if ((shortMedian > shortOffset) &&
                       (miniMedian > miniOffset) &&
                       (age > miniOffset)) {  // we are late
              dir = 1;
              dir_insert_sample = 1;
              insertedSamplesCounter -= INSERT_SAMPLES;
              player_event(PLAYER_EVENT_SOFTSYNC_DROP, 0);
            }
          }
#if SOFTSYNC_DRIFT_TERM
          if ((enableControlLoop == true) &&
              (MEDIANFILTER_isFull(&shortMedianFilter, 0))) {
            float e = (float)miniMedian;  // µs
            driftIntPpm += DRIFT_KI * e * ((float)chunkDuration_us * 1e-6f);
            if (driftIntPpm > DRIFT_MAX_PPM) driftIntPpm = DRIFT_MAX_PPM;
            if (driftIntPpm < -DRIFT_MAX_PPM) driftIntPpm = -DRIFT_MAX_PPM;
            float ratePpm = DRIFT_KP * e + driftIntPpm;
            if (ratePpm > DRIFT_MAX_PPM) ratePpm = DRIFT_MAX_PPM;
            if (ratePpm < -DRIFT_MAX_PPM) ratePpm = -DRIFT_MAX_PPM;
            // frames in this chunk times the rate
            driftAcc += ratePpm * 1e-6f *
                        ((float)chunkDuration_us * 1e-6f * (float)scSet.sr);
            int32_t d = (driftAcc >= 1.0f) ? 1 : (driftAcc <= -1.0f) ? -1 : 0;
            if (d != 0 && dir_insert_sample == 0) {
              driftAcc -= (float)d;
              dir = d;
              dir_insert_sample = d;  // 1: drop a frame, -1: repeat one
              insertedSamplesCounter -= d * INSERT_SAMPLES;
              player_event(d > 0 ? PLAYER_EVENT_DRIFT_DROP
                                 : PLAYER_EVENT_DRIFT_INSERT, 0);
            } else if (d != 0 && dir_insert_sample == d) {
              driftAcc -= (float)d;  // the band did it already
            }  // opposite to the band: owed until the next chunk
            player_event(PLAYER_EVENT_SYNC_DRIFT_PPB,
                         (int64_t)(ratePpm * 1000.0f));
          }
#endif
           ESP_LOGD(TAG, "%d, %lldus, %lldus, %lldus, q:%d, %lld, %lld", dir,
                   age, shortMedian, miniMedian,
                   pcm_pool_filled_count(), insertedSamplesCounter,
                   chunkDuration_us);
          // ESP_LOGI(TAG, "%d, %lldus, %lldus, %lldus, q:%d", dir,
          //         age, shortMedian, miniMedian,
          //         pcm_pool_filled_count());
          // ESP_LOGI( TAG, "8b f %d b %d",
          //       heap_caps_get_free_size(MALLOC_CAP_8BIT |
          //                         MALLOC_CAP_INTERNAL),
          //           heap_caps_get_largest_free_block(MALLOC_CAP_8BIT |
          //                                            MALLOC_CAP_INTERNAL));
          // ESP_LOGI( TAG, "32b f %d b %d",
          //           heap_caps_get_free_size(MALLOC_CAP_32BIT |
          //                                   MALLOC_CAP_EXEC),
          //           heap_caps_get_largest_free_block(MALLOC_CAP_32BIT |
          //     MALLOC_CAP_EXEC));
        } else {
          // ESP_LOGW(TAG, "couldn't get server now");

          if (chnk != NULL) {
            pcm_pool_put_free(chnk);
            chnk = NULL;
          }

          vTaskDelay(pdMS_TO_TICKS(1));

          continue;
        }
      }
    } else {
      int64_t sec, msec, usec;

      sec = diff2Server / 1000000;
      usec = diff2Server - sec * 1000000;
      msec = usec / 1000;
      usec = usec % 1000;

      ESP_LOGV(TAG,
               "Couldn't get PCM chunk, recv: messages waiting %lu, "
               "diff2Server: %llds, %lld.%lldms",
               pcm_pool_filled_count(), sec, msec, usec);
      break;
    }
    if (ulTaskNotifyTakeIndexed(1, pdTRUE, 0) == pdTRUE) {
      break;
    }
  }

player_exit:
  audio_set_mute(true);
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT && \
    CONFIG_AUDIO_HAL_SPDIF_KEEPALIVE_SECONDS != 0
  if (spdifKeepaliveAfterStop) {
    // Give the stale chunks back before holding. The hold ends when the
    // decoder submits a chunk, but it can only get one from the pool's free
    // list: with the pool still full of audio from before the stop it never
    // gets one, and the output stays on silence until the hold times out.
    if (chnk != NULL) {
      pcm_pool_put_free(chnk);
      chnk = NULL;
    }
    player_drop_dsp_next();
    pcm_pool_flush();
    xSemaphoreTake(playerStateMux, portMAX_DELAY);
    spdifHolding = tx_chan != NULL && i2sEnabled;
    xSemaphoreGive(playerStateMux);
    const bool hold_ok = player_hold_spdif_output(
        CONFIG_AUDIO_HAL_SPDIF_KEEPALIVE_SECONDS, &samples_written);
    xSemaphoreTake(playerStateMux, portMAX_DELAY);
    spdifHolding = false;
    xSemaphoreGive(playerStateMux);
    // Audio arrived: the hold ended with the flag cleared by the chunk
    // submit, not by a stop request. Keep the I2S output running and sync to
    // the new audio instead of tearing it down, which would drop the S/PDIF
    // signal and the receiver's lock for the restart.
    const bool resume = hold_ok && !spdifKeepaliveAfterStop &&
                        pcm_pool_filled_count() > 0 && !player_stop_requested();
    spdifKeepaliveAfterStop = false;
    if (resume) {
      initialSync = 0;
      dir = 0;
      dir_insert_sample = 0;
      insertedSamplesCounter = 0;
      p_payload = NULL;
      size = 0;
#if SOFTSYNC_DRIFT_TERM
      driftAcc = 0;
#endif
      goto player_resume;
    }
  }
#endif
  my_i2s_channel_disable(tx_chan);
  if (tx_chan != NULL) {
    i2s_del_channel(tx_chan);
    tx_chan = NULL;
  }
  if (lock_i2s != NULL) {
    lock_i2s(false, 0);
  }
  xSemaphoreTake(playerStateMux, portMAX_DELAY);

#if CONFIG_PM_ENABLE
  esp_pm_lock_release(player_pm_lock_handle);
#endif

  // chunks queued while the task was ending are flushed by the next
  // player_chunk_submit()
  if (chnk != NULL) {
    pcm_pool_put_free(chnk);
    chnk = NULL;
  }
  player_drop_dsp_next();
  pcm_pool_flush();

  playerStarted = false;
  ESP_LOGI(TAG, "stop player done");
  xSemaphoreGive(playerStateMux);
  call_state_cb();
}

/**
 * Sleeps until start_player() starts a playback, plays it, sleeps again.
 * Never returns.
 */
static void player_task(void *pvParameters) {
  for (;;) {
    xSemaphoreTake(playerStartSem, portMAX_DELAY);
    player_run(scSet);
  }
}
