#ifndef __UI_HTTP_SERVER_H__
#define __UI_HTTP_SERVER_H__

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>

#include "sdkconfig.h"
#include "stereo_pair.h"

/* The UDP logger can be switched on (web UI, General) when it is built in and
   its 2 sockets fit next to the web server's minimum of 2 open connections:
   CONFIG_LWIP_MAX_SOCKETS less 3 for httpd itself, 1 for the snapcast
   connection and those of the stereo pair. With the 10 sockets of
   sdkconfig.defaults and the stereo pair on, it doesn't fit (needs 11 with 1
   follower). */
#if CONFIG_ESP32_UDP_LOGGER_ENABLED && \
	(CONFIG_LWIP_MAX_SOCKETS - 3 - 1 - STEREO_PAIR_SOCKETS - 2 >= 2)
#define UI_UDP_LOGGER_SWITCH 1
#else
#define UI_UDP_LOGGER_SWITCH 0
#endif

void init_http_server(void);

/* true when the UDP logger was switched on at boot and runs */
bool ui_udp_logger_running(void);

/* DAC name as on the Device Info tab (a string literal) */
const char *device_info_dac(void);

typedef struct {
  char key[32];
  int32_t int_value;
} URL_t;

/*
 * Save a single integer parameter to NVS under namespace "ui_http".
 */
esp_err_t ui_http_save_param(const char *name, int32_t value);

/*
 * Load a single integer parameter from NVS. Returns ESP_OK on success or
 * ESP_ERR_NVS_NOT_FOUND if not present.
 */
esp_err_t ui_http_load_param(const char *name, int32_t *value);

#ifdef __cplusplus
}
#endif

#endif  // __UI_HTTP_SERVER_H__
