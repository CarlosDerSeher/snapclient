/**
 * LED VU meter: the peak level of the audio being played as a bar on a
 * WS2812 strip.
 *
 * The player hands every chunk it starts to play to led_vu_tap() (player
 * task): that only finds the chunk's peak and stores it in a 32-bit
 * variable. A low priority task reads it ~33 times a second, applies the
 * ballistics (instant attack, linear release in dB) and redraws the strip.
 *
 * The strip (its RMT channel) only exists while there is audio above the
 * bottom of the scale: an enabled RMT channel holds a PM lock and would keep
 * the chip out of light sleep. When the level stays below the scale for
 * LED_VU_IDLE_MS, the task clears the strip, deletes it, drives the data pin
 * low and sleeps until the tap sees audio again.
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

// highest |sample| since the task last read it; written by the player task,
// read and reset by the LED task (a lost update only drops one peak)
static volatile uint32_t peakAccum = 0;
// true while the task waits for audio; the tap wakes it
static volatile bool vuIdle = true;
// peak that wakes the task: the bottom of the scale
static uint32_t wakePeak = 1;
static TaskHandle_t vuTaskHandle = NULL;

/**
 * Player task, every chunk right before it is played (after the software
 * volume). The payload may be in IRAM: aligned 32-bit reads only. 16 bit
 * samples, two per word. Estimated ~60 us for 20 ms of 48 kHz stereo.
 */
static void led_vu_tap(const char *payload, uint32_t bytes) {
  const volatile uint32_t *p = (const volatile uint32_t *)payload;
  const uint32_t words = bytes / sizeof(uint32_t);
  int32_t peak = 0;

  for (uint32_t i = 0; i < words; i++) {
    const uint32_t w = p[i];
    int32_t a = (int16_t)(w >> 16);
    int32_t b = (int16_t)(w & 0xFFFF);
    a = (a < 0) ? -a : a;
    b = (b < 0) ? -b : b;
    if (a > peak) {
      peak = a;
    }
    if (b > peak) {
      peak = b;
    }
  }

  if ((uint32_t)peak > peakAccum) {
    peakAccum = (uint32_t)peak;
  }
  if (vuIdle && ((uint32_t)peak >= wakePeak)) {
    vuIdle = false;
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

static void led_vu_task(void *arg) {
  (void)arg;
  led_strip_handle_t strip = NULL;
  uint8_t shown[LED_VU_N];
  float levelDb = -LED_VU_RANGE_DB;
  uint32_t quietMs = 0;

  data_pin_low();

  for (;;) {
    if (strip == NULL) {
      // wait for audio, see led_vu_tap()
      ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
      strip = strip_create();
      if (strip == NULL) {
        data_pin_low();
        vTaskDelay(pdMS_TO_TICKS(5000));
        vuIdle = true;
        continue;
      }
      led_strip_clear(strip);
      for (int i = 0; i < LED_VU_N; i++) {
        shown[i] = 0;
      }
      levelDb = -LED_VU_RANGE_DB;
      quietMs = 0;
    }

    vTaskDelay(pdMS_TO_TICKS(LED_VU_PERIOD_MS));

    const uint32_t peak = peakAccum;
    peakAccum = 0;

    float peakDb = -LED_VU_RANGE_DB;
    if (peak > 0) {
      peakDb = 20.0f * log10f((float)peak / 32768.0f);
    }
    if (peakDb >= levelDb) {
      levelDb = peakDb;  // instant attack
    } else {
      levelDb -= LED_VU_RELEASE_DB_PER_S * LED_VU_PERIOD_MS / 1000.0f;
    }
    if (levelDb < -LED_VU_RANGE_DB) {
      levelDb = -LED_VU_RANGE_DB;
    }

    draw(strip, LED_VU_N * (levelDb + LED_VU_RANGE_DB) / LED_VU_RANGE_DB,
         shown);

    quietMs = (peak < wakePeak) ? quietMs + LED_VU_PERIOD_MS : 0;
    if (quietMs >= LED_VU_IDLE_MS) {
      // the bar has long fallen to 0; free the RMT channel (and its PM lock)
      led_strip_clear(strip);
      led_strip_del(strip);
      strip = NULL;
      data_pin_low();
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

  wakePeak = (uint32_t)(32768.0f * powf(10.0f, -LED_VU_RANGE_DB / 20.0f));
  if (wakePeak < 1) {
    wakePeak = 1;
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

#endif  // CONFIG_SNAPCLIENT_LED_VU_METER
