/*
 * Fixed facts about the board and the firmware build for the web UI
 * (/capabilities?tab=device): audio board, DAC and its pins, processor,
 * firmware and the features compiled in.
 *
 * Everything is known at build or boot time, so the response is written in
 * small chunks straight from a stack buffer: no heap, and the page asks for
 * it once, not polled. The pins come from the audio board API.
 */

#include "device_info.h"
#include "stereo_pair.h"
#include "ui_http_server.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "board_pins_config.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_efuse.h"
#include "esp_flash.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "sdkconfig.h"
#if CONFIG_SPIRAM
#include "esp_psram.h"
#endif

static const char *TAG = "DEVINFO";

/* ---------- board and DAC ---------- */

#define NO_I2C (-1)

/* I2C addresses are 7 bit here; the DAC drivers don't agree on whether
 * CONFIG_DAC_I2C_ADDR is 7 or 8 bit (ADAU1961 uses the 8-bit form) */
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
#define BOARD_NAME "S/PDIF"
#define DAC_NAME "S/PDIF"
#define DAC_I2C_ADDR7 NO_I2C
#elif CONFIG_AUDIO_BOARD_CUSTOM
#define BOARD_NAME "Custom"
#if CONFIG_DAC_ADAU1961
#define DAC_NAME "ADAU1961"
#define DAC_I2C_ADDR7 (CONFIG_DAC_I2C_ADDR >> 1)
#elif CONFIG_DAC_PCM51XX
#define DAC_NAME "PCM51xx"
#define DAC_I2C_ADDR7 CONFIG_DAC_I2C_ADDR
#elif CONFIG_DAC_PCM5102A
#define DAC_NAME "PCM5102A"
#define DAC_I2C_ADDR7 NO_I2C
#elif CONFIG_DAC_MA120
#define DAC_NAME "MA120"
#define DAC_I2C_ADDR7 CONFIG_DAC_I2C_ADDR
#elif CONFIG_DAC_MA120X0
#define DAC_NAME "MA120x0"
#define DAC_I2C_ADDR7 CONFIG_DAC_I2C_ADDR
#elif CONFIG_DAC_MAX98357
#define DAC_NAME "MAX98357"
#define DAC_I2C_ADDR7 NO_I2C
#elif CONFIG_DAC_TAS5805M
/* the driver tells the two apart by address, see tas5805m_probe_model() */
#define DAC_NAME                                              \
  ((CONFIG_DAC_I2C_ADDR >= 0x4C && CONFIG_DAC_I2C_ADDR <= 0x4F) \
       ? "TAS5825M"                                           \
       : "TAS5805M")
#define DAC_I2C_ADDR7 CONFIG_DAC_I2C_ADDR
#elif CONFIG_DAC_PT8211
#define DAC_NAME "PT8211"
#define DAC_I2C_ADDR7 NO_I2C
#else
#define DAC_NAME "unknown"
#define DAC_I2C_ADDR7 NO_I2C
#endif
#elif CONFIG_ESP_LYRAT_V4_3_BOARD
#define BOARD_NAME "ESP32-LyraT V4.3"
#define DAC_NAME "ES8388"
#define DAC_I2C_ADDR7 0x10
#elif CONFIG_ESP_LYRAT_V4_2_BOARD
#define BOARD_NAME "ESP32-LyraT V4.2"
#define DAC_NAME "ES8388"
#define DAC_I2C_ADDR7 0x10
#elif CONFIG_ESP_LYRATD_MSC_V2_1_BOARD
#define BOARD_NAME "ESP32-LyraTD-MSC V2.1"
#define DAC_NAME "ZL38063"
#define DAC_I2C_ADDR7 NO_I2C
#elif CONFIG_ESP_LYRATD_MSC_V2_2_BOARD
#define BOARD_NAME "ESP32-LyraTD-MSC V2.2"
#define DAC_NAME "ZL38063"
#define DAC_I2C_ADDR7 NO_I2C
#elif CONFIG_ESP_LYRAT_MINI_V1_1_BOARD
#define BOARD_NAME "ESP32-LyraT-Mini V1.1"
#define DAC_NAME "ES8311"
#define DAC_I2C_ADDR7 0x18
#elif CONFIG_ESP32_KORVO_DU1906_BOARD
#define BOARD_NAME "ESP32-Korvo-DU1906"
#define DAC_NAME "TAS5805M"
#define DAC_I2C_ADDR7 NO_I2C
#elif CONFIG_ESP32_S2_KALUGA_1_V1_2_BOARD
#define BOARD_NAME "ESP32-S2-Kaluga-1 V1.2"
#define DAC_NAME "ES8311"
#define DAC_I2C_ADDR7 0x18
#elif CONFIG_ESP_AI_THINKER_ES8388_BOARD
#define BOARD_NAME "AI-Thinker ESP32-A1S Audio Kit"
#define DAC_NAME "ES8388"
#define DAC_I2C_ADDR7 0x10
#elif CONFIG_ESP_MUSE_LUXE_BOARD
#define BOARD_NAME "RaspiAudio Muse Luxe"
#define DAC_NAME "ES8388"
#define DAC_I2C_ADDR7 0x10
#else
#define BOARD_NAME "unknown"
#define DAC_NAME "unknown"
#define DAC_I2C_ADDR7 NO_I2C
#endif

/* ---------- processor ---------- */

/* the chip's name like esptool prints it */
static const char *chip_name(const esp_chip_info_t *info) {
#if CONFIG_IDF_TARGET_ESP32
  bool v3 = info->revision >= 300;
  switch (esp_efuse_get_pkg_ver()) {
    case 0:
      return v3 ? "ESP32-D0WDQ6-V3" : "ESP32-D0WDQ6";
    case 1:
      return v3 ? "ESP32-D0WD-V3" : "ESP32-D0WD";
    case 2:
      return "ESP32-D2WD";
    case 4:
      return "ESP32-U4WDH";
    case 5:
      return v3 ? "ESP32-PICO-V3" : "ESP32-PICO-D4";
    case 6:
      return "ESP32-PICO-V3-02";
    case 7:
      return "ESP32-D0WDR2-V3";
    default:
      return "ESP32";
  }
#elif CONFIG_IDF_TARGET_ESP32S2
  return "ESP32-S2";
#elif CONFIG_IDF_TARGET_ESP32S3
  return "ESP32-S3";
#else
  return CONFIG_IDF_TARGET;
#endif
}

/* ---------- chunked JSON writer ---------- */

typedef struct {
  httpd_req_t *req;
  esp_err_t err;
  size_t len;
  char buf[256];
} writer_t;

static void flush(writer_t *w) {
  if (w->err == ESP_OK && w->len > 0) {
    w->err = httpd_resp_send_chunk(w->req, w->buf, w->len);
  }
  w->len = 0;
}

/* appends one piece; a piece must fit in the buffer on its own */
static void put(writer_t *w, const char *fmt, ...) {
  for (int tries = 0; tries < 2; tries++) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(w->buf + w->len, sizeof(w->buf) - w->len, fmt, ap);
    va_end(ap);
    if (n < 0) {
      return;
    }
    if ((size_t)n < sizeof(w->buf) - w->len) {
      w->len += n;
      return;
    }
    flush(w);  // didn't fit: send what's there and try once more
  }
  ESP_LOGE(TAG, "piece too long, dropped");
}

/* compiled-in features as 0/1 (an unset option is not defined at all) */
#if CONFIG_SNAPCLIENT_DISABLE_OPUS
#define F_OPUS_OFF 1
#else
#define F_OPUS_OFF 0
#endif
#if CONFIG_USE_DSP_PROCESSOR
#define F_DSP 1
#else
#define F_DSP 0
#endif
#if CONFIG_SNAPCLIENT_STEREO_PAIR
#define F_PAIR 1
#else
#define F_PAIR 0
#endif
#if CONFIG_LWIP_IPV6
#define F_IPV6 1
#else
#define F_IPV6 0
#endif
#if CONFIG_SNAPCLIENT_SNTP_ENABLE
#define F_SNTP 1
#else
#define F_SNTP 0
#endif
#if CONFIG_SNAPCLIENT_WEB_OTA
#define F_OTA 1
#else
#define F_OTA 0
#endif
#if CONFIG_ENABLE_WIFI_PROVISIONING
#define F_IMPROV 1
#else
#define F_IMPROV 0
#endif
#if CONFIG_SNAPCLIENT_WEB_UI_STATUS
#define F_STATUS 1
#else
#define F_STATUS 0
#endif

/* the stereo pair sends the DAC name to other devices, cut to this length
 * (the TAS5805M/TAS5825M choice is a pointer here, both names fit) */
_Static_assert(sizeof(DAC_NAME) <= STEREO_PAIR_DAC_LEN,
               "DAC name longer than the stereo pair sends");
const char *device_info_dac(void) { return DAC_NAME; }

static const char *b(bool v) { return v ? "true" : "false"; }

/* ---------- response ---------- */

esp_err_t device_info_send(httpd_req_t *req) {
  writer_t w = {.req = req, .err = ESP_OK, .len = 0};

  httpd_resp_set_status(req, "200 OK");
  httpd_resp_set_type(req, "application/json");

  // board and DAC
  put(&w, "{\"board\":\"%s\",\"dac\":\"%s\"", BOARD_NAME, DAC_NAME);
#if DAC_I2C_ADDR7 != NO_I2C
  i2c_config_t i2c = {0};
  if (get_i2c_pins(I2C_NUM_0, &i2c) == ESP_OK) {
    put(&w, ",\"dac_i2c_addr\":%d,\"i2c_sda\":%d,\"i2c_scl\":%d",
        DAC_I2C_ADDR7, i2c.sda_io_num, i2c.scl_io_num);
  } else {
    put(&w, ",\"dac_i2c_addr\":%d", DAC_I2C_ADDR7);
  }
#endif
#if CONFIG_AUDIO_HAL_SPDIF_OUTPUT
  put(&w, ",\"spdif_gpio\":%d", CONFIG_AUDIO_HAL_SPDIF_GPIO);
#else
  board_i2s_pin_t i2s;
  if (get_i2s_pins(I2S_NUM_0, &i2s) == ESP_OK) {
    put(&w, ",\"i2s_bck\":%d,\"i2s_ws\":%d,\"i2s_dout\":%d,\"i2s_mclk\":%d",
        i2s.bck_io_num, i2s.ws_io_num, i2s.data_out_num, i2s.mck_io_num);
  }
#endif

  // processor
  esp_chip_info_t chip;
  esp_chip_info(&chip);
  uint32_t flash = 0;
  esp_flash_get_size(NULL, &flash);
  // without PSRAM support in the build nothing looks for the chip, so the
  // page can only say "not enabled", not whether a chip is fitted
  bool psram_enabled = false;
  size_t psram = 0;
#if CONFIG_SPIRAM
  psram_enabled = true;
  if (esp_psram_is_initialized()) {  // not found at boot: 0
    psram = esp_psram_get_size();
  }
#endif
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  const esp_partition_t *running = esp_ota_get_running_partition();
  put(&w,
      ",\"chip\":\"%s\",\"chip_revision\":\"%d.%d\",\"cores\":%d,"
      "\"cpu_mhz\":%d",
      chip_name(&chip), chip.revision / 100, chip.revision % 100, chip.cores,
      CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
  put(&w,
      ",\"flash_bytes\":%lu,\"psram_enabled\":%s,\"psram_bytes\":%u,"
      "\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\",\"ota_partition\":\"%s\"",
      (unsigned long)flash, b(psram_enabled), (unsigned)psram, mac[0], mac[1], mac[2], mac[3],
      mac[4], mac[5], running ? running->label : "");

  // firmware (all compile-time strings without quotes)
  const esp_app_desc_t *app = esp_app_get_description();
  put(&w, ",\"version\":\"%s\",\"build_date\":\"%s\",\"build_time\":\"%s\"",
      app->version, app->date, app->time);
  put(&w, ",\"idf_version\":\"%s\"", app->idf_ver);

  // features compiled in
  const char *eth =
#if CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET
#if CONFIG_SNAPCLIENT_ETH_PHY_IP101
      "internal (IP101)";
#elif CONFIG_SNAPCLIENT_ETH_PHY_RTL8201
      "internal (RTL8201)";
#elif CONFIG_SNAPCLIENT_ETH_PHY_LAN87XX
      "internal (LAN87xx)";
#elif CONFIG_SNAPCLIENT_ETH_PHY_DP83848
      "internal (DP83848)";
#elif CONFIG_SNAPCLIENT_ETH_PHY_KSZ80XX
      "internal (KSZ80xx)";
#else
      "internal";
#endif
#elif CONFIG_SNAPCLIENT_USE_SPI_ETHERNET
#if CONFIG_SNAPCLIENT_USE_W5500
      "SPI (W5500)";
#elif CONFIG_SNAPCLIENT_USE_DM9051
      "SPI (DM9051)";
#elif CONFIG_SNAPCLIENT_USE_KSZ8851SNL
      "SPI (KSZ8851SNL)";
#else
      "SPI";
#endif
#else
      "none";
#endif
  put(&w, ",\"features\":{\"ethernet\":\"%s\",\"opus\":%s,\"dsp\":%s", eth,
      b(!F_OPUS_OFF),
      b(F_DSP));
  put(&w, ",\"stereo_pair\":%s,\"ipv6\":%s,\"sntp\":%s,\"web_ota\":%s",
      b(F_PAIR),
      b(F_IPV6),
      b(F_SNTP),
      b(F_OTA));
  put(&w, ",\"improv\":%s,\"udp_logger\":%s,\"status_page\":%s}}",
      b(F_IMPROV),
      b(ui_udp_logger_running()),
      b(F_STATUS));

  flush(&w);
  if (w.err != ESP_OK) {
    // headers are out already: end the response, the page sees bad JSON
    ESP_LOGE(TAG, "send failed: %s", esp_err_to_name(w.err));
  }
  httpd_resp_send_chunk(req, NULL, 0);
  return ESP_OK;
}
