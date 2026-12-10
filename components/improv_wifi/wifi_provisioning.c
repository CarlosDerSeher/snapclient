/*
 * wifi_provisioning.c
 *
 *  Created on: Apr 28, 2024
 *      Author: karl
 */
#include <stdlib.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/projdefs.h"
#include "freertos/task.h"
#include "improv_wrapper.h"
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
      case UART_DATA:
        ESP_LOGD(TAG, "[UART DATA]: %d bytes", event.size);

        uart_read_bytes(uart_num, dtmp, event.size, portMAX_DELAY);
        // ESP_LOGD(TAG, "[DATA EVT]:");
        improv_wifi_handle_serial(dtmp, event.size);
        improv_log_stack();
        break;
      // Event of HW FIFO overflow detected
      case UART_FIFO_OVF:
        ESP_LOGD(TAG, "hw fifo overflow");

        // If fifo overflow happened, you should consider adding flow control
        // for your application. The ISR has already reset the rx FIFO, As an
        // example, we directly flush the rx buffer here in order to read more
        // data.
        uart_flush_input(uart_num);
        xQueueReset(uart_queue);
        break;
      // Event of UART ring buffer full
      case UART_BUFFER_FULL:
        ESP_LOGD(TAG, "ring buffer full");
        // If buffer full happened, you should consider increasing your buffer
        // size As an example, we directly flush the rx buffer here in order to
        // read more data.
        uart_flush_input(uart_num);
        xQueueReset(uart_queue);
        break;
      // Others
      default:
        ESP_LOGD(TAG, "uart event type: %d", event.type);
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
      improv_wifi_handle_serial(buf, len);
      improv_log_stack();
    }
    
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}
#endif

void uart_write(const unsigned char *txData, int length) {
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

bool improv_wifi_is_connected(void);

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

void improv_wifi_scan(unsigned char *scanResponse, int bufLen,
                      uint16_t *count) {
  uint16_t number = 16;
  // 16 records are ~1.4 KB: on the heap for the scan only, not on the stack
  // of the Improv task for as long as provisioning runs
  wifi_ap_record_t *ap_info = calloc(number, sizeof(wifi_ap_record_t));
  if (ap_info == NULL) {
    ESP_LOGW(TAG, "no memory for the scan result");
    scanResponse[0] = 0;
    *count = 0;
    return;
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
  *count = number;
  ESP_LOGI(TAG, "scan: %u networks in %lu ms", number,
           (unsigned long)((esp_timer_get_time() - t0) / 1000));
  ESP_LOGD(TAG, "Total APs scanned = %u, actual AP number ap_info holds = %u", *count, number);

  scanResponse[0] = 0;
  for (int i = 0; i < number; i++) {
    char rssiStr[8] = {
        0,
    };
    char cipherStr[8] = {
        0,
    };
    uint16_t neededLen;

    itoa(ap_info[i].rssi, rssiStr, 10);
    if (ap_info[i].authmode != WIFI_AUTH_OPEN) {
      strcat(cipherStr, "YES");
    } else {
      strcat(cipherStr, "NO");
    }
    neededLen = strlen((const char *)ap_info[i].ssid) + strlen(rssiStr) +
                strlen(cipherStr) + 3;

    if ((bufLen - neededLen) > 0) {
      strcat((char *)scanResponse, (char *)ap_info[i].ssid);
      strcat((char *)scanResponse, (char *)",");
      strcat((char *)scanResponse, (char *)rssiStr);
      strcat((char *)scanResponse, (char *)",");
      strcat((char *)scanResponse, (char *)cipherStr);
      strcat((char *)scanResponse, (char *)"\n");

      bufLen -= neededLen;
    }
  }

  ESP_LOGD(TAG, "APs \t\t%s", scanResponse);
  free(ap_info);
}

/*
 * Try new credentials from the host. The Wi-Fi layer doesn't reconnect while
 * this runs (it would race the new config). If they don't work, the previous
 * ones are restored: a typo doesn't lose a working network.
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

  if (!ok) {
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

void improv_init(void) {
  uint8_t webPortStr[6] = {0};
  uint16_t webPort = CONFIG_WEB_PORT;
  uint8_t urlStr[26] = "http://{LOCAL_IPV4}:";

  utoa(webPort, (char *)webPortStr, 10);
  strcat((char *)urlStr, (char *)webPortStr);

  improv_wifi_create();
  improv_wifi_serialWrite(uart_write);

  // Automatically detect chip family based on build target
  uint8_t chipFamily = CF_ESP32;
#if CONFIG_IDF_TARGET_ESP32S3
  chipFamily = CF_ESP32_S3;
#elif CONFIG_IDF_TARGET_ESP32S2
  chipFamily = CF_ESP32_S2;
#elif CONFIG_IDF_TARGET_ESP32C3
  chipFamily = CF_ESP32_C3;
#elif CONFIG_IDF_TARGET_ESP32
  chipFamily = CF_ESP32;
#endif

  improv_wifi_set_device_info(chipFamily, "esp32_snapclient", "0.0.3",
                              "snapclient", (const char *)urlStr);

  improv_wifi_setCustomConnectWiFi(improv_wifi_connect);
  improv_wifi_setCustomScanWiFi(improv_wifi_scan);
  improv_wifi_setCustomIsConnected(improv_wifi_is_connected);
  improv_wifi_setCustomGetLocalIpCallback(improv_wifi_get_local_ip);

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
    // the UART task's peak (see there) plus its 256 B read buffer, with margin
    // (not measured: no board with a USB Serial/JTAG console here)
    BaseType_t usb_task_ret = xTaskCreatePinnedToCore(&usb_serial_improv_task, "usb_improv",
                              5 * 1024, NULL, 4, &t_usb_serial_task, tskNO_AFFINITY);
    ESP_LOGD(TAG, "USB Serial task creation result: %d (handle: %p)", usb_task_ret, t_usb_serial_task);
  } else {
    ESP_LOGW(TAG, "Failed to install USB Serial JTAG driver: %s", esp_err_to_name(usb_ret));
  }
#endif
}

void improv_deinit(void) {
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

  improv_wifi_destroy();

#ifdef CONFIG_PM_ENABLE
  if (improv_pm_lock) {
    esp_pm_lock_release(improv_pm_lock);
    esp_pm_lock_delete(improv_pm_lock);
    improv_pm_lock = NULL;
  }
#endif
}
