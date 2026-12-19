/**
 * LED VU meter: the level of the audio being played as a bar on a WS2812
 * strip.
 *
 * The decoder measures each chunk's level (mean square) before the DSP and
 * the software volume, so the bar shows the music, not the volume setting
 * (pcm_chunk_measure_level()). The player hands every chunk it starts to
 * play to led_vu_tap() (player task), which only keeps the highest level in
 * a 32-bit variable: the bar is in step with what you hear. A low priority
 * task reads it ~33 times a second, applies the ballistics (instant attack,
 * linear release in dB) and redraws the strip.
 *
 * While the client is muted (led_vu_set_muted()) only the first LED is lit,
 * in the mute color, and the audio is ignored.
 *
 * The strip (its RMT channel) only exists while the bar moves: an enabled
 * RMT channel holds a PM lock and would keep the chip out of light sleep.
 * When the level stays below the scale for LED_VU_IDLE_MS, the task clears
 * the strip, deletes it, drives the data pin low and sleeps until the tap
 * sees audio again. The mute LED needs no channel either: WS2812 LEDs keep
 * their color until new data comes, so the task draws it and deletes the
 * strip right away.
 */
#include "led_vu.h"

#include "sdkconfig.h"

#if CONFIG_SNAPCLIENT_LED_VU_METER

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_strip.h"
#include "player.h"

static const char *TAG = "LED_VU";

#define LED_VU_PERIOD_MS 30            // redraw rate, ~33 Hz
#define LED_VU_RELEASE_DB_PER_S 24.0f  // fall rate of the bar
#define LED_VU_IDLE_MS 2000            // below the scale this long: strip off
#define LED_VU_TASK_STACK 2560
#define LED_VU_TASK_PRIORITY 2

#define LED_VU_N CONFIG_SNAPCLIENT_LED_VU_COUNT
#define LED_VU_RANGE_DB ((float)CONFIG_SNAPCLIENT_LED_VU_RANGE_DB)
// mean square of a full scale square wave: 0 dB (a full scale sine: -3 dB)
#define LED_VU_FULL_SCALE 1073741824.0f  // 2^30

// highest chunk level since the task last read it; written by the player
// task, read and reset by the LED task (a lost update only drops one chunk)
static volatile uint32_t levelAccum = 0;
// true while the task waits for audio; the tap wakes it
static volatile bool vuIdle = true;
static volatile bool vuMuted = false;
// level that wakes the task: the bottom of the scale
static uint32_t wakeLevel = 1;
static TaskHandle_t vuTaskHandle = NULL;

/**
 * Player task, every chunk right before it is played. Only reads the level
 * the decoder measured, not the payload.
 */
static void led_vu_tap(const pcm_chunk_message_t *chunk) {
  if (vuMuted) {
    return;
  }

  const uint32_t level = chunk->level;
  if (level > levelAccum) {
    levelAccum = level;
  }
  if (vuIdle && (level >= wakeLevel)) {
    vuIdle = false;
    xTaskNotifyGive(vuTaskHandle);
  }
}

void led_vu_set_muted(bool muted) {
  if (muted == vuMuted) {
    return;
  }
  vuMuted = muted;
  if (vuTaskHandle != NULL) {
    xTaskNotifyGive(vuTaskHandle);
  }
}

static led_strip_handle_t strip_create(void) {
  led_strip_handle_t strip = NULL;
  const led_strip_config_t stripConfig = {
      .strip_gpio_num = CONFIG_SNAPCLIENT_LED_VU_GPIO,
      .max_leds = LED_VU_N,
      .led_model = LED_MODEL_WS2812,
      .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
  };
  const led_strip_rmt_config_t rmtConfig = {
      .clk_src = RMT_CLK_SRC_DEFAULT,
      .resolution_hz = 10 * 1000 * 1000,
      .mem_block_symbols = 0,  // driver default
  };

  esp_err_t err = led_strip_new_rmt_device(&stripConfig, &rmtConfig, &strip);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "LED strip on GPIO%d: %s", CONFIG_SNAPCLIENT_LED_VU_GPIO,
             esp_err_to_name(err));
    return NULL;
  }
  return strip;
}

// data pin low while there is no strip: no floating input on the LEDs, and
// never high (the pin may be a strapping pin)
static void data_pin_low(void) {
  const gpio_config_t io = {
      .pin_bit_mask = 1ULL << CONFIG_SNAPCLIENT_LED_VU_GPIO,
      .mode = GPIO_MODE_OUTPUT,
      .pull_up_en = GPIO_PULLUP_DISABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  gpio_set_level(CONFIG_SNAPCLIENT_LED_VU_GPIO, 0);  // before it drives
  gpio_config(&io);
  gpio_set_level(CONFIG_SNAPCLIENT_LED_VU_GPIO, 0);
}

static uint8_t scale(uint32_t component, float level) {
  return (uint8_t)(component * CONFIG_SNAPCLIENT_LED_VU_BRIGHTNESS * level /
                       100.0f +
                   0.5f);
}

/**
 * Draws a bar of `bar` LEDs (0 to LED_VU_N, fractional: the topmost one is
 * dimmed). Only refreshes the strip if a pixel changed.
 */
static void draw(led_strip_handle_t strip, float bar, uint8_t *shown) {
  const uint32_t r = (CONFIG_SNAPCLIENT_LED_VU_COLOR >> 16) & 0xFF;
  const uint32_t g = (CONFIG_SNAPCLIENT_LED_VU_COLOR >> 8) & 0xFF;
  const uint32_t b = CONFIG_SNAPCLIENT_LED_VU_COLOR & 0xFF;
  bool changed = false;

  for (int i = 0; i < LED_VU_N; i++) {
    float level = bar - (float)i;
    level = (level > 1.0f) ? 1.0f : ((level < 0.0f) ? 0.0f : level);
    // compare one channel's worth of brightness, 0..255
    uint8_t step = (uint8_t)(level * 255.0f + 0.5f);
    if (step != shown[i]) {
      shown[i] = step;
      changed = true;
      led_strip_set_pixel(strip, i, scale(r, level), scale(g, level),
                          scale(b, level));
    }
  }
  if (changed) {
    led_strip_refresh(strip);
  }
}

// frees the RMT channel and drives the data pin low; the LEDs keep what was
// drawn last
static void strip_close(led_strip_handle_t strip) {
  led_strip_del(strip);
  data_pin_low();
}

// only the first LED, in the mute color; leaves no strip behind
static void show_mute(void) {
  led_strip_handle_t strip = strip_create();
  if (strip == NULL) {
    data_pin_low();
    return;
  }
  led_strip_clear(strip);
  led_strip_set_pixel(
      strip, 0, scale((CONFIG_SNAPCLIENT_LED_VU_MUTE_COLOR >> 16) & 0xFF, 1.0f),
      scale((CONFIG_SNAPCLIENT_LED_VU_MUTE_COLOR >> 8) & 0xFF, 1.0f),
      scale(CONFIG_SNAPCLIENT_LED_VU_MUTE_COLOR & 0xFF, 1.0f));
  led_strip_refresh(strip);
  strip_close(strip);
}

static void led_vu_task(void *arg) {
  (void)arg;
  led_strip_handle_t strip = NULL;
  uint8_t shown[LED_VU_N];
  float levelDb = -LED_VU_RANGE_DB;
  uint32_t quietMs = 0;
  bool muteShown = false;  // the LEDs show the mute LED

  data_pin_low();

  for (;;) {
    if (strip == NULL) {
      // wait for audio (led_vu_tap()) or a mute change (led_vu_set_muted())
      ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

      if (vuMuted) {
        if (!muteShown) {
          show_mute();
          muteShown = true;
        }
        vuIdle = true;
        continue;
      }
      if (!muteShown && vuIdle) {
        continue;  // nothing to change
      }

      strip = strip_create();
      if (strip == NULL) {
        data_pin_low();
        vTaskDelay(pdMS_TO_TICKS(5000));
        vuIdle = true;
        continue;
      }
      led_strip_clear(strip);  // also takes the mute LED away
      muteShown = false;
      if (vuIdle) {
        // unmuted, but no audio yet
        strip_close(strip);
        strip = NULL;
        continue;
      }
      for (int i = 0; i < LED_VU_N; i++) {
        shown[i] = 0;
      }
      levelAccum = 0;
      levelDb = -LED_VU_RANGE_DB;
      quietMs = 0;
    }

    vTaskDelay(pdMS_TO_TICKS(LED_VU_PERIOD_MS));

    if (vuMuted) {
      strip_close(strip);
      strip = NULL;
      show_mute();
      muteShown = true;
      vuIdle = true;
      continue;
    }

    const uint32_t level = levelAccum;
    levelAccum = 0;

    float chunkDb = -LED_VU_RANGE_DB;
    if (level > 0) {
      chunkDb = 10.0f * log10f((float)level / LED_VU_FULL_SCALE);
    }
    if (chunkDb >= levelDb) {
      levelDb = chunkDb;  // instant attack
    } else {
      levelDb -= LED_VU_RELEASE_DB_PER_S * LED_VU_PERIOD_MS / 1000.0f;
    }
    if (levelDb < -LED_VU_RANGE_DB) {
      levelDb = -LED_VU_RANGE_DB;
    }

    draw(strip, LED_VU_N * (levelDb + LED_VU_RANGE_DB) / LED_VU_RANGE_DB,
         shown);

    quietMs = (level < wakeLevel) ? quietMs + LED_VU_PERIOD_MS : 0;
    if (quietMs >= LED_VU_IDLE_MS) {
      // the bar has long fallen to 0
      led_strip_clear(strip);
      strip_close(strip);
      strip = NULL;
      vuIdle = true;
    }
  }
}

esp_err_t led_vu_init(void) {
  if (CONFIG_SNAPCLIENT_LED_VU_GPIO < 0) {
    return ESP_ERR_NOT_SUPPORTED;
  }
  if (vuTaskHandle != NULL) {
    return ESP_OK;
  }

  wakeLevel =
      (uint32_t)(LED_VU_FULL_SCALE * powf(10.0f, -LED_VU_RANGE_DB / 10.0f));
  if (wakeLevel < 1) {
    wakeLevel = 1;
  }

  if (xTaskCreate(led_vu_task, "led_vu", LED_VU_TASK_STACK, NULL,
                  LED_VU_TASK_PRIORITY, &vuTaskHandle) != pdPASS) {
    ESP_LOGE(TAG, "no memory for the LED VU task");
    return ESP_ERR_NO_MEM;
  }
  player_set_chunk_tap(led_vu_tap);
  ESP_LOGI(TAG, "%d LEDs on GPIO%d, %d dB range", LED_VU_N,
           CONFIG_SNAPCLIENT_LED_VU_GPIO, CONFIG_SNAPCLIENT_LED_VU_RANGE_DB);
  return ESP_OK;
}

#else  // CONFIG_SNAPCLIENT_LED_VU_METER

esp_err_t led_vu_init(void) { return ESP_ERR_NOT_SUPPORTED; }

void led_vu_set_muted(bool muted) { (void)muted; }

#endif  // CONFIG_SNAPCLIENT_LED_VU_METER
