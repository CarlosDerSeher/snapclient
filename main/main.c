#include <stdint.h>
#include <string.h>

#include "board.h"
#include "driver/timer_types_legacy.h"
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_ip_addr.h"
#include "esp_pm.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/idf_additions.h"
#include "freertos/portmacro.h"
#include "freertos/projdefs.h"
#include "freertos/task.h"
#include "hal/gpio_types.h"
#include "lwip/api.h"
#include "lwip/dns.h"
#include "lwip/err.h"
#include "lwip/ip_addr.h"
#include "lwip/netdb.h"
#include "lwip/netif.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include "lwip/tcp.h"
#include "mdns.h"
#include "network_interface.h"
#include "wifi_interface.h"
#include "nvs_flash.h"
#include "snapserver_rpc.h"
#include "stereo_pair.h"

#if CONFIG_ESP32_UDP_LOGGER_ENABLED
#include "esp32_udp_logger.h"
#endif

#include <sys/time.h>

#include "driver/i2s_std.h"
#include "driver/gpio.h"
#if CONFIG_IDF_TARGET_ESP32
#include "soc/io_mux_reg.h"
#endif
#include "driver/uart.h"
#include "soc/uart_pins.h"
#if CONFIG_USE_DSP_PROCESSOR
#include "dsp_processor.h"
#include "dsp_processor_settings.h"
#endif

#if !CONFIG_SNAPCLIENT_DISABLE_OPUS
// Opus decoder is implemented as a subcomponet from master git repo
#include "opus.h"
#endif

// flac decoder is implemented as a subcomponet from master git repo
#include "FLAC/stream_decoder.h"
#include "board_name.h"
#include "connection_handler.h"
#include "flash_vdd.h"
#include "heap_diag.h"
#include "sync_diag.h"
#include "esp_ota_ops.h"
#if CONFIG_SNAPCLIENT_BUTTONS
#include "buttons.h"
#endif
#include "player.h"
#include "settings_manager.h"
#include "snapcast.h"
#include "pcm_rechunk.h"
#include "snapcast_protocol_parser.h"
#include "ota_validate.h"
#include "ui_http_server.h"
#if CONFIG_DAC_TAS5805M
#include "tas5805m_settings.h"
#endif

#if CONFIG_SNAPCLIENT_STATELEDS
#include "stateleds.h"
#endif

// true until read_callback() runs for the current wire chunk: a frame decoded
// before that came from data of an earlier chunk still in libFLAC's bitreader
static bool isCachedChunk = false;

static FLAC__StreamDecoderReadStatus read_callback(
    const FLAC__StreamDecoder *decoder, FLAC__byte buffer[], size_t *bytes,
    void *client_data);
static FLAC__StreamDecoderWriteStatus write_callback(
    const FLAC__StreamDecoder *decoder, const FLAC__Frame *frame,
    const FLAC__int32 *const buffer[], void *client_data);
static void metadata_callback(const FLAC__StreamDecoder *decoder,
                              const FLAC__StreamMetadata *metadata,
                              void *client_data);
static void error_callback(const FLAC__StreamDecoder *decoder,
                           FLAC__StreamDecoderErrorStatus status,
                           void *client_data);

static FLAC__StreamDecoder *flacDecoder = NULL;

#define HTTP_TASK_PRIORITY 17
#define HTTP_TASK_CORE_ID (portNUM_PROCESSORS - 1)  // core 0 on single core chips
// Measured peak ~11.7 KB with Opus (its decoder keeps large arrays on the
// stack), ~2.5 KB with FLAC and PCM
#if CONFIG_SNAPCLIENT_DISABLE_OPUS
#define HTTP_TASK_STACK_SIZE (4 * 1024)
#else
#define HTTP_TASK_STACK_SIZE (13 * 1024)
#endif

TaskHandle_t t_main_task = NULL;
TaskHandle_t t_http_get_task = NULL;

// Consecutive FLAC__stream_decoder_process_single() calls that neither read
// input nor decoded a frame before the decoder is considered stuck
#define FLAC_MAX_IDLE_CALLS 16

// Opus packets have 2.5 to 120 ms, and their length can change within a stream:
// snapserver splits what it read into packets of 60, 40, 20 and 10 ms. The pcm
// chunks always have 20 ms, see pcm_rechunk_add().
#define OPUS_CHUNKS_PER_S 50
#define OPUS_MAX_FRAMES 48  // in one packet (RFC 6716, 3.2.5)

#define FAST_SYNC_LATENCY_BUF 10000      // in µs
#define NORMAL_SYNC_LATENCY_BUF 1000000  // in µs
// netconn_recv() timeout. Stays at 1 s also while the time filter fills: the
// loop then wakes on incoming data, so time requests go out right after it,
// as they do once the filter is full. With a 10 ms timeout the fill requests
// went out at arbitrary moments and the filter started up to ~200 µs off on
// Wi-Fi (median of 20 starts: +207 µs on a LyraT, +73 µs with this).
#define RECV_TIMEOUT_MS 1000
// At most this many time requests are in flight. If no reply came for this
// long, send the next one anyway.
#define TIME_REQUESTS_IN_FLIGHT 4
#define TIME_REPLY_TIMEOUT_US 500000

/* snapast parameters; configurable in menuconfig */
#define SNAPCAST_USE_SOFT_VOL CONFIG_SNAPCLIENT_USE_SOFT_VOL

/* Logging tag */
static const char *TAG = "SC";


// static QueueHandle_t playerChunkQueueHandle = NULL;
SemaphoreHandle_t timeSyncSemaphoreHandle = NULL;

static SemaphoreHandle_t idCounterSemaphoreHandle = NULL;
static SemaphoreHandle_t snapclientStateChangedMutex = NULL;

typedef struct snapcastSetting_s {
  playerSetting_t playerSetting;

  bool muted;
  uint32_t volume;
} snapcastSetting_t;

typedef struct audioDACdata_s {
  bool playerMute;
  bool stateMute;
  int volume;
} audioDACdata_t;

static audioDACdata_t audioDAC_data;
static QueueHandle_t audioDACQHdl = NULL;
static SemaphoreHandle_t audioDACSemaphore = NULL;
// Given by the main loop after it applied a DAC update (see audio_set_mute).
static SemaphoreHandle_t audioDACAppliedSem = NULL;
static void (*set_volume_cb)(int volume);
static void (*set_mute_cb)(bool mute, bool state);
static SemaphoreHandle_t snapclientStateMux = NULL;
static SemaphoreHandle_t i2sLockMutex = NULL;

void time_sync_msg_cb(void *args);

static char base_message_serialized[BASE_MESSAGE_SIZE];

//static const esp_timer_create_args_t tSyncArgs = {
//    .callback = &time_sync_msg_cb,
//    .dispatch_method = ESP_TIMER_TASK,
//    .name = "tSyncMsg",
//    .skip_unhandled_events = false};

struct netconn *lwipNetconn;

static int id_counter = 0;

#if !CONFIG_SNAPCLIENT_DISABLE_OPUS
static OpusDecoder *opusDecoder = NULL;
#endif

// Payload of the current wire chunk (Opus), filled by
// parse_wire_chunk_payload()
static decoderData_t decoderChunk = {
    .type = SNAPCAST_MESSAGE_INVALID,
    .inData = NULL,
    .timestamp = {0, 0},
    .outData = NULL,
    .bytes = 0,
    .capacity = 0,
};

// Not yet read input of the FLAC decoder: the codec header (flacInput), then
// the payload of each wire chunk. That one libFLAC reads straight from the
// connection (flacParser) into its own buffer: a wire chunk can be of any size,
// the server puts several frames into one if its chunk_ms is long.
static const uint8_t *flacInput = NULL;
static snapcast_protocol_parser_t *flacParser = NULL;
static uint32_t flacInputBytes = 0;
static bool flacReadFailed = false;  // the connection broke off in a payload
static uint32_t flacMaxBlocksize = 0;  // from STREAMINFO

// FLAC frame decoded by the last FLAC__stream_decoder_process_single() (at
// most one per call); flacChunk is NULL if it was dropped
static pcm_chunk_message_t *flacChunk = NULL;
static uint32_t flacChunkFrames = 0;
static bool flacChunkCached = false;

// FLAC frame timestamps: the wire chunk timestamp of the last anchor plus the
// frames decoded since. A frame that reads a new wire chunk re-anchors.
static bool flacAnchorValid = false;
static int64_t flacAnchorUs = 0;
static uint64_t flacAnchorFrames = 0;

#if !CONFIG_SNAPCLIENT_DISABLE_OPUS
// opus writes 16-bit samples, which PCM chunks in IRAM don't allow: decode
// one Opus frame here, then copy it into chunks with 32-bit writes
static opus_int16 *opusScratch = NULL;
static uint32_t opusScratchBytes = 0;
#endif

// stream the pcm pool was built for; a different one rebuilds it
typedef struct {
  uint32_t slotBytes;
  uint32_t slots;
  int32_t sr;
  uint8_t ch;
  uint8_t bits;
} pcm_pool_key_t;

static pcm_pool_key_t poolKey;        // pool in use
static pcm_pool_key_t poolFailedKey;  // last pool that didn't fit
// internal RAM free after that failure: pcm_pool_retry() tries again once the
// missing slots (poolFailedMissing) are free on top of it, e.g. after Improv
// provisioning ends. Waiting for only one slot retried on every few chunks
// without PSRAM, where Wi-Fi/lwIP buffers make the free size swing by more
static size_t poolFailedFree = 0;
static size_t poolFailedMissing = 0;  // bytes
static codec_type_t poolCodec = NONE;  // codec the pool is for

// FLAC: the pool is built after the first frame, once libFLAC has allocated
// its output buffers
static bool flacPoolPending = false;

// The stream isn't 16-bit stereo, the only format the decoders and the player
// handle: its chunks are skipped and playback stays stopped
static bool streamUnsupported = false;

static bool pcm_pool_ensure(playerSetting_t *setting);

/**
 *
 */
void time_sync_msg_cb(void *args) {
  base_message_t base_message_tx;
  //  struct timeval now;
  int64_t now;
  int rc1;
  uint8_t p_pkt[BASE_MESSAGE_SIZE + TIME_MESSAGE_SIZE];

//  uint8_t *p_pkt = (uint8_t *)malloc(BASE_MESSAGE_SIZE + TIME_MESSAGE_SIZE);
//  if (p_pkt == NULL) {
//    ESP_LOGW(
//        TAG,
//        "%s: Failed to get memory for time sync message. Skipping this round.",
//        __func__);
//
//    return;
//  }

  memset(p_pkt, 0, BASE_MESSAGE_SIZE + TIME_MESSAGE_SIZE);

  base_message_tx.type = SNAPCAST_MESSAGE_TIME;

  xSemaphoreTake(idCounterSemaphoreHandle, portMAX_DELAY);
  base_message_tx.id = id_counter++;
  xSemaphoreGive(idCounterSemaphoreHandle);

  base_message_tx.refersTo = 0;
  base_message_tx.received.sec = 0;
  base_message_tx.received.usec = 0;
  now = esp_timer_get_time();
  base_message_tx.sent.sec = now / 1000000;
  base_message_tx.sent.usec = now - base_message_tx.sent.sec * 1000000;
  base_message_tx.size = TIME_MESSAGE_SIZE;
  rc1 = base_message_serialize(&base_message_tx, (char *)&p_pkt[0],
                               BASE_MESSAGE_SIZE);
  if (rc1) {
    ESP_LOGE(TAG, "Failed to serialize base message for time");

    return;
  }

  rc1 = netconn_write(lwipNetconn, p_pkt, BASE_MESSAGE_SIZE + TIME_MESSAGE_SIZE,
                      NETCONN_COPY);
  
  if (rc1 != ERR_OK) {
    ESP_LOGW(TAG, "error writing timesync msg");

    return;
  }

//  free(p_pkt);

  // ESP_LOGI(TAG, "%s: sent time sync message, %u", __func__,
  // base_message_tx.id);
}

#if CONFIG_SNAPCLIENT_BUTTONS
/**
 * Tell the server about a volume or mute change made on this client.
 * Must be called from the http task, which owns lwipNetconn.
 */
static void client_info_msg_send(uint32_t volume, bool muted) {
  base_message_t base_message_tx;
  char base_message_serialized[BASE_MESSAGE_SIZE];
  client_info_message_t client_info = {.volume = volume, .muted = muted};
  char client_info_serialized[CLIENT_INFO_MESSAGE_SIZE];
  int client_info_size;
  int64_t now = esp_timer_get_time();
  int rc1;

  client_info_size = client_info_message_serialize(
      &client_info, client_info_serialized, CLIENT_INFO_MESSAGE_SIZE);
  if (client_info_size < 0) {
    ESP_LOGE(TAG, "Failed to serialize client info message");
    return;
  }

  base_message_tx.type = SNAPCAST_MESSAGE_CLIENT_INFO;
  xSemaphoreTake(idCounterSemaphoreHandle, portMAX_DELAY);
  base_message_tx.id = id_counter++;
  xSemaphoreGive(idCounterSemaphoreHandle);
  base_message_tx.refersTo = 0;
  base_message_tx.sent.sec = now / 1000000;
  base_message_tx.sent.usec = now - base_message_tx.sent.sec * 1000000;
  base_message_tx.received.sec = 0;
  base_message_tx.received.usec = 0;
  base_message_tx.size = client_info_size;
  if (base_message_serialize(&base_message_tx, base_message_serialized,
                             BASE_MESSAGE_SIZE)) {
    ESP_LOGE(TAG, "Failed to serialize base message for client info");
    return;
  }

  rc1 = netconn_write(lwipNetconn, base_message_serialized, BASE_MESSAGE_SIZE,
                      NETCONN_COPY);
  rc1 |= netconn_write(lwipNetconn, client_info_serialized, client_info_size,
                       NETCONN_COPY);
  if (rc1 != ERR_OK) {
    ESP_LOGW(TAG, "error writing client info msg");
  }
}
#endif  // CONFIG_SNAPCLIENT_BUTTONS

typedef struct {
  int64_t now;
  int64_t lastTimeSync;
  int64_t lastTimeSyncSent;
  uint64_t timeout;
  uint32_t inFlight;  // time requests still waiting for their reply
  int64_t lastRxStamp;  // arrival time of the last time reply
} time_sync_data_t;

/**
 *
 */
void time_sync_msg_received(base_message_t *base_message_rx,
                            time_message_t *time_message_rx,
                            time_sync_data_t *time_sync_data,
                            bool received_codec_header) {
  int64_t tmpDiffToServer, trx, tdif, ttx, diff;
  trx = (int64_t)base_message_rx->received.sec * 1000000LL +
        (int64_t)base_message_rx->received.usec;
  ttx = (int64_t)base_message_rx->sent.sec * 1000000LL +
        (int64_t)base_message_rx->sent.usec;
  tdif = trx - ttx;  //T4-T3
  ttx = (int64_t)time_message_rx->latency.sec * 1000000LL +
        (int64_t)time_message_rx->latency.usec; // T2-T1
  tmpDiffToServer = (ttx - tdif) / 2; //((T2-T1) - (-T3+T4))/2

  // clear diffBuffer if last update is
  // older than a minute
  diff = time_sync_data->now - time_sync_data->lastTimeSync;
  if (diff > 60000000LL) {
    ESP_LOGW(TAG,
             "Last time sync older "
             "than a minute. "
             "Clearing time buffer");

    reset_latency_buffer();

    time_sync_data->timeout = FAST_SYNC_LATENCY_BUF;

    // esp_timer_stop(time_sync_data->timeSyncMessageTimer);
    // if (received_codec_header == true) {
    //   if (!esp_timer_is_active(time_sync_data->timeSyncMessageTimer)) {
    //     esp_timer_start_periodic(time_sync_data->timeSyncMessageTimer,
    //                              time_sync_data->timeout);
    //   }
    // }
  }

#if USE_TIMEFILTER
  int32_t stale = player_latency_insert(tmpDiffToServer, (tdif + ttx) / 2, trx);
#else
  int32_t stale = player_latency_insert(tmpDiffToServer);
#endif
  (void)stale;  // only used by SYNC_DIAG

#if CONFIG_SNAPCLIENT_SYNC_DIAG
  {
    int64_t est = 0;
    bool full = false;
    get_own_diff_to_server(&est, trx);
    latency_buffer_full(&full);
    sync_diag_time_sample(trx, tdif + ttx, tmpDiffToServer, est, full,
                          stale > 0);
  }
#endif

  // ESP_LOGI(TAG, "Current latency:%lld:",
  // tmpDiffToServer);

  // store current time
  time_sync_data->lastTimeSync = time_sync_data->now;

  if (received_codec_header == true) {
    // if (!esp_timer_is_active(time_sync_data->timeSyncMessageTimer)) {
    //   esp_timer_start_periodic(time_sync_data->timeSyncMessageTimer,
    //                            time_sync_data->timeout);
    // }

    bool is_full = false;
    latency_buffer_full(&is_full);
    if ((is_full == true) &&
        (time_sync_data->timeout < NORMAL_SYNC_LATENCY_BUF)) {
      time_sync_data->timeout = NORMAL_SYNC_LATENCY_BUF;

      ESP_LOGI(TAG, "latency buffer full");

      // if (esp_timer_is_active(time_sync_data->timeSyncMessageTimer)) {
      //   esp_timer_stop(time_sync_data->timeSyncMessageTimer);
      // }

      // esp_timer_start_periodic(time_sync_data->timeSyncMessageTimer,
      //                          time_sync_data->timeout);
    } else if ((is_full == false) &&
               (time_sync_data->timeout > FAST_SYNC_LATENCY_BUF)) {
      time_sync_data->timeout = FAST_SYNC_LATENCY_BUF;

      ESP_LOGI(TAG, "latency buffer not full");

      // if (esp_timer_is_active(time_sync_data->timeSyncMessageTimer)) {
      //   esp_timer_stop(time_sync_data->timeSyncMessageTimer);
      // }

      // esp_timer_start_periodic(time_sync_data->timeSyncMessageTimer,
      //                          time_sync_data->timeout);
    }
  }
}

/**
 *
 */
static FLAC__StreamDecoderReadStatus read_callback(
    const FLAC__StreamDecoder *decoder, FLAC__byte buffer[], size_t *bytes,
    void *client_data) {
  if (flacInputBytes == 0) {
    *bytes = 0;
    return FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
  }

  isCachedChunk = false;

  size_t n = (flacInputBytes < *bytes) ? flacInputBytes : *bytes;
  if (flacInput != NULL) {
    memcpy(buffer, flacInput, n);
    flacInput += n;
  } else if (parse_wire_chunk_data(flacParser, buffer, n) != PARSER_OK) {
    flacReadFailed = true;
    *bytes = 0;
    return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
  }
  flacInputBytes -= n;
  *bytes = n;

  return FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
}

/**
 *
 */
static FLAC__StreamDecoderWriteStatus write_callback(
    const FLAC__StreamDecoder *decoder, const FLAC__Frame *frame,
    const FLAC__int32 *const buffer[], void *client_data) {
  size_t i;
  playerSetting_t *scSet = (playerSetting_t *)client_data;

  (void)decoder;

  if (frame->header.channels != scSet->ch) {
    ESP_LOGE(TAG,
             "ERROR: frame header reports different channel count %ld than "
             "previous metadata block %d",
             frame->header.channels, scSet->ch);
    return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
  }
  if (frame->header.bits_per_sample != scSet->bits) {
    ESP_LOGE(TAG,
             "ERROR: frame header reports different bps %ld than previous "
             "metadata block %d",
             frame->header.bits_per_sample, scSet->bits);
    return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
  }
  if (buffer[0] == NULL) {
    ESP_LOGE(TAG, "ERROR: buffer [0] is NULL");
    return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
  }
  if (buffer[1] == NULL) {
    ESP_LOGE(TAG, "ERROR: buffer [1] is NULL");
    return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
  }

  flacChunkFrames = frame->header.blocksize;
  flacChunkCached = isCachedChunk;

  // handle_chunk_message() sets the timestamp and submits it. Each frame
  // takes 4 bytes (16-bit stereo), see stream_format_supported().
  if (!pcm_pool_ready()) {
    // not built yet, or the buffer didn't fit (logged then)
    flacChunk = NULL;

    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
  }
  if ((size_t)frame->header.blocksize * 4 > pcm_pool_slot_bytes()) {
    flacChunk = NULL;
    ESP_LOGW(TAG, "FLAC frame of %lu frames doesn't fit a pcm chunk of %lu B",
             frame->header.blocksize, pcm_pool_slot_bytes());

    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
  }

  flacChunk = flacPoolPending ? NULL : player_chunk_get();
  if (flacChunk != NULL) {
    volatile uint32_t *sample = (volatile uint32_t *)flacChunk->payload;

    for (i = 0; i < frame->header.blocksize; i++) {
      // little endian, left channel in the lower half
      sample[i] = ((uint32_t)buffer[0][i] & 0xFFFF) |
                  ((uint32_t)buffer[1][i] << 16);
    }
    flacChunk->totalSize = frame->header.blocksize * 4;
  }

  return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

/**
 *
 */
void metadata_callback(const FLAC__StreamDecoder *decoder,
                       const FLAC__StreamMetadata *metadata,
                       void *client_data) {
  playerSetting_t *scSet = (playerSetting_t *)client_data;

  (void)decoder;

  if (metadata->type == FLAC__METADATA_TYPE_STREAMINFO) {
    // ESP_LOGI(TAG, "in flac meta cb");

    // save for later
    scSet->sr = metadata->data.stream_info.sample_rate;
    scSet->ch = metadata->data.stream_info.channels;
    scSet->bits = metadata->data.stream_info.bits_per_sample;
    flacMaxBlocksize = metadata->data.stream_info.max_blocksize;

    ESP_LOGI(TAG, "fLaC sampleformat: %ld:%d:%d", scSet->sr, scSet->bits,
             scSet->ch);

    // ESP_LOGE(TAG, "%s: data processed", __func__);
  }
}

/**
 *
 */
void error_callback(const FLAC__StreamDecoder *decoder,
                    FLAC__StreamDecoderErrorStatus status, void *client_data) {
  (void)decoder, (void)client_data;

  ESP_LOGE(TAG, "Got error callback: %s\n",
           FLAC__StreamDecoderErrorStatusString[status]);
}

/**
 * Snapclient state functions and types
 */

typedef enum { STOPPED = 0, IDLE, PLAYING, PAUSED } snapclient_state_t;
typedef enum { STOP = 0, START, RESTART, PAUSE, UNPAUSE } snapclient_commands_t;

typedef struct state_cb_s {
  void (*cb)(void);
  struct state_cb_s *next;
} state_cb_t;

static snapclient_state_t sc_state = STOPPED;
static state_cb_t *state_cb_head = NULL;

/**
 * Set mute state called by player
 */
void player_set_mute(bool mute) {
  set_mute_cb(mute, false);
}

/**
 * Set mute state called by snapclient
 */
void set_mute_state(bool mute) {
  set_mute_cb(mute, true);
}

/**
 * Sends command to http task, e.g. to start snapclient or pause player.
 */
void sc_send_command(snapclient_commands_t command) {
  if (t_http_get_task != NULL) {
    xTaskNotify(t_http_get_task, (uint32_t) command, eSetValueWithOverwrite);
  }
}

/**
 * Callback for player state changes, e.g. to send pause command to snapclient when player is paused.
 */
void on_player_state_paused(bool paused) {
  if (paused) {
    sc_send_command(PAUSE);
  } else {
    sc_send_command(UNPAUSE);
  }
}

void sc_start_snapclient() {
  sc_send_command(START);
}

void sc_restart_snapclient() {
  sc_send_command(RESTART);
}

/**
 * Called by the http task (from setup_network()) when it has picked the
 * network interface for a new connection. A RESTART still pending from
 * before, e.g. from the Ethernet takeover while the task waited for an IP,
 * is already taken care of: the connection uses the current default
 * interface. Left pending, it closed the new connection right after the
 * Hello and cost a 2 s back-off at every boot with Ethernet. Other commands
 * stay pending.
 */
void sc_drop_pending_restart(void) {
  uint32_t command;
  if (xTaskNotifyWait(0, 0, &command, 0) != pdTRUE) {
    return;
  }
  if (command == RESTART) {
    ESP_LOGI(TAG, "dropped a restart request from before this connection");
    return;
  }
  // not a restart: put it back, unless a newer command arrived meanwhile
  xTaskNotify(xTaskGetCurrentTaskHandle(), command, eSetValueWithoutOverwrite);
}

void sc_stop_snapclient() {
  sc_send_command(STOP);
}

/**
 * Pause snapclient. This will first pause the player. Snapclient is then paused by the player callback.
 */
void sc_pause_snapclient(bool pause) {
  pause_player(pause);
}

/**
 * Get snapclient state
 */
snapclient_state_t sc_get_snapclient_state(void) {
  xSemaphoreTake(snapclientStateMux, portMAX_DELAY);
  snapclient_state_t state = sc_state;
  xSemaphoreGive(snapclientStateMux);
  return state;
}

void sc_call_state_cb(void) {
  state_cb_t *current = state_cb_head;
  while (current != NULL) {
    if (current->cb != NULL) {
      current->cb();
    }
    current = current->next;
  }
}

/**
 * add callback to be called when snapclient state changes, e.g. from not started to started.
 * Callbacks needs to be implemented thread safe as they will be called from http task
 */
void sc_add_state_cb(void (*cb)()) {
  state_cb_t *new_cb = malloc(sizeof(state_cb_t));
  if (new_cb == NULL) {
    ESP_LOGE(TAG, "Failed to allocate memory for state callback");
    return;
  }
  new_cb->cb = cb;
  new_cb->next = state_cb_head;
  state_cb_head = new_cb;
}


// true once the server told us volume and mute on the current connection
static bool serverSettingsReceived = false;

/**
 * Apply volume and mute. While not playing they are only stored and get
 * applied when playback starts.
 */
static void apply_volume_and_mute(snapcastSetting_t *scSet, uint32_t volume,
                                  bool muted, bool playing) {

#if CONFIG_SNAPCLIENT_STATELEDS
  stateleds_setmute(muted);
#endif
  // Volume setting using ADF HAL
  // abstraction
  if (playing && scSet->muted != muted) {
#if SNAPCAST_USE_SOFT_VOL
    if (muted) {
      dsp_processor_set_volome(0.0);
    } else {
      dsp_processor_set_volome((double)volume / 100);
    }
#endif
    set_mute_state(muted);
  }

  if (playing && scSet->volume != volume) {
#if SNAPCAST_USE_SOFT_VOL
    if (!muted) {
      dsp_processor_set_volome((double)volume / 100);
    }
#else
    set_volume_cb(volume);
#endif
  }

  scSet->muted = muted;
  scSet->volume = volume;
}

/**
 *
 */
void server_settings_msg_received(
    server_settings_message_t *server_settings_message,
    snapcastSetting_t *scSet, bool playing) {
  // log mute state, buffer, latency
  ESP_LOGI(TAG, "Buffer length:  %ld", server_settings_message->buffer_ms);
  ESP_LOGI(TAG, "Latency:        %ld", server_settings_message->latency);
  ESP_LOGI(TAG, "Mute:           %d", server_settings_message->muted);
  ESP_LOGI(TAG, "Setting volume: %ld", server_settings_message->volume);

  apply_volume_and_mute(scSet, server_settings_message->volume,
                        server_settings_message->muted, playing);
  serverSettingsReceived = true;

  if (scSet->playerSetting.cDacLat_ms != server_settings_message->latency ||
      scSet->playerSetting.buf_ms != server_settings_message->buffer_ms) {
    scSet->playerSetting.cDacLat_ms = server_settings_message->latency;
    scSet->playerSetting.buf_ms = server_settings_message->buffer_ms;

    // a different buffer may need a different number of chunks
    pcm_pool_ensure(&(scSet->playerSetting));

    if (playing && player_send_snapcast_setting(&(scSet->playerSetting)) != pdPASS) {
      ESP_LOGE(TAG,
               "Failed to notify sync task. "
               "Did you init player?");

      // critical error
      esp_restart();
    }
  }
}

/**
 * Stops the player and frees the pcm pool, so a new decoder gets its memory
 * before the pool of the new stream takes the rest
 */
static void pcm_pool_release(void) {
  pcm_rechunk_discard();
  stop_player_and_wait();
  if (pcm_pool_destroy() == ESP_OK) {
    memset(&poolKey, 0, sizeof(poolKey));
  }
  memset(&poolFailedKey, 0, sizeof(poolFailedKey));
}

static bool pool_key_equal(const pcm_pool_key_t *a, const pcm_pool_key_t *b) {
  return (a->slotBytes == b->slotBytes) && (a->slots == b->slots) &&
         (a->sr == b->sr) && (a->ch == b->ch) && (a->bits == b->bits);
}

/**
 * Makes sure the pcm pool fits the stream in setting, whose chkInFrames is
 * the largest chunk in frames. Rebuilds it if not, after stopping the player,
 * which still plays the old stream. Returns true if a fitting pool exists.
 */
static bool pcm_pool_ensure(playerSetting_t *setting) {
  pcm_pool_key_t key;

  if ((setting->buf_ms == 0) || (setting->chkInFrames == 0) ||
      (setting->sr <= 0) || (setting->ch == 0) || (setting->bits == 0)) {
    // not known yet
    return false;
  }
  if (flacPoolPending) {
    // built after the first FLAC frame
    return false;
  }

  memset(&key, 0, sizeof(key));
  key.slotBytes =
      (setting->chkInFrames * setting->ch * (setting->bits / 8) + 3) & ~3u;
  key.slots = player_chunk_slots(setting->sr, setting->chkInFrames,
                                 setting->buf_ms);
  key.sr = setting->sr;
  key.ch = setting->ch;
  key.bits = setting->bits;

  if (pcm_pool_ready() && pool_key_equal(&key, &poolKey)) {
    return true;
  }
  if (!pcm_pool_ready() && pool_key_equal(&key, &poolFailedKey)) {
    // didn't fit before, don't try again for every chunk
    return false;
  }

  pcm_rechunk_discard();
  stop_player_and_wait();

  if (pcm_pool_ready() && (key.slotBytes == poolKey.slotBytes) &&
      (key.slots == poolKey.slots)) {
    // same chunks, only the format changed: the player restarts with it
    pcm_pool_flush();
    poolKey = key;

    return true;
  }

  if (pcm_pool_destroy() != ESP_OK) {
    return false;
  }
  memset(&poolKey, 0, sizeof(poolKey));

  uint32_t fit = 0;
  if (pcm_pool_build(key.slotBytes, key.slots, &fit) != ESP_OK) {
    poolFailedKey = key;
    poolFailedFree = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    poolFailedMissing = (size_t)(key.slots - fit) * key.slotBytes;
    ESP_LOGE(TAG,
             "server buffer of %u ms doesn't fit into RAM, playback stays "
             "stopped. Lower the buffer on the server (see README).",
             setting->buf_ms);

    return false;
  }

  memset(&poolFailedKey, 0, sizeof(poolFailedKey));
  poolKey = key;

  return true;
}

/**
 * After a pool didn't fit: tries again once the missing slots are free on
 * top of the free RAM at the failure, so playback starts without a stream change when memory gets
 * released (Improv provisioning ends 3 min after boot, a web or OTA session
 * closes).
 */
static void pcm_pool_retry(playerSetting_t *setting) {
  if (pcm_pool_ready() || (poolFailedKey.slots == 0)) {
    return;
  }
  if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) <
      poolFailedFree + poolFailedMissing) {
    return;
  }

  ESP_LOGI(TAG, "more RAM free now, trying the pcm pool again");
  memset(&poolFailedKey, 0, sizeof(poolFailedKey));
  pcm_pool_ensure(setting);
}

// what the player needs once the pool is built, mostly the I2S DMA buffers:
// 2 x 1023 frames of 2 x 32 bit at most
#define PLAYER_START_RAM (16 * 1024)

/**
 * The pool fit, but the player then couldn't get the RAM for its I2S DMA
 * buffers: frees the pool as if it hadn't fit, so the board doesn't stay
 * without RAM. pcm_pool_retry() tries again once PLAYER_START_RAM more is
 * free than now.
 */
static void pcm_pool_drop_if_player_no_mem(playerSetting_t *setting) {
  if (!player_take_start_no_mem()) {
    return;
  }

  pcm_pool_key_t key = poolKey;
  pcm_rechunk_discard();
  stop_player_and_wait();
  if (pcm_pool_destroy() != ESP_OK) {
    return;
  }
  memset(&poolKey, 0, sizeof(poolKey));
  if (key.slots == 0) {
    return;
  }
  poolFailedKey = key;
  poolFailedFree = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  poolFailedMissing = PLAYER_START_RAM;
  ESP_LOGE(TAG,
           "server buffer of %u ms leaves no RAM to start playback, playback "
           "stays stopped. Lower the buffer on the server (see README).",
           setting->buf_ms);
}

#if !CONFIG_SNAPCLIENT_DISABLE_OPUS
#if CONFIG_SPIRAM
// internal RAM to leave free for Wi-Fi and the web UI, as in pcm_pool.c
#define OPUS_INTERNAL_RESERVE (32 * 1024)
#endif

// The decoder state is one block (26 KB for stereo). With PSRAM a plain malloc() (as
// in opus_decoder_create()) puts it there, which makes decoding slower.
// opus_decoder_destroy() frees it.
static OpusDecoder *opus_decoder_new(opus_int32 rate, int channels,
                                     int *error) {
  size_t size = opus_decoder_get_size(channels);
  OpusDecoder *dec = NULL;

#if CONFIG_SPIRAM
  if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) >=
      size + OPUS_INTERNAL_RESERVE) {
    dec = (OpusDecoder *)heap_caps_malloc(size,
                                          MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  }
#endif
  if (dec == NULL) {
    dec = (OpusDecoder *)malloc(size);
  }
  if (dec == NULL) {
    *error = OPUS_ALLOC_FAIL;
    return NULL;
  }

  *error = opus_decoder_init(dec, rate, channels);
  ESP_LOGI(TAG, "opus decoder: %u B in %s", size,
           esp_ptr_internal(dec) ? "internal RAM" : "PSRAM");
  return dec;
}

static void opus_scratch_free(void) {
  free(opusScratch);
  opusScratch = NULL;
  opusScratchBytes = 0;
}

static void opus_scratch_reserve(uint32_t bytes) {
  if ((opusScratch != NULL) && (opusScratchBytes >= bytes)) {
    return;
  }

  opus_scratch_free();
  opusScratch = (opus_int16 *)heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
  if (opusScratch == NULL) {
    ESP_LOGE(TAG, "no memory for the opus decode buffer (%lu B)", bytes);
    return;
  }
  opusScratchBytes = bytes;
}
#endif

/**
 * Sets the timestamp of the frame decoded by the last
 * FLAC__stream_decoder_process_single() and queues it for playback
 */
static void flac_chunk_submit(playerSetting_t *scSet) {
  if (!flacAnchorValid) {
    // a frame from before the first wire chunk; can't happen after the
    // codec header
    player_chunk_discard(flacChunk);
    flacChunk = NULL;

    return;
  }

  int64_t us =
      flacAnchorUs + (int64_t)(flacAnchorFrames * 1000000ULL / scSet->sr);
  flacAnchorFrames += flacChunkFrames;

  if (flacChunk == NULL) {
    // dropped: no free chunk
    return;
  }

  flacChunk->timestamp.sec = us / 1000000LL;
  flacChunk->timestamp.usec = us % 1000000LL;

  player_chunk_submit(flacChunk);
  flacChunk = NULL;
}

/**
 * Checks the format from a codec header. If it isn't 16-bit stereo, logs it
 * once, has the stream's chunks skipped and frees the pcm pool.
 */
static bool stream_format_supported(const char *codecName,
                                    const playerSetting_t *scSet) {
  if ((scSet->bits == 16) && (scSet->ch == 2)) {
    return true;
  }

  ESP_LOGE(TAG,
           "%s with %d bit, %d channels is not supported (only 16 bit "
           "stereo), playback stays stopped",
           codecName, scSet->bits, scSet->ch);
  streamUnsupported = true;
  pcm_pool_release();

  return false;
}

/**
 *
 */
void codec_header_received(char *codecPayload, uint32_t codecPayloadLen,
                           codec_type_t codec, playerSetting_t *scSet,
                           time_sync_data_t *time_sync_data) {
  // A codec header starts a new stream (stream change, reconnect): its chunk
  // times don't continue the old stream's (24-50 ms off measured after a
  // switch between two 44.1 kHz FLAC streams). Stop the player like the
  // original client, which rebuilds decoder, stream and player on every codec
  // header: the next chunk flushes what is left of the old stream and starts
  // it again with a fresh initial sync. Otherwise, with an unchanged format,
  // the player kept playing the new chunks off by that much until a hard
  // resync ~2 s later.
  pcm_rechunk_discard();
  stop_player_and_wait();

  if (flacDecoder != NULL) {
    FLAC__stream_decoder_finish(flacDecoder);
    FLAC__stream_decoder_delete(flacDecoder);
    flacDecoder = NULL;
  }

  // the input buffer is sized for the new codec below
  decoder_chunk_reserve(&decoderChunk, 0);

  // largest chunk of the new stream, set below (FLAC) or by the first chunk
  // (Opus, PCM)
  scSet->chkInFrames = 0;
  flacAnchorValid = false;
  flacPoolPending = false;
  streamUnsupported = false;

  // The old decoder is gone; the new one allocates below. Free the pool of
  // another codec first, its memory is needed now. With the same codec (e.g.
  // a reconnect) the new decoder fits where the old one was.
  if (codec != poolCodec) {
    pcm_pool_release();
    poolCodec = codec;
  }

#if !CONFIG_SNAPCLIENT_DISABLE_OPUS
  if (opusDecoder != NULL) {
    opus_decoder_destroy(opusDecoder);
    opusDecoder = NULL;
  }
  opus_scratch_free();

  if (codec == OPUS) {
    uint16_t channels;
    uint32_t rate;
    uint16_t bits;

    memcpy(&rate, codecPayload + 4, sizeof(rate));
    memcpy(&bits, codecPayload + 8, sizeof(bits));
    memcpy(&channels, codecPayload + 10, sizeof(channels));

    scSet->bits = bits;
    scSet->ch = channels;
    scSet->sr = rate;

    ESP_LOGI(TAG, "Opus sample format: %ld:%d:%d\n", rate, bits, channels);

    if (stream_format_supported("Opus", scSet)) {
      int error = 0;

      opusDecoder = opus_decoder_new(scSet->sr, scSet->ch, &error);
      if (error != 0) {
        ESP_LOGI(TAG, "Failed to init opus coder");
        //critical error
        esp_restart();
      }

      ESP_LOGI(TAG, "Initialized opus Decoder: %d", error);

      decoder_chunk_reserve(&decoderChunk, 1);
    }
  } else
#endif
  if (codec == FLAC) {
    flacInput = (const uint8_t *)codecPayload;
    flacInputBytes = codecPayloadLen;
    flacMaxBlocksize = 0;

    flacDecoder = FLAC__stream_decoder_new();
    if (flacDecoder == NULL) {
      ESP_LOGE(TAG, "Failed to init flac decoder");
      //critical error
      esp_restart();
    }

    FLAC__StreamDecoderInitStatus init_status =
        FLAC__stream_decoder_init_stream(
            flacDecoder, read_callback, NULL, NULL, NULL, NULL, write_callback,
            metadata_callback, error_callback, scSet);
    if (init_status != FLAC__STREAM_DECODER_INIT_STATUS_OK) {
      ESP_LOGE(TAG, "ERROR: initializing decoder: %s\n",
               FLAC__StreamDecoderInitStatusString[init_status]);

      //critical error
      esp_restart();
    }

    FLAC__stream_decoder_process_until_end_of_metadata(flacDecoder);

    // codecPayload is freed after this returns. libFLAC reads the whole
    // header into its bitreader at once, so nothing should be left.
    if (flacInputBytes > 0) {
      ESP_LOGW(TAG, "%lu bytes of the FLAC codec header not read",
               flacInputBytes);
    }
    flacInput = NULL;
    flacInputBytes = 0;

    if (stream_format_supported("FLAC", scSet)) {
      // pcm chunks hold one FLAC frame; the pool is built after the first
      // frame (see handle_chunk_message())
      scSet->chkInFrames = flacMaxBlocksize;
      flacPoolPending = true;
    } else {
      // only needed to read the header
      FLAC__stream_decoder_finish(flacDecoder);
      FLAC__stream_decoder_delete(flacDecoder);
      flacDecoder = NULL;
    }

    // ESP_LOGI(TAG, "%s: processed codec header",
    // __func__);
  } else if (codec == PCM) {
    uint16_t channels;
    uint32_t rate;
    uint16_t bits;

    memcpy(&channels, codecPayload + 22, sizeof(channels));
    memcpy(&rate, codecPayload + 24, sizeof(rate));
    memcpy(&bits, codecPayload + 34, sizeof(bits));

    scSet->bits = bits;
    scSet->ch = channels;
    scSet->sr = rate;

    ESP_LOGI(TAG, "pcm sampleformat: %ld:%d:%d", scSet->sr, scSet->bits,
             scSet->ch);

    stream_format_supported("PCM", scSet);
  } else {
    ESP_LOGE(TAG,
             "codec header decoder "
             "shouldn't get here after "
             "codec string was detected");

    //critical error
    esp_restart();
  }

  if (player_send_snapcast_setting(scSet) != pdPASS) {
    ESP_LOGE(TAG,
             "Failed to notify sync task. "
             "Did you init player?");

    //critical error
    esp_restart();
  }

  // ESP_LOGI(TAG, "done codec header msg");

  // esp_timer_stop(time_sync_data->timeSyncMessageTimer);
  // if (!esp_timer_is_active(time_sync_data->timeSyncMessageTimer)) {
  //   esp_timer_start_periodic(time_sync_data->timeSyncMessageTimer,
  //                            time_sync_data->timeout);
  // }
}

#if CONFIG_ESP_CONSOLE_UART_DEFAULT && (CONFIG_ESP_CONSOLE_UART_NUM == 0) && \
    ENABLE_WIFI_PROVISIONING
#define MCLK_MAY_SHARE_CONSOLE_RX 1
#endif

#if MCLK_MAY_SHARE_CONSOLE_RX
// I2S MCLK on the console RX pin (GPIO3 on the ESP32, e.g. the ADAU1961
// board, where a resistor separates it from the USB-UART): once the I2S
// driver owns the pin Improv receives nothing. Playback waits until Improv
// has ended.
static bool mclkOnConsoleRx = false;

static void console_rx_pin_restore(void) {
  // deleting an I2S channel leaves the pin an output of the GPIO matrix
  gpio_reset_pin(U0RXD_GPIO_NUM);
  uart_set_pin(UART_NUM_0, UART_PIN_NO_CHANGE, U0RXD_GPIO_NUM,
               UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
}

static void player_wait_for_console_rx(void) {
  if (!mclkOnConsoleRx) {
    return;
  }
  static bool logged = false;
  if (wifi_improv_active()) {
    if (!logged) {
      ESP_LOGI(TAG, "MCLK is on the console RX pin: playback waits until "
                    "Improv provisioning has ended");
      logged = true;
    }
    player_hold_start(true);
    return;
  }
  mclkOnConsoleRx = false;
  player_hold_start(false);
  if (logged) {
    ESP_LOGI(TAG, "Improv ended, playback can start");
  }
}
#endif

/**
 * Decodes the wire chunk into pcm chunks and queues them for playback. Reads
 * the payload of a FLAC chunk from the connection (see flacInput), the other
 * codecs have it from parse_wire_chunk_payload().
 */
static parser_return_state_t handle_chunk_message(
    snapcast_protocol_parser_t *parser, codec_type_t codec,
    playerSetting_t *scSet, pcm_chunk_message_t **pcmData,
    wire_chunk_message_t *wire_chnk) {
  pcm_pool_drop_if_player_no_mem(scSet);
  pcm_pool_retry(scSet);
#if MCLK_MAY_SHARE_CONSOLE_RX
  player_wait_for_console_rx();
#endif

  switch (codec) {
#if !CONFIG_SNAPCLIENT_DISABLE_OPUS
    case OPUS: {
      if (decoderChunk.bytes == 0) {
        break;
      }

      int64_t wireUs = (int64_t)wire_chnk->timestamp.sec * 1000000LL +
                       (int64_t)wire_chnk->timestamp.usec;
      const unsigned char *frames[OPUS_MAX_FRAMES];
      opus_int16 frameBytes[OPUS_MAX_FRAMES];
      unsigned char toc;
      int cnt = opus_packet_parse(decoderChunk.inData, decoderChunk.bytes,
                                  &toc, frames, frameBytes, NULL);
      if (cnt <= 0) {
        ESP_LOGE(TAG, "invalid opus packet: %d", cnt);
        break;
      }

      uint32_t samples = opus_packet_get_samples_per_frame(&toc, scSet->sr);
      uint32_t chunkFrames = scSet->sr / OPUS_CHUNKS_PER_S;
      // before the pool, which takes what is left. Only frames of 40 and 60 ms
      // (speech at a low bitrate) need more than one chunk.
      opus_scratch_reserve((samples > chunkFrames ? samples : chunkFrames) *
                           scSet->ch * sizeof(opus_int16));
      if (scSet->chkInFrames != chunkFrames) {
        scSet->chkInFrames = chunkFrames;
        pcm_pool_ensure(scSet);
      }
      if (opusScratch == NULL) {
        break;
      }

      // One frame at a time, so the buffer needn't hold a long packet. Each
      // gets the TOC byte of a packet with one frame (code 0), in place of the
      // byte before it: the header or the end of the frame decoded last.
      for (int i = 0; i < cnt; i++) {
        unsigned char *packet = (unsigned char *)frames[i] - 1;
        packet[0] = toc & 0xFC;

        // decode even without a free chunk, the decoder keeps state
        int decoded = opus_decode(opusDecoder, packet, frameBytes[i] + 1,
                                  opusScratch, samples, 0);
        if (decoded < 0) {
          ESP_LOGE(TAG, "opus_decode failed: %d", decoded);
          break;
        }

        pcm_rechunk_add(opusScratch, decoded,
                        wireUs + (int64_t)i * samples * 1000000LL / scSet->sr,
                        scSet->sr);
      }

      break;
    }
#endif

    case FLAC: {
      int64_t wireUs = (int64_t)wire_chnk->timestamp.sec * 1000000LL +
                       (int64_t)wire_chnk->timestamp.usec;
      bool anchorPending = true;

      isCachedChunk = true;

      flacInput = NULL;
      flacParser = parser;
      flacInputBytes = wire_chnk->size;
      flacReadFailed = false;

      // Ends when libFLAC has read all of the chunk. Frames still in its
      // bitreader then are decoded with the next chunk.
      uint32_t idleCalls = 0;
      while (flacInputBytes > 0) {
        uint32_t bytesBefore = flacInputBytes;

        flacChunk = NULL;
        flacChunkFrames = 0;
        FLAC__bool ok = FLAC__stream_decoder_process_single(flacDecoder);
        if (flacReadFailed) {
          // the caller closes the connection, which deletes the decoder
          flacInputBytes = 0;
          return PARSER_RESTART_CONNECTION;
        }

        if ((flacChunkFrames > 0) && flacPoolPending) {
          // libFLAC has its output buffers now: the pool gets what is left.
          // This frame had no chunk and is dropped.
          flacPoolPending = false;
          pcm_pool_ensure(scSet);
        }

        if (flacChunkFrames > 0) {
          // the first frame that read this wire chunk starts at its
          // timestamp; frames before it continue the previous chunk
          if (!flacChunkCached && anchorPending) {
            flacAnchorUs = wireUs;
            flacAnchorFrames = 0;
            flacAnchorValid = true;
            anchorPending = false;
          }
          flac_chunk_submit(scSet);
        }

        bool idle = (flacInputBytes == bytesBefore) && (flacChunkFrames == 0);
        idleCalls = idle ? idleCalls + 1 : 0;
        if (!ok || (idleCalls > FLAC_MAX_IDLE_CALLS)) {
          ESP_LOGE(TAG, "%s: FLAC decoder stuck (%s), dropping %lu bytes",
                   __func__,
                   FLAC__stream_decoder_get_resolved_state_string(flacDecoder),
                   flacInputBytes);

          // drop the rest of the chunk and search for the next frame sync
          wire_chunk_message_t rest = {.size = flacInputBytes};
          flacInputBytes = 0;
          FLAC__stream_decoder_flush(flacDecoder);
          if (parse_wire_chunk_skip(parser, &rest) != PARSER_OK) {
            return PARSER_RESTART_CONNECTION;
          }
        }
      }

      break;
    }

    case PCM: {
      uint32_t frameBytes = (uint32_t)scSet->ch * (scSet->bits / 8);
      uint32_t frames = (frameBytes > 0) ? (wire_chnk->size / frameBytes) : 0;

      if (frames != scSet->chkInFrames) {
        // first chunk, or the server changed the chunk size: it sizes the
        // pool and is dropped
        player_chunk_discard(*pcmData);
        *pcmData = NULL;

        scSet->chkInFrames = frames;
        pcm_pool_ensure(scSet);

        break;
      }

      if (*pcmData) {
        (*pcmData)->timestamp = wire_chnk->timestamp;
        (*pcmData)->totalSize = wire_chnk->size & ~3u;

        player_chunk_submit(*pcmData);
        *pcmData = NULL;
      }

      break;
    }

    default: {
      // This should not happen, because codec header message should have been
      // parsed before and codec should have been set to a supported value.
      ESP_LOGE(TAG, "Decoder (2) not supported. This should never happen!");
      // critical error
      esp_restart();

      break;
    }
  }

  return PARSER_OK;
}

void update_state(bool *received_wire_chnk, bool *playback, bool paused) {
  static int64_t last = 0;
  // Read the shared state, not a private copy: a new connection resets
  // sc_state to IDLE, and a copy still saying PLAYING would never set it
  // back (codec stays stopped, Wi-Fi power save stays on)
  snapclient_state_t state = sc_get_snapclient_state();
  if ((paused || state != PLAYING) && (!paused || state != PAUSED) && *received_wire_chnk) {
    xSemaphoreTake(snapclientStateMux, portMAX_DELAY);
    if (paused) {
      sc_state = PAUSED;
      *playback = false;
      ESP_LOGI(TAG, "Set paused");
    }else{
      sc_state = PLAYING;
      ESP_LOGI(TAG, "Set playing");
      *playback = true;
    }
    xSemaphoreGive(snapclientStateMux);
    sc_call_state_cb();
    last = esp_timer_get_time();
    *received_wire_chnk = false;
  }
  else if (state == PLAYING || state == PAUSED) {
    int64_t now = esp_timer_get_time();
    if (now-last > 1000000) { //update once per sec
      if (!(*received_wire_chnk)) {
        xSemaphoreTake(snapclientStateMux, portMAX_DELAY);
        sc_state = IDLE;
        *playback = false;
        xSemaphoreGive(snapclientStateMux);
        sc_call_state_cb();
      ESP_LOGI(TAG, "Set idle");
      }
      last = now;
      *received_wire_chnk = false;
    }
  }

}


/*
 * returns:
 * 0 if a message was (partially) processed sucessfully
 * -1 if network needs restart
 */
int process_data(snapcast_protocol_parser_t *parser,
                 time_sync_data_t *time_sync_data, bool *received_codec_header,
                 codec_type_t *codec, snapcastSetting_t *scSet,
                 pcm_chunk_message_t **pcmData, bool *playback, bool paused) {
  base_message_t base_message_rx;

  static bool received_wire_chnk = false;
  update_state(&received_wire_chnk, playback, paused);

  if (parse_base_message(parser, &base_message_rx) != PARSER_OK) {
    return -1;  // restart connection
  }
  time_sync_data->now = esp_timer_get_time();
  int64_t rx_stamp = time_sync_data->now;
  if (base_message_rx.type == SNAPCAST_MESSAGE_TIME) {
    // Time sync needs the time the reply arrived, not when it got parsed:
    // it waits behind the audio queued before it (up to ~10 ms of decoding),
    // and half of that delay would end up in the server time offset
    int64_t arrived = connection_arrival_us(connection_bytes_consumed() - 1);
    // Unknown (-1): the parser fell more than the ring behind, or it read
    // the bytes before lwIP stamped them (lwIP queues a segment, then raises
    // the event, and runs on the other core). Then the parse time stays: in
    // the second case the bytes arrived only microseconds ago.
    if (arrived > 0) {
      rx_stamp = arrived;
    }
  }
  base_message_rx.received.sec = rx_stamp / 1000000;
  base_message_rx.received.usec = rx_stamp - base_message_rx.received.sec * 1000000;
  sync_diag_msg(base_message_rx.type,
                (int64_t)base_message_rx.sent.sec * 1000000LL +
                    base_message_rx.sent.usec,
                rx_stamp);

  switch (base_message_rx.type) {
    case SNAPCAST_MESSAGE_WIRE_CHUNK: {
      wire_chunk_message_t wire_chnk = {{0, 0}, 0, NULL};  // is wire_chnk.payload ever used?
      if (*received_codec_header && streamUnsupported) {
        // not counted as received, so the client goes idle
        if (parser_skip_typed_message(parser, &base_message_rx) != PARSER_OK) {
          return -1;
        }
        return 0;
      }
      received_wire_chnk = true;
      // skip this wires chunk message if codec header message was not received yet!
      if (*received_codec_header == false || paused) {
        if (parser_skip_typed_message(parser, &base_message_rx) != PARSER_OK) {
          return -1;
        }
        return 0;
      }

      if (parse_wire_chunk_header(parser, &base_message_rx, &wire_chnk) != PARSER_OK) {
        return -1;
      }
      // After a stall the backlog arrives late: skip what can't be played
      // in time instead of decoding it for the player to drop
      if (player_chunk_too_late((int64_t)wire_chnk.timestamp.sec * 1000000LL +
                                wire_chnk.timestamp.usec)) {
        if (parse_wire_chunk_skip(parser, &wire_chnk) != PARSER_OK) {
          return -1;
        }
        if ((*codec == FLAC) && (flacDecoder != NULL)) {
          // no partial frame may stay in the bitreader, and the next frame
          // takes its timestamp from its own wire chunk
          FLAC__stream_decoder_flush(flacDecoder);
          flacAnchorValid = false;
        }
        pcm_rechunk_discard();
        return 0;
      }
      if (parse_wire_chunk_payload(parser, &base_message_rx, *codec, pcmData, &wire_chnk, &decoderChunk) != PARSER_OK) {
        return -1;
      }
      if (handle_chunk_message(parser, *codec, &(scSet->playerSetting), pcmData, &wire_chnk) != PARSER_OK) {
        return -1;
      }
      return 0;
    }

    case SNAPCAST_MESSAGE_CODEC_HEADER: {
      char *codecPayload = NULL;
      uint32_t codecPayloadLen = 0;
      int return_value = 0;
      if (parse_codec_header_message(parser, received_codec_header, codec, &codecPayload, &codecPayloadLen) != PARSER_OK) {
        return_value = -1;
      } else {
        codec_header_received(codecPayload, codecPayloadLen, *codec, &(scSet->playerSetting), time_sync_data);
      }

      // in all cases: free Payload
      if (codecPayload != NULL) {
        free(codecPayload);
      }

      return return_value;
    }

    case SNAPCAST_MESSAGE_SERVER_SETTINGS: {
      server_settings_message_t server_settings_message;
      if (parse_sever_settings_message(parser, &base_message_rx, &server_settings_message) != PARSER_OK) {
        return -1;
      }
      server_settings_msg_received(&server_settings_message, scSet, *playback);
      return 0;
    }

    case SNAPCAST_MESSAGE_TIME: {
      time_message_t time_message_rx;
      if (parse_time_message(parser, &base_message_rx, &time_message_rx) != PARSER_OK) {
        return -1;
      }
      if (time_sync_data->inFlight > 0) {
        time_sync_data->inFlight--;
      }
      // round trip: (T2 - T1) from the server + (T4 - T3) here
      sync_diag_time_reply(
          (int64_t)time_message_rx.latency.sec * 1000000LL +
              time_message_rx.latency.usec + rx_stamp -
              ((int64_t)base_message_rx.sent.sec * 1000000LL +
               base_message_rx.sent.usec),
          rx_stamp == time_sync_data->lastRxStamp);
      // Replies that arrived in the same TCP segment share one arrival
      // stamp: they were held up on the way, so their round trip says little
      // about the offset, and the time filter rejects duplicate stamps.
      if (rx_stamp == time_sync_data->lastRxStamp) {
        ESP_LOGD(TAG, "time reply with duplicate arrival stamp skipped");
        return 0;
      }
      time_sync_data->lastRxStamp = rx_stamp;
      time_sync_msg_received(&base_message_rx, &time_message_rx, time_sync_data, *received_codec_header);
      return 0;
    }

    default: {
      if (parser_skip_typed_message(parser, &base_message_rx) != PARSER_OK) {
        return -1;
      }

      ESP_LOGI(TAG, "done skipping typed message %d", base_message_rx.type);
      return 0;
    }
  }
  // should never reach this
  return 0;
}

#if CONFIG_SNAPCLIENT_BUTTONS
static QueueHandle_t buttonActionQHdl = NULL;
// presses lost to a full queue, counted by button_action_cb() and logged by
// handle_button_actions(). Only the esp_timer task writes it.
static volatile uint32_t buttonActionsDropped = 0;

/**
 * Called from the button timer task, hand the action over to the http task.
 * No logging here: the esp_timer task has a small stack.
 */
static void button_action_cb(buttons_action_t action) {
  if (xQueueSend(buttonActionQHdl, &action, 0) != pdTRUE) {
    buttonActionsDropped++;
  }
}

static void init_buttons(void) {
  buttonActionQHdl = xQueueCreate(8, sizeof(buttons_action_t));
  if (buttonActionQHdl == NULL) {
    ESP_LOGE(TAG, "Failed to create button queue");
    return;
  }
  if (buttons_init(button_action_cb) != ESP_OK) {
    ESP_LOGW(TAG, "Buttons not available");
  }
}

/**
 * Apply queued button presses. Runs in the http task, which owns the volume
 * state and the connection.
 */
static void handle_button_actions(snapcastSetting_t *scSet, bool playing) {
  static uint32_t droppedLogged = 0;
  buttons_action_t action;
  int32_t volume = scSet->volume;
  bool muted = scSet->muted;

  if (buttonActionQHdl == NULL) {
    return;
  }

  uint32_t dropped = buttonActionsDropped;
  if (dropped != droppedLogged) {
    ESP_LOGW(TAG, "button queue full, %lu presses dropped",
             (unsigned long)(dropped - droppedLogged));
    droppedLogged = dropped;
  }

  while (xQueueReceive(buttonActionQHdl, &action, 0) == pdTRUE) {
    // until the server sent our volume we can't step from it
    if (!serverSettingsReceived) {
      ESP_LOGI(TAG, "button ignored, not connected yet");
      continue;
    }

    switch (action) {
      case BUTTONS_ACTION_VOLUME_UP:
        volume += CONFIG_SNAPCLIENT_BUTTONS_VOLUME_STEP;
        if (volume > 100) {
          volume = 100;
        }
        break;
      case BUTTONS_ACTION_VOLUME_DOWN:
        volume -= CONFIG_SNAPCLIENT_BUTTONS_VOLUME_STEP;
        if (volume < 0) {
          volume = 0;
        }
        break;
      case BUTTONS_ACTION_PLAY_PAUSE:
        // TODO: play/pause the stream via JSON-RPC, until then toggle mute
        muted = !muted;
        break;
      case BUTTONS_ACTION_NEXT:
      case BUTTONS_ACTION_PREVIOUS:
        // TODO: needs Stream.Control via JSON-RPC
        ESP_LOGI(TAG, "next/previous not supported yet");
        break;
    }
  }

  if ((uint32_t)volume != scSet->volume || muted != scSet->muted) {
    ESP_LOGI(TAG, "button: volume %ld%s", volume,
             muted ? " (muted)" : "");
    apply_volume_and_mute(scSet, volume, muted, playing);
    client_info_msg_send(volume, muted);
  }
}
#endif  // CONFIG_SNAPCLIENT_BUTTONS

typedef struct
{
  time_sync_data_t *time_sync_data;
  bool *received_codec_header;
} before_receive_callback_data_t;


void before_receive_callback(before_receive_callback_data_t *data) {
  //unpack
  time_sync_data_t *time_sync_data = data->time_sync_data;
  bool received_codec_header = *data->received_codec_header;

  time_sync_data->now = esp_timer_get_time();
  // send time sync message, but keep only a few in flight: on a slow link
  // (RTT 250 ms) fast sync would otherwise keep ~25 requests in flight and
  // the replies arrive in bursts
  int64_t since_sent = time_sync_data->now - time_sync_data->lastTimeSyncSent;
  if (since_sent >= TIME_REPLY_TIMEOUT_US) {
    if (time_sync_data->inFlight > 0) {
      sync_diag_time_timeout();
    }
    time_sync_data->inFlight = 0;  // replies overdue, don't wait for them
  }
  // back to fast sync as soon as the time filter was reset (player start
  // after Wi-Fi power save), not only when the next slow reply arrives: that
  // took up to 1 s (~0.75 s measured) before the refill even began
  if (received_codec_header &&
      time_sync_data->timeout > FAST_SYNC_LATENCY_BUF) {
    bool is_full = true;
    latency_buffer_full(&is_full);
    if (!is_full) {
      time_sync_data->timeout = FAST_SYNC_LATENCY_BUF;
      ESP_LOGI(TAG, "latency buffer not full");
    }
  }
  if (received_codec_header && since_sent >= (int64_t)time_sync_data->timeout &&
      time_sync_data->inFlight < TIME_REQUESTS_IN_FLIGHT) {
    time_sync_msg_cb(NULL);
    sync_diag_time_sent();
    time_sync_data->lastTimeSyncSent = time_sync_data->now;
    time_sync_data->inFlight++;
    
    // ESP_LOGI(TAG, "time sync sent after %lluus", timeout);
  }
}


void network_state_cb(void) {
  static snapclient_state_t prev_state = STOPPED;
  snapclient_state_t state = sc_get_snapclient_state();
  if (state == PLAYING) {
    network_playback_started();
  } else if (prev_state == PLAYING) {
    network_playback_stopped();
  }
  prev_state = state;
}

/**
 *
 */
static void http_get_task(void *pvParameters) {
  connection_t connection;
  connection.firstNetBuf = NULL;
  connection.rc1 = ERR_OK;
  connection.netif = NULL;
  int rc1;  // for local scope (handshake), independent of connection.rc1
  base_message_t base_message_rx;
  hello_message_t hello_message;
  char *hello_message_serialized = NULL;
  static char device_hostname[64] = {0};  // Buffer for hostname
  int result;
  time_sync_data_t time_sync_data;
  time_sync_data.lastTimeSync = 0;
  time_sync_data.lastTimeSyncSent = 0;
  time_sync_data.inFlight = 0;
  time_sync_data.lastRxStamp = 0;
  bool received_codec_header = false;
  codec_type_t codec = NONE;
  snapcastSetting_t scSet;
  pcm_chunk_message_t *pcmData = NULL;
  uint32_t command = STOP;
  bool paused = false;
  bool playback = false;

  // create a timer to send time sync messages every x µs
//  esp_timer_create(&tSyncArgs, &time_sync_data.timeSyncMessageTimer);

  idCounterSemaphoreHandle = xSemaphoreCreateMutex();
  if (idCounterSemaphoreHandle == NULL) {
    ESP_LOGE(TAG, "can't create id Counter Semaphore");

    esp_restart();
  }

  while (1) {
    // do some house keeping
    {
//      esp_timer_stop(time_sync_data.timeSyncMessageTimer);

      received_codec_header = false;

      xSemaphoreTake(idCounterSemaphoreHandle, portMAX_DELAY);
      id_counter = 0;
      xSemaphoreGive(idCounterSemaphoreHandle);

#if !CONFIG_SNAPCLIENT_DISABLE_OPUS
      if (opusDecoder != NULL) {
        opus_decoder_destroy(opusDecoder);
        opusDecoder = NULL;
      }
#endif

      if (flacDecoder != NULL) {
        FLAC__stream_decoder_finish(flacDecoder);
        FLAC__stream_decoder_delete(flacDecoder);
        flacDecoder = NULL;
      }

      decoder_chunk_reserve(&decoderChunk, 0);

      // a PCM chunk the connection broke off in
      pcm_rechunk_discard();
      player_chunk_discard(pcmData);
      pcmData = NULL;
#if !CONFIG_SNAPCLIENT_DISABLE_OPUS
      opus_scratch_free();
#endif

      if (decoderChunk.outData) {
        free(decoderChunk.outData);
        decoderChunk.outData = NULL;
      }
    }

    // block if state = STOPPED
    xSemaphoreTake(snapclientStateMux, portMAX_DELAY);
    if (sc_state == STOPPED) {
      xSemaphoreGive(snapclientStateMux);
      sc_call_state_cb();  // call callbacks here so we can be sure that netconn is closed. Player task could still be running.
      command = STOP;
      while(command != START) {
        xTaskNotifyWait( 0, 0, &command, portMAX_DELAY);
      }
      xSemaphoreTake(snapclientStateMux, portMAX_DELAY);
    }
    sc_state = IDLE;
    xSemaphoreGive(snapclientStateMux);
    sc_call_state_cb();
    playback = false;

    // NETWORK setup ends here ( or before getting mac address )
    setup_network(&connection.netif);

    //if (reset_latency_buffer() < 0) {
    //  ESP_LOGE(TAG,
    //           "reset_diff_buffer: couldn't reset median filter long. STOP");
    //  return;
    //}

    uint8_t base_mac[6];
#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || \
    CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
    // Get runtime MAC address for Eth Interface (reflects unified MAC if applied)
    char eth_mac_address[18];
    {
      esp_netif_t *eth_nif = network_get_netif_from_desc(NETWORK_INTERFACE_DESC_ETH);
      if (eth_nif && esp_netif_get_mac(eth_nif, base_mac) == ESP_OK) {
        // Use runtime MAC from netif (matches what's on the wire)
      } else {
        esp_read_mac(base_mac, ESP_MAC_ETH);  // fallback to eFuse
      }
    }
    snprintf(eth_mac_address, sizeof(eth_mac_address),
             "%02X:%02X:%02X:%02X:%02X:%02X", base_mac[0],
             base_mac[1], base_mac[2], base_mac[3], base_mac[4], base_mac[5]);
    ESP_LOGI(TAG, "eth mac: %s", eth_mac_address);
#endif
    // Get MAC address for WiFi station
    char mac_address[18];
    esp_read_mac(base_mac, ESP_MAC_WIFI_STA);
    snprintf(mac_address, sizeof(mac_address),
             "%02X:%02X:%02X:%02X:%02X:%02X", base_mac[0],
             base_mac[1], base_mac[2], base_mac[3], base_mac[4], base_mac[5]);
    ESP_LOGI(TAG, "sta mac: %s", mac_address);
    srpc_set_client_id(mac_address);  // our id on the server, see hello

    time_sync_data.now = esp_timer_get_time();

    // init base message
    base_message_rx.type = SNAPCAST_MESSAGE_HELLO;
    xSemaphoreTake(idCounterSemaphoreHandle, portMAX_DELAY);
    base_message_rx.id = id_counter++;
    xSemaphoreGive(idCounterSemaphoreHandle);

    base_message_rx.refersTo = 0x0000;
    base_message_rx.sent.sec = time_sync_data.now / 1000000;
    base_message_rx.sent.usec =
        time_sync_data.now - base_message_rx.sent.sec * 1000000;
    base_message_rx.received.sec = 0;
    base_message_rx.received.usec = 0;
    base_message_rx.size = 0x00000000;

    // init hello message
    hello_message.mac = mac_address;

    // Get hostname from NVS or fallback to a sensible default
    if (settings_get_hostname(device_hostname, sizeof(device_hostname)) !=
        ESP_OK) {
      strncpy(device_hostname, "snapclient", sizeof(device_hostname) - 1);
    }
    hello_message.hostname = device_hostname;

    hello_message.version = (char *)esp_app_get_description()->version;
    hello_message.client_name = "libsnapcast";
    hello_message.os = "esp32";
    hello_message.arch = "xtensa";
    hello_message.instance = 1;
    hello_message.id = mac_address;
    hello_message.protocol_version = 2;

    if (hello_message_serialized == NULL) {
      hello_message_serialized = hello_message_serialize(
          &hello_message, (size_t *)&(base_message_rx.size));
      if (!hello_message_serialized) {
        ESP_LOGE(TAG, "Failed to serialize hello message");
        // critical error
        esp_restart();
      }
    }

    result = base_message_serialize(&base_message_rx, base_message_serialized,
                                    BASE_MESSAGE_SIZE);
    if (result) {
      ESP_LOGE(TAG, "Failed to serialize base message");
      // critical error
      esp_restart();
    }

    rc1 = netconn_write(lwipNetconn, base_message_serialized, BASE_MESSAGE_SIZE,
                        NETCONN_COPY);
    rc1 |= netconn_write(lwipNetconn, hello_message_serialized,
                        base_message_rx.size, NETCONN_COPY);
    if (rc1 != ERR_OK) {
      ESP_LOGE(TAG, "netconn failed to send hello message");

      continue;
    }

    ESP_LOGI(TAG, "netconn sent hello message");

    free(hello_message_serialized);
    hello_message_serialized = NULL;

    // init default setting
    scSet.playerSetting.buf_ms = 0;
    scSet.playerSetting.bits = 16;
    scSet.playerSetting.ch = 2;
    scSet.playerSetting.sr = 44100;
    scSet.playerSetting.chkInFrames = 0;
    scSet.muted = true;
    serverSettingsReceived = false;
#if CONFIG_SNAPCLIENT_BUTTONS
    // drop presses from while there was no connection
    if (buttonActionQHdl != NULL) {
      xQueueReset(buttonActionQHdl);
    }
#endif

    snapcast_protocol_parser_t parser;

    // state machine starts here

    before_receive_callback_data_t before_receive_callback_data;
    before_receive_callback_data.received_codec_header = &received_codec_header;
    before_receive_callback_data.time_sync_data = &time_sync_data;
    connection.before_receive_callback = (void (*)(void *))before_receive_callback;
    connection.before_receive_callback_data = (void*) &before_receive_callback_data;
    connection.isMuted = &scSet.muted;

    connection.firstNetBuf = NULL;
    connection.first_receive = true;
    connection.first_netbuf_processed = false;

    connection.state = CONNECTION_INITIALIZED;

    parser.get_byte_context = &connection;
    parser.get_byte_function = (get_byte_callback_t)(&connection_get_byte);


    // fast time syncs in the beginning: a request every 10 ms while the
    // filter fills
    time_sync_data.timeout = FAST_SYNC_LATENCY_BUF;
    time_sync_data.inFlight = 0;
    netconn_set_recvtimeout(lwipNetconn, RECV_TIMEOUT_MS);


    // Main connection loop - state machine + data processing
    while (1) {
      static bool playback_old = false;

      if (playback_old != playback) {
        if (playback) {
          // need to apply settings when starting to play
#if SNAPCAST_USE_SOFT_VOL
          if (!scSet.muted) {
            dsp_processor_set_volome((double)scSet.volume / 100);
          } else {
            dsp_processor_set_volome(0.0);
          }
#else
          set_volume_cb(scSet.volume);
#endif
          set_mute_state(scSet.muted);
        }
        playback_old = playback;
      }

      int result =
          process_data(&parser, &time_sync_data, &received_codec_header, &codec,
                       &scSet, &pcmData, &playback, paused);

#if CONFIG_SNAPCLIENT_BUTTONS
      // between two messages, while the connection is still open
      if (result == 0) {
        handle_button_actions(&scSet, playback);
      }
#endif

      // Handle commands after process_data() so a notification arriving during
      // the blocking recv is acted upon instead of only being drained.
      bool restart = false;
      bool stopped = false;
      if (xTaskNotifyWait(0, 0, &command, 1) == pdTRUE) {
        switch(command) {
          case STOP:
            stop_player_task();  // stop player task for faster teardown
            xSemaphoreTake(snapclientStateMux, portMAX_DELAY);
            sc_state = STOPPED;
            xSemaphoreGive(snapclientStateMux);
            stopped = true;  // close connection and wait for START command
            break;
          case RESTART:
            restart = true;
            break;
          case UNPAUSE:
            paused = false;
            break;
          case PAUSE:
            paused = true;
            break;
          default:
            break;
        }
      //ESP_LOGI(TAG, "http got cb. %s", paused ? "paused" : "playing/idle");
      }

      if (restart || stopped) {
        netconn_close(lwipNetconn);
        netconn_delete(lwipNetconn);
        lwipNetconn = NULL;
      }

      // No back-off when stopping, the outer loop blocks on START anyway
      if (!stopped && (restart || result != 0)) {
        vTaskDelay(pdMS_TO_TICKS(2000)); // back-off before reconnecting
      }

      if (restart || stopped || result != 0) {
        break; // restart connection
      }
    }
  }
}

/**
 *
 */
int init_snapclient(void (*set_volume)(int), void (*set_mute)(bool, bool), i2s_std_gpio_config_t i2s_pin_config0, i2s_port_t I2S_NUM_0, bool (*lock)(bool, TickType_t)) {
  if (set_volume == NULL) {
    ESP_LOGE(TAG, "Volume callback is NULL");

    return -1;
  }
  if (set_mute == NULL) {
    ESP_LOGE(TAG, "Mute callback is NULL");

    return -1;
  }
  set_volume_cb = set_volume;
  set_mute_cb = set_mute;
  if (snapclientStateMux == NULL) {
    snapclientStateMux = xSemaphoreCreateMutex();
  }
  init_player(i2s_pin_config0, I2S_NUM_0, player_set_mute, on_player_state_paused, lock);
#if CONFIG_USE_DSP_PROCESSOR
  // filters and soft volume run in the player task when a chunk is played
  player_set_chunk_dsp_cb(dsp_processor_worker);
#endif

  stereo_pair_set_dac(device_info_dac());
  stereo_pair_start();

  xTaskCreatePinnedToCore(&http_get_task, "http", HTTP_TASK_STACK_SIZE, NULL,
                        HTTP_TASK_PRIORITY, &t_http_get_task,
                        HTTP_TASK_CORE_ID);

  return 0;
}


/**
 *
 */
static void dac_control(audio_board_handle_t board_handle,
                             audioDACdata_t dac_data) {
  static audioDACdata_t dac_data_old = {
      .playerMute = true,
      .stateMute = true,
      .volume = -1,
  };
  static bool muted = true;
  // TODO: can and should we pass audio_hal_handle_t instead of
  // audio_board_handle_t?
  if (dac_data.playerMute != dac_data_old.playerMute ||
      dac_data.stateMute != dac_data_old.stateMute) {
    // if either player or state mute is active, we need to mute the output
    bool mute = dac_data.playerMute || dac_data.stateMute;
    if (mute != muted) {
      muted = mute;
      audio_hal_set_mute(board_handle->audio_hal, muted);
    }
  }
  if (dac_data.volume != dac_data_old.volume) {
    audio_hal_set_volume(board_handle->audio_hal, dac_data.volume);
  }
    dac_data_old = dac_data;
}

// Start the codec; called only once I2S (and so MCLK/BCLK) runs.
static void codec_start(audio_board_handle_t board_handle) {
  audio_hal_ctrl_codec(board_handle->audio_hal, AUDIO_HAL_CODEC_MODE_DECODE,
                       AUDIO_HAL_CTRL_START);
#if CONFIG_DAC_TAS5805M
  // first start: EQ and the other settings that need the clocks
  tas5805m_settings_codec_started();
#endif
}

/**
 * Set mute state. If set_state is true, it reflects the snapclient state. Otherwise it
 * is coming from player for temporary muting e.g. during startup.
 */
void audio_set_mute(bool mute, bool set_state) {
  bool wait = false;
  xSemaphoreTake(audioDACSemaphore, portMAX_DELAY);
  if (set_state && (mute != audioDAC_data.stateMute)) {
    audioDAC_data.stateMute = mute;
    xQueueOverwrite(audioDACQHdl, &audioDAC_data);
  }
  else if (!set_state && mute != audioDAC_data.playerMute) {
    audioDAC_data.playerMute = mute;
    // The player mutes right before it stops I2S, and so MCLK. The codec
    // must be muted while the clock still runs: a codec loses register
    // writes without MCLK (ADAU1961), and a DAC left unmuted while its
    // clocks stop pops. So wait until the main loop has written it.
    if (mute) {
      xSemaphoreTake(audioDACAppliedSem, 0);  // drop a stale give
      wait = true;
    }
    xQueueOverwrite(audioDACQHdl, &audioDAC_data);
  }
  xSemaphoreGive(audioDACSemaphore);
  if (wait && xSemaphoreTake(audioDACAppliedSem, pdMS_TO_TICKS(100)) != pdTRUE) {
    ESP_LOGW(TAG, "codec mute not applied within 100 ms");
  }
}

/**
 *
 */
void audio_set_volume(int volume) {
  xSemaphoreTake(audioDACSemaphore, portMAX_DELAY);
  if (volume != audioDAC_data.volume) {
    audioDAC_data.volume = volume;
    xQueueOverwrite(audioDACQHdl, &audioDAC_data);
  }
  xSemaphoreGive(audioDACSemaphore);
}
/**
 * Callback for snapclient state changes (playing, paused, idle). Used to trigger actions on state changes, e.g. muting the audio output when paused or idle.
 */
void on_sc_state_changed() {
  if (snapclientStateChangedMutex != NULL) {
    xSemaphoreGive(snapclientStateChangedMutex);
  }
  ESP_LOGI(TAG, "main task cb");
#if CONFIG_SNAPCLIENT_STATELEDS


  snapclient_state_t state = sc_get_snapclient_state();
  if (state == STOPPED) {
    stateleds_setidle(1);
	stateleds_setplay(0);
  }
  if (state == IDLE) {
	stateleds_setidle(1);
	stateleds_setplay(0);
  }
  if (state == PLAYING) {
	stateleds_setidle(0);
	stateleds_setplay(1);
  }
  if (state == PAUSED) {
	stateleds_setidle(1);
	stateleds_setplay(0);
  }
#endif
}

bool i2s_lock(bool lock, TickType_t wait) {
  if (i2sLockMutex == NULL) {
    return false;
  }
  if (lock) {
    return xSemaphoreTake(i2sLockMutex, wait);
  }
  else {
    return xSemaphoreGive(i2sLockMutex);
  }
}

static audio_hal_handle_t codec_hal = NULL;

// the codec driver's output delay, for the player
static int32_t codec_output_delay(uint32_t sample_rate) {
  int32_t ns = 0;
  if (codec_hal != NULL) {
    audio_hal_get_delay(codec_hal, sample_rate, &ns);
  }
  return ns;
}

#if CONFIG_IDF_TARGET_ESP32
/**
 * Give the MCLK pin back after a software restart.
 *
 * Why: esp_restart() and a crash don't reset the pin functions (IO_MUX), only
 * power-on and the reset pin do. MCLK is not an I2S signal on the ESP32, but
 * one of the clock outputs CLK_OUT1..3. If I2S ran before the restart, the pin
 * is still such an output at boot and carries the I2S clock with its reset
 * settings until the next playback sets up I2S again. By the register defaults
 * that is 160 MHz / 4 = 40 MHz, with harmonics in the 2.4 GHz band (61st:
 * 2440 MHz, Wi-Fi channel 6).
 *
 * On the ESP32-LyraT 4.3 (MCLK on GPIO0) this cut the board's own Wi-Fi from
 * 8-11 to 2 Mbit/s. With 3 Mbit/s or more of other traffic the audio then came
 * too late for the player to start, and as only the start of I2S ended the
 * disturbance, the board stayed silent.
 *
 * Call it before anything starts I2S: later it would stop an MCLK in use.
 */
static void release_mclk_pin(gpio_num_t pin) {
  gpio_io_config_t cfg;

  // CLK_OUT1..3 are function 1 of GPIO0, 3 and 1. Leave other functions alone:
  // GPIO1 and 3 may be the console.
  if (GPIO_IS_VALID_GPIO(pin) && gpio_get_io_config(pin, &cfg) == ESP_OK &&
      cfg.fun_sel == FUNC_GPIO0_CLK_OUT1) {
    gpio_reset_pin(pin);
  }
}
#endif

/**
 *
 */
void app_main(void) {
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
//  ESP_ERROR_CHECK(nvs_flash_erase());
  ESP_ERROR_CHECK(ret);

  esp_log_level_set("*", ESP_LOG_INFO);

  // IDF's own startup lines (app version etc.) are hidden by the default log
  // level, so print the version here; see CMakeLists.txt for where it is from
  const esp_app_desc_t *app = esp_app_get_description();
  ESP_LOGI(TAG, "snapclient %s, IDF %s, built %s %s", app->version,
           app->idf_ver, app->date, app->time);

  // if enabled these cause a timer srv stack overflow
  esp_log_level_set("HEADPHONE", ESP_LOG_NONE);
  esp_log_level_set("gpio", ESP_LOG_WARN);
  esp_log_level_set("uart", ESP_LOG_WARN);
  // esp_log_level_set("i2s_std", ESP_LOG_DEBUG);
  // esp_log_level_set("i2s_common", ESP_LOG_DEBUG);
  // wifi_interface.c raises "wifi" to INFO after the Wi-Fi start (join steps)
  esp_log_level_set("wifi", ESP_LOG_WARN);
  esp_log_level_set("wifi_init", ESP_LOG_WARN);
  esp_log_level_set("httpd_uri", ESP_LOG_WARN);
  esp_log_level_set("settings", ESP_LOG_DEBUG);
  esp_log_level_set("dsp_settings", ESP_LOG_DEBUG);
  esp_log_level_set("UI_HTTP", ESP_LOG_WARN);
  esp_log_level_set("dspProc", ESP_LOG_DEBUG);

  t_main_task = xTaskGetCurrentTaskHandle();

#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || \
    CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
  // clang-format off
  // nINT/REFCLKO Function Select Configuration Strap
  //  • When nINTSEL is floated or pulled to
  //    VDD2A, nINT is selected for operation on the
  //    nINT/REFCLKO pin (default).
  //  • When nINTSEL is pulled low to VSS, REF-
  //    CLKO is selected for operation on the nINT/
  //    REFCLKO pin.
  //
  // LAN8720 doesn't stop REFCLK while in reset, so we leave the
  // strap floated. It is connected to IO0 on ESP32 so we get nINT
  // function with a HIGH pin value, which is also perfect during boot.
  // Before initializing LAN8720 (which resets the PHY) we pull the
  // strap low and this results in REFCLK enabled which is needed
  // for MAC unit.
  //
  // clang-format on
  gpio_config_t cfg = {.pin_bit_mask = BIT64(GPIO_NUM_5),
                       .mode = GPIO_MODE_DEF_INPUT,
                       .pull_up_en = GPIO_PULLUP_DISABLE,
                       .pull_down_en = GPIO_PULLDOWN_ENABLE,
                       .intr_type = GPIO_INTR_DISABLE};
  gpio_config(&cfg);
#endif

  board_i2s_pin_t pin_config0;
  get_i2s_pins(I2S_NUM_0, &pin_config0);
#if CONFIG_IDF_TARGET_ESP32
  release_mclk_pin(pin_config0.mck_io_num);
#endif

  // Initialize settings and network early so connection starts during codec init
  flash_vdd_check();
  settings_manager_init();
  network_events_init();
  network_if_init();
  ota_validate_start();
  heap_diag_init();
  sync_diag_init();

#if CONFIG_AUDIO_BOARD_CUSTOM && CONFIG_DAC_ADAU1961
  // some codecs need i2s mclk for initialization

  i2s_chan_handle_t tx_chan;

  i2s_chan_config_t tx_chan_cfg = {
      .id = I2S_NUM_0,
      .role = I2S_ROLE_MASTER,
      .dma_desc_num = 2,
      .dma_frame_num = 128,
      .auto_clear = true,
  };
  ESP_ERROR_CHECK(i2s_new_channel(&tx_chan_cfg, &tx_chan, NULL));

  i2s_std_clk_config_t i2s_clkcfg = {
      .sample_rate_hz = 44100,
      .clk_src = I2S_CLK_SRC_DEFAULT,
      .mclk_multiple = I2S_MCLK_MULTIPLE_256,
  };
  i2s_std_config_t tx_std_cfg = {
      .clk_cfg = i2s_clkcfg,
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                      I2S_SLOT_MODE_STEREO),
      .gpio_cfg =
          {
              .mclk = pin_config0
                          .mck_io_num,  // some codecs may require mclk signal,
                                        // this example doesn't need it
              .bclk = pin_config0.bck_io_num,
              .ws = pin_config0.ws_io_num,
              .dout = pin_config0.data_out_num,
              .din = pin_config0.data_in_num,
              .invert_flags =
                  {
                      .mclk_inv = false,
                      .bclk_inv = false,
                      .ws_inv = false,
                  },
          },
  };
  ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_chan, &tx_std_cfg));
  i2s_channel_enable(tx_chan);
#endif

  ESP_LOGI(TAG, "Start codec chip");
  audio_board_handle_t board_handle = audio_board_init();
  if (board_handle) {
    ESP_LOGI(TAG, "Audio board_init done");
  } else {
    ESP_LOGE(TAG,
             "Audio board couldn't be initialized. Check menuconfig if project "
             "is configured right or check your wiring!");

    vTaskDelay(portMAX_DELAY);
  }

  codec_hal = board_handle->audio_hal;
  ota_validate_dac(codec_hal != NULL);  // may roll back a new image and restart
  player_set_output_delay_cb(codec_output_delay);

  audio_hal_ctrl_codec(board_handle->audio_hal, AUDIO_HAL_CODEC_MODE_DECODE,
                       AUDIO_HAL_CTRL_STOP);
  audio_hal_set_mute(board_handle->audio_hal,
                     true);  // ensure no noise is sent after firmware crash

#if CONFIG_AUDIO_BOARD_CUSTOM && CONFIG_DAC_ADAU1961
  if (tx_chan) {
    i2s_channel_disable(tx_chan);
    i2s_del_channel(tx_chan);
    tx_chan = NULL;
  }
#endif

#if MCLK_MAY_SHARE_CONSOLE_RX
  mclkOnConsoleRx = (pin_config0.mck_io_num == U0RXD_GPIO_NUM);
  if (mclkOnConsoleRx) {
    // the codec init above ran MCLK on the pin: give it back to Improv
    console_rx_pin_restore();
    player_hold_start(true);
  }
#endif

  //  ESP_LOGI(TAG, "init player");
  i2s_std_gpio_config_t i2s_pin_config0 = {
      .mclk = pin_config0.mck_io_num,
      .bclk = pin_config0.bck_io_num,
      .ws = pin_config0.ws_io_num,
      .dout = pin_config0.data_out_num,
      .din = pin_config0.data_in_num,
      .invert_flags =
          {
#if CONFIG_INVERT_MCLK_LEVEL
              .mclk_inv = true,

#else
              .mclk_inv = false,
#endif

#if CONFIG_INVERT_BCLK_LEVEL
              .bclk_inv = true,
#else
              .bclk_inv = false,
#endif

#if CONFIG_INVERT_WORD_SELECT_LEVEL
              .ws_inv = true,
#else
              .ws_inv = false,
#endif
          },
  };

  audioDACQHdl = xQueueCreate(1, sizeof(audioDACdata_t));
  audioDACSemaphore = xSemaphoreCreateMutex();
  audioDACAppliedSem = xSemaphoreCreateBinary();
  audioDAC_data.stateMute = true;
  audioDAC_data.playerMute = true;
  audioDAC_data.volume = -1;

  i2sLockMutex = xSemaphoreCreateBinary();

#if CONFIG_SNAPCLIENT_BUTTONS
  init_buttons();
#endif

  init_snapclient(audio_set_volume, audio_set_mute, i2s_pin_config0, I2S_NUM_0, i2s_lock);
  //init_player(i2s_pin_config0, I2S_NUM_0, player_set_mute);
  sc_add_state_cb(on_sc_state_changed);
  sc_add_state_cb(network_state_cb);

  // Create binary semaphore for player state change notification
  snapclientStateChangedMutex = xSemaphoreCreateBinary();
  if (snapclientStateChangedMutex == NULL) {
    ESP_LOGE(TAG, "Failed to create snapclientStateChangedMutex");
    return;
  }

  #if CONFIG_DAC_TAS5805M
  // Apply persisted TAS5805M settings now that the codec has been initialized
  if (tas5805m_settings_init() != ESP_OK) {
    ESP_LOGW(TAG, "Failed to init persisted TAS5805M settings");
  }
  #endif

  // Get hostname for mDNS
  char mdns_hostname[64] = {0};
  if (settings_get_hostname(mdns_hostname, sizeof(mdns_hostname)) != ESP_OK) {
    strncpy(mdns_hostname, "snapclient", sizeof(mdns_hostname) - 1);
  }
  ESP_LOGI(TAG, "Device hostname: %s", mdns_hostname);
  
  #if UI_UDP_LOGGER_SWITCH
  // Built in, started only when switched on in the web UI (General): off, it
  // takes no RAM; on, ~13 KB (line pool, two tasks, sockets). Read at boot only.
  bool udpLog = false;
  settings_get_udp_logger(&udpLog);
  if (udpLog) {
    esp32_udp_logger_set_hostname(mdns_hostname);  // line prefix [hostname]
    esp32_udp_logger_autostart();
  } else {
    ESP_LOGI(TAG, "UDP logger off (switch it on in the web UI, General)");
  }
  #elif CONFIG_ESP32_UDP_LOGGER_ENABLED
  ESP_LOGW(TAG, "UDP logger built in but not available: its 2 sockets don't "
                "fit into CONFIG_LWIP_MAX_SOCKETS");
  #endif

  #if CONFIG_SNAPCLIENT_STATELEDS
  if (stateleds_init() != ESP_OK) {
    ESP_LOGW(TAG, "Failed to init STATELEDS");
  }
  else{
    ESP_LOGI(TAG, "Start Stateleds Driver");
  }
  #endif

  #if CONFIG_USE_DSP_PROCESSOR
  dsp_processor_init();  // Must init processor first (creates mutexes/semaphores)
  dsp_settings_init();   // Then settings can restore params into the processor
  #endif

  #if CONFIG_SNAPCLIENT_ENABLE_WEB_UI
  init_http_server();
  #endif

  char board_name[BOARD_NAME_SIZE];
  board_name_get(board_name);
  network_mdns_init(mdns_hostname, board_name);

  sc_start_snapclient();

  //  while (1) {
  //    // audio_event_iface_msg_t msg;
  //    vTaskDelay(portMAX_DELAY);  //(pdMS_TO_TICKS(5000));
  //
  //    // ma120_read_error(0x20);
  //
  //    esp_err_t ret = 0;  // audio_event_iface_listen(evt, &msg,
  //    portMAX_DELAY); if (ret != ESP_OK) {
  //      ESP_LOGE(TAG, "[ * ] Event interface error : %d", ret);
  //      continue;
  //    }
  //  }

#if CONFIG_PM_ENABLE
  // Configure dynamic frequency scaling:
  // automatic light sleep is enabled if tickless idle support is enabled.
  esp_pm_config_t pmConfig = {
      .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,  // Maximum CPU frequency
      .min_freq_mhz = 40,                               // Minimum CPU frequency
#if CONFIG_FREERTOS_USE_TICKLESS_IDLE
      .light_sleep_enable = true
#endif
  };
  esp_pm_configure(&pmConfig);
#endif
  heap_diag_mark("app_main init done");

  // The codec starts once the player has set up I2S, which it reports by
  // unmuting, not when the state changes to PLAYING: the player starts only
  // after the pcm pool is built from the first chunk. Some codecs need MCLK to
  // take their settings (ADAU1961: the DAC enable is lost without it).
  audioDACdata_t dac_data = {.playerMute = true};
  snapclient_state_t state = IDLE;
  bool codecStarted = false;
  while (1) {
    if (xQueueReceive(audioDACQHdl, &dac_data, pdMS_TO_TICKS(90)) == pdTRUE) {
      if (state == PLAYING && !dac_data.playerMute && !codecStarted) {
        codec_start(board_handle);
        codecStarted = true;
      }
      dac_control(board_handle, dac_data);
      xSemaphoreGive(audioDACAppliedSem);
    }
    if (xSemaphoreTake(snapclientStateChangedMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      snapclient_state_t state_new = sc_get_snapclient_state();
      ESP_LOGI(TAG, "main got cb: %d", state_new);
      if (state_new != state) {
        ESP_LOGI(TAG, "Player state changed: %d -> %d", state, state_new);
        if (state_new == PLAYING) {
          // the player may already run (unmuted), e.g. after a reconnect
          if (!dac_data.playerMute && !codecStarted) {
            codec_start(board_handle);
            codecStarted = true;
          }
        } else if (state == PLAYING && codecStarted) {
          audio_hal_ctrl_codec(board_handle->audio_hal,
                                AUDIO_HAL_CODEC_MODE_DECODE,
                                AUDIO_HAL_CTRL_STOP);
          codecStarted = false;
        }
        if ((state_new == PLAYING) != (state == PLAYING)) {
          heap_diag_set_playing(state_new == PLAYING);
        }
        state = state_new;
      }
    }
  }
}
