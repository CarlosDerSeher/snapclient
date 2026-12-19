#ifndef __BUTTONS_H__
#define __BUTTONS_H__

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  BUTTONS_ACTION_VOLUME_UP,
  BUTTONS_ACTION_VOLUME_DOWN,
  BUTTONS_ACTION_PLAY_PAUSE,
  BUTTONS_ACTION_NEXT,
  BUTTONS_ACTION_PREVIOUS,
  // one detent of the rotary encoder (CONFIG_SNAPCLIENT_ROTARY)
  BUTTONS_ACTION_KNOB_UP,
  BUTTONS_ACTION_KNOB_DOWN,
} buttons_action_t;

/**
 * Called from the button timer task (esp_timer). Keep it short and don't
 * block, e.g. just post the action to a queue.
 */
typedef void (*buttons_action_cb_t)(buttons_action_t action);

/**
 * Set up the board's buttons (or the custom board's Kconfig GPIOs) and
 * report presses through cb.
 *
 * Returns ESP_ERR_NOT_FOUND if the board has no usable button.
 */
esp_err_t buttons_init(buttons_action_cb_t cb);

#ifdef __cplusplus
}
#endif

#endif  // __BUTTONS_H__
