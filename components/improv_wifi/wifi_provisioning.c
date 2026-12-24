/*
 * wifi_provisioning.c
 *
 *  Created on: Apr 28, 2024
 *      Author: karl
 */
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/projdefs.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "improv_serial.h"
#include "wifi_interface.h"
#include "wifi_provisioning.h"

#ifdef CONFIG_ESP_CONSOLE_UART_DEFAULT
#include "driver/uart.h"
#endif

#ifdef CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
#include "driver/usb_serial_jtag.h"
#endif

#define TAG "IMPROV"

#ifdef CONFIG_PM_ENABLE
// UART RX doesn't work in light sleep, so stay awake while Improv is active
static esp_pm_lock_handle_t improv_pm_lock = NULL;
#endif

// time of the last Improv command (ms since boot), written by the Improv task,
// read by the timer that ends provisioning; 32 bit, so no torn reads
static volatile uint32_t lastActivityMs = 0;
static volatile bool activitySeen = false;

// held while a chunk of serial input is parsed and answered, and while
// improv_deinit_if_idle() decides and tears down: a command is either handled
// completely before the end, or it sees the end and is dropped. Without it,
// a command that came in right after the idle check got its answer and then
// the UART went away under the host (seen with a web flasher at ~17 s).
static StaticSemaphore_t improvLockBuf;
static SemaphoreHandle_t improvLock = NULL;
static bool improvClosing = false;  // only changed with improvLock held
// from improv_init() until improv_deinit_if_idle() has torn everything down
static volatile bool improvActive = false;

static void improv_handle_input(const uint8_t *data, int len) {
  xSemaphoreTake(improvLock, portMAX_DELAY);
  if (!improvClosing) {
    improv_serial_handle(data, len);
  }
  xSemaphoreGive(improvLock);
}

void improv_note_activity(void) {
  lastActivityMs = (uint32_t)(esp_timer_get_time() / 1000);
  activitySeen = true;
}

uint32_t improv_idle_ms(void) {
  if (!activitySeen) {
    return UINT32_MAX;
  }
  uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
  return now - lastActivityMs;
}

#if CONFIG_SNAPCLIENT_HEAP_DIAG
// log the Improv task's stack high-water mark whenever it drops
static void improv_log_stack(void) {
  static UBaseType_t lowest = UINT32_MAX;
  UBaseType_t hwm = uxTaskGetStackHighWaterMark(NULL);
  if (hwm < lowest) {
    lowest = hwm;
    ESP_LOGI(TAG, "stack high-water mark now %u bytes", (unsigned)hwm);
  }
}
#else
static inline void improv_log_stack(void) {}
#endif

#ifdef CONFIG_ESP_CONSOLE_UART_DEFAULT
#define RD_BUF_SIZE (UART_HW_FIFO_LEN(UART_NUM_0))
#define PATTERN_CHR_NUM (3)
#endif

#ifdef CONFIG_ESP_CONSOLE_UART_DEFAULT
static TaskHandle_t t_improv_uart_task = NULL;
static const int uart_buffer_size = 2 * RD_BUF_SIZE;
static QueueHandle_t uart_queue;
static uart_port_t uart_num = UART_NUM_0;
#endif

#ifdef CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
static TaskHandle_t t_usb_serial_task = NULL;
#define USB_SERIAL_BUF_SIZE 256
#endif

#ifdef CONFIG_ESP_CONSOLE_UART_DEFAULT
void uart_event_handler(void) {
  uart_event_t event;
  uint8_t dtmp[RD_BUF_SIZE];

  // Waiting for UART event.
  if (xQueueReceive(uart_queue, (void *)&event, (TickType_t)portMAX_DELAY)) {
    bzero(dtmp, RD_BUF_SIZE);
    // ESP_LOGD(TAG, "uart[%d] event:", uart_num);
    switch (event.type) {
      // Event of UART receving data
      /* We'd better handler data event fast, there would be much more data
      events than other types of events. If we take too much time on data event,
      the queue might be full. */
      case UART_DATA: {
        // the event only wakes us up: take what is there, never wait for
        // event.size bytes (after an overflow flush they may never come,
        // and the read would swallow the next frames)
        int len;
        while ((len = uart_read_bytes(uart_num, dtmp, RD_BUF_SIZE, 0)) > 0) {
          improv_handle_input(dtmp, len);
        }
        improv_log_stack();
        break;
      }
      // Event of HW FIFO overflow detected
      case UART_FIFO_OVF:
        ESP_LOGW(TAG, "UART RX FIFO overflow, input dropped");

        // If fifo overflow happened, you should consider adding flow control
        // for your application. The ISR has already reset the rx FIFO, As an
        // example, we directly flush the rx buffer here in order to read more
        // data.
        uart_flush_input(uart_num);
        xQueueReset(uart_queue);
        break;
      // Event of UART ring buffer full
      case UART_BUFFER_FULL:
        ESP_LOGW(TAG, "UART RX buffer full, input dropped");
        // If buffer full happened, you should consider increasing your buffer
        // size As an example, we directly flush the rx buffer here in order to
        // read more data.
        uart_flush_input(uart_num);
        xQueueReset(uart_queue);
        break;
      // Others
      default:
        ESP_LOGW(TAG, "UART event %d", event.type);
        break;
    }
  }
}

static void improv_uart_task(void *pvParameters) {
  while (1) {
    uart_event_handler();
  }
}
#endif

#ifdef CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
static void usb_serial_improv_task(void *pvParameters) {
  uint8_t buf[USB_SERIAL_BUF_SIZE];
  
  ESP_LOGD(TAG, "USB Serial JTAG Improv task started");
  
  while (1) {
    // Read data from USB Serial JTAG
    int len = usb_serial_jtag_read_bytes(buf, USB_SERIAL_BUF_SIZE, pdMS_TO_TICKS(100));
    
    if (len > 0) {
      ESP_LOGD(TAG, "[USB SERIAL DATA]: %d bytes", len);
      improv_handle_input(buf, len);
      improv_log_stack();
    }
    
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}
#endif

void improv_serial_write(const uint8_t *txData, size_t length) {
#ifdef CONFIG_ESP_CONSOLE_UART_DEFAULT
  uart_write_bytes(uart_num, txData, length);
  // log output shares the UART: a line written while the frame is still in
  // the TX buffer lands in the middle of it and breaks its checksum
  uart_wait_tx_done(uart_num, pdMS_TO_TICKS(100));
#endif

#ifdef CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
  usb_serial_jtag_write_bytes((const char *)txData, length, pdMS_TO_TICKS(100));
#endif
}

// stop a connection or a connect attempt; wait until the station is
// disassociated (true) or give up after ~5 s
static bool improv_wait_disconnected(void) {
  wifi_ap_record_t apRec;

  esp_wifi_disconnect();  // also ends a connect attempt that is still running
  for (int i = 0; i < 50; i++) {
    vTaskDelay(pdMS_TO_TICKS(100));
    if (!wifi_get_ap_record(&apRec)) {
      return true;
    }
    esp_wifi_disconnect();
  }
  return false;
}

// set the station config; a connect attempt that is still running refuses
// it (ESP_ERR_WIFI_STATE), so stop it and try again
static esp_err_t improv_set_config(wifi_config_t *cfg) {
  esp_err_t err = ESP_FAIL;

  for (int i = 0; i < 20; i++) {
    err = esp_wifi_set_config(WIFI_IF_STA, cfg);
    if (err != ESP_ERR_WIFI_STATE) {
      break;
    }
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  return err;
}

int improv_wifi_scan(improv_scan_entry_t *entries, int max) {
  uint16_t number = 16;
  // 16 records are ~1.4 KB: on the heap for the scan only, not on the stack
  // of the Improv task for as long as provisioning runs
  wifi_ap_record_t *ap_info = calloc(number, sizeof(wifi_ap_record_t));
  if (ap_info == NULL) {
    ESP_LOGW(TAG, "no memory for the scan result");
    return 0;
  }
  ESP_LOGD(TAG, "Starting WiFi scan for improv");
  int64_t t0 = esp_timer_get_time();
  // While the station tries to connect, a scan is refused (ESP_ERR_WIFI_STATE)
  // or comes back empty. Hold the reconnects and let the running attempt end
  // (aborting it with a disconnect left the following scans empty too).
  wifi_ap_record_t apRec;
  bool held = !wifi_get_ap_record(&apRec);
  if (held) {
    wifi_hold_reconnect(true);
  }
  esp_err_t err = ESP_ERR_WIFI_STATE;
  uint16_t found = 0;
  for (int i = 0; i < 100; i++) {
    err = esp_wifi_scan_start(NULL, true);
    if (err == ESP_OK) {
      esp_wifi_scan_get_ap_num(&found);
      if ((found > 0) || (esp_timer_get_time() - t0 > 6000000)) {
        break;
      }
    } else if (err != ESP_ERR_WIFI_STATE) {
      break;
    }
    // refused or empty right after boot: try again shortly
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  if (held) {
    wifi_hold_reconnect(false);
    if (!wifi_get_ap_record(&apRec)) {
      esp_wifi_connect();
    }
  }
  ESP_LOGD(TAG, "Max AP number ap_info can hold = %u", number);
  // get_ap_records() frees the scan result: get_ap_num() would return 0 now
  if (err == ESP_OK) {
    err = esp_wifi_scan_get_ap_records(&number, ap_info);
  }
  if (err != ESP_OK) {
    // e.g. the scan didn't run: an empty list, not an abort
    ESP_LOGW(TAG, "Wi-Fi scan failed: %s", esp_err_to_name(err));
    number = 0;
  }
  ESP_LOGI(TAG, "scan: %u networks in %lu ms", number,
           (unsigned long)((esp_timer_get_time() - t0) / 1000));

  int n = 0;
  for (int i = 0; (i < number) && (n < max); i++) {
    // ssid is zero-terminated in wifi_ap_record_t (33 bytes)
    memcpy(entries[n].ssid, ap_info[i].ssid, sizeof(entries[n].ssid));
    entries[n].ssid[sizeof(entries[n].ssid) - 1] = 0;
    entries[n].rssi = ap_info[i].rssi;
    entries[n].secured = (ap_info[i].authmode != WIFI_AUTH_OPEN);
    n++;
  }
  free(ap_info);

  return n;
}

/*
 * Try new credentials from the host. The Wi-Fi layer doesn't reconnect while
 * this runs (it would race the new config). They go to NVS only once they
 * work; if they don't, the previous ones are restored: a typo or a power cut
 * doesn't lose a working network.
 */
bool improv_wifi_connect(const char *ssid, const char *password) {
  wifi_ap_record_t apRec;
  wifi_config_t oldConfig;
  wifi_config_t wifi_config;

  // check before dropping the current connection
  size_t ssidLen = strlen(ssid);
  size_t passLen = strlen(password);
  if ((ssidLen > sizeof(wifi_config.sta.ssid)) ||
      (passLen > sizeof(wifi_config.sta.password))) {
    ESP_LOGW(TAG, "SSID (%u) or password (%u) too long", (unsigned)ssidLen,
             (unsigned)passLen);
    return false;
  }
  if (esp_wifi_get_config(WIFI_IF_STA, &oldConfig) != ESP_OK) {
    return false;
  }

  wifi_hold_reconnect(true);
  improv_wait_disconnected();

  wifi_config = oldConfig;
  // a 32 byte SSID / 64 byte password has no terminating zero
  memset(wifi_config.sta.ssid, 0, sizeof(wifi_config.sta.ssid));
  memset(wifi_config.sta.password, 0, sizeof(wifi_config.sta.password));
  memcpy(wifi_config.sta.ssid, ssid, ssidLen);
  memcpy(wifi_config.sta.password, password, passLen);
  // a BSSID pin (web UI) belongs to the old network
  wifi_config.sta.bssid_set = false;
  wifi_config.sta.channel = 0;
  wifi_config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
  // weakest mode to accept, as in wifi_interface.c: open only without password
  wifi_config.sta.threshold.authmode =
      password[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;

  bool ok = false;
  esp_err_t err = improv_set_config(&wifi_config);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "new Wi-Fi config not set: %s", esp_err_to_name(err));
  } else {
    esp_wifi_connect();
    // the connection is up once it has an IP (~10 s at most)
    for (int i = 0; i < 30; i++) {
      vTaskDelay(pdMS_TO_TICKS(500));
      if (improv_wifi_is_connected()) {
        ok = true;
        break;
      }
    }
  }

  if (ok) {
    wifi_save_login();
  } else {
    ESP_LOGW(TAG, "can't connect with the new credentials, keeping the old");
    improv_wait_disconnected();
    err = improv_set_config(&oldConfig);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "old Wi-Fi config not restored: %s", esp_err_to_name(err));
    }
  }
  wifi_hold_reconnect(false);
  if (!ok && !wifi_get_ap_record(&apRec)) {
    esp_wifi_connect();
  }

  return ok;
}

// provisioned means reachable: with an IP, so the URL sent along is valid
bool improv_wifi_is_connected(void) {
  esp_netif_ip_info_t ip_info;

  return wifi_get_ip(&ip_info);
}

void improv_wifi_get_local_ip(uint8_t *address) {
  esp_netif_ip_info_t ip_info;

  /* Wait a short time for an IP to become available. Improv frequently asks
     for the local IP during onboarding; when called too early we should
     wait briefly rather than returning 0.0.0.0 immediately. */
  const TickType_t timeout = pdMS_TO_TICKS(2000); /* 2s */
  TickType_t start = xTaskGetTickCount();

  while (wifi_get_ip(&ip_info) == false) {
    if ((xTaskGetTickCount() - start) > timeout) {
      ESP_LOGW(TAG, "%s: no valid IP available after timeout", __func__);
      /* return all-zero address (caller should handle this) */
      address[0] = 0;
      address[1] = 0;
      address[2] = 0;
      address[3] = 0;
      return;
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }

  address[0] = (uint8_t)(ip_info.ip.addr & 0xFF);
  address[1] = (uint8_t)((ip_info.ip.addr >> 8) & 0xFF);
  address[2] = (uint8_t)((ip_info.ip.addr >> 16) & 0xFF);
  address[3] = (uint8_t)((ip_info.ip.addr >> 24) & 0xFF);

  ESP_LOGD(TAG, "%d.%d.%d.%d", address[0], address[1], address[2], address[3]);
}

#define IMPROV_STR_(x) #x
#define IMPROV_STR(x) IMPROV_STR_(x)

void improv_init(void) {
  if (improvLock == NULL) {
    improvLock = xSemaphoreCreateMutexStatic(&improvLockBuf);
  }
  improvClosing = false;
  // literals and the app description (static): improv_serial keeps the
  // pointers. The version is the build's (git describe), as on Device Info.
  if (!improv_serial_start("esp32_snapclient", esp_app_get_description()->version,
                           "snapclient",
                           "http://{LOCAL_IPV4}:" IMPROV_STR(CONFIG_WEB_PORT))) {
    ESP_LOGE(TAG, "no memory for Improv");
    return;
  }
  improvActive = true;

#ifdef CONFIG_PM_ENABLE
  if (improv_pm_lock == NULL &&
      esp_pm_lock_create(ESP_PM_APB_FREQ_MAX, 0, "improv", &improv_pm_lock) ==
          ESP_OK) {
    esp_pm_lock_acquire(improv_pm_lock);
  }
#endif

#ifdef CONFIG_ESP_CONSOLE_UART_DEFAULT
  // Set UART number from config
  uart_num = CONFIG_ESP_CONSOLE_UART_NUM;
  
  // Install UART driver using an event queue here
  ESP_LOGI(TAG, "Installing UART%d driver for Improv", uart_num);
  esp_err_t ret = uart_driver_install(uart_num, uart_buffer_size,
                                      uart_buffer_size, 10, &uart_queue, 0);

  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "Failed to install UART driver: %s", esp_err_to_name(ret));
  } else {
    // measured peak (LyraT, HEAP_DIAG logging on): 2.9 KB in the Wi-Fi scan,
    // 2.8 KB connecting with new or wrong credentials, ~0.7 KB idle
    BaseType_t task_ret = xTaskCreatePinnedToCore(&improv_uart_task, "improv_uart", 4 * 1024, NULL, 4,
                          &t_improv_uart_task, tskNO_AFFINITY);
    ESP_LOGD(TAG, "UART Improv task created: %d (handle: %p)", task_ret, t_improv_uart_task);
  }
#endif

#ifdef CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
  // Initialize USB Serial JTAG driver
  ESP_LOGI(TAG, "Initializing USB Serial JTAG for Improv");
  
  usb_serial_jtag_driver_config_t usb_serial_config = {
    .rx_buffer_size = USB_SERIAL_BUF_SIZE * 2,
    .tx_buffer_size = USB_SERIAL_BUF_SIZE * 2,
  };
  
  esp_err_t usb_ret = usb_serial_jtag_driver_install(&usb_serial_config);
  if (usb_ret == ESP_OK) {
    ESP_LOGD(TAG, "USB Serial JTAG driver installed successfully");

    // Create USB Serial task
    // measured on an ESP32-S3 (HEAP_DIAG): peak 3.0 KB (failed connect),
    // scan 2.8 KB
    BaseType_t usb_task_ret = xTaskCreatePinnedToCore(&usb_serial_improv_task, "usb_improv",
                              5 * 1024, NULL, 4, &t_usb_serial_task, tskNO_AFFINITY);
    ESP_LOGD(TAG, "USB Serial task creation result: %d (handle: %p)", usb_task_ret, t_usb_serial_task);
  } else {
    ESP_LOGW(TAG, "Failed to install USB Serial JTAG driver: %s", esp_err_to_name(usb_ret));
  }
#endif
}

bool improv_deinit_if_idle(uint32_t min_idle_ms) {
  if (improvLock == NULL) {
    return true;  // never started
  }
  // waits for a command in progress (a connect takes up to ~15 s); the Improv
  // tasks then sit in their read or wait for the lock, so deleting them is safe
  xSemaphoreTake(improvLock, portMAX_DELAY);
  if (improv_idle_ms() < min_idle_ms) {
    xSemaphoreGive(improvLock);
    return false;
  }
  improvClosing = true;
#ifdef CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
  if (t_usb_serial_task) {
    vTaskDelete(t_usb_serial_task);
    t_usb_serial_task = NULL;
    usb_serial_jtag_driver_uninstall();
    ESP_LOGI(TAG, "USB Serial JTAG deinitialized");
  }
#endif

#ifdef CONFIG_ESP_CONSOLE_UART_DEFAULT
  if (t_improv_uart_task) {
    ESP_LOGI(TAG, "improv_uart stack high-water mark: %u bytes",
             (unsigned)uxTaskGetStackHighWaterMark(t_improv_uart_task));
    vTaskDelete(t_improv_uart_task);
    uart_driver_delete(uart_num);
    t_improv_uart_task = NULL;
    ESP_LOGI(TAG, "UART%d deinitialized", uart_num);
  }
#endif
  xSemaphoreGive(improvLock);

  improv_serial_stop();

#ifdef CONFIG_PM_ENABLE
  if (improv_pm_lock) {
    esp_pm_lock_release(improv_pm_lock);
    esp_pm_lock_delete(improv_pm_lock);
    improv_pm_lock = NULL;
  }
#endif
  improvActive = false;
  return true;
}

bool improv_is_active(void) { return improvActive; }

void improv_deinit(void) { improv_deinit_if_idle(0); }
