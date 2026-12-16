/*
 * Snapserver JSON-RPC client, see snapserver_rpc.h.
 *
 * Compiles on the PC as well (no ESP_PLATFORM), for the tests in
 * test/snapserver_rpc/ against a real snapserver.
 */

#include "snapserver_rpc.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "sdkconfig.h"
#define now_ms() (esp_timer_get_time() / 1000)
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifndef CONFIG_SNAPSERVER_RPC_PORT
#define CONFIG_SNAPSERVER_RPC_PORT 1705
#endif
#ifndef CONFIG_SNAPSERVER_RPC_TIMEOUT_MS
#define CONFIG_SNAPSERVER_RPC_TIMEOUT_MS 2000
#endif
#define ESP_LOGW(tag, fmt, ...) \
  fprintf(stderr, "W %s: " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGD(tag, fmt, ...)
static long long now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
#endif

static const char *TAG = "SRPC";

#define TIMEOUT_MS CONFIG_SNAPSERVER_RPC_TIMEOUT_MS
// nesting levels the scanner tracks. Server.GetStatus needs 8
// (result.server.groups[].clients[].host.ip), deeper messages fail.
#define DEPTH 10
#define MAX_STARS 4
// one buffer per call: the request is written through it, then the
// response read into it. Small on purpose: it is on the caller's stack, and
// a bigger one only saves recv() calls.
#define IO_BUF 128

static void copy_str(char *dst, size_t len, const char *src) {
  size_t n = 0;
  while (n + 1 < len && src[n] != '\0') {
    dst[n] = src[n];
    n++;
  }
  dst[n] = '\0';
}

static volatile uint32_t serverIp;
static volatile uint16_t serverPort;
static char clientId[24];

#if defined(ESP_PLATFORM) && CONFIG_SNAPSERVER_RPC_SELFTEST
void srpc_selftest_start(void);  // srpc_selftest.c
#endif

void srpc_set_server(uint32_t ip, uint16_t port) {
  serverPort = port;
  serverIp = ip;
#if defined(ESP_PLATFORM) && CONFIG_SNAPSERVER_RPC_SELFTEST
  if (ip != 0) {
    srpc_selftest_start();
  }
#endif
}

uint32_t srpc_server_ip(void) { return serverIp; }

void srpc_set_client_id(const char *id) {
  copy_str(clientId, sizeof(clientId), id ? id : "");
}

const char *srpc_client_id(void) { return clientId; }

// --- scanner -----------------------------------------------------------------

// member of the root object being read
enum { P_NONE, P_ID, P_METHOD, P_RESULT, P_PARAMS, P_ERROR };

struct srpc_scan {
  // JSON structure
  uint8_t depth;
  uint8_t plen;      // levels in the current value's path, for srpc_path_is()
  char type[DEPTH];  // '{' or '['
  uint32_t key[DEPTH];    // objects: hash of the current member's key
  uint16_t index[DEPTH];  // arrays: current element
  uint16_t expectKey;     // bit per level: the next string is a key
  bool inStr, esc, strIsKey, truncated;
  uint8_t uni;  // \u escape: hex digits still to come
  uint16_t uniVal;
  uint16_t highSurrogate;  // first half of a \u pair, 0: none
  uint32_t hash;           // of the key being read
  char str[SRPC_VALUE_MAX];
  uint8_t strLen;
  char lit[24];
  uint8_t litLen;
  int32_t star[MAX_STARS];
  bool overflow;
  // the message
  uint8_t part;
  bool hasId, done;
  long id;
  char method[32];
  srpc_error_t *error;  // the caller's, or a dummy
  bool isError;
  // what to report
  bool listen;  // notifications, else the response to wantId
  long wantId;
  srpc_value_cb_t cb;
  void *ctx;
};

// FNV-1a
#define HASH_INIT 2166136261u
static inline uint32_t hash_step(uint32_t h, char c) {
  return (h ^ (uint8_t)c) * 16777619u;
}

static uint32_t hash_n(const char *s, size_t n) {
  uint32_t h = HASH_INIT;
  while (n--) {
    h = hash_step(h, *s++);
  }
  return h;
}

#define H(lit) hash_n(lit, sizeof(lit) - 1)

bool srpc_path_is(const srpc_scan_t *cs, const char *path) {
  srpc_scan_t *s = (srpc_scan_t *)cs;  // keeps the matched indices
  int lvl = 1;  // level 0 is the root, its member is "result" / "params"
  int stars = 0;

  for (int i = 0; i < MAX_STARS; i++) {
    s->star[i] = -1;
  }
  while (*path != '\0') {
    const char *end = strchr(path, '.');
    size_t n = end ? (size_t)(end - path) : strlen(path);
    if (lvl >= s->plen) {
      return false;
    }
    if (s->type[lvl] == '[') {
      if (n == 1 && path[0] == '*') {
        if (stars < MAX_STARS) {
          s->star[stars++] = s->index[lvl];
        }
      } else if (n == 0 || !isdigit((unsigned char)path[0]) ||
                 strtol(path, NULL, 10) != s->index[lvl]) {
        return false;
      }
    } else if (hash_n(path, n) != s->key[lvl]) {
      return false;
    }
    lvl++;
    path += n;
    if (*path == '.') {
      path++;
    }
  }
  return lvl == s->plen;
}

int srpc_index(const srpc_scan_t *s, int n) {
  return (n >= 0 && n < MAX_STARS) ? s->star[n] : -1;
}

const char *srpc_method(const srpc_scan_t *s) { return s->method; }

bool srpc_truncated(const srpc_scan_t *s) { return s->truncated; }

static bool reporting(const srpc_scan_t *s) {
  if (s->cb == NULL || s->depth == 0) {
    return false;
  }
  if (s->listen) {
    return s->part == P_PARAMS && s->method[0] != '\0';
  }
  return s->part == P_RESULT && s->hasId && s->id == s->wantId;
}

static void report(srpc_scan_t *s, srpc_kind_t kind, const char *v, int plen) {
  // plen 0 is the root object itself
  if (plen >= 1 && reporting(s)) {
    s->plen = (uint8_t)plen;
    s->cb(s, kind, v, s->ctx);
  }
}

// a string, number, bool or null in the container at the top level
static void scalar(srpc_scan_t *s, srpc_kind_t kind, const char *v) {
  int top = s->depth - 1;
  if (top == 0) {
    if (s->part == P_ID && kind == SRPC_NUMBER) {
      s->hasId = true;
      s->id = strtol(v, NULL, 10);
    } else if (s->part == P_METHOD && kind == SRPC_STRING) {
      copy_str(s->method, sizeof(s->method), v);
    }
  } else if (top == 1 && s->part == P_ERROR) {
    if (s->key[1] == H("code") && kind == SRPC_NUMBER) {
      s->error->code = (int)strtol(v, NULL, 10);
    } else if (s->key[1] == H("message") && kind == SRPC_STRING) {
      copy_str(s->error->message, sizeof(s->error->message), v);
    }
  }
  report(s, kind, v, s->depth);
}

/*
 * Makes a value safe to log and to embed (after escaping) in JSON: control
 * characters (C0, DEL and C1, which include terminal escapes) and bytes that
 * aren't valid UTF-8 (stray continuation bytes, overlong forms, encoded
 * surrogates, above U+10FFFF) become '?'. Never grows the value. If cut, an
 * incomplete sequence at the end is dropped instead. Returns the new length.
 */
static int clean_value(char *v, int n, bool cut) {
  uint8_t *p = (uint8_t *)v;
  int i = 0;
  while (i < n) {
    uint8_t b = p[i];
    if (b < 0x80) {
      if (b < 0x20 || b == 0x7F) {
        p[i] = '?';
      }
      i++;
      continue;
    }
    int need = b >= 0xC2 && b <= 0xDF   ? 1
               : b >= 0xE0 && b <= 0xEF ? 2
               : b >= 0xF0 && b <= 0xF4 ? 3
                                        : 0;
    uint32_t cp = b & (0x3F >> need);
    int k = 1;
    while (k <= need && i + k < n && (p[i + k] & 0xC0) == 0x80) {
      cp = (cp << 6) | (p[i + k] & 0x3F);
      k++;
    }
    if (need > 0 && k <= need && i + k == n && cut) {
      return i;  // the value was cut inside this character
    }
    static const uint32_t minCp[4] = {0, 0x80, 0x800, 0x10000};
    if (need == 0 || k <= need || cp < minCp[need] || cp > 0x10FFFF ||
        (cp >= 0xD800 && cp <= 0xDFFF) || (cp >= 0x80 && cp <= 0x9F)) {
      p[i] = '?';  // its continuation bytes follow as strays
      i++;
      continue;
    }
    i += need + 1;
  }
  return n;
}

static void lit_done(srpc_scan_t *s) {
  if (s->litLen == 0) {
    return;
  }
  s->lit[clean_value(s->lit, s->litLen, false)] = '\0';
  s->litLen = 0;
  srpc_kind_t kind = SRPC_NUMBER;
  if (strcmp(s->lit, "true") == 0 || strcmp(s->lit, "false") == 0) {
    kind = SRPC_BOOL;
  } else if (strcmp(s->lit, "null") == 0) {
    kind = SRPC_NULL;
  }
  s->truncated = false;
  scalar(s, kind, s->lit);
}

static void message_start(srpc_scan_t *s) {
  s->part = P_NONE;
  s->hasId = false;
  s->isError = false;
  s->method[0] = '\0';
  memset(s->error, 0, sizeof(*s->error));
}

static void message_end(srpc_scan_t *s) {
  // an error without an id (e.g. a parse error) is ours as well: only one
  // request is sent per connection
  if (!s->listen &&
      ((s->hasId && s->id == s->wantId) || (s->isError && !s->hasId))) {
    s->done = true;
  }
}

static void push(srpc_scan_t *s, char c) {
  if (s->depth >= DEPTH) {
    s->overflow = true;
    return;
  }
  int lvl = s->depth++;
  if (lvl == 0) {
    message_start(s);
  } else if (lvl == 1 && s->part == P_ERROR) {
    s->isError = true;
  }
  s->type[lvl] = c;
  s->key[lvl] = 0;
  s->index[lvl] = 0;
  if (c == '{') {
    s->expectKey |= (uint16_t)(1u << lvl);
  } else {
    s->expectKey &= (uint16_t) ~(1u << lvl);
  }
  report(s, c == '{' ? SRPC_OBJECT_START : SRPC_ARRAY_START, NULL, lvl);
}

static void pop(srpc_scan_t *s) {
  if (s->depth == 0) {
    return;
  }
  int lvl = s->depth - 1;
  report(s, s->type[lvl] == '{' ? SRPC_OBJECT_END : SRPC_ARRAY_END, NULL, lvl);
  s->depth--;
  if (s->depth == 0) {
    message_end(s);
  }
}

// a character of a string, after unescaping
static void str_put(srpc_scan_t *s, char c) {
  if (s->strIsKey) {
    s->hash = hash_step(s->hash, c);
  } else if (s->strLen < SRPC_VALUE_MAX - 1) {
    s->str[s->strLen++] = c;
  } else {
    s->truncated = true;
  }
}

static void str_put_utf8(srpc_scan_t *s, uint32_t cp) {
  if (cp < 0x80) {
    str_put(s, (char)cp);
  } else if (cp < 0x800) {
    str_put(s, (char)(0xC0 | (cp >> 6)));
    str_put(s, (char)(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    str_put(s, (char)(0xE0 | (cp >> 12)));
    str_put(s, (char)(0x80 | ((cp >> 6) & 0x3F)));
    str_put(s, (char)(0x80 | (cp & 0x3F)));
  } else {
    str_put(s, (char)(0xF0 | (cp >> 18)));
    str_put(s, (char)(0x80 | ((cp >> 12) & 0x3F)));
    str_put(s, (char)(0x80 | ((cp >> 6) & 0x3F)));
    str_put(s, (char)(0x80 | (cp & 0x3F)));
  }
}

#define REPLACEMENT_CHAR 0xFFFD

// a first surrogate half not followed by its second half
static void flush_surrogate(srpc_scan_t *s) {
  if (s->highSurrogate != 0) {
    s->highSurrogate = 0;
    str_put_utf8(s, REPLACEMENT_CHAR);
  }
}

// a \u escape. Characters above U+FFFF come as two (a surrogate pair);
// a half without its partner becomes U+FFFD, so values stay valid UTF-8.
static void str_put_escape(srpc_scan_t *s, uint16_t cp) {
  if (cp >= 0xDC00 && cp <= 0xDFFF && s->highSurrogate != 0) {
    uint32_t full =
        0x10000 + (((uint32_t)s->highSurrogate - 0xD800) << 10) + (cp - 0xDC00);
    s->highSurrogate = 0;
    str_put_utf8(s, full);
    return;
  }
  flush_surrogate(s);
  if (cp >= 0xD800 && cp <= 0xDBFF) {
    s->highSurrogate = cp;
  } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
    str_put_utf8(s, REPLACEMENT_CHAR);
  } else {
    str_put_utf8(s, cp);
  }
}

static void str_end(srpc_scan_t *s) {
  int top = s->depth - 1;
  flush_surrogate(s);
  s->inStr = false;
  if (s->strIsKey) {
    s->key[top] = s->hash;
    s->expectKey &= (uint16_t) ~(1u << top);
    if (top == 0) {
      uint32_t h = s->hash;
      s->part = h == H("id")       ? P_ID
                : h == H("method") ? P_METHOD
                : h == H("result") ? P_RESULT
                : h == H("params") ? P_PARAMS
                : h == H("error")  ? P_ERROR
                                   : P_NONE;
    }
  } else {
    s->str[clean_value(s->str, s->strLen, s->truncated)] = '\0';
    scalar(s, SRPC_STRING, s->str);
  }
}

static void scan_init(srpc_scan_t *s, bool listen, long wantId,
                      srpc_value_cb_t cb, void *ctx, srpc_error_t *err) {
  memset(s, 0, sizeof(*s));
  s->error = err;
  s->listen = listen;
  s->wantId = wantId;
  s->cb = cb;
  s->ctx = ctx;
}

static int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return 0;
}

// feeds received bytes; stops after the awaited response
static void scan_feed(srpc_scan_t *s, const char *buf, int len) {
  for (int i = 0; i < len && !s->done && !s->overflow; i++) {
    char c = buf[i];
    if (s->inStr) {
      if (s->uni > 0) {
        s->uniVal = (uint16_t)((s->uniVal << 4) | hex_val(c));
        if (--s->uni == 0) {
          str_put_escape(s, s->uniVal);
        }
      } else if (s->esc) {
        s->esc = false;
        if (c != 'u') {
          flush_surrogate(s);
        }
        switch (c) {
          case 'n':
            str_put(s, '\n');
            break;
          case 't':
            str_put(s, '\t');
            break;
          case 'r':
            str_put(s, '\r');
            break;
          case 'b':
            str_put(s, '\b');
            break;
          case 'f':
            str_put(s, '\f');
            break;
          case 'u':
            s->uni = 4;
            s->uniVal = 0;
            break;
          default:
            str_put(s, c);  // " \ /
        }
      } else if (c == '\\') {
        s->esc = true;
      } else if (c == '"') {
        str_end(s);
      } else {
        flush_surrogate(s);
        str_put(s, c);
      }
      continue;
    }
    switch (c) {
      case '"': {
        int top = s->depth - 1;
        lit_done(s);
        s->inStr = true;
        s->strLen = 0;
        s->truncated = false;
        s->highSurrogate = 0;
        s->hash = HASH_INIT;
        s->strIsKey =
            top >= 0 && s->type[top] == '{' && (s->expectKey & (1u << top));
        break;
      }
      case '{':
      case '[':
        lit_done(s);
        push(s, c);
        break;
      case '}':
      case ']':
        lit_done(s);
        pop(s);
        break;
      case ',': {
        lit_done(s);
        int top = s->depth - 1;
        if (top >= 0) {
          if (s->type[top] == '{') {
            s->expectKey |= (uint16_t)(1u << top);
          } else if (s->index[top] < UINT16_MAX) {
            s->index[top]++;  // stays at the last value past 65535
          }
        }
        break;
      }
      case ':':
      case ' ':
      case '\r':
      case '\n':
      case '\t':
        lit_done(s);
        break;
      default:
        if (s->litLen < sizeof(s->lit) - 1) {
          s->lit[s->litLen++] = c;
        }
    }
  }
}

// --- connection --------------------------------------------------------------

static void set_nonblocking(int s, bool on) {
  int flags = fcntl(s, F_GETFL, 0);
  fcntl(s, F_SETFL, on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
}

static void set_timeouts(int s, int ms) {
  struct timeval tv = {.tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000};
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

// blocking socket connected to the server, or -1
static int server_open(void) {
  uint32_t ip = serverIp;
  uint16_t port = serverPort ? serverPort : CONFIG_SNAPSERVER_RPC_PORT;
  if (ip == 0) {
    return -1;
  }
  int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s < 0) {
    return -1;
  }
  set_nonblocking(s, true);
  struct sockaddr_in to = {0};
  to.sin_family = AF_INET;
  to.sin_port = htons(port);
  to.sin_addr.s_addr = ip;
  if (connect(s, (struct sockaddr *)&to, sizeof(to)) != 0) {
    if (errno != EINPROGRESS) {
      close(s);
      return -1;
    }
    fd_set wr;
    FD_ZERO(&wr);
    FD_SET(s, &wr);
    struct timeval tv = {.tv_sec = TIMEOUT_MS / 1000,
                         .tv_usec = (TIMEOUT_MS % 1000) * 1000};
    int err = 0;
    socklen_t len = sizeof(err);
    if (select(s + 1, NULL, &wr, NULL, &tv) <= 0 ||
        getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
      close(s);
      return -1;
    }
  }
  set_nonblocking(s, false);
  set_timeouts(s, TIMEOUT_MS);
  return s;
}

static void server_close(int s) {
  shutdown(s, SHUT_RDWR);
  close(s);
}

// --- request writer ----------------------------------------------------------

typedef struct {
  int sock;
  char *buf;
  int len;
  bool failed;
} writer_t;

static void w_flush(writer_t *w) {
  int off = 0;
  while (off < w->len && !w->failed) {
    int n = send(w->sock, w->buf + off, w->len - off, 0);
    if (n <= 0) {
      w->failed = true;
    }
    off += n;
  }
  w->len = 0;
}

static void w_put(writer_t *w, const char *p, size_t n) {
  while (n > 0) {
    if (w->len == IO_BUF) {
      w_flush(w);
    }
    size_t k = IO_BUF - w->len;
    if (k > n) {
      k = n;
    }
    memcpy(w->buf + w->len, p, k);
    w->len += (int)k;
    p += k;
    n -= k;
  }
}

static void w_raw(writer_t *w, const char *s) { w_put(w, s, strlen(s)); }

// one character of a JSON string, escaped; returns its length (1, 2 or 6)
static int json_esc(char c, char e[6]) {
  static const char hex[] = "0123456789abcdef";
  uint8_t u = (uint8_t)c;
  if (u == '"' || u == '\\') {
    e[0] = '\\';
    e[1] = c;
    return 2;
  }
  if (u < 0x20 || u == 0x7F) {
    memcpy(e, "\\u00", 4);
    e[4] = hex[u >> 4];
    e[5] = hex[u & 0xF];
    return 6;
  }
  e[0] = c;
  return 1;
}

size_t srpc_json_escape(char *dst, size_t len, const char *src) {
  size_t need = 0;
  bool fits = true;
  for (; *src; src++) {
    char e[6];
    int n = json_esc(*src, e);
    if (fits && need + n < len) {
      memcpy(dst + need, e, n);
    } else {
      fits = false;  // never write half an escape
    }
    need += n;
  }
  if (len > 0) {
    dst[fits ? need : 0] = '\0';
  }
  return need;
}

static void w_str(writer_t *w, const char *s) {
  if (s == NULL) {
    w_raw(w, "null");
    return;
  }
  w_put(w, "\"", 1);
  for (; *s; s++) {
    char e[6];
    w_put(w, e, json_esc(*s, e));
  }
  w_put(w, "\"", 1);
}

// params format, see srpc_call(); false on an unknown conversion
static bool w_format(writer_t *w, const char *f, va_list ap) {
  char num[32];
  for (; *f; f++) {
    if (*f != '%') {
      w_put(w, f, 1);
      continue;
    }
    switch (*++f) {
      case 's':
        w_str(w, va_arg(ap, const char *));
        break;
      case 'r':
        w_raw(w, va_arg(ap, const char *));
        break;
      case 'd':
        snprintf(num, sizeof(num), "%d", va_arg(ap, int));
        w_raw(w, num);
        break;
      case 'u':
        snprintf(num, sizeof(num), "%u", va_arg(ap, unsigned));
        w_raw(w, num);
        break;
      case 'l':
        if (*++f != 'd') {
          return false;
        }
        snprintf(num, sizeof(num), "%ld", va_arg(ap, long));
        w_raw(w, num);
        break;
      case 'b':
        w_raw(w, va_arg(ap, int) ? "true" : "false");
        break;
      case 'g':
        snprintf(num, sizeof(num), "%.17g", va_arg(ap, double));
        w_raw(w, num);
        break;
      case 'A': {
        const char *const *items = va_arg(ap, const char *const *);
        int count = va_arg(ap, int);
        w_put(w, "[", 1);
        for (int i = 0; i < count; i++) {
          if (i > 0) {
            w_put(w, ",", 1);
          }
          w_str(w, items[i]);
        }
        w_put(w, "]", 1);
        break;
      }
      case '%':
        w_put(w, "%", 1);
        break;
      default:
        return false;
    }
  }
  return true;
}

// --- calls -------------------------------------------------------------------

static volatile long lastId;

// reads into buf until the scanner is done; false on timeout or close
// One call takes at most TIMEOUT_MS to connect plus TIMEOUT_MS for the
// response, however the server sends it (a byte at a time, notifications
// without end, never the response).
static esp_err_t read_response(int sock, srpc_scan_t *s, char *buf) {
  long long deadline = now_ms() + TIMEOUT_MS;
  while (!s->done) {
    long long left = deadline - now_ms();
    if (left <= 0) {
      return ESP_ERR_TIMEOUT;
    }
    set_timeouts(sock, (int)left);
    int n = recv(sock, buf, IO_BUF, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      return ESP_ERR_TIMEOUT;
    }
    if (n <= 0) {
      return ESP_FAIL;
    }
    scan_feed(s, buf, n);
    if (s->overflow) {
      ESP_LOGW(TAG, "response nested too deep");
      return ESP_ERR_INVALID_SIZE;
    }
  }
  return ESP_OK;
}

static esp_err_t vcall(const char *method, srpc_value_cb_t cb, void *ctx,
                       srpc_error_t *err, const char *params, va_list ap) {
  char buf[IO_BUF];
  srpc_scan_t scan;
  char head[24];  // a long, 64 bit on the PC
  srpc_error_t dummy;

  if (err == NULL) {
    err = &dummy;
  }
  memset(err, 0, sizeof(*err));
  if (serverIp == 0) {
    return ESP_ERR_INVALID_STATE;
  }
  int sock = server_open();
  if (sock < 0) {
    ESP_LOGW(TAG, "%s: no connection", method);
    return ESP_FAIL;
  }

  long id = ++lastId;
  writer_t w = {.sock = sock, .buf = buf};
  snprintf(head, sizeof(head), "%ld", id);
  w_raw(&w, "{\"id\":");
  w_raw(&w, head);
  w_raw(&w, ",");
  w_raw(&w, "\"jsonrpc\":\"2.0\",\"method\":");
  w_str(&w, method);
  bool formatOk = true;
  if (params != NULL) {
    w_raw(&w, ",\"params\":");
    formatOk = w_format(&w, params, ap);
  }
  w_raw(&w, "}\n");
  if (!formatOk) {
    server_close(sock);
    return ESP_ERR_INVALID_ARG;
  }
  w_flush(&w);
  if (w.failed) {
    server_close(sock);
    return ESP_FAIL;
  }

  scan_init(&scan, false, id, cb, ctx, err);
  esp_err_t ret = read_response(sock, &scan, buf);
  server_close(sock);
  if (ret != ESP_OK) {
    ESP_LOGW(TAG, "%s: %s", method,
             ret == ESP_ERR_TIMEOUT ? "timeout" : "no response");
    return ret;
  }
  if (scan.isError) {
    ESP_LOGW(TAG, "%s: error %d %s", method, err->code, err->message);
    return ESP_ERR_INVALID_RESPONSE;
  }
  return ESP_OK;
}

esp_err_t srpc_call(const char *method, srpc_value_cb_t cb, void *ctx,
                    srpc_error_t *err, const char *params, ...) {
  va_list ap;
  va_start(ap, params);
  esp_err_t ret = vcall(method, cb, ctx, err, params, ap);
  va_end(ap);
  return ret;
}

// --- Client ------------------------------------------------------------------

esp_err_t srpc_client_get_status(const char *id, srpc_value_cb_t cb, void *ctx,
                                 srpc_error_t *err) {
  return srpc_call("Client.GetStatus", cb, ctx, err, "{\"id\":%s}", id);
}

esp_err_t srpc_client_set_volume(const char *id, int percent, bool muted,
                                 srpc_error_t *err) {
  return srpc_call("Client.SetVolume", NULL, NULL, err,
                   "{\"id\":%s,\"volume\":{\"muted\":%b,\"percent\":%d}}", id,
                   muted, percent);
}

esp_err_t srpc_client_set_latency(const char *id, int latencyMs,
                                  srpc_error_t *err) {
  return srpc_call("Client.SetLatency", NULL, NULL, err,
                   "{\"id\":%s,\"latency\":%d}", id, latencyMs);
}

esp_err_t srpc_client_set_name(const char *id, const char *name,
                               srpc_error_t *err) {
  return srpc_call("Client.SetName", NULL, NULL, err, "{\"id\":%s,\"name\":%s}",
                   id, name);
}

// --- Group -------------------------------------------------------------------

esp_err_t srpc_group_get_status(const char *id, srpc_value_cb_t cb, void *ctx,
                                srpc_error_t *err) {
  return srpc_call("Group.GetStatus", cb, ctx, err, "{\"id\":%s}", id);
}

esp_err_t srpc_group_set_mute(const char *id, bool mute, srpc_error_t *err) {
  return srpc_call("Group.SetMute", NULL, NULL, err, "{\"id\":%s,\"mute\":%b}",
                   id, mute);
}

esp_err_t srpc_group_set_stream(const char *id, const char *streamId,
                                srpc_error_t *err) {
  return srpc_call("Group.SetStream", NULL, NULL, err,
                   "{\"id\":%s,\"stream_id\":%s}", id, streamId);
}

esp_err_t srpc_group_set_clients(const char *id, const char *const *clientIds,
                                 int count, srpc_error_t *err) {
  return srpc_call("Group.SetClients", NULL, NULL, err,
                   "{\"clients\":%A,\"id\":%s}", clientIds, count, id);
}

esp_err_t srpc_group_set_name(const char *id, const char *name,
                              srpc_error_t *err) {
  return srpc_call("Group.SetName", NULL, NULL, err, "{\"id\":%s,\"name\":%s}",
                   id, name);
}

// --- Server ------------------------------------------------------------------

typedef struct {
  int *major, *minor, *patch;
} version_t;

static void version_cb(const srpc_scan_t *s, srpc_kind_t kind, const char *v,
                       void *ctx) {
  version_t *o = ctx;
  if (kind != SRPC_NUMBER) {
    return;
  }
  int n = (int)strtol(v, NULL, 10);
  if (srpc_path_is(s, "major") && o->major) {
    *o->major = n;
  } else if (srpc_path_is(s, "minor") && o->minor) {
    *o->minor = n;
  } else if (srpc_path_is(s, "patch") && o->patch) {
    *o->patch = n;
  }
}

esp_err_t srpc_server_get_rpc_version(int *major, int *minor, int *patch,
                                      srpc_error_t *err) {
  version_t o = {major, minor, patch};
  return srpc_call("Server.GetRPCVersion", version_cb, &o, err, NULL);
}

esp_err_t srpc_server_get_status(srpc_value_cb_t cb, void *ctx,
                                 srpc_error_t *err) {
  return srpc_call("Server.GetStatus", cb, ctx, err, NULL);
}

esp_err_t srpc_server_delete_client(const char *id, srpc_error_t *err) {
  return srpc_call("Server.DeleteClient", NULL, NULL, err, "{\"id\":%s}", id);
}

// --- Stream ------------------------------------------------------------------

esp_err_t srpc_stream_control(const char *id, const char *command,
                              srpc_error_t *err) {
  return srpc_call("Stream.Control", NULL, NULL, err,
                   "{\"command\":%s,\"id\":%s,\"params\":{}}", command, id);
}

esp_err_t srpc_stream_seek(const char *id, double offsetS, srpc_error_t *err) {
  return srpc_call("Stream.Control", NULL, NULL, err,
                   "{\"command\":\"seek\",\"id\":%s,"
                   "\"params\":{\"offset\":%g}}",
                   id, offsetS);
}

esp_err_t srpc_stream_set_position(const char *id, double positionS,
                                   srpc_error_t *err) {
  return srpc_call("Stream.Control", NULL, NULL, err,
                   "{\"command\":\"setPosition\",\"id\":%s,"
                   "\"params\":{\"position\":%g}}",
                   id, positionS);
}

#define SET_PROPERTY_FMT(v) "{\"id\":%s,\"property\":%s,\"value\":" v "}"

esp_err_t srpc_stream_set_property_bool(const char *id, const char *property,
                                        bool value, srpc_error_t *err) {
  return srpc_call("Stream.SetProperty", NULL, NULL, err,
                   SET_PROPERTY_FMT("%b"), id, property, value);
}

esp_err_t srpc_stream_set_property_int(const char *id, const char *property,
                                       int value, srpc_error_t *err) {
  return srpc_call("Stream.SetProperty", NULL, NULL, err,
                   SET_PROPERTY_FMT("%d"), id, property, value);
}

esp_err_t srpc_stream_set_property_double(const char *id, const char *property,
                                          double value, srpc_error_t *err) {
  return srpc_call("Stream.SetProperty", NULL, NULL, err,
                   SET_PROPERTY_FMT("%g"), id, property, value);
}

esp_err_t srpc_stream_set_property_string(const char *id, const char *property,
                                          const char *value,
                                          srpc_error_t *err) {
  return srpc_call("Stream.SetProperty", NULL, NULL, err,
                   SET_PROPERTY_FMT("%s"), id, property, value);
}

typedef struct {
  char *out;
  size_t len;
} stream_id_t;

static void stream_id_cb(const srpc_scan_t *s, srpc_kind_t kind, const char *v,
                         void *ctx) {
  stream_id_t *o = ctx;
  // the API doc says stream_id, snapserver 0.31 answers id
  if (kind == SRPC_STRING && o->out != NULL &&
      (srpc_path_is(s, "id") || srpc_path_is(s, "stream_id"))) {
    copy_str(o->out, o->len, v);
  }
}

esp_err_t srpc_stream_add(const char *uri, char *streamId, size_t len,
                          srpc_error_t *err) {
  stream_id_t o = {streamId, len};
  if (streamId != NULL && len > 0) {
    streamId[0] = '\0';
  }
  return srpc_call("Stream.AddStream", stream_id_cb, &o, err,
                   "{\"streamUri\":%s}", uri);
}

esp_err_t srpc_stream_remove(const char *id, srpc_error_t *err) {
  return srpc_call("Stream.RemoveStream", NULL, NULL, err, "{\"id\":%s}", id);
}

// --- this client -------------------------------------------------------------

typedef struct {
  srpc_self_t *out;
  srpc_self_t cur;  // group and client being read
  bool isSelf;      // the client being read is this one
  bool inGroup;     // this client is in the group being read
  bool found;
} self_t;

static void self_cb(const srpc_scan_t *s, srpc_kind_t kind, const char *v,
                    void *ctx) {
  self_t *o = ctx;
  srpc_self_t *c = &o->cur;

  // keys come sorted: a group's clients before its id and stream, a
  // client's config before its id. Keep everything until the object ends.
  if (kind == SRPC_OBJECT_START) {
    if (srpc_path_is(s, "server.groups.*")) {
      memset(c, 0, sizeof(*c));
      o->inGroup = false;
    } else if (srpc_path_is(s, "server.groups.*.clients.*")) {
      o->isSelf = false;
    }
    return;
  }
  if (kind == SRPC_OBJECT_END) {
    if (srpc_path_is(s, "server.groups.*.clients.*") && o->isSelf) {
      o->inGroup = true;
      o->out->volume = c->volume;
      o->out->muted = c->muted;
      o->out->latency = c->latency;
      copy_str(o->out->name, sizeof(o->out->name), c->name);
    } else if (srpc_path_is(s, "server.groups.*") && o->inGroup) {
      o->found = true;
      copy_str(o->out->groupId, sizeof(o->out->groupId), c->groupId);
      copy_str(o->out->streamId, sizeof(o->out->streamId), c->streamId);
      o->out->groupMuted = c->groupMuted;
    }
    return;
  }

  if (srpc_path_is(s, "server.groups.*.clients.*.id")) {
    o->isSelf = strcasecmp(v, clientId) == 0;
  } else if (srpc_path_is(s,
                          "server.groups.*.clients.*.config.volume.percent")) {
    c->volume = (int)strtol(v, NULL, 10);
  } else if (srpc_path_is(s, "server.groups.*.clients.*.config.volume.muted")) {
    c->muted = strcmp(v, "true") == 0;
  } else if (srpc_path_is(s, "server.groups.*.clients.*.config.latency")) {
    c->latency = (int)strtol(v, NULL, 10);
  } else if (srpc_path_is(s, "server.groups.*.clients.*.config.name")) {
    copy_str(c->name, sizeof(c->name), v);
  } else if (srpc_path_is(s, "server.groups.*.id")) {
    copy_str(c->groupId, sizeof(c->groupId), v);
  } else if (srpc_path_is(s, "server.groups.*.stream_id")) {
    copy_str(c->streamId, sizeof(c->streamId), v);
  } else if (srpc_path_is(s, "server.groups.*.muted")) {
    c->groupMuted = strcmp(v, "true") == 0;
  }
}

esp_err_t srpc_self(srpc_self_t *self, srpc_error_t *err) {
  self_t o = {.out = self};
  memset(self, 0, sizeof(*self));
  if (clientId[0] == '\0') {
    return ESP_ERR_INVALID_STATE;
  }
  esp_err_t ret = srpc_server_get_status(self_cb, &o, err);
  if (ret == ESP_OK && !o.found) {
    ret = ESP_ERR_NOT_FOUND;
  }
  return ret;
}

esp_err_t srpc_self_stream_control(const char *command, srpc_error_t *err) {
  srpc_self_t self;
  esp_err_t ret = srpc_self(&self, err);
  if (ret == ESP_OK) {
    ret = srpc_stream_control(self.streamId, command, err);
  }
  return ret;
}

// --- notifications -----------------------------------------------------------

esp_err_t srpc_listen(srpc_value_cb_t cb, void *ctx,
                      bool (*keepGoing)(void *ctx)) {
  char buf[IO_BUF];
  srpc_scan_t scan;
  srpc_error_t dummy;

  if (serverIp == 0) {
    return ESP_ERR_INVALID_STATE;
  }
  int sock = server_open();
  if (sock < 0) {
    return ESP_FAIL;
  }
  scan_init(&scan, true, 0, cb, ctx, &dummy);
  esp_err_t ret = ESP_OK;
  while (keepGoing == NULL || keepGoing(ctx)) {
    int n = recv(sock, buf, IO_BUF, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      continue;  // quiet: ask keepGoing again
    }
    if (n <= 0) {
      ret = ESP_FAIL;
      break;
    }
    scan_feed(&scan, buf, n);
    if (scan.overflow) {
      ret = ESP_ERR_INVALID_SIZE;
      break;
    }
  }
  server_close(sock);
  return ret;
}
