/*
 * Several threads calling at the same time against a snapserver: each one
 * reads Server.GetStatus and Client.GetStatus in a loop and checks that the
 * results are complete and consistent.
 *
 *   load_test SERVER_IP PORT CLIENT_ID THREADS ROUNDS
 *
 * Exit code: 1 if a call failed or a result was inconsistent.
 */

#include <arpa/inet.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "snapserver_rpc.h"

static const char *selfId;
static int rounds;
static int expectClients = -1;
static volatile int errors, calls;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
  int clients, connected, streams;
  bool selfSeen;
} count_t;

static void count_cb(const srpc_scan_t *s, srpc_kind_t kind, const char *v,
                     void *ctx) {
  count_t *c = ctx;
  if (kind == SRPC_OBJECT_START &&
      srpc_path_is(s, "server.groups.*.clients.*")) {
    c->clients++;
  } else if (kind == SRPC_OBJECT_START && srpc_path_is(s, "server.streams.*")) {
    c->streams++;
  } else if (kind == SRPC_BOOL &&
             srpc_path_is(s, "server.groups.*.clients.*.connected") &&
             strcmp(v, "true") == 0) {
    c->connected++;
  } else if (kind == SRPC_STRING &&
             srpc_path_is(s, "server.groups.*.clients.*.id") &&
             strcasecmp(v, selfId) == 0) {
    c->selfSeen = true;
  }
}

typedef struct {
  bool found;
} pick_t;

static void pick_cb(const srpc_scan_t *s, srpc_kind_t kind, const char *v,
                    void *ctx) {
  if (kind == SRPC_STRING && srpc_path_is(s, "client.id") &&
      strcasecmp(v, selfId) == 0) {
    ((pick_t *)ctx)->found = true;
  }
}

static void fail(const char *what, int ret) {
  pthread_mutex_lock(&lock);
  if (errors++ < 10) printf("FAIL %s (0x%x)\n", what, ret);
  pthread_mutex_unlock(&lock);
}

static void *worker(void *arg) {
  for (int r = 0; r < rounds; r++) {
    count_t c = {0};
    esp_err_t ret = srpc_server_get_status(count_cb, &c, NULL);
    __sync_fetch_and_add(&calls, 1);
    if (ret != ESP_OK) {
      fail("Server.GetStatus", ret);
    } else if (c.clients != expectClients || !c.selfSeen) {
      fail("Server.GetStatus incomplete", c.clients);
    }
    pick_t p = {0};
    ret = srpc_client_get_status(selfId, pick_cb, &p, NULL);
    __sync_fetch_and_add(&calls, 1);
    if (ret != ESP_OK || !p.found) fail("Client.GetStatus", ret);
  }
  return NULL;
}

static long long ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int main(int argc, char **argv) {
  if (argc < 6) {
    fprintf(stderr, "usage: %s SERVER_IP PORT CLIENT_ID THREADS ROUNDS\n",
            argv[0]);
    return 2;
  }
  srpc_set_server(inet_addr(argv[1]), (uint16_t)atoi(argv[2]));
  selfId = argv[3];
  int threads = atoi(argv[4]);
  rounds = atoi(argv[5]);

  count_t c = {0};
  if (srpc_server_get_status(count_cb, &c, NULL) != ESP_OK) {
    printf("FAIL first Server.GetStatus\n");
    return 1;
  }
  expectClients = c.clients;
  printf("%d clients (%d connected), %d streams; %d threads x %d rounds\n",
         c.clients, c.connected, c.streams, threads, rounds);

  pthread_t t[64];
  long long t0 = ms();
  for (int i = 0; i < threads && i < 64; i++) {
    pthread_create(&t[i], NULL, worker, NULL);
  }
  for (int i = 0; i < threads && i < 64; i++) {
    pthread_join(t[i], NULL);
  }
  long long took = ms() - t0;
  printf("%d calls in %lld ms (%.1f ms each), %d failed\n", calls, took,
         calls ? (double)took / calls : 0.0, errors);
  return errors != 0;
}
