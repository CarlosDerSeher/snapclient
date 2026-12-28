/*
 * components/web_auth/web_auth.c as a program on the PC, with ESP-IDF's own SRP
 * code and small stand-ins (stubs/) for the HTTP server, NVS and the timer.
 * test_web_auth.py builds and drives it.
 *
 *   host_board NVS_DIR
 *
 * Prints "PORT n" and serves on 127.0.0.1:n. NVS blobs are files
 * NVS_DIR/namespace.key. "advance SECONDS" on stdin moves the clock,
 * "button" does what the button for a forgotten password does before the restart.
 * $RESET is the reset reason: "power" (default) or "restart".
 * Files that make calls fail while they exist: NVS_DIR/fail.read (opening NVS to
 * read), fail.erase (nvs_erase_key), fail.task (xTaskCreate), fail.timer.
 * POST /post is a change that needs the login; it answers with the plain body.
 */
#include <arpa/inet.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "web_auth.h"

/* ---- timer, random numbers ---- */

static int64_t s_advance_us;

static int64_t now_us(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

int64_t esp_timer_get_time(void) {
  static int64_t start;
  if (!start) {
    start = now_us();
  }
  return now_us() - start + s_advance_us;
}

static bool in_nvs(const char *ns, const char *key);

/* one one-shot timer is enough here; tasks run at once in their creator */
static struct esp_timer {
  esp_timer_create_args_t args;
  int64_t due;
} s_timer;

esp_err_t esp_timer_create(const esp_timer_create_args_t *args,
                           esp_timer_handle_t *t) {
  s_timer.args = *args;
  *t = &s_timer;
  return ESP_OK;
}

esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t us) {
  if (in_nvs("fail", "timer")) {
    return ESP_FAIL;
  }
  t->due = esp_timer_get_time() + us;
  return ESP_OK;
}

esp_err_t esp_timer_delete(esp_timer_handle_t t) {
  t->due = 0;
  return ESP_OK;
}

static void run_timer(void) {
  if (s_timer.due && esp_timer_get_time() >= s_timer.due) {
    s_timer.due = 0;
    s_timer.args.callback(s_timer.args.arg);
  }
}

int xTaskCreate(void (*fn)(void *), const char *name, uint32_t stack, void *arg,
                int prio, void *handle) {
  if (in_nvs("fail", "task")) {
    return 0;
  }
  fn(arg);
  return pdPASS;
}

void vTaskDelete(void *task) { (void)task; }

esp_reset_reason_t esp_reset_reason(void) {
  const char *r = getenv("RESET");
  return r && strcmp(r, "restart") == 0 ? ESP_RST_SW : ESP_RST_POWERON;
}

TickType_t xTaskGetTickCount(void) { return (TickType_t)(now_us() / 1000); }

void esp_fill_random(void *buf, size_t len) {
  if (getrandom(buf, len, 0) != (ssize_t)len) {
    abort();
  }
}

const char *esp_err_to_name(esp_err_t err) { return err ? "error" : "ESP_OK"; }

/* ---- NVS ---- */

static const char *s_nvs_dir;
static char s_nvs_ns[16];  // one namespace open at a time is enough here

static bool in_nvs(const char *ns, const char *key) {
  char path[512];
  snprintf(path, sizeof(path), "%s/%s.%s", s_nvs_dir, ns, key);
  FILE *f = fopen(path, "rb");
  if (f) {
    fclose(f);
  }
  return f != NULL;
}

esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *h) {
  if (mode == NVS_READONLY) {
    if (in_nvs("fail", "read")) {
      return ESP_ERR_NO_MEM;
    }
    if (!in_nvs(ns, "login") && !in_nvs(ns, "starts") &&
        !in_nvs(ns, "was_reset") && !in_nvs(ns, "auth_salt") &&
        !in_nvs(ns, "auth_verifier")) {
      return ESP_ERR_NVS_NOT_FOUND;  // no such namespace
    }
  }
  snprintf(s_nvs_ns, sizeof(s_nvs_ns), "%s", ns);
  *h = 1;
  return ESP_OK;
}

static FILE *blob(const char *key, const char *mode) {
  char path[512];
  snprintf(path, sizeof(path), "%s/%s.%s", s_nvs_dir, s_nvs_ns, key);
  return fopen(path, mode);
}

esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out,
                       size_t *len) {
  (void)h;
  FILE *f = blob(key, "rb");
  if (!f) {
    return ESP_ERR_NVS_NOT_FOUND;
  }
  if (out) {
    *len = fread(out, 1, *len, f);
  } else {
    fseek(f, 0, SEEK_END);
    *len = ftell(f);
  }
  fclose(f);
  return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *in,
                       size_t len) {
  (void)h;
  FILE *f = blob(key, "wb");
  if (!f) {
    return ESP_FAIL;
  }
  bool ok = fwrite(in, 1, len, f) == len;
  return fclose(f) == 0 && ok ? ESP_OK : ESP_FAIL;
}

esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *out) {
  size_t len = 1;
  return nvs_get_blob(h, key, out, &len);
}

esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t value) {
  return nvs_set_blob(h, key, &value, 1);
}

esp_err_t nvs_erase_key(nvs_handle_t h, const char *key) {
  char path[512];
  (void)h;
  if (in_nvs("fail", "erase")) {
    return ESP_FAIL;
  }
  snprintf(path, sizeof(path), "%s/%s.%s", s_nvs_dir, s_nvs_ns, key);
  return remove(path) == 0 ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}

esp_err_t nvs_commit(nvs_handle_t h) {
  (void)h;
  return ESP_OK;
}

void nvs_close(nvs_handle_t h) { (void)h; }

/* ---- HTTP server: one request per connection ---- */

typedef struct {
  int fd;
  char head[4096];  // request line and headers, lines end with NUL
  char *head_end;
  const char *rest;  // body bytes that came with the headers
  size_t rest_len, body_left;
  char status[64], type[64], hdrs[256];
} conn_t;

static httpd_uri_t s_uris[16];
static int s_uri_count;

esp_err_t httpd_register_uri_handler(httpd_handle_t h, const httpd_uri_t *u) {
  (void)h;
  if (s_uri_count == 16) {
    return ESP_FAIL;
  }
  s_uris[s_uri_count++] = *u;
  return ESP_OK;
}

const char *http_method_str(int method) {
  return method == HTTP_GET ? "GET" : method == HTTP_POST ? "POST" : "DELETE";
}

int httpd_req_recv(httpd_req_t *r, char *buf, size_t len) {
  conn_t *c = r->aux;
  if (len > c->body_left) {
    len = c->body_left;
  }
  if (len == 0) {
    return 0;
  }
  ssize_t n;
  if (c->rest_len) {
    n = len < c->rest_len ? len : c->rest_len;
    memcpy(buf, c->rest, n);
    c->rest += n;
    c->rest_len -= n;
  } else {
    n = recv(c->fd, buf, len, 0);
  }
  if (n > 0) {
    c->body_left -= n;
  }
  return (int)n;
}

/* As in ESP-IDF: a value that doesn't fit is cut and the call fails. */
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *r, const char *field,
                                      char *val, size_t val_size) {
  conn_t *c = r->aux;
  size_t n = strlen(field);
  for (char *l = c->head; l < c->head_end; l += strlen(l) + 1) {
    if (strncasecmp(l, field, n) == 0 && l[n] == ':') {
      const char *v = l + n + 1 + strspn(l + n + 1, " ");
      int full = snprintf(val, val_size, "%s", v);
      return (size_t)full < val_size ? ESP_OK : ESP_ERR_HTTPD_RESULT_TRUNC;
    }
  }
  return ESP_ERR_NOT_FOUND;
}

esp_err_t httpd_resp_set_status(httpd_req_t *r, const char *status) {
  conn_t *c = r->aux;
  snprintf(c->status, sizeof(c->status), "%s", status);
  return ESP_OK;
}

esp_err_t httpd_resp_set_type(httpd_req_t *r, const char *type) {
  conn_t *c = r->aux;
  snprintf(c->type, sizeof(c->type), "%s", type);
  return ESP_OK;
}

esp_err_t httpd_resp_set_hdr(httpd_req_t *r, const char *field,
                             const char *value) {
  conn_t *c = r->aux;
  size_t n = strlen(c->hdrs);
  snprintf(c->hdrs + n, sizeof(c->hdrs) - n, "%s: %s\r\n", field, value);
  return ESP_OK;
}

esp_err_t httpd_resp_sendstr(httpd_req_t *r, const char *str) {
  conn_t *c = r->aux;
  dprintf(c->fd,
          "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n%s"
          "Connection: close\r\n\r\n%s",
          c->status, c->type, strlen(str), c->hdrs, str);
  return ESP_OK;
}

esp_err_t httpd_resp_send_err(httpd_req_t *r, httpd_err_code_t err,
                              const char *msg) {
  char status[64];
  snprintf(status, sizeof(status), "%d Internal Server Error", (int)err);
  httpd_resp_set_status(r, status);
  return httpd_resp_sendstr(r, msg);
}

static void serve(int fd) {
  conn_t *c = calloc(1, sizeof(*c));
  httpd_req_t r = {.aux = c};
  size_t got = 0;
  char *end = NULL;
  c->fd = fd;
  while (!end && got < sizeof(c->head) - 1) {
    ssize_t n = recv(fd, c->head + got, sizeof(c->head) - 1 - got, 0);
    if (n <= 0) {
      goto done;
    }
    got += n;
    end = strstr(c->head, "\r\n\r\n");
  }
  if (!end) {
    goto done;
  }
  c->rest = end + 4;
  c->rest_len = c->head + got - c->rest;
  c->head_end = end;
  for (char *p = c->head; p < end + 2; p++) {
    if (*p == '\r') {
      *p = ' ';  // a space at the end of each line, cut below
    } else if (*p == '\n') {
      *p = '\0';
      p[-1] = '\0';
    }
  }
  *end = '\0';
  strcpy(c->status, "200 OK");
  strcpy(c->type, "text/html");
  char method[8], num[16];
  if (sscanf(c->head, "%7s %512s", method, r.uri) != 2) {
    goto done;
  }
  r.method = strcmp(method, "GET") == 0    ? HTTP_GET
             : strcmp(method, "POST") == 0 ? HTTP_POST
                                           : HTTP_DELETE;
  if (httpd_req_get_hdr_value_str(&r, "Content-Length", num, sizeof(num)) ==
      ESP_OK) {
    r.content_len = c->body_left = strtoul(num, NULL, 10);
  }
  size_t path = strcspn(r.uri, "?");
  for (int i = 0; i < s_uri_count; i++) {
    if (s_uris[i].method == r.method && strlen(s_uris[i].uri) == path &&
        strncmp(s_uris[i].uri, r.uri, path) == 0) {
      s_uris[i].handler(&r);
      goto done;
    }
  }
  httpd_resp_set_status(&r, "404 Not Found");
  httpd_resp_sendstr(&r, "not found");
done:
  free(c);
  close(fd);
}

static esp_err_t post_handler(httpd_req_t *req) {
  char *body;
  size_t len;
  if (web_auth_request(req, &body, &len, 1024) != ESP_OK) {
    return ESP_FAIL;
  }
  httpd_resp_sendstr(req, body ? body : "");
  free(body);
  return ESP_OK;
}

/* needs no body, like most addresses of the board */
static esp_err_t restart_handler(httpd_req_t *req) {
  char *body;
  size_t len;
  if (web_auth_request(req, &body, &len, 0) != ESP_OK) {
    return ESP_FAIL;
  }
  httpd_resp_sendstr(req, body || len ? "unexpected body" : "restart");
  free(body);
  return ESP_OK;
}

int main(int argc, char **argv) {
  if (argc != 2) {
    fprintf(stderr, "usage: %s NVS_DIR\n", argv[0]);
    return 2;
  }
  s_nvs_dir = argv[1];
  setvbuf(stdout, NULL, _IOLBF, 0);
  esp_timer_get_time();
  web_auth_power_on();

  int srv = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a = {.sin_family = AF_INET,
                          .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t alen = sizeof(a);
  if (bind(srv, (struct sockaddr *)&a, sizeof(a)) || listen(srv, 16) ||
      getsockname(srv, (struct sockaddr *)&a, &alen)) {
    perror("listen");
    return 1;
  }
  const httpd_uri_t post = {
      .uri = "/post", .method = HTTP_POST, .handler = post_handler};
  const httpd_uri_t restart = {
      .uri = "/restart", .method = HTTP_POST, .handler = restart_handler};
  if (web_auth_register(NULL) != ESP_OK ||
      httpd_register_uri_handler(NULL, &post) != ESP_OK ||
      httpd_register_uri_handler(NULL, &restart) != ESP_OK) {
    return 1;
  }
  printf("PORT %d\n", ntohs(a.sin_port));

  for (;;) {
    struct pollfd p[2] = {{.fd = 0, .events = POLLIN},
                          {.fd = srv, .events = POLLIN}};
    poll(p, 2, -1);
    if (p[0].revents) {
      char line[64];
      ssize_t n = read(0, line, sizeof(line) - 1);
      if (n <= 0) {
        return 0;  // the test is over
      }
      line[n] = '\0';
      long s;
      if (sscanf(line, "advance %ld", &s) == 1) {
        s_advance_us += s * 1000000LL;
        run_timer();
        printf("ADVANCED\n");
      }
#if CONFIG_SNAPCLIENT_WEB_AUTH
      if (strncmp(line, "button", 6) == 0) {
        printf("BUTTON %d\n", web_auth_erase_password() == ESP_OK);
      }
#endif
    }
    if (p[1].revents) {
      serve(accept(srv, NULL, NULL));
    }
  }
}
