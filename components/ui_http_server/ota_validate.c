/*
 * Confirms a freshly updated image only once the next update is possible.
 *
 * After an OTA update the bootloader starts the new image as "pending
 * verify". It is confirmed only when the board has an IP address (Wi-Fi or
 * Ethernet) and, with web OTA, the web server with the upload handler runs.
 * If that doesn't happen within OTA_VALIDATE_TIMEOUT_S, the board rolls back
 * to the previous image and restarts, so an image that can't reach the
 * network (missing Wi-Fi credentials, wrong Ethernet configuration, ...)
 * doesn't leave the board unreachable. A crash before that point rolls back
 * through the bootloader.
 *
 * Without web OTA only the network counts: such an image can't be updated
 * over the air anyway, and was built that way on purpose.
 *
 * Images flashed over serial are neither pending nor new, so none of this
 * applies there.
 */

#include "ota_validate.h"

#include <stdbool.h>

#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#include "wifi_interface.h"
#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
#include "eth_interface.h"
#endif

static const char *TAG = "OTA_VALIDATE";

#define OTA_VALIDATE_TIMEOUT_S 180
#define OTA_VALIDATE_POLL_US 1000000LL

static esp_timer_handle_t checkTimer = NULL;
static volatile bool serverReady = false;
static int checks = 0;

static bool network_up(void) {
  esp_netif_ip_info_t ip;

  if (wifi_get_ip(&ip) && (ip.ip.addr != 0)) {
    return true;
  }
#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
  if (eth_get_ip(&ip) && (ip.ip.addr != 0)) {
    return true;
  }
#endif

  return false;
}

/** Runs once per second in the esp_timer task until confirmed or rolled back */
static void ota_validate_check(void *arg) {
  bool network = network_up();

  if (network && serverReady) {
    esp_timer_stop(checkTimer);
    esp_ota_mark_app_valid_cancel_rollback();
    ESP_LOGI(TAG, "new image confirmed: network up and OTA available");
    return;
  }

  if (++checks < OTA_VALIDATE_TIMEOUT_S) {
    return;
  }

  esp_timer_stop(checkTimer);
  // short: this runs in the esp_timer task (2048 B stack by default)
  ESP_LOGE(TAG, "not confirmed (net %d, ota %d), rolling back", network,
           serverReady);
  esp_err_t err = esp_ota_mark_app_invalid_rollback_and_reboot();

  // only returns if there is no previous image to go back to: keep this one
  ESP_LOGE(TAG, "rollback failed (%d), keeping it", err);
  esp_ota_mark_app_valid_cancel_rollback();
}

void ota_validate_start(void) {
#if !CONFIG_SNAPCLIENT_WEB_OTA
  serverReady = true;
#endif

  const esp_partition_t *running = esp_ota_get_running_partition();
  esp_ota_img_states_t state;

  // PENDING_VERIFY: set by a bootloader with rollback support on the first
  // start. NEW: the bootloader is older and left the state alone; the check
  // still works then, only a crash loop isn't caught.
  if ((esp_ota_get_state_partition(running, &state) != ESP_OK) ||
      ((state != ESP_OTA_IMG_PENDING_VERIFY) && (state != ESP_OTA_IMG_NEW))) {
    return;
  }

  const esp_timer_create_args_t args = {
      .callback = ota_validate_check,
      .name = "ota_validate",
  };
  if ((esp_timer_create(&args, &checkTimer) != ESP_OK) ||
      (esp_timer_start_periodic(checkTimer, OTA_VALIDATE_POLL_US) != ESP_OK)) {
    // can't check: keep the image rather than roll back a working one
    ESP_LOGE(TAG, "no timer, confirming the new image as is");
    esp_ota_mark_app_valid_cancel_rollback();
    return;
  }

  ESP_LOGW(TAG,
           "new image pending: confirmed once the network is up and OTA "
           "works, else rollback in %d s",
           OTA_VALIDATE_TIMEOUT_S);
}

void ota_validate_server_ready(void) { serverReady = true; }
