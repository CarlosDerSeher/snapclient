/*
 * network_mdns.c
 *
 * mDNS: register this client (hostname, web UI service) and log query results.
 */

#include "esp_log.h"
#include "esp_netif.h"
#include "mdns.h"
#include "network_interface.h"
#include "sdkconfig.h"

static const char *TAG = "NET_MDNS";

static const char *ip_protocol_str[] = {"V4", "V6", "MAX"};

void network_mdns_init(const char *hostname) {
  ESP_LOGI(TAG, "Setup mdns");
  ESP_ERROR_CHECK(mdns_init());
  ESP_ERROR_CHECK(mdns_hostname_set(hostname));
  ESP_ERROR_CHECK(mdns_instance_name_set("ESP32 Snapcast client"));
  // the web UI (settings, OTA upload)
  ESP_ERROR_CHECK(
      mdns_service_add(NULL, "_http", "_tcp", CONFIG_WEB_PORT, NULL, 0));
}

void network_mdns_print_results(const mdns_result_t *results) {
  for (const mdns_result_t *r = results; r != NULL; r = r->next) {
    ESP_LOGI(TAG, "Interface: %s", esp_netif_get_desc(r->esp_netif));
    ESP_LOGI(TAG, "Type: %s", ip_protocol_str[r->ip_protocol]);
    if (r->instance_name) {
      ESP_LOGI(TAG, "  PTR : %s", r->instance_name);
    }
    if (r->hostname) {
      ESP_LOGI(TAG, "  SRV : %s.local:%u", r->hostname, r->port);
    }
    if (r->txt_count) {
      ESP_LOGI(TAG, "  TXT : [%u] ", r->txt_count);
      for (int t = 0; t < r->txt_count; t++) {
        ESP_LOGI(TAG, "%s=%s; ", r->txt[t].key, r->txt[t].value);
      }
    }
    for (const mdns_ip_addr_t *a = r->addr; a != NULL; a = a->next) {
      if (a->addr.type == ESP_IPADDR_TYPE_V6) {
        ESP_LOGI(TAG, "  AAAA: " IPV6STR, IPV62STR(a->addr.u_addr.ip6));
      } else {
        ESP_LOGI(TAG, "  A   : " IPSTR, IP2STR(&(a->addr.u_addr.ip4)));
      }
    }
  }
}
