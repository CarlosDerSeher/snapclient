#pragma once

#include <stdbool.h>

#include "esp_http_server.h"
#include "sdkconfig.h"

/**
 * Check the HTTP Basic Auth header when CONFIG_HTTP_AUTH_ENABLE is set.
 * Sends a 401 challenge and returns an error if the request is not
 * authorized; returns ESP_OK otherwise (always, when auth is disabled).
 *
 * With CONFIG_SNAPCLIENT_APP_UI it checks the session of the password set in
 * the browser instead, see ui_auth.c.
 */
esp_err_t require_http_auth(httpd_req_t *req);

#if CONFIG_SNAPCLIENT_APP_UI
#define UI_AUTH_URI_HANDLERS 3
/* load the password; before the server starts */
void ui_auth_init(void);
bool ui_auth_password_set(void);
/* request body as a string; false: answered or closed, return ESP_FAIL */
bool ui_read_body(httpd_req_t *req, char *buf, size_t size);
void ui_auth_register_handlers(httpd_handle_t server);
#endif
