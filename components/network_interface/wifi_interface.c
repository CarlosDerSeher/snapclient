/*
    Wifi related functionality
    Connect to pre defined wifi

    Must be taken over/merge with wifi provision
*/
#include "wifi_interface.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>  // for memcpy

#include "esp_event.h"
#include "esp_eth.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_netif_types.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#if CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif
#include "esp_wifi_types.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/semphr.h"
#include "network_interface.h"
#include "network_interface_priv.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "settings_manager.h"

#if ENABLE_WIFI_PROVISIONING
#include "wifi_provisioning.h"
#include "freertos/task.h"
#endif
#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
#define WIFI_IF_HAVE_ETH 1
#include "eth_interface.h"
#endif

/* Improv provisioning holds ~9.5 KB, so it ends as soon as it isn't needed:
   IMPROV_GRACE_MS after Wi-Fi got an IP, and once no Improv command came in
   for IMPROV_IDLE_MS. A web flasher resets the board when it opens the serial
   port and talks Improv within a few seconds, so it still finds it. An
   Ethernet IP counts too (wifi_improv_other_ip()), even without Wi-Fi
   credentials: the board is reachable then. Without any IP (no or wrong
   credentials, no Ethernet) it keeps running. */
#define IMPROV_GRACE_MS 10000
#define IMPROV_IDLE_MS 60000
#define IMPROV_MAX_MS (3 * 60000)

static const char *TAG = "WIFI_IF";

static int s_retry_num = 0;

#ifdef CONFIG_SNAPCLIENT_WIFI_TX_POWER_CONTROL
int32_t wifi_set_tx_power(int32_t raw) {
  if (raw < WIFI_TX_POWER_MIN) raw = WIFI_TX_POWER_MIN;
  if (raw > WIFI_TX_POWER_MAX) raw = WIFI_TX_POWER_MAX;
  esp_err_t err = esp_wifi_set_max_tx_power((int8_t)raw);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "WiFi TX power %.2f dBm (raw %ld) not set: %s",
             (float)raw / 4.0f, (long)raw, esp_err_to_name(err));
  } else {
    ESP_LOGI(TAG, "WiFi TX power set to %.2f dBm (raw %ld)", (float)raw / 4.0f,
             (long)raw);
  }
  return raw;
}
#endif

#if CONFIG_SNAPCLIENT_APP_UI
static bool ps_allowed = false;  // power saving switch of the web UI
#endif

/* Power save mode to use while audio is not playing */
static wifi_ps_type_t wifi_idle_ps_mode(void) {
#if CONFIG_SNAPCLIENT_APP_UI
  if (!ps_allowed) {
    return WIFI_PS_NONE;
  }
#endif
#if defined(CONFIG_WIFI_PS_NONE_MODE)
  return WIFI_PS_NONE;
#elif defined(CONFIG_WIFI_PS_MAX_MODEM_MODE)
  return WIFI_PS_MAX_MODEM;
#else
  return WIFI_PS_MIN_MODEM;
#endif
}

/* Apply a power save mode, skipping the call if it is already active.
 * network_state_cb() re-signals playback on every state callback, so without
 * this guard esp_wifi_set_ps() and its log line would repeat continuously. */
static void wifi_apply_ps_mode(wifi_ps_type_t mode) {
  static wifi_ps_type_t current_mode = WIFI_PS_MIN_MODEM;  // ESP-IDF default

  if (mode == current_mode) {
    return;
  }

  esp_err_t err = esp_wifi_set_ps(mode);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "failed to set wifi power save: %s", esp_err_to_name(err));
    return;
  }

  current_mode = mode;
  ESP_LOGI(TAG, "wifi power save: %s",
           (mode == WIFI_PS_NONE)        ? "NONE"
           : (mode == WIFI_PS_MAX_MODEM) ? "MAX_MODEM"
                                         : "MIN_MODEM");
}

/* Inputs for the power save decision, see wifi_update_ps_mode().
 * Guarded by ps_mutex: updated from the main task (playback state) and
 * the http task (server discovery). */
static bool ps_playback_active = false;
// idle phases with power save, see wifi_idle_power_save_count()
static volatile uint32_t ps_idle_count = 0;
static bool ps_discovery_active = false;
static StaticSemaphore_t ps_mutex_buffer;
static SemaphoreHandle_t ps_mutex = NULL;

/* Power save mode while looking for the server. mDNS answers may be
 * multicast, which the AP only delivers after DTIM beacons. MAX_MODEM wakes
 * per listen interval and can sleep through them for a whole association,
 * so cap it at MIN_MODEM (wakes for every DTIM, the ESP-IDF default). */
static wifi_ps_type_t wifi_discovery_ps_mode(void) {
  wifi_ps_type_t mode = wifi_idle_ps_mode();

  return (mode == WIFI_PS_MAX_MODEM) ? WIFI_PS_MIN_MODEM : mode;
}

/* Returns false (and logs) if the lock is missing or could not be taken;
 * callers must then skip the update instead of running unprotected. */
static bool wifi_ps_lock(void) {
  if (ps_mutex == NULL) {
    ESP_LOGE(TAG, "power save lock used before wifi_start()");
    return false;
  }

  if (xSemaphoreTake(ps_mutex, portMAX_DELAY) != pdTRUE) {
    ESP_LOGE(TAG, "failed to take power save lock");
    return false;
  }

  return true;
}

static void wifi_ps_unlock(void) {
  if (xSemaphoreGive(ps_mutex) != pdTRUE) {
    ESP_LOGE(TAG, "failed to give power save lock");
  }
}

/* Recompute and apply the power save mode from playback and discovery
 * state. Call with ps_mutex held. */
static void wifi_update_ps_mode(void) {
  wifi_ps_type_t mode = wifi_idle_ps_mode();
  if (ps_discovery_active) {
    mode = wifi_discovery_ps_mode();
  }
#if defined(CONFIG_WIFI_DYNAMIC_POWER_SAVE)
  // While Ethernet has taken over, WiFi carries no audio - stay in the idle
  // mode rather than holding the radio awake for an unused link.
  if (ps_playback_active && !wifi_is_suppressed()) {
    mode = WIFI_PS_NONE;
  }
#endif
  wifi_apply_ps_mode(mode);
}

#if CONFIG_SNAPCLIENT_APP_UI
void wifi_allow_power_save(bool enable) {
#if CONFIG_PM_ENABLE
  // held while power saving is off; only app_main and the httpd task get here,
  // the server starts after the first call
  static esp_pm_lock_handle_t awake = NULL;
  static bool held = false;
  if (awake == NULL &&
      esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "no_ps", &awake) != ESP_OK) {
    ESP_LOGE(TAG, "no lock against light sleep");
  }
  if (awake != NULL && held == enable) {
    esp_err_t err = enable ? esp_pm_lock_release(awake) : esp_pm_lock_acquire(awake);
    if (err == ESP_OK) {
      held = !enable;
    }
  }
#endif
  if (wifi_ps_lock()) {
    ps_allowed = enable;
    wifi_update_ps_mode();
    wifi_ps_unlock();
  }
}
#endif

static esp_netif_t *esp_wifi_netif = NULL;

static esp_netif_ip_info_t ip_info = {{0}, {0}, {0}};
static bool connected = false;
static SemaphoreHandle_t connIpSemaphoreHandle = NULL;
static volatile bool wifi_suppressed_for_takeover = false;
/* station associated with an AP (WIFI_EVENT_STA_CONNECTED .. DISCONNECTED) */
static volatile bool wifi_associated = false;
// Improv is trying new credentials: don't reconnect on a disconnect
static volatile bool wifi_reconnect_held = false;
/* leaving the AP for esp_restart(): don't reconnect */
static volatile bool wifi_leaving = false;

/* The event group allows multiple bits for each event,
   but we only care about one event - are we connected
   to the AP with an IP? */

/*
 * On esp_restart(), leave the AP and wait for the driver to confirm it.
 *
 * esp_wifi_stop() (IDF's own shutdown handler) also leaves the AP, but the
 * chip resets right after it. If the AP doesn't get the deauth, it keeps our
 * association, and with PMF (WPA3) it rejects the next association once
 * while it checks the old one (seen after every reset without leaving: the
 * join takes ~2 s longer). In 3 early test restarts (none in ~70 later ones)
 * the join took that much longer and ended on a weaker AP of the same
 * network.
 *
 * IDF runs shutdown handlers in reverse order of registration: this one is
 * registered after the Wi-Fi driver's, so it runs before esp_wifi_stop().
 */
static void wifi_leave_on_restart(void) {
  if (!wifi_associated) {
    return;
  }
  wifi_leaving = true;
  if (esp_wifi_disconnect() != ESP_OK) {
    return;
  }
  // The DISCONNECTED event clears wifi_associated. If esp_restart() was
  // called from the event task itself, the event can't run: wait the 200 ms.
  if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING &&
      !xPortInIsrContext()) {
    for (int i = 0; i < 20 && wifi_associated; i++) {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }
}

/*
 * After the Wi-Fi start: the driver's own log at INFO shows each join step
 * (scan result, init -> auth -> assoc -> run, and rejections), which explains
 * a slow join or a join to an unexpected AP. Its init lines (buffer counts)
 * stay off: they come before this.
 */
static void wifi_after_start(void) {
  esp_err_t err = esp_register_shutdown_handler(wifi_leave_on_restart);
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {  // INVALID_STATE: already
    ESP_LOGW(TAG, "shutdown handler not registered: %s", esp_err_to_name(err));
  }
  esp_log_level_set("wifi", ESP_LOG_INFO);
}

/*
 * Scan all channels and join the strongest AP with the configured SSID. The
 * driver negotiates the encryption with the AP; we only set the weakest mode
 * to accept: open without a password, WPA or better (WPA2, WPA3) with one.
 */
static void wifi_sta_set_scan_config(wifi_config_t *cfg) {
  cfg->sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
  cfg->sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
  // Retry the strongest AP before moving on to the next one. With 0 (the IDF
  // default) one failed attempt is enough to join a weaker AP of the same
  // network, and the station stays there.
  cfg->sta.failure_retry_cnt = 2;
  cfg->sta.threshold.authmode =
      cfg->sta.password[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
  cfg->sta.pmf_cfg.capable = true;
  cfg->sta.pmf_cfg.required = false;
  cfg->sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
}

static const char *wifi_auth_name(wifi_auth_mode_t m) {
  switch (m) {
    case WIFI_AUTH_OPEN: return "open";
    case WIFI_AUTH_WEP: return "WEP";
    case WIFI_AUTH_WPA_PSK: return "WPA";
    case WIFI_AUTH_WPA2_PSK: return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK: return "WPA/WPA2";
    case WIFI_AUTH_WPA3_PSK: return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/WPA3";
    case WIFI_AUTH_OWE: return "OWE";
    default: return "other";
  }
}

/*
 * Wi-Fi login: the one saved in NVS and, without Improv, the one compiled in
 * (CONFIG_WIFI_SSID). They are tried in turns, LOGIN_TRIES failed attempts
 * each, the saved one first (CONFIG_WIFI_REPLACE_SAVED_LOGIN: the compiled one
 * first). The driver keeps its configuration in RAM only
 * (esp_wifi_set_storage()); a login goes to NVS in wifi_save_login(), once it
 * got an IP. So a wrong login in a new image can't replace a working one.
 */
#define LOGIN_TRIES 3

/* false: no SSID, erased flash, or the placeholder of older Kconfig defaults,
 * which images without a login saved to NVS */
static bool wifi_ssid_usable(const uint8_t *ssid) {
  return (ssid[0] != 0) && (ssid[0] != 0xff) &&
         (strncmp((const char *)ssid, "myssid", 32) != 0);
}

/* The login saved in NVS, prepared for connecting. Without a usable one the
 * SSID is empty: the driver doesn't connect then. Call after esp_wifi_init()
 * and before the first esp_wifi_set_config(). */
static void wifi_load_saved_login(wifi_config_t *cfg) {
  ESP_ERROR_CHECK(esp_wifi_get_config(WIFI_IF_STA, cfg));
  ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
  if (!wifi_ssid_usable(cfg->sta.ssid)) {
    memset(cfg->sta.ssid, 0, sizeof(cfg->sta.ssid));
    memset(cfg->sta.password, 0, sizeof(cfg->sta.password));
  }
  // never start with a BSSID pin, see wifi_pin_bssid()
  cfg->sta.bssid_set = false;
  cfg->sta.channel = 0;
  wifi_sta_set_scan_config(cfg);
}

esp_err_t wifi_save_login(void) {
  wifi_config_t cfg;
  esp_err_t err = esp_wifi_get_config(WIFI_IF_STA, &cfg);
  if (err == ESP_OK) {
    // The driver only writes to NVS what differs from its configuration in
    // RAM, so clear the login there first. That doesn't drop the connection.
    wifi_config_t empty = cfg;
    memset(empty.sta.ssid, 0, sizeof(empty.sta.ssid));
    memset(empty.sta.password, 0, sizeof(empty.sta.password));
    err = esp_wifi_set_config(WIFI_IF_STA, &empty);
  }
  if (err == ESP_OK) {
    esp_wifi_set_storage(WIFI_STORAGE_FLASH);
    err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err != ESP_OK) {
      esp_wifi_set_config(WIFI_IF_STA, &cfg);  // keep it for reconnects
    }
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Wi-Fi login not saved: %s", esp_err_to_name(err));
  } else {
    ESP_LOGI(TAG, "Wi-Fi login saved");
  }
  return err;
}

#if ENABLE_WIFI_PROVISIONING
// only the saved login; Improv tests and saves new ones itself
static const int s_login_count = 1;
static void wifi_login_failed(void) {}
static void wifi_login_works(void) {}
#else
// the login from NVS, SSID empty if there is no usable one
static uint8_t s_saved_ssid[32];
static uint8_t s_saved_password[64];
static bool s_login_compiled = false;  // the one in use
static int s_login_count = 0;          // usable and different ones
static int s_login_fails = 0;          // of the one in use, in a row

/* Zero-padded; no terminating zero in a 32 byte SSID / 64 byte password */
static void wifi_copy_field(uint8_t *dst, const char *src, size_t size) {
  size_t len = strlen(src);

  memset(dst, 0, size);
  memcpy(dst, src, len < size ? len : size);
}

static void wifi_set_login(wifi_config_t *cfg, bool compiled) {
  if (compiled) {
    wifi_copy_field(cfg->sta.ssid, WIFI_SSID, sizeof(cfg->sta.ssid));
    wifi_copy_field(cfg->sta.password, WIFI_PASSWORD,
                    sizeof(cfg->sta.password));
  } else {
    memcpy(cfg->sta.ssid, s_saved_ssid, sizeof(cfg->sta.ssid));
    memcpy(cfg->sta.password, s_saved_password, sizeof(cfg->sta.password));
  }
  cfg->sta.bssid_set = false;
  cfg->sta.channel = 0;
  wifi_sta_set_scan_config(cfg);
  s_login_compiled = compiled;
  s_login_fails = 0;
}

/* Choose the first login; cfg comes from wifi_load_saved_login() */
static void wifi_choose_login(wifi_config_t *cfg) {
  memcpy(s_saved_ssid, cfg->sta.ssid, sizeof(s_saved_ssid));
  memcpy(s_saved_password, cfg->sta.password, sizeof(s_saved_password));

  bool saved = (s_saved_ssid[0] != 0);
  bool compiled = wifi_ssid_usable((const uint8_t *)WIFI_SSID);
  if (saved && compiled &&
      strncmp((char *)s_saved_ssid, WIFI_SSID, sizeof(s_saved_ssid)) == 0 &&
      strncmp((char *)s_saved_password, WIFI_PASSWORD,
              sizeof(s_saved_password)) == 0) {
    compiled = false;  // the same
  }
  s_login_count = saved + compiled;
  if (s_login_count == 0) {
    ESP_LOGW(TAG, "no Wi-Fi login saved or compiled in, not connecting");
    return;
  }
#if CONFIG_WIFI_REPLACE_SAVED_LOGIN
  wifi_set_login(cfg, compiled);
#else
  wifi_set_login(cfg, !saved);
#endif
  ESP_LOGI(TAG, "using the %s Wi-Fi login%s",
           s_login_compiled ? "compiled" : "saved",
           s_login_count > 1 ? ", the other one if it fails" : "");
}

/* A connect attempt failed: change to the other login after LOGIN_TRIES */
static void wifi_login_failed(void) {
  if (s_login_count < 2 || ++s_login_fails < LOGIN_TRIES) {
    return;
  }
  wifi_config_t cfg;
  esp_err_t err = esp_wifi_get_config(WIFI_IF_STA, &cfg);
  if (err == ESP_OK) {
    wifi_set_login(&cfg, !s_login_compiled);
    err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Wi-Fi login not changed: %s", esp_err_to_name(err));
    return;
  }
  ESP_LOGW(TAG, "no connection, trying the %s Wi-Fi login",
           s_login_compiled ? "compiled" : "saved");
}

/* Got an IP: the compiled login replaces the saved one */
static void wifi_login_works(void) {
  s_login_fails = 0;
  if (s_login_compiled && wifi_save_login() == ESP_OK) {
    s_login_compiled = false;
    s_login_count = 1;
  }
}
#endif

// Event handler for catching system events
static void event_handler(void *arg, esp_event_base_t event_base, int event_id,
                          void *event_data) {
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
    if (s_login_count > 0) {
      esp_wifi_connect();
    }
  } else if (event_base == WIFI_EVENT &&
             event_id == WIFI_EVENT_STA_CONNECTED) {
    wifi_event_sta_connected_t *ev = (wifi_event_sta_connected_t *)event_data;
    if (wifi_suppressed_for_takeover) {
      // A connect attempt that was already running when Ethernet took over
      // (esp_wifi_disconnect() doesn't stop it) completes anyway. Leave at
      // once: Ethernet uses the same MAC, and the switch would send its
      // traffic here.
      ESP_LOGI(TAG, "associated while suppressed for ETH takeover, disconnecting");
      esp_wifi_disconnect();
      return;
    }
    wifi_associated = true;
    wifi_ap_record_t ap;
    int rssi = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? ap.rssi : 0;
    ESP_LOGI(TAG, "connected to %.*s, BSSID " MACSTR ", channel %u, %d dBm, %s",
             ev->ssid_len, (const char *)ev->ssid, MAC2STR(ev->bssid),
             ev->channel, rssi, wifi_auth_name(ev->authmode));
  } else if (event_base == WIFI_EVENT &&
             event_id == WIFI_EVENT_STA_DISCONNECTED) {
    wifi_event_sta_disconnected_t *ev =
        (wifi_event_sta_disconnected_t *)event_data;
    // Log each disconnect with its reason (esp_wifi_types.h,
    // wifi_err_reason_t). While the AP stays out of reach, the retries fail
    // every few seconds with the same reason: log those at most every 30 s.
    static uint8_t lastReason = 0;
    static int64_t lastLog = 0;
    static uint32_t notLogged = 0;
    int64_t now = esp_timer_get_time();
    if (!wifi_associated && ev->reason == lastReason &&
        now - lastLog < 30000000LL) {
      notLogged++;
    } else {
      char more[32] = "";
      if (notLogged > 0) {
        snprintf(more, sizeof(more), " (+%" PRIu32 " not logged)", notLogged);
      }
      ESP_LOGW(TAG, "%s, reason %u, %d dBm%s%s",
               wifi_associated ? "disconnected" : "connect failed",
               ev->reason, ev->rssi,
               wifi_suppressed_for_takeover ? ", suppressed for ETH" : "", more);
      lastReason = ev->reason;
      lastLog = now;
      notLogged = 0;
    }
    wifi_associated = false;
    xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
    connected = false;
    xSemaphoreGive(connIpSemaphoreHandle);

    if (wifi_leaving) {
      // esp_restart() is running, see wifi_leave_on_restart()
    } else if (wifi_reconnect_held) {
      // wifi_hold_reconnect(): Improv connects itself
    } else if (wifi_suppressed_for_takeover) {
      ESP_LOGI(TAG, "WiFi disconnected (suppressed for ETH takeover, not reconnecting)");
    } else if ((s_retry_num < WIFI_MAXIMUM_RETRY * s_login_count) ||
               (WIFI_MAXIMUM_RETRY == 0)) {
      wifi_login_failed();
      esp_wifi_connect();
      s_retry_num++;
      ESP_LOGV(TAG, "retry to connect to the AP");
    }

    ESP_LOGV(TAG, "connect to the AP fail");
  }
}

#if ENABLE_WIFI_PROVISIONING
static esp_timer_handle_t improv_stop_timer = NULL;
// the esp_timer task changes it, and the deinit task when it backs off
static volatile bool improv_running = false;

static void improv_stop_check_in(uint32_t ms) {
  esp_timer_stop(improv_stop_timer);  // not running: harmless error
  esp_timer_start_once(improv_stop_timer, (uint64_t)ms * 1000);
}

static void improv_deinit_task(void *arg) {
  (void)arg;
  size_t before = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  if (!improv_deinit_if_idle(IMPROV_IDLE_MS)) {
    // a host started talking after the timer's check: keep provisioning
    ESP_LOGI(TAG, "Improv host appeared, provisioning continues");
    improv_running = true;
    improv_stop_check_in(IMPROV_IDLE_MS);
    vTaskDelete(NULL);
  }
  ESP_LOGI(TAG, "Improv provisioning ended %lu s after boot, %d B freed",
           (unsigned long)(esp_timer_get_time() / 1000000),
           (int)(heap_caps_get_free_size(MALLOC_CAP_8BIT) - before));
  ESP_LOGI(TAG, "improv_deinit stack high-water mark: %u bytes",
           (unsigned)uxTaskGetStackHighWaterMark(NULL));
  vTaskDelete(NULL);
}

/*
 * One-shot esp_timer callback: ends Improv provisioning if it isn't needed any
 * more (see IMPROV_GRACE_MS), otherwise checks again later. improv_deinit()
 * needs more stack than the esp_timer task has left (48 bytes measured, an
 * overflow with the UDP logger on), so it runs in a task of its own that
 * exists only for this.
 */
static void improv_stop_timer_cb(void *arg) {
  (void)arg;
  if (!improv_running) {
    return;
  }
  uint32_t idle = improv_idle_ms();
  if (idle < IMPROV_IDLE_MS) {
    // a host is provisioning: wait until it has been quiet for a while
    improv_stop_check_in(IMPROV_IDLE_MS - idle);
    return;
  }
  bool haveIp;
  xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
  haveIp = connected;
  xSemaphoreGive(connIpSemaphoreHandle);
#if WIFI_IF_HAVE_ETH
  haveIp = haveIp || eth_get_ip(NULL);
#endif
  if (!haveIp) {
    // not provisioned or wrong credentials, no Ethernet: keep waiting for a
    // host. The got IP handlers check again once connected.
    improv_stop_check_in(IMPROV_MAX_MS);
    return;
  }
  if (xTaskCreate(improv_deinit_task, "improv_deinit", 3 * 1024, NULL, 1,
                  NULL) != pdPASS) {
    ESP_LOGE(TAG, "no memory for the improv deinit task, checking again");
    improv_stop_check_in(IMPROV_IDLE_MS);
    return;
  }
  improv_running = false;
}
#endif

void wifi_improv_other_ip(void) {
#if ENABLE_WIFI_PROVISIONING
  if (improv_running && improv_stop_timer) {
    improv_stop_check_in(IMPROV_GRACE_MS);
  }
#endif
}

/** Event handler for IP_EVENT_STA_GOT_IP */
static void got_ip_event_handler(void *arg, esp_event_base_t event_base,
                                 int32_t event_id, void *event_data) {
  ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
  if (!network_is_our_netif(NETWORK_INTERFACE_DESC_STA, event->esp_netif)) {
    return;
  }

  if (wifi_suppressed_for_takeover) {
    // see WIFI_EVENT_STA_CONNECTED in event_handler()
    ESP_LOGI(TAG, "got IP while suppressed for ETH takeover, disconnecting");
    esp_wifi_disconnect();
    return;
  }

  xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);

  memcpy((void *)&ip_info, (const void *)&event->ip_info,
         sizeof(esp_netif_ip_info_t));
  connected = true;

  xSemaphoreGive(connIpSemaphoreHandle);

  // Log WiFi MAC for verification
  uint8_t wifi_mac[ETH_ADDR_LEN];
  if (network_get_unified_mac_internal(wifi_mac) == ESP_OK) {
    ESP_LOGI(TAG, "WiFi MAC: %02X:%02X:%02X:%02X:%02X:%02X",
             wifi_mac[0], wifi_mac[1], wifi_mac[2],
             wifi_mac[3], wifi_mac[4], wifi_mac[5]);
  }

  ESP_LOGI(TAG, "Wifi Got IP Address");
  ESP_LOGI(TAG, "~~~~~~~~~~~");
  ESP_LOGI(TAG, "WIFIIP:" IPSTR, IP2STR(&ip_info.ip));
  ESP_LOGI(TAG, "WIFIMASK:" IPSTR, IP2STR(&ip_info.netmask));
  ESP_LOGI(TAG, "WIFIGW:" IPSTR, IP2STR(&ip_info.gw));
  ESP_LOGI(TAG, "~~~~~~~~~~~");

  s_retry_num = 0;
  wifi_login_works();

#if ENABLE_WIFI_PROVISIONING
  if (improv_running && improv_stop_timer) {
    improv_stop_check_in(IMPROV_GRACE_MS);
  }
#endif
}

static void lost_ip_event_handler(void *arg, esp_event_base_t event_base,
                                  int32_t event_id, void *event_data) {
  ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
  if (!network_is_our_netif(NETWORK_INTERFACE_DESC_STA, event->esp_netif)) {
    return;
  }

  // const esp_netif_ip_info_t *ip_info = &event->ip_info;

  xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);

  memcpy((void *)&ip_info, (const void *)&event->ip_info,
         sizeof(esp_netif_ip_info_t));
  connected = false;

  xSemaphoreGive(connIpSemaphoreHandle);

  ESP_LOGI(TAG, "Wifi Lost IP Address");
}

/**
 */
/**
 * @brief Record of the AP the station is associated with
 *
 * Use this instead of esp_wifi_sta_get_ap_info(): called while the station is
 * not associated (Wi-Fi off during Ethernet, or reconnecting), the Wi-Fi
 * driver logs "Haven't to connect to a suitable AP now!" on every call.
 *
 * @param[out] ap record of the current AP
 * @return true if associated and @p ap is filled in, false otherwise
 */
bool wifi_get_ap_record(wifi_ap_record_t *ap) {
  return wifi_associated && esp_wifi_sta_get_ap_info(ap) == ESP_OK;
}

void wifi_hold_reconnect(bool hold) {
  wifi_reconnect_held = hold;
  if (!hold) {
    s_retry_num = 0;
  }
}

bool wifi_idle_power_save(void) {
  return wifi_associated && !wifi_is_suppressed() &&
         (wifi_idle_ps_mode() != WIFI_PS_NONE);
}

uint32_t wifi_idle_power_save_count(void) { return ps_idle_count; }

bool wifi_improv_active(void) {
#if ENABLE_WIFI_PROVISIONING
  return improv_is_active();
#else
  return false;
#endif
}

bool wifi_get_ip(esp_netif_ip_info_t *ip) {
  xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);

  if (ip) {
    memcpy((void *)ip, (const void *)&ip_info, sizeof(esp_netif_ip_info_t));
  }
  bool _connected = connected;

  xSemaphoreGive(connIpSemaphoreHandle);

  return _connected;
}

void wifi_suppress_for_takeover(void) {
    wifi_suppressed_for_takeover = true;
    ESP_LOGI(TAG, "WiFi suppressed for Ethernet takeover");
}

void wifi_clear_suppression(bool reconnect) {
    wifi_suppressed_for_takeover = false;
    ESP_LOGI(TAG, "WiFi suppression cleared (reconnect=%d)", reconnect);
    if (reconnect) {
        s_retry_num = 0;
        esp_wifi_connect();
    }
}

bool wifi_playback_active(void) { return ps_playback_active; }

bool wifi_is_suppressed(void) {
    return wifi_suppressed_for_takeover;
}

/**
 * @brief Join only the AP with this BSSID, or any AP of the SSID again
 *
 * For a stereo pair: the follower moves to the leader's AP so both share
 * the TSF. The pin lives in RAM only: the Wi-Fi configuration in flash keeps
 * bssid_set off, so after a reboot the station joins the strongest AP again.
 * Reconnects at once (the connection drops for a moment).
 *
 * @param bssid AP to pin to, NULL to unpin
 * @param channel the AP's channel (0: unknown); with it the station scans
 *        only that channel
 * @return ESP_OK, or the error of esp_wifi_get_config()/esp_wifi_set_config()
 */
esp_err_t wifi_pin_bssid(const uint8_t *bssid, uint8_t channel) {
  wifi_config_t cfg;
  esp_err_t err = esp_wifi_get_config(WIFI_IF_STA, &cfg);
  if (err != ESP_OK) {
    return err;
  }
  if (bssid != NULL) {
    if (cfg.sta.bssid_set && memcmp(cfg.sta.bssid, bssid, 6) == 0) {
      return ESP_OK;
    }
    memcpy(cfg.sta.bssid, bssid, 6);
    cfg.sta.bssid_set = true;
    if (channel != 0) {
      // only that channel instead of all (~13 x ~150 ms)
      cfg.sta.channel = channel;
      cfg.sta.scan_method = WIFI_FAST_SCAN;
    }
  } else {
    if (!cfg.sta.bssid_set) {
      return ESP_OK;
    }
    cfg.sta.bssid_set = false;
    cfg.sta.channel = 0;
    wifi_sta_set_scan_config(&cfg);
  }

  // RAM only, see wifi_load_saved_login()
  err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
  if (err != ESP_OK) {
    return err;
  }

  s_retry_num = 0;
  if (bssid == NULL) {
    // the current AP is fine: the pin only mattered for the next connect
    ESP_LOGI(TAG, "BSSID pin removed");
    if (!wifi_associated && !wifi_suppressed_for_takeover) {
      esp_wifi_connect();
    }
    return ESP_OK;
  }
  ESP_LOGI(TAG, "pinned to BSSID " MACSTR ", reconnecting", MAC2STR(bssid));
  if (wifi_suppressed_for_takeover) {
    return ESP_OK;
  }
  if (wifi_associated) {
    // the disconnect event reconnects with the new configuration
    esp_wifi_disconnect();
  } else {
    esp_wifi_connect();
  }

  return ESP_OK;
}

/**
 */
void wifi_start(void) {
  if (!connIpSemaphoreHandle) {
    connIpSemaphoreHandle = xSemaphoreCreateMutex();
  }
  if (!ps_mutex) {
    ps_mutex = xSemaphoreCreateMutexStatic(&ps_mutex_buffer);
  }

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));

  esp_netif_inherent_config_t esp_netif_config =
      ESP_NETIF_INHERENT_DEFAULT_WIFI_STA();
  // Warning: the interface desc is used in tests to capture actual connection
  // details (IP, gw, mask)
  esp_netif_config.if_desc = NETWORK_INTERFACE_DESC_STA;
  esp_netif_config.route_prio = 128;
  esp_wifi_netif = esp_netif_create_wifi(WIFI_IF_STA, &esp_netif_config);
  esp_wifi_set_default_wifi_sta_handlers();

#if ENABLE_WIFI_PROVISIONING
  /* Start Wi-Fi station */
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

  ESP_ERROR_CHECK(esp_wifi_set_protocol(
      WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N));

  ESP_ERROR_CHECK(esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT40));

  wifi_config_t wifi_config;
  wifi_load_saved_login(&wifi_config);
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

  ESP_ERROR_CHECK(esp_event_handler_register(
      WIFI_EVENT, ESP_EVENT_ANY_ID, (esp_event_handler_t)&event_handler, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                             &got_ip_event_handler, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP,
                                             &lost_ip_event_handler, NULL));

  ESP_ERROR_CHECK(esp_wifi_start());
  wifi_after_start();
  if (wifi_ps_lock()) {
    wifi_update_ps_mode();
    wifi_ps_unlock();
  }

#ifdef CONFIG_SNAPCLIENT_WIFI_TX_POWER_CONTROL
  {
    int32_t tx_raw = WIFI_TX_POWER_MAX;
    settings_get_wifi_tx_power(&tx_raw);
    wifi_set_tx_power(tx_raw);
  }
#endif

  ESP_LOGI(TAG, "Starting provisioning");

  improv_running = true;
  improv_init();
  /* ends provisioning when it isn't needed any more, see IMPROV_GRACE_MS;
     the got IP handler moves the first check earlier */
  if (improv_stop_timer == NULL) {
    const esp_timer_create_args_t timer_args = {
        .callback = &improv_stop_timer_cb,
        .name = "improv_stop",
    };
    if (esp_timer_create(&timer_args, &improv_stop_timer) != ESP_OK) {
      ESP_LOGW(TAG, "failed to create the improv stop timer");
      improv_stop_timer = NULL;
    } else {
      bool ethIp = false;
#if WIFI_IF_HAVE_ETH
      ethIp = eth_get_ip(NULL);  // Ethernet may have been faster
#endif
      improv_stop_check_in(ethIp ? IMPROV_GRACE_MS : IMPROV_MAX_MS);
    }
  }
#else
  /* Start Wi-Fi station */
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

  wifi_config_t wifi_config;
  wifi_load_saved_login(&wifi_config);
  wifi_choose_login(&wifi_config);
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

  ESP_ERROR_CHECK(esp_event_handler_register(
      WIFI_EVENT, ESP_EVENT_ANY_ID, (esp_event_handler_t)&event_handler, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                             &got_ip_event_handler, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP,
                                             &lost_ip_event_handler, NULL));

  ESP_ERROR_CHECK(esp_wifi_start());
  wifi_after_start();
  if (wifi_ps_lock()) {
    wifi_update_ps_mode();
    wifi_ps_unlock();
  }

#ifdef CONFIG_SNAPCLIENT_WIFI_TX_POWER_CONTROL
  {
    int32_t tx_raw = WIFI_TX_POWER_MAX;
    settings_get_wifi_tx_power(&tx_raw);
    wifi_set_tx_power(tx_raw);
  }
#endif

  if (s_login_count > 0) {
    ESP_LOGI(TAG, "wifi_init_sta finished. Trying to connect to %.32s",
             (const char *)wifi_config.sta.ssid);
  }
#endif
}

/**
 * Set WiFi power save mode based on playback state.
 * enable=false pins the radio awake during playback for best throughput,
 * enable=true returns it to the configured idle mode.
 */
void wifi_set_power_save(bool enable) {
  if (!wifi_ps_lock()) {
    return;
  }
  if (enable && ps_playback_active && wifi_idle_power_save()) {
    ps_idle_count++;
  }
  ps_playback_active = !enable;
  wifi_update_ps_mode();
  wifi_ps_unlock();
}

/**
 * Limit WiFi power save while looking for the snapserver via mDNS.
 * active=true caps the mode at MIN_MODEM, active=false restores it.
 */
void wifi_set_discovery_active(bool active) {
  if (!wifi_ps_lock()) {
    return;
  }
  ps_discovery_active = active;
  wifi_update_ps_mode();
  wifi_ps_unlock();
}
