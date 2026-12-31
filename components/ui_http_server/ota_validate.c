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
 * It must also leave every core some idle time: a task that keeps a core busy
 * from the start would otherwise go unnoticed as long as the other core gets
 * the network and the web server up, and the task watchdog would restart a
 * confirmed image over and over.
 *
 * It also rolls back when the DAC doesn't answer on I2C, which is what a wrong
 * DAC, I2C pin or address in the image looks like. Not if the DAC already
 * failed in the image before: then it is the hardware, and a rollback would
 * only block every update. DACs without I2C (PCM5102A, MAX98357, PT8211) always
 * count as working.
 *
 * Without web OTA only the network counts: such an image can't be updated
 * over the air anyway, and was built that way on purpose.
 *
 * The reason goes to NVS before the rollback, so that the previous image can
 * show it. After a crash the reset reason tells it.
 *
 * Images flashed over serial are neither pending nor new, so none of this
 * applies there.
 */

#include "ota_validate.h"

#include <stdbool.h>
#include <stdint.h>

#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
// needs FreeRTOS.h first
#include "esp_freertos_hooks.h"
#include "network_interface.h"
#include "nvs.h"
#include "sdkconfig.h"
#include "wifi_interface.h"
#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
#include "eth_interface.h"
#endif

static const char *TAG = "OTA_VALIDATE";

#define OTA_VALIDATE_TIMEOUT_S 60
#define OTA_VALIDATE_POLL_US 1000000LL

#define ROLLBACK_TASK_STACK 3072

/* DAC_FAILED is set by the image that installs an update and read by the new
 * one, REASON the other way round */
#define NVS_NAMESPACE "ota"
#define NVS_DAC_FAILED "dac_failed"
#define NVS_REASON "reason"

// stored in NVS and read by other firmware versions: don't renumber
typedef enum {
  REASON_NONE = 0,
  REASON_DAC = 1,      // the DAC didn't answer
  REASON_NETWORK = 2,  // no IP address in time
  REASON_START = 3,    // web server or DAC init not done in time
  REASON_HUNG = 4,     // a task never let a core idle
} rollback_reason_t;

static esp_timer_handle_t checkTimer = NULL;
static volatile bool serverReady = false;
static volatile bool dacChecked = false;
static bool dacOk = false;
static int checks = 0;
// per core: its idle task ran since the last check
static volatile bool idleRan[portNUM_PROCESSORS];

static bool network_up(void) {
  esp_netif_ip_info_t ip;

#if CONFIG_SNAPCLIENT_CONNECT_IPV6
  // a network without IPv4: the web server and the snapserver work over IPv6
  if (network_has_ip(esp_netif_get_default_netif())) {
    return true;
  }
#endif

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

/** Called from the idle task of each core */
static bool idle_hook(void) {
  idleRan[xPortGetCoreID()] = true;
  return true;  // once per tick is enough
}

static bool all_cores_idled(void) {
  bool all = true;

  for (int i = 0; i < portNUM_PROCESSORS; i++) {
    all = all && idleRan[i];
    idleRan[i] = false;
  }

  return all;
}

static void remove_idle_hooks(void) {
  for (int i = 0; i < portNUM_PROCESSORS; i++) {
    esp_deregister_freertos_idle_hook_for_cpu(idle_hook, i);
  }
}

static void rollback(rollback_reason_t reason) {
  nvs_handle_t nvs;

  if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {
    if (nvs_set_u8(nvs, NVS_REASON, reason) == ESP_OK) {
      nvs_commit(nvs);
    }
    nvs_close(nvs);
  }

  esp_err_t err = esp_ota_mark_app_invalid_rollback_and_reboot();

  // only returns if there is no previous image to go back to: keep this one
  ESP_LOGE(TAG, "rollback failed (%d), keeping it", err);
  esp_ota_mark_app_valid_cancel_rollback();
}

static void rollback_task(void *arg) {
  rollback((rollback_reason_t)(intptr_t)arg);
  vTaskDelete(NULL);
}

/** Runs once per second in the esp_timer task until confirmed or rolled back */
static void ota_validate_check(void *arg) {
  bool network = network_up();
  bool idle = all_cores_idled();

  if (network && serverReady && dacChecked && idle) {
    esp_timer_stop(checkTimer);
    remove_idle_hooks();
    esp_ota_mark_app_valid_cancel_rollback();
    ESP_LOGI(TAG, "new image confirmed: network up and OTA available");
    return;
  }

  if (++checks < OTA_VALIDATE_TIMEOUT_S) {
    return;
  }

  esp_timer_stop(checkTimer);
  // short: this runs in the esp_timer task (2048 B stack by default)
  ESP_LOGE(TAG, "not confirmed (net %d, ota %d, idle %d), rolling back",
           network, serverReady, idle);
  rollback_reason_t reason = !network                      ? REASON_NETWORK
                             : (serverReady && dacChecked) ? REASON_HUNG
                                                           : REASON_START;
  // NVS writes need more stack than there is here
  if (xTaskCreate(rollback_task, "ota_rollback", ROLLBACK_TASK_STACK,
                  (void *)(intptr_t)reason, 5, NULL) != pdPASS) {
    esp_ota_mark_app_invalid_rollback_and_reboot();
  }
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

  for (int i = 0; i < portNUM_PROCESSORS; i++) {
    if (esp_register_freertos_idle_hook_for_cpu(idle_hook, i) != ESP_OK) {
      remove_idle_hooks();
      // can't check: keep the image rather than roll back a working one
      ESP_LOGE(TAG, "no idle hook, confirming the new image as is");
      esp_ota_mark_app_valid_cancel_rollback();
      return;
    }
  }

  const esp_timer_create_args_t args = {
      .callback = ota_validate_check,
      .name = "ota_validate",
  };
  if ((esp_timer_create(&args, &checkTimer) != ESP_OK) ||
      (esp_timer_start_periodic(checkTimer, OTA_VALIDATE_POLL_US) != ESP_OK)) {
    remove_idle_hooks();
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

void ota_validate_prepare(void) {
  nvs_handle_t nvs;

  if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) {
    return;
  }
  // usually neither is there, then nothing is written
  if (dacOk) {
    nvs_erase_key(nvs, NVS_DAC_FAILED);
  } else {
    nvs_set_u8(nvs, NVS_DAC_FAILED, 1);
  }
  nvs_erase_key(nvs, NVS_REASON);
  nvs_commit(nvs);
  nvs_close(nvs);
}

const char *ota_validate_rollback_reason(void) {
  nvs_handle_t nvs;
  uint8_t reason = REASON_NONE;

  if (esp_ota_get_last_invalid_partition() == NULL) {
    return "";
  }

  if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
    nvs_get_u8(nvs, NVS_REASON, &reason);
    nvs_close(nvs);
  }
  switch (reason) {
    case REASON_DAC:
      return "dac";
    case REASON_NETWORK:
      return "network";
    case REASON_START:
      return "start";
    case REASON_HUNG:
      return "watchdog";
  }

  // The new image didn't roll back by itself, the bootloader did at the reset
  switch (esp_reset_reason()) {
    case ESP_RST_PANIC:
      return "crash";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
      return "watchdog";
    case ESP_RST_BROWNOUT:
      return "brownout";
    case ESP_RST_POWERON:
    case ESP_RST_EXT:
      return "power";
    default:
      return "restart";
  }
}

static bool dac_failed_before(void) {
  nvs_handle_t nvs;
  uint8_t failed = 0;

  // missing if the DAC worked or the previous image didn't know this check
  if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
    nvs_get_u8(nvs, NVS_DAC_FAILED, &failed);
    nvs_close(nvs);
  }
  return failed;
}

void ota_validate_dac(bool ok) {
  dacOk = ok;

  if (!ok && checkTimer) {  // new image, not confirmed yet
    if (dac_failed_before()) {
      ESP_LOGW(TAG, "DAC doesn't answer, but didn't before the update either");
    } else {
      ESP_LOGE(TAG, "DAC doesn't answer, rolling back");
      esp_timer_stop(checkTimer);
      rollback(REASON_DAC);
    }
  }
  dacChecked = true;
}
