#pragma once

#include <stdint.h>

#include "esp_http_server.h"

#define UI_LIVE_URI_HANDLERS 1

/* start counting dropouts and recording the Wi-Fi signal */
void ui_live_init(void);
void ui_live_register_handlers(httpd_handle_t server);
/* dropouts since the start */
uint32_t ui_live_dropouts(void);
/* Wi-Fi signal in dBm, measured once a minute; 0: none */
int ui_live_rssi(void);
/* restart every 7 or 30 days while nothing plays, 0: off */
esp_err_t ui_live_set_restart_days(long days);
