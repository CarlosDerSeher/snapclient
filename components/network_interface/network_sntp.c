/*
 * network_sntp.c
 *
 * Sets the system clock over SNTP (CONFIG_SNAPCLIENT_SNTP_*). Only for
 * wall-clock time (web UI); audio sync uses esp_timer and the snapserver's
 * clock and is not affected when SNTP steps the clock.
 */

#include <stdbool.h>
#include <sys/time.h>
#include <time.h>

#include "esp_log.h"
#include "network_interface.h"
#include "network_interface_priv.h"
#include "sdkconfig.h"

#if CONFIG_SNAPCLIENT_SNTP_ENABLE

#include "esp_netif_sntp.h"

static const char *TAG = "NET_SNTP";

static volatile bool synced;

// No strftime/gmtime here: on ESP32+PSRAM builds the libc time functions
// sit in IRAM (CONFIG_SPIRAM_CACHE_LIBTIME_IN_IRAM), ~5 KB with tz/locale.
static void sntp_synced_cb(struct timeval *tv) {
  if (!synced) {
    ESP_LOGI(TAG, "time set: %lld s since 1970 (UTC)", (long long)tv->tv_sec);
  }
  synced = true;
}

void network_sntp_init(void) {
  esp_sntp_config_t cfg =
      ESP_NETIF_SNTP_DEFAULT_CONFIG(CONFIG_SNAPCLIENT_SNTP_SERVER);
  cfg.sync_cb = sntp_synced_cb;
#if CONFIG_SNAPCLIENT_SNTP_FROM_DHCP
  // before Wi-Fi/Ethernet start, so the first DHCP lease is used
  cfg.server_from_dhcp = true;
#endif
  esp_err_t err = esp_netif_sntp_init(&cfg);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "SNTP init failed: %s", esp_err_to_name(err));
    return;
  }
  ESP_LOGI(TAG, "SNTP server %s:%d%s", CONFIG_SNAPCLIENT_SNTP_SERVER,
           CONFIG_SNAPCLIENT_SNTP_PORT,
           CONFIG_SNAPCLIENT_SNTP_FROM_DHCP ? " (DHCP may replace it)" : "");
}

bool network_sntp_time(time_t *now) {
  if (!synced) {
    return false;
  }
  time(now);
  return true;
}

#else

void network_sntp_init(void) {}

bool network_sntp_time(time_t *now) {
  (void)now;
  return false;
}

#endif
