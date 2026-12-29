/*
 * state LED handler
 * A. Fohl andreas@fohl.net
 * configure state LEDs for custom boards
 */
#ifndef _STATELEDS_H_
#define _STATELEDS_H_

#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialize STATELED Pins
 */
esp_err_t stateleds_init();

/**
 * Deinitialize STATELED Pins
 */
esp_err_t stateleds_deinit();

/**
 * Set PLAY LED
 */
esp_err_t stateleds_setplay(bool enabled);

/**
 * Set IDLE LED
 */
esp_err_t stateleds_setidle(bool enabled);

/**
 * Set MUTE LED
 */
esp_err_t stateleds_setmute(bool enabled);

/**
 * Set ERR LED
 */
esp_err_t stateleds_seterr(bool enabled);

#ifdef __cplusplus
}
#endif

#endif

