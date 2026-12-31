/*
 * Stereo pair over the Wi-Fi TSF.
 *
 * Boards on the same access point have TSF counters that follow the same
 * beacons. A leader reads its local time and the TSF back to back and sends
 * both with its offset to the server (server time = local + diff) to its
 * followers. A follower reads its own local time and TSF when a message
 * arrives, maps the leader's read moment onto its own clock through the TSF
 * and gets the offset it needs to play exactly like the leader. A line
 * fitted through the last points (offset and drift) replaces the follower's
 * own estimate in get_diff_to_server(). Without fresh points the follower
 * falls back to its own estimate. The transport delay doesn't matter: every
 * message carries its own read moment. Switching between the two clocks
 * slews the difference out slowly, so the player corrects it with single
 * frames instead of a hard resync.
 *
 * The TSF is only usable while Wi-Fi power save is off: in modem sleep the
 * station corrects it at the next beacon it wakes for. Points count only
 * after power save has been off for a while on both boards (playback).
 *
 * Pairing: the follower stores the id (STA MAC) of the leader it follows
 * (settings manager, NVS); a device is a leader because others follow it.
 * Devices are found through the snapserver's client list (JSON-RPC
 * Server.GetStatus via snapserver_rpc: IP, MAC, group), which also tells whether both are in
 * the same group. Everything else is TCP on one port: a device's listener
 * takes queries (QUERY -> INFO), follow requests (FOLLOW -> INFO) and
 * follower links (HELLO, then TIME from the leader and STATUS from the
 * follower). A device told to follow another leader leaves the old one with
 * a BYE that says where it went. No chains: a device with followers doesn't
 * follow, and a follower refuses followers.
 *
 * Access points: a follower on another access point than its leader pins
 * its station to the leader's BSSID (RAM only), but only while idle, since
 * the reconnect interrupts playback. If that doesn't connect in time it
 * unpins, reports it and keeps its own estimate.
 *
 * The pair task owns the listener and the links; the web server's requests
 * (discovery, add, remove) open their own short connections from the httpd
 * task. The snapcast netconn is not touched.
 */

#include "stereo_pair.h"

#if CONFIG_SNAPCLIENT_STEREO_PAIR

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "player.h"
#include "settings_manager.h"
#include "snapserver_rpc.h"
#include "wifi_interface.h"
#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
#include "eth_interface.h"
#endif

static const char *TAG = "PAIR";

#define PORT CONFIG_SNAPCLIENT_STEREO_PAIR_PORT
#define MAX_FOLLOWERS CONFIG_SNAPCLIENT_STEREO_PAIR_MAX_FOLLOWERS
#define KNOWN_FOLLOWERS (MAX_FOLLOWERS + 2)  // connected and recently gone
#define MAX_DEVICES 12                       // discovery results
#define MAX_CLIENTS 24                       // snapserver clients read

#define MAGIC 0x31305053u  // "SP01"
#define NAME_LEN 32
#define DAC_LEN STEREO_PAIR_DAC_LEN  // DAC name, as on the Device Info tab

#define TIME_INTERVAL_US 250000LL
#define STATUS_INTERVAL_US 1000000LL
#define LINK_TIMEOUT_US 4000000LL     // no message on a link: drop it
#define CONTROL_TIMEOUT_US 3000000LL  // accepted, no first message: drop it
// a leader in modem sleep misses the follower's ARP broadcasts after a
// reconnect: give the SYN retransmissions (and their ARP requests) time
#define CONNECT_TIMEOUT_US 6000000LL
#define SEARCH_INTERVAL_US 3000000LL  // follower without a link
#define REFUSED_RETRY_US 30000000LL
// a station in modem sleep answers a SYN only after its next wake-up
#define REQUEST_TIMEOUT_MS 1500
#define STEER_AFTER_US 1000000LL      // other AP for this long: move
#define STEER_TIMEOUT_US 30000000LL   // not on the leader's AP by then: give up
#define STEER_RETRY_US 600000000LL    // try the same AP again after 10 min
#define LOG_INTERVAL_US 10000000LL
#define AWAKE_SETTLE_US 1000000LL     // power save off this long: TSF usable
// both clocks estimate the same server time and normally differ by well
// under 1 ms; more means one of them is broken (seen: a leader whose time
// requests took 4 s): keep the own clock, like a board without a pair
#define LEADER_PLAUSIBLE_US 2000

// switching between the leader's clock and the own one: slew the
// difference out at this rate, ~11 single frame corrections per second at
// 44.1 kHz (the player manages up to one per chunk, ~870 µs/s); from this
// size on switch at once (the player resyncs hard at 2 ms)
#define SLEW_RATE_PPM 250
#define SLEW_MAX_US 1500
#define SLEW_STALE_US 1000000LL  // player not asking: nothing to slew

#define READ_TRIES 8
// points in the fit, 3 s at 4/s: after a restart the leader's estimate moves
// for a minute, and a longer line lags behind it; the points are good to a
// few µs, so 12 still average well
#define FIT_WINDOW 12
#define FIT_MIN_POINTS 8
#define FIT_MAX_AGE_US 2000000LL
#define STATUS_WINDOW 8     // points behind the reported median and rms
// a point this far from the fit is dropped (seen: single points ~800 µs off
// every few minutes, which tilted the line for 3 s); this many in a row are
// a real change of the leader's clock: the line starts over from them
#define OUTLIER_US 150
#define OUTLIER_RUN 3

#define TASK_STACK 3328  // measured peak 2.4 KB (ESP32), 2.6 KB (ESP32-S3)
#define TASK_PRIORITY 5

enum {
  MSG_QUERY = 1,    // -> INFO
  MSG_INFO = 2,
  MSG_FOLLOW = 3,   // follow this leader (or nobody) -> INFO
  MSG_HELLO = 10,   // follower -> leader, opens a link
  MSG_TIME = 11,    // leader -> follower
  MSG_STATUS = 12,  // follower -> leader
  MSG_BYE = 13,     // either way, before closing a link
};

// follower state (also reported to the leader and the web page)
enum {
  ST_UNPAIRED = 0,
  ST_SEARCHING,   // leader not found
  ST_CONNECTING,
  ST_WAITING,     // linked, no valid points (not both playing)
  ST_FOLLOWING,
  ST_STEERING,    // moving to the leader's access point
  ST_OTHER_AP,    // leader's access point not reachable, own estimate
  ST_NO_WIFI,     // leader or follower not on Wi-Fi, own estimate
  ST_REFUSED,     // leader refused the link
  ST_MOVE_IDLE,   // on another access point, moves there once idle
  ST_DISAGREES,   // leader's clock more than 2 ms from the own, own estimate
  ST_COUNT
};

static const char *const stateNames[ST_COUNT] = {
    "unpaired", "searching", "connecting", "waiting",  "following",
    "steering", "other_ap",  "no_wifi",    "refused",  "move_when_idle",
    "leader_disagrees"};

// BYE reasons
enum {
  BYE_UNPAIRED = 1,     // follower left, or the leader removed it
  BYE_MOVED = 2,        // follower now follows another leader
  BYE_IS_FOLLOWER = 3,  // leader refuses: it follows someone itself
  BYE_FULL = 4,         // leader refuses: no free link
};

// FOLLOW results
enum {
  RES_OK = 0,
  RES_HAS_FOLLOWERS = 1,
  RES_SELF = 2,
  RES_STORE_FAILED = 3,
  RES_NOT_YOUR_FOLLOWER = 4,
};

typedef struct __attribute__((packed)) {
  uint32_t magic;
  uint8_t type;
  uint8_t len;  // whole message
  uint16_t seq;
} hdr_t;

typedef struct __attribute__((packed)) {
  hdr_t h;
  uint8_t id[6];
  uint8_t leader[6];  // zero: follows nobody
  uint8_t bssid[6];   // zero: not on Wi-Fi
  uint8_t followers;  // connected followers
  uint8_t state;      // follower state
  uint8_t result;     // reply to FOLLOW
  uint8_t pad;
  char name[NAME_LEN];
  char dac[DAC_LEN];  // added later: older firmware sends INFO without it
} info_msg_t;

typedef struct __attribute__((packed)) {
  hdr_t h;
  uint8_t target[6];
  uint8_t from[6];
  uint8_t leader[6];  // zero: stop following
  char leaderName[NAME_LEN];
} follow_msg_t;

typedef struct __attribute__((packed)) {
  hdr_t h;
  uint8_t id[6];
  char name[NAME_LEN];
  char dac[DAC_LEN];  // added later: older firmware sends HELLO without it
} hello_msg_t;

typedef struct __attribute__((packed)) {
  hdr_t h;
  uint32_t seq;
  int64_t local;  // leader esp_timer at the TSF read
  int64_t tsf;    // 0: leader not on Wi-Fi
  int64_t diff;   // leader's offset to the server at local
  uint8_t diffValid;
  uint8_t bssid[6];
  uint8_t channel;  // of the leader's AP
} time_msg_t;

typedef struct __attribute__((packed)) {
  hdr_t h;
  uint8_t state;
  int8_t rssi;
  uint8_t bssid[6];
  int32_t ownMinusLeader;  // µs, median over the last points
  int32_t rms;             // µs, newest points against the fit
  int32_t driftPpb;
  uint32_t lost;
  int32_t slew;            // µs still to slew out
} status_msg_t;

typedef struct __attribute__((packed)) {
  hdr_t h;
  uint8_t reason;
  uint8_t other[6];  // BYE_MOVED: the new leader
  char otherName[NAME_LEN];
} bye_msg_t;

#define RX_BUF 128  // > largest message (INFO, 74 B)
_Static_assert(sizeof(info_msg_t) <= RX_BUF && sizeof(hello_msg_t) <= RX_BUF,
               "pair message larger than RX_BUF");

typedef struct {
  int sock;  // -1: not connected
  uint8_t rx[RX_BUF];
  int rxLen;
  int64_t lastRx;
} link_t;

// a follower as the leader sees it
typedef struct {
  bool used;
  link_t link;
  uint8_t id[6];
  char name[NAME_LEN];
  uint32_t ip;
  status_msg_t status;
  bool haveStatus;
  uint8_t goneReason;  // why it left (0: connection lost)
  char goneTo[NAME_LEN];
  int64_t since;  // connected or gone
  char dac[DAC_LEN];
} follower_t;

typedef struct {
  uint8_t id[6];
  uint8_t leader[6];
  uint8_t bssid[6];
  uint32_t ip;
  bool pairSupport;  // answered on the pair port
  bool sameGroup;
  uint8_t followers;
  uint8_t state;
  char name[NAME_LEN];
  char dac[DAC_LEN];  // empty: older firmware
} device_t;

typedef struct {
  uint32_t ip;
  uint8_t mac[6];
  bool connected;
  bool esp;
  int group;
  char name[NAME_LEN];  // host name
} srv_client_t;

static const uint8_t zeroId[6] = {0};
static const char *ownDac = "";  // stereo_pair_set_dac()

// --- state shared with the web server, under stateLock ---------------------
static SemaphoreHandle_t stateLock;
static SemaphoreHandle_t webLock;  // one web request at a time
static SemaphoreHandle_t leaveDone;
static volatile bool leaveRequested;

static uint8_t ownId[6];
static uint8_t leaderId[6];  // zero: not paired
static char leaderName[NAME_LEN];
static uint32_t leaderIp;
static int state = ST_UNPAIRED;
static follower_t followers[KNOWN_FOLLOWERS];
static device_t devices[MAX_DEVICES];
static int nDevices;
static int32_t lastOwnMinus, lastRms, lastDriftPpb;
static uint32_t lostCount;
static uint32_t outlierCount;  // points dropped as outliers
static uint8_t steerFailedBssid[6];
static uint8_t removingId[6];  // follower the web page is removing

// --- fit, read by the player through get_diff_to_server() ------------------
static portMUX_TYPE fitMux = portMUX_INITIALIZER_UNLOCKED;
static bool fitValid = false;
static int64_t fitT0 = 0;    // local time the fit is anchored at
static int64_t fitOff = 0;   // offset to the server at fitT0
static double fitSlope = 0;  // offset change per µs of local time
static int64_t fitTime = 0;  // local time of the newest point
// slew between the clocks (under fitMux)
static bool outLeader;       // last answer came from the leader's clock
static int64_t outValue;     // last answer
static int64_t outAt;        // its time, 0: none yet
static int64_t slewOff;      // difference left at slewAt
static int64_t slewAt;

static void lock(void) { xSemaphoreTake(stateLock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(stateLock); }

static void id_to_str(const uint8_t id[6], char out[SETTINGS_PAIR_ID_LEN]) {
  snprintf(out, SETTINGS_PAIR_ID_LEN, "%02x%02x%02x%02x%02x%02x", id[0], id[1],
           id[2], id[3], id[4], id[5]);
}

static bool id_from_str(const char *s, uint8_t id[6]) {
  if (s == NULL || strlen(s) != 12) {
    return false;
  }
  for (int i = 0; i < 6; i++) {
    unsigned v;
    if (sscanf(s + 2 * i, "%2x", &v) != 1) {
      return false;
    }
    id[i] = (uint8_t)v;
  }
  return true;
}

static bool is_zero(const uint8_t id[6]) {
  return memcmp(id, zeroId, 6) == 0;
}

static void own_name(char name[NAME_LEN]) {
  if (settings_get_hostname(name, NAME_LEN) != ESP_OK) {
    name[0] = '\0';
  }
}

static bool own_bssid(uint8_t bssid[6], int8_t *rssi) {
  wifi_ap_record_t ap;
  if (!wifi_get_ap_record(&ap)) {
    memset(bssid, 0, 6);
    return false;
  }
  memcpy(bssid, ap.bssid, 6);
  if (rssi) {
    *rssi = ap.rssi;
  }
  return true;
}

static bool have_ip(void) {
  esp_netif_ip_info_t ip;
  if (wifi_get_ip(&ip) && ip.ip.addr != 0) {
    return true;
  }
#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
  if (eth_get_ip(&ip) && ip.ip.addr != 0) {
    return true;
  }
#endif
  return false;
}

/**
 * Reads local time and TSF back to back, keeps the try with the shortest
 * read span. Returns that span in µs, or -1 without a TSF (not associated).
 */
static int32_t read_pair(int64_t *local, int64_t *tsf) {
  int32_t best = INT32_MAX;
  uint8_t bssid[6];

  if (!own_bssid(bssid, NULL)) {
    return -1;
  }
  for (int i = 0; i < READ_TRIES; i++) {
    int64_t a = esp_timer_get_time();
    int64_t t = esp_wifi_get_tsf_time(WIFI_IF_STA);
    int64_t b = esp_timer_get_time();

    if (t == 0) {
      return -1;
    }
    if ((int32_t)(b - a) < best) {
      best = (int32_t)(b - a);
      *local = a + (b - a) / 2;
      *tsf = t;
    }
    if (best <= 2) {
      break;
    }
  }

  return best;
}

/**
 * In modem sleep the station wakes for beacons only and its TSF is corrected
 * at the next beacon: reads are off by up to a beacon interval (~100 ms).
 * The TSF is usable once power save has been off for a while, i.e. during
 * playback.
 */
static bool tsf_usable(int64_t now) {
  static int64_t awakeSince;
  wifi_ps_type_t ps;

  if (esp_wifi_get_ps(&ps) != ESP_OK || ps != WIFI_PS_NONE) {
    awakeSince = 0;
    return false;
  }
  if (awakeSince == 0) {
    awakeSince = now;
  }
  return now - awakeSince >= AWAKE_SETTLE_US;
}

static int cmp_i32(const void *a, const void *b) {
  int32_t x = *(const int32_t *)a, y = *(const int32_t *)b;
  return (x > y) - (x < y);
}

static void hdr_init(hdr_t *h, uint8_t type, size_t len, uint16_t seq) {
  h->magic = MAGIC;
  h->type = type;
  h->len = (uint8_t)len;
  h->seq = seq;
}

// --- sockets ----------------------------------------------------------------

static void set_nonblocking(int s, bool on) {
  int fl = fcntl(s, F_GETFL, 0);
  fcntl(s, F_SETFL, on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
}

static void link_close(link_t *l) {
  if (l->sock >= 0) {
    shutdown(l->sock, SHUT_RDWR);
    close(l->sock);
  }
  l->sock = -1;
  l->rxLen = 0;
}

static bool link_send(link_t *l, const void *msg, size_t len) {
  if (l->sock < 0) {
    return false;
  }
  int n = send(l->sock, msg, len, MSG_DONTWAIT);
  // a full send buffer drops this message: the link is stalled, the timeout
  // closes it if it stays that way
  return n == (int)len;
}

static void link_bye(link_t *l, uint8_t reason, const uint8_t other[6],
                     const char *otherName) {
  bye_msg_t b = {0};
  hdr_init(&b.h, MSG_BYE, sizeof(b), 0);
  b.reason = reason;
  if (other) {
    memcpy(b.other, other, 6);
  }
  if (otherName) {
    strlcpy(b.otherName, otherName, NAME_LEN);
  }
  link_send(l, &b, sizeof(b));
  link_close(l);
}

/**
 * Reads what arrived on a link. Returns the type of a complete message (in
 * msg), 0 if none is complete yet, -1 if the link is gone.
 */
static int link_recv(link_t *l, void *msg, size_t msgSize) {
  int n = 0;
  if (l->rxLen < RX_BUF) {
    n = recv(l->sock, l->rx + l->rxLen, RX_BUF - l->rxLen, MSG_DONTWAIT);
    if (n == 0) {
      return -1;
    }
  }
  if (n < 0) {
    if (errno != EAGAIN && errno != EWOULDBLOCK) {
      return -1;
    }
    n = 0;
  }
  l->rxLen += n;
  if (l->rxLen < (int)sizeof(hdr_t)) {
    return 0;
  }
  hdr_t h;
  memcpy(&h, l->rx, sizeof(h));
  if (h.magic != MAGIC || h.len < sizeof(hdr_t) || h.len > RX_BUF) {
    return -1;
  }
  if (l->rxLen < h.len) {
    return 0;
  }
  memset(msg, 0, msgSize);
  memcpy(msg, l->rx, h.len < msgSize ? h.len : msgSize);
  l->rxLen -= h.len;
  memmove(l->rx, l->rx + h.len, l->rxLen);
  l->lastRx = esp_timer_get_time();

  return h.type;
}

/**
 * Connects with a timeout; returns a blocking socket with send and receive
 * timeouts, or -1.
 */
static int tcp_open(uint32_t ip, uint16_t port, int timeoutMs) {
  int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s < 0) {
    return -1;
  }
  set_nonblocking(s, true);
  struct sockaddr_in to = {0};
  to.sin_family = AF_INET;
  to.sin_port = htons(port);
  to.sin_addr.s_addr = ip;
  int r = connect(s, (struct sockaddr *)&to, sizeof(to));
  if (r != 0) {
    if (errno != EINPROGRESS) {
      close(s);
      return -1;
    }
    fd_set wr;
    FD_ZERO(&wr);
    FD_SET(s, &wr);
    struct timeval tv = {.tv_sec = timeoutMs / 1000,
                         .tv_usec = (timeoutMs % 1000) * 1000};
    int err = 0;
    socklen_t len = sizeof(err);
    if (select(s + 1, NULL, &wr, NULL, &tv) <= 0 ||
        getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
      close(s);
      return -1;
    }
  }
  set_nonblocking(s, false);
  struct timeval tv = {.tv_sec = timeoutMs / 1000,
                       .tv_usec = (timeoutMs % 1000) * 1000};
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  return s;
}

static bool recv_all(int s, void *buf, size_t len) {
  size_t got = 0;
  while (got < len) {
    int n = recv(s, (uint8_t *)buf + got, len - got, 0);
    if (n <= 0) {
      return false;
    }
    got += n;
  }
  return true;
}

/**
 * One request to a device's pair port, answered with INFO. Returns false
 * if the device doesn't answer (not running the pair, unreachable). INFO
 * from older firmware is shorter (no DAC): that field stays empty. Newer
 * firmware may send more than we know; the rest is dropped.
 */
static bool request(uint32_t ip, const void *msg, size_t len,
                    info_msg_t *reply) {
  memset(reply, 0, sizeof(*reply));
  int s = tcp_open(ip, PORT, REQUEST_TIMEOUT_MS);
  if (s < 0) {
    return false;
  }
  bool ok = send(s, msg, len, 0) == (int)len &&
            recv_all(s, &reply->h, sizeof(hdr_t)) && reply->h.magic == MAGIC &&
            reply->h.type == MSG_INFO &&
            reply->h.len >= offsetof(info_msg_t, dac);
  if (ok) {
    size_t want = reply->h.len < sizeof(*reply) ? reply->h.len : sizeof(*reply);
    ok = recv_all(s, (uint8_t *)reply + sizeof(hdr_t), want - sizeof(hdr_t));
  }
  shutdown(s, SHUT_RDWR);
  close(s);
  reply->name[NAME_LEN - 1] = '\0';
  reply->dac[DAC_LEN - 1] = '\0';
  return ok;
}

// --- snapserver client list -------------------------------------------------

/*
 * Picks each client's IP, MAC, host name, OS, connected flag and group from
 * the server's status (snapserver_rpc: streamed, the response isn't kept).
 */
typedef struct {
  srv_client_t cur;
  srv_client_t *out;
  int max, n;
} clients_t;

// "aa:bb:cc:dd:ee:ff" -> mac; leaves mac alone if it doesn't parse. Not
// sscanf(): its 1.1 KB of stack would set the pair task's peak.
static void parse_mac(const char *v, uint8_t *mac) {
  uint8_t m[6];
  for (int i = 0; i < 6; i++) {
    int n = 0;
    for (int d = 0; d < 2; d++, v++) {
      char ch = *v;
      int x = (ch >= '0' && ch <= '9')   ? ch - '0'
              : (ch >= 'a' && ch <= 'f') ? ch - 'a' + 10
              : (ch >= 'A' && ch <= 'F') ? ch - 'A' + 10
                                         : -1;
      if (x < 0) {
        return;
      }
      n = n * 16 + x;
    }
    m[i] = (uint8_t)n;
    if (i < 5 && *v++ != ':') {
      return;
    }
  }
  memcpy(mac, m, 6);
}

static void clients_cb(const srpc_scan_t *s, srpc_kind_t kind, const char *v,
                       void *ctx) {
  clients_t *o = ctx;
  srv_client_t *c = &o->cur;

  if (kind == SRPC_OBJECT_START) {
    if (srpc_path_is(s, "server.groups.*.clients.*")) {
      memset(c, 0, sizeof(*c));
      c->group = srpc_index(s, 0);
    }
  } else if (kind == SRPC_OBJECT_END) {
    if (srpc_path_is(s, "server.groups.*.clients.*") && o->n < o->max) {
      o->out[o->n++] = *c;
    }
  } else if (kind == SRPC_BOOL) {
    if (srpc_path_is(s, "server.groups.*.clients.*.connected")) {
      c->connected = strcmp(v, "true") == 0;
    }
  } else if (kind == SRPC_STRING) {
    if (srpc_path_is(s, "server.groups.*.clients.*.host.ip")) {
      const char *v4 = strrchr(v, ':');  // "::ffff:a.b.c.d"
      v4 = v4 ? v4 + 1 : v;
      struct in_addr a;
      // inet_aton() also takes a plain number, like the end of "fe80::5088"
      if (strchr(v4, '.') && inet_aton(v4, &a)) {
        c->ip = a.s_addr;
      }
    } else if (srpc_path_is(s, "server.groups.*.clients.*.host.mac")) {
      parse_mac(v, c->mac);
    } else if (srpc_path_is(s, "server.groups.*.clients.*.host.name")) {
      strlcpy(c->name, v, NAME_LEN);
    } else if (srpc_path_is(s, "server.groups.*.clients.*.host.os")) {
      c->esp = strcmp(v, "esp32") == 0;
    }
  }
}

/** The server's clients, or -1 if the server can't be asked. */
static int server_clients(srv_client_t *out, int max) {
  clients_t o = {.out = out, .max = max};
  if (srpc_server_get_status(clients_cb, &o, NULL) != ESP_OK) {
    return -1;
  }
  return o.n;
}

// --- follower ---------------------------------------------------------------

static link_t up = {.sock = -1};  // link to the leader
static bool upConnecting;
static int64_t upStarted;
static int64_t nextSearch;
static int64_t lastStatus;
static uint32_t lastSeq;
static int64_t px[FIT_WINDOW], py[FIT_WINDOW];
static int nPts, head;
static int32_t ownMinus[STATUS_WINDOW], resid[STATUS_WINDOW];
static int nStat, statHead;
static int64_t runX[OUTLIER_RUN], runY[OUTLIER_RUN];  // outliers in a row
static int nRun;
static int64_t mismatchSince;
static uint8_t steerTarget[6];
static int64_t steerDeadline;
static int64_t steerRetryAt;
static bool steering;  // pinned to the leader's AP, waiting to be there
static bool pinned;
static int64_t offAirSince;  // pinned but not associated since

static bool leader_fit(int64_t now, int64_t *diff) {
  bool valid;
  int64_t t0, off, at;
  double slope;

  portENTER_CRITICAL(&fitMux);
  valid = fitValid;
  t0 = fitT0;
  off = fitOff;
  slope = fitSlope;
  at = fitTime;
  portEXIT_CRITICAL(&fitMux);

  if (!valid || (now - at > FIT_MAX_AGE_US)) {
    return false;
  }
  *diff = off + (int64_t)llround(slope * (double)(now - t0));
  return true;
}

static int64_t slew_left(int64_t now) {
  int64_t done = (now - slewAt) * SLEW_RATE_PPM / 1000000;
  if (slewOff > 0) {
    return slewOff > done ? slewOff - done : 0;
  }
  return -slewOff > done ? slewOff + done : 0;
}

/**
 * The override of get_diff_to_server(): the leader's clock while the fit
 * is valid, the own one otherwise. A switch between the two while the
 * player is running slews the difference out instead of jumping.
 */
static bool pair_diff(int64_t now, int64_t *diff) {
  int64_t target;
  bool fromLeader = leader_fit(now, &target);

  if (!fromLeader && get_own_diff_to_server(&target, now) != 0) {
    return false;
  }

  portENTER_CRITICAL(&fitMux);
  if (outAt == 0 || now - outAt > SLEW_STALE_US) {
    slewOff = 0;  // the player isn't running: nothing to keep continuous
  } else if (fromLeader != outLeader) {
    int64_t d = outValue - target;
    slewOff = (d > SLEW_MAX_US || d < -SLEW_MAX_US) ? 0 : d;
    slewAt = now;
  }
  int64_t out = target + slew_left(now);
  outLeader = fromLeader;
  outValue = out;
  outAt = now;
  portEXIT_CRITICAL(&fitMux);

  *diff = out;
  return true;
}

static int32_t slew_now(void) {
  int64_t now = esp_timer_get_time();
  portENTER_CRITICAL(&fitMux);
  int64_t left = slew_left(now);
  portEXIT_CRITICAL(&fitMux);
  return (int32_t)left;
}

static void fit_reset(void) {
  portENTER_CRITICAL(&fitMux);
  fitValid = false;
  portEXIT_CRITICAL(&fitMux);
  nPts = 0;
  head = 0;
  nStat = 0;
  statHead = 0;
  nRun = 0;
}

/**
 * Checks a new point against the current line. Returns false for a single
 * outlier (drop it). After OUTLIER_RUN outliers in a row the line starts
 * over from them, and the old line stays in use until the new one has
 * enough points.
 */
static bool point_fits(int64_t x, int64_t y) {
  if (nPts < FIT_MIN_POINTS) {
    nRun = 0;
    return true;
  }
  portENTER_CRITICAL(&fitMux);
  int64_t pred = fitOff + (int64_t)llround(fitSlope * (double)(x - fitT0));
  portEXIT_CRITICAL(&fitMux);
  int64_t dev = y - pred;
  if (llabs(dev) <= OUTLIER_US) {
    nRun = 0;
    return true;
  }
  runX[nRun] = x;
  runY[nRun] = y;
  nRun++;
  if (nRun < OUTLIER_RUN) {
    lock();
    outlierCount++;
    unlock();
    ESP_LOGD(TAG, "point %" PRId64 " us off the fit, dropped", dev);
    return false;
  }
  ESP_LOGI(TAG, "leader's clock moved %" PRId64 " us, new fit", dev);
  lock();
  outlierCount -= OUTLIER_RUN - 1;  // not outliers after all
  unlock();
  for (int i = 0; i < nRun - 1; i++) {  // the newest is added by the caller
    px[i] = runX[i];
    py[i] = runY[i];
  }
  nPts = nRun - 1;
  head = nPts;
  nRun = 0;
  portENTER_CRITICAL(&fitMux);
  fitTime = esp_timer_get_time();  // keep the old line until the new one
  portEXIT_CRITICAL(&fitMux);
  return true;
}

static void set_state(int s) {
  if (s == state) {
    return;
  }
  ESP_LOGI(TAG, "%s -> %s", stateNames[state], stateNames[s]);
  lock();
  state = s;
  unlock();
  if (s != ST_FOLLOWING) {
    fit_reset();
  }
}

static void unpin(void) {
  if (pinned) {
    wifi_pin_bssid(NULL, 0);
    pinned = false;
  }
  steering = false;
  mismatchSince = 0;
}

static void up_close(void) {
  link_close(&up);
  upConnecting = false;
}

static void up_connect(void) {
  up.sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (up.sock < 0) {
    ESP_LOGW(TAG, "no socket for the leader link");
    return;
  }
  set_nonblocking(up.sock, true);
  int one = 1;
  setsockopt(up.sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  struct sockaddr_in to = {0};
  to.sin_family = AF_INET;
  to.sin_port = htons(PORT);
  to.sin_addr.s_addr = leaderIp;
  int r = connect(up.sock, (struct sockaddr *)&to, sizeof(to));
  if (r != 0 && errno != EINPROGRESS) {
    up_close();
    return;
  }
  upConnecting = true;
  upStarted = esp_timer_get_time();
  up.rxLen = 0;
  set_state(ST_CONNECTING);
}

static void up_connected(void) {
  int err = 0;
  socklen_t len = sizeof(err);
  getsockopt(up.sock, SOL_SOCKET, SO_ERROR, &err, &len);
  upConnecting = false;
  if (err != 0) {
    ESP_LOGW(TAG, "leader " IPSTR " not reachable (%d)",
             IP2STR((esp_ip4_addr_t *)&leaderIp), err);
    up_close();
    leaderIp = 0;  // ask the server again
    set_state(ST_SEARCHING);
    return;
  }
  hello_msg_t h = {0};
  hdr_init(&h.h, MSG_HELLO, sizeof(h), 0);
  memcpy(h.id, ownId, 6);
  own_name(h.name);
  strlcpy(h.dac, ownDac, DAC_LEN);
  link_send(&up, &h, sizeof(h));
  up.lastRx = esp_timer_get_time();
  lastSeq = 0;
  ESP_LOGI(TAG, "linked to leader %s (" IPSTR ")", leaderName,
           IP2STR((esp_ip4_addr_t *)&leaderIp));
  set_state(ST_WAITING);
}

/** Leader's IP from the server's client list (by its MAC). */
static void find_leader(void) {
  srv_client_t *c = calloc(MAX_CLIENTS, sizeof(srv_client_t));
  if (c == NULL) {
    return;
  }
  int n = server_clients(c, MAX_CLIENTS);
  for (int i = 0; i < n; i++) {
    if (memcmp(c[i].mac, leaderId, 6) == 0 && c[i].connected && c[i].ip) {
      lock();
      leaderIp = c[i].ip;
      if (leaderName[0] == '\0') {
        strlcpy(leaderName, c[i].name, NAME_LEN);
      }
      unlock();
      ESP_LOGI(TAG, "leader is at " IPSTR,
               IP2STR((esp_ip4_addr_t *)&leaderIp));
      break;
    }
  }
  free(c);
}

/**
 * The leader's access point differs from ours: after a while, and only
 * while idle (the reconnect interrupts playback), move there, unless that
 * failed recently.
 */
static void steer_check(const uint8_t leaderBssid[6], uint8_t channel,
                        const uint8_t mine[6], int64_t now) {
  if (memcmp(leaderBssid, mine, 6) == 0) {
    mismatchSince = 0;
    if (state == ST_STEERING || state == ST_OTHER_AP ||
        state == ST_MOVE_IDLE) {
      ESP_LOGI(TAG, "on the leader's access point " MACSTR,
               MAC2STR(leaderBssid));
      set_state(ST_WAITING);
    }
    return;
  }
  if (steering && memcmp(steerTarget, leaderBssid, 6) == 0) {
    return;  // steer_tick() watches it
  }
  if (memcmp(steerFailedBssid, leaderBssid, 6) == 0 && now < steerRetryAt) {
    set_state(ST_OTHER_AP);
    return;
  }
  if (mismatchSince == 0) {
    mismatchSince = now;
  }
  if (wifi_playback_active()) {
    set_state(ST_MOVE_IDLE);
    return;
  }
  if (now - mismatchSince < STEER_AFTER_US) {
    return;
  }
  ESP_LOGI(TAG, "leader is on " MACSTR ", we are on " MACSTR ": moving",
           MAC2STR(leaderBssid), MAC2STR(mine));
  memcpy(steerTarget, leaderBssid, 6);
  steerDeadline = now + STEER_TIMEOUT_US;
  if (wifi_pin_bssid(leaderBssid, channel) == ESP_OK) {
    pinned = true;
    steering = true;
    set_state(ST_STEERING);
  } else {
    memcpy(steerFailedBssid, leaderBssid, 6);
    steerRetryAt = now + STEER_RETRY_US;
    set_state(ST_OTHER_AP);
  }
}

static void steer_tick(int64_t now) {
  uint8_t mine[6];
  bool onAir = own_bssid(mine, NULL);

  // pinned to an AP that went away: the station would retry only that one
  if (pinned && !steering) {
    if (onAir) {
      offAirSince = 0;
    } else if (offAirSince == 0) {
      offAirSince = now;
    } else if (now - offAirSince > STEER_TIMEOUT_US) {
      ESP_LOGW(TAG, "leader's access point gone, joining any");
      unpin();
      offAirSince = 0;
    }
  }
  if (!steering) {
    return;
  }
  if (onAir && memcmp(mine, steerTarget, 6) == 0 && have_ip()) {
    ESP_LOGI(TAG, "moved to the leader's access point " MACSTR,
             MAC2STR(steerTarget));
    steering = false;
    offAirSince = 0;
    if (state == ST_STEERING) {
      set_state(ST_WAITING);
    }
    return;
  }
  if (now > steerDeadline) {
    ESP_LOGW(TAG, "leader's access point " MACSTR " not reachable, staying "
             "on our own estimate", MAC2STR(steerTarget));
    unpin();
    lock();
    memcpy(steerFailedBssid, steerTarget, 6);
    unlock();
    steerRetryAt = now + STEER_RETRY_US;
    set_state(ST_OTHER_AP);
  }
}

static void on_time(const time_msg_t *m, int64_t now) {
  int64_t local = 0, tsf = 0;

  if (lastSeq != 0 && m->seq > lastSeq + 1) {
    lostCount += m->seq - lastSeq - 1;
  }
  lastSeq = m->seq;

  uint8_t mine[6];
  bool onWifi = own_bssid(mine, NULL);
  if (m->tsf == 0 || is_zero(m->bssid) || (!onWifi && !steering)) {
    set_state(ST_NO_WIFI);
    return;
  }
  if (onWifi) {
    steer_check(m->bssid, m->channel, mine, now);
  }
  if (steering || state == ST_OTHER_AP || state == ST_MOVE_IDLE) {
    return;
  }
  if (state == ST_NO_WIFI || state == ST_STEERING) {
    set_state(ST_WAITING);
  }
  // the leader marks its points invalid while its TSF isn't usable
  if (!m->diffValid || !tsf_usable(now)) {
    set_state(ST_WAITING);
    return;
  }
  int32_t span = read_pair(&local, &tsf);
  if (span < 0) {
    return;
  }

  // follower local time at the leader's read, and the offset the follower
  // needs to play like the leader
  int64_t lf = local - (tsf - m->tsf);
  int64_t y = m->local + m->diff - lf;

  bool ownFull = false;
  int64_t own = 0;
  latency_buffer_full(&ownFull);
  if (ownFull && get_own_diff_to_server(&own, lf) == 0 &&
      llabs(own - y) > LEADER_PLAUSIBLE_US) {
    if (state != ST_DISAGREES) {
      ESP_LOGW(TAG, "leader's clock is %" PRId64 " us from ours, not following",
               own - y);
    }
    lock();
    lastOwnMinus = (int32_t)(own - y);
    unlock();
    set_state(ST_DISAGREES);
    return;
  }
  if (state == ST_DISAGREES) {
    set_state(ST_WAITING);
  }

  if (!point_fits(lf, y)) {
    return;
  }
  px[head] = lf;
  py[head] = y;
  head = (head + 1) % FIT_WINDOW;
  if (nPts < FIT_WINDOW) {
    nPts++;
  }
  if (nPts < FIT_MIN_POINTS) {
    return;
  }

  double sx = 0, sy = 0, sxx = 0, sxy = 0;
  for (int i = 0; i < nPts; i++) {
    double x = (double)(px[i] - lf);
    double yy = (double)(py[i] - y);
    sx += x;
    sy += yy;
    sxx += x * x;
    sxy += x * yy;
  }
  double den = nPts * sxx - sx * sx;
  double slope = (den != 0) ? (nPts * sxy - sx * sy) / den : 0;
  double icpt = (sy - slope * sx) / nPts;  // at x = 0, i.e. lf

  portENTER_CRITICAL(&fitMux);
  fitT0 = lf;
  fitOff = y + (int64_t)llround(icpt);
  fitSlope = slope;
  fitTime = esp_timer_get_time();
  fitValid = true;
  portEXIT_CRITICAL(&fitMux);

  if (state != ST_FOLLOWING) {
    ESP_LOGI(TAG, "following leader %s", leaderName);
    lock();
    state = ST_FOLLOWING;
    unlock();
  }

  get_own_diff_to_server(&own, lf);
  ownMinus[statHead] = (int32_t)(own - y);
  resid[statHead] = (int32_t)(-icpt);  // newest point against the fit
  statHead = (statHead + 1) % STATUS_WINDOW;
  if (nStat < STATUS_WINDOW) {
    nStat++;
  }
  lock();
  lastDriftPpb = (int32_t)llround(slope * 1e9);
  unlock();
}

static void send_status(int64_t now) {
  status_msg_t s = {0};
  // while disagreeing, on_time() keeps the last difference
  int32_t med = state == ST_DISAGREES ? lastOwnMinus : 0, rms = 0;

  if (nStat > 0) {
    int32_t v[STATUS_WINDOW];
    double rr = 0;
    memcpy(v, ownMinus, sizeof(int32_t) * nStat);
    qsort(v, nStat, sizeof(int32_t), cmp_i32);
    med = v[nStat / 2];
    for (int i = 0; i < nStat; i++) {
      rr += (double)resid[i] * resid[i];
    }
    rms = (int32_t)lround(sqrt(rr / nStat));
  }

  hdr_init(&s.h, MSG_STATUS, sizeof(s), 0);
  s.state = (uint8_t)state;
  own_bssid(s.bssid, &s.rssi);
  s.ownMinusLeader = med;
  s.rms = rms;
  s.slew = slew_now();
  lock();
  lastOwnMinus = med;
  lastRms = rms;
  s.driftPpb = lastDriftPpb;
  s.lost = lostCount;
  unlock();
  link_send(&up, &s, sizeof(s));
  lastStatus = now;
}

static void follower_tick(int64_t now) {
  if (is_zero(leaderId)) {
    return;
  }
  steer_tick(now);

  if (up.sock >= 0) {
    if (upConnecting) {
      if (now - upStarted > CONNECT_TIMEOUT_US) {
        ESP_LOGW(TAG, "leader " IPSTR " doesn't answer",
                 IP2STR((esp_ip4_addr_t *)&leaderIp));
        up_close();
        leaderIp = 0;
        set_state(ST_SEARCHING);
      }
      return;
    }
    if (now - up.lastRx > LINK_TIMEOUT_US && !steering) {
      ESP_LOGW(TAG, "leader lost, back to the own estimate");
      up_close();
      set_state(ST_SEARCHING);
      return;
    }
    if (now - lastStatus >= STATUS_INTERVAL_US) {
      send_status(now);
    }
    return;
  }

  // no link
  if (state == ST_REFUSED && now < nextSearch) {
    return;
  }
  if (steering) {
    set_state(ST_STEERING);
  } else if (state != ST_SEARCHING && state != ST_REFUSED) {
    set_state(ST_SEARCHING);
  }
  if (now < nextSearch || !have_ip()) {
    return;
  }
  nextSearch = now + SEARCH_INTERVAL_US;
  if (leaderIp == 0) {
    find_leader();  // blocks up to ~2 s; a follower has no links to serve
  }
  if (leaderIp != 0) {
    up_connect();
  }
}

static void up_receive(int64_t now) {
  union {
    hdr_t h;
    time_msg_t t;
    bye_msg_t b;
  } m;
  int type;

  while ((type = link_recv(&up, &m, sizeof(m))) > 0) {
    if (type == MSG_TIME) {
      on_time(&m.t, now);
    } else if (type == MSG_BYE) {
      ESP_LOGW(TAG, "leader closed the link (reason %u)", m.b.reason);
      up_close();
      if (m.b.reason == BYE_UNPAIRED) {
        lock();
        memset(leaderId, 0, 6);
        leaderName[0] = '\0';
        unlock();
        settings_set_pair_leader(NULL);
        unpin();
        set_state(ST_UNPAIRED);
      } else {
        nextSearch = now + REFUSED_RETRY_US;
        set_state(ST_REFUSED);
      }
      return;
    }
  }
  if (type < 0) {
    ESP_LOGW(TAG, "leader link closed");
    up_close();
    set_state(ST_SEARCHING);
    nextSearch = now + SEARCH_INTERVAL_US / 3;
  }
}

static int connected_followers(void) {
  int n = 0;
  for (int i = 0; i < KNOWN_FOLLOWERS; i++) {
    if (followers[i].used && followers[i].link.sock >= 0) {
      n++;
    }
  }
  return n;
}

/**
 * Follow this leader (zero: nobody). Leaves the old leader with a BYE that
 * says where we went.
 */
static int follow(const uint8_t newLeader[6], const char *name, uint32_t ip) {
  if (memcmp(newLeader, ownId, 6) == 0) {
    return RES_SELF;
  }
  if (!is_zero(newLeader) && connected_followers() > 0) {
    return RES_HAS_FOLLOWERS;
  }
  if (memcmp(newLeader, leaderId, 6) == 0) {
    return RES_OK;
  }
  char idStr[SETTINGS_PAIR_ID_LEN] = "";
  if (!is_zero(newLeader)) {
    id_to_str(newLeader, idStr);
  }
  if (settings_set_pair_leader(idStr) != ESP_OK) {
    return RES_STORE_FAILED;
  }
  if (up.sock >= 0) {
    link_bye(&up, is_zero(newLeader) ? BYE_UNPAIRED : BYE_MOVED, newLeader,
             name);
  }
  up_close();
  unpin();
  lock();
  memcpy(leaderId, newLeader, 6);
  strlcpy(leaderName, (name && !is_zero(newLeader)) ? name : "", NAME_LEN);
  leaderIp = ip;
  lostCount = 0;
  outlierCount = 0;
  memset(steerFailedBssid, 0, 6);
  unlock();
  steerRetryAt = 0;
  nextSearch = 0;
  if (is_zero(newLeader)) {
    ESP_LOGI(TAG, "not paired any more");
    set_state(ST_UNPAIRED);
  } else {
    ESP_LOGI(TAG, "now following %s (%s)", name, idStr);
    set_state(ST_SEARCHING);
  }
  return RES_OK;
}

// --- leader -----------------------------------------------------------------

static int listenSock = -1;
static link_t ctl = {.sock = -1};  // accepted, first message not yet read
static uint32_t ctlIp;
static int64_t nextTime;
static uint32_t timeSeq;

static void fill_info(info_msg_t *m, uint16_t seq, uint8_t result) {
  memset(m, 0, sizeof(*m));
  hdr_init(&m->h, MSG_INFO, sizeof(*m), seq);
  memcpy(m->id, ownId, 6);
  memcpy(m->leader, leaderId, 6);
  own_bssid(m->bssid, NULL);
  m->followers = (uint8_t)connected_followers();
  m->state = (uint8_t)state;
  m->result = result;
  own_name(m->name);
  strlcpy(m->dac, ownDac, DAC_LEN);
}

/** Slot for a follower: its old one, a free one or the oldest gone one. */
static follower_t *follower_slot(const uint8_t id[6]) {
  follower_t *freeSlot = NULL, *oldest = NULL;
  for (int i = 0; i < KNOWN_FOLLOWERS; i++) {
    follower_t *f = &followers[i];
    if (f->used && memcmp(f->id, id, 6) == 0) {
      return f;
    }
    if (!f->used && freeSlot == NULL) {
      freeSlot = f;
    }
    if (f->used && f->link.sock < 0 &&
        (oldest == NULL || f->since < oldest->since)) {
      oldest = f;
    }
  }
  return freeSlot ? freeSlot : oldest;
}

static void ctl_accept(int64_t now) {
  struct sockaddr_in from;
  socklen_t len = sizeof(from);
  int s = accept(listenSock, (struct sockaddr *)&from, &len);
  if (s < 0) {
    return;
  }
  set_nonblocking(s, true);
  int one = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  ctl.sock = s;
  ctl.rxLen = 0;
  ctl.lastRx = now;
  ctlIp = from.sin_addr.s_addr;
}

/** A follower's HELLO on the control connection: make it a link. */
static void ctl_hello(const hello_msg_t *h, int64_t now) {
  if (!is_zero(leaderId)) {
    link_bye(&ctl, BYE_IS_FOLLOWER, leaderId, leaderName);
    return;
  }
  follower_t *f = follower_slot(h->id);
  bool known = f != NULL && f->used && memcmp(f->id, h->id, 6) == 0;
  if (f == NULL ||
      (!(known && f->link.sock >= 0) && connected_followers() >= MAX_FOLLOWERS)) {
    link_bye(&ctl, BYE_FULL, NULL, NULL);
    return;
  }
  lock();
  link_close(&f->link);  // the same follower reconnecting
  memset(f, 0, sizeof(*f));
  f->used = true;
  f->link = ctl;
  f->link.lastRx = now;
  memcpy(f->id, h->id, 6);
  strlcpy(f->name, h->name, NAME_LEN);
  f->name[NAME_LEN - 1] = '\0';
  memcpy(f->dac, h->dac, DAC_LEN);  // zeros from older firmware
  f->dac[DAC_LEN - 1] = '\0';
  f->ip = ctlIp;
  f->since = now;
  unlock();
  ctl.sock = -1;
  ctl.rxLen = 0;
  ESP_LOGI(TAG, "follower %s linked (" IPSTR ")", f->name,
           IP2STR((esp_ip4_addr_t *)&f->ip));
  nextTime = 0;  // send a time message right away
}

static void ctl_receive(int64_t now) {
  union {
    hdr_t h;
    hello_msg_t hello;
    follow_msg_t follow;
  } m;
  int type = link_recv(&ctl, &m, sizeof(m));

  if (type == 0) {
    return;
  }
  if (type == MSG_HELLO) {
    ctl_hello(&m.hello, now);
    return;
  }
  info_msg_t r;
  if (type == MSG_QUERY) {
    fill_info(&r, m.h.seq, RES_OK);
    link_send(&ctl, &r, sizeof(r));
  } else if (type == MSG_FOLLOW && memcmp(m.follow.target, ownId, 6) == 0) {
    m.follow.leaderName[NAME_LEN - 1] = '\0';
    int res;
    if (is_zero(m.follow.leader) && !is_zero(leaderId) &&
        memcmp(m.follow.from, leaderId, 6) != 0) {
      res = RES_NOT_YOUR_FOLLOWER;  // only the own leader removes us
    } else {
      res = follow(m.follow.leader, m.follow.leaderName,
                   is_zero(m.follow.leader) ? 0 : ctlIp);
    }
    fill_info(&r, m.h.seq, (uint8_t)res);
    link_send(&ctl, &r, sizeof(r));
  }
  link_close(&ctl);
}

static void follower_gone(follower_t *f, uint8_t reason, const char *to,
                          int64_t now) {
  ESP_LOGI(TAG, "follower %s left (%s%s)", f->name,
           reason == BYE_MOVED ? "moved to " : (reason ? "unpaired" : "lost"),
           reason == BYE_MOVED ? to : "");
  link_close(&f->link);
  lock();
  if (reason == BYE_UNPAIRED && memcmp(f->id, removingId, 6) == 0) {
    // removed on this device's page: forget it rather than show it as gone
    f->used = false;
    memset(removingId, 0, 6);
  }
  f->goneReason = reason;
  strlcpy(f->goneTo, to ? to : "", NAME_LEN);
  f->since = now;
  unlock();
}

static void leader_receive(follower_t *f, int64_t now) {
  union {
    hdr_t h;
    status_msg_t status;
    bye_msg_t b;
  } m;
  int type;

  while ((type = link_recv(&f->link, &m, sizeof(m))) > 0) {
    if (type == MSG_STATUS) {
      lock();
      f->status = m.status;
      f->haveStatus = true;
      unlock();
    } else if (type == MSG_BYE) {
      m.b.otherName[NAME_LEN - 1] = '\0';
      follower_gone(f, m.b.reason, m.b.otherName, now);
      return;
    }
  }
  if (type < 0) {
    follower_gone(f, 0, NULL, now);
  }
}

static void leader_tick(int64_t now) {
  for (int i = 0; i < KNOWN_FOLLOWERS; i++) {
    follower_t *f = &followers[i];
    if (f->used && f->link.sock >= 0 && now - f->link.lastRx > LINK_TIMEOUT_US) {
      follower_gone(f, 0, NULL, now);
    }
  }
  if (now < nextTime) {
    return;
  }
  nextTime = now + TIME_INTERVAL_US;
  if (connected_followers() == 0) {
    return;
  }

  time_msg_t m = {0};
  hdr_init(&m.h, MSG_TIME, sizeof(m), 0);
  m.seq = ++timeSeq;
  int64_t local = 0, tsf = 0;
  wifi_ap_record_t ap;
  if (wifi_get_ap_record(&ap)) {
    m.channel = ap.primary;
  }
  if (read_pair(&local, &tsf) >= 0 && own_bssid(m.bssid, NULL)) {
    bool full = false;
    int64_t diff = 0;
    latency_buffer_full(&full);
    get_own_diff_to_server(&diff, local);
    m.local = local;
    m.tsf = tsf;
    m.diff = diff;
    m.diffValid = (full && diff != 0 && tsf_usable(now)) ? 1 : 0;
  }  // else: tsf 0 tells the follower we are not on Wi-Fi

  for (int i = 0; i < KNOWN_FOLLOWERS; i++) {
    follower_t *f = &followers[i];
    if (f->used && f->link.sock >= 0) {
      link_send(&f->link, &m, sizeof(m));
    }
  }
}

// --- task -------------------------------------------------------------------

static void log_tick(int64_t now) {
  static int64_t next;
  if (now < next) {
    return;
  }
  next = now + LOG_INTERVAL_US;
  if (!is_zero(leaderId)) {
    ESP_LOGI(TAG, "%s, leader %s, own-leader %" PRId32 " us, fit rms %" PRId32
             " us, drift %" PRId32 " ppb, slew %" PRId32 " us, lost %" PRIu32
             ", outliers %" PRIu32,
             stateNames[state], leaderName, lastOwnMinus, lastRms,
             lastDriftPpb, slew_now(), lostCount, outlierCount);
  }
  for (int i = 0; i < KNOWN_FOLLOWERS; i++) {
    follower_t *f = &followers[i];
    if (f->used && f->link.sock >= 0 && f->haveStatus) {
      ESP_LOGI(TAG, "follower %s %s, own-leader %" PRId32 " us, rms %" PRId32
               " us, slew %" PRId32 " us, %d dBm, lost %" PRIu32,
               f->name,
               stateNames[f->status.state < ST_COUNT ? f->status.state : 0],
               f->status.ownMinusLeader, f->status.rms, f->status.slew,
               f->status.rssi, f->status.lost);
    }
  }
}

static bool open_listener(void) {
  listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listenSock < 0) {
    return false;
  }
  int one = 1;
  setsockopt(listenSock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in me = {0};
  me.sin_family = AF_INET;
  me.sin_port = htons(PORT);
  me.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(listenSock, (struct sockaddr *)&me, sizeof(me)) != 0 ||
      listen(listenSock, 2) != 0) {
    close(listenSock);
    listenSock = -1;
    return false;
  }
  set_nonblocking(listenSock, true);
  return true;
}

static void pair_task(void *arg) {
  while (!have_ip()) {
    vTaskDelay(pdMS_TO_TICKS(500));
  }
  if (!open_listener()) {
    ESP_LOGE(TAG, "no socket, stereo pair off");
    vTaskDelete(NULL);
  }
  player_set_diff_override(pair_diff);
  ESP_LOGI(TAG, "ready on port %d, %s", PORT,
           is_zero(leaderId) ? "not following" : "following");

  while (1) {
    fd_set rd, wr;
    FD_ZERO(&rd);
    FD_ZERO(&wr);
    int maxFd = listenSock;
    // one control connection at a time; the rest waits in the backlog
    if (ctl.sock < 0) {
      FD_SET(listenSock, &rd);
    } else {
      FD_SET(ctl.sock, &rd);
      if (ctl.sock > maxFd) {
        maxFd = ctl.sock;
      }
    }
    if (up.sock >= 0) {
      if (upConnecting) {
        FD_SET(up.sock, &wr);
      } else {
        FD_SET(up.sock, &rd);
      }
      if (up.sock > maxFd) {
        maxFd = up.sock;
      }
    }
    for (int i = 0; i < KNOWN_FOLLOWERS; i++) {
      int s = followers[i].used ? followers[i].link.sock : -1;
      if (s >= 0) {
        FD_SET(s, &rd);
        if (s > maxFd) {
          maxFd = s;
        }
      }
    }
    // 50 ms while there is something to time (links, a pending
    // connection, a leader to look for); otherwise only once a second, so an
    // idle board without a pair stays in light sleep
    bool busy = !is_zero(leaderId) || connected_followers() > 0 ||
                ctl.sock >= 0 || leaveRequested;
    struct timeval tv = {.tv_sec = busy ? 0 : 1, .tv_usec = busy ? 50000 : 0};
    int n = select(maxFd + 1, &rd, &wr, NULL, &tv);
    int64_t now = esp_timer_get_time();

    if (n > 0) {
      if (ctl.sock < 0 && FD_ISSET(listenSock, &rd)) {
        ctl_accept(now);
      } else if (ctl.sock >= 0 && FD_ISSET(ctl.sock, &rd)) {
        ctl_receive(now);
      }
      if (up.sock >= 0) {
        if (upConnecting && FD_ISSET(up.sock, &wr)) {
          up_connected();
        } else if (!upConnecting && FD_ISSET(up.sock, &rd)) {
          up_receive(now);
        }
      }
      for (int i = 0; i < KNOWN_FOLLOWERS; i++) {
        follower_t *f = &followers[i];
        if (f->used && f->link.sock >= 0 && FD_ISSET(f->link.sock, &rd)) {
          leader_receive(f, now);
        }
      }
    }
    if (ctl.sock >= 0 && now - ctl.lastRx > CONTROL_TIMEOUT_US) {
      link_close(&ctl);
    }
    if (leaveRequested) {
      follow(zeroId, NULL, 0);
      leaveRequested = false;
      xSemaphoreGive(leaveDone);
    }

    follower_tick(now);
    leader_tick(now);
    log_tick(now);
  }
}

void stereo_pair_set_dac(const char *dac) { ownDac = dac != NULL ? dac : ""; }

void stereo_pair_start(void) {
  stateLock = xSemaphoreCreateMutex();
  webLock = xSemaphoreCreateMutex();
  leaveDone = xSemaphoreCreateBinary();
  esp_read_mac(ownId, ESP_MAC_WIFI_STA);

  char idStr[SETTINGS_PAIR_ID_LEN] = "";
  settings_get_pair_leader(idStr, sizeof(idStr));
  if (id_from_str(idStr, leaderId)) {
    state = ST_SEARCHING;
  } else {
    memset(leaderId, 0, 6);
  }
  for (int i = 0; i < KNOWN_FOLLOWERS; i++) {
    followers[i].link.sock = -1;
  }

  xTaskCreate(pair_task, "pair", TASK_STACK, NULL, TASK_PRIORITY, NULL);
}


// --- web server side --------------------------------------------------------

typedef struct {
  char *buf;
  size_t len, pos;
  bool overflow;
} out_t;

static void out(out_t *o, const char *fmt, ...) {
  if (o->overflow) {
    return;
  }
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(o->buf + o->pos, o->len - o->pos, fmt, ap);
  va_end(ap);
  if (n < 0 || (size_t)n >= o->len - o->pos) {
    o->overflow = true;
    return;
  }
  o->pos += n;
}

// a JSON string; names come from the server or other devices
static void out_str(out_t *o, const char *s) {
  out(o, "\"");
  if (!o->overflow) {
    size_t room = o->len - o->pos;
    size_t n = srpc_json_escape(o->buf + o->pos, room, s);
    if (n >= room) {
      o->overflow = true;
      return;
    }
    o->pos += n;
  }
  out(o, "\"");
}

static void out_id(out_t *o, const char *key, const uint8_t id[6]) {
  char s[SETTINGS_PAIR_ID_LEN] = "";
  if (!is_zero(id)) {
    id_to_str(id, s);
  }
  out(o, "\"%s\":\"%s\"", key, s);
}

static void out_bssid(out_t *o, const char *key, const uint8_t b[6]) {
  if (is_zero(b)) {
    out(o, "\"%s\":\"\"", key);
  } else {
    out(o, "\"%s\":\"" MACSTR "\"", key, MAC2STR(b));
  }
}

static const char *role_name(const uint8_t leader[6], int nFollowers) {
  return !is_zero(leader) ? "follower" : (nFollowers > 0 ? "leader" : "none");
}

static esp_err_t finish(out_t *o) {
  return o->overflow ? ESP_ERR_INVALID_SIZE : ESP_OK;
}

esp_err_t stereo_pair_state_json(char *buf, size_t len) {
  out_t o = {.buf = buf, .len = len};
  char name[NAME_LEN];
  uint8_t bssid[6];
  int8_t rssi = 0;
  bool onWifi = own_bssid(bssid, &rssi);
  int64_t now = esp_timer_get_time();

  if (stateLock == NULL) {
    return ESP_ERR_INVALID_STATE;
  }
  own_name(name);
  int32_t slew = slew_now();
  lock();
  out(&o, "{");
  out_id(&o, "id", ownId);
  out(&o, ",\"name\":");
  out_str(&o, name);
  out(&o, ",\"on_wifi\":%s,", onWifi ? "true" : "false");
  out_bssid(&o, "bssid", bssid);
  out(&o, ",\"rssi\":%d,\"followers_max\":%d", rssi, MAX_FOLLOWERS);
  out(&o, ",\"dac\":");
  out_str(&o, ownDac);
  out(&o, ",\"role\":\"%s\"", role_name(leaderId, connected_followers()));
  if (!is_zero(leaderId)) {
    out(&o, ",\"follower_state\":\"%s\",", stateNames[state]);
    out_id(&o, "leader", leaderId);
    out(&o, ",\"leader_name\":");
    out_str(&o, leaderName);
    out(&o, ",\"leader_ip\":\"" IPSTR "\"",
        IP2STR((esp_ip4_addr_t *)&leaderIp));
    out(&o, ",\"own_minus_leader_us\":%" PRId32 ",\"fit_rms_us\":%" PRId32
            ",\"drift_ppb\":%" PRId32 ",\"slew_us\":%" PRId32
            ",\"lost\":%" PRIu32 ",\"outliers\":%" PRIu32,
        lastOwnMinus, lastRms, lastDriftPpb, slew, lostCount, outlierCount);
  }
  out(&o, ",\"followers\":[");
  bool first = true;
  for (int i = 0; i < KNOWN_FOLLOWERS; i++) {
    follower_t *f = &followers[i];
    if (!f->used) {
      continue;
    }
    out(&o, "%s{", first ? "" : ",");
    first = false;
    out_id(&o, "id", f->id);
    out(&o, ",\"name\":");
    out_str(&o, f->name);
    out(&o, ",\"ip\":\"" IPSTR "\",\"connected\":%s,\"seconds\":%" PRId64,
        IP2STR((esp_ip4_addr_t *)&f->ip), f->link.sock >= 0 ? "true" : "false",
        (now - f->since) / 1000000);
    out(&o, ",\"dac\":");
    out_str(&o, f->dac);
    if (f->link.sock >= 0 && f->haveStatus) {
      uint8_t st = f->status.state < ST_COUNT ? f->status.state : 0;
      out(&o, ",\"follower_state\":\"%s\",\"same_ap\":%s,\"rssi\":%d,",
          stateNames[st],
          memcmp(f->status.bssid, bssid, 6) == 0 && onWifi ? "true" : "false",
          f->status.rssi);
      out_bssid(&o, "bssid", f->status.bssid);
      out(&o, ",\"own_minus_leader_us\":%" PRId32 ",\"fit_rms_us\":%" PRId32
              ",\"drift_ppb\":%" PRId32 ",\"slew_us\":%" PRId32
              ",\"lost\":%" PRIu32,
          f->status.ownMinusLeader, f->status.rms, f->status.driftPpb,
          f->status.slew, f->status.lost);
    } else if (f->link.sock < 0) {
      out(&o, ",\"gone\":\"%s\",\"gone_to\":",
          f->goneReason == BYE_MOVED      ? "moved"
          : f->goneReason == BYE_UNPAIRED ? "unpaired"
                                          : "lost");
      out_str(&o, f->goneTo);
    }
    out(&o, "}");
  }
  out(&o, "]}");
  unlock();
  return finish(&o);
}

/**
 * Asks the server for its clients, then each ESP32 client on the pair port
 * who it is. Fills devices[] (under the lock) and returns -1 if the server
 * can't be asked.
 */
static int discover(void) {
  srv_client_t *c = calloc(MAX_CLIENTS, sizeof(srv_client_t));
  if (c == NULL) {
    return -1;
  }
  int n = server_clients(c, MAX_CLIENTS);
  int ownGroup = -2;
  for (int i = 0; i < n; i++) {
    if (memcmp(c[i].mac, ownId, 6) == 0) {
      ownGroup = c[i].group;
    }
  }
  lock();
  nDevices = 0;
  unlock();
  for (int i = 0; i < n; i++) {
    if (!c[i].connected || !c[i].esp || c[i].ip == 0 ||
        memcmp(c[i].mac, ownId, 6) == 0) {
      continue;
    }
    device_t d = {0};
    hdr_t q;
    info_msg_t r;
    hdr_init(&q, MSG_QUERY, sizeof(q), 0);
    d.ip = c[i].ip;
    d.sameGroup = c[i].group == ownGroup;
    memcpy(d.id, c[i].mac, 6);
    strlcpy(d.name, c[i].name, NAME_LEN);  // until the device answers
    if (request(c[i].ip, &q, sizeof(q), &r)) {
      d.pairSupport = true;
      memcpy(d.id, r.id, 6);
      memcpy(d.leader, r.leader, 6);
      memcpy(d.bssid, r.bssid, 6);
      d.followers = r.followers;
      d.state = r.state < ST_COUNT ? r.state : 0;
      strlcpy(d.name, r.name, NAME_LEN);
      strlcpy(d.dac, r.dac, DAC_LEN);
    }
    lock();
    if (nDevices < MAX_DEVICES) {
      devices[nDevices++] = d;
    }
    unlock();
  }
  free(c);
  return n < 0 ? -1 : 0;
}

esp_err_t stereo_pair_discover_json(char *buf, size_t len) {
  if (webLock == NULL) {
    return ESP_ERR_INVALID_STATE;
  }
  xSemaphoreTake(webLock, portMAX_DELAY);
  int r = discover();
  xSemaphoreGive(webLock);

  out_t o = {.buf = buf, .len = len};
  uint8_t bssid[6];
  bool onWifi = own_bssid(bssid, NULL);
  lock();
  out(&o, "{\"server\":%s,\"devices\":[", r == 0 ? "true" : "false");
  for (int i = 0; i < nDevices; i++) {
    device_t *d = &devices[i];
    out(&o, "%s{", i ? "," : "");
    out_id(&o, "id", d->id);
    out(&o, ",\"name\":");
    out_str(&o, d->name);
    out(&o, ",\"ip\":\"" IPSTR "\",\"pair_support\":%s,\"same_group\":%s",
        IP2STR((esp_ip4_addr_t *)&d->ip), d->pairSupport ? "true" : "false",
        d->sameGroup ? "true" : "false");
    if (d->pairSupport) {
      out(&o, ",\"role\":\"%s\",", role_name(d->leader, d->followers));
      out_id(&o, "leader", d->leader);
      out(&o, ",\"followers\":%u,\"on_wifi\":%s,\"same_ap\":%s,", d->followers,
          is_zero(d->bssid) ? "false" : "true",
          onWifi && memcmp(d->bssid, bssid, 6) == 0 ? "true" : "false");
      out_bssid(&o, "bssid", d->bssid);
      // the leader's name for devices that follow another one
      const char *ln = "";
      for (int j = 0; j < nDevices; j++) {
        if (!is_zero(d->leader) && memcmp(devices[j].id, d->leader, 6) == 0) {
          ln = devices[j].name;
        }
      }
      out(&o, ",\"leader_name\":");
      out_str(&o, ln);
      out(&o, ",\"dac\":");
      out_str(&o, d->dac);
    }
    out(&o, "}");
  }
  out(&o, "]}");
  unlock();
  return finish(&o);
}

static const char *result_text(int res) {
  switch (res) {
    case RES_OK: return "ok";
    case RES_HAS_FOLLOWERS: return "it has followers of its own";
    case RES_SELF: return "a device can't follow itself";
    case RES_STORE_FAILED: return "it couldn't save the setting";
    case RES_NOT_YOUR_FOLLOWER: return "it follows another device";
    default: return "no answer";
  }
}

/** Sends FOLLOW to a device; returns its result, or -1 without an answer. */
static int send_follow(uint32_t ip, const uint8_t target[6],
                       const uint8_t leader[6]) {
  follow_msg_t f = {0};
  info_msg_t r;
  hdr_init(&f.h, MSG_FOLLOW, sizeof(f), 0);
  memcpy(f.target, target, 6);
  memcpy(f.from, ownId, 6);
  memcpy(f.leader, leader, 6);
  own_name(f.leaderName);
  if (!request(ip, &f, sizeof(f), &r) || memcmp(r.id, target, 6) != 0) {
    return -1;
  }
  return r.result;
}

esp_err_t stereo_pair_add_follower(const char *idStr, char *msg,
                                   size_t msgLen) {
  uint8_t id[6];
  uint32_t ip = 0;

  if (!id_from_str(idStr, id)) {
    strlcpy(msg, "invalid id", msgLen);
    return ESP_ERR_INVALID_ARG;
  }
  if (stateLock == NULL) {
    strlcpy(msg, "not running", msgLen);
    return ESP_ERR_INVALID_STATE;
  }
  lock();
  bool following = !is_zero(leaderId);
  char ln[NAME_LEN];
  strlcpy(ln, leaderName, NAME_LEN);
  for (int i = 0; i < nDevices; i++) {
    if (memcmp(devices[i].id, id, 6) == 0 && devices[i].pairSupport) {
      ip = devices[i].ip;
    }
  }
  int open = connected_followers();
  bool already = false;
  for (int i = 0; i < KNOWN_FOLLOWERS; i++) {
    if (followers[i].used && followers[i].link.sock >= 0 &&
        memcmp(followers[i].id, id, 6) == 0) {
      already = true;
    }
  }
  unlock();

  if (following) {
    snprintf(msg, msgLen, "this device follows %s: leave that pair first", ln);
    return ESP_ERR_INVALID_STATE;
  }
  if (memcmp(id, ownId, 6) == 0) {
    strlcpy(msg, result_text(RES_SELF), msgLen);
    return ESP_ERR_INVALID_ARG;
  }
  if (!already && open >= MAX_FOLLOWERS) {
    snprintf(msg, msgLen, "this device takes %d follower%s at most",
             MAX_FOLLOWERS, MAX_FOLLOWERS == 1 ? "" : "s");
    return ESP_ERR_INVALID_STATE;
  }
  if (ip == 0) {
    strlcpy(msg, "device not found, search again", msgLen);
    return ESP_ERR_NOT_FOUND;
  }
  xSemaphoreTake(webLock, portMAX_DELAY);
  int res = send_follow(ip, id, ownId);
  xSemaphoreGive(webLock);
  strlcpy(msg, result_text(res), msgLen);
  return res == RES_OK ? ESP_OK : ESP_FAIL;
}

esp_err_t stereo_pair_remove_follower(const char *idStr, char *msg,
                                      size_t msgLen) {
  uint8_t id[6];
  uint32_t ip = 0;
  bool known = false;

  if (!id_from_str(idStr, id)) {
    strlcpy(msg, "invalid id", msgLen);
    return ESP_ERR_INVALID_ARG;
  }
  if (stateLock == NULL) {
    strlcpy(msg, "not running", msgLen);
    return ESP_ERR_INVALID_STATE;
  }
  lock();
  for (int i = 0; i < KNOWN_FOLLOWERS; i++) {
    if (followers[i].used && memcmp(followers[i].id, id, 6) == 0) {
      ip = followers[i].ip;
      known = true;
    }
  }
  for (int i = 0; ip == 0 && i < nDevices; i++) {
    if (memcmp(devices[i].id, id, 6) == 0) {
      ip = devices[i].ip;
    }
  }
  memcpy(removingId, id, 6);
  unlock();
  if (ip == 0) {
    strlcpy(msg, "device not found, search again", msgLen);
    return ESP_ERR_NOT_FOUND;
  }
  // the follower stores the pairing: ask it to drop it; its link closes
  // with a BYE, which drops the entry here
  xSemaphoreTake(webLock, portMAX_DELAY);
  int res = send_follow(ip, id, zeroId);
  xSemaphoreGive(webLock);
  if (res == RES_OK || known) {
    lock();
    for (int i = 0; i < KNOWN_FOLLOWERS; i++) {
      follower_t *f = &followers[i];
      if (f->used && memcmp(f->id, id, 6) == 0 && f->link.sock < 0) {
        f->used = false;
      }
    }
    unlock();
  }
  strlcpy(msg, result_text(res), msgLen);
  return res == RES_OK ? ESP_OK : ESP_FAIL;
}

esp_err_t stereo_pair_leave(void) {
  if (leaveDone == NULL) {
    return ESP_ERR_INVALID_STATE;
  }
  xSemaphoreTake(webLock, portMAX_DELAY);
  xSemaphoreTake(leaveDone, 0);
  leaveRequested = true;
  bool done = xSemaphoreTake(leaveDone, pdMS_TO_TICKS(3000)) == pdTRUE;
  xSemaphoreGive(webLock);
  return done ? ESP_OK : ESP_FAIL;
}

#else  // !CONFIG_SNAPCLIENT_STEREO_PAIR

void stereo_pair_start(void) {}

void stereo_pair_set_dac(const char *dac) {}


esp_err_t stereo_pair_state_json(char *buf, size_t len) {
  return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t stereo_pair_discover_json(char *buf, size_t len) {
  return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t stereo_pair_add_follower(const char *id, char *msg, size_t msgLen) {
  return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t stereo_pair_remove_follower(const char *id, char *msg,
                                      size_t msgLen) {
  return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t stereo_pair_leave(void) { return ESP_ERR_NOT_SUPPORTED; }

#endif
