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

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

/* httpd serves all clients from one task: a client that doesn't send its body
 * in this time must not block the others */
#define BODY_TIMEOUT_MS 10000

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

#if !CONFIG_SNAPCLIENT_WEB_AUTH

esp_err_t web_auth_register(httpd_handle_t server) {
  (void)server;
  return ESP_OK;
}

esp_err_t web_auth_request(httpd_req_t *req, char **body, size_t *len,
                           size_t max_len) {
  return read_body(req, max_len, body, len);
}

esp_err_t web_auth_request_header_only(httpd_req_t *req, uint8_t sha256[32],
                                       bool *has_sha256) {
  (void)req;
  (void)sha256;
  *has_sha256 = false;
  return ESP_OK;
}

#else  // CONFIG_SNAPCLIENT_WEB_AUTH

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_srp.h"
#include "esp_timer.h"
#include "mbedtls/gcm.h"
#include "mbedtls/md.h"
#include "nvs.h"

static const char *TAG = "WEB_AUTH";

#define USER "admin"
#define SETUP_USER "setup"  // sets the first password, see s_setup_verifier
#define CLAIM_URI "/api/auth/claim"
#define NVS_NS "webauth"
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
#define CLAIM_US \
  ((int64_t)CONFIG_SNAPCLIENT_WEB_AUTH_CLAIM_MINUTES * 60 * 1000000)
#define PENDING_US (30 * 1000000LL)
#define AUTH_BODY_MAX 1024  // JSON with a verifier: ~850 B
#define DRAIN_MAX 8192  // largest settings body; a firmware image is not read
#define AAD_PREFIX "snapclient-auth-v1"
#define HKDF_INFO "snapclient web auth v1"
#define LOGIN_ID_LEN 8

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
#define ERR_CLAIM_CLOSED "claim_closed"
#define ERR_CROSS_SITE "cross_site"
#define ERR_BAD_REQUEST "bad_request"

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

/* The first password is set in a session of its own, so that a listener can't
 * read the verifier (and try passwords against it). There is no secret to log in
 * with yet: user and password are both "setup". SRP with a public password still
 * gives a key that only the two ends know, like Diffie-Hellman. It doesn't prove
 * who the other end is.
 * Made with tools/web_auth.py: make_verifier('setup', b'snapclient-setup', 'setup') */
static const char s_setup_salt[] = "snapclient-setup";  // 16 bytes without the NUL
static const uint8_t s_setup_verifier[] = {
    0xf0, 0xb7, 0x59, 0xc8, 0xb0, 0xa9, 0x2a, 0x2f, 0x34, 0x57, 0xab, 0x1b,
    0xcd, 0x19, 0x81, 0xba, 0x02, 0xcc, 0xb0, 0xe3, 0x10, 0x23, 0x2c, 0x9a,
    0x98, 0x52, 0x68, 0x1e, 0x36, 0x41, 0x96, 0x16, 0x38, 0x15, 0xf2, 0x15,
    0xf8, 0x78, 0xa7, 0x94, 0x7c, 0xce, 0x72, 0x52, 0x9d, 0x65, 0x9f, 0x70,
    0x9b, 0xb2, 0x7c, 0x96, 0x95, 0x9f, 0x68, 0x2c, 0x93, 0xc1, 0x1e, 0xcb,
    0x14, 0x78, 0x74, 0xb4, 0x3c, 0xb4, 0xc0, 0xa3, 0x2d, 0x88, 0x9a, 0x45,
    0xd9, 0x18, 0x92, 0xf6, 0x48, 0x38, 0xb4, 0x2d, 0x4a, 0xbc, 0x84, 0x6f,
    0x5d, 0xe1, 0x55, 0x2c, 0x08, 0xc1, 0xd2, 0x21, 0x17, 0xd2, 0x68, 0x32,
    0x88, 0x73, 0xea, 0xcb, 0x8d, 0xbf, 0xd8, 0x49, 0xe0, 0xf2, 0x58, 0xc0,
    0x04, 0x0e, 0x29, 0x81, 0xc5, 0x3c, 0xb4, 0x1d, 0x9b, 0x0e, 0xd0, 0x2f,
    0xa0, 0x81, 0x48, 0x5b, 0x64, 0x6e, 0xb1, 0xe7, 0x1f, 0xb8, 0x01, 0x65,
    0xbe, 0xd9, 0x34, 0x01, 0xa9, 0xab, 0xab, 0x3b, 0x29, 0xa4, 0x0e, 0x45,
    0xdc, 0x21, 0x63, 0xc8, 0xee, 0x39, 0xff, 0x8d, 0x32, 0x7e, 0xae, 0x65,
    0xfb, 0x39, 0x9a, 0x50, 0xa4, 0xa2, 0xb0, 0x09, 0xa9, 0x9d, 0x32, 0x4a,
    0xb5, 0xe7, 0xf9, 0x20, 0x4b, 0xe3, 0x3d, 0xe6, 0xdc, 0x33, 0x0a, 0x87,
    0x39, 0xec, 0x33, 0x81, 0x39, 0x0e, 0x3d, 0x55, 0x57, 0x93, 0x8f, 0x9a,
    0x3f, 0x18, 0x66, 0x8f, 0xa6, 0x40, 0x81, 0xcd, 0x09, 0xd4, 0x45, 0x08,
    0x0f, 0xa7, 0xfb, 0x04, 0xe1, 0x93, 0xdb, 0xd2, 0xda, 0x1a, 0xdc, 0x1f,
    0x8b, 0x2f, 0xf6, 0x61, 0xdb, 0xfc, 0x46, 0xa9, 0x83, 0x68, 0xd6, 0x7b,
    0x54, 0x0d, 0x50, 0x4e, 0x3b, 0x01, 0x13, 0x89, 0x09, 0x40, 0x8a, 0xd0,
    0xd7, 0x70, 0x40, 0xe7, 0xbc, 0xfd, 0x59, 0x53, 0xd2, 0x95, 0x34, 0x34,
    0x1d, 0x95, 0x01, 0xa3, 0xd2, 0x0d, 0x24, 0xa4, 0xcf, 0xbf, 0xcc, 0x6f,
    0xdd, 0xd8, 0x2e, 0xc5, 0x95, 0xdd, 0xbf, 0x0a, 0x42, 0x52, 0xe5, 0xac,
    0x7a, 0xf3, 0xf6, 0xa7, 0xbf, 0x69, 0x43, 0x0a, 0x96, 0xd6, 0xb7, 0x7e,
    0xdc, 0xcc, 0x8f, 0xf9, 0xdd, 0x5e, 0xed, 0xa9, 0xb0, 0x75, 0xc8, 0x52,
    0x34, 0x2a, 0xde, 0x15, 0xb7, 0x01, 0x88, 0x62, 0x43, 0x4c, 0xbf, 0x15,
    0x7b, 0x2e, 0x68, 0xce, 0x65, 0x27, 0xc1, 0xe3, 0x85, 0xb0, 0x84, 0x12,
    0x68, 0x3d, 0xa5, 0x01, 0xe3, 0x22, 0x92, 0x07, 0x68, 0x05, 0xcd, 0xfb,
    0x2e, 0x6b, 0x98, 0xa9, 0x6f, 0x68, 0x8a, 0xda, 0x14, 0xe8, 0xed, 0x1c,
    0x69, 0x3e, 0xd0, 0xdd, 0x7d, 0xd8, 0xe4, 0x77, 0x61, 0x23, 0x55, 0xa7,
    0x3d, 0xba, 0x2b, 0xb2, 0xdc, 0xdb, 0xcd, 0xb1, 0xe9, 0x79, 0x7f, 0xac,
    0x44, 0x97, 0x4b, 0xa4, 0x9d, 0x94, 0x93, 0x42, 0x4c, 0x8c, 0xce, 0xde,
};

/* All handlers run in the single httpd task, so no locking. */
static bool s_password_set;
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

static bool claim_open(void) {
  return !password_set() && esp_timer_get_time() < CLAIM_US;
}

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
  if ((err = nvs_set_blob(h, "login", c, sizeof(*c))) == ESP_OK) {
    err = nvs_commit(h);
  }
  nvs_close(h);
  if (err == ESP_OK) {
    drop_pending();  // started with the old password
    s_password_set = true;
  }
  return err;
}

static bool load_factory(credentials_t *c) {
  nvs_handle_t h;
  if (nvs_open(NVS_FACTORY_NS, NVS_READONLY, &h) != ESP_OK) {
    return false;
  }
  size_t sl = sizeof(c->salt), vl = sizeof(c->verifier);
  bool ok = nvs_get_blob(h, "auth_salt", c->salt, &sl) == ESP_OK &&
            nvs_get_blob(h, "auth_verifier", c->verifier, &vl) == ESP_OK &&
            sl >= SALT_MIN && vl > 0;
  nvs_close(h);
  c->salt_len = sl;
  c->verifier_len = vl;
  return ok;
}

/* The password set by the user, else the one from the factory (on the
   label; a factory reset erases only the user's). Read for each login, so that
   it doesn't take RAM all the time. */
static bool load_credentials(credentials_t *c) {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
    size_t len = sizeof(*c);
    bool ok = nvs_get_blob(h, "login", c, &len) == ESP_OK &&
              len == sizeof(*c) && c->salt_len >= SALT_MIN &&
              c->salt_len <= SALT_MAX && c->verifier_len > 0 &&
              c->verifier_len <= VERIFIER_MAX;
    nvs_close(h);
    if (ok) {
      return true;
    }
  }
  return load_factory(c);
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

/* The claim must come from a page of this device: no cross-site request
   (Origin host = Host) and no DNS rebinding (Host is an IP address or a
   .local name). */
static bool same_device_origin(httpd_req_t *req) {
  char host[96], origin[128];
  if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) {
    return false;
  }
  char *colon = strchr(host, ':');
  size_t host_len = colon ? (size_t)(colon - host) : strlen(host);
  bool ip = host_len > 0 && strspn(host, "0123456789.") == host_len;
  bool local = host_len > 6 && strncmp(host + host_len - 6, ".local", 6) == 0;
  if (!ip && !local) {
    return false;
  }
  if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) ==
      ESP_OK) {
    const char *o = strstr(origin, "://");
    o = o ? o + 3 : origin;
    if (strcmp(o, host) != 0) {
      return false;
    }
  }
  return true;
}

/* ---- request check ---- */

/* body_sha: only for requests whose body is not read here (mode H), gets the
   signed SHA-256 the body must have */
static esp_err_t check_request(httpd_req_t *req, uint8_t *body_sha, char **body,
                               size_t *len, size_t max_len) {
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
    return send_status(req, "401 Unauthorized", ERR_LOGIN_REQUIRED,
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

esp_err_t web_auth_request(httpd_req_t *req, char **body, size_t *len,
                           size_t max_len) {
  return check_request(req, NULL, body, len, max_len);
}

esp_err_t web_auth_request_header_only(httpd_req_t *req, uint8_t sha256[32],
                                       bool *has_sha256) {
  *has_sha256 = true;
  return check_request(req, sha256, NULL, NULL, 0);
}

/* ---- handlers ---- */

static esp_err_t auth_state_handler(httpd_req_t *req) {
  cJSON *root = cJSON_CreateObject();
  int64_t left = (CLAIM_US - esp_timer_get_time()) / 1000000;
  cJSON_AddBoolToObject(root, "password_set", password_set());
  cJSON_AddBoolToObject(root, "claim_open", claim_open());
  cJSON_AddNumberToObject(root, "claim_left_s",
                          claim_open() && left > 0 ? (double)left : 0);
  cJSON_AddStringToObject(root, "user", USER);
  return send_json(req, root);
}

/* May this request set the first password? Sends the error itself. */
static esp_err_t check_claim_allowed(httpd_req_t *req) {
  if (password_set()) {
    return send_status(req, "409 Conflict", ERR_PASSWORD_SET,
                       "a device password is set");
  }
  if (!claim_open()) {
    return send_status(req, "403 Forbidden", ERR_CLAIM_CLOSED,
                       "restart the device, then set the password within "
                       "the first minutes");
  }
  if (!same_device_origin(req)) {
    ESP_LOGW(TAG, "claim refused: request not from this device's page");
    return send_status(req, "403 Forbidden", ERR_CROSS_SITE,
                       "cross-site request refused");
  }
  return ESP_OK;
}

static esp_err_t claim_handler(httpd_req_t *req) {
  char *body;
  size_t len;
  if (check_claim_allowed(req) != ESP_OK ||
      check_request(req, NULL, &body, &len, AUTH_BODY_MAX) != ESP_OK) {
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
  credentials_t *cred = setup ? NULL : malloc(sizeof(*cred));
  if (!setup && (!cred || !load_credentials(cred))) {
    free(cred);
    free(A);
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        "can't read the password data");
    return ESP_FAIL;
  }
  const char *salt = setup ? s_setup_salt : (const char *)cred->salt;
  size_t salt_len = setup ? sizeof(s_setup_salt) - 1 : cred->salt_len;
  const char *verifier =
      setup ? (const char *)s_setup_verifier : (const char *)cred->verifier;
  size_t verifier_len =
      setup ? sizeof(s_setup_verifier) : cred->verifier_len;
  char *salt_hex = hex_encode((const uint8_t *)salt, salt_len);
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
    err = esp_srp_set_salt_verifier(hd, salt, salt_len, verifier, verifier_len);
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
  char *user = s_pending_setup ? SETUP_USER : USER;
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
    uint32_t wait_s = 1u << (s_failures < 7 ? s_failures - 1 : 6);
    s_blocked_until_us = esp_timer_get_time() + (int64_t)wait_s * 1000000;
    ESP_LOGW(TAG, "login failed (%" PRIu32 " in a row), next try in %" PRIu32
             " s", s_failures, wait_s);
    return send_status(req, "401 Unauthorized", ERR_WRONG_PASSWORD,
                       "wrong password");
  }

  const bool setup = s_pending_setup;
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
  if (check_request(req, NULL, &body, &len, AUTH_BODY_MAX) != ESP_OK) {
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
  char hdr[2 * SID_LEN + 1];
  uint8_t sid[SID_LEN];
  httpd_req_get_hdr_value_str(req, "X-Auth", hdr, sizeof(hdr));
  session_t *keep =
      hex_decode(hdr, sid, SID_LEN) == SID_LEN ? find_session(sid) : NULL;
  drop_sessions(keep);
  ESP_LOGI(TAG, "device password changed, other sessions closed");
  return send_json(req, cJSON_CreateObject());
}

/* Does nothing: tells a client whether its session is still open before it
   sends a large body, see send_status(). */
static esp_err_t check_handler(httpd_req_t *req) {
  char *body;
  size_t len;
  if (check_request(req, NULL, &body, &len, 0) != ESP_OK) {
    return ESP_FAIL;
  }
  free(body);
  return send_json(req, cJSON_CreateObject());
}

static esp_err_t logout_handler(httpd_req_t *req) {
  char *body;
  size_t len;
  if (check_request(req, NULL, &body, &len, 0) != ESP_OK) {
    return ESP_FAIL;
  }
  free(body);
  char hdr[2 * SID_LEN + 1];
  uint8_t sid[SID_LEN];
  httpd_req_get_hdr_value_str(req, "X-Auth", hdr, sizeof(hdr));
  session_t *s = hex_decode(hdr, sid, SID_LEN) == SID_LEN ? find_session(sid)
                                                         : NULL;
  if (s) {
    memset(s, 0, sizeof(*s));
  }
  return send_json(req, cJSON_CreateObject());
}

esp_err_t web_auth_register(httpd_handle_t server) {
  credentials_t *cred = malloc(sizeof(*cred));
  if (!cred) {
    return ESP_ERR_NO_MEM;
  }
  s_password_set = load_credentials(cred);
  free(cred);
  ESP_LOGI(TAG, "%s", password_set() ? "device password set"
                                     : "no device password yet");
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
