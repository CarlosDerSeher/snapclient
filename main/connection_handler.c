#include "connection_handler.h"

#include <strings.h>

#include "esp_system.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
#include "eth_interface.h"
#endif
#include "lwip/err.h"
#include "lwip/netdb.h"
// Private lwIP header, for tcp_active_pcbs only: abort_snapserver_pcb() finds
// the connection there without dereferencing the netconn (see there). Not a
// stable lwIP API, but unchanged since lwIP 1.x; a change breaks the build.
#include "lwip/priv/tcp_priv.h"
#include "lwip/tcpip.h"
#include "mdns.h"
#include "network_interface.h"
#include "settings_manager.h"
#include "snapserver_rpc.h"
#include "sync_diag.h"

// main.c: drop a restart request sent before the interface was picked
extern void sc_drop_pending_restart(void);

static void arrival_reset(void);
static void netconn_event_cb(struct netconn* conn, enum netconn_evt evt, u16_t len);

// External variable that need to be accessible
extern struct netconn* lwipNetconn;

static const char* TAG = "CONNECTION_HANDLER";

/*
 * On esp_restart(), reset the connection to the snapserver first.
 *
 * Otherwise the server keeps the old session until it writes to it, and
 * snapserver (up to v0.35 at least) sends control messages such as a stream
 * change's codec header to the oldest session with our client ID: the dead
 * one. The new connection then never gets the header and stays silent (#111).
 *
 * Runs in the tcpip thread. The pcb is found by its callback argument, so the
 * netconn is never dereferenced: the http task may be deleting it right now.
 * Not reached on a reset button, a crash or power loss.
 */
static void abort_snapserver_pcb(void* conn) {
  if (conn == NULL) {
    return;
  }
  for (struct tcp_pcb* pcb = tcp_active_pcbs; pcb != NULL; pcb = pcb->next) {
    if (pcb->callback_arg == conn) {
      tcp_abort(pcb);  // sends an RST
      return;
    }
  }
}

static void abort_connection_on_restart(void) {
  if (lwipNetconn == NULL ||
      tcpip_callback(abort_snapserver_pcb, lwipNetconn) != ERR_OK) {
    return;
  }
  // Give the RST time to leave before the network drivers stop. IDF runs
  // shutdown handlers in reverse order of registration, so the Wi-Fi
  // driver's (registered at Wi-Fi init, before this one) runs after us.
  // Called from the tcpip thread itself, the callback can't run; the delay
  // just passes.
  if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING &&
      !xPortInIsrContext()) {
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

/*
 * No data from the server for this long: drop the connection and connect
 * again. While connected the client sends a time request every second and the
 * server answers each, so a healthy link is never silent for much more than
 * 1 s; the player itself stops after ~2 s without audio. Without this a dead
 * server host (power off, crash, its network gone) left the client waiting
 * until lwIP gave up on its retransmits, which took minutes.
 */
#define DEAD_LINK_TIMEOUT_US (5 * 1000 * 1000)
static int64_t s_last_rx_us = 0;  // last data from the server (or connect)

#if CONFIG_SNAPCLIENT_WEB_UI_STATUS
static uint32_t s_last_snapserver_connect_uptime_sec = 0;
static char s_last_snapserver_host[64] = {0};
static uint16_t s_last_snapserver_port = 0;

uint32_t connection_get_last_snapserver_connect_uptime_sec(void) {
  return s_last_snapserver_connect_uptime_sec;
}

const char* connection_get_last_snapserver_host(void) {
  return s_last_snapserver_host;
}

uint16_t connection_get_last_snapserver_port(void) {
  return s_last_snapserver_port;
}
#endif

#if CONFIG_SNAPCLIENT_CONNECT_IPV6
// Try IPv6 first, unless the stereo pair is built in: its boards reach each
// other over IPv4 and take the addresses from the server's client list, which
// has the address each client connected from.
#if CONFIG_SNAPCLIENT_STEREO_PAIR
#define FIRST_IP_TYPE ESP_IPADDR_TYPE_V4
#else
#define FIRST_IP_TYPE ESP_IPADDR_TYPE_V6
#endif

// The address type to try first. After a failed connect it is the other one: a
// server can announce an address we can't reach, or listen on one type only.
static uint8_t s_ip_type = FIRST_IP_TYPE;
#endif

/* The first address of the given type in the mDNS results. A server can have
 * several addresses, of both types and in any order. */
static bool pick_server(const mdns_result_t* results, uint8_t type,
                        ip_addr_t* ip, uint16_t* port,
                        const mdns_result_t** server) {
  for (const mdns_result_t* r = results; r != NULL; r = r->next) {
    for (const mdns_ip_addr_t* a = r->addr; a != NULL; a = a->next) {
      if (a->addr.type != type) {
        continue;
      }
#if LWIP_IPV6
      ip_addr_copy(*ip, a->addr);
#else
      ip_addr_set_ip4_u32(ip, a->addr.u_addr.ip4.addr);
#endif
      *port = r->port;
      *server = r;
      return true;
    }
  }
  return false;
}

/* The IPv4 address of a server in the mDNS results, 0 if it has none. One
 * server can be in several results, e.g. one for IPv4 and one for IPv6. */
static uint32_t server_ip4(const mdns_result_t* results,
                           const mdns_result_t* server) {
  for (const mdns_result_t* r = results; r != NULL; r = r->next) {
    if (r != server &&
        (r->hostname == NULL || server->hostname == NULL ||
         strcasecmp(r->hostname, server->hostname) != 0)) {
      continue;
    }
    for (const mdns_ip_addr_t* a = r->addr; a != NULL; a = a->next) {
      if (a->addr.type == ESP_IPADDR_TYPE_V4) {
        return a->addr.u_addr.ip4.addr;
      }
    }
  }
  return 0;
}

#if CONFIG_SNAPCLIENT_CONNECT_IPV6
#define IP6_ADDR_WAIT_MS 3000

/* Waits until we have an address that can reach the server. After joining the
 * network, the link-local address is there first; a global (or unique local)
 * one follows once a router announced its prefix. A connect before that is sent
 * from the link-local address, which no router forwards: it would time out. */
static void wait_for_ip6_address(esp_netif_t* netif, const ip_addr_t* server) {
  esp_ip6_addr_t ip6[CONFIG_LWIP_IPV6_NUM_ADDRESSES];

  if (!IP_IS_V6(server) || ip6_addr_islinklocal(ip_2_ip6(server))) {
    return;
  }
  for (int ms = 0; ms < IP6_ADDR_WAIT_MS; ms += 100) {
    // not esp_netif_get_ip6_global(): that one leaves out fd00::/8
    int n = esp_netif_get_all_preferred_ip6(netif, ip6);
    for (int i = 0; i < n; i++) {
      if (esp_netif_ip6_get_addr_type(&ip6[i]) != ESP_IP6_ADDR_IS_LINK_LOCAL) {
        return;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  ESP_LOGW(TAG, "no global IPv6 address, trying the link-local one");
}
#endif

#define ETH_TAKEOVER_WAIT_MS 10000

void setup_network(esp_netif_t** netif) {
  int rc1, rc2 = ERR_OK;
  uint16_t remotePort = 0;

  static bool shutdown_handler_registered = false;
  if (!shutdown_handler_registered) {
    esp_err_t err = esp_register_shutdown_handler(abort_connection_on_restart);
    if (err != ESP_OK) {
      ESP_LOGW(TAG, "shutdown handler not registered: %s", esp_err_to_name(err));
    }
    shutdown_handler_registered = true;
  }

  while (1) {
    // Reset netif to ensure clean state for each connection attempt
    // This prevents carrying over interface selection from previous failed attempts
    *netif = NULL;

    if (lwipNetconn != NULL) {
      netconn_delete(lwipNetconn);
      lwipNetconn = NULL;
    }

    ESP_LOGI(TAG, "Wait for network connection");
#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || \
    CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
    esp_netif_t* eth_netif =
        network_get_netif_from_desc(NETWORK_INTERFACE_DESC_ETH);
#endif
    esp_netif_t* sta_netif =
        network_get_netif_from_desc(NETWORK_INTERFACE_DESC_STA);
#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || \
    CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
    // The Ethernet link-up grace period is for boot only: once a connection
    // was set up (or the grace period ran out), a missing Ethernet link is
    // real (e.g. cable unplugged -> Wi-Fi fallback) and waiting only adds
    // silence.
    static int eth_wait_count = 0;
    // Time spent waiting for a takeover. It may never come: without a DHCP
    // server behind the cable, Ethernet gets no address. Kept until no takeover
    // is pending any more, so that a reconnect doesn't wait again.
    static int eth_takeover_wait_ms = 0;
    if (!eth_is_takeover_pending()) {
      eth_takeover_wait_ms = 0;
    }
#endif
    while (1) {
      // If an external module has set a preferred/default netif, prefer it
      // when it already has an IP. This helps when `eth_interface.c` sets the
      // default netif to Ethernet — main will then bind/connect using that
      // default instead of falling back to WiFi.
      esp_netif_t *default_netif = esp_netif_get_default_netif();
      if (default_netif != NULL) {
        if (network_has_ip(default_netif)) {
#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || \
    CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
          // If WiFi has IP but Ethernet takeover is pending (ETH linked up,
          // waiting for DHCP), wait for ETH instead of connecting via WiFi.
          // This avoids a connect-disconnect-reconnect cycle at boot.
          if (default_netif != eth_netif && eth_is_takeover_pending() &&
              eth_takeover_wait_ms < ETH_TAKEOVER_WAIT_MS) {
            ESP_LOGI(TAG, "WiFi ready but Ethernet takeover pending, waiting for ETH...");
            eth_takeover_wait_ms += 1000;
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
          }
          // The takeover restarts the client when it is done, so a connection
          // made now would be cut again. With IPv6, Ethernet has an address
          // before DHCP even answers.
          if (default_netif == eth_netif && eth_is_takeover_pending() &&
              eth_takeover_wait_ms < ETH_TAKEOVER_WAIT_MS) {
            eth_takeover_wait_ms += 100;
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
          }
          // Ethernet is enabled but hasn't linked up yet - give it a brief
          // grace period before committing to WiFi. Without this, WiFi gets
          // used first and the subsequent ETH takeover causes a 60s TCP timeout.
          if (default_netif != eth_netif && eth_is_enabled() &&
              !network_has_ip(eth_netif)) {
            if (eth_wait_count < 3 && eth_takeover_wait_ms == 0) {
              eth_wait_count++;
              ESP_LOGI(TAG, "WiFi ready, waiting for Ethernet link-up (%d/3)...", eth_wait_count);
              vTaskDelay(pdMS_TO_TICKS(1000));
              continue;
            }
            if (eth_wait_count <= 3) {
              ESP_LOGI(TAG, "Ethernet has no address, proceeding with WiFi");
            }
          }
#endif
          *netif = default_netif;
          ESP_LOGI(TAG, "Using default netif: %s", network_get_ifkey(*netif));
          break;
        }
#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || \
    CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
        else if (default_netif == eth_netif) {
          // Ethernet was explicitly set as default (takeover in progress)
          // but DHCP hasn't completed yet. Wait for it — WiFi won't work
          // because the switch learned our MAC on the Ethernet port.
          ESP_LOGI(TAG, "Default netif %s waiting for IP...",
                   network_get_ifkey(default_netif));
          vTaskDelay(pdMS_TO_TICKS(1000));
          continue;
        }
#endif
        // For WiFi or other default netif without IP, fall through to
        // normal Ethernet-priority check below
      }

      // Wait for network with Ethernet priority
      // If WiFi comes up first, wait a bit longer to see if Ethernet comes up
      if (*netif == NULL) {
#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || \
    CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
        bool ethUp = network_has_ip(eth_netif);

        if (ethUp) {
          *netif = eth_netif;
          ESP_LOGI(TAG, "Using Ethernet interface");
          break;
        }
#endif

        bool staUp = network_has_ip(sta_netif);
        if (staUp) {
          *netif = sta_netif;
          ESP_LOGI(TAG, "Using WiFi interface");
          break;
        }
      }

      vTaskDelay(pdMS_TO_TICKS(1000));
    }
#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || \
    CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
    eth_wait_count = 4;  // grace period used up, see above
#endif
    sc_drop_pending_restart();

    /* Decide at runtime whether to use mDNS or static server config.
     * The settings_manager holds the mdns flag and optional server host/port.
     */
    ip_addr_t remote_ip;
    uint32_t remote_ip4 = 0;  // for snapserver_rpc, which is IPv4 only
    bool use_mdns = true;
    if (settings_get_mdns_enabled(&use_mdns) != ESP_OK) {
      use_mdns = true;  // default to mdns if error
    }

#ifndef CONFIG_SNAPSERVER_USE_MDNS
    if (use_mdns) {
      ESP_LOGW(TAG,
               "mDNS requested in settings but not compiled in; falling back "
               "to static server settings");
      use_mdns = false;
    }
#endif

    if (use_mdns) {
      // mDNS is already initialized by network_mdns_init() in app_main().
      // Do NOT call mdns_init() here - repeated calls on reconnect corrupt
      // the multicast socket state and cause query failures.

      // Find snapcast server via mDNS
      mdns_result_t* r = NULL;
      esp_err_t err = 0;
      network_server_discovery_active(true);
      while (!r || err) {
        ESP_LOGI(TAG, "Lookup snapcast service on network");
        // Ask for unicast answers (QU bit): the AP buffers unicast frames
        // for a sleeping station, while multicast answers can be missed in
        // WiFi power save.
        err = mdns_query_generic(NULL, "_snapcast", "_tcp", MDNS_TYPE_PTR,
                                 MDNS_QUERY_UNICAST, 3000, 20, &r);
        if (err) {
          ESP_LOGE(TAG, "Query Failed");
          vTaskDelay(pdMS_TO_TICKS(1000));
        }

        if (!r) {
          ESP_LOGW(TAG, "No results found!");
          vTaskDelay(pdMS_TO_TICKS(1000));
        }
      }

      network_server_discovery_active(false);

      ESP_LOGI(TAG, "\n~~~~~~~~~~ MDNS Query success ~~~~~~~~~~");
      network_mdns_print_results(r);
      ESP_LOGI(TAG, "~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~\n");

      // The addresses only tell where the server is: the interface was picked
      // above (Ethernet first) and must not be taken from the mDNS result.
      const mdns_result_t* server = NULL;
#if CONFIG_SNAPCLIENT_CONNECT_IPV6
      uint8_t other_type = s_ip_type == ESP_IPADDR_TYPE_V6 ? ESP_IPADDR_TYPE_V4
                                                           : ESP_IPADDR_TYPE_V6;
      bool found =
          pick_server(r, s_ip_type, &remote_ip, &remotePort, &server) ||
          pick_server(r, other_type, &remote_ip, &remotePort, &server);
#else
      bool found =
          pick_server(r, ESP_IPADDR_TYPE_V4, &remote_ip, &remotePort, &server);
#endif

      if (!found) {
        mdns_query_results_free(r);

        ESP_LOGW(TAG, "didn't find any valid IP in MDNS query");

        continue;
      }

      remote_ip4 = server_ip4(r, server);
      mdns_query_results_free(r);

      ESP_LOGI(TAG, "Found %s:%d", ipaddr_ntoa(&remote_ip), remotePort);
    } else {
      // Use static server configuration from settings_manager
      char static_host[128] = {0};
      int32_t static_port = 0;
      if (settings_get_server_host(static_host, sizeof(static_host)) !=
              ESP_OK ||
          static_host[0] == '\0') {
        ESP_LOGW(TAG, "Static server not configured in settings, skipping");
        vTaskDelay(pdMS_TO_TICKS(1000));
        continue;
      }

      if (settings_get_server_port(&static_port) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to read static server port from settings");
        vTaskDelay(pdMS_TO_TICKS(1000));
        continue;
      }

      if (static_port == 0) {
        ESP_LOGW(TAG, "Static server port is 0/unset, skipping");
        vTaskDelay(pdMS_TO_TICKS(1000));
        continue;
      }

      if (ipaddr_aton(static_host, &remote_ip) == 0) {
        ESP_LOGE(TAG, "can't convert static server address to numeric: %s",
                 static_host);
        continue;
      }

      remotePort = (uint16_t)static_port;
      if (IP_IS_V4(&remote_ip)) {
        remote_ip4 = ip_2_ip4(&remote_ip)->addr;
      }

      ESP_LOGI(TAG, "try connecting to static configuration %s:%d",
               ipaddr_ntoa(&remote_ip), remotePort);
    }

    if (IP_IS_V4(&remote_ip)) {
      arrival_reset();
      lwipNetconn = netconn_new_with_callback(NETCONN_TCP, netconn_event_cb);

      ESP_LOGV(TAG, "netconn using IPv4");
#if LWIP_IPV6
    } else if (IP_IS_V6(&remote_ip)) {
      arrival_reset();
      lwipNetconn = netconn_new_with_callback(NETCONN_TCP_IPV6, netconn_event_cb);

      ESP_LOGV(TAG, "netconn using IPv6");
#endif
    } else {
      ESP_LOGW(TAG, "remote IP has unsupported IP type");
      continue;
    }

    if (lwipNetconn == NULL) {
      ESP_LOGE(TAG, "can't create netconn");

      continue;
    }

    //    netconn_set_flags(lwipNetconn, TF_NODELAY);

#define USE_INTERFACE_BIND

#ifdef USE_INTERFACE_BIND  // use interface to bind connection
    uint8_t netifIdx = esp_netif_get_netif_impl_index(*netif);
    rc1 = netconn_bind_if(lwipNetconn, netifIdx);
    if (rc1 != ERR_OK) {
      ESP_LOGE(TAG, "can't bind interface %s", network_get_ifkey(*netif));
    }
#else  // use IP to bind connection
    if (remote_ip.type == IPADDR_TYPE_V4) {
      // rc1 = netconn_bind(lwipNetconn, &ipAddr, 0);
      rc1 = netconn_bind(lwipNetconn, IP4_ADDR_ANY, 0);
    } else {
      rc1 = netconn_bind(lwipNetconn, IP6_ADDR_ANY, 0);
    }

    if (rc1 != ERR_OK) {
      ESP_LOGE(TAG, "can't bind local IP");
    }
#endif
    // tcp_nagle_disable(pcb)

#if CONFIG_SNAPCLIENT_CONNECT_IPV6
    wait_for_ip6_address(*netif, &remote_ip);
#endif

    rc2 = netconn_connect(lwipNetconn, &remote_ip, remotePort);
    if (rc2 != ERR_OK) {
      ESP_LOGE(TAG, "can't connect to remote %s:%d, err %d",
               ipaddr_ntoa(&remote_ip), remotePort, rc2);
#if CONFIG_SNAPCLIENT_CONNECT_IPV6
      s_ip_type =
          IP_IS_V6(&remote_ip) ? ESP_IPADDR_TYPE_V4 : ESP_IPADDR_TYPE_V6;
#endif

#if !SNAPCAST_SERVER_USE_MDNS
      vTaskDelay(pdMS_TO_TICKS(1000));
#endif
    }

    if (rc1 != ERR_OK || rc2 != ERR_OK) {
      netconn_close(lwipNetconn);
      netconn_delete(lwipNetconn);
      lwipNetconn = NULL;

      continue;
    }

    ESP_LOGI(TAG, "netconn connected using %s", network_get_ifkey(*netif));
    s_last_rx_us = esp_timer_get_time();
    srpc_set_server(remote_ip4, 0);
#if CONFIG_SNAPCLIENT_CONNECT_IPV6 && CONFIG_SNAPCLIENT_STEREO_PAIR
    // e.g. the server restarted during the IPv4 connect: IPv4 again next time
    s_ip_type = FIRST_IP_TYPE;
#endif
#if CONFIG_SNAPCLIENT_WEB_UI_STATUS
    s_last_snapserver_connect_uptime_sec =
        (uint32_t)(esp_timer_get_time() / 1000000ULL);
    ipaddr_ntoa_r(&remote_ip, s_last_snapserver_host,
                  sizeof(s_last_snapserver_host));
    s_last_snapserver_port = remotePort;
#endif
    break;  // SUCCESS
  }
}

/* Arrival time of received TCP data, stamped in the lwIP thread when a
 * segment is queued for the application, keyed by the running byte count.
 * Lets the parser find when the bytes it reads actually arrived, however
 * long they waited while earlier data was being decoded. */
#define ARRIVAL_RING_LEN 32
typedef struct {
  uint64_t end;    // stream byte count after this segment
  int64_t time_us;
} arrival_t;
static arrival_t arrival_ring[ARRIVAL_RING_LEN];
static volatile uint32_t arrival_head = 0;  // entries written so far
static uint64_t arrival_total = 0;          // bytes received (lwIP thread)
static uint64_t bytes_consumed = 0;         // bytes read by the parser
static portMUX_TYPE arrival_mux = portMUX_INITIALIZER_UNLOCKED;

static void arrival_reset(void) {
  taskENTER_CRITICAL(&arrival_mux);
  arrival_head = 0;
  arrival_total = 0;
  bytes_consumed = 0;
  taskEXIT_CRITICAL(&arrival_mux);
}

static void netconn_event_cb(struct netconn* conn, enum netconn_evt evt,
                             u16_t len) {
  (void)conn;
  if (evt != NETCONN_EVT_RCVPLUS || len == 0) {
    return;
  }
  int64_t now = esp_timer_get_time();
  taskENTER_CRITICAL(&arrival_mux);
  arrival_total += len;
  arrival_t* a = &arrival_ring[arrival_head % ARRIVAL_RING_LEN];
  a->end = arrival_total;
  a->time_us = now;
  arrival_head++;
  taskEXIT_CRITICAL(&arrival_mux);
}

uint64_t connection_bytes_consumed(void) { return bytes_consumed; }

/* Arrival time of stream byte pos (0-based), or -1 if no longer known. */
int64_t connection_arrival_us(uint64_t pos) {
  int64_t t = -1;
  taskENTER_CRITICAL(&arrival_mux);
  uint32_t n = arrival_head < ARRIVAL_RING_LEN ? arrival_head : ARRIVAL_RING_LEN;
  // oldest to newest: the first segment ending after pos holds it
  for (uint32_t i = arrival_head - n; i != arrival_head; i++) {
    arrival_t* a = &arrival_ring[i % ARRIVAL_RING_LEN];
    if (a->end > pos) {
      t = (i == arrival_head - n && n == ARRIVAL_RING_LEN) ? -1 : a->time_us;
      break;
    }
  }
  taskEXIT_CRITICAL(&arrival_mux);
  return t;
}

static int receive_data(struct netbuf** firstNetBuf, bool isMuted,
                        void* before_receive_callback_data,
                        void (*before_receive_callback)(void* data),
                        esp_netif_t* netif, bool* first_receive, int rc1) {
  // delete old netbuf. Restart connection if required
  if (*first_receive) {
    *first_receive = false;
  } else {
    netbuf_delete(*firstNetBuf);

    if (rc1 != ERR_OK) {
      ESP_LOGE(TAG, "Data error, closing netconn");

      netconn_close(lwipNetconn);
      return -1;
    }
  }

#if CONFIG_SNAPCLIENT_SYNC_DIAG
  // how long we wait for TCP data while ready to take it
  int64_t waitStart = esp_timer_get_time();
#endif

  while (1) {
    before_receive_callback(before_receive_callback_data);

    // start receive
    int rc2 = netconn_recv(lwipNetconn, firstNetBuf);
    if (rc2 != ERR_OK) {
      if (rc2 == ERR_CONN) {
        netconn_close(lwipNetconn);
        ESP_LOGD(TAG, "netconn connection closed (%d)", rc2);
        // restart and try to reconnect
        return -1;
      } else if (rc2 == ERR_TIMEOUT) {
        ESP_LOGD(TAG, "netconn rx timeout (%d)", rc2);
      } else {
        ESP_LOGE(TAG, "netconn err %d", rc2);
      }

      if (*firstNetBuf != NULL) {
        netbuf_delete(*firstNetBuf);

        *firstNetBuf = NULL;
      }
      int64_t silent_us = esp_timer_get_time() - s_last_rx_us;
      if (silent_us > DEAD_LINK_TIMEOUT_US) {
        ESP_LOGW(TAG, "no data from the server for %lld s, reconnecting",
                 silent_us / 1000000);
        netconn_close(lwipNetconn);
        return -1;
      }
      continue;
    } else {
      ESP_LOGD(TAG, "netconn rx OK");
      s_last_rx_us = esp_timer_get_time();
    }
    break;
  }

#if CONFIG_SNAPCLIENT_SYNC_DIAG
  {
    int64_t now = esp_timer_get_time();
    // More than one segment in one delivery after a wait: lwIP held them in
    // the out-of-order queue until the lost one was retransmitted.
    uint16_t len = netbuf_len(*firstNetBuf);
    sync_diag_rx(now, now - waitStart, len, len > TCP_MSS + TCP_MSS / 2);
  }
#endif

  // Ethernet preference is handled by eth_interface.c takeover system.
  // It sets the default netif and requests reconnect when ready.
  // The old muted-check-and-force-restart logic was removed because it
  // conflicts with the takeover system and causes infinite reconnect loops.
  return 0;
}

static int fill_buffer(bool* first_netbuf_processed, int* rc1,
                       struct netbuf* firstNetBuf, char** start,
                       uint16_t* len) {
  while (1) {
    // currentPos = 0;
    if (!*first_netbuf_processed) {
      netbuf_first(firstNetBuf);
      *first_netbuf_processed = true;
    } else {
      if (netbuf_next(firstNetBuf) < 0) {
        return -1;  // fetch new data from network
      }
    }

    *rc1 = netbuf_data(firstNetBuf, (void**)start, len);
    if (*rc1 == ERR_OK) {
      ESP_LOGD(TAG, "netconn rx, data len: %u, %u", *len,
               netbuf_len(firstNetBuf));
      return 0;
    } else {
      ESP_LOGE(TAG, "netconn rx, couldn't get data");
      continue;  // try again
    }
    break;  // not reached, defensive programming
  }
  return 0;  // not reached, defensive programming
}

static int connection_ensure_byte(connection_t* connection) {
  // iterate until we could read data
  while (1) {
    switch (connection->state) {
      case CONNECTION_INITIALIZED: {
        if (receive_data(&connection->firstNetBuf, *connection->isMuted,
                         connection->before_receive_callback_data,
                         connection->before_receive_callback, connection->netif,
                         &connection->first_receive, connection->rc1) != 0) {
          connection->state = CONNECTION_RESTART_REQUIRED;
          break;  // restart connection
        }
        connection->first_netbuf_processed = false;
        connection->state = CONNECTION_DATA_RECEIVED;
        break;
      }

      case CONNECTION_DATA_RECEIVED: {
        if (fill_buffer(&connection->first_netbuf_processed, &connection->rc1,
                        connection->firstNetBuf, &connection->start,
                        &connection->len) != 0) {
          connection->state = CONNECTION_INITIALIZED;
          break;  // fetch new data from network
        }
        connection->state = CONNECTION_BUFFER_FILLED;
        break;
      }

      case CONNECTION_BUFFER_FILLED: {
        if (connection->len <= 0) {
          connection->state = CONNECTION_DATA_RECEIVED;
          break;
        }
        connection->rc1 = ERR_OK;  // probably not necessary
        // We can read data now!
        return 0;
      }

      case CONNECTION_RESTART_REQUIRED: {
        // This case should remain separate.
        // This way, calling the function again will always just yield -1
        return -1;
      }
    }
  }
}

int connection_get_byte(connection_t* connection, char* buffer) {
  if (connection_ensure_byte(connection) != 0) {
    return -1;
  }
  *buffer = *(connection->start);
  connection->start++;
  connection->len--;
  bytes_consumed++;
  return 0;
}
