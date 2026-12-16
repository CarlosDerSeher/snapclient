/*
 * The client against a hostile or broken server: a fake server on localhost
 * that never answers, drips, floods, hangs up, sends garbage or oversized
 * data. Checks the return code and that no call takes longer than the
 * timeout allows (connect + response, each CONFIG_SNAPSERVER_RPC_TIMEOUT_MS).
 *
 *   gcc -O1 -g -fsanitize=address,undefined
 * -DCONFIG_SNAPSERVER_RPC_TIMEOUT_MS=500 \
 *       -Icomponents/snapserver_rpc/include
 * components/snapserver_rpc/snapserver_rpc.c \
 *       test/snapserver_rpc/hostile_test.c -lpthread -o /tmp/hostile_test
 *   /tmp/hostile_test
 *
 * Exit code: number of failed checks.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "snapserver_rpc.h"

#ifndef CONFIG_SNAPSERVER_RPC_TIMEOUT_MS
#define CONFIG_SNAPSERVER_RPC_TIMEOUT_MS 2000
#endif
#define T CONFIG_SNAPSERVER_RPC_TIMEOUT_MS
#define SLACK_MS 150

static int failed;

static long long ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void check(bool ok, const char *what, esp_err_t ret, long long took) {
  printf("%s %-46s ret 0x%03x, %lld ms\n", ok ? "ok  " : "FAIL", what, ret,
         took);
  if (!ok) failed++;
}

// --- fake server -------------------------------------------------------------

typedef void (*behaviour_t)(int c);

static int listenSock;
static uint16_t port;
static behaviour_t behaviour;
static volatile bool serverStop;
static volatile bool serverBusy;  // a behaviour is still running

static void send_str(int c, const char *s) {
  send(c, s, strlen(s), MSG_NOSIGNAL);
}

// reads the request line; returns its id
static long read_request(int c) {
  char b[512];
  struct timeval tv = {.tv_sec = 1};
  setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  int n = recv(c, b, sizeof(b) - 1, 0);
  if (n <= 0) return -1;
  b[n] = '\0';
  const char *p = strstr(b, "\"id\":");
  return p ? strtol(p + 5, NULL, 10) : -1;
}

static void send_head(int c, long id, const char *rest) {
  char h[64];
  snprintf(h, sizeof(h), "{\"id\":%ld,\"jsonrpc\":\"2.0\",", id);
  send_str(c, h);
  send_str(c, rest);
}

static void *server_thread(void *arg) {
  while (!serverStop) {
    int c = accept(listenSock, NULL, NULL);
    if (c < 0) continue;
    serverBusy = true;
    if (behaviour) behaviour(c);
    close(c);
    serverBusy = false;
  }
  return NULL;
}

static void server_start(void) {
  listenSock = socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  setsockopt(listenSock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in a = {.sin_family = AF_INET,
                          .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  bind(listenSock, (struct sockaddr *)&a, sizeof(a));
  socklen_t len = sizeof(a);
  getsockname(listenSock, (struct sockaddr *)&a, &len);
  port = ntohs(a.sin_port);
  listen(listenSock, 4);
  pthread_t t;
  pthread_create(&t, NULL, server_thread, NULL);
  pthread_detach(t);
}

// --- behaviours --------------------------------------------------------------

static void b_silent(int c) {
  read_request(c);
  usleep((T + 1000) * 1000);
}

static void b_drip(int c) {  // a valid but endless value, 1 byte per 20 ms
  send_head(c, read_request(c), "\"result\":\"");
  for (int i = 0; i < (T + 1000) / 20; i++) {
    if (send(c, "x", 1, MSG_NOSIGNAL) != 1) return;
    usleep(20000);
  }
}

static void b_flood(int c) {  // notifications only, as fast as possible
  read_request(c);
  long long end = ms() + T + 1000;
  while (ms() < end) {
    if (send(c,
             "{\"jsonrpc\":\"2.0\",\"method\":\"Client.OnVolumeChanged\","
             "\"params\":{\"id\":\"x\",\"volume\":{\"muted\":false,"
             "\"percent\":1}}}\n",
             108, MSG_NOSIGNAL) < 0)
      return;
  }
}

static void b_hangup(int c) {
  send_head(c, read_request(c), "\"result\":{\"server\":{\"gro");
}

static void b_garbage(int c) {
  read_request(c);
  char b[4096];
  for (size_t i = 0; i < sizeof(b); i++) b[i] = (char)(rand() & 0xFF);
  send(c, b, sizeof(b), MSG_NOSIGNAL);
}

static void b_deep(int c) {
  send_head(c, read_request(c), "\"result\":");
  for (int i = 0; i < 100000; i++) {
    if (send(c, "[", 1, MSG_NOSIGNAL) != 1) return;
  }
}

static void b_wrong_id(int c) {
  read_request(c);
  send_str(c, "{\"id\":999,\"jsonrpc\":\"2.0\",\"result\":\"ok\"}\n");
  usleep((T + 500) * 1000);
}

static void b_big(int c) {  // 1 MB string value, then a proper end
  send_head(c, read_request(c), "\"result\":{\"name\":\"");
  char b[4096];
  memset(b, 'y', sizeof(b));
  for (int i = 0; i < 256; i++) {
    if (send(c, b, sizeof(b), MSG_NOSIGNAL) < 0) return;
  }
  send_str(c, "\"}}\n");
  usleep(200000);
}

static void b_evil_error(int c) {
  long id = read_request(c);
  char r[300];
  snprintf(r, sizeof(r),
           "{\"error\":{\"code\":-1,\"message\":\"\\u001b[2J\\u001b[31mpwned"
           "\\r\\nfake log line\\u0007 and a very long message that does "
           "not fit\"},\"id\":%ld,\"jsonrpc\":\"2.0\"}\n",
           id);
  send_str(c, r);
}

static void b_any_id(int c) {  // answers whatever the request's id is
  char b[512];
  struct timeval tv = {.tv_sec = 1};
  setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  int n = recv(c, b, sizeof(b) - 1, 0);
  if (n <= 0) return;
  b[n] = '\0';
  long id = strtol(strstr(b, "\"id\":") + 5, NULL, 10);
  char r[200];
  snprintf(r, sizeof(r),
           "{\"id\":%ld,\"jsonrpc\":\"2.0\",\"result\":{\"name\":\"%s\"}}\n",
           id, "ok");
  send_str(c, r);
}

static void b_notify_then_close(int c) {
  send_str(c,
           "{\"jsonrpc\":\"2.0\",\"method\":\"Client.OnNameChanged\","
           "\"params\":{\"id\":\"x\",\"name\":\"n\"}}\n");
  usleep(100000);
}

static void b_notify_slow(int c) {
  for (int i = 0; i < 50; i++) {
    send_str(c,
             "{\"jsonrpc\":\"2.0\",\"method\":\"Group.OnMute\","
             "\"params\":{\"id\":\"g\",\"mute\":true}}\n");
    usleep(100000);
  }
}

// --- the test ----------------------------------------------------------------

typedef struct {
  char name[SRPC_VALUE_MAX];
  bool truncated;
  int notifications;
} got_t;

static void cb(const srpc_scan_t *s, srpc_kind_t kind, const char *v,
               void *ctx) {
  got_t *g = ctx;
  if (kind == SRPC_STRING && srpc_path_is(s, "name")) {
    snprintf(g->name, sizeof(g->name), "%s", v);
    g->truncated = srpc_truncated(s);
  }
  if (kind == SRPC_OBJECT_END && srpc_path_is(s, "")) g->notifications++;
}

static volatile int keepRounds;
static bool keep(void *ctx) { return keepRounds-- > 0; }

static void wait_idle(void) {
  usleep(20000);
  while (serverBusy) usleep(10000);
}

static esp_err_t run(behaviour_t b, got_t *g, srpc_error_t *err,
                     long long *took) {
  wait_idle();
  behaviour = b;
  memset(g, 0, sizeof(*g));
  long long t0 = ms();
  esp_err_t ret = srpc_call("Test.Method", cb, g, err, NULL);
  *took = ms() - t0;
  usleep(50000);
  return ret;
}

int main(void) {
  got_t g;
  srpc_error_t err;
  long long took, t0;
  esp_err_t ret;

  signal(SIGPIPE, SIG_IGN);
  setvbuf(stdout, NULL, _IOLBF, 0);
  printf("timeout %d ms\n", T);

  ret = srpc_call("Test.Method", NULL, NULL, NULL, NULL);
  check(ret == ESP_ERR_INVALID_STATE, "no server known", ret, 0);

  // a port nobody listens on
  int probe = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a = {.sin_family = AF_INET,
                          .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  bind(probe, (struct sockaddr *)&a, sizeof(a));
  socklen_t len = sizeof(a);
  getsockname(probe, (struct sockaddr *)&a, &len);
  close(probe);
  srpc_set_server(htonl(INADDR_LOOPBACK), ntohs(a.sin_port));
  t0 = ms();
  ret = srpc_call("Test.Method", NULL, NULL, NULL, NULL);
  check(ret == ESP_FAIL && ms() - t0 < SLACK_MS, "connection refused", ret,
        ms() - t0);

  // an address that never answers (TEST-NET-1, RFC 5737)
  srpc_set_server(inet_addr("192.0.2.1"), 1705);
  t0 = ms();
  ret = srpc_call("Test.Method", NULL, NULL, NULL, NULL);
  took = ms() - t0;
  check(ret == ESP_FAIL && took <= T + SLACK_MS, "unreachable address", ret,
        took);

  server_start();
  srpc_set_server(htonl(INADDR_LOOPBACK), port);

  ret = run(b_any_id, &g, &err, &took);
  check(ret == ESP_OK && strcmp(g.name, "ok") == 0, "sane server (control)",
        ret, took);

  ret = run(b_silent, &g, &err, &took);
  check(ret == ESP_ERR_TIMEOUT && took <= T + SLACK_MS, "never answers", ret,
        took);

  ret = run(b_drip, &g, &err, &took);
  check(ret == ESP_ERR_TIMEOUT && took <= T + SLACK_MS,
        "drips 1 byte / 20 ms, never ends", ret, took);

  ret = run(b_flood, &g, &err, &took);
  check(ret == ESP_ERR_TIMEOUT && took <= T + SLACK_MS,
        "floods notifications, never answers", ret, took);

  ret = run(b_wrong_id, &g, &err, &took);
  check(ret == ESP_ERR_TIMEOUT && took <= T + SLACK_MS,
        "answers another id only", ret, took);

  ret = run(b_hangup, &g, &err, &took);
  check(ret == ESP_FAIL && took < SLACK_MS * 2, "hangs up mid-response", ret,
        took);

  ret = run(b_garbage, &g, &err, &took);
  check((ret == ESP_FAIL || ret == ESP_ERR_TIMEOUT ||
         ret == ESP_ERR_INVALID_SIZE) &&
            took <= T + SLACK_MS,
        "4 KB of random bytes", ret, took);

  ret = run(b_deep, &g, &err, &took);
  check(ret == ESP_ERR_INVALID_SIZE && took < SLACK_MS * 2,
        "100000 nested arrays", ret, took);

  ret = run(b_big, &g, &err, &took);
  check(ret == ESP_OK && g.truncated && strlen(g.name) == SRPC_VALUE_MAX - 1,
        "1 MB string value: cut to 63 bytes", ret, took);

  ret = run(b_evil_error, &g, &err, &took);
  bool clean = strchr(err.message, '\x1b') == NULL &&
               strchr(err.message, '\n') == NULL &&
               strchr(err.message, '\r') == NULL &&
               strlen(err.message) < sizeof(err.message);
  printf("     message as logged: \"%s\"\n", err.message);
  check(ret == ESP_ERR_INVALID_RESPONSE && clean,
        "error message with terminal escapes", ret, took);

  // listening: the server goes away / we stop
  wait_idle();
  behaviour = b_notify_then_close;
  memset(&g, 0, sizeof(g));
  keepRounds = 1000;
  t0 = ms();
  ret = srpc_listen(cb, &g, keep);
  took = ms() - t0;
  check(ret == ESP_FAIL && g.notifications == 1, "listen: server closes", ret,
        took);
  usleep(50000);

  wait_idle();
  behaviour = b_notify_slow;
  memset(&g, 0, sizeof(g));
  keepRounds = 8;  // asked once per notification and per quiet timeout
  t0 = ms();
  ret = srpc_listen(cb, &g, keep);
  took = ms() - t0;
  check(ret == ESP_OK && g.notifications >= 5, "listen: keepGoing ends it", ret,
        took);

  // no file descriptors left: socket() fails
  // (lower the limit first: select() can't take descriptors past 1023)
  struct rlimit low = {.rlim_cur = 64, .rlim_max = 64};
  getrlimit(RLIMIT_NOFILE, &low);
  low.rlim_cur = 64;
  setrlimit(RLIMIT_NOFILE, &low);
  int fds[64];
  int nfds = 0;
  while (nfds < 64 && (fds[nfds] = dup(0)) >= 0) nfds++;
  wait_idle();
  behaviour = b_any_id;
  t0 = ms();
  ret = srpc_call("Test.Method", NULL, NULL, NULL, NULL);
  took = ms() - t0;
  for (int i = 0; i < nfds; i++) close(fds[i]);
  check(ret == ESP_FAIL && took < SLACK_MS, "no sockets left", ret, took);

  serverStop = true;
  printf("%d failed\n", failed);
  return failed;
}
