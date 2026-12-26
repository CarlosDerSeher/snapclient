/*
 * Password for the app UI (CONFIG_SNAPCLIENT_APP_UI), set in the browser.
 *
 * NVS holds a salted PBKDF2 hash, never the password. A login returns a random
 * session id as a cookie; it is kept in RAM only, so a restart, a logout or a
 * new password ends all sessions. Without a password everything is open.
 *
 * Every request that changes something must carry the X-Snapclient header. A
 * page from another site can't send it: that needs a CORS preflight, which
 * this server doesn't allow.
 *
 * All functions run in the httpd task (init before it starts): no locking.
 */

#include "http_auth.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/pkcs5.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"

static const char *TAG = "UI_AUTH";

#define NVS_NAMESPACE "ui_auth"
#define NVS_KEY "pw"
#define PBKDF2_ITERATIONS 5000
#define PW_MIN 8
#define PW_MAX 64
#define SESSION_HEX 32

typedef struct {
  uint8_t salt[16];
  uint8_t hash[32];
} stored_pw_t;

static stored_pw_t stored;
static bool pw_set = false;
static bool pw_unreadable = false;
static char session[SESSION_HEX + 1];  // empty: nobody is logged in

static bool equal_const_time(const void *a, const void *b, size_t len) {
  const volatile uint8_t *x = a, *y = b;
  uint8_t diff = 0;
  for (size_t i = 0; i < len; i++) {
    diff |= x[i] ^ y[i];
  }
  return diff == 0;
}

static bool hash_pw(const char *pw, const uint8_t salt[16], uint8_t out[32]) {
  return mbedtls_pkcs5_pbkdf2_hmac_ext(
             MBEDTLS_MD_SHA256, (const unsigned char *)pw, strlen(pw), salt, 16,
             PBKDF2_ITERATIONS, 32, out) == 0;
}

static bool pw_matches(const char *pw) {
  uint8_t h[32];
  return !pw_unreadable && hash_pw(pw, stored.salt, h) &&
         equal_const_time(h, stored.hash, sizeof(h));
}

void ui_auth_init(void) {
  nvs_handle_t h;
  size_t len = sizeof(stored);

  esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
  if (err == ESP_OK) {
    err = nvs_get_blob(h, NVS_KEY, &stored, &len);
    nvs_close(h);
  }
  if (err == ESP_ERR_NVS_NOT_FOUND) {
    return;  // no password
  }
  // a password that can't be read must not open the device
  pw_set = true;
  if (err != ESP_OK || len != sizeof(stored)) {
    pw_unreadable = true;
    ESP_LOGE(TAG, "password not readable (%s), UI locked", esp_err_to_name(err));
  }
}

bool ui_auth_password_set(void) { return pw_set; }

static bool session_valid(httpd_req_t *req) {
  char sid[SESSION_HEX + 1];
  size_t len = sizeof(sid);
  return session[0] != '\0' &&
         httpd_req_get_cookie_val(req, "sid", sid, &len) == ESP_OK &&
         strlen(sid) == SESSION_HEX &&
         equal_const_time(sid, session, SESSION_HEX);
}

static bool header_ok(httpd_req_t *req) {
  if (req->method == HTTP_GET ||
      httpd_req_get_hdr_value_len(req, "X-Snapclient") > 0) {
    return true;
  }
  httpd_resp_set_status(req, "403 Forbidden");
  httpd_resp_sendstr(req, "X-Snapclient header missing");
  return false;
}

esp_err_t require_http_auth(httpd_req_t *req) {
  if (!header_ok(req)) {
    return ESP_ERR_INVALID_STATE;
  }
  if (!pw_set || session_valid(req)) {
    return ESP_OK;
  }
  httpd_resp_set_status(req, "401 Unauthorized");
  httpd_resp_sendstr(req, "login required");
  return ESP_ERR_INVALID_STATE;
}

/* body as a string; false (request answered or dead) if it doesn't fit */
bool ui_read_body(httpd_req_t *req, char *buf, size_t size) {
  size_t got = 0;
  int timeouts = 0;

  if (req->content_len >= size) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "too long");
    return false;
  }
  while (got < req->content_len) {
    int r = httpd_req_recv(req, buf + got, req->content_len - got);
    if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 2) {
      continue;
    }
    if (r <= 0) {
      return false;
    }
    got += r;
  }
  buf[got] = '\0';
  return true;
}

static esp_err_t answer(httpd_req_t *req, const char *status, const char *msg) {
  httpd_resp_set_status(req, status);
  return httpd_resp_sendstr(req, msg);
}

/* new session id and its cookie; cookie must live until the response is sent */
static void start_session(httpd_req_t *req, char *cookie, size_t size) {
  uint8_t rnd[SESSION_HEX / 2];
  esp_fill_random(rnd, sizeof(rnd));  // Wi-Fi is on: a true random source
  for (size_t i = 0; i < sizeof(rnd); i++) {
    snprintf(session + 2 * i, 3, "%02x", rnd[i]);
  }
  snprintf(cookie, size, "sid=%s; Path=/; HttpOnly; SameSite=Strict", session);
  httpd_resp_set_hdr(req, "Set-Cookie", cookie);
}

static void wrong_password_delay(void) {
  ESP_LOGW(TAG, "wrong password");
  vTaskDelay(pdMS_TO_TICKS(1000));  // slows down guessing
}

/* POST /api/login, body: the password */
static esp_err_t login_handler(httpd_req_t *req) {
  char pw[PW_MAX + 1], cookie[96];

  if (!header_ok(req)) {
    return ESP_OK;
  }
  if (!ui_read_body(req, pw, sizeof(pw))) {
    return ESP_FAIL;
  }
  // no password (turned off meanwhile): the page may go on
  bool ok = !pw_set || pw_matches(pw);
  mbedtls_platform_zeroize(pw, sizeof(pw));
  if (!ok) {
    wrong_password_delay();
    return answer(req, "403 Forbidden", "wrong");
  }
  if (!pw_set) {
    // nothing to log in to
  } else if (session[0] == '\0') {
    start_session(req, cookie, sizeof(cookie));
  } else {  // a second browser joins the running session
    snprintf(cookie, sizeof(cookie), "sid=%s; Path=/; HttpOnly; SameSite=Strict",
             session);
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
  }
  return answer(req, "200 OK", "ok");
}

/* POST /api/logout: ends the session in all browsers */
static esp_err_t logout_handler(httpd_req_t *req) {
  if (require_http_auth(req) != ESP_OK) {
    return ESP_OK;
  }
  session[0] = '\0';
  return answer(req, "200 OK", "ok");
}

/* POST /api/password, body: old password, newline, new password (empty: off) */
static esp_err_t password_handler(httpd_req_t *req) {
  char body[2 * PW_MAX + 2], cookie[96];

  if (require_http_auth(req) != ESP_OK) {
    return ESP_OK;
  }
  if (!ui_read_body(req, body, sizeof(body))) {
    return ESP_FAIL;
  }
  char *new_pw = strchr(body, '\n');
  if (new_pw == NULL) {
    return answer(req, "400 Bad Request", "format");
  }
  *new_pw++ = '\0';
  size_t len = strlen(new_pw);

  esp_err_t res;
  if (pw_set && !pw_matches(body)) {
    wrong_password_delay();
    res = answer(req, "403 Forbidden", "wrong");
  } else if (len != 0 && (len < PW_MIN || len > PW_MAX)) {
    res = answer(req, "400 Bad Request", "length");
  } else {
    stored_pw_t next = {0};
    nvs_handle_t h;
    bool hashed = true;
    if (len != 0) {
      esp_fill_random(next.salt, sizeof(next.salt));
      hashed = hash_pw(new_pw, next.salt, next.hash);
    }
    esp_err_t err = hashed ? nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) : ESP_FAIL;
    if (err == ESP_OK) {
      err = len != 0 ? nvs_set_blob(h, NVS_KEY, &next, sizeof(next))
                     : nvs_erase_key(h, NVS_KEY);
      if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;  // off already
      }
      if (err == ESP_OK) {
        err = nvs_commit(h);
      }
      nvs_close(h);
    }
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "password not saved: %s", esp_err_to_name(err));
      res = answer(req, "500 Internal Server Error", "not saved");
    } else {
      stored = next;
      pw_set = len != 0;
      session[0] = '\0';
      if (pw_set) {
        start_session(req, cookie, sizeof(cookie));  // stay logged in here
      }
      ESP_LOGI(TAG, "password %s", pw_set ? "set" : "removed");
      res = answer(req, "200 OK", "ok");
    }
  }
  mbedtls_platform_zeroize(body, sizeof(body));
  return res;
}

void ui_auth_register_handlers(httpd_handle_t server) {
  static const httpd_uri_t uris[UI_AUTH_URI_HANDLERS] = {
      {.uri = "/api/login", .method = HTTP_POST, .handler = login_handler},
      {.uri = "/api/logout", .method = HTTP_POST, .handler = logout_handler},
      {.uri = "/api/password", .method = HTTP_POST, .handler = password_handler},
  };
  for (int i = 0; i < UI_AUTH_URI_HANDLERS; i++) {
    httpd_register_uri_handler(server, &uris[i]);
  }
}
