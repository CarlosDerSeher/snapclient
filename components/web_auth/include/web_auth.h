#pragma once

/*
 * Optional device password and authenticated sessions for the web UI.
 *
 * Without a password every request is accepted that isn't from another website.
 * The board stores only an SRP6a salt and verifier (NVS namespace "webauth").
 * The browser logs in with SRP6a (RFC 5054 group 3072, SHA-512, ESP-IDF's
 * esp_srp) and gets a session key; every request that changes something
 * carries a sequence number and an AES-256-GCM tag (header X-Auth), and its
 * body is encrypted. Reading (pages, settings, status) needs no session.
 * Protocol: components/web_auth/README.md.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_http_server.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

/* URI handlers web_auth_register() adds (for max_uri_handlers) */
#define WEB_AUTH_URI_HANDLERS 8

/* Register /api/auth, /api/auth/{claim,start,verify,password,remove,check,logout}. */
esp_err_t web_auth_register(httpd_handle_t server);

/*
 * Call once at every start, right after nvs_flash_init(). Counts short
 * power-ons in a row, 5 of them erase the device password
 * (CONFIG_SNAPCLIENT_WEB_AUTH_POWER_RESET).
 */
void web_auth_power_on(void);

/*
 * Erase the password the user set, without a login; all other settings stay.
 * Only for someone at the board. Call it before the web server starts, or
 * restart after ESP_OK. ESP_ERR_NVS_NOT_FOUND: there was none.
 */
esp_err_t web_auth_erase_password(void);

/*
 * Call once at the start. Watches the button that erases the password when it
 * is held (CONFIG_SNAPCLIENT_WEB_AUTH_RESET_BUTTON); it restarts then.
 */
#if CONFIG_SNAPCLIENT_WEB_AUTH_RESET_BUTTON
void web_auth_reset_button_init(void);
#else
static inline void web_auth_reset_button_init(void) {}
#endif

/*
 * Check a request that changes something and return its decrypted body
 * (NUL-terminated, free() it; NULL and 0 for an empty body). Bodies larger
 * than max_len are refused. On failure the error response has been sent:
 * return ESP_FAIL from the handler.
 * Without a password (or with CONFIG_SNAPCLIENT_WEB_AUTH off) it refuses only
 * requests from other websites and reads the plain body; with max_len 0 it
 * ignores a body of up to 8 KB.
 */
esp_err_t web_auth_request(httpd_req_t *req, char **body, size_t *len,
                           size_t max_len);

/*
 * Same for requests whose body is too large to buffer (OTA upload): the tag
 * covers method, URI, length and the SHA-256 of the body. The handler reads the
 * plain body itself and must not use it unless it has this SHA-256.
 * Without a password (or with CONFIG_SNAPCLIENT_WEB_AUTH off) *has_sha256 is
 * false, and only requests from other websites are refused.
 */
esp_err_t web_auth_request_header_only(httpd_req_t *req, uint8_t sha256[32],
                                       bool *has_sha256);

/* Headers a CORS preflight must allow for the requests above. */
#define WEB_AUTH_CORS_HEADERS "Content-Type, X-Auth"

#ifdef __cplusplus
}
#endif
