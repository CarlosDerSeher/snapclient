/*
 * Self test of the JSON-RPC client against a running snapserver: every call
 * once, checked by reading the result back. Runs on the device
 * (CONFIG_SNAPSERVER_RPC_SELFTEST, after the first connection) and on the
 * PC (test/snapserver_rpc/).
 *
 * The calls that change the server (write) undo their change. Stream
 * control is checked for success on a stream that can be controlled (one
 * with properties.canControl, e.g. test/snapserver_rpc's plugin stream),
 * else for the server's refusal. Server.DeleteClient deletes a
 * disconnected client whose id starts with "srpc-test", if there is one,
 * else checks the refusal for an unknown id.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "snapserver_rpc.h"

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

#if !defined(ESP_PLATFORM) || CONFIG_SNAPSERVER_RPC_SELFTEST

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
static const char *TAG = "SRPC_TEST";
#define LOG_OK(fmt, ...) ESP_LOGI(TAG, "ok   " fmt, ##__VA_ARGS__)
#define LOG_FAIL(fmt, ...) ESP_LOGE(TAG, "FAIL " fmt, ##__VA_ARGS__)
#define LOG_INFO(fmt, ...) ESP_LOGI(TAG, fmt, ##__VA_ARGS__)
static void sleep_ms(int ms) { vTaskDelay(pdMS_TO_TICKS(ms)); }
#else
#include <pthread.h>
#include <unistd.h>
#define LOG_OK(fmt, ...) printf("ok   " fmt "\n", ##__VA_ARGS__)
#define LOG_FAIL(fmt, ...) printf("FAIL " fmt "\n", ##__VA_ARGS__)
#define LOG_INFO(fmt, ...) printf(fmt "\n", ##__VA_ARGS__)
static void sleep_ms(int ms) { usleep(ms * 1000); }
#endif

#define ID_LEN 40
#define MAX_MEMBERS 8

static int failures;
static const char *selfId;

static void check(bool ok, const char *what, esp_err_t ret) {
  if (ok) {
    LOG_OK("%s", what);
  } else {
    LOG_FAIL("%s (ret 0x%x)", what, ret);
    failures++;
  }
}

static void copy(char *dst, size_t len, const char *src) {
  size_t n = 0;
  while (n + 1 < len && src[n] != '\0') {
    dst[n] = src[n];
    n++;
  }
  dst[n] = '\0';
}

// --- Server.GetStatus --------------------------------------------------------

typedef struct {
  int groups, clients, streams;
  char streamIds[4][ID_LEN];
  char ctrlStream[ID_LEN];  // a stream with properties.canControl
  char curStream[ID_LEN];
  char members[MAX_MEMBERS][ID_LEN];  // clients of this client's group
  int nMembers;
  char curMembers[MAX_MEMBERS][ID_LEN];
  int nCur;
  bool curHasSelf, curConnected;
  char groupName[ID_LEN];
  char curGroupName[ID_LEN];
  char deleteId[ID_LEN];  // disconnected "srpc-test..." client
  int objects, values;
} status_t;

static void status_cb(const srpc_scan_t *s, srpc_kind_t kind, const char *v,
                      void *ctx) {
  status_t *o = ctx;
  if (kind == SRPC_OBJECT_START) {
    o->objects++;
    if (srpc_path_is(s, "server.groups.*")) {
      o->groups++;
      o->nCur = 0;
      o->curHasSelf = false;
      o->curGroupName[0] = '\0';
    } else if (srpc_path_is(s, "server.groups.*.clients.*")) {
      o->clients++;
      o->curConnected = false;
    } else if (srpc_path_is(s, "server.streams.*")) {
      o->streams++;
    }
    return;
  }
  if (kind == SRPC_OBJECT_END) {
    if (srpc_path_is(s, "server.groups.*") && o->curHasSelf) {
      memcpy(o->members, o->curMembers, sizeof(o->members));
      o->nMembers = o->nCur;
      copy(o->groupName, ID_LEN, o->curGroupName);
    }
    return;
  }
  if (kind == SRPC_ARRAY_START || kind == SRPC_ARRAY_END) {
    return;
  }
  o->values++;
  if (srpc_path_is(s, "server.groups.*.clients.*.connected")) {
    o->curConnected = strcmp(v, "true") == 0;
  } else if (srpc_path_is(s, "server.groups.*.clients.*.id")) {
    if (o->nCur < MAX_MEMBERS) {
      copy(o->curMembers[o->nCur++], ID_LEN, v);
    }
    if (strcasecmp(v, selfId) == 0) {
      o->curHasSelf = true;
    }
    if (!o->curConnected && strncmp(v, "srpc-test", 9) == 0) {
      copy(o->deleteId, ID_LEN, v);
    }
  } else if (srpc_path_is(s, "server.groups.*.name")) {
    copy(o->curGroupName, ID_LEN, v);
  } else if (srpc_path_is(s, "server.streams.*.id")) {
    int i = srpc_index(s, 0);
    if (i >= 0 && i < 4) {
      copy(o->streamIds[i], ID_LEN, v);
    }
    copy(o->curStream, ID_LEN, v);
  } else if (srpc_path_is(s, "server.streams.*.properties.canControl")) {
    if (strcmp(v, "true") == 0 && o->ctrlStream[0] == '\0') {
      copy(o->ctrlStream, ID_LEN, o->curStream);
    }
  }
}

// --- single values -----------------------------------------------------------

typedef struct {
  const char *path;
  char value[SRPC_VALUE_MAX];
  bool found;
} pick_t;

static void pick_cb(const srpc_scan_t *s, srpc_kind_t kind, const char *v,
                    void *ctx) {
  pick_t *o = ctx;
  if (v != NULL && srpc_path_is(s, o->path)) {
    copy(o->value, sizeof(o->value), v);
    o->found = true;
  }
}

// --- notifications -----------------------------------------------------------

typedef struct {
  volatile bool stop, running, gotVolume;
  bool idMatches;
  int percent;
} listen_t;

static void listen_cb(const srpc_scan_t *s, srpc_kind_t kind, const char *v,
                      void *ctx) {
  listen_t *o = ctx;
  if (strcmp(srpc_method(s), "Client.OnVolumeChanged") != 0) {
    return;
  }
  if (kind == SRPC_OBJECT_START && srpc_path_is(s, "")) {
    o->idMatches = false;
  } else if (kind == SRPC_STRING && srpc_path_is(s, "id")) {
    o->idMatches = strcasecmp(v, selfId) == 0;
  } else if (kind == SRPC_NUMBER && srpc_path_is(s, "volume.percent")) {
    o->percent = (int)strtol(v, NULL, 10);
  } else if (kind == SRPC_OBJECT_END && srpc_path_is(s, "") && o->idMatches) {
    o->gotVolume = true;
  }
}

static bool listen_keep(void *ctx) { return !((listen_t *)ctx)->stop; }

static void listen_run(void *arg) {
  listen_t *o = arg;
  o->running = true;
  srpc_listen(listen_cb, o, listen_keep);
  o->running = false;
}

#ifdef ESP_PLATFORM
static void listen_task(void *arg) {
  listen_run(arg);
  vTaskDelete(NULL);
}
static void listen_start(listen_t *o) {
  xTaskCreate(listen_task, "srpc_listen", 3072, o, 5, NULL);
}
#else
static void *listen_thread(void *arg) {
  listen_run(arg);
  return NULL;
}
static void listen_start(listen_t *o) {
  pthread_t t;
  pthread_create(&t, NULL, listen_thread, o);
  pthread_detach(t);
}
#endif

// --- the test ----------------------------------------------------------------

static void test_read(status_t *st, srpc_self_t *self) {
  esp_err_t ret;
  srpc_error_t err;
  int major = -1, minor = -1, patch = -1;

  ret = srpc_server_get_rpc_version(&major, &minor, &patch, &err);
  LOG_INFO("rpc version %d.%d.%d", major, minor, patch);
  check(ret == ESP_OK && major >= 2, "Server.GetRPCVersion", ret);

  memset(st, 0, sizeof(*st));
  ret = srpc_server_get_status(status_cb, st, &err);
  LOG_INFO(
      "%d groups, %d clients, %d streams (%d objects, %d values), "
      "controllable stream: %s",
      st->groups, st->clients, st->streams, st->objects, st->values,
      st->ctrlStream[0] ? st->ctrlStream : "none");
  check(ret == ESP_OK && st->groups > 0 && st->clients > 0 && st->streams > 0,
        "Server.GetStatus", ret);

  ret = srpc_self(self, &err);
  LOG_INFO("self: group %s, stream %s, volume %d%s, latency %d, name \"%s\"",
           self->groupId, self->streamId, self->volume,
           self->muted ? " muted" : "", self->latency, self->name);
  check(ret == ESP_OK && self->groupId[0] && self->streamId[0],
        "srpc_self (Server.GetStatus)", ret);

  pick_t p = {.path = "client.id"};
  ret = srpc_client_get_status(selfId, pick_cb, &p, &err);
  check(ret == ESP_OK && p.found && strcasecmp(p.value, selfId) == 0,
        "Client.GetStatus", ret);

  pick_t g = {.path = "group.id"};
  ret = srpc_group_get_status(self->groupId, pick_cb, &g, &err);
  check(ret == ESP_OK && g.found && strcmp(g.value, self->groupId) == 0,
        "Group.GetStatus", ret);

  ret = srpc_client_get_status("srpc:no:such:client", NULL, NULL, &err);
  LOG_INFO("unknown client: error %d \"%s\"", err.code, err.message);
  check(ret == ESP_ERR_INVALID_RESPONSE && err.code != 0,
        "error response (unknown client)", ret);

  ret = srpc_call("Srpc.NoSuchMethod", NULL, NULL, &err, NULL);
  check(ret == ESP_ERR_INVALID_RESPONSE && err.code == -32601,
        "error response (unknown method)", ret);

  ret = srpc_call("Server.GetStatus", NULL, NULL, &err, "{%q}");
  check(ret == ESP_ERR_INVALID_ARG, "bad params format refused", ret);
}

static void test_write(const status_t *st, const srpc_self_t *orig) {
  esp_err_t ret;
  srpc_error_t err;
  srpc_self_t now;

  // volume, with a notification to a second connection
  listen_t ls = {0};
  listen_start(&ls);
  for (int i = 0; i < 20 && !ls.running; i++) {
    sleep_ms(50);
  }
  sleep_ms(200);  // connected
  int vol = orig->volume == 37 ? 38 : 37;
  ret = srpc_client_set_volume(selfId, vol, !orig->muted, &err);
  srpc_self(&now, NULL);
  check(ret == ESP_OK && now.volume == vol && now.muted == !orig->muted,
        "Client.SetVolume", ret);
  for (int i = 0; i < 40 && !ls.gotVolume; i++) {
    sleep_ms(50);
  }
  check(ls.gotVolume && ls.percent == vol, "Client.OnVolumeChanged (listen)",
        ESP_OK);
  ls.stop = true;
  ret = srpc_client_set_volume(selfId, orig->volume, orig->muted, &err);
  srpc_self(&now, NULL);
  check(ret == ESP_OK && now.volume == orig->volume && now.muted == orig->muted,
        "Client.SetVolume (restore)", ret);

  ret = srpc_client_set_latency(selfId, orig->latency + 13, &err);
  srpc_self(&now, NULL);
  check(ret == ESP_OK && now.latency == orig->latency + 13, "Client.SetLatency",
        ret);
  srpc_client_set_latency(selfId, orig->latency, NULL);

  // a name that needs escaping both ways (the server trims trailing
  // whitespace)
  // sent escaped; the tab comes back as '?' (values are cleaned)
  static const char tricky[] = "srpc \"q\" \\ \xc3\xbc\tx";
  ret = srpc_client_set_name(selfId, tricky, &err);
  srpc_self(&now, NULL);
  check(ret == ESP_OK && strcmp(now.name, "srpc \"q\" \\ \xc3\xbc?x") == 0,
        "Client.SetName (escapes, UTF-8)", ret);
  srpc_client_set_name(selfId, orig->name, NULL);

  ret = srpc_group_set_mute(orig->groupId, !orig->groupMuted, &err);
  srpc_self(&now, NULL);
  check(ret == ESP_OK && now.groupMuted == !orig->groupMuted, "Group.SetMute",
        ret);
  srpc_group_set_mute(orig->groupId, orig->groupMuted, NULL);

  ret = srpc_group_set_name(orig->groupId, "srpc test group", &err);
  pick_t g = {.path = "group.name"};
  srpc_group_get_status(orig->groupId, pick_cb, &g, NULL);
  check(ret == ESP_OK && strcmp(g.value, "srpc test group") == 0,
        "Group.SetName", ret);
  srpc_group_set_name(orig->groupId, st->groupName, NULL);

  const char *other = NULL;
  for (int i = 0; i < 4 && i < st->streams; i++) {
    if (strcmp(st->streamIds[i], orig->streamId) != 0) {
      other = st->streamIds[i];
      break;
    }
  }
  if (other != NULL) {
    ret = srpc_group_set_stream(orig->groupId, other, &err);
    srpc_self(&now, NULL);
    check(ret == ESP_OK && strcmp(now.streamId, other) == 0, "Group.SetStream",
          ret);
    srpc_group_set_stream(orig->groupId, orig->streamId, NULL);
  } else {
    LOG_INFO("skip Group.SetStream: only one stream");
  }

  const char *members[MAX_MEMBERS];
  for (int i = 0; i < st->nMembers; i++) {
    members[i] = st->members[i];
  }
  ret = srpc_group_set_clients(orig->groupId, members, st->nMembers, &err);
  srpc_self(&now, NULL);
  check(ret == ESP_OK && strcmp(now.groupId, orig->groupId) == 0,
        "Group.SetClients (same clients)", ret);

  char added[ID_LEN];
  ret = srpc_stream_add(
      "pipe:///tmp/srpc_test.fifo?name=srpc_test&mode=create"
      "&sampleformat=48000:16:2&codec=flac",
      added, sizeof(added), &err);
  check(ret == ESP_OK && strcmp(added, "srpc_test") == 0, "Stream.AddStream",
        ret);
  ret = srpc_stream_remove("srpc_test", &err);
  check(ret == ESP_OK, "Stream.RemoveStream", ret);

  if (st->ctrlStream[0] != '\0') {
    const char *c = st->ctrlStream;
    static const char *const commands[] = {"play", "pause",    "playPause",
                                           "next", "previous", "stop"};
    srpc_group_set_stream(orig->groupId, c, NULL);
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
      char what[48];
      snprintf(what, sizeof(what), "Stream.Control %s", commands[i]);
      check(srpc_stream_control(c, commands[i], &err) == ESP_OK, what, ESP_OK);
    }
    ret = srpc_self_stream_control("next", &err);
    check(ret == ESP_OK, "srpc_self_stream_control next", ret);
    check(srpc_stream_seek(c, -2.5, &err) == ESP_OK, "Stream.Control seek",
          ESP_OK);
    check(srpc_stream_set_position(c, 42.25, &err) == ESP_OK,
          "Stream.Control setPosition", ESP_OK);
    check(srpc_stream_set_property_string(c, "loopStatus", "track", &err) ==
              ESP_OK,
          "Stream.SetProperty loopStatus", ESP_OK);
    check(srpc_stream_set_property_bool(c, "shuffle", true, &err) == ESP_OK,
          "Stream.SetProperty shuffle", ESP_OK);
    check(srpc_stream_set_property_int(c, "volume", 55, &err) == ESP_OK,
          "Stream.SetProperty volume", ESP_OK);
    check(srpc_stream_set_property_bool(c, "mute", true, &err) == ESP_OK,
          "Stream.SetProperty mute", ESP_OK);
    check(srpc_stream_set_property_double(c, "rate", 1.5, &err) == ESP_OK,
          "Stream.SetProperty rate", ESP_OK);
    srpc_group_set_stream(orig->groupId, orig->streamId, NULL);
  } else {
    ret = srpc_self_stream_control("next", &err);
    LOG_INFO("no controllable stream: error %d \"%s\"", err.code, err.message);
    check(ret == ESP_ERR_INVALID_RESPONSE, "Stream.Control refused", ret);
  }

  if (st->deleteId[0] != '\0') {
    ret = srpc_server_delete_client(st->deleteId, &err);
    pick_t p = {.path = "client.id"};
    esp_err_t gone = srpc_client_get_status(st->deleteId, pick_cb, &p, NULL);
    check(ret == ESP_OK && gone == ESP_ERR_INVALID_RESPONSE,
          "Server.DeleteClient", ret);
  } else {
    ret = srpc_server_delete_client("srpc:no:such:client", &err);
    check(ret == ESP_ERR_INVALID_RESPONSE,
          "Server.DeleteClient refused (unknown id)", ret);
  }

  // all undone?
  srpc_self(&now, NULL);
  check(now.volume == orig->volume && now.muted == orig->muted &&
            now.latency == orig->latency && strcmp(now.name, orig->name) == 0 &&
            now.groupMuted == orig->groupMuted &&
            strcmp(now.streamId, orig->streamId) == 0,
        "everything restored", ESP_OK);
  for (int i = 0; i < 40 && ls.running; i++) {
    sleep_ms(50);
  }
}

int srpc_selftest_run(const char *clientId, bool write) {
  status_t st;
  srpc_self_t self;

  failures = 0;
  selfId = clientId;
  srpc_set_client_id(clientId);
  LOG_INFO("self test as %s%s", clientId, write ? ", with changes" : "");
  test_read(&st, &self);
  if (write && failures == 0) {
    test_write(&st, &self);
  }
  LOG_INFO("self test done: %d failed", failures);
  return failures;
}

#ifdef ESP_PLATFORM
static void selftest_task(void *arg) {
  sleep_ms(5000);  // let playback start first
  char id[24];
  copy(id, sizeof(id), srpc_client_id());
#if CONFIG_SNAPSERVER_RPC_SELFTEST_WRITE
  srpc_selftest_run(id, true);
#else
  srpc_selftest_run(id, false);
#endif
  LOG_INFO("stack: %u bytes never used",
           (unsigned)uxTaskGetStackHighWaterMark(NULL));
  vTaskDelete(NULL);
}

// once, after the first connection
void srpc_selftest_start(void) {
  static bool started;
  if (!started) {
    started = true;
    xTaskCreate(selftest_task, "srpc_test", 6144, NULL, 5, NULL);
  }
}
#endif

#endif
