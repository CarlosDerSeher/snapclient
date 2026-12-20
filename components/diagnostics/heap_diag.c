#include "heap_diag.h"

#include "crash_diag.h"
#include "flash_vdd.h"

#include "sdkconfig.h"

#if CONFIG_SNAPCLIENT_HEAP_DIAG

#include <stdint.h>

#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "player.h"
#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
#include "eth_interface.h"
#endif

static const char *TAG = "HEAPDIAG";

#define HEAP_DIAG_STACK_SIZE (3 * 1024)
#define HEAP_DIAG_MAX_TASKS 32
#define HEAP_DIAG_PLAY_SHORT_MS (10 * 1000)
#define HEAP_DIAG_PLAY_LONG_MS (CONFIG_SNAPCLIENT_HEAP_DIAG_PLAY_LONG_S * 1000)

#define CAPS_IRAM (MALLOC_CAP_32BIT | MALLOC_CAP_EXEC)

typedef enum {
  DIAG_MSG_MARK = 0,
  DIAG_MSG_PLAY_START,
  DIAG_MSG_PLAY_STOP,
} diag_msg_type_t;

typedef struct {
  diag_msg_type_t type;
  const char *label;
} diag_msg_t;

// everything static so the diagnostics do not disturb the heap they measure
static StaticTask_t diagTaskBuffer;
static StackType_t diagTaskStack[HEAP_DIAG_STACK_SIZE];
static StaticQueue_t diagQueueBuffer;
static uint8_t diagQueueStorage[8 * sizeof(diag_msg_t)];
static QueueHandle_t diagQHdl = NULL;
static TaskStatus_t taskStatus[HEAP_DIAG_MAX_TASKS];

static void heap_diag_post(diag_msg_type_t type, const char *label) {
  if (diagQHdl == NULL) {
    return;
  }

  diag_msg_t msg = {.type = type, .label = label};
  xQueueSend(diagQHdl, &msg, 0);
}

// why the chip last started; boot logs before the network is up are lost
// over the UDP logger, so every dump repeats it
static const char *reset_reason_str(void) {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_EXT: return "external pin";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "task watchdog";
    case ESP_RST_WDT: return "other watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "SDIO";
    default: return "unknown";
  }
}

static void heap_diag_dump(const char *label) {
  int64_t uptime_s = esp_timer_get_time() / 1000000;

  ESP_LOGI(TAG, "==== %s (uptime %lld s, %s, reset: %s) ====", label,
           uptime_s, esp_app_get_description()->version, reset_reason_str());
  crash_diag_log();
  flash_vdd_log();
  // checks the heap structure (and the poisoning canaries if enabled);
  // details of a bad block go to the UART only
  if (!heap_caps_check_integrity_all(true)) {
    ESP_LOGE(TAG, "heap corrupted (details on the UART)");
  }
  ESP_LOGI(TAG, "8BIT free %u largest %u min %u",
           heap_caps_get_free_size(MALLOC_CAP_8BIT),
           heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
           heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT));
#if CONFIG_SPIRAM
  // 8BIT includes PSRAM; internal RAM is what runs out first
  ESP_LOGI(TAG, "INTERNAL 8BIT free %u largest %u min %u",
           heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
#endif
  // what the pcm pool reserve and the I2S DMA buffers count (on the S3 8BIT
  // also has the RTC fast RAM, which isn't DMA-capable)
  ESP_LOGI(TAG, "DMA free %u largest %u min %u",
           heap_caps_get_free_size(MALLOC_CAP_DMA),
           heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
           heap_caps_get_minimum_free_size(MALLOC_CAP_DMA));
  // on ESP32 32BIT|EXEC also matches the D/IRAM regions (which are 8BIT too),
  // so additionally report the 32-bit-only part, which is pure IRAM
  ESP_LOGI(TAG, "32BIT|EXEC free %u largest %u min %u",
           heap_caps_get_free_size(CAPS_IRAM),
           heap_caps_get_largest_free_block(CAPS_IRAM),
           heap_caps_get_minimum_free_size(CAPS_IRAM));
#if CONFIG_IDF_TARGET_ESP32
  // Only ESP32 has a 32-bit-only IRAM heap; on other targets this is 0. The
  // two sizes are read one after the other, so clamp: memory freed in
  // between would make the difference wrap around.
  size_t free32 = heap_caps_get_free_size(MALLOC_CAP_32BIT);
  size_t free8 = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  ESP_LOGI(TAG, "IRAM-only (32BIT minus 8BIT) free %u",
           (free32 > free8) ? free32 - free8 : 0);
#endif

  uint32_t waiting, length, chunkUs, dmaUs;
  player_get_buffer_fill(&waiting, &length, &chunkUs, &dmaUs);
  ESP_LOGI(TAG, "pcm queue %lu/%lu chunks of %lu us: %lu ms queued + %lu ms DMA",
           waiting, length, chunkUs, waiting * chunkUs / 1000, dmaUs / 1000);

  uint32_t slots, slotBytes, iramSlots, dramSlots, minFreeSlots, dropped;
  pcm_pool_get_info(&slots, &slotBytes, &iramSlots, &dramSlots, &minFreeSlots,
                    &dropped);
  ESP_LOGI(TAG,
           "pcm pool %lu chunks of %lu B (%lu KB): %lu IRAM, %lu DRAM/SPIRAM, "
           "min %lu free, %lu dropped",
           slots, slotBytes, slots * slotBytes / 1024, iramSlots, dramSlots,
           minFreeSlots, dropped);

#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
  uint32_t ethFailed = eth_deferred_task_create_failures();
  if (ethFailed) {
    ESP_LOGW(TAG, "eth deferred task: %lu creates failed (no RAM) since boot",
             (unsigned long)ethFailed);
  }
#endif

  UBaseType_t n =
      uxTaskGetSystemState(taskStatus, HEAP_DIAG_MAX_TASKS, NULL);
  for (UBaseType_t i = 0; i < n; i++) {
    // ESP-IDF stack sizes and high-water marks are in bytes
    ESP_LOGI(TAG, "stack %-16s hwm %5lu prio %2u",
             taskStatus[i].pcTaskName,
             (unsigned long)taskStatus[i].usStackHighWaterMark,
             (unsigned)taskStatus[i].uxCurrentPriority);
  }
  ESP_LOGI(TAG, "==== end %s ====", label);
}

static void heap_diag_task(void *pvParameters) {
  const TickType_t interval =
      pdMS_TO_TICKS(CONFIG_SNAPCLIENT_HEAP_DIAG_INTERVAL_S * 1000);
  TickType_t nextPeriodic = xTaskGetTickCount() + interval;
  TickType_t playStart = 0;
  bool playing = false;
  bool shortDone = true;
  bool longDone = true;
  diag_msg_t msg;

  heap_diag_dump("boot");

  while (1) {
    TickType_t now = xTaskGetTickCount();
    TickType_t deadline = nextPeriodic;

    if (playing && !shortDone) {
      TickType_t t = playStart + pdMS_TO_TICKS(HEAP_DIAG_PLAY_SHORT_MS);
      if ((int32_t)(t - deadline) < 0) {
        deadline = t;
      }
    } else if (playing && !longDone) {
      TickType_t t = playStart + pdMS_TO_TICKS(HEAP_DIAG_PLAY_LONG_MS);
      if ((int32_t)(t - deadline) < 0) {
        deadline = t;
      }
    }

    TickType_t wait = 0;
    if ((int32_t)(deadline - now) > 0) {
      wait = deadline - now;
    }

    if (xQueueReceive(diagQHdl, &msg, wait) == pdTRUE) {
      switch (msg.type) {
        case DIAG_MSG_MARK:
          heap_diag_dump(msg.label);
          break;

        case DIAG_MSG_PLAY_START:
          playing = true;
          playStart = xTaskGetTickCount();
          shortDone = false;
          longDone = false;
          heap_diag_dump("playback started");
          break;

        case DIAG_MSG_PLAY_STOP:
          playing = false;
          heap_diag_dump("playback stopped");
          break;
      }
      continue;
    }

    now = xTaskGetTickCount();
    if (playing && !shortDone &&
        (int32_t)(now - (playStart + pdMS_TO_TICKS(HEAP_DIAG_PLAY_SHORT_MS))) >= 0) {
      shortDone = true;
      heap_diag_dump("playback +10 s");
    } else if (playing && !longDone &&
               (int32_t)(now - (playStart + pdMS_TO_TICKS(HEAP_DIAG_PLAY_LONG_MS))) >= 0) {
      longDone = true;
      heap_diag_dump("playback long");
    }

    if ((int32_t)(now - nextPeriodic) >= 0) {
      nextPeriodic = now + interval;
      heap_diag_dump("periodic");
    }
  }
}

static void heap_diag_got_ip_handler(void *arg, esp_event_base_t event_base,
                                     int32_t event_id, void *event_data) {
  heap_diag_post(DIAG_MSG_MARK, (const char *)arg);
}

void heap_diag_init(void) {
  if (diagQHdl != NULL) {
    return;
  }

  crash_diag_init();

  diagQHdl = xQueueCreateStatic(8, sizeof(diag_msg_t), diagQueueStorage,
                                &diagQueueBuffer);

  esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                             heap_diag_got_ip_handler, (void *)"wifi got ip");
  esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP,
                             heap_diag_got_ip_handler, (void *)"eth got ip");

  xTaskCreateStaticPinnedToCore(heap_diag_task, "heap_diag",
                                HEAP_DIAG_STACK_SIZE, NULL, 1, diagTaskStack,
                                &diagTaskBuffer, tskNO_AFFINITY);
}

void heap_diag_mark(const char *label) {
  heap_diag_post(DIAG_MSG_MARK, label);
}

void heap_diag_set_playing(bool playing) {
  heap_diag_post(playing ? DIAG_MSG_PLAY_START : DIAG_MSG_PLAY_STOP, NULL);
}

#else  // CONFIG_SNAPCLIENT_HEAP_DIAG

void heap_diag_init(void) {}
void heap_diag_mark(const char *label) {}
void heap_diag_set_playing(bool playing) {}

#endif  // CONFIG_SNAPCLIENT_HEAP_DIAG
