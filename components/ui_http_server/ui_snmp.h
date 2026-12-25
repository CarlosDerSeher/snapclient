#pragma once

#include <stdbool.h>

#include "esp_http_server.h"
#include "sdkconfig.h"

#if CONFIG_SNAPCLIENT_SNMP
#define UI_SNMP_URI_HANDLERS 1
/* start the agent if a community is stored */
void ui_snmp_init(void);
void ui_snmp_register_handlers(httpd_handle_t server);
bool ui_snmp_enabled(void);
#else
#define UI_SNMP_URI_HANDLERS 0
static inline void ui_snmp_init(void) {}
static inline void ui_snmp_register_handlers(httpd_handle_t server) {}
static inline bool ui_snmp_enabled(void) { return false; }
#endif
