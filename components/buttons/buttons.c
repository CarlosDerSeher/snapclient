#include "buttons.h"

#include "sdkconfig.h"

#if CONFIG_SNAPCLIENT_BUTTONS

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "button_gpio.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "iot_button.h"
#if CONFIG_IDF_TARGET_ESP32
#include "driver/touch_sens.h"
#include "hal/touch_sensor_ll.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif

static const char *TAG = "BUTTONS";

/*
 * ---------------------------------------------------------------------------
 * Board key table
 *
 * Defines, for the selected board:
 *   board_keys[]      the keys, one {type, user_id, act_id} entry each
 *   BOARD_KEY_COUNT   number of entries in board_keys (0: board has no keys)
 *   KEY_ACTIVE_LEVEL  GPIO level of a pressed key
 *
 * board_keys = INPUT_KEY_DEFAULT_INFO() from the board's board_def.h,
 * KEY_ACTIVE_LEVEL = BUTTON_ACTIVE_LEVEL from board_def.h if defined, else 0
 * (the ADF boards are active low). The custom board builds both from its
 * menuconfig GPIOs.
 *
 * ---------------------------------------------------------------------------
 */

// The board_def.h tables use names from the ESP-ADF input key service, which
// isn't part of this project. These definitions are just enough to expand
// them.
enum {
  PERIPH_ID_BUTTON = 1,
  PERIPH_ID_TOUCH,
  PERIPH_ID_ADC_BTN,
};

enum {
  INPUT_KEY_USER_ID_REC = 1,
  INPUT_KEY_USER_ID_SET,
  INPUT_KEY_USER_ID_PLAY,
  INPUT_KEY_USER_ID_MODE,
  INPUT_KEY_USER_ID_VOLDOWN,
  INPUT_KEY_USER_ID_VOLUP,
  INPUT_KEY_USER_ID_MUTE,
  INPUT_KEY_USER_ID_COLOR,
};

typedef struct {
  int type;     // PERIPH_ID_*
  int user_id;  // INPUT_KEY_USER_ID_*
  int act_id;   // GPIO, touch pad or ADC channel, depending on type
} board_key_t;

#include "board.h"  // includes board_def.h with its dependencies

#if defined(BUTTON_ACTIVE_LEVEL)
#define KEY_ACTIVE_LEVEL BUTTON_ACTIVE_LEVEL
#else
// the ADF board definitions are all active low
#define KEY_ACTIVE_LEVEL 0
#endif

#if defined(INPUT_KEY_DEFAULT_INFO)
static const board_key_t board_keys[] = INPUT_KEY_DEFAULT_INFO();
#define BOARD_KEY_COUNT (sizeof(board_keys) / sizeof(board_key_t))
#else
static const board_key_t board_keys[1];  // board without keys
#define BOARD_KEY_COUNT 0
#endif

/*
 * ---------------------------------------------------------------------------
 * Key map
 *
 * Defines key_map[]: which action a library event on a key triggers, one
 * {user_id, event, clicks, action} entry each. Keys without an entry are
 * not used.
 * ---------------------------------------------------------------------------
 */

// hold a key this long before LONG_PRESS_HOLD starts. It then repeats every
// CONFIG_BUTTON_LONG_PRESS_HOLD_SERIAL_TIME_MS.
#define LONG_PRESS_TIME_MS 500
// max gap between the clicks of a double / triple click
#define CLICK_GAP_MS 300
// gap for keys without click actions. The library only starts LONG_PRESS_HOLD
// on the first press of a click sequence, so with a long gap a hold right
// after a tap would not repeat.
#define NO_CLICK_GAP_MS 50

static const struct {
  int user_id;            // INPUT_KEY_USER_ID_*
  button_event_t event;   // event of the button library
  uint16_t clicks;        // number of clicks, only for BUTTON_MULTIPLE_CLICK
  buttons_action_t action;
} key_map[] = {
    {INPUT_KEY_USER_ID_VOLUP, BUTTON_PRESS_DOWN, 0, BUTTONS_ACTION_VOLUME_UP},
    {INPUT_KEY_USER_ID_VOLUP, BUTTON_LONG_PRESS_HOLD, 0, BUTTONS_ACTION_VOLUME_UP},
    {INPUT_KEY_USER_ID_VOLDOWN, BUTTON_PRESS_DOWN, 0, BUTTONS_ACTION_VOLUME_DOWN},
    {INPUT_KEY_USER_ID_VOLDOWN, BUTTON_LONG_PRESS_HOLD, 0, BUTTONS_ACTION_VOLUME_DOWN},
    {INPUT_KEY_USER_ID_PLAY, BUTTON_MULTIPLE_CLICK, 1, BUTTONS_ACTION_PLAY_PAUSE},
    {INPUT_KEY_USER_ID_PLAY, BUTTON_MULTIPLE_CLICK, 2, BUTTONS_ACTION_NEXT},
    {INPUT_KEY_USER_ID_PLAY, BUTTON_MULTIPLE_CLICK, 3, BUTTONS_ACTION_PREVIOUS},
};
#define KEY_MAP_COUNT (sizeof(key_map) / sizeof(key_map[0]))

/*
 * ---------------------------------------------------------------------------
 * Touch keys (ESP32 touch sensor, e.g. LyraT)
 *
 * A custom driver for the button library. The touch hardware measures all
 * pads on its own every TOUCH_MEAS_INTERVAL_US and raises its interrupt after
 * each round in which a pad is below its threshold (TOUCH_PRESSED_PERCENT of
 * the untouched value, measured by touch_keys_start()). The interrupt notes
 * the time per pad and starts the button library's scan timer; a key counts
 * as pressed while the interrupt reported it within TOUCH_RELEASE_MS. The
 * library stops the timer again once all keys are released, so nothing runs
 * on the CPU while no key is touched, and a touch wakes the chip from light
 * sleep.
 * ---------------------------------------------------------------------------
 */

#if CONFIG_IDF_TARGET_ESP32

// pause between two measurement rounds of all pads, done by the touch
// hardware
#define TOUCH_MEAS_INTERVAL_US 20000
// charge time of one pad per measurement
#define TOUCH_CHARGE_MS 1.0
// a touch lowers the value, the key is pressed below this percentage of the
// untouched value (the same as ADF uses for the LyraT)
#define TOUCH_PRESSED_PERCENT 70
// a key counts as released when the interrupt hasn't reported it for this
// long: about three measurement rounds, so that a held key isn't released
// while flash writes hold back the touch interrupt
#define TOUCH_RELEASE_MS 70

typedef struct {
  button_driver_t base;
  touch_channel_handle_t chan;
  int pad;
} touch_key_t;

// channel settings of all touch keys, touch_keys_start() sets the threshold.
// Threshold 0 is never reached, so a key isn't active before that.
static const touch_channel_config_t touch_chan_cfg = {
    .abs_active_thresh = {0},
    .charge_speed = TOUCH_CHARGE_SPEED_7,
    .init_charge_volt = TOUCH_INIT_CHARGE_VOLT_DEFAULT,
    .group = TOUCH_CHAN_TRIG_GROUP_BOTH,
};

static touch_sensor_handle_t touch_sens = NULL;  // set by touch_key_init_sensor()
static touch_key_t *touch_keys[SOC_TOUCH_SENSOR_NUM];  // added by touch_key_new()
static size_t touch_key_count = 0;
// per pad: time of the last interrupt that reported it touched, in ms
static volatile uint32_t touch_active_ms[SOC_TOUCH_SENSOR_NUM];

static uint32_t touch_now_ms(void) {
  return (uint32_t)(esp_timer_get_time() / 1000);
}

static uint8_t touch_key_is_pressed(button_driver_t *driver) {
  touch_key_t *key = __containerof(driver, touch_key_t, base);

  return touch_now_ms() - touch_active_ms[key->pad] < TOUCH_RELEASE_MS;
}

// only called before touch_keys_start(), by add_key() on an error, while
// channels can still be deleted
static esp_err_t touch_key_del(button_driver_t *driver) {
  touch_key_t *key = __containerof(driver, touch_key_t, base);

  for (size_t i = 0; i < touch_key_count; i++) {
    if (touch_keys[i] == key) {
      touch_keys[i] = touch_keys[--touch_key_count];
      break;
    }
  }
  touch_sensor_del_channel(key->chan);
  free(key);
  return ESP_OK;
}

// touch interrupt: at least one pad is below its threshold
static bool touch_key_active_isr(touch_sensor_handle_t sens,
                                 const touch_hw_active_event_data_t *event,
                                 void *user_ctx) {
  uint32_t now_ms = touch_now_ms();

  for (int pad = 0; pad < SOC_TOUCH_SENSOR_NUM; pad++) {
    if (event->active_mask & (1u << pad)) {
      touch_active_ms[pad] = now_ms;
    }
  }
  iot_button_resume();  // start the scan timer, if it isn't running yet
  return false;
}

// set up the touch controller once
static esp_err_t touch_key_init_sensor(void) {
  if (touch_sens != NULL) {
    return ESP_OK;
  }

  touch_sensor_sample_config_t sample_cfg =
      TOUCH_SENSOR_V1_DEFAULT_SAMPLE_CONFIG(
          TOUCH_CHARGE_MS, TOUCH_VOLT_LIM_L_0V5, TOUCH_VOLT_LIM_H_1V7);
  touch_sensor_config_t sens_cfg =
      TOUCH_SENSOR_DEFAULT_BASIC_CONFIG(1, &sample_cfg);
  sens_cfg.meas_interval_us = TOUCH_MEAS_INTERVAL_US;
  const touch_event_callbacks_t callbacks = {
      .on_hw_active = touch_key_active_isr,
  };
  touch_sensor_handle_t sens = NULL;

  esp_err_t err = touch_sensor_new_controller(&sens_cfg, &sens);
  if (err == ESP_OK) {
    err = touch_sensor_register_callbacks(sens, &callbacks, NULL);
  }
  if (err != ESP_OK) {
    if (sens != NULL) {
      touch_sensor_del_controller(sens);
    }
    return err;
  }
  touch_sens = sens;
  return ESP_OK;
}

static esp_err_t touch_key_new(const button_config_t *cfg, int pad,
                               button_handle_t *btn) {
  touch_channel_handle_t chan = NULL;

  esp_err_t err = touch_key_init_sensor();
  if (err == ESP_OK) {
    err = touch_sensor_new_channel(touch_sens, pad, &touch_chan_cfg, &chan);
  }
  if (err != ESP_OK) {
    return err;
  }

  touch_key_t *key = calloc(1, sizeof(touch_key_t));
  if (key == NULL) {
    touch_sensor_del_channel(chan);
    return ESP_ERR_NO_MEM;
  }
  key->base.get_key_level = touch_key_is_pressed;
  key->base.del = touch_key_del;
  // let the library stop its scan timer while no key is pressed, the touch
  // interrupt starts it again. No enter / exit hooks: the interrupt stays on.
  key->base.enable_power_save = true;
  key->chan = chan;
  key->pad = pad;

  err = iot_button_create(cfg, &key->base, btn);
  if (err != ESP_OK) {
    touch_sensor_del_channel(chan);
    free(key);
    return err;
  }
  touch_keys[touch_key_count++] = key;
  return ESP_OK;
}

// Measure the untouched value of all touch keys, set their thresholds and
// start measuring, with touch as light sleep wakeup source.
//
// Runs after all keys are added: on the ESP32, IDF refuses GPIO wakeup
// (which the GPIO keys enable when they are created) once touch wakeup is on,
// because forcing RTC_PERIPH on would disturb the touch FSM. The other order
// is accepted, and the touch driver keeps RTC_PERIPH on in light sleep anyway.
// So nothing may call esp_sleep_enable_gpio_wakeup() after buttons_init().
static esp_err_t touch_keys_start(void) {
  const touch_sleep_config_t sleep_cfg = TOUCH_SENSOR_DEFAULT_LSLP_CONFIG();
  uint32_t untouched[SOC_TOUCH_SENSOR_NUM];
  bool enabled = false, scanning = false;
  size_t working = 0;

  if (touch_key_count == 0) {
    return ESP_OK;
  }

  // measure a few rounds, then read the last one
  esp_err_t err = touch_sensor_enable(touch_sens);
  enabled = (err == ESP_OK);
  if (err == ESP_OK) {
    err = touch_sensor_start_continuous_scanning(touch_sens);
    scanning = (err == ESP_OK);
  }
  if (err == ESP_OK) {
    vTaskDelay(pdMS_TO_TICKS(3 * TOUCH_MEAS_INTERVAL_US / 1000));
    err = touch_sensor_stop_continuous_scanning(touch_sens);
    scanning = (err != ESP_OK);
  }
  for (size_t i = 0; i < touch_key_count && err == ESP_OK; i++) {
    // The result registers keep each pad's last value. Read them directly:
    // touch_channel_read_data() refuses RAW on the ESP32 in IDF 5.5 (its
    // check in touch_priv_channel_read_data() only lets SMOOTH through).
    touch_ll_read_chan_data(touch_keys[i]->pad, TOUCH_LL_READ_RAW,
                            &untouched[i]);
    if (untouched[i] * TOUCH_PRESSED_PERCENT / 100 == 0) {
      // no usable measurement: the pad keeps threshold 0 and never counts
      // as pressed, the other keys still work
      untouched[i] = 0;
      ESP_LOGW(TAG, "touch pad %d: no measurement, key disabled",
               touch_keys[i]->pad);
    } else {
      working++;
    }
  }
  if (err == ESP_OK && working == 0) {
    err = ESP_ERR_INVALID_RESPONSE;  // no pad gives a value
  }
  if (err == ESP_OK) {
    err = touch_sensor_disable(touch_sens);
    enabled = (err != ESP_OK);
  }

  // channels and the sleep config can only be changed while disabled
  for (size_t i = 0; i < touch_key_count && err == ESP_OK; i++) {
    if (untouched[i] == 0) {
      continue;  // disabled above, keeps threshold 0
    }
    touch_channel_config_t chan_cfg = touch_chan_cfg;
    chan_cfg.abs_active_thresh[0] = untouched[i] * TOUCH_PRESSED_PERCENT / 100;
    ESP_LOGI(TAG, "touch pad %d: untouched %lu, threshold %lu",
             touch_keys[i]->pad, untouched[i], chan_cfg.abs_active_thresh[0]);
    err = touch_sensor_reconfig_channel(touch_keys[i]->chan, &chan_cfg);
    // not pressed until the interrupt reports it
    touch_active_ms[touch_keys[i]->pad] = touch_now_ms() - TOUCH_RELEASE_MS;
  }
  if (err == ESP_OK) {
    err = touch_sensor_config_sleep_wakeup(touch_sens, &sleep_cfg);
  }
  if (err == ESP_OK) {
    err = touch_sensor_enable(touch_sens);
    enabled = (err == ESP_OK);
  }
  if (err == ESP_OK) {
    err = touch_sensor_start_continuous_scanning(touch_sens);
    scanning = (err == ESP_OK);
  }

  if (err != ESP_OK) {
    // leave the touch sensor off, the touch keys never count as pressed
    if (scanning) {
      touch_sensor_stop_continuous_scanning(touch_sens);
    }
    if (enabled) {
      touch_sensor_disable(touch_sens);
    }
  }
  return err;
}

#else

static esp_err_t touch_key_new(const button_config_t *cfg, int pad,
                               button_handle_t *btn) {
  return ESP_ERR_NOT_SUPPORTED;  // other chips have a different touch sensor
}

static esp_err_t touch_keys_start(void) {
  return ESP_OK;  // no touch keys
}

#endif  // CONFIG_IDF_TARGET_ESP32

/*
 * ---------------------------------------------------------------------------
 * Init: one library button per used key in board_keys, with a callback for
 * each of its key_map entries
 * ---------------------------------------------------------------------------
 */

static buttons_action_cb_t action_cb = NULL;  // set in buttons_init()

// runs in the button library's esp_timer task, usr_data is the action
static void key_event_cb(void *btn, void *usr_data) {
  action_cb((buttons_action_t)(intptr_t)usr_data);
}

// true if key_map has an entry for user_id
static bool is_in_keymap(int user_id) {
  for (size_t i = 0; i < KEY_MAP_COUNT; i++) {
    if (key_map[i].user_id == user_id) {
      return true;
    }
  }
  return false;
}

// true if key_map has a BUTTON_MULTIPLE_CLICK entry for user_id
static bool has_clicks(int user_id) {
  for (size_t i = 0; i < KEY_MAP_COUNT; i++) {
    if (key_map[i].user_id == user_id &&
        key_map[i].event == BUTTON_MULTIPLE_CLICK) {
      return true;
    }
  }
  return false;
}

static esp_err_t add_key(const board_key_t *key) {
  const button_config_t cfg = {
      .long_press_time = LONG_PRESS_TIME_MS,
      .short_press_time =
          has_clicks(key->user_id) ? CLICK_GAP_MS : NO_CLICK_GAP_MS,
  };
  button_handle_t btn = NULL;
  esp_err_t err;

  if (key->type == PERIPH_ID_TOUCH) {
    err = touch_key_new(&cfg, key->act_id, &btn);
  } else {
    const button_gpio_config_t gpio_cfg = {
        .gpio_num = key->act_id,
        .active_level = KEY_ACTIVE_LEVEL,
        // stop the scan timer while no key is pressed, wake up on a GPIO
        // interrupt instead
        .enable_power_save = true,
        // input only pins (GPIO34-39 on the ESP32) have no internal pulls
        .disable_pull = !GPIO_IS_VALID_OUTPUT_GPIO(key->act_id),
    };
    err = iot_button_new_gpio_device(&cfg, &gpio_cfg, &btn);
  }
  for (size_t i = 0; i < KEY_MAP_COUNT && err == ESP_OK; i++) {
    if (key_map[i].user_id != key->user_id) {
      continue;
    }
    button_event_args_t args = {.multiple_clicks.clicks = key_map[i].clicks};
    err = iot_button_register_cb(btn, key_map[i].event, &args, key_event_cb,
                                 (void *)(intptr_t)key_map[i].action);
  }
  if (err != ESP_OK && btn != NULL) {
    iot_button_delete(btn);  // don't leave a key with only some callbacks
  }
  return err;
}

esp_err_t buttons_init(buttons_action_cb_t cb) {
  if (cb == NULL) {
    return ESP_ERR_INVALID_ARG;
  }
  action_cb = cb;

  // There is one GPIO ISR service shared by all drivers, and the first
  // install sets its flags. If nobody installed it yet, the button library
  // would install it with ESP_INTR_FLAG_IRAM, and then drivers whose ISR
  // handlers aren't in IRAM (e.g. ethernet) crash during flash writes. So
  // install it without flags. Drivers that come later, including the button
  // library, then log "already installed", which is harmless.
  esp_err_t err = gpio_install_isr_service(0);
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
    ESP_LOGW(TAG, "failed to install GPIO ISR service: %s",
             esp_err_to_name(err));
  }

  int added = 0;
  for (size_t i = 0; i < BOARD_KEY_COUNT; i++) {
    const board_key_t *key = &board_keys[i];

    if (!is_in_keymap(key->user_id) || key->act_id < 0) {
      continue;  // no function in snapclient, or not connected
    }
    if (key->type == PERIPH_ID_ADC_BTN) {
      ESP_LOGW(TAG, "ADC keys are not supported yet");
      continue;
    }

    const char *pin = key->type == PERIPH_ID_TOUCH ? "touch pad " : "GPIO";
    err = add_key(key);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "key on %s%d: %s", pin, key->act_id, esp_err_to_name(err));
      continue;
    }
    ESP_LOGI(TAG, "added key on %s%d", pin, key->act_id);
    added++;
  }

  err = touch_keys_start();
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "touch keys don't work: %s", esp_err_to_name(err));
  }

  if (added == 0) {
    ESP_LOGW(TAG, "no usable key found");
    return ESP_ERR_NOT_FOUND;
  }

  return ESP_OK;
}

#else  // CONFIG_SNAPCLIENT_BUTTONS

esp_err_t buttons_init(buttons_action_cb_t cb) {
  return ESP_ERR_NOT_SUPPORTED;
}

#endif  // CONFIG_SNAPCLIENT_BUTTONS
