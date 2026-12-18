#include "flash_vdd.h"

#include "sdkconfig.h"

#if CONFIG_IDF_TARGET_ESP32

#include <stdint.h>
#include <stdio.h>

#include "esp_efuse.h"
#include "esp_efuse_table.h"
#include "esp_flash.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/wdt_hal.h"
#include "soc/reset_reasons.h"
#include "soc/gpio_reg.h"
#include "soc/rtc.h"
#include "soc/soc.h"

static const char *TAG = "FLASHVDD";

typedef enum { VOLT_UNKNOWN = 0, VOLT_3V3, VOLT_1V8, VOLT_WIDE } flash_volt_t;

typedef struct {
  uint16_t id;  // manufacturer << 8 | memory type
  const char *name;
  flash_volt_t volt;
} flash_part_t;

// Only families whose supply range is certain. VOLT_3V3: 2.7..3.6 V (or
// 2.3..3.6 V), so 1.8 V is out of spec and forcing 3.3 V is safe.
// VOLT_1V8: 1.65..2.0 V, 3.3 V would damage it. VOLT_WIDE: 1.65..3.6 V.
static const flash_part_t flash_parts[] = {
    {0x2040, "XMC XM25QH", VOLT_3V3},      {0x2070, "XMC XM25QH", VOLT_3V3},
    {0xC840, "GD GD25Q", VOLT_3V3},        {0xC860, "GD GD25LQ", VOLT_1V8},
    {0xC865, "GD GD25WQ", VOLT_WIDE},      {0xEF40, "Winbond W25Q", VOLT_3V3},
    {0xEF70, "Winbond W25Q", VOLT_3V3},    {0xEF60, "Winbond W25Q-W", VOLT_1V8},
    {0xEF80, "Winbond W25Q-W", VOLT_1V8},  {0xC220, "MXIC MX25L", VOLT_3V3},
    {0xC225, "MXIC MX25U", VOLT_1V8},      {0xC228, "MXIC MX25R", VOLT_WIDE},
    {0x6840, "Boya BY25Q", VOLT_3V3},      {0x0B40, "XTX XT25F", VOLT_3V3},
    {0x9D60, "ISSI IS25LP", VOLT_3V3},     {0x9D70, "ISSI IS25WP", VOLT_1V8},
    {0x5E40, "Zbit ZB25VQ", VOLT_3V3},     {0xA140, "Fudan FM25Q", VOLT_3V3},
};

static const char *volt_str[] = {"unknown voltage", "3.3 V part",
                                 "1.8 V part", "1.65-3.6 V part"};

static bool checked = false;
static uint32_t flash_id;
static const flash_part_t *part;
static uint32_t strap;
static bool fuse_force, fuse_reg, fuse_tieh;
static rtc_vddsdio_config_t vdd;
static bool vdd_is_3v3;
static bool mismatch;

#if CONFIG_SNAPCLIENT_FLASH_VDD_FUSE
// Result of a burn at the previous boot; survives the restart after it
#define FUSE_MAGIC 0x46555345u
static RTC_NOINIT_ATTR uint32_t fuse_magic;
static RTC_NOINIT_ATTR int32_t fuse_rc;
static bool fuse_burned_last_boot;
static int32_t fuse_last_rc;

// A software restart keeps the RTC domain, so the bootloader's 1.8/1.9 V
// override in RTC_CNTL_SDIO_CONF (set at an earlier boot, when the eFuse was
// not burned yet) stays and wins over the eFuse. The RTC watchdog's RTC reset
// stage resets the RTC domain too; the ROM then takes the eFuse value.
static void rtc_full_reset(void) {
  wdt_hal_context_t rwdt = RWDT_HAL_CONTEXT_DEFAULT();
  // init locks the registers again: unlock after it (as the bootloader does)
  wdt_hal_init(&rwdt, WDT_RWDT, 0, false);
  wdt_hal_write_protect_disable(&rwdt);
  // RTC slow clock ~150 kHz: ~70 ms
  wdt_hal_config_stage(&rwdt, WDT_STAGE0, 10000, WDT_STAGE_ACTION_RESET_RTC);
  wdt_hal_enable(&rwdt);
  wdt_hal_write_protect_enable(&rwdt);
  while (1) {
  }
}
#endif

// eFuse burned for 3.3 V, but the regulator still runs the old RTC override
static bool rtc_override_left(void) {
  return fuse_force && fuse_reg && fuse_tieh && vdd.force && !vdd_is_3v3;
}

#if CONFIG_SNAPCLIENT_FLASH_VDD_FUSE
// Clears the leftover override with an RTC reset. Only once the running
// image is confirmed (an OTA image restarted before that is rolled back) and
// never right after such an RTC reset (no loop if it doesn't help).
static void apply_fuse_if_needed(bool can_wait) {
  if (!rtc_override_left() ||
      esp_rom_get_reset_reason(0) == RESET_REASON_SYS_RTC_WDT) {
    return;
  }
  esp_ota_img_states_t state;
  if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) ==
          ESP_OK &&
      state == ESP_OTA_IMG_PENDING_VERIFY) {
    return;
  }
  ESP_LOGW(TAG, "RTC reset to apply the 3.3 V flash eFuse");
  if (can_wait) {
    vTaskDelay(pdMS_TO_TICKS(1000));  // let the network logger send it
  }
  rtc_full_reset();
}

static void apply_timer_cb(void *arg) { apply_fuse_if_needed(true); }
#endif

static const char *vdd_source(void) {
  if (vdd.force) {
    return "RTC register (bootloader)";
  }
  return fuse_force ? "eFuse" : "GPIO12 strap";
}

void flash_vdd_check(void) {
  strap = REG_READ(GPIO_STRAP_REG);
  fuse_force = esp_efuse_read_field_bit(ESP_EFUSE_XPD_SDIO_FORCE);
  fuse_reg = esp_efuse_read_field_bit(ESP_EFUSE_XPD_SDIO_REG);
  fuse_tieh = esp_efuse_read_field_bit(ESP_EFUSE_XPD_SDIO_TIEH);
  // What the regulator is set to now (RTC override, else eFuse, else strap)
  vdd = rtc_vddsdio_get_config();
  vdd_is_3v3 = vdd.tieh == RTC_VDDSDIO_TIEH_3_3V;

  flash_id = 0;
  if (esp_flash_read_id(NULL, &flash_id) != ESP_OK) {
    flash_id = 0;
  }
  part = NULL;
  for (size_t i = 0; i < sizeof(flash_parts) / sizeof(flash_parts[0]); i++) {
    if (flash_parts[i].id == (flash_id >> 8)) {
      part = &flash_parts[i];
      break;
    }
  }

  flash_volt_t volt = part ? part->volt : VOLT_UNKNOWN;
  mismatch = (volt == VOLT_3V3 && !vdd_is_3v3) ||
             (volt == VOLT_1V8 && vdd_is_3v3);
  checked = true;

#if CONFIG_SNAPCLIENT_FLASH_VDD_FUSE
  fuse_burned_last_boot = fuse_magic == FUSE_MAGIC;
  fuse_last_rc = fuse_rc;
  fuse_magic = 0;
  if (flash_vdd_needs_3v3_fuse() && (strap & BIT(5)) &&
      !esp_efuse_read_field_bit(ESP_EFUSE_WR_DIS_XPD_SDIO_FORCE) &&
      !esp_efuse_read_field_bit(ESP_EFUSE_WR_DIS_XPD_SDIO_REG) &&
      !esp_efuse_read_field_bit(ESP_EFUSE_WR_DIS_XPD_SDIO_TIEH)) {
    ESP_LOGW(TAG, "burning XPD_SDIO_FORCE/REG/TIEH (3.3 V flash voltage)");
    // One batch: BLOCK0 is programmed in a single operation, so FORCE can't
    // end up set without REG (that would switch the flash supply off)
    esp_err_t err = esp_efuse_batch_write_begin();
    if (err == ESP_OK) {
      err = esp_efuse_write_field_bit(ESP_EFUSE_XPD_SDIO_FORCE);
    }
    if (err == ESP_OK) {
      err = esp_efuse_write_field_bit(ESP_EFUSE_XPD_SDIO_REG);
    }
    if (err == ESP_OK) {
      err = esp_efuse_write_field_bit(ESP_EFUSE_XPD_SDIO_TIEH);
    }
    if (err == ESP_OK) {
      err = esp_efuse_batch_write_commit();
    } else {
      esp_efuse_batch_write_cancel();
    }
    ESP_LOGW(TAG, "burn %s, restarting", esp_err_to_name(err));
    fuse_rc = err;
    fuse_magic = FUSE_MAGIC;
    // Keep this image across the restart: with app rollback, restarting a
    // not yet confirmed OTA image would boot the previous one
    esp_ota_mark_app_valid_cancel_rollback();
    // The eFuse only sets VDD_SDIO at reset, and only at an RTC reset
    rtc_full_reset();
  }
  apply_fuse_if_needed(false);
  if (rtc_override_left() &&
      esp_rom_get_reset_reason(0) != RESET_REASON_SYS_RTC_WDT) {
    // Still here: the OTA image isn't confirmed yet. Check again every 10 s
    // and do the RTC reset once it is (the timer ends with the reset).
    const esp_timer_create_args_t args = {.callback = apply_timer_cb,
                                          .name = "flash_vdd"};
    esp_timer_handle_t timer;
    if (esp_timer_create(&args, &timer) == ESP_OK) {
      esp_timer_start_periodic(timer, 10 * 1000 * 1000);
    }
  }
#endif

  flash_vdd_log();
}

void flash_vdd_log(void) {
  if (!checked) {
    return;
  }
  flash_volt_t volt = part ? part->volt : VOLT_UNKNOWN;
  // The 1.8 V LDO with DREFH 3 is the bootloader's 1.9 V boost
  const char *vdd_str =
      vdd_is_3v3 ? "3.3 V"
                 : (vdd.force && vdd.drefh == 3 ? "1.9 V (1.8 V boosted)"
                                                : "1.8 V");

  ESP_LOGI(TAG,
           "flash %06lx (%s, %s), VDD_SDIO %s via %s; GPIO12 %s at reset "
           "(strap 0x%02lx), eFuse force %d reg %d tieh %d",
           (unsigned long)flash_id, part ? part->name : "unknown",
           volt_str[volt], vdd_str, vdd_source(), (strap & BIT(5)) ? "high" : "low",
           (unsigned long)(strap & 0x3f), fuse_force, fuse_reg, fuse_tieh);

#if CONFIG_SNAPCLIENT_FLASH_VDD_FUSE
  if (fuse_burned_last_boot) {
    ESP_LOGW(TAG, "eFuse burned at the previous boot: %s",
             esp_err_to_name(fuse_last_rc));
  }
#endif

  if (rtc_override_left()) {
    ESP_LOGW(TAG,
             "eFuse is set to 3.3 V, but the 1.8 V override from an earlier "
             "boot is still active: needs an RTC reset or a power cycle");
  }

  if (mismatch) {
    ESP_LOGE(TAG, "MISMATCH: %s flash on %s VDD_SDIO%s",
             volt == VOLT_3V3 ? "3.3 V" : "1.8 V", vdd_str,
             flash_vdd_needs_3v3_fuse()
                 ? " (GPIO12 high at reset, eFuse not set: burn "
                   "set_flash_voltage 3.3V)"
                 : "");
  } else if (volt == VOLT_UNKNOWN) {
    ESP_LOGW(TAG, "flash %06lx not in the table, voltage not checked",
             (unsigned long)flash_id);
  }
}

bool flash_vdd_needs_3v3_fuse(void) {
  return checked && part != NULL && part->volt == VOLT_3V3 && !vdd_is_3v3 &&
         !fuse_force;
}

#else  // CONFIG_IDF_TARGET_ESP32

void flash_vdd_check(void) {}
void flash_vdd_log(void) {}
bool flash_vdd_needs_3v3_fuse(void) { return false; }

#endif  // CONFIG_IDF_TARGET_ESP32
