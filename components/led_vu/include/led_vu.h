#ifndef __LED_VU_H__
#define __LED_VU_H__

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Starts the LED VU meter (CONFIG_SNAPCLIENT_LED_VU_METER): hooks into the
 * player and creates the low priority task that drives the strip. Call once,
 * after init_player(). Returns ESP_ERR_NOT_SUPPORTED if the option is off or
 * no GPIO is set.
 */
esp_err_t led_vu_init(void);

/**
 * Shows the mute state of this client: while muted the meter only lights the
 * first LED, in red. Any task may call it.
 */
void led_vu_set_muted(bool muted);

#ifdef __cplusplus
}
#endif

#endif  // __LED_VU_H__
