/*
 * Device password and authenticated sessions for the web UI, see web_auth.h
 * and README.md.
 */
#include "web_auth.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

/* httpd serves all clients from one task: a client that doesn't send its body
 * in this time must not block the others */
#define BODY_TIMEOUT_MS 10000
#define DRAIN_MAX 8192  // largest settings body; a firmware image is not read

/* Reasons in the X-Auth-Error header. Clients rely on them (README.md), the
 * text in the body is for people and may change. */
#define ERR_LOGIN_REQUIRED "login_required"
#define ERR_SESSION_EXPIRED "session_expired"
#define ERR_REPLAYED "replayed"
#define ERR_BAD_AUTH "bad_auth"
#define ERR_WRONG_PASSWORD "wrong_password"
#define ERR_WAIT "wait"
#define ERR_LOGIN_REPLACED "login_replaced"
#define ERR_NO_PASSWORD "no_password"
#define ERR_PASSWORD_SET "password_set"
#define ERR_FACTORY_PASSWORD "factory_password"
#define ERR_CROSS_SITE "cross_site"
#define ERR_BAD_REQUEST "bad_request"

static const char *TAG = "WEB_AUTH";

/* read the whole body of a request (NUL-terminated) */
static esp_err_t read_body(httpd_req_t *req, size_t max_len, char **out,
                           size_t *out_len) {
  *out = NULL;
  *out_len = 0;
  if (req->content_len == 0) {
    return ESP_OK;
  }
  if (req->content_len > max_len) {
    httpd_resp_set_status(req, "413 Payload Too Large");
    httpd_resp_sendstr(req, "request body too large");
    return ESP_FAIL;
  }
  char *buf = malloc(req->content_len + 1);
  if (!buf) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    return ESP_FAIL;
  }
  size_t got = 0;
  TickType_t start = xTaskGetTickCount();
  while (got < req->content_len) {
    int r = httpd_req_recv(req, buf + got, req->content_len - got);
    bool late = xTaskGetTickCount() - start >= pdMS_TO_TICKS(BODY_TIMEOUT_MS);
    if (r == HTTPD_SOCK_ERR_TIMEOUT && !late) {
      continue;
    }
    if (r <= 0 || (late && got + r < req->content_len)) {
      free(buf);
      return ESP_FAIL;  // connection gone or too slow, nothing to answer
    }
    got += r;
  }
  buf[got] = '\0';
  *out = buf;
  *out_len = got;
  return ESP_OK;
}

/* read the rest of a body and forget it; false when it didn't come in time */
static bool drain_body(httpd_req_t *req) {
  char rest[128];
  size_t left = req->content_len;
  TickType_t start = xTaskGetTickCount();
  while (left > 0) {
    int r = httpd_req_recv(req, rest, left < sizeof(rest) ? left : sizeof(rest));
    if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(BODY_TIMEOUT_MS) ||
        (r <= 0 && r != HTTPD_SOCK_ERR_TIMEOUT)) {
      return false;
    }
    left -= r > 0 ? r : 0;
  }
  return true;
}

/* Body of a request without a session. Where the device needs none (max_len 0)
   a small one is ignored, as before there was a password: scripts may send one,
   e.g. curl -d. */
static esp_err_t read_open_body(httpd_req_t *req, size_t max_len, char **out,
                                size_t *out_len) {
  if (max_len == 0 && req->content_len <= DRAIN_MAX) {
    *out = NULL;
    *out_len = 0;
    return drain_body(req) ? ESP_OK : ESP_FAIL;
  }
  return read_body(req, max_len, out, out_len);
}

/* Refuse a request. The rest of a small body is read first: closing the
   connection with unread data resets it, and the client may never see the
   answer (e.g. "session expired", which makes the page log in again). */
static esp_err_t send_status(httpd_req_t *req, const char *status,
                             const char *code, const char *msg) {
  if (req->content_len <= DRAIN_MAX) {
    char rest[128];
    TickType_t start = xTaskGetTickCount();
    while (httpd_req_recv(req, rest, sizeof(rest)) > 0 &&
           xTaskGetTickCount() - start < pdMS_TO_TICKS(BODY_TIMEOUT_MS)) {
    }
  }
  httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_set_hdr(req, "X-Auth-Error", code);
  httpd_resp_sendstr(req, msg);
  return ESP_FAIL;
}

/* Names that a website on the internet can't have, so a page opened under one
   comes from the own network. */
static bool local_name(const char *host, size_t len) {
  static const char *const ends[] = {".local", ".lan",       ".home",
                                     ".home.arpa", ".internal", ".localdomain",
                                     ".fritz.box"};
  if (len == 0) {
    return false;
  }
  if (strspn(host, "0123456789.") >= len || !memchr(host, '.', len)) {
    return true;  // IP address, or a name without a domain
  }
  for (size_t i = 0; i < sizeof(ends) / sizeof(ends[0]); i++) {
    size_t n = strlen(ends[i]);
    if (len > n && strncasecmp(host + len - n, ends[i], n) == 0) {
      return true;
    }
  }
  return false;
}

/* Any website open in a browser of this network can send requests to the device.
   Signed ones are from a client that logged in, the others are checked here.
   Browsers name the page's address in Origin: it must be this device's (Origin
   host = Host), under a local name (no DNS rebinding). Scripts and apps send no
   Origin. Sends the error itself. */
static esp_err_t refuse_other_sites(httpd_req_t *req) {
  char host[96], origin[128];
  esp_err_t err =
      httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin));
  if (err == ESP_ERR_NOT_FOUND) {
    return ESP_OK;
  }
  /* any other error: longer than an address of ours */
  if (err == ESP_OK && httpd_req_get_hdr_value_str(req, "Host", host,
                                                   sizeof(host)) == ESP_OK) {
    const char *o = strstr(origin, "://");
    if (o && strcasecmp(o + 3, host) == 0 &&
        local_name(host, strcspn(host, ":"))) {
      return ESP_OK;
    }
  }
  ESP_LOGW(TAG, "refused %s: from another website", req->uri);
  return send_status(req, "403 Forbidden", ERR_CROSS_SITE,
                     "refused: sent by another website. Open the device by its "
                     "IP address or .local name");
}

#if !CONFIG_SNAPCLIENT_WEB_AUTH

esp_err_t web_auth_register(httpd_handle_t server) {
  (void)server;
  return ESP_OK;
}

void web_auth_power_on(void) {}

esp_err_t web_auth_request(httpd_req_t *req, char **body, size_t *len,
                           size_t max_len) {
  *body = NULL;
  *len = 0;
  if (refuse_other_sites(req) != ESP_OK) {
    return ESP_FAIL;
  }
  return read_open_body(req, max_len, body, len);
}

esp_err_t web_auth_request_header_only(httpd_req_t *req, uint8_t sha256[32],
                                       bool *has_sha256) {
  (void)sha256;
  *has_sha256 = false;
  return refuse_other_sites(req);
}

#else  // CONFIG_SNAPCLIENT_WEB_AUTH

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_srp.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mbedtls/bignum.h"
#include "mbedtls/dhm.h"
#include "mbedtls/gcm.h"
#include "mbedtls/md.h"
#include "mbedtls/sha512.h"
#include "nvs.h"

/* told to clients, so that they can say what helps with a forgotten password */
#if CONFIG_SNAPCLIENT_WEB_AUTH_RESET_BUTTON
#define RESET_BUTTON_S CONFIG_SNAPCLIENT_WEB_AUTH_RESET_HOLD_S
#else
#define RESET_BUTTON_S 0
#endif
#if CONFIG_SNAPCLIENT_WEB_AUTH_POWER_RESET
#define RESET_POWER true
#else
#define RESET_POWER false
#endif

#define USER "admin"
/* The first password is set in a login as this user with this public password.
 * It protects nothing by itself (anyone in the network may set the first
 * password), but SRP encrypts the new salt and verifier: with them, someone who
 * listens could test passwords offline. */
#define SETUP_USER "setup"
#define SETUP_PASSWORD "SETUP"
#define CLAIM_URI "/api/auth/claim"
#define NVS_NS "webauth"
#define NVS_LOGIN "login"
#define NVS_STARTS "starts"        // short power-ons in a row
#define NVS_WAS_RESET "was_reset"  // password erased with the power
#define NVS_FACTORY_NS "factory"  // SETTINGS_FACTORY_NAMESPACE (settings_manager.h)
#define SALT_MIN 16
#define SALT_MAX 32
#define VERIFIER_MAX 384  // 3072-bit group
#define SID_LEN 16
#define KEY_LEN 32
#define TAG_LEN 16
#define SHA_LEN 32
#define PROOF_LEN 64  // SHA-512
#define SESSIONS CONFIG_SNAPCLIENT_WEB_AUTH_SESSIONS
#define IDLE_US ((int64_t)CONFIG_SNAPCLIENT_WEB_AUTH_IDLE_MINUTES * 60 * 1000000)
#define PENDING_US (30 * 1000000LL)
#define AUTH_BODY_MAX 1024  // JSON with a verifier: ~850 B
#define AAD_PREFIX "snapclient-auth-v1"
#define HKDF_INFO "snapclient web auth v1"
#define LOGIN_ID_LEN 8

typedef struct {
  bool used;
  bool setup;  // from the setup login: may only set the first password
  uint8_t sid[SID_LEN];
  uint8_t key[KEY_LEN];
  uint64_t top;     // highest sequence number seen
  uint64_t window;  // bit n: top - n seen
  int64_t last_us;
} session_t;

/* as stored in NVS */
typedef struct {
  uint16_t salt_len;
  uint16_t verifier_len;
  uint8_t salt[SALT_MAX];
  uint8_t verifier[VERIFIER_MAX];
} credentials_t;

/* All handlers run in the single httpd task, so no locking. */
/* by the user or at the factory; true until NVS says that there is none, so that
   an error doesn't open the board */
static bool s_password_set = true;
static bool s_user_password;  // by the user
static bool s_was_reset;
static session_t s_sessions[SESSIONS];
static esp_srp_handle_t *s_pending;
static const uint8_t *s_pending_key;  // owned by s_pending
static uint16_t s_pending_key_len;
static uint8_t s_pending_id[LOGIN_ID_LEN];  // tells verify from an older start
static int64_t s_pending_us;
static bool s_pending_setup;
static uint32_t s_failures;
static int64_t s_blocked_until_us;

/* ---- helpers ---- */

static int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

/* returns the number of bytes, or -1 */
static int hex_decode(const char *hex, uint8_t *out, size_t max) {
  size_t n = strlen(hex);
  if ((n % 2) || (n / 2 > max)) {
    return -1;
  }
  for (size_t i = 0; i < n / 2; i++) {
    int hi = hex_val(hex[2 * i]), lo = hex_val(hex[2 * i + 1]);
    if (hi < 0 || lo < 0) {
      return -1;
    }
    out[i] = (uint8_t)(hi << 4 | lo);
  }
  return (int)(n / 2);
}

static char *hex_encode(const uint8_t *in, size_t len) {
  static const char d[] = "0123456789abcdef";
  char *s = malloc(2 * len + 1);
  if (s) {
    for (size_t i = 0; i < len; i++) {
      s[2 * i] = d[in[i] >> 4];
      s[2 * i + 1] = d[in[i] & 15];
    }
    s[2 * len] = '\0';
  }
  return s;
}

static esp_err_t send_json(httpd_req_t *req, cJSON *root) {
  char *s = root ? cJSON_PrintUnformatted(root) : NULL;
  cJSON_Delete(root);
  if (!s) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    return ESP_FAIL;
  }
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t err = httpd_resp_sendstr(req, s);
  free(s);
  return err;
}

/* body as JSON; sends the error itself */
static cJSON *read_json(httpd_req_t *req) {
  char *body;
  size_t len;
  if (read_body(req, AUTH_BODY_MAX, &body, &len) != ESP_OK) {
    return NULL;
  }
  cJSON *root = body ? cJSON_ParseWithLength(body, len) : NULL;
  free(body);
  if (!root) {
    send_status(req, "400 Bad Request", ERR_BAD_REQUEST,
                "expected a JSON body");
  }
  return root;
}

static const char *json_str(cJSON *root, const char *name) {
  cJSON *it = cJSON_GetObjectItemCaseSensitive(root, name);
  return cJSON_IsString(it) ? it->valuestring : NULL;
}

/* HKDF-SHA256 (RFC 5869), one output block */
static int hkdf32(const uint8_t *ikm, size_t ikm_len, const uint8_t *salt,
                  size_t salt_len, const char *info, uint8_t out[32]) {
  const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  uint8_t prk[32];
  int err = mbedtls_md_hmac(md, salt, salt_len, ikm, ikm_len, prk);
  if (err == 0) {
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    const uint8_t one = 1;
    if ((err = mbedtls_md_setup(&ctx, md, 1)) == 0 &&
        (err = mbedtls_md_hmac_starts(&ctx, prk, sizeof(prk))) == 0 &&
        (err = mbedtls_md_hmac_update(&ctx, (const uint8_t *)info,
                                      strlen(info))) == 0 &&
        (err = mbedtls_md_hmac_update(&ctx, &one, 1)) == 0) {
      err = mbedtls_md_hmac_finish(&ctx, out);
    }
    mbedtls_md_free(&ctx);
  }
  memset(prk, 0, sizeof(prk));
  return err;
}

static bool password_set(void) { return s_password_set; }

static void drop_pending(void) {
  if (s_pending) {
    esp_srp_free(s_pending);
    s_pending = NULL;
    s_pending_key = NULL;
    s_pending_key_len = 0;
  }
}

static void drop_sessions(const session_t *keep) {
  for (int i = 0; i < SESSIONS; i++) {
    if (&s_sessions[i] != keep) {
      memset(&s_sessions[i], 0, sizeof(s_sessions[i]));
    }
  }
}

static session_t *find_session(const uint8_t *sid) {
  int64_t now = esp_timer_get_time();
  for (int i = 0; i < SESSIONS; i++) {
    session_t *s = &s_sessions[i];
    if (s->used && now - s->last_us > IDLE_US) {
      memset(s, 0, sizeof(*s));
    }
    if (s->used && memcmp(s->sid, sid, SID_LEN) == 0) {
      return s;
    }
  }
  return NULL;
}

static session_t *new_session(void) {
  session_t *best = &s_sessions[0];
  for (int i = 0; i < SESSIONS; i++) {
    if (!s_sessions[i].used) {
      best = &s_sessions[i];
      break;
    }
    if (s_sessions[i].last_us < best->last_us) {
      best = &s_sessions[i];  // the least recently used one goes
    }
  }
  memset(best, 0, sizeof(*best));
  return best;
}

/* Both in one blob, which NVS replaces as a whole: with the new salt and the old
   verifier (power lost in between) nobody could log in any more. */
static esp_err_t store_credentials(const credentials_t *c) {
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
  if (err != ESP_OK) {
    return err;
  }
  /* first: a rest of an old count must not erase the new password */
  err = nvs_erase_key(h, NVS_STARTS);
  if ((err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) &&
      (err = nvs_set_blob(h, NVS_LOGIN, c, sizeof(*c))) == ESP_OK) {
    nvs_erase_key(h, NVS_WAS_RESET);
    err = nvs_commit(h);
  }
  nvs_close(h);
  if (err == ESP_OK) {
    drop_pending();  // started with the old password
    s_password_set = s_user_password = true;
    s_was_reset = false;
  }
  return err;
}

/* The password from the factory, see README.md. ESP_ERR_NVS_NOT_FOUND: there is
   none. Any other error: there may be one, so the board stays closed. */
static esp_err_t load_factory(credentials_t *c) {
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_FACTORY_NS, NVS_READONLY, &h);
  if (err != ESP_OK) {
    return err;
  }
  size_t sl = sizeof(c->salt), vl = sizeof(c->verifier);
  err = nvs_get_blob(h, "auth_salt", c->salt, &sl);
  esp_err_t verifier_err = nvs_get_blob(h, "auth_verifier", c->verifier, &vl);
  nvs_close(h);
  if (err != verifier_err) {
    return ESP_ERR_INVALID_STATE;  // only one of them
  }
  if (err != ESP_OK) {
    return err;
  }
  c->salt_len = sl;
  c->verifier_len = vl;
  return sl >= SALT_MIN && vl > 0 ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

/* Errors as for load_factory() */
static esp_err_t load_user(credentials_t *c) {
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
  if (err != ESP_OK) {
    return err;
  }
  size_t len = sizeof(*c);
  err = nvs_get_blob(h, NVS_LOGIN, c, &len);
  nvs_close(h);
  if (err != ESP_OK) {
    return err;
  }
  return len == sizeof(*c) && c->salt_len >= SALT_MIN &&
                 c->salt_len <= SALT_MAX && c->verifier_len > 0 &&
                 c->verifier_len <= VERIFIER_MAX
             ? ESP_OK
             : ESP_ERR_INVALID_SIZE;
}

/* The password set by the user, else the one from the factory. Read for each
   login, so that it doesn't take RAM all the time. */
static esp_err_t load_credentials(credentials_t *c) {
  esp_err_t err = load_user(c);
  return err == ESP_ERR_NVS_NOT_FOUND ? load_factory(c) : err;
}

/* Back to no password, or to the one from the factory */
static esp_err_t erase_user_password(void) {
  nvs_handle_t h;
  credentials_t *cred = malloc(sizeof(*cred));
  if (!cred) {
    return ESP_ERR_NO_MEM;
  }
  esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
  if (err == ESP_OK) {
    if ((err = nvs_erase_key(h, NVS_LOGIN)) == ESP_OK) {
      err = nvs_commit(h);
    }
    nvs_close(h);
  }
  if (err == ESP_OK) {
    drop_pending();
    drop_sessions(NULL);
    s_user_password = false;
    s_password_set = load_factory(cred) != ESP_ERR_NVS_NOT_FOUND;
  }
  free(cred);
  return err;
}

/* Forget the user's password without a login. The caller restarts, or no session
   is open yet. ESP_ERR_NVS_NOT_FOUND: none was set. */
esp_err_t web_auth_erase_password(void) {
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
  if (err == ESP_OK) {
    err = nvs_erase_key(h, NVS_LOGIN);
    if (err == ESP_OK) {
      nvs_set_u8(h, NVS_WAS_RESET, 1);
      /* The count of power-ons goes last: when the power is lost before the
         password is gone, the next start does it again. When it is lost after
         that, the count stays until the next password is set. */
      nvs_erase_key(h, NVS_STARTS);
      err = nvs_commit(h);
    }
    nvs_close(h);
  }
  ESP_LOGW(TAG, "erase the device password: %s",
           err == ESP_ERR_NVS_NOT_FOUND ? "none set" : esp_err_to_name(err));
  return err;
}

#if CONFIG_SNAPCLIENT_WEB_AUTH_POWER_RESET
#define RESET_STARTS 5
#define SHORT_START_US (10 * 1000000LL)

static esp_timer_handle_t s_start_timer;

static esp_err_t forget_starts(void) {
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
  if (err != ESP_OK) {
    return err;
  }
  err = nvs_erase_key(h, NVS_STARTS);
  if (err == ESP_OK) {
    err = nvs_commit(h);
  }
  nvs_close(h);
  return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}

/* Again until it works: five normal starts must never look like short ones. */
static void forget_starts_later(void) {
  ESP_LOGW(TAG, "can't erase the count of short power-ons yet, trying again");
  esp_timer_start_once(s_start_timer, SHORT_START_US);
}

static void forget_starts_task(void *arg) {
  if (forget_starts() == ESP_OK) {
    esp_timer_delete(s_start_timer);
  } else {
    forget_starts_later();
  }
  vTaskDelete(NULL);
}

static void long_start_cb(void *arg) {
  /* NVS writes need more stack than the timer task has */
  if (xTaskCreate(forget_starts_task, "forget_starts", 3072, NULL, 5, NULL) !=
      pdPASS) {
    forget_starts_later();
  }
}

/* A way back for a forgotten password, or one that a stranger has set: the
   5th power-on in a row erases it, when the board ran for less than 10 s after
   each of the ones before. Nothing in the network can cause a power-on,
   restarts and crashes don't count. */
void web_auth_power_on(void) {
  nvs_handle_t h;
  size_t len = 0;
  uint8_t starts = 0;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
    return;  // never had a password
  }
  /* also a damaged one: this is the way back then */
  bool set = nvs_get_blob(h, NVS_LOGIN, NULL, &len) != ESP_ERR_NVS_NOT_FOUND;
  nvs_get_u8(h, NVS_STARTS, &starts);
  nvs_close(h);
  const bool power_on = esp_reset_reason() == ESP_RST_POWERON;
  if (!set || (!power_on && starts == 0)) {
    return;
  }
  if (power_on) {
    if (++starts >= RESET_STARTS) {
      ESP_LOGW(TAG, "%d short power-ons", RESET_STARTS);
      web_auth_erase_password();
      return;
    }
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
      return;
    }
    nvs_set_u8(h, NVS_STARTS, starts);
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "power-on %d of %d to erase the device password", starts,
             RESET_STARTS);
  }
  const esp_timer_create_args_t args = {.callback = long_start_cb,
                                        .name = "web_auth_start"};
  if (esp_timer_create(&args, &s_start_timer) != ESP_OK ||
      esp_timer_start_once(s_start_timer, SHORT_START_US) != ESP_OK) {
    ESP_LOGW(TAG, "no timer, short power-ons aren't counted");
    forget_starts();
  }
}
#else
void web_auth_power_on(void) {}
#endif

/* Salt and verifier of the setup login: v = 5^x mod N, x = H(salt | H(I ":" p)).
   Not esp_srp_gen_salt_verifier(): it doesn't tell the length of a salt that
   starts with a zero byte. */
static bool setup_credentials(credentials_t *c) {
  static const uint8_t n_3072[] = MBEDTLS_DHM_RFC3526_MODP_3072_P_BIN;
  uint8_t buf[SALT_MIN + PROOF_LEN];
  static const char id[] = SETUP_USER ":" SETUP_PASSWORD;
  memset(c, 0, sizeof(*c));
  c->salt_len = SALT_MIN;
  esp_fill_random(c->salt, SALT_MIN);
  memcpy(buf, c->salt, SALT_MIN);
  mbedtls_mpi n, g, x, v;
  mbedtls_mpi_init(&n);
  mbedtls_mpi_init(&g);
  mbedtls_mpi_init(&x);
  mbedtls_mpi_init(&v);
  bool ok =
      mbedtls_sha512((const uint8_t *)id, sizeof(id) - 1, buf + SALT_MIN, 0) == 0 &&
      mbedtls_sha512(buf, sizeof(buf), buf, 0) == 0 &&
      mbedtls_mpi_read_binary(&n, n_3072, sizeof(n_3072)) == 0 &&
      mbedtls_mpi_lset(&g, 5) == 0 &&
      mbedtls_mpi_read_binary(&x, buf, PROOF_LEN) == 0 &&
      mbedtls_mpi_exp_mod(&v, &g, &x, &n, NULL) == 0;
  c->verifier_len = mbedtls_mpi_size(&v);
  ok = ok && mbedtls_mpi_write_binary(&v, c->verifier, c->verifier_len) == 0;
  mbedtls_mpi_free(&n);
  mbedtls_mpi_free(&g);
  mbedtls_mpi_free(&x);
  mbedtls_mpi_free(&v);
  return ok;
}

/* salt and verifier from a JSON body ({"salt": hex, "verifier": hex}) */
static bool parse_credentials(cJSON *root, credentials_t *c) {
  memset(c, 0, sizeof(*c));
  const char *s = json_str(root, "salt"), *v = json_str(root, "verifier");
  int sl = s ? hex_decode(s, c->salt, SALT_MAX) : -1;
  int vl = v ? hex_decode(v, c->verifier, VERIFIER_MAX) : -1;
  if (sl < SALT_MIN || vl < 1) {
    return false;
  }
  c->salt_len = sl;
  c->verifier_len = vl;
  return true;
}

/* ---- request check ---- */

/* body_sha: only for requests whose body is not read here (mode H), gets the
   signed SHA-256 the body must have. session: gets the request's session (may be
   NULL) */
static esp_err_t check_request(httpd_req_t *req, uint8_t *body_sha, char **body,
                               size_t *len, size_t max_len,
                               session_t **session) {
  const bool header_only = body_sha != NULL;
  if (body) {
    *body = NULL;
    *len = 0;
  }
  const bool claim = strcmp(req->uri, CLAIM_URI) == 0;
  if (!claim && !password_set()) {
    return send_status(req, "403 Forbidden", ERR_NO_PASSWORD,
                       "no device password set");
  }
  char hdr[2 * SID_LEN + 24 + 2 * TAG_LEN + 1 + 2 * SHA_LEN];
  if (httpd_req_get_hdr_value_str(req, "X-Auth", hdr, sizeof(hdr)) != ESP_OK) {
    return refuse_other_sites(req) != ESP_OK
               ? ESP_FAIL
               : send_status(req, "401 Unauthorized", ERR_LOGIN_REQUIRED,
                             "login required");
  }
  /* sid.seq.tag, in mode H sid.seq.tag.sha256 */
  char *p1 = strchr(hdr, '.'), *p2 = p1 ? strchr(p1 + 1, '.') : NULL;
  char *p3 = p2 ? strchr(p2 + 1, '.') : NULL;
  uint8_t sid[SID_LEN], tag[TAG_LEN];
  if (!p2 || (p3 != NULL) != header_only) {
    return send_status(req, "401 Unauthorized", ERR_BAD_AUTH,
                       "bad X-Auth");
  }
  *p1 = *p2 = '\0';
  if (p3) {
    *p3 = '\0';
  }
  char *end;
  uint64_t seq = strtoull(p1 + 1, &end, 10);
  if (hex_decode(hdr, sid, SID_LEN) != SID_LEN || *end || seq == 0 ||
      hex_decode(p2 + 1, tag, TAG_LEN) != TAG_LEN ||
      (p3 && hex_decode(p3 + 1, body_sha, SHA_LEN) != SHA_LEN)) {
    return send_status(req, "401 Unauthorized", ERR_BAD_AUTH,
                       "bad X-Auth");
  }
  session_t *s = find_session(sid);
  if (!s || s->setup != claim) {
    return send_status(req, "401 Unauthorized", ERR_SESSION_EXPIRED,
                       "session expired");
  }
  if (seq <= s->top &&
      (s->top - seq >= 64 || (s->window >> (s->top - seq)) & 1)) {
    return send_status(req, "401 Unauthorized", ERR_REPLAYED,
                       "replayed request");
  }
  if (!header_only && req->content_len > max_len) {
    return send_status(req, "413 Payload Too Large", ERR_BAD_REQUEST,
                       "request body too large");
  }

  char aad[64 + 1 + 2 * SHA_LEN + CONFIG_HTTPD_MAX_URI_LEN];
  int aad_len = snprintf(aad, sizeof(aad), AAD_PREFIX "\n%s\n%s\n%c\n%u%s%s",
                         http_method_str(req->method), req->uri,
                         header_only ? 'H' : 'B', (unsigned)req->content_len,
                         p3 ? "\n" : "", p3 ? p3 + 1 : "");
  if (aad_len < 0 || aad_len >= (int)sizeof(aad)) {
    return send_status(req, "414 URI Too Long", ERR_BAD_REQUEST,
                       "URI too long");
  }
  uint8_t iv[12] = {0};
  for (int i = 0; i < 8; i++) {
    iv[4 + i] = (uint8_t)(seq >> (56 - 8 * i));
  }

  char *ct = NULL, *pt = NULL;
  size_t ct_len = 0;
  if (!header_only) {
    if (read_body(req, max_len, &ct, &ct_len) != ESP_OK) {
      return ESP_FAIL;
    }
    pt = malloc(ct_len + 1);
    if (!pt) {
      free(ct);
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
      return ESP_FAIL;
    }
  }
  mbedtls_gcm_context *gcm = malloc(sizeof(*gcm));
  int err = -1;
  if (gcm) {
    mbedtls_gcm_init(gcm);
    err = mbedtls_gcm_setkey(gcm, MBEDTLS_CIPHER_ID_AES, s->key, KEY_LEN * 8);
    if (err == 0) {
      /* ESP-IDF's GCM refuses NULL buffers even for length 0 */
      static uint8_t empty[4];
      err = mbedtls_gcm_auth_decrypt(
          gcm, ct_len, iv, sizeof(iv), (const uint8_t *)aad, aad_len, tag,
          TAG_LEN, ct ? (const uint8_t *)ct : empty, pt ? (uint8_t *)pt : empty);
    }
    mbedtls_gcm_free(gcm);
    free(gcm);
  }
  free(ct);
  if (err != 0) {
    free(pt);
    ESP_LOGW(TAG, "rejected %s %s: bad tag", http_method_str(req->method),
             req->uri);
    return send_status(req, "401 Unauthorized", ERR_BAD_AUTH,
                       "bad auth tag");
  }

  /* accepted: remember the sequence number */
  if (seq > s->top) {
    uint64_t shift = seq - s->top;
    s->window = (shift >= 64 ? 0 : s->window << shift) | 1;
    s->top = seq;
  } else {
    s->window |= 1ULL << (s->top - seq);
  }
  s->last_us = esp_timer_get_time();
  if (session) {
    *session = s;
  }
  if (pt) {
    pt[ct_len] = '\0';
    if (ct_len == 0) {
      free(pt);
      pt = NULL;
    }
    *body = pt;
    *len = ct_len;
  }
  return ESP_OK;
}

/* While no password is set: every request that isn't from another website.
   Sends the error itself. */
static esp_err_t check_open_request(httpd_req_t *req) {
  char x[2];
  if (httpd_req_get_hdr_value_str(req, "X-Auth", x, sizeof(x)) !=
      ESP_ERR_NOT_FOUND) {
    /* the client has a session from before the password was removed, and may
       have encrypted the body */
    return send_status(req, "403 Forbidden", ERR_NO_PASSWORD,
                       "no device password set");
  }
  return refuse_other_sites(req);
}

esp_err_t web_auth_request(httpd_req_t *req, char **body, size_t *len,
                           size_t max_len) {
  if (!password_set()) {
    *body = NULL;
    *len = 0;
    if (check_open_request(req) != ESP_OK) {
      return ESP_FAIL;
    }
    return read_open_body(req, max_len, body, len);
  }
  return check_request(req, NULL, body, len, max_len, NULL);
}

esp_err_t web_auth_request_header_only(httpd_req_t *req, uint8_t sha256[32],
                                       bool *has_sha256) {
  *has_sha256 = password_set();
  if (!password_set()) {
    return check_open_request(req);
  }
  return check_request(req, sha256, NULL, NULL, 0, NULL);
}

/* ---- handlers ---- */

static esp_err_t auth_state_handler(httpd_req_t *req) {
  cJSON *root = cJSON_CreateObject();
  cJSON_AddBoolToObject(root, "password_set", password_set());
  cJSON_AddBoolToObject(root, "removable", s_user_password);
  cJSON_AddBoolToObject(root, "was_reset", s_was_reset);
  cJSON_AddNumberToObject(root, "reset_button_s", RESET_BUTTON_S);
  cJSON_AddBoolToObject(root, "reset_power", RESET_POWER);
  cJSON_AddStringToObject(root, "user", USER);
  return send_json(req, root);
}

/* May this request set the first password? Sends the error itself. */
static esp_err_t check_claim_allowed(httpd_req_t *req) {
  if (refuse_other_sites(req) != ESP_OK) {
    return ESP_FAIL;
  }
  return password_set() ? send_status(req, "409 Conflict", ERR_PASSWORD_SET,
                                      "a device password is set")
                        : ESP_OK;
}

static esp_err_t claim_handler(httpd_req_t *req) {
  char *body;
  size_t len;
  if (check_claim_allowed(req) != ESP_OK ||
      check_request(req, NULL, &body, &len, AUTH_BODY_MAX, NULL) != ESP_OK) {
    return ESP_FAIL;
  }
  cJSON *root = body ? cJSON_ParseWithLength(body, len) : NULL;
  free(body);
  credentials_t cred;
  bool ok = root && parse_credentials(root, &cred);
  cJSON_Delete(root);
  if (!ok) {
    return send_status(req, "400 Bad Request", ERR_BAD_REQUEST,
                       "bad salt or verifier");
  }
  if (store_credentials(&cred) != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "NVS error");
    return ESP_FAIL;
  }
  drop_sessions(NULL);  // the setup sessions
  ESP_LOGI(TAG, "device password set");
  return send_json(req, cJSON_CreateObject());
}

static esp_err_t start_handler(httpd_req_t *req) {
  int64_t now = esp_timer_get_time();
  if (now < s_blocked_until_us) {
    char retry[24];
    snprintf(retry, sizeof(retry), "%lld",
             (s_blocked_until_us - now) / 1000000 + 1);
    httpd_resp_set_hdr(req, "Retry-After", retry);
    return send_status(req, "429 Too Many Requests", ERR_WAIT,
                       "too many failed logins, wait");
  }
  cJSON *root = read_json(req);
  if (!root) {
    return ESP_FAIL;
  }
  const char *user = json_str(root, "user"), *a_hex = json_str(root, "A");
  uint8_t *A = malloc(VERIFIER_MAX);
  int a_len = (A && a_hex) ? hex_decode(a_hex, A, VERIFIER_MAX) : -1;
  bool setup = user && strcmp(user, SETUP_USER) == 0;
  bool user_ok = setup || (user && strcmp(user, USER) == 0);
  cJSON_Delete(root);
  if (!user_ok || a_len < 1) {
    free(A);
    return send_status(req, "400 Bad Request", ERR_BAD_REQUEST,
                       "bad user or A");
  }
  if (setup) {
    if (check_claim_allowed(req) != ESP_OK) {
      free(A);
      return ESP_FAIL;
    }
  } else if (!password_set()) {
    free(A);
    return send_status(req, "403 Forbidden", ERR_NO_PASSWORD,
                       "no device password set");
  }

  drop_pending();
  credentials_t *cred = malloc(sizeof(*cred));
  if (!cred || !(setup ? setup_credentials(cred)
                       : load_credentials(cred) == ESP_OK)) {
    free(cred);
    free(A);
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        "can't read the password data");
    return ESP_FAIL;
  }
  char *salt_hex = hex_encode(cred->salt, cred->salt_len);
#if CONFIG_SNAPCLIENT_HEAP_DIAG
  int64_t t0 = esp_timer_get_time();
  /* the modular exponentiations need several KB of heap for a moment */
  bool monitoring = heap_caps_monitor_local_minimum_free_size_start() == ESP_OK;
#endif
  esp_srp_handle_t *hd = esp_srp_init(ESP_NG_3072);
  char *B = NULL, *key = NULL;
  int b_len = 0;
  uint16_t key_len = 0;
  esp_err_t err = hd ? ESP_OK : ESP_ERR_NO_MEM;
  if (err == ESP_OK) {
    err = esp_srp_set_salt_verifier(hd, (const char *)cred->salt,
                                    cred->salt_len,
                                    (const char *)cred->verifier,
                                    cred->verifier_len);
  }
  free(cred);  // hd has a copy
  if (err == ESP_OK) {
    err = esp_srp_srv_pubkey_from_salt_verifier(hd, &B, &b_len);
  }
  if (err == ESP_OK) {
    /* also rejects A % N == 0 */
    err = esp_srp_get_session_key(hd, (char *)A, a_len, &key, &key_len);
  }
  free(A);
#if CONFIG_SNAPCLIENT_HEAP_DIAG
  if (monitoring) {
    ESP_LOGI(TAG, "login start: %lld ms, internal free low %u, now %u",
             (esp_timer_get_time() - t0) / 1000,
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    heap_caps_monitor_local_minimum_free_size_stop();
  }
#endif
  if (err != ESP_OK) {
    free(salt_hex);
    esp_srp_free(hd);
    return send_status(req, "400 Bad Request", ERR_BAD_REQUEST,
                       "login start failed");
  }
  s_pending = hd;  // owns B and the key
  s_pending_key = (const uint8_t *)key;
  s_pending_key_len = key_len;
  s_pending_us = esp_timer_get_time();
  s_pending_setup = setup;
  esp_fill_random(s_pending_id, sizeof(s_pending_id));

  root = cJSON_CreateObject();
  char *b_hex = hex_encode((const uint8_t *)B, b_len);
  char *id_hex = hex_encode(s_pending_id, sizeof(s_pending_id));
  if (root && salt_hex && b_hex && id_hex) {
    cJSON_AddStringToObject(root, "login", id_hex);
    cJSON_AddStringToObject(root, "salt", salt_hex);
    cJSON_AddStringToObject(root, "B", b_hex);
  } else {
    cJSON_Delete(root);
    root = NULL;
  }
  free(salt_hex);
  free(b_hex);
  free(id_hex);
  return send_json(req, root);
}

static esp_err_t verify_handler(httpd_req_t *req) {
  cJSON *root = read_json(req);
  if (!root) {
    return ESP_FAIL;
  }
  uint8_t m1[PROOF_LEN];
  const char *m_hex = json_str(root, "M");
  int m_len = m_hex ? hex_decode(m_hex, m1, sizeof(m1)) : -1;
  uint8_t id[LOGIN_ID_LEN];
  const char *id_hex = json_str(root, "login");
  bool id_ok = id_hex && hex_decode(id_hex, id, sizeof(id)) == sizeof(id);
  cJSON_Delete(root);
  if (!id_ok) {
    return send_status(req, "400 Bad Request", ERR_BAD_REQUEST,
                       "bad login id");
  }
  if (s_pending && esp_timer_get_time() - s_pending_us > PENDING_US) {
    drop_pending();
  }
  /* Only one login can be open. When another client started one in between,
     this is no wrong password: the client starts again, and the other login
     goes on. */
  if (!s_pending || memcmp(id, s_pending_id, sizeof(id)) != 0) {
    return send_status(req, "409 Conflict", ERR_LOGIN_REPLACED,
                       "login replaced by another one, start again");
  }
  if (m_len != PROOF_LEN) {
    drop_pending();
    return send_status(req, "400 Bad Request", ERR_BAD_REQUEST,
                       "bad M");
  }
  uint8_t m2[PROOF_LEN];
  const bool setup = s_pending_setup;
  char *user = setup ? SETUP_USER : USER;
  esp_err_t err = esp_srp_exchange_proofs(s_pending, user, strlen(user),
                                          (char *)m1, (char *)m2);
  if (err == ESP_ERR_NO_MEM) {  // says nothing about the password
    drop_pending();
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    return ESP_FAIL;
  }
  if (err != ESP_OK) {
    drop_pending();
    s_failures++;
    uint32_t wait_s = 1u << (s_failures < 4 ? s_failures - 1 : 3);
    s_blocked_until_us = esp_timer_get_time() + (int64_t)wait_s * 1000000;
    ESP_LOGW(TAG, "login failed (%" PRIu32 " in a row), next try in %" PRIu32
             " s", s_failures, wait_s);
    return send_status(req, "401 Unauthorized", ERR_WRONG_PASSWORD,
                       "wrong password");
  }

  session_t *s = new_session();
  esp_fill_random(s->sid, SID_LEN);
  err = hkdf32(s_pending_key, s_pending_key_len, s->sid, SID_LEN, HKDF_INFO,
               s->key) == 0
            ? ESP_OK
            : ESP_FAIL;
  drop_pending();
  if (err != ESP_OK) {
    memset(s, 0, sizeof(*s));
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "key error");
    return ESP_FAIL;
  }
  s->used = true;
  s->setup = setup;
  s->last_us = esp_timer_get_time();
  s_failures = 0;
  ESP_LOGI(TAG, "login ok");

  root = cJSON_CreateObject();
  char *sid_hex = hex_encode(s->sid, SID_LEN);
  char *m2_hex = hex_encode(m2, PROOF_LEN);
  if (root && sid_hex && m2_hex) {
    cJSON_AddStringToObject(root, "sid", sid_hex);
    cJSON_AddStringToObject(root, "M2", m2_hex);
  } else {
    cJSON_Delete(root);
    root = NULL;
  }
  free(sid_hex);
  free(m2_hex);
  return send_json(req, root);
}

static esp_err_t password_handler(httpd_req_t *req) {
  char *body;
  size_t len;
  session_t *own;
  if (check_request(req, NULL, &body, &len, AUTH_BODY_MAX, &own) != ESP_OK) {
    return ESP_FAIL;
  }
  cJSON *root = body ? cJSON_ParseWithLength(body, len) : NULL;
  free(body);
  credentials_t cred;
  bool ok = root && parse_credentials(root, &cred);
  cJSON_Delete(root);
  if (!ok) {
    return send_status(req, "400 Bad Request", ERR_BAD_REQUEST,
                       "bad salt or verifier");
  }
  if (store_credentials(&cred) != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "NVS error");
    return ESP_FAIL;
  }
  /* the other sessions were opened with the old password */
  drop_sessions(own);
  ESP_LOGI(TAG, "device password changed, other sessions closed");
  return send_json(req, cJSON_CreateObject());
}

/* Remove the user's password: then anyone can change settings again, or the
   password from the factory works. */
static esp_err_t remove_handler(httpd_req_t *req) {
  char *body;
  size_t len;
  if (check_request(req, NULL, &body, &len, 0, NULL) != ESP_OK) {
    return ESP_FAIL;
  }
  free(body);
  if (!s_user_password) {
    return send_status(req, "409 Conflict", ERR_FACTORY_PASSWORD,
                       "the password from the factory can't be removed");
  }
  if (erase_user_password() != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "NVS error");
    return ESP_FAIL;
  }
  ESP_LOGI(TAG, "device password removed");
  return send_json(req, cJSON_CreateObject());
}

/* Does nothing: tells a client whether its session is still open before it
   sends a large body, see send_status(). */
static esp_err_t check_handler(httpd_req_t *req) {
  char *body;
  size_t len;
  if (check_request(req, NULL, &body, &len, 0, NULL) != ESP_OK) {
    return ESP_FAIL;
  }
  free(body);
  return send_json(req, cJSON_CreateObject());
}

static esp_err_t logout_handler(httpd_req_t *req) {
  char *body;
  size_t len;
  session_t *own;
  if (check_request(req, NULL, &body, &len, 0, &own) != ESP_OK) {
    return ESP_FAIL;
  }
  free(body);
  memset(own, 0, sizeof(*own));
  return send_json(req, cJSON_CreateObject());
}

esp_err_t web_auth_register(httpd_handle_t server) {
  credentials_t *cred = malloc(sizeof(*cred));
  if (!cred) {
    return ESP_ERR_NO_MEM;
  }
  esp_err_t err = load_user(cred);
  s_user_password = err != ESP_ERR_NVS_NOT_FOUND;
  if (!s_user_password) {
    err = load_factory(cred);
  }
  s_password_set = err != ESP_ERR_NVS_NOT_FOUND;
  if (s_password_set && err != ESP_OK) {
    ESP_LOGE(TAG, "can't read the device password (%s): no changes possible",
             esp_err_to_name(err));
  }
  free(cred);
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
    uint8_t was_reset = 0;
    nvs_get_u8(h, NVS_WAS_RESET, &was_reset);
    s_was_reset = was_reset && !s_user_password;
    nvs_close(h);
  }
  ESP_LOGI(TAG, "%s", password_set() ? "device password set"
                                     : "no device password: anyone in the "
                                       "network can change settings");
  static const httpd_uri_t uris[WEB_AUTH_URI_HANDLERS] = {
      {.uri = "/api/auth", .method = HTTP_GET, .handler = auth_state_handler},
      {.uri = CLAIM_URI, .method = HTTP_POST, .handler = claim_handler},
      {.uri = "/api/auth/start", .method = HTTP_POST, .handler = start_handler},
      {.uri = "/api/auth/verify",
       .method = HTTP_POST,
       .handler = verify_handler},
      {.uri = "/api/auth/password",
       .method = HTTP_POST,
       .handler = password_handler},
      {.uri = "/api/auth/remove",
       .method = HTTP_POST,
       .handler = remove_handler},
      {.uri = "/api/auth/check", .method = HTTP_POST, .handler = check_handler},
      {.uri = "/api/auth/logout",
       .method = HTTP_POST,
       .handler = logout_handler},
  };
  for (int i = 0; i < WEB_AUTH_URI_HANDLERS; i++) {
    esp_err_t err = httpd_register_uri_handler(server, &uris[i]);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "register %s: %s", uris[i].uri, esp_err_to_name(err));
      return err;
    }
  }
  return ESP_OK;
}

#endif  // CONFIG_SNAPCLIENT_WEB_AUTH
