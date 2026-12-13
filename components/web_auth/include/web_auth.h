#pragma once

/*
 * Device password and authenticated sessions for the web UI.
 *
 * The board stores only an SRP6a salt and verifier (NVS namespace "webauth").
 * The browser logs in with SRP6a (RFC 5054 group 3072, SHA-512, ESP-IDF's
 * esp_srp) and gets a session key; every request that changes something
 * carries a sequence number and an AES-256-GCM tag (header X-Auth), and its
 * body is encrypted. Reading (pages, settings, status) needs no session.
 * Protocol: components/web_auth/README.md.
 */

#include <stddef.h>

#include "esp_err.h"
#include "esp_http_server.h"

/* URI handlers web_auth_register() adds (for max_uri_handlers) */
#define WEB_AUTH_URI_HANDLERS 6

/* Register /api/auth, /api/auth/{claim,start,verify,password,logout}. */
esp_err_t web_auth_register(httpd_handle_t server);

/*
 * Check a request that changes something and return its decrypted body
 * (NUL-terminated, free() it; NULL and 0 for an empty body). Bodies larger
 * than max_len are refused. On failure the error response has been sent:
 * return ESP_FAIL from the handler.
 * With CONFIG_SNAPCLIENT_WEB_AUTH off, it only reads the plain body.
 */
esp_err_t web_auth_request(httpd_req_t *req, char **body, size_t *len,
                           size_t max_len);

/*
 * Same for requests whose body is too large to buffer (OTA upload): the tag
 * covers method, URI and length, not the body; the handler reads the plain
 * body itself.
 */
esp_err_t web_auth_request_header_only(httpd_req_t *req);

/* Headers a CORS preflight must allow for the requests above. */
#define WEB_AUTH_CORS_HEADERS "Content-Type, X-Auth"
