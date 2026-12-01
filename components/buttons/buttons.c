#include "buttons.h"

#include "sdkconfig.h"

#if CONFIG_SNAPCLIENT_BUTTONS

#include <stdbool.h>
#include <stdint.h>

#include "button_gpio.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "iot_button.h"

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
 * custom board:   board_keys, KEY_ACTIVE_LEVEL from the menuconfig GPIOs,
 * prebuilt board: board_keys = INPUT_KEY_DEFAULT_INFO() from board_def.h,
 *                 KEY_ACTIVE_LEVEL 0 (the ADF boards are active low)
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

#if CONFIG_AUDIO_BOARD_CUSTOM

#if CONFIG_SNAPCLIENT_BUTTONS_ACTIVE_HIGH
#define KEY_ACTIVE_LEVEL 1
#else
#define KEY_ACTIVE_LEVEL 0
#endif

static const board_key_t board_keys[] = {
    {PERIPH_ID_BUTTON, INPUT_KEY_USER_ID_VOLUP,
     CONFIG_SNAPCLIENT_BUTTON_VOLUP_GPIO},
    {PERIPH_ID_BUTTON, INPUT_KEY_USER_ID_VOLDOWN,
     CONFIG_SNAPCLIENT_BUTTON_VOLDOWN_GPIO},
    {PERIPH_ID_BUTTON, INPUT_KEY_USER_ID_PLAY,
     CONFIG_SNAPCLIENT_BUTTON_PLAY_GPIO},
};
#define BOARD_KEY_COUNT (sizeof(board_keys) / sizeof(board_key_t))

#else  // prebuilt board

#include "board.h"  // includes board_def.h with its dependencies

// the ADF board definitions are all active low
#define KEY_ACTIVE_LEVEL 0

#if defined(INPUT_KEY_DEFAULT_INFO)
static const board_key_t board_keys[] = INPUT_KEY_DEFAULT_INFO();
#define BOARD_KEY_COUNT (sizeof(board_keys) / sizeof(board_key_t))
#else
static const board_key_t board_keys[1];  // board without keys
#define BOARD_KEY_COUNT 0
#endif

#endif  // CONFIG_AUDIO_BOARD_CUSTOM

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
 * Init: one library button per used GPIO key in board_keys, with a
 * callback for each of its key_map entries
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
  const button_gpio_config_t gpio_cfg = {
      .gpio_num = key->act_id,
      .active_level = KEY_ACTIVE_LEVEL,
      // stop the scan timer while no key is pressed, wake up on a GPIO
      // interrupt instead
      .enable_power_save = true,
      // input only pins (GPIO34-39 on the ESP32) have no internal pulls
      .disable_pull = !GPIO_IS_VALID_OUTPUT_GPIO(key->act_id),
  };
  button_handle_t btn = NULL;

  esp_err_t err = iot_button_new_gpio_device(&cfg, &gpio_cfg, &btn);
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
    if (key->type != PERIPH_ID_BUTTON) {
      ESP_LOGW(TAG, "touch and ADC keys are not supported yet");
      continue;
    }

    err = add_key(key);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "key on GPIO%d: %s", key->act_id, esp_err_to_name(err));
      continue;
    }
    ESP_LOGI(TAG, "added key on GPIO%d", key->act_id);
    added++;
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
