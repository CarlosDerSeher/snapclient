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
#if CONFIG_SNAPCLIENT_ROTARY
#include "iot_knob.h"
#endif
#if CONFIG_IDF_TARGET_ESP32
#include "driver/touch_pad.h"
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
 * A custom driver for the button library: a key counts as pressed while its
 * filtered touch value is below TOUCH_PRESSED_PERCENT of the value measured
 * at init. The touch filter polls all the time, so touch keys don't support
 * power save.
 * ---------------------------------------------------------------------------
 */

#if CONFIG_IDF_TARGET_ESP32

// period of the touch driver's IIR filter
#define TOUCH_FILTER_PERIOD_MS 10
// a touch lowers the value, the key is pressed below this percentage of the
// untouched value (the same as ADF uses for the LyraT)
#define TOUCH_PRESSED_PERCENT 70

typedef struct {
  button_driver_t base;
  touch_pad_t pad;
  uint16_t threshold;  // pressed below this filtered value
} touch_key_t;

static uint8_t touch_key_is_pressed(button_driver_t *driver) {
  touch_key_t *key = __containerof(driver, touch_key_t, base);
  uint16_t value;

  if (touch_pad_read_filtered(key->pad, &value) != ESP_OK) {
    return 0;  // no filtered value yet
  }
  return value < key->threshold;
}

static esp_err_t touch_key_del(button_driver_t *driver) {
  free(__containerof(driver, touch_key_t, base));
  return ESP_OK;
}

// set up the touch sensor once. Timer mode measures in the background, so
// reading never waits for a measurement.
static esp_err_t touch_key_init_sensor(void) {
  static bool done = false;
  if (done) {
    return ESP_OK;
  }

  esp_err_t err = touch_pad_init();
  if (err == ESP_OK) {
    err = touch_pad_set_fsm_mode(TOUCH_FSM_MODE_TIMER);
  }
  if (err == ESP_OK) {
    err = touch_pad_set_voltage(TOUCH_HVOLT_2V7, TOUCH_LVOLT_0V5,
                                TOUCH_HVOLT_ATTEN_1V);
  }
  if (err == ESP_OK) {
    err = touch_pad_filter_start(TOUCH_FILTER_PERIOD_MS);
  }
  done = (err == ESP_OK);
  return err;
}

static esp_err_t touch_key_new(const button_config_t *cfg, int pad,
                               button_handle_t *btn) {
  uint16_t untouched;

  esp_err_t err = touch_key_init_sensor();
  if (err == ESP_OK) {
    err = touch_pad_config(pad, 0);  // 0: no interrupt threshold
  }
  if (err == ESP_OK) {
    err = touch_pad_read(pad, &untouched);
  }
  if (err != ESP_OK) {
    return err;
  }

  touch_key_t *key = calloc(1, sizeof(touch_key_t));
  if (key == NULL) {
    return ESP_ERR_NO_MEM;
  }
  key->base.get_key_level = touch_key_is_pressed;
  key->base.del = touch_key_del;
  key->pad = pad;
  key->threshold = untouched * TOUCH_PRESSED_PERCENT / 100;

  err = iot_button_create(cfg, &key->base, btn);
  if (err != ESP_OK) {
    free(key);
  }
  return err;
}

#else

static esp_err_t touch_key_new(const button_config_t *cfg, int pad,
                               button_handle_t *btn) {
  return ESP_ERR_NOT_SUPPORTED;  // other chips have a different touch sensor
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

/*
 * ---------------------------------------------------------------------------
 * Rotary encoder (CONFIG_SNAPCLIENT_ROTARY)
 *
 * espressif/knob reports a KNOB_LEFT / KNOB_RIGHT event per half step (two
 * edges, ending with both lines at the same level). One volume step is sent
 * per detent: once the half steps in one direction add up to
 * CONFIG_SNAPCLIENT_ROTARY_HALF_STEPS_PER_DETENT. Turning back cancels them,
 * so a knob that is wiggled but returns to its detent changes nothing. With
 * two half steps per detent the count is cleared whenever the lines are back
 * at their resting level, so one missed edge can't shift every later step to
 * the middle of a detent.
 * ---------------------------------------------------------------------------
 */

#if CONFIG_SNAPCLIENT_ROTARY

static int knob_half_steps = 0;  // only the esp_timer task touches it
static int knob_rest_level = 1;  // level of both lines at a detent

// runs in the esp_timer task: keep it short; usr_data is +1 or -1
static void knob_event_cb(void *knob, void *usr_data) {
  int dir = (int)(intptr_t)usr_data;
#if CONFIG_SNAPCLIENT_ROTARY_REVERSE
  dir = -dir;
#endif

  // a turn back cancels a half step in the other direction
  if ((knob_half_steps > 0 && dir < 0) || (knob_half_steps < 0 && dir > 0)) {
    knob_half_steps = 0;
  }
  knob_half_steps += dir;

  if (knob_half_steps >= CONFIG_SNAPCLIENT_ROTARY_HALF_STEPS_PER_DETENT) {
    knob_half_steps = 0;
    action_cb(BUTTONS_ACTION_KNOB_UP);
  } else if (knob_half_steps <=
             -CONFIG_SNAPCLIENT_ROTARY_HALF_STEPS_PER_DETENT) {
    knob_half_steps = 0;
    action_cb(BUTTONS_ACTION_KNOB_DOWN);
  } else if (gpio_get_level(CONFIG_SNAPCLIENT_ROTARY_A_GPIO) ==
             knob_rest_level) {
    // back at a detent without completing a step: resynchronize
    knob_half_steps = 0;
  }
}

static esp_err_t add_knob(void) {
  if (CONFIG_SNAPCLIENT_ROTARY_A_GPIO < 0 ||
      CONFIG_SNAPCLIENT_ROTARY_B_GPIO < 0) {
    return ESP_ERR_NOT_FOUND;
  }

  const knob_config_t cfg = {
      .default_direction = 0,
      .gpio_encoder_a = CONFIG_SNAPCLIENT_ROTARY_A_GPIO,
      .gpio_encoder_b = CONFIG_SNAPCLIENT_ROTARY_B_GPIO,
      // no scan timer while the knob rests, a GPIO level interrupt wakes it
      .enable_power_save = true,
  };
  knob_handle_t knob = iot_knob_create(&cfg);
  if (knob == NULL) {
    return ESP_FAIL;
  }

  // both lines rest at the same level (with pull-ups: high); take it from
  // the knob as it is now if they agree
  const int a = gpio_get_level(CONFIG_SNAPCLIENT_ROTARY_A_GPIO);
  if (a == gpio_get_level(CONFIG_SNAPCLIENT_ROTARY_B_GPIO)) {
    knob_rest_level = a;
  }

  esp_err_t err = iot_knob_register_cb(knob, KNOB_RIGHT, knob_event_cb,
                                       (void *)(intptr_t)1);
  if (err == ESP_OK) {
    err = iot_knob_register_cb(knob, KNOB_LEFT, knob_event_cb,
                               (void *)(intptr_t)-1);
  }
  if (err != ESP_OK) {
    iot_knob_delete(knob);
  }
  return err;
}

#endif  // CONFIG_SNAPCLIENT_ROTARY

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

#if CONFIG_SNAPCLIENT_ROTARY
  err = add_knob();
  if (err == ESP_OK) {
    ESP_LOGI(TAG, "added rotary encoder on GPIO%d (A) / GPIO%d (B)",
             CONFIG_SNAPCLIENT_ROTARY_A_GPIO, CONFIG_SNAPCLIENT_ROTARY_B_GPIO);
    added++;
  } else {
    ESP_LOGE(TAG, "rotary encoder: %s", esp_err_to_name(err));
  }
#endif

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
