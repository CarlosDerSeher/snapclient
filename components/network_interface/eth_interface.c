/*
 * SPDX-FileCopyrightText: 2022 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_eth.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "ping/ping_sock.h"
#include "lwip/inet.h"
#include <lwip/sockets.h>
#include "esp_wifi.h"

#if CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
#include "driver/spi_master.h"
#endif

#include "network_interface.h"
#include "network_interface_priv.h"
#include "settings_manager.h"

extern void sc_restart_snapclient(void);

static const char *TAG = "ETH_IF";

/* ============ Timing Constants ============ */
#define ETH_LINK_STABILIZATION_MS     500   // Wait for link to stabilize after connect
#define ETH_STATIC_IP_SETTLE_MS       500   // Wait after applying static IP before gateway check
#define ETH_PING_CALLBACK_CLEANUP_MS  100   // Wait for ping callbacks to complete after stop
#define ETH_GATEWAY_PING_COUNT        3     // Number of ping attempts for gateway check
#define ETH_GATEWAY_PING_TIMEOUT_MS   1000  // Timeout per ping attempt
#define ETH_GATEWAY_CHECK_TIMEOUT_MS  5000  // Overall timeout for gateway reachability check
/* Ethernet driver receive task (emac_rx / w5500_tsk), IDF default 4096:
 * peak use ~0.95 KB with audio streaming (LAN8720 and W5500) */
#define ETH_RX_TASK_STACK             2048
#define ETH_STATIC_IP_TASK_STACK      3072  // static IP task (exists only while configuring): peak 2.0 KB
#define ETH_STATIC_IP_TASK_PRIORITY   5     // Priority for static IP background task
#define ETH_TAKEOVER_MIN_GRACE_MS     500   // Minimum delay before takeover (prevents immediate switch during race condition window)

/* ============ State Variables ============ */
static uint8_t eth_port_cnt = 0;

static esp_netif_ip_info_t ip_info = {{0}, {0}, {0}};
static bool connected = false;
static SemaphoreHandle_t connIpSemaphoreHandle = NULL;

/*
 * Takeover State Machine:
 * - want_eth_takeover: Set when Ethernet connects while WiFi has IP. Cleared
 *   when takeover completes OR on disconnect (but preserved on brief disconnect
 *   if we never completed takeover).
 * - we_changed_default_netif: Set after successfully changing default netif to
 *   Ethernet. Used to trigger WiFi fallback on disconnect.
 * - eth_got_ip_time: Timestamp when Ethernet acquired IP, used to enforce
 *   grace period before performing takeover (allows active playback to adapt)
 */
static bool we_changed_default_netif = false;
static bool want_eth_takeover = false;
static bool eth_takeover_running = false;  // in eth_check_and_apply_takeover()
static int64_t eth_got_ip_time = 0;

/* Ethernet mode: 0=Disabled, 1=DHCP (default), 2=Static */
static int32_t current_eth_mode = 0;

/*
 * Static IP State Guards:
 * - static_ip_in_progress: Task is running, prevents re-entry
 * - static_ip_pending: Deferred due to active playback, will start when playback stops
 * - static_ip_netif: Protected pointer to netif for task to use
 * - static_ip_task_handle: Handle for cleanup on disconnect
 *
 * Valid states: (in_progress=F, pending=F) = idle
 *               (in_progress=F, pending=T) = waiting for playback to stop
 *               (in_progress=T, pending=F) = task running
 *               (in_progress=T, pending=T) = INVALID
 */
static bool static_ip_in_progress = false;
static bool static_ip_pending = false;
static esp_netif_t *static_ip_netif = NULL;
static TaskHandle_t static_ip_task_handle = NULL;

/*
 * MAC Unification Deferral:
 * When Ethernet connects during active playback, we let Ethernet keep its
 * default (different) MAC so the switch doesn't learn our WiFi MAC on the
 * Ethernet port. Only after playback stops do we set the unified MAC and
 * restart DHCP to get the same IP as WiFi for seamless takeover.
 */
static bool mac_unification_pending = false;
static esp_netif_t *mac_unification_netif = NULL;

/* Saved eth_handles pointer for deferred MAC unification */
static esp_eth_handle_t *s_eth_handles = NULL;


/*
 * Work deferred during playback (MAC unification, takeover, static IP) runs
 * once playback has stopped for ETH_PLAYBACK_GRACE_MS (it may restart, e.g.
 * on RESYNCING HARD). network_playback_started/stopped() start and stop a
 * one-shot timer; when it fires and work is pending, a short-lived task does
 * the work. It can block for ~2.6 s (MAC unification), too long for the
 * esp_timer task. No task exists while nothing is pending.
 */
static esp_timer_handle_t deferred_timer = NULL;
static volatile bool deferred_task_running = false;
static volatile uint32_t deferred_task_create_failed = 0;  // since boot
static uint32_t deferred_task_create_failed_logged = 0;
#define ETH_PLAYBACK_GRACE_MS         2000
#define ETH_DEFERRED_TASK_STACK       3072  // peak 2.1 KB (takeover after playback stop)
#define ETH_DEFERRED_TASK_PRIORITY    4

/* Forward declaration for playback stopped handler */
static void eth_on_playback_stopped(void);

#if CONFIG_SNAPCLIENT_ETH_LINK_TEST
/*
 * Test hook for test/ethstress (Kconfig SNAPCLIENT_ETH_LINK_TEST): UDP port
 * 9997, "d" powers the PHY down (BMCR bit 11, the switch sees the link go
 * down), "u" powers it up and restarts auto-negotiation.
 */
#define ETH_LINK_TEST_PORT 9997
static void eth_link_test_task(void *arg) {
  (void)arg;
  int sock = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in addr = {.sin_family = AF_INET,
                             .sin_port = htons(ETH_LINK_TEST_PORT),
                             .sin_addr.s_addr = htonl(INADDR_ANY)};
  if (sock < 0 || bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    ESP_LOGE(TAG, "link test: no UDP socket");
    if (sock >= 0) close(sock);
    vTaskDelete(NULL);
  }
  ESP_LOGW(TAG, "link test hook on UDP %d (testing only)", ETH_LINK_TEST_PORT);
  while (1) {
    char c;
    if (recv(sock, &c, 1, 0) != 1 || (c != 'd' && c != 'u') ||
        !s_eth_handles || !s_eth_handles[0]) {
      continue;
    }
    uint32_t bmcr = 0;
    esp_eth_phy_reg_rw_data_t rw = {.reg_addr = 0, .reg_value_p = &bmcr};
    esp_eth_ioctl(s_eth_handles[0], ETH_CMD_READ_PHY_REG, &rw);
    if (c == 'd') {
      bmcr |= 1 << 11;  // power down
    } else {
      bmcr = (bmcr & ~(1 << 11)) | (1 << 12) | (1 << 9);  // up, restart AN
    }
    esp_eth_ioctl(s_eth_handles[0], ETH_CMD_WRITE_PHY_REG, &rw);
    ESP_LOGW(TAG, "link test: PHY %s", c == 'd' ? "down" : "up");
  }
}
#endif

/**
 * @brief True if eth_on_playback_stopped() has something to do
 */
static bool eth_deferred_work_pending(void) {
  xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
  bool pending =
      (mac_unification_pending && mac_unification_netif) ||
      (static_ip_pending && static_ip_netif && !static_ip_in_progress) ||
      (want_eth_takeover && connected && !we_changed_default_netif);
  xSemaphoreGive(connIpSemaphoreHandle);
  return pending;
}

/**
 * @brief Short-lived task: runs the deferred work, then deletes itself
 */
static void eth_deferred_task(void *pvParameters) {
  (void)pvParameters;
  ESP_LOGI(TAG, "Playback stopped for %d ms, processing pending ops",
           ETH_PLAYBACK_GRACE_MS);
  uint32_t failed = deferred_task_create_failed;
  if (failed != deferred_task_create_failed_logged) {
    ESP_LOGW(TAG, "Deferred Ethernet task: %lu earlier attempts found no RAM",
             (unsigned long)(failed - deferred_task_create_failed_logged));
    deferred_task_create_failed_logged = failed;
  }
  eth_on_playback_stopped();
#if CONFIG_SNAPCLIENT_HEAP_DIAG
  // Short-lived tasks don't show up in the periodic HEAPDIAG stack list
  ESP_LOGI("HEAPDIAG", "stack %-16s hwm %5u (task ends)",
           pcTaskGetName(NULL), (unsigned)uxTaskGetStackHighWaterMark(NULL));
#endif
  deferred_task_running = false;
  vTaskDelete(NULL);
}

/**
 * @brief Grace period after playback stopped has expired
 *
 * Runs in the esp_timer task, which has a small stack (2 KB, ~0.7 KB free
 * at its peak): no logging here, the deferred task logs.
 */
static void eth_deferred_timer_cb(void *arg) {
  (void)arg;
  if (network_is_playback_active() || deferred_task_running ||
      !eth_deferred_work_pending()) {
    return;
  }
  deferred_task_running = true;
  if (xTaskCreate(eth_deferred_task, "eth_deferred", ETH_DEFERRED_TASK_STACK,
                  NULL, ETH_DEFERRED_TASK_PRIORITY, NULL) != pdPASS) {
    // No RAM for the stack right now: try again after another grace period
    deferred_task_running = false;
    deferred_task_create_failed++;
    esp_timer_start_once(deferred_timer, ETH_PLAYBACK_GRACE_MS * 1000LL);
  }
}

uint32_t eth_deferred_task_create_failures(void) {
  return deferred_task_create_failed;
}

void eth_playback_state_changed(bool playing) {
  if (!deferred_timer) {
    return;  // Ethernet disabled or not started
  }
  esp_timer_stop(deferred_timer);  // ESP_ERR_INVALID_STATE if not running
  if (!playing) {
    esp_timer_start_once(deferred_timer, ETH_PLAYBACK_GRACE_MS * 1000LL);
  }
}

/**
 * @brief Cleanup Ethernet drivers and free handles on initialization failure
 */
static void eth_cleanup_drivers(esp_eth_handle_t *handles, uint8_t count) {
    if (!handles) return;

    for (int i = 0; i < count; i++) {
        if (handles[i]) {
            esp_eth_stop(handles[i]);
            esp_eth_driver_uninstall(handles[i]);
        }
    }
    free(handles);
}

/**
 * @brief Auto-disable Ethernet and persist to NVS on initialization failure
 * This allows the device to boot with WiFi fallback instead of reboot-looping
 */
static void eth_auto_disable_and_persist(void) {
    ESP_LOGW(TAG, "Ethernet init failed - auto-disabling to allow boot");
    current_eth_mode = 0;

    esp_err_t err = settings_set_eth_mode(0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to persist eth_mode=0 to NVS: %s", esp_err_to_name(err));
        ESP_LOGW(TAG, "Ethernet disabled for this boot only - may retry on reboot");
    } else {
        ESP_LOGI(TAG, "Ethernet disabled and saved to NVS. Re-enable via web UI when hardware is ready.");
    }
}

// Gateway ping state
static SemaphoreHandle_t ping_done_sem = NULL;
static bool ping_success = false;

#if CONFIG_SNAPCLIENT_SPI_ETHERNETS_NUM
#define SPI_ETHERNETS_NUM CONFIG_SNAPCLIENT_SPI_ETHERNETS_NUM
#else
#define SPI_ETHERNETS_NUM 0
#endif

#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET
#define INTERNAL_ETHERNETS_NUM 1
#else
#define INTERNAL_ETHERNETS_NUM 0
#endif

#define INIT_SPI_ETH_MODULE_CONFIG(eth_module_config, num)                     \
  do {                                                                         \
    eth_module_config[num].spi_cs_gpio =                                       \
        CONFIG_SNAPCLIENT_ETH_SPI_CS##num##_GPIO;                              \
    eth_module_config[num].int_gpio =                                          \
        CONFIG_SNAPCLIENT_ETH_SPI_INT##num##_GPIO;                             \
    eth_module_config[num].phy_reset_gpio =                                    \
        CONFIG_SNAPCLIENT_ETH_SPI_PHY_RST##num##_GPIO;                         \
    eth_module_config[num].phy_addr = CONFIG_SNAPCLIENT_ETH_SPI_PHY_ADDR##num; \
  } while (0)

typedef struct {
  uint8_t spi_cs_gpio;
  uint8_t int_gpio;
  int8_t phy_reset_gpio;
  uint8_t phy_addr;
  uint8_t *mac_addr;
} spi_eth_module_config_t;

#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET
#if CONFIG_SNAPCLIENT_ETH_PHY_LAN87XX
/**
 * @brief Force the LAN87xx into "all capable, auto-negotiation" mode
 *
 * The LAN8720 latches its operating mode (special modes register 18,
 * MODE[2:0]) from the RXD0/RXD1/CRS_DV strap pins when it leaves reset. On
 * some boards these pins are not reliably high at that moment: on an ADAU1961
 * board half of the resets latched mode 000 (10BASE-T half duplex,
 * auto-negotiation off) or 011 (100BASE-TX full duplex, auto-negotiation off),
 * and the link never came up against an auto-negotiating switch. The MODE
 * field is writable and is applied by a soft reset, so set it to 111 and
 * reset the PHY. Must run before esp_eth_start().
 */
static void lan87xx_force_autoneg_mode(esp_eth_handle_t eth_handle) {
  const uint32_t REG_BMCR = 0, REG_SMR = 18;
  const uint32_t BMCR_RESET = 1 << 15;
  const uint32_t SMR_MODE_MASK = 0x7 << 5, SMR_MODE_ALL = 0x7 << 5;
  uint32_t smr = 0, bmcr = 0;
  esp_eth_phy_reg_rw_data_t smr_rw = {.reg_addr = REG_SMR, .reg_value_p = &smr};
  esp_eth_phy_reg_rw_data_t bmcr_rw = {.reg_addr = REG_BMCR, .reg_value_p = &bmcr};

  if (esp_eth_ioctl(eth_handle, ETH_CMD_READ_PHY_REG, &smr_rw) != ESP_OK) {
    ESP_LOGW(TAG, "LAN87xx: can't read special modes register");
    return;
  }
  if ((smr & SMR_MODE_MASK) == SMR_MODE_ALL) {
    return;
  }

  ESP_LOGW(TAG, "LAN87xx strapped to mode %" PRIu32 " (no auto-negotiation), "
           "switching to mode 7", (smr & SMR_MODE_MASK) >> 5);
  smr = (smr & ~SMR_MODE_MASK) | SMR_MODE_ALL;
  bmcr = BMCR_RESET;
  if (esp_eth_ioctl(eth_handle, ETH_CMD_WRITE_PHY_REG, &smr_rw) != ESP_OK ||
      esp_eth_ioctl(eth_handle, ETH_CMD_WRITE_PHY_REG, &bmcr_rw) != ESP_OK) {
    ESP_LOGW(TAG, "LAN87xx: failed to set mode");
    return;
  }
  // soft reset takes well under 1 ms; give it up to 100 ms
  for (int i = 0; i < 10; i++) {
    vTaskDelay(pdMS_TO_TICKS(10));
    if (esp_eth_ioctl(eth_handle, ETH_CMD_READ_PHY_REG, &bmcr_rw) == ESP_OK &&
        !(bmcr & BMCR_RESET)) {
      break;
    }
  }
  esp_eth_ioctl(eth_handle, ETH_CMD_READ_PHY_REG, &smr_rw);
  if ((smr & SMR_MODE_MASK) != SMR_MODE_ALL) {
    ESP_LOGW(TAG, "LAN87xx: mode still %" PRIu32 " after reset",
             (smr & SMR_MODE_MASK) >> 5);
  }
}
#endif

/**
 * @brief Internal ESP32 Ethernet initialization
 *
 * @param[out] mac_out optionally returns Ethernet MAC object
 * @param[out] phy_out optionally returns Ethernet PHY object
 * @return
 *          - esp_eth_handle_t if init succeeded
 *          - NULL if init failed
 */
static esp_eth_handle_t eth_init_internal(esp_eth_mac_t **mac_out,
                                          esp_eth_phy_t **phy_out) {
  esp_eth_handle_t ret = NULL;

  // Init common MAC and PHY configs to default
  eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
  mac_config.rx_task_stack_size = ETH_RX_TASK_STACK;
  eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();

  // Update PHY config based on board specific configuration
  phy_config.phy_addr = CONFIG_SNAPCLIENT_ETH_PHY_ADDR;
  // Don't wait for auto-negotiation in esp_eth_start(): with the default
  // (4 s) it blocks app_main until negotiation completes, ~1.5 s with a cable
  // and the full 4 s without one, which delays the Wi-Fi start. The link
  // timer reports the link once it is up, and the IP came no later in tests.
  phy_config.autonego_timeout_ms = 0;
  phy_config.reset_gpio_num = CONFIG_SNAPCLIENT_ETH_PHY_RST_GPIO;

  // Init vendor specific MAC config to default
  eth_esp32_emac_config_t esp32_emac_config = ETH_ESP32_EMAC_DEFAULT_CONFIG();
  // Update vendor specific MAC config based on board configuration
  esp32_emac_config.smi_gpio.mdc_num = CONFIG_SNAPCLIENT_ETH_MDC_GPIO;
  esp32_emac_config.smi_gpio.mdio_num = CONFIG_SNAPCLIENT_ETH_MDIO_GPIO;

  // Set clock mode and GPIO
#if CONFIG_ETH_RMII_CLK_INPUT
  esp32_emac_config.clock_config.rmii.clock_mode = EMAC_CLK_EXT_IN;
  esp32_emac_config.clock_config.rmii.clock_gpio = CONFIG_ETH_RMII_CLK_IN_GPIO;
#elif CONFIG_ETH_RMII_CLK_OUTPUT
  esp32_emac_config.clock_config.rmii.clock_mode = EMAC_CLK_OUT;
  esp32_emac_config.clock_config.rmii.clock_gpio = CONFIG_ETH_RMII_CLK_OUT_GPIO;
#else
  esp32_emac_config.clock_config.rmii.clock_mode = EMAC_CLK_DEFAULT;
  esp32_emac_config.clock_config.rmii.clock_gpio = EMAC_CLK_OUT_GPIO;
#endif

  // Create new ESP32 Ethernet MAC instance
  esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&esp32_emac_config, &mac_config);

  // Create new PHY instance based on board configuration
#if CONFIG_SNAPCLIENT_ETH_PHY_IP101
  esp_eth_phy_t *phy = esp_eth_phy_new_ip101(&phy_config);
#elif CONFIG_SNAPCLIENT_ETH_PHY_RTL8201
  esp_eth_phy_t *phy = esp_eth_phy_new_rtl8201(&phy_config);
#elif CONFIG_SNAPCLIENT_ETH_PHY_LAN87XX
  esp_eth_phy_t *phy = esp_eth_phy_new_lan87xx(&phy_config);
#elif CONFIG_SNAPCLIENT_ETH_PHY_DP83848
  esp_eth_phy_t *phy = esp_eth_phy_new_dp83848(&phy_config);
#elif CONFIG_SNAPCLIENT_ETH_PHY_KSZ80XX
  esp_eth_phy_t *phy = esp_eth_phy_new_ksz80xx(&phy_config);
#endif

  // Init Ethernet driver to default and install it
  esp_eth_handle_t eth_handle = NULL;
  esp_eth_config_t config = ETH_DEFAULT_CONFIG(mac, phy);
  ESP_GOTO_ON_FALSE(esp_eth_driver_install(&config, &eth_handle) == ESP_OK,
                    NULL, err, TAG, "Ethernet driver install failed");

#if CONFIG_SNAPCLIENT_ETH_PHY_LAN87XX
  lan87xx_force_autoneg_mode(eth_handle);
#endif

  // MAC is NOT set here - Ethernet uses its default (eFuse) MAC at init time.
  // Unified MAC is applied later via eth_apply_unified_mac() when safe to do so.

  if (mac_out != NULL) {
    *mac_out = mac;
  }
  if (phy_out != NULL) {
    *phy_out = phy;
  }
  return eth_handle;
err:
  if (eth_handle != NULL) {
    esp_eth_driver_uninstall(eth_handle);
  }
  if (mac != NULL) {
    mac->del(mac);
  }
  if (phy != NULL) {
    phy->del(phy);
  }
  return ret;
}
#endif  // CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET

#if CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
/**
 * @brief SPI bus initialization (to be used by Ethernet SPI modules)
 *
 * @return
 *          - ESP_OK on success
 */
static esp_err_t spi_bus_init(void) {
  esp_err_t ret = ESP_OK;

  // Install GPIO ISR handler to be able to service SPI Eth modules interrupts
  ret = gpio_install_isr_service(0);
  if (ret != ESP_OK) {
    if (ret == ESP_ERR_INVALID_STATE) {
      ESP_LOGW(TAG, "GPIO ISR handler has been already installed");
      ret = ESP_OK;  // ISR handler has been already installed so no issues
    } else {
      ESP_LOGE(TAG, "GPIO ISR handler install failed");
      goto err;
    }
  }

  // Init SPI bus
  spi_bus_config_t buscfg = {
      .miso_io_num = CONFIG_SNAPCLIENT_ETH_SPI_MISO_GPIO,
      .mosi_io_num = CONFIG_SNAPCLIENT_ETH_SPI_MOSI_GPIO,
      .sclk_io_num = CONFIG_SNAPCLIENT_ETH_SPI_SCLK_GPIO,
      .quadwp_io_num = -1,
      .quadhd_io_num = -1,
  };
  ESP_GOTO_ON_ERROR(spi_bus_initialize(CONFIG_SNAPCLIENT_ETH_SPI_HOST, &buscfg,
                                       SPI_DMA_CH_AUTO),
                    err, TAG, "SPI host #%d init failed",
                    CONFIG_SNAPCLIENT_ETH_SPI_HOST);

err:
  return ret;
}

/**
 * @brief Ethernet SPI modules initialization
 *
 * @param[in] spi_eth_module_config specific SPI Ethernet module configuration
 * @param[out] mac_out optionally returns Ethernet MAC object
 * @param[out] phy_out optionally returns Ethernet PHY object
 * @return
 *          - esp_eth_handle_t if init succeeded
 *          - NULL if init failed
 */
static esp_eth_handle_t eth_init_spi(
    spi_eth_module_config_t *spi_eth_module_config, esp_eth_mac_t **mac_out,
    esp_eth_phy_t **phy_out) {
  esp_eth_handle_t ret = NULL;

  // Init common MAC and PHY configs to default
  eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
  mac_config.rx_task_stack_size = ETH_RX_TASK_STACK;
  eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();

  // Update PHY config based on board specific configuration
  phy_config.phy_addr = spi_eth_module_config->phy_addr;
  phy_config.autonego_timeout_ms = 0;  // see eth_init_internal()
  phy_config.reset_gpio_num = spi_eth_module_config->phy_reset_gpio;

  // Configure SPI interface for specific SPI module
  spi_device_interface_config_t spi_devcfg = {
      .mode = 0,
      .clock_speed_hz = CONFIG_SNAPCLIENT_ETH_SPI_CLOCK_MHZ * 1000 * 1000,
      .queue_size = 20,
      .spics_io_num = spi_eth_module_config->spi_cs_gpio};
  // Init vendor specific MAC config to default, and create new SPI Ethernet MAC
  // instance and new PHY instance based on board configuration
#if CONFIG_SNAPCLIENT_USE_KSZ8851SNL
  eth_ksz8851snl_config_t ksz8851snl_config = ETH_KSZ8851SNL_DEFAULT_CONFIG(
      CONFIG_SNAPCLIENT_ETH_SPI_HOST, &spi_devcfg);
  ksz8851snl_config.int_gpio_num = spi_eth_module_config->int_gpio;
  esp_eth_mac_t *mac =
      esp_eth_mac_new_ksz8851snl(&ksz8851snl_config, &mac_config);
  esp_eth_phy_t *phy = esp_eth_phy_new_ksz8851snl(&phy_config);
#elif CONFIG_SNAPCLIENT_USE_DM9051
  eth_dm9051_config_t dm9051_config =
      ETH_DM9051_DEFAULT_CONFIG(CONFIG_SNAPCLIENT_ETH_SPI_HOST, &spi_devcfg);
  dm9051_config.int_gpio_num = spi_eth_module_config->int_gpio;
  esp_eth_mac_t *mac = esp_eth_mac_new_dm9051(&dm9051_config, &mac_config);
  esp_eth_phy_t *phy = esp_eth_phy_new_dm9051(&phy_config);
#elif CONFIG_SNAPCLIENT_USE_W5500
  eth_w5500_config_t w5500_config =
      ETH_W5500_DEFAULT_CONFIG(CONFIG_SNAPCLIENT_ETH_SPI_HOST, &spi_devcfg);
  w5500_config.int_gpio_num = spi_eth_module_config->int_gpio;
  esp_eth_mac_t *mac = esp_eth_mac_new_w5500(&w5500_config, &mac_config);
  esp_eth_phy_t *phy = esp_eth_phy_new_w5500(&phy_config);
#endif  // CONFIG_SNAPCLIENT_USE_W5500
  // Init Ethernet driver to default and install it
  esp_eth_handle_t eth_handle = NULL;
  esp_eth_config_t eth_config_spi = ETH_DEFAULT_CONFIG(mac, phy);
  ESP_GOTO_ON_FALSE(
      esp_eth_driver_install(&eth_config_spi, &eth_handle) == ESP_OK, NULL, err,
      TAG, "SPI Ethernet driver install failed");

  // The SPI Ethernet module might not have a burned factory MAC address, we can
  // set it manually.
  if (spi_eth_module_config->mac_addr != NULL) {
    ESP_GOTO_ON_FALSE(esp_eth_ioctl(eth_handle, ETH_CMD_S_MAC_ADDR,
                                    spi_eth_module_config->mac_addr) == ESP_OK,
                      NULL, err, TAG, "SPI Ethernet MAC address config failed");
  }

  if (mac_out != NULL) {
    *mac_out = mac;
  }
  if (phy_out != NULL) {
    *phy_out = phy;
  }
  return eth_handle;
err:
  if (eth_handle != NULL) {
    esp_eth_driver_uninstall(eth_handle);
  }
  if (mac != NULL) {
    mac->del(mac);
  }
  if (phy != NULL) {
    phy->del(phy);
  }
  return ret;
}
#endif  // CONFIG_SNAPCLIENT_USE_SPI_ETHERNET

/**
 * @brief Initialize Ethernet hardware drivers
 *
 * Creates and configures Ethernet driver instances for all configured
 * Ethernet interfaces (internal EMAC and/or SPI-based).
 *
 * @param[out] eth_handles_out Pointer to receive allocated array of Ethernet handles
 * @param[out] eth_cnt_out Pointer to receive count of initialized interfaces
 * @return ESP_OK on success, error code on failure
 */
static esp_err_t eth_init(esp_eth_handle_t *eth_handles_out[],
                          uint8_t *eth_cnt_out) {
  esp_err_t ret = ESP_OK;
  esp_eth_handle_t *eth_handles = NULL;
  uint8_t eth_cnt = 0;

#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || \
    CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
  ESP_GOTO_ON_FALSE(
      eth_handles_out != NULL && eth_cnt_out != NULL, ESP_ERR_INVALID_ARG, err,
      TAG,
      "invalid arguments: initialized handles array or number of interfaces");
  eth_handles = calloc(SPI_ETHERNETS_NUM + INTERNAL_ETHERNETS_NUM,
                       sizeof(esp_eth_handle_t));
  ESP_GOTO_ON_FALSE(eth_handles != NULL, ESP_ERR_NO_MEM, err, TAG, "no memory");

#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET
  eth_handles[eth_cnt] = eth_init_internal(NULL, NULL);
  ESP_GOTO_ON_FALSE(eth_handles[eth_cnt], ESP_FAIL, err, TAG,
                    "internal Ethernet init failed");
  eth_cnt++;
#endif  // CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET

#if CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
  ESP_GOTO_ON_ERROR(spi_bus_init(), err, TAG, "SPI bus init failed");
  // Init specific SPI Ethernet module configuration from Kconfig (CS GPIO,
  // Interrupt GPIO, etc.)
  spi_eth_module_config_t
      spi_eth_module_config[CONFIG_SNAPCLIENT_SPI_ETHERNETS_NUM] = {0};
  INIT_SPI_ETH_MODULE_CONFIG(spi_eth_module_config, 0);

  // SPI Ethernet chips (W5500, etc.) have no factory MAC - they need one assigned.
  // Use the ESP32's Ethernet eFuse MAC as a temporary MAC (different from WiFi MAC).
  // The unified WiFi MAC is applied later via eth_apply_unified_mac() when safe.
  static uint8_t spi_temp_mac[CONFIG_SNAPCLIENT_SPI_ETHERNETS_NUM][ETH_ADDR_LEN];
  esp_err_t mac_err = esp_read_mac(spi_temp_mac[0], ESP_MAC_ETH);
  if (mac_err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to read Ethernet base MAC: %s", esp_err_to_name(mac_err));
    ESP_GOTO_ON_ERROR(mac_err, err, TAG, "Cannot proceed without MAC address");
  }
  spi_eth_module_config[0].mac_addr = spi_temp_mac[0];
  ESP_LOGI(TAG, "SPI Ethernet #0 temporary MAC: %02X:%02X:%02X:%02X:%02X:%02X",
           spi_temp_mac[0][0], spi_temp_mac[0][1], spi_temp_mac[0][2],
           spi_temp_mac[0][3], spi_temp_mac[0][4], spi_temp_mac[0][5]);

#if CONFIG_SNAPCLIENT_SPI_ETHERNETS_NUM > 1
  INIT_SPI_ETH_MODULE_CONFIG(spi_eth_module_config, 1);
  // Derive second SPI MAC by incrementing the base
  memcpy(spi_temp_mac[1], spi_temp_mac[0], ETH_ADDR_LEN);
  spi_temp_mac[1][ETH_ADDR_LEN - 1]++;
  spi_eth_module_config[1].mac_addr = spi_temp_mac[1];
#endif
#if CONFIG_SNAPCLIENT_SPI_ETHERNETS_NUM > 2
#error Maximum number of supported SPI Ethernet devices is currently limited to 2 by this example.
#endif
  for (int i = 0; i < CONFIG_SNAPCLIENT_SPI_ETHERNETS_NUM; i++) {
    eth_handles[eth_cnt] = eth_init_spi(&spi_eth_module_config[i], NULL, NULL);
    ESP_GOTO_ON_FALSE(eth_handles[eth_cnt], ESP_FAIL, err, TAG,
                      "SPI Ethernet init failed");
    eth_cnt++;
  }
#endif  // CONFIG_ETH_USE_SPI_ETHERNET
#else
  ESP_LOGD(TAG, "no Ethernet device selected to init");
#endif  // CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET ||
        // CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
  *eth_handles_out = eth_handles;
  *eth_cnt_out = eth_cnt;

  return ret;
#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || \
    CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
err:
  // Clean up any successfully created drivers before freeing handles
  if (eth_handles) {
    for (int i = 0; i < eth_cnt; i++) {
      if (eth_handles[i]) {
        esp_eth_stop(eth_handles[i]);
        esp_eth_driver_uninstall(eth_handles[i]);
      }
    }
    free(eth_handles);
  }
  return ret;
#endif
}

/* ============ Gateway Ping Check ============ */

#if CONFIG_SNAPCLIENT_HEAP_DIAG
/* Lowest free stack seen in the ping task; logged when the static IP task
 * ends (both tasks only exist while the static IP is set up). */
static volatile UBaseType_t ping_stack_free = UINT32_MAX;
#define PING_STACK_SAMPLE()                                    \
  do {                                                         \
    UBaseType_t f = uxTaskGetStackHighWaterMark(NULL);         \
    if (f < ping_stack_free) ping_stack_free = f;              \
  } while (0)
#else
#define PING_STACK_SAMPLE() \
  do {                      \
  } while (0)
#endif

static void ping_on_success(esp_ping_handle_t hdl, void *args) {
  PING_STACK_SAMPLE();
  ping_success = true;
  xSemaphoreGive(ping_done_sem);
}

static void ping_on_timeout(esp_ping_handle_t hdl, void *args) {
  PING_STACK_SAMPLE();
  // Don't signal yet - let it try all attempts
}

static void ping_on_end(esp_ping_handle_t hdl, void *args) {
  PING_STACK_SAMPLE();
  if (!ping_success) {
    xSemaphoreGive(ping_done_sem);  // Signal failure after all retries
  }
}

/**
 * @brief Check if gateway is reachable via ICMP ping
 * @param netif The network interface to check
 * @return true if gateway responds to ping, false otherwise
 */
static bool eth_check_gateway_reachable(esp_netif_t *netif) {
  esp_netif_ip_info_t ip;
  if (esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.gw.addr != 0) {
    // Have IPv4 gateway - use ping to verify reachability

    // Semaphore should be created in eth_start(), but check defensively
    if (!ping_done_sem) {
      ESP_LOGE(TAG, "Ping semaphore not initialized");
      return false;
    }
    ping_success = false;
    xSemaphoreTake(ping_done_sem, 0);  // Drain any stale signal from prior timeout

    esp_ping_config_t ping_config = ESP_PING_DEFAULT_CONFIG();
    // lwIP's ip_addr_t, which is ip4_addr_t without IPv6
    ip_addr_set_ip4_u32(&ping_config.target_addr, ip.gw.addr);
    ping_config.count = ETH_GATEWAY_PING_COUNT;
    ping_config.timeout_ms = ETH_GATEWAY_PING_TIMEOUT_MS;
    ping_config.interface = esp_netif_get_netif_impl_index(netif);

    esp_ping_callbacks_t cbs = {
        .on_ping_success = ping_on_success,
        .on_ping_timeout = ping_on_timeout,
        .on_ping_end = ping_on_end,
    };

    esp_ping_handle_t ping;
    if (esp_ping_new_session(&ping_config, &cbs, &ping) != ESP_OK) {
      ESP_LOGE(TAG, "Failed to create ping session");
      return false;
    }

    esp_ping_start(ping);

    // Wait for ping to complete
    if (xSemaphoreTake(ping_done_sem, pdMS_TO_TICKS(ETH_GATEWAY_CHECK_TIMEOUT_MS)) != pdTRUE) {
      ESP_LOGW(TAG, "Ping timed out, forcing stop");
      ping_success = false;
    }

    // Stop ping and wait for callbacks to complete before deleting session
    // This prevents use-after-free if callbacks fire after session deletion
    esp_ping_stop(ping);
    vTaskDelay(pdMS_TO_TICKS(ETH_PING_CALLBACK_CLEANUP_MS));
    esp_ping_delete_session(ping);

    if (ping_success) {
      ESP_LOGI(TAG, "Gateway " IPSTR " is reachable", IP2STR(&ip.gw));
    } else {
      ESP_LOGW(TAG, "Gateway " IPSTR " not reachable", IP2STR(&ip.gw));
    }

    return ping_success;
  }

#if CONFIG_LWIP_IPV6
  // No IPv4 gateway - check IPv6 connectivity as fallback
  esp_ip6_addr_t ip6;
  if (esp_netif_get_ip6_global(netif, &ip6) == ESP_OK) {
    ESP_LOGI(TAG, "No IPv4 gateway, but have global IPv6 " IPV6STR " - assuming network OK",
             IPV62STR(ip6));
    return true;
  }

  // Only link-local IPv6 available - can't verify gateway
  if (esp_netif_get_ip6_linklocal(netif, &ip6) == ESP_OK) {
    ESP_LOGW(TAG, "Only IPv6 link-local available, skipping gateway check");
    return true;
  }

  ESP_LOGW(TAG, "No IPv4 gateway and no IPv6 address configured");
#else
  ESP_LOGW(TAG, "No IPv4 gateway configured");
#endif
  return true;  // No way to verify - assume OK to avoid blocking boot
}

/**
 * @brief Apply static IP configuration from settings
 *
 * LOCKING CONTRACT: This function acquires connIpSemaphoreHandle internally
 * at the end to update connection state. Caller MUST NOT hold the semaphore
 * when calling this function to avoid deadlock.
 *
 * @param netif The network interface to configure
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG if config invalid
 */
static esp_err_t eth_apply_static_ip(esp_netif_t *netif) {
  char ip_str[16] = {0};
  char netmask_str[16] = {0};
  char gw_str[16] = {0};
  char dns_str[16] = {0};

  settings_get_eth_static_ip(ip_str, sizeof(ip_str));
  settings_get_eth_netmask(netmask_str, sizeof(netmask_str));
  settings_get_eth_gateway(gw_str, sizeof(gw_str));
  settings_get_eth_dns(dns_str, sizeof(dns_str));

  // Validate required fields
  if (ip_str[0] == '\0') {
    ESP_LOGW(TAG, "Static IP not configured, falling back to DHCP");
    return ESP_ERR_INVALID_ARG;
  }

  esp_netif_ip_info_t static_ip_info = {0};

  // Parse IP addresses
  if (inet_pton(AF_INET, ip_str, &static_ip_info.ip) != 1) {
    ESP_LOGE(TAG, "Invalid static IP: %s", ip_str);
    return ESP_ERR_INVALID_ARG;
  }

  if (netmask_str[0] != '\0') {
    if (inet_pton(AF_INET, netmask_str, &static_ip_info.netmask) != 1) {
      ESP_LOGE(TAG, "Invalid netmask: %s", netmask_str);
      return ESP_ERR_INVALID_ARG;
    }
  } else {
    // Default netmask - warn user since it may not be appropriate for all networks
    ESP_LOGW(TAG, "No netmask configured, using default 255.255.255.0 (/24)");
    inet_pton(AF_INET, "255.255.255.0", &static_ip_info.netmask);
  }

  if (gw_str[0] != '\0') {
    if (inet_pton(AF_INET, gw_str, &static_ip_info.gw) != 1) {
      ESP_LOGE(TAG, "Invalid gateway: %s", gw_str);
      return ESP_ERR_INVALID_ARG;
    }
  }

  // Stop DHCP client before setting static IP
  esp_err_t dhcp_err = esp_netif_dhcpc_stop(netif);
  if (dhcp_err != ESP_OK && dhcp_err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
    ESP_LOGD(TAG, "DHCP stop returned: %s (continuing)", esp_err_to_name(dhcp_err));
  }

  // Apply static IP configuration
  esp_err_t err = esp_netif_set_ip_info(netif, &static_ip_info);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to set static IP: %s", esp_err_to_name(err));
    // Re-enable DHCP on failure
    esp_netif_dhcpc_start(netif);
    return err;
  }

  ESP_LOGI(TAG, "Static IP configured: " IPSTR, IP2STR(&static_ip_info.ip));
  ESP_LOGI(TAG, "Netmask: " IPSTR, IP2STR(&static_ip_info.netmask));
  ESP_LOGI(TAG, "Gateway: " IPSTR, IP2STR(&static_ip_info.gw));

  // Set DNS if configured
  if (dns_str[0] != '\0') {
    esp_netif_dns_info_t dns_info = {0};
    if (inet_pton(AF_INET, dns_str, &dns_info.ip.u_addr.ip4) == 1) {
      dns_info.ip.type = ESP_IPADDR_TYPE_V4;
      esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns_info);
      ESP_LOGI(TAG, "DNS: %s", dns_str);
    }
  }

  // Update connection state explicitly since esp_netif_set_ip_info()
  // does not trigger IP_EVENT_ETH_GOT_IP
  xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
  memcpy(&ip_info, &static_ip_info, sizeof(esp_netif_ip_info_t));
  connected = true;
  xSemaphoreGive(connIpSemaphoreHandle);
  wifi_improv_other_ip();

  return ESP_OK;
}

/**
 * @brief Apply unified (WiFi) MAC address to all Ethernet handles and netif
 *
 * Sets the MAC address at both the driver level (hardware) and the netif level
 * (lwIP stack) to match WiFi, enabling seamless IP takeover via DHCP.
 * Both layers must be updated so DHCP packets have consistent MAC in the
 * Ethernet frame and the chaddr/client-id fields.
 *
 * @param netif The Ethernet netif to update (NULL to skip netif update)
 * @return ESP_OK on success, error code on failure
 */
/**
 * @brief Whether the netif gets its IPv4 address from DHCP right now
 *
 * False in static IP mode, true in DHCP mode and when static IP mode fell
 * back to DHCP (gateway unreachable).
 */
static bool eth_dhcpc_running(esp_netif_t *netif) {
  esp_netif_dhcp_status_t status = ESP_NETIF_DHCP_INIT;
  return esp_netif_dhcpc_get_status(netif, &status) == ESP_OK &&
         status == ESP_NETIF_DHCP_STARTED;
}

static esp_err_t eth_apply_unified_mac(esp_netif_t *netif) {
  if (!s_eth_handles) return ESP_ERR_INVALID_STATE;

  uint8_t wifi_mac[ETH_ADDR_LEN];
  esp_err_t err = network_get_unified_mac_internal(wifi_mac);
  if (err != ESP_OK) return err;

  for (int i = 0; i < eth_port_cnt; i++) {
    if (s_eth_handles[i]) {
      err = esp_eth_ioctl(s_eth_handles[i], ETH_CMD_S_MAC_ADDR, wifi_mac);
      if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set unified MAC on eth%d: %s",
                 i, esp_err_to_name(err));
        return err;
      }
    }
  }

  // Update the netif MAC so lwIP/DHCP uses the new address in packets
  if (netif) {
    err = esp_netif_set_mac(netif, wifi_mac);
    if (err != ESP_OK) {
      ESP_LOGW(TAG, "Failed to set netif MAC: %s", esp_err_to_name(err));
    }
  }

  ESP_LOGI(TAG, "Unified MAC applied: %02X:%02X:%02X:%02X:%02X:%02X",
           wifi_mac[0], wifi_mac[1], wifi_mac[2],
           wifi_mac[3], wifi_mac[4], wifi_mac[5]);
  return ESP_OK;
}

/**
 * @brief Unified takeover checkpoint - called from all IP acquisition paths
 *
 * Checks if conditions are met for Ethernet takeover and performs it atomically.
 * This ensures consistent behavior whether IP was acquired via DHCP or static config.
 *
 * Enforces a grace period after Ethernet IP acquisition to allow active playback
 * to adapt to the network change, preventing audio glitches from premature switching.
 *
 * @param netif The Ethernet network interface that now has an IP
 */
static void eth_apply_takeover_if_due(esp_netif_t *netif) {
  bool do_takeover = false;
  bool do_mac_unify = false;

  xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);

  if (want_eth_takeover && !we_changed_default_netif &&
      !network_is_playback_active()) {
    do_takeover = true;
    do_mac_unify = mac_unification_pending;
    want_eth_takeover = false;
  }
  xSemaphoreGive(connIpSemaphoreHandle);

  if (do_takeover) {
    ESP_LOGI(TAG, "Ethernet takeover: setting default netif to ETH");
    esp_err_t err = esp_netif_set_default_netif(netif);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "Failed to set default netif: %s", esp_err_to_name(err));
      xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
      want_eth_takeover = true;
      xSemaphoreGive(connIpSemaphoreHandle);
      return;
    }

    if (do_mac_unify) {
      // Suppress WiFi before applying unified MAC to prevent MAC flapping
      wifi_suppress_for_takeover();
      esp_wifi_disconnect();

      err = eth_apply_unified_mac(netif);
      if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to apply unified MAC: %s, restoring WiFi",
                 esp_err_to_name(err));
        esp_netif_t *sta_netif = network_get_netif_from_desc(NETWORK_INTERFACE_DESC_STA);
        if (sta_netif) {
          esp_netif_set_default_netif(sta_netif);
        }
        wifi_clear_suppression(true);
        xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
        want_eth_takeover = true;
        xSemaphoreGive(connIpSemaphoreHandle);
        return;
      }

      xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
      we_changed_default_netif = true;
      mac_unification_pending = false;
      mac_unification_netif = NULL;
      xSemaphoreGive(connIpSemaphoreHandle);

      // DHCP: get a lease for the unified MAC. A static IP doesn't depend
      // on the MAC, so keep it (restarting DHCP here replaced it with a
      // lease). The unified MAC is the Wi-Fi MAC the LAN already knows.
      if (eth_dhcpc_running(netif)) {
        esp_netif_dhcpc_stop(netif);
        esp_netif_dhcpc_start(netif);
      }

      sc_restart_snapclient();
    } else {
      // No MAC unification needed - just complete takeover
      xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
      we_changed_default_netif = true;
      xSemaphoreGive(connIpSemaphoreHandle);
      sc_restart_snapclient();
    }
  } else if (want_eth_takeover && network_is_playback_active()) {
    ESP_LOGI(TAG, "Playback active; deferring Ethernet takeover until playback stops");
  }
}

static void eth_check_and_apply_takeover(esp_netif_t *netif) {
  // Until it is done, eth_is_takeover_pending() keeps the client from connecting:
  // the takeover ends with sc_restart_snapclient(), which would cut that connection
  xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
  eth_takeover_running = true;
  xSemaphoreGive(connIpSemaphoreHandle);

  eth_apply_takeover_if_due(netif);

  xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
  eth_takeover_running = false;
  xSemaphoreGive(connIpSemaphoreHandle);
}

/**
 * @brief Background task for static IP configuration
 *
 * Moves blocking static IP operations out of the event handler to prevent
 * blocking other Ethernet events. The task handles:
 * - Link stabilization delay
 * - Static IP application
 * - Gateway reachability check
 * - Takeover coordination
 *
 * CRITICAL: Uses static_ip_netif (protected by semaphore) instead of task
 * parameter to avoid use-after-free if netif is invalidated during delays.
 *
 * @param pvParameters Unused (netif obtained from protected static variable)
 */
static void static_ip_task(void *pvParameters) {
  (void)pvParameters;  // Unused - we use protected static_ip_netif instead
  esp_netif_t *netif = NULL;

  ESP_LOGI(TAG, "Static IP task started");

  // Get netif from protected variable and check if we should abort
  xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
  if (!static_ip_in_progress || !static_ip_netif) {
    ESP_LOGW(TAG, "Static IP task: aborted (flag cleared or no netif)");
    static_ip_task_handle = NULL;
    xSemaphoreGive(connIpSemaphoreHandle);
    vTaskDelete(NULL);
    return;
  }
  netif = static_ip_netif;
  xSemaphoreGive(connIpSemaphoreHandle);

  // Wait for link to stabilize
  vTaskDelay(pdMS_TO_TICKS(ETH_LINK_STABILIZATION_MS));

  // Check again if we should continue (cable might have been unplugged)
  xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
  if (!static_ip_in_progress || static_ip_netif != netif) {
    ESP_LOGW(TAG, "Static IP task: aborted after link delay");
    static_ip_task_handle = NULL;
    xSemaphoreGive(connIpSemaphoreHandle);
    vTaskDelete(NULL);
    return;
  }
  xSemaphoreGive(connIpSemaphoreHandle);

  // Apply static IP configuration.
  // Note: semaphore is intentionally released before this call to avoid
  // holding it during a potentially blocking operation. The post-apply
  // validation below detects if state changed between the check and apply.
  esp_err_t result = eth_apply_static_ip(netif);

  if (result == ESP_OK) {
    // Give time for IP to be applied before checking gateway
    vTaskDelay(pdMS_TO_TICKS(ETH_STATIC_IP_SETTLE_MS));

    // Check if still valid
    xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
    bool still_valid = static_ip_in_progress && connected && (static_ip_netif == netif);
    xSemaphoreGive(connIpSemaphoreHandle);

    if (!still_valid) {
      ESP_LOGW(TAG, "Static IP task: aborted after IP apply");
      xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
      static_ip_in_progress = false;
      static_ip_task_handle = NULL;
      xSemaphoreGive(connIpSemaphoreHandle);
      vTaskDelete(NULL);
      return;
    }

    // Check gateway reachability
    if (!eth_check_gateway_reachable(netif)) {
      ESP_LOGW(TAG, "Static IP failed gateway check, falling back to DHCP");

      // Check if still connected before starting DHCP (prevents race with disconnect)
      xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
      bool still_connected = (static_ip_netif == netif);  // netif still valid
      connected = false;
      static_ip_in_progress = false;
      static_ip_task_handle = NULL;
      xSemaphoreGive(connIpSemaphoreHandle);

      if (still_connected) {
        // Start DHCP - GOT_IP event will handle takeover
        esp_netif_dhcpc_start(netif);
      } else {
        ESP_LOGW(TAG, "Ethernet disconnected, skipping DHCP fallback");
      }
    } else {
      // Static IP succeeded - apply takeover using unified checkpoint
      xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
      static_ip_in_progress = false;
      static_ip_task_handle = NULL;
      xSemaphoreGive(connIpSemaphoreHandle);

      eth_check_and_apply_takeover(netif);
      ESP_LOGI(TAG, "Static IP configuration complete");
    }
  } else {
    // Static IP configuration failed, DHCP should already be running
    ESP_LOGW(TAG, "Static IP configuration failed, using DHCP");
    xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
    static_ip_in_progress = false;
    static_ip_task_handle = NULL;
    xSemaphoreGive(connIpSemaphoreHandle);
  }

#if CONFIG_SNAPCLIENT_HEAP_DIAG
  // Short-lived tasks don't show up in the periodic HEAPDIAG stack list
  ESP_LOGI("HEAPDIAG", "stack %-16s hwm %5u (task ends)",
           pcTaskGetName(NULL), (unsigned)uxTaskGetStackHighWaterMark(NULL));
  if (ping_stack_free != UINT32_MAX) {
    ESP_LOGI("HEAPDIAG", "stack %-16s hwm %5u (task ended)", "ping",
             (unsigned)ping_stack_free);
  }
#endif
  vTaskDelete(NULL);
}

/** Event handler for Ethernet events */
static void eth_event_handler(void *arg, esp_event_base_t event_base,
                              int32_t event_id, void *event_data) {
  uint8_t mac_addr[ETH_ADDR_LEN] = {0};
  /* we can get the ethernet driver handle from event data */
  esp_eth_handle_t eth_handle = *(esp_eth_handle_t *)event_data;
  esp_netif_t *netif = (esp_netif_t *)arg;

  switch (event_id) {
    case ETHERNET_EVENT_CONNECTED:
      esp_eth_ioctl(eth_handle, ETH_CMD_G_MAC_ADDR, mac_addr);
      ESP_LOGI(TAG, "Ethernet Link Up");
      ESP_LOGI(TAG, "Ethernet HW Addr %02x:%02x:%02x:%02x:%02x:%02x",
               mac_addr[0], mac_addr[1], mac_addr[2], mac_addr[3], mac_addr[4],
               mac_addr[5]);

      // Check if MAC is already unified or will be deferred
      uint8_t expected_mac[ETH_ADDR_LEN];
      if (network_get_unified_mac_internal(expected_mac) == ESP_OK) {
        if (memcmp(mac_addr, expected_mac, ETH_ADDR_LEN) == 0) {
          ESP_LOGI(TAG, "Ethernet MAC matches WiFi MAC (unified)");
        } else {
          ESP_LOGI(TAG, "Ethernet using default MAC (will unify when ready)");
        }
      }

#if CONFIG_LWIP_IPV6
      // Create IPv6 link-local address unconditionally.
      // With deferred MAC unification, Ethernet uses its own default MAC during
      // playback, so NDP traffic won't affect the switch's WiFi forwarding.
      {
        esp_err_t ipv6_err = esp_netif_create_ip6_linklocal(netif);
        if (ipv6_err != ESP_OK) {
          if (ipv6_err == ESP_ERR_ESP_NETIF_IF_NOT_READY) {
            ESP_LOGD(TAG, "IPv6 link-local: interface not ready yet (normal during link-up)");
          } else {
            ESP_LOGW(TAG, "Failed to create IPv6 link-local: %s (continuing)", esp_err_to_name(ipv6_err));
          }
        }
      }
#endif

      // Plan to prefer Ethernet and unify MAC once Ethernet has acquired
      // an IP (after DHCP or static IP is applied). Set unconditionally
      // so MAC unification happens even when ETH links up before WiFi.
      xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
      want_eth_takeover = true;
      xSemaphoreGive(connIpSemaphoreHandle);
      ESP_LOGI(TAG, "Ethernet present; will unify MAC after IP acquired");

      // Handle static IP mode (spawn task instead of blocking)
      if (current_eth_mode == 2) {  // Static
        xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);

        // Kill any existing static IP task before starting a new one
        if (static_ip_task_handle != NULL) {
          ESP_LOGW(TAG, "Aborting previous static IP task");
          vTaskDelete(static_ip_task_handle);
          static_ip_task_handle = NULL;
        }

        // Always defer MAC unification to avoid switch MAC flapping
        // when both WiFi and Ethernet are up simultaneously
        mac_unification_pending = true;
        mac_unification_netif = netif;

        // Check if playback is active - defer static IP too
        if (network_is_playback_active()) {
          ESP_LOGI(TAG, "Playback active; deferring static IP and MAC unification until playback stops");
          static_ip_pending = true;
          static_ip_netif = netif;
          static_ip_in_progress = false;
          xSemaphoreGive(connIpSemaphoreHandle);
          break;
        }

        // Store netif in protected variable BEFORE creating task
        static_ip_netif = netif;
        static_ip_in_progress = true;
        static_ip_pending = false;
        xSemaphoreGive(connIpSemaphoreHandle);

        // Spawn task to handle static IP in background (doesn't block event handler)
        BaseType_t task_created = xTaskCreate(
            static_ip_task,
            "eth_static_ip",
            ETH_STATIC_IP_TASK_STACK,
            NULL,  // Task uses protected static_ip_netif instead
            ETH_STATIC_IP_TASK_PRIORITY,
            &static_ip_task_handle
        );

        if (task_created != pdPASS) {
          ESP_LOGE(TAG, "Failed to create static IP task, falling back to DHCP");
          xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
          static_ip_in_progress = false;
          static_ip_netif = NULL;
          static_ip_task_handle = NULL;
          xSemaphoreGive(connIpSemaphoreHandle);
          // Explicitly start DHCP as fallback
          esp_err_t dhcp_err = esp_netif_dhcpc_start(netif);
          if (dhcp_err != ESP_OK && dhcp_err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
            ESP_LOGE(TAG, "Failed to start DHCP fallback: %s", esp_err_to_name(dhcp_err));
          }
        }
      } else if (current_eth_mode == 1) {
        // DHCP mode: always defer MAC unification. Applying the unified MAC
        // while WiFi is also active causes MAC flapping on the switch (same
        // MAC seen on two ports), leading to packet loss and TCP resets.
        // MAC will be unified during takeover when traffic shifts to Ethernet.
        xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
        mac_unification_pending = true;
        mac_unification_netif = netif;
        xSemaphoreGive(connIpSemaphoreHandle);

        // Restart DHCP client — it was stopped on disconnect (see
        // ETHERNET_EVENT_DISCONNECTED) and won't resume automatically.
        // Without this, ESP-IDF's internal connected handler takes the
        // static-IP path ("invalid static ip") and no IPv4 is obtained.
        esp_err_t dhcp_err = esp_netif_dhcpc_start(netif);
        if (dhcp_err != ESP_OK && dhcp_err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
          ESP_LOGW(TAG, "Failed to restart DHCP on reconnect: %s", esp_err_to_name(dhcp_err));
        }

        ESP_LOGI(TAG, "DHCP mode: MAC unification deferred until takeover...");
      }

      break;
    case ETHERNET_EVENT_DISCONNECTED:
      // Defensive check - semaphore should be created in eth_start()
      if (!connIpSemaphoreHandle) {
        ESP_LOGE(TAG, "Semaphore not initialized in disconnect handler");
        break;
      }
      xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
      connected = false;

      // Kill any running static IP task immediately
      if (static_ip_task_handle != NULL) {
        ESP_LOGI(TAG, "Killing static IP task on disconnect");
        vTaskDelete(static_ip_task_handle);
        static_ip_task_handle = NULL;
      }

      // Reset static IP state guards on disconnect
      static_ip_in_progress = false;
      static_ip_pending = false;
      static_ip_netif = NULL;

      // Reset MAC unification state on disconnect
      mac_unification_pending = false;
      mac_unification_netif = NULL;

#if CONFIG_LWIP_IPV6
      // Clear stale IPv6 addresses so the next Link Up starts fresh.
      // Without this, esp_netif_create_ip6_linklocal() operates on a
      // netif with leftover IPv6 state, increasing stack usage in the
      // sys_evt task and causing a stack overflow on reconnection.
      {
        esp_ip6_addr_t ip6;
        if (esp_netif_get_ip6_linklocal(netif, &ip6) == ESP_OK) {
          esp_netif_remove_ip6_address(netif, &ip6);
        }
        if (esp_netif_get_ip6_global(netif, &ip6) == ESP_OK) {
          esp_netif_remove_ip6_address(netif, &ip6);
        }
      }
#endif

      // Revert Ethernet to temp MAC so next Link Up doesn't have the same
      // MAC as WiFi (which causes switch MAC flapping on both ports)
      {
        uint8_t temp_mac[ETH_ADDR_LEN];
        if (esp_read_mac(temp_mac, ESP_MAC_ETH) == ESP_OK) {
          esp_eth_ioctl(eth_handle, ETH_CMD_S_MAC_ADDR, temp_mac);
          esp_netif_set_mac(netif, temp_mac);
          ESP_LOGD(TAG, "Reverted to temp MAC: %02X:%02X:%02X:%02X:%02X:%02X",
                   temp_mac[0], temp_mac[1], temp_mac[2],
                   temp_mac[3], temp_mac[4], temp_mac[5]);
        }
      }

      // Stop any running DHCP client to avoid confusion
      esp_err_t dhcp_err = esp_netif_dhcpc_stop(netif);
      if (dhcp_err != ESP_OK && dhcp_err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGD(TAG, "DHCP stop returned: %s", esp_err_to_name(dhcp_err));
      }

      /* If we previously changed the default netif to prefer Ethernet, reset
       * the flag and trigger a reconnect so the system falls back to WiFi.
       */
      if (we_changed_default_netif) {
        ESP_LOGI(TAG, "Ethernet disconnected; triggering WiFi fallback");
        we_changed_default_netif = false;
        want_eth_takeover = false;  // Clear intent - we completed takeover and now falling back
        eth_got_ip_time = 0;        // Reset grace period timer
        xSemaphoreGive(connIpSemaphoreHandle);

        // Re-enable WiFi if it was suppressed during takeover
        if (wifi_is_suppressed()) {
          wifi_clear_suppression(true);
        }

        // Reset default netif to WiFi so setup_network() uses it
        esp_netif_t *sta_netif = network_get_netif_from_desc(NETWORK_INTERFACE_DESC_STA);
        if (sta_netif) {
          esp_netif_set_default_netif(sta_netif);
        }
        /* Request reconnect so main re-evaluates network and uses WiFi */
        sc_restart_snapclient();
      } else {
        /* Preserve want_eth_takeover on brief disconnect - if Ethernet reconnects
         * quickly, we still want to complete the takeover. Only clear if we
         * actually completed takeover (handled above).
         */
        ESP_LOGD(TAG, "Ethernet disconnected before takeover completed, preserving intent");
        eth_got_ip_time = 0;        // Reset grace period timer
        xSemaphoreGive(connIpSemaphoreHandle);
      }

      ESP_LOGI(TAG, "Ethernet Link Down");
      break;
    case ETHERNET_EVENT_START:
      ESP_LOGI(TAG, "Ethernet Started");
      break;
    case ETHERNET_EVENT_STOP:
      ESP_LOGI(TAG, "Ethernet Stopped");
      break;
    default:
      break;
  }
}

/** Event handler for IP_EVENT_ETH_LOST_IP */
static void lost_ip_event_handler(void *arg, esp_event_base_t event_base,
                                  int32_t event_id, void *event_data) {
  ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;

  for (int i = 0; i < eth_port_cnt; i++) {
    char if_desc_str[32];  // Larger buffer to prevent overflow
    snprintf(if_desc_str, sizeof(if_desc_str), "%s%d", NETWORK_INTERFACE_DESC_ETH, i);

    if (network_is_our_netif(if_desc_str, event->esp_netif)) {
      ESP_LOGI(TAG, "Ethernet Lost IP Address");

      xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
      memcpy((void *)&ip_info, (const void *)&event->ip_info,
             sizeof(esp_netif_ip_info_t));
      connected = false;
      xSemaphoreGive(connIpSemaphoreHandle);

      break;
    }
  }
}

/** Event handler for IP_EVENT_ETH_GOT_IP */
static void got_ip_event_handler(void *arg, esp_event_base_t event_base,
                                 int32_t event_id, void *event_data) {
  ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;

  for (int i = 0; i < eth_port_cnt; i++) {
    char if_desc_str[32];  // Larger buffer to prevent overflow
    snprintf(if_desc_str, sizeof(if_desc_str), "%s%d", NETWORK_INTERFACE_DESC_ETH, i);

    if (network_is_our_netif(if_desc_str, event->esp_netif)) {
      xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);

      // Record timestamp when Ethernet got IP for grace period enforcement
      eth_got_ip_time = esp_timer_get_time();

      memcpy((void *)&ip_info, (const void *)&event->ip_info,
             sizeof(esp_netif_ip_info_t));
      connected = true;

      ESP_LOGI(TAG, "Ethernet Got IP Address");
      ESP_LOGI(TAG, "~~~~~~~~~~~");
      ESP_LOGI(TAG, "ETHIP:" IPSTR, IP2STR(&ip_info.ip));
      ESP_LOGI(TAG, "ETHMASK:" IPSTR, IP2STR(&ip_info.netmask));
      ESP_LOGI(TAG, "ETHGW:" IPSTR, IP2STR(&ip_info.gw));
      ESP_LOGI(TAG, "~~~~~~~~~~~");

      xSemaphoreGive(connIpSemaphoreHandle);

      /* Check and apply Ethernet takeover (handles playback check internally) */
      eth_check_and_apply_takeover(event->esp_netif);
      wifi_improv_other_ip();

      break;
    }
  }
}

/**
 * @brief Get Ethernet IP information and connection status
 *
 * Thread-safe function to retrieve current Ethernet IP configuration.
 *
 * @param[out] ip Pointer to receive IP info (can be NULL to just check status)
 * @return true if Ethernet is connected with valid IP, false otherwise
 */
bool eth_get_ip(esp_netif_ip_info_t *ip) {
  xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);

  if (ip) {
    memcpy((void *)ip, (const void *)&ip_info, sizeof(esp_netif_ip_info_t));
  }
  bool _connected = connected;

  xSemaphoreGive(connIpSemaphoreHandle);

  return _connected;
}

/**
 * @brief Check if Ethernet takeover is pending (linked up, waiting for IP) or running
 *
 * Used by connection_handler to avoid committing to WiFi when Ethernet
 * is about to acquire an IP and take over as the preferred interface.
 */
bool eth_is_takeover_pending(void) {
  xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
  bool pending = (want_eth_takeover && !we_changed_default_netif) ||
                 eth_takeover_running;
  xSemaphoreGive(connIpSemaphoreHandle);
  return pending;
}

/**
 * @brief Check if Ethernet is enabled in configuration
 *
 * Used by connection_handler to decide whether to wait briefly for
 * Ethernet link-up before committing to WiFi at boot.
 */
bool eth_is_enabled(void) {
  return current_eth_mode != 0;
}

/**
 * @brief Handle playback stopped event
 *
 * Called by eth_deferred_task once playback has stopped. Completes any pending
 * Ethernet takeover or deferred static IP configuration that was delayed
 * during active playback.
 */
static void eth_on_playback_stopped(void) {
  // Defensive check - semaphore should be created in eth_start()
  if (!connIpSemaphoreHandle) {
    ESP_LOGD(TAG, "eth_on_playback_stopped: semaphore not initialized (Ethernet disabled?)");
    return;
  }

  bool do_takeover = false;
  bool do_static_ip = false;
  bool do_mac_unify = false;
  esp_netif_t *pending_netif = NULL;

  xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);

  // Check for pending MAC unification (always process first)
  if (mac_unification_pending && mac_unification_netif) {
    do_mac_unify = true;
    pending_netif = mac_unification_netif;
    mac_unification_pending = false;
    mac_unification_netif = NULL;
  }

  // Check for pending static IP configuration (takes priority over takeover)
  if (static_ip_pending && static_ip_netif && !static_ip_in_progress) {
    do_static_ip = true;
    pending_netif = static_ip_netif;
    static_ip_pending = false;
    static_ip_in_progress = true;
  }
  // Check for pending takeover (DHCP path or already-configured static IP)
  // ✓ Re-verify playback is not active - protects against playback resuming between
  //   the time the STOPPED event was set and this function executes
  else if (want_eth_takeover && connected && !we_changed_default_netif &&
           !network_is_playback_active()) {
    do_takeover = true;
    want_eth_takeover = false;
  }

  xSemaphoreGive(connIpSemaphoreHandle);

  ESP_LOGI(TAG, "eth_on_playback_stopped: mac_unify=%d static_ip=%d takeover=%d",
           do_mac_unify, do_static_ip, do_takeover);

  // Handle pending MAC unification (deferred during playback)
  if (do_mac_unify) {
    // Clear takeover flag — we're handling the transition via mac_unify path.
    // Without this, eth_is_takeover_pending() returns true during the handover,
    // causing setup_network() to waste time in the "waiting for ETH" loop.
    xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
    want_eth_takeover = false;
    xSemaphoreGive(connIpSemaphoreHandle);

    // Step 1: Make Ethernet the default netif (DHCP: and drop its temporary
    // IP, obtained with the temporary MAC) BEFORE requesting the reconnect.
    // The main loop closes the old Wi-Fi connection cleanly, backs off 2 s and
    // then waits in "Default netif ETH_DEF waiting for IP..." until DHCP with
    // the unified MAC or the deferred static IP is done. Otherwise it
    // reconnected from the temporary Ethernet IP (DHCP) or over Wi-Fi
    // (static), and that connection was aborted moments later.
    // we_changed_default_netif also arms the Wi-Fi fallback on link loss.
    // DHCP only: a static IP (already configured, or applied by the deferred
    // static IP task below) is kept.
    bool use_dhcp = !do_static_ip && eth_dhcpc_running(pending_netif);
    if (use_dhcp) {
      esp_netif_dhcpc_stop(pending_netif);
    }
    esp_err_t err = esp_netif_set_default_netif(pending_netif);
    if (err == ESP_OK) {
      xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
      we_changed_default_netif = true;
      xSemaphoreGive(connIpSemaphoreHandle);
    } else {
      ESP_LOGE(TAG, "Failed to set default netif: %s", esp_err_to_name(err));
    }

    sc_restart_snapclient();

    // Wait for main loop to close old connection + server cleanup.
    // The main loop's RESTART path delays 2000ms after socket close
    // (see http_get_task in main.c). This must exceed that to ensure
    // the socket is fully torn down before we suppress WiFi below.
    vTaskDelay(pdMS_TO_TICKS(2500));

    // Now safe to suppress WiFi and apply unified MAC
    ESP_LOGI(TAG, "Playback stopped: unifying MAC on Ethernet");
    wifi_suppress_for_takeover();
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(100));

    esp_err_t mac_err = eth_apply_unified_mac(pending_netif);
    if (mac_err != ESP_OK) {
      ESP_LOGE(TAG, "Failed to apply unified MAC: %s, restoring WiFi",
               esp_err_to_name(mac_err));
      wifi_clear_suppression(true);
      esp_netif_t *sta_netif = network_get_netif_from_desc(NETWORK_INTERFACE_DESC_STA);
      if (sta_netif) {
        esp_netif_set_default_netif(sta_netif);
      }
      if (use_dhcp) {
        esp_netif_dhcpc_start(pending_netif);  // stopped in step 1
      }
      xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
      we_changed_default_netif = false;
      want_eth_takeover = true;  // allow retry
      xSemaphoreGive(connIpSemaphoreHandle);
      return;
    }

    if (!do_static_ip) {
      if (use_dhcp) {
        esp_netif_dhcpc_start(pending_netif);
      }
      return;
    }
    // Static IP mode: fall through to static IP handling below
  }

  // Handle pending static IP configuration
  if (do_static_ip) {
    ESP_LOGI(TAG, "Playback stopped: starting deferred static IP configuration");
    BaseType_t task_created = xTaskCreate(
        static_ip_task,
        "eth_static_ip",
        ETH_STATIC_IP_TASK_STACK,
        NULL,  // Task uses protected static_ip_netif instead
        ETH_STATIC_IP_TASK_PRIORITY,
        &static_ip_task_handle
    );

    if (task_created != pdPASS) {
      ESP_LOGE(TAG, "Failed to create deferred static IP task, falling back to DHCP");
      xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
      static_ip_in_progress = false;
      static_ip_task_handle = NULL;
      xSemaphoreGive(connIpSemaphoreHandle);
      // Explicitly start DHCP as fallback
      if (pending_netif) {
        esp_err_t dhcp_err = esp_netif_dhcpc_start(pending_netif);
        if (dhcp_err != ESP_OK && dhcp_err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
          ESP_LOGE(TAG, "Failed to start DHCP fallback: %s", esp_err_to_name(dhcp_err));
        }
      }
    }
    return;
  }

  // Handle pending takeover
  if (do_takeover) {
    ESP_LOGI(TAG, "Playback stopped: performing pending Ethernet takeover");
    esp_netif_t *eth_netif = network_get_netif_from_desc(NETWORK_INTERFACE_DESC_ETH);
    if (eth_netif) {
      // Verify Ethernet has IP immediately to avoid race with disconnect event
      if (!network_has_ip(eth_netif)) {
        ESP_LOGD(TAG, "eth_on_playback_stopped: Ethernet has no IP, aborting takeover");
        xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
        want_eth_takeover = false;
        xSemaphoreGive(connIpSemaphoreHandle);
        return;
      }

      esp_err_t err = esp_netif_set_default_netif(eth_netif);
      if (err == ESP_OK) {
        xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
        we_changed_default_netif = true;
        xSemaphoreGive(connIpSemaphoreHandle);
        sc_restart_snapclient();
      } else {
        ESP_LOGE(TAG, "Failed to set default netif: %s", esp_err_to_name(err));
        // Restore takeover intent so it can be retried
        xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
        want_eth_takeover = true;
        xSemaphoreGive(connIpSemaphoreHandle);
      }
    } else {
      ESP_LOGW(TAG, "Playback-stopped takeover: ETH netif not found");
      // Restore takeover intent so it can be retried when netif becomes available
      xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
      want_eth_takeover = true;
      xSemaphoreGive(connIpSemaphoreHandle);
    }
  }
}

#if CONFIG_LWIP_IPV6
static void eth_on_got_ipv6(void *arg, esp_event_base_t event_base,
                            int32_t event_id, void *event_data) {
  ip_event_got_ip6_t *event = (ip_event_got_ip6_t *)event_data;
  if (!network_is_our_netif(NETWORK_INTERFACE_DESC_ETH, event->esp_netif)) {
    return;
  }
  esp_ip6_addr_type_t ipv6_type =
      esp_netif_ip6_get_addr_type(&event->ip6_info.ip);
  ESP_LOGI(TAG,
           "Got IPv6 event: Interface \"%s\" address: " IPV6STR ", type: %s",
           esp_netif_get_desc(event->esp_netif), IPV62STR(event->ip6_info.ip),
           ipv6_addr_types_to_str[ipv6_type]);
}
#endif

/** Init function that exposes to the main application */
void eth_start(void) {
  // Initialize semaphores first (needed even if Ethernet is disabled)
  if (!connIpSemaphoreHandle) {
    connIpSemaphoreHandle = xSemaphoreCreateMutex();
  }
  // Create ping semaphore once here to avoid leak from repeated creation
  if (!ping_done_sem) {
    ping_done_sem = xSemaphoreCreateBinary();
  }

  // Check Ethernet mode from settings
  settings_get_eth_mode(&current_eth_mode);
  ESP_LOGI(TAG, "Ethernet mode: %ld (%s)", (long)current_eth_mode,
           current_eth_mode == 0 ? "Disabled" :
           current_eth_mode == 1 ? "DHCP" : "Static");

  // If Ethernet is disabled, skip all initialization
  if (current_eth_mode == 0) {
    ESP_LOGI(TAG, "Ethernet disabled by configuration");
    return;
  }

  // Initialize Ethernet driver
  esp_eth_handle_t *eth_handles;
  esp_err_t ret = eth_init(&eth_handles, &eth_port_cnt);
  if (ret != ESP_OK || eth_port_cnt == 0) {
    ESP_LOGE(TAG, "Ethernet driver init failed: %s", esp_err_to_name(ret));
    eth_auto_disable_and_persist();
    return;
  }

#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET || CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
  esp_netif_t *eth_netif = NULL;

  // Create instance(s) of esp-netif for Ethernet(s)
  if (eth_port_cnt == 1) {
    // Use ESP_NETIF_DEFAULT_ETH when just one Ethernet interface is used and
    // you don't need to modify default esp-netif configuration parameters.
    esp_netif_config_t cfg = ESP_NETIF_DEFAULT_ETH();
    eth_netif = esp_netif_new(&cfg);
    if (!eth_netif) {
      ESP_LOGE(TAG, "Failed to create Ethernet netif");
      eth_cleanup_drivers(eth_handles, eth_port_cnt);
      eth_auto_disable_and_persist();
      return;
    }

    network_set_dhcp_name(eth_netif);

    esp_eth_netif_glue_handle_t glue = esp_eth_new_netif_glue(eth_handles[0]);
    if (!glue) {
      ESP_LOGE(TAG, "Failed to create netif glue");
      esp_netif_destroy(eth_netif);
      eth_cleanup_drivers(eth_handles, eth_port_cnt);
      eth_auto_disable_and_persist();
      return;
    }

    ret = esp_netif_attach(eth_netif, glue);
    if (ret != ESP_OK) {
      ESP_LOGE(TAG, "Failed to attach Ethernet to TCP/IP stack: %s", esp_err_to_name(ret));
      esp_eth_del_netif_glue(glue);
      esp_netif_destroy(eth_netif);
      eth_cleanup_drivers(eth_handles, eth_port_cnt);
      eth_auto_disable_and_persist();
      return;
    }

  } else {
    // Use ESP_NETIF_INHERENT_DEFAULT_ETH when multiple Ethernet interfaces are
    // used and so you need to modify esp-netif configuration parameters for
    // each interface (name, priority, etc.).
    esp_netif_inherent_config_t esp_netif_config =
        ESP_NETIF_INHERENT_DEFAULT_ETH();
    esp_netif_config_t cfg_spi = {.base = &esp_netif_config,
                                  .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH};
    char if_key_str[32];   // Larger buffer to prevent overflow
    char if_desc_str[32];  // Larger buffer to prevent overflow

    // Track created netifs for cleanup on partial failure
    esp_netif_t *created_netifs[SPI_ETHERNETS_NUM + INTERNAL_ETHERNETS_NUM];
    memset(created_netifs, 0, sizeof(created_netifs));

    for (int i = 0; i < eth_port_cnt; i++) {
      snprintf(if_key_str, sizeof(if_key_str), "ETH_%d", i);
      snprintf(if_desc_str, sizeof(if_desc_str), "%s%d", NETWORK_INTERFACE_DESC_ETH, i);
      esp_netif_config.if_key = if_key_str;
      esp_netif_config.if_desc = if_desc_str;
      // Decrease route priority for each subsequent interface, with underflow protection
      uint32_t decrement = (uint32_t)i * 5;
      if (esp_netif_config.route_prio > decrement) {
        esp_netif_config.route_prio -= decrement;
      } else {
        esp_netif_config.route_prio = 1;
      }
      eth_netif = esp_netif_new(&cfg_spi);

      if (!eth_netif) {
        ESP_LOGE(TAG, "Failed to create Ethernet netif %d", i);
        // Cleanup previously created netifs
        for (int j = 0; j < i; j++) {
          if (created_netifs[j]) esp_netif_destroy(created_netifs[j]);
        }
        eth_cleanup_drivers(eth_handles, eth_port_cnt);
        eth_auto_disable_and_persist();
        return;
      }
      created_netifs[i] = eth_netif;
      network_set_dhcp_name(eth_netif);

      esp_eth_netif_glue_handle_t glue = esp_eth_new_netif_glue(eth_handles[i]);
      if (!glue) {
        ESP_LOGE(TAG, "Failed to create netif glue %d", i);
        // Cleanup all created netifs including current
        for (int j = 0; j <= i; j++) {
          if (created_netifs[j]) esp_netif_destroy(created_netifs[j]);
        }
        eth_cleanup_drivers(eth_handles, eth_port_cnt);
        eth_auto_disable_and_persist();
        return;
      }

      ret = esp_netif_attach(eth_netif, glue);
      if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to attach Ethernet %d: %s", i, esp_err_to_name(ret));
        esp_eth_del_netif_glue(glue);
        // Cleanup all created netifs including current
        for (int j = 0; j <= i; j++) {
          if (created_netifs[j]) esp_netif_destroy(created_netifs[j]);
        }
        eth_cleanup_drivers(eth_handles, eth_port_cnt);
        eth_auto_disable_and_persist();
        return;
      }

    }
  }

  // All netif creation/glue/attach paths above succeeded — only now is it safe
  // to publish the driver handle array. Earlier cleanup paths call
  // eth_cleanup_drivers(eth_handles, ...) which frees the array; assigning
  // earlier would leave s_eth_handles dangling and crash later callers of
  // eth_apply_unified_mac().
  s_eth_handles = eth_handles;

  // Register event handlers - non-fatal if these fail
  ret = esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID,
                                   &eth_event_handler, eth_netif);
  if (ret != ESP_OK) {
    ESP_LOGW(TAG, "Failed to register ETH event handler: %s (continuing)", esp_err_to_name(ret));
  }

  ret = esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP,
                                   &got_ip_event_handler, NULL);
  if (ret != ESP_OK) {
    ESP_LOGW(TAG, "Failed to register got_ip handler: %s (continuing)", esp_err_to_name(ret));
  }

  ret = esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP,
                                   &lost_ip_event_handler, NULL);
  if (ret != ESP_OK) {
    ESP_LOGW(TAG, "Failed to register lost_ip handler: %s (continuing)", esp_err_to_name(ret));
  }

#if CONFIG_LWIP_IPV6
  ret = esp_event_handler_register(IP_EVENT, IP_EVENT_GOT_IP6,
                                   &eth_on_got_ipv6, NULL);
  if (ret != ESP_OK) {
    ESP_LOGW(TAG, "Failed to register IPv6 handler: %s (continuing)", esp_err_to_name(ret));
  }
#endif

  // Start Ethernet driver state machine - non-fatal, may recover when cable plugged in
  for (int i = 0; i < eth_port_cnt; i++) {
    ret = esp_eth_start(eth_handles[i]);
    if (ret != ESP_OK) {
      ESP_LOGW(TAG, "Failed to start Ethernet %d: %s (may recover on cable connect)",
               i, esp_err_to_name(ret));
    }
  }

#if CONFIG_SNAPCLIENT_ETH_LINK_TEST
  xTaskCreate(eth_link_test_task, "eth_ltest", 2560, NULL, 3, NULL);
#endif
  // Timer for operations deferred until playback stops
  if (deferred_timer == NULL) {
    const esp_timer_create_args_t timer_args = {
        .callback = eth_deferred_timer_cb,
        .name = "eth_deferred",
    };
    if (esp_timer_create(&timer_args, &deferred_timer) != ESP_OK) {
      deferred_timer = NULL;
      ESP_LOGW(TAG, "Failed to create the deferred-ops timer (deferred operations may not work)");
    }
  }

  ESP_LOGI(TAG, "Ethernet initialization complete");
#endif
}

