/*
 * Small read-only SNMPv2c agent (CONFIG_SNAPCLIENT_SNMP). Off until a community
 * is set in the web UI. The values are listed in doc/SNAPCLIENT-MIB.txt.
 *
 * It answers in the lwIP receive callback: no task and no buffer of its own,
 * only a UDP pcb while it is on and a pbuf per answer. That callback holds up
 * all network traffic, so values must be cheap to read and must not block.
 *
 * GET, GETNEXT and GETBULK. Everything else, SNMPv1 included, is dropped, as
 * are requests with a wrong community.
 */

#include "ui_snmp.h"

#include <stdio.h>
#include <string.h>

#include "board_name.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "http_auth.h"
#include "lwip/priv/tcpip_priv.h"
#include "lwip/udp.h"
#include "network_interface.h"
#include "nvs.h"
#include "player.h"
#include "settings_manager.h"
#include "ui_live.h"
#include "wifi_interface.h"

static const char *TAG = "UI_SNMP";

// main
extern struct netconn *lwipNetconn;
extern void sc_get_volume(int *volume, bool *muted);

#define NVS_NAMESPACE "ui_snmp"
#define NVS_KEY "community"
#define COMMUNITY_MAX 32
#define ANSWER_MAX 1400  // fits in one Ethernet frame
#define VARBINDS_MAX 32

enum {
  T_INT = 0x02, T_STR = 0x04, T_NULL = 0x05, T_OID = 0x06, T_SEQ = 0x30,
  T_COUNTER = 0x41, T_GAUGE = 0x42, T_TICKS = 0x43,
  T_NO_OBJECT = 0x80, T_END_OF_MIB = 0x82,
  T_GET = 0xA0, T_GETNEXT = 0xA1, T_RESPONSE = 0xA2, T_GETBULK = 0xA5,
};

static struct udp_pcb *pcb = NULL;        // lwIP core lock
static char community[COMMUNITY_MAX + 1];  // lwIP core lock
static char host_name[64];
static char description[96];

/* ---------- objects, in OID order; all are scalars: <prefix>.<n>.0 ---------- */

// 1.3.6.1.2.1.1 (system) and 1.3.6.1.4.1.8072.9999.9999 (netSnmpPlaypen, free
// for private use: the project has no enterprise number)
static const uint8_t OID_SYSTEM[] = {0x2b, 6, 1, 2, 1, 1};
static const uint8_t OID_PRIVATE[] = {0x2b, 6,    1,    4,    1,   0xbf,
                                      0x08, 0xce, 0x0f, 0xce, 0x0f};
#define OID_MAX (sizeof(OID_PRIVATE) + 2)

typedef enum {
  SYS_DESCR, SYS_OBJECT_ID, SYS_UPTIME, SYS_CONTACT, SYS_NAME, SYS_LOCATION,
  SYS_SERVICES,
  VERSION, CONNECTED, PLAYING, BUFFER_MS, DROPOUTS, VOLUME, MUTED, RSSI,
  HEAP_FREE, HEAP_MIN, PSRAM_FREE, RESET_REASON,
  OBJECTS
} object_t;

static size_t object_oid(int i, uint8_t *oid) {
  bool sys = i <= SYS_SERVICES;
  size_t len = sys ? sizeof(OID_SYSTEM) : sizeof(OID_PRIVATE);
  memcpy(oid, sys ? OID_SYSTEM : OID_PRIVATE, len);
  oid[len++] = sys ? i + 1 : i - SYS_SERVICES;
  oid[len++] = 0;
  return len;
}

/* ---------- BER ---------- */

typedef struct {
  const uint8_t *p, *end;
} reader_t;

/* next element of r; false at the end or if it is malformed */
static bool get_tlv(reader_t *r, uint8_t *tag, reader_t *content) {
  if (r->end - r->p < 2) {
    return false;
  }
  *tag = *r->p++;
  size_t len = *r->p++;
  if (len & 0x80) {
    int n = len & 0x7f;
    if (n < 1 || n > 2 || r->end - r->p < n) {
      return false;
    }
    for (len = 0; n > 0; n--) {
      len = len << 8 | *r->p++;
    }
  }
  if (len > (size_t)(r->end - r->p)) {
    return false;
  }
  content->p = r->p;
  r->p += len;
  content->end = r->p;
  return true;
}

static bool get(reader_t *r, uint8_t want, reader_t *content) {
  uint8_t tag;
  return get_tlv(r, &tag, content) && tag == want;
}

static bool get_int(reader_t *r, int32_t *v) {
  reader_t c;
  if (!get(r, T_INT, &c) || c.end - c.p < 1 || c.end - c.p > 4) {
    return false;
  }
  uint32_t u = (*c.p & 0x80) ? UINT32_MAX : 0;
  while (c.p < c.end) {
    u = u << 8 | *c.p++;
  }
  *v = (int32_t)u;
  return true;
}

typedef struct {
  uint8_t *p, *end;
  bool full;
} writer_t;

static void put_raw(writer_t *w, uint8_t tag, const void *data, size_t len) {
  if (len > 127 || (size_t)(w->end - w->p) < len + 2) {
    w->full = true;
    return;
  }
  *w->p++ = tag;
  *w->p++ = len;
  if (len > 0) {
    memcpy(w->p, data, len);
    w->p += len;
  }
}

static void put_str(writer_t *w, const char *s) {
  put_raw(w, T_STR, s, strnlen(s, 127));
}

static void put_num(writer_t *w, uint8_t tag, int64_t v) {
  uint8_t b[5];  // an unsigned value from 2^31 needs a leading zero
  for (int i = 0; i < 5; i++) {
    b[i] = (uint8_t)(v >> (8 * (4 - i)));
  }
  int skip = 0;
  while (skip < 4 && ((b[skip] == 0 && !(b[skip + 1] & 0x80)) ||
                      (b[skip] == 0xff && (b[skip + 1] & 0x80)))) {
    skip++;
  }
  put_raw(w, tag, b + skip, 5 - skip);
}

/* element with content that follows; close() fills in the length */
static uint8_t *open_seq(writer_t *w, uint8_t tag) {
  uint8_t *start = w->p;
  if (w->end - w->p < 4) {
    w->full = true;
    return start;
  }
  *w->p++ = tag;
  *w->p++ = 0x82;
  w->p += 2;
  return start;
}

static void close_seq(writer_t *w, uint8_t *start) {
  if (!w->full) {
    size_t len = w->p - start - 4;
    start[2] = len >> 8;
    start[3] = len & 0xff;
  }
}

static bool next_arc(reader_t *r, uint32_t *arc) {
  if (r->p >= r->end) {
    return false;
  }
  *arc = 0;
  while (r->p < r->end) {
    uint8_t c = *r->p++;
    *arc = *arc << 7 | (c & 0x7f);
    if (!(c & 0x80)) {
      break;
    }
  }
  return true;
}

/* <0, 0, >0: the requested OID is before, at or after object i */
static int compare(reader_t oid, int i) {
  uint8_t raw[OID_MAX];
  reader_t obj = {.p = raw, .end = raw + object_oid(i, raw)};
  uint32_t a = 0, b = 0;
  for (;;) {
    bool ha = next_arc(&oid, &a), hb = next_arc(&obj, &b);
    if (!ha || !hb) {
      return (int)ha - (int)hb;
    }
    if (a != b) {
      return a < b ? -1 : 1;
    }
  }
}

/* ---------- answer ---------- */

static void put_value(writer_t *w, int i) {
  uint32_t waiting, slots, chunk_us, dma_us;
  int volume;
  bool muted;

  switch ((object_t)i) {
    case SYS_DESCR: put_str(w, description); break;
    case SYS_OBJECT_ID:
      put_raw(w, T_OID, OID_PRIVATE, sizeof(OID_PRIVATE));
      break;
    case SYS_UPTIME:
      put_num(w, T_TICKS, (uint32_t)(esp_timer_get_time() / 10000));
      break;
    case SYS_CONTACT:
    case SYS_LOCATION: put_str(w, ""); break;
    case SYS_NAME: put_str(w, host_name); break;
    case SYS_SERVICES: put_num(w, T_INT, 72); break;  // host, application
    case VERSION: put_str(w, esp_app_get_description()->version); break;
    case CONNECTED: put_num(w, T_INT, lwipNetconn != NULL); break;
    case PLAYING: put_num(w, T_INT, wifi_playback_active()); break;
    case BUFFER_MS:
      player_get_buffer_fill(&waiting, &slots, &chunk_us, &dma_us);
      put_num(w, T_GAUGE,
              wifi_playback_active()
                  ? (uint32_t)(((uint64_t)waiting * chunk_us + dma_us) / 1000)
                  : 0);
      break;
    case DROPOUTS: put_num(w, T_COUNTER, ui_live_dropouts()); break;
    case VOLUME:
      sc_get_volume(&volume, &muted);
      put_num(w, T_INT, volume);
      break;
    case MUTED:
      sc_get_volume(&volume, &muted);
      put_num(w, T_INT, muted);
      break;
    case RSSI: put_num(w, T_INT, ui_live_rssi()); break;
    case HEAP_FREE:
      put_num(w, T_GAUGE,
              heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
      break;
    case HEAP_MIN:
      put_num(w, T_GAUGE, heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL |
                                                          MALLOC_CAP_8BIT));
      break;
    case PSRAM_FREE:
      put_num(w, T_GAUGE, heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
      break;
    case RESET_REASON: put_num(w, T_INT, esp_reset_reason()); break;
    case OBJECTS: break;
  }
}

/* one name and value; i == OBJECTS: nothing there, answer with the tag none */
static void put_varbind(writer_t *w, int i, reader_t name, uint8_t none) {
  uint8_t oid[OID_MAX];
  uint8_t *start = w->p;
  uint8_t *vb = open_seq(w, T_SEQ);
  if (i < OBJECTS) {
    put_raw(w, T_OID, oid, object_oid(i, oid));
    put_value(w, i);
  } else {
    put_raw(w, T_OID, name.p, name.end - name.p);
    put_raw(w, none, NULL, 0);
  }
  close_seq(w, vb);
  if (w->full) {
    w->p = start;  // drop the incomplete one
  }
}

/* length of the answer to the request r, 0: none */
static size_t answer(reader_t r, uint8_t *buf, size_t size) {
  reader_t msg, comm, pdu, list, vb, id;
  int32_t version, a, b;
  uint8_t type;

  if (!get(&r, T_SEQ, &msg) || !get_int(&msg, &version) || version != 1 ||
      !get(&msg, T_STR, &comm)) {
    return 0;
  }
  size_t comm_len = strlen(community);
  if (comm_len == 0 || (size_t)(comm.end - comm.p) != comm_len ||
      memcmp(comm.p, community, comm_len) != 0) {
    return 0;
  }
  if (!get_tlv(&msg, &type, &pdu) ||
      (type != T_GET && type != T_GETNEXT && type != T_GETBULK) ||
      !get(&pdu, T_INT, &id) || id.end - id.p > 4 || !get_int(&pdu, &a) ||
      !get_int(&pdu, &b) || !get(&pdu, T_SEQ, &list)) {
    return 0;
  }

  reader_t name[VARBINDS_MAX];
  int n = 0;
  bool too_many = false;
  while (list.p < list.end) {
    if (n == VARBINDS_MAX) {
      too_many = true;
      break;
    }
    if (!get(&list, T_SEQ, &vb) || !get(&vb, T_OID, &name[n])) {
      return 0;
    }
    n++;
  }

  writer_t w = {.p = buf, .end = buf + size};
  uint8_t *out_msg = open_seq(&w, T_SEQ);
  put_num(&w, T_INT, 1);
  put_raw(&w, T_STR, community, comm_len);
  uint8_t *out_pdu = open_seq(&w, T_RESPONSE);
  put_raw(&w, T_INT, id.p, id.end - id.p);
  uint8_t *error = w.p + 2;  // value of the error status
  put_num(&w, T_INT, 0);
  put_num(&w, T_INT, 0);
  uint8_t *out_list = open_seq(&w, T_SEQ);

  int single = type != T_GETBULK ? n : a < 0 ? 0 : a > n ? n : a;
  uint8_t pos[VARBINDS_MAX];  // GETBULK: object of the last round
  for (int k = 0; k < n && !too_many; k++) {
    int i = 0;
    if (type == T_GET) {
      while (i < OBJECTS && compare(name[k], i) != 0) i++;
    } else {
      while (i < OBJECTS && compare(name[k], i) >= 0) i++;
    }
    pos[k] = i;
    if (k < single) {
      put_varbind(&w, i, name[k], type == T_GET ? T_NO_OBJECT : T_END_OF_MIB);
    }
  }
  if (type != T_GETBULK && (w.full || too_many)) {
    w.p = out_list + 4;
    w.full = false;
    *error = 1;  // tooBig
  }
  if (type == T_GETBULK) {
    bool more = !too_many && single < n;
    for (int32_t round = 0; round < b && more && !w.full; round++) {
      more = false;
      for (int k = single; k < n && !w.full; k++) {
        uint8_t last[OID_MAX];
        reader_t prev = name[k];
        if (pos[k] == OBJECTS && round > 0) {
          prev.p = last;
          prev.end = last + object_oid(OBJECTS - 1, last);
        }
        put_varbind(&w, pos[k], prev, T_END_OF_MIB);
        if (pos[k] < OBJECTS) {
          pos[k]++;
          more = true;
        }
      }
    }
    w.full = false;  // a shorter answer is allowed
  }
  close_seq(&w, out_list);
  close_seq(&w, out_pdu);
  close_seq(&w, out_msg);
  return w.p - buf;
}

static void on_request(void *arg, struct udp_pcb *from, struct pbuf *p,
                       const ip_addr_t *addr, u16_t port) {
  if (p->len == p->tot_len) {  // requests are small, never in several pbufs
    struct pbuf *out = pbuf_alloc(PBUF_TRANSPORT, ANSWER_MAX, PBUF_RAM);
    if (out != NULL) {
      const uint8_t *data = p->payload;
      size_t len = answer((reader_t){.p = data, .end = data + p->len},
                          out->payload, ANSWER_MAX);
      if (len > 0) {
        pbuf_realloc(out, len);
        udp_sendto(from, out, addr, port);
      }
      pbuf_free(out);
    }
  }
  pbuf_free(p);
}

/* ---------- on and off ---------- */

typedef struct {
  struct tcpip_api_call_data call;
  const char *community;
} apply_t;

static err_t apply_in_lwip(struct tcpip_api_call_data *call) {
  const char *c = ((apply_t *)call)->community;
  strlcpy(community, c, sizeof(community));
  if (c[0] == '\0') {
    if (pcb != NULL) {
      udp_remove(pcb);
      pcb = NULL;
    }
    return ERR_OK;
  }
  if (pcb != NULL) {
    return ERR_OK;
  }
  pcb = udp_new_ip_type(IPADDR_TYPE_ANY);
  if (pcb == NULL) {
    return ERR_MEM;
  }
  err_t err = udp_bind(pcb, IP_ANY_TYPE, 161);
  if (err != ERR_OK) {
    udp_remove(pcb);
    pcb = NULL;
    return err;
  }
  udp_recv(pcb, on_request, NULL);
  return ERR_OK;
}

static bool apply(const char *c) {
  apply_t a = {.community = c};
  err_t err = tcpip_api_call(apply_in_lwip, &a.call);
  ESP_LOGI(TAG, "SNMP %s (%d)", c[0] ? "on" : "off", err);
  return err == ERR_OK;
}

bool ui_snmp_enabled(void) { return pcb != NULL; }

void ui_snmp_init(void) {
  char c[COMMUNITY_MAX + 1] = "", board[BOARD_NAME_SIZE];
  size_t len = sizeof(c);
  nvs_handle_t h;

  // both stay the same until the next start
  if (settings_get_hostname(host_name, sizeof(host_name)) != ESP_OK) {
    host_name[0] = '\0';
  }
  board_name_get(board);
  snprintf(description, sizeof(description), "Snapclient %s %s", board,
           esp_app_get_description()->version);

  if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
    return;
  }
  if (nvs_get_str(h, NVS_KEY, c, &len) == ESP_OK && c[0] != '\0') {
    apply(c);
  }
  nvs_close(h);
}

/* POST /api/snmp, body: the community, empty: off */
static esp_err_t snmp_handler(httpd_req_t *req) {
  char c[COMMUNITY_MAX + 1];
  nvs_handle_t h;

  if (require_http_auth(req) != ESP_OK) {
    return ESP_OK;
  }
  if (!ui_read_body(req, c, sizeof(c))) {
    return ESP_FAIL;
  }
  for (const char *p = c; *p; p++) {
    if (*p <= ' ' || *p > '~') {
      httpd_resp_set_status(req, "400 Bad Request");
      return httpd_resp_sendstr(req, "characters");
    }
  }
  esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
  if (err == ESP_OK) {
    err = nvs_set_str(h, NVS_KEY, c);
    if (err == ESP_OK) {
      err = nvs_commit(h);
    }
    nvs_close(h);
  }
  if (err != ESP_OK || !apply(c)) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_sendstr(req, "error");
  }
  return httpd_resp_sendstr(req, "ok");
}

void ui_snmp_register_handlers(httpd_handle_t server) {
  static const httpd_uri_t uri = {
      .uri = "/api/snmp", .method = HTTP_POST, .handler = snmp_handler};
  httpd_register_uri_handler(server, &uri);
}
