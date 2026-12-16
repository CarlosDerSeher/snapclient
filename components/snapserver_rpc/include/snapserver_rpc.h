/*
 * Snapserver JSON-RPC client (control API on the server's TCP port, 1705).
 *
 * Every call opens a short TCP connection from the calling task, sends one
 * request and reads the response, so nothing is kept between calls: no
 * task, no socket and no heap. Responses are not buffered either: a
 * streaming scanner reports each value with its path to a callback, which
 * picks what it needs (Server.GetStatus is a few KB per client).
 *
 * Calls block for up to CONFIG_SNAPSERVER_RPC_TIMEOUT_MS. Several tasks may
 * call at the same time; each call takes a socket while it runs. Don't call
 * from the audio tasks.
 *
 * Values are untrusted: the server may be anyone who answers the mDNS query.
 * Every buffer is bounded and a call never takes longer than the connect
 * timeout plus the response timeout. Values are cleaned: always valid UTF-8,
 * with control characters (including terminal escapes) and invalid bytes
 * replaced by '?', so they are safe to log. They are not escaped for any
 * output: code that puts them into HTML, JSON, a URL or a shell command must
 * escape them for that context (srpc_json_escape() for JSON), and must not
 * trust what they say (a fake server can report fake clients, groups and
 * streams).
 *
 * API:
 * https://github.com/snapcast/snapcast/blob/master/doc/json_rpc_api/control.md
 */

#ifndef SNAPSERVER_RPC_H
#define SNAPSERVER_RPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef ESP_PLATFORM
#include "esp_err.h"
#else
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_INVALID_RESPONSE 0x108
#define ESP_ERR_TIMEOUT 0x107
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* --- server ---------------------------------------------------------------
 */

/* The snapserver's IPv4 address (network byte order, 0: unknown) and its
 * control port (0: CONFIG_SNAPSERVER_RPC_PORT). The connection handler sets
 * it whenever it connects to a server. */
void srpc_set_server(uint32_t ip, uint16_t port);
uint32_t srpc_server_ip(void);

/* This client's id as sent in the hello message (its MAC), for the srpc_self
 * calls. Copied. */
void srpc_set_client_id(const char *id);
const char *srpc_client_id(void);

/* --- results --------------------------------------------------------------
 */

typedef enum {
  SRPC_STRING,
  SRPC_NUMBER,  // value as written, e.g. "-12.5"
  SRPC_BOOL,    // "true" or "false"
  SRPC_NULL,
  SRPC_OBJECT_START,  // value NULL
  SRPC_OBJECT_END,
  SRPC_ARRAY_START,
  SRPC_ARRAY_END,
} srpc_kind_t;

typedef struct srpc_scan srpc_scan_t;

/*
 * Called for each value of a response's "result" (or a notification's
 * "params"), in document order. Use srpc_path_is() to see where it is.
 * Containers report their start and end with the container's path; the
 * result (or params) itself has the path "", so its OBJECT_END says the
 * message is complete. String values longer than SRPC_VALUE_MAX - 1 bytes
 * are cut (srpc_truncated()). value is only valid during the call.
 * value is cleaned but not escaped: escape it before putting it into HTML or
 * JSON (see the top of this file).
 */
typedef void (*srpc_value_cb_t)(const srpc_scan_t *s, srpc_kind_t kind,
                                const char *value, void *ctx);

#define SRPC_VALUE_MAX 64

/*
 * Whether the current value is at path, relative to the result or params:
 * object keys and array elements separated by dots, "*" for any element,
 * a number for one element. "server.groups.*.clients.*.host.ip" matches
 * every client's IP in Server.GetStatus.
 */
bool srpc_path_is(const srpc_scan_t *s, const char *path);

/* Array index of the n-th "*" in the path last matched by srpc_path_is(),
 * counted from 0, or -1. */
int srpc_index(const srpc_scan_t *s, int n);

/* The notification's method ("Client.OnVolumeChanged"), "" for responses. */
const char *srpc_method(const srpc_scan_t *s);

/* The current string value was cut to SRPC_VALUE_MAX - 1 bytes. */
bool srpc_truncated(const srpc_scan_t *s);

/*
 * Writes src escaped for the inside of a JSON string (no quotes added): " \
 * and control characters. Like snprintf(): returns the length it needs
 * without the NUL; if that is >= len, dst gets "" (never half a value or half
 * an escape). For values going into JSON, e.g. for the web pages.
 */
size_t srpc_json_escape(char *dst, size_t len, const char *src);

/* A JSON-RPC error response. The calls return ESP_ERR_INVALID_RESPONSE. */
typedef struct {
  int code;
  char message[48];
} srpc_error_t;

/* --- generic call ---------------------------------------------------------
 */

/*
 * Sends method with params and reads the response. params is a format for
 * the params object (NULL: none) where
 *   %s  a string, written quoted and escaped (NULL: null)
 *   %d  an int, %u an unsigned int, %ld a long
 *   %b  a bool (int): true / false
 *   %g  a double
 *   %A  a string array: const char *const *items, int count
 *   %r  a string written as it is (raw JSON)
 *   %%  a %
 * cb may be NULL; err (may be NULL) gets the server's error.
 *
 * Returns ESP_OK, ESP_ERR_INVALID_STATE (no server known), ESP_FAIL (no
 * connection), ESP_ERR_TIMEOUT, ESP_ERR_INVALID_RESPONSE (error response)
 * or ESP_ERR_INVALID_ARG (bad format).
 */
esp_err_t srpc_call(const char *method, srpc_value_cb_t cb, void *ctx,
                    srpc_error_t *err, const char *params, ...);

/* --- Client ---------------------------------------------------------------
 */

esp_err_t srpc_client_get_status(const char *id, srpc_value_cb_t cb, void *ctx,
                                 srpc_error_t *err);
esp_err_t srpc_client_set_volume(const char *id, int percent, bool muted,
                                 srpc_error_t *err);
esp_err_t srpc_client_set_latency(const char *id, int latencyMs,
                                  srpc_error_t *err);
esp_err_t srpc_client_set_name(const char *id, const char *name,
                               srpc_error_t *err);

/* --- Group ----------------------------------------------------------------
 */

esp_err_t srpc_group_get_status(const char *id, srpc_value_cb_t cb, void *ctx,
                                srpc_error_t *err);
esp_err_t srpc_group_set_mute(const char *id, bool mute, srpc_error_t *err);
esp_err_t srpc_group_set_stream(const char *id, const char *streamId,
                                srpc_error_t *err);
esp_err_t srpc_group_set_clients(const char *id, const char *const *clientIds,
                                 int count, srpc_error_t *err);
esp_err_t srpc_group_set_name(const char *id, const char *name,
                              srpc_error_t *err);

/* --- Server ---------------------------------------------------------------
 */

esp_err_t srpc_server_get_rpc_version(int *major, int *minor, int *patch,
                                      srpc_error_t *err);
esp_err_t srpc_server_get_status(srpc_value_cb_t cb, void *ctx,
                                 srpc_error_t *err);
esp_err_t srpc_server_delete_client(const char *id, srpc_error_t *err);

/* --- Stream ---------------------------------------------------------------
 */

/* command: play, pause, playPause, stop, next or previous. Needs a stream
 * that can be controlled (a plugin or a meta stream on one). */
esp_err_t srpc_stream_control(const char *id, const char *command,
                              srpc_error_t *err);
/* Seek by offsetS seconds, or to positionS. */
esp_err_t srpc_stream_seek(const char *id, double offsetS, srpc_error_t *err);
esp_err_t srpc_stream_set_position(const char *id, double positionS,
                                   srpc_error_t *err);

/* property: loopStatus ("none", "track", "playlist"), shuffle, volume,
 * mute or rate. */
esp_err_t srpc_stream_set_property_bool(const char *id, const char *property,
                                        bool value, srpc_error_t *err);
esp_err_t srpc_stream_set_property_int(const char *id, const char *property,
                                       int value, srpc_error_t *err);
esp_err_t srpc_stream_set_property_double(const char *id, const char *property,
                                          double value, srpc_error_t *err);
esp_err_t srpc_stream_set_property_string(const char *id, const char *property,
                                          const char *value, srpc_error_t *err);

/* uri: pipe, file, tcp, alsa, jack or meta (the server allows no others).
 * streamId (may be NULL) gets the new stream's id. */
esp_err_t srpc_stream_add(const char *uri, char *streamId, size_t len,
                          srpc_error_t *err);
esp_err_t srpc_stream_remove(const char *id, srpc_error_t *err);

/* --- this client ----------------------------------------------------------
 */

typedef struct {
  char groupId[40];   // UUID
  char streamId[40];  // stream of the group
  char name[32];      // configured name, "" if none
  int volume;         // percent
  bool muted;
  bool groupMuted;
  int latency;  // ms
} srpc_self_t;

/* This client's group, stream and settings, from Server.GetStatus.
 * ESP_ERR_NOT_FOUND if the server doesn't know the id from
 * srpc_set_client_id(). */
esp_err_t srpc_self(srpc_self_t *self, srpc_error_t *err);

/* Stream.Control on the stream this client's group plays. */
esp_err_t srpc_self_stream_control(const char *command, srpc_error_t *err);

/* --- notifications --------------------------------------------------------
 */

/*
 * Keeps a connection open and reports every notification's params to cb
 * (srpc_method() says which), until keepGoing returns false (asked about
 * every CONFIG_SNAPSERVER_RPC_TIMEOUT_MS) or the connection drops. Runs in
 * the calling task, which needs a socket for as long as it listens.
 *
 * Returns ESP_OK when keepGoing ended it, else the error.
 */
esp_err_t srpc_listen(srpc_value_cb_t cb, void *ctx,
                      bool (*keepGoing)(void *ctx));

/* --- self test (CONFIG_SNAPSERVER_RPC_SELFTEST, test/snapserver_rpc) ------
 */

/* Runs every call against the server as client clientId, with write also
 * the ones that change the server (undone afterwards). Logs each result and
 * returns the number of failures. */
int srpc_selftest_run(const char *clientId, bool write);

#ifdef __cplusplus
}
#endif

#endif  // SNAPSERVER_RPC_H
