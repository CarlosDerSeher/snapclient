/* Button that erases a forgotten device password, see README.md */
#include "sdkconfig.h"

#if CONFIG_SNAPCLIENT_WEB_AUTH_RESET_BUTTON

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "web_auth.h"

#define PIN CONFIG_SNAPCLIENT_WEB_AUTH_RESET_GPIO
#define PRESSED CONFIG_SNAPCLIENT_WEB_AUTH_RESET_ACTIVE_LEVEL
#define HOLD_S CONFIG_SNAPCLIENT_WEB_AUTH_RESET_HOLD_S
#define POLL_MS 250

#if defined(CONFIG_MASTER_I2S_MCLK_PIN) && CONFIG_MASTER_I2S_MCLK_PIN == PIN
#error "SNAPCLIENT_WEB_AUTH_RESET_GPIO is the I2S MCLK pin of this board"
#endif

static const char *TAG = "WEB_AUTH_BTN";

static esp_timer_handle_t s_timer;

/* Level interrupt, also a light-sleep wakeup source: nothing runs while the
   button is up. A press disables the interrupt and starts the timer, which
   checks every 250 ms that the button is still held. */
static void button_isr(void *arg) {
  gpio_intr_disable(PIN);
  esp_timer_start_periodic(s_timer, POLL_MS * 1000);
}

/* NVS writes need more stack than the timer task has */
static void erase_task(void *arg) {
  const bool erased = web_auth_erase_password() == ESP_OK;
  /* Restart only after the release: the pin may be GPIO0 (BOOT). */
  while (gpio_get_level(PIN) == PRESSED) {
    vTaskDelay(pdMS_TO_TICKS(POLL_MS));
  }
  if (erased) {
    esp_restart();  // also ends all sessions
  }
  gpio_intr_enable(PIN);
  vTaskDelete(NULL);
}

static void poll_cb(void *arg) {
  static int held;
  if (gpio_get_level(PIN) != PRESSED) {
    held = 0;
    esp_timer_stop(s_timer);
    gpio_intr_enable(PIN);
    return;
  }
  held++;
  if (held == 1000 / POLL_MS) {
    ESP_LOGW(TAG, "button held: the device password is erased after %d s",
             HOLD_S);
  }
  if (held >= HOLD_S * 1000 / POLL_MS) {
    /* First: erase_task enables the interrupt, which starts the timer. */
    esp_timer_stop(s_timer);
    held = 0;
    if (xTaskCreate(erase_task, "erase_password", 3072, NULL, 5, NULL) !=
        pdPASS) {
      ESP_LOGE(TAG, "no memory, hold it again");
      esp_timer_start_periodic(s_timer, POLL_MS * 1000);
    }
  }
}

void web_auth_reset_button_init(void) {
  const gpio_int_type_t level =
      PRESSED ? GPIO_INTR_HIGH_LEVEL : GPIO_INTR_LOW_LEVEL;
  /* input-only pins (GPIO34-39 of the ESP32) have no pull resistors */
  const bool pull = GPIO_IS_VALID_OUTPUT_GPIO(PIN);
  const gpio_config_t cfg = {
      .pin_bit_mask = 1ULL << PIN,
      .mode = GPIO_MODE_INPUT,
      .pull_up_en = pull && !PRESSED,
      .pull_down_en = pull && PRESSED,
      .intr_type = level,
  };
  const esp_timer_create_args_t args = {
      .callback = poll_cb,
      .name = "password_reset",
      .skip_unhandled_events = true,
  };
  esp_err_t err = esp_timer_create(&args, &s_timer);
  if (err == ESP_OK) {
    err = gpio_config(&cfg);
  }
  if (err == ESP_OK) {
    /* Other drivers may have installed the service already (same flags). */
    err = gpio_install_isr_service(0);
    if (err == ESP_ERR_INVALID_STATE) {
      err = ESP_OK;
    }
  }
  if (err == ESP_OK) {
    err = gpio_isr_handler_add(PIN, button_isr, NULL);
  }
  if (err == ESP_OK) {
    err = gpio_wakeup_enable(PIN, level);
  }
  if (err == ESP_OK) {
    err = esp_sleep_enable_gpio_wakeup();
  }
  if (err == ESP_OK) {
    ESP_LOGI(TAG, "hold GPIO %d for %d s to erase the device password", PIN,
             HOLD_S);
  } else {
    ESP_LOGE(TAG, "button not set up: %s", esp_err_to_name(err));
  }
}

#endif
