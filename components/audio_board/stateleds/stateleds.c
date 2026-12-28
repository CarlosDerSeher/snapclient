/*
 * state LED handler
 * A. Fohl andreas@fohl.net
 * configure state LEDs for custom boards
 */
#include "stateleds.h"

#include <driver/gpio.h>
#include <stdbool.h>

#include "esp_log.h"

#ifndef CONFIG_SNAPCLIENT_PLAY_LED_PIN
#define CONFIG_SNAPCLIENT_PLAY_LED_PIN -1
#endif

#ifndef CONFIG_SNAPCLIENT_IDLE_LED_PIN
#define CONFIG_SNAPCLIENT_IDLE_LED_PIN -1
#endif

#ifndef CONFIG_SNAPCLIENT_MUTE_LED_PIN
#define CONFIG_SNAPCLIENT_MUTE_LED_PIN -1
#endif

#ifndef CONFIG_SNAPCLIENT_ERR_LED_PIN
#define CONFIG_SNAPCLIENT_ERR_LED_PIN -1
#endif

static const char *TAG = "STATELEDS";

esp_err_t stateleds_init() {
  esp_err_t ret_tmp = ESP_OK;
  esp_err_t ret = ESP_OK;
  
#if CONFIG_SNAPCLIENT_PLAY_LED_PIN != -1
  gpio_reset_pin(CONFIG_SNAPCLIENT_PLAY_LED_PIN);
  gpio_config_t io_conf_play;

  io_conf_play.intr_type = GPIO_INTR_DISABLE;
  io_conf_play.mode = GPIO_MODE_OUTPUT;
  io_conf_play.pin_bit_mask = (1ULL << CONFIG_SNAPCLIENT_PLAY_LED_PIN);
  io_conf_play.pull_down_en = 0;
  io_conf_play.pull_up_en = 0;

  ret_tmp = gpio_config(&io_conf_play);
  if (ret_tmp != ESP_OK) {
    ESP_LOGE(TAG, "PLAY LED gpio config failed for pin %d", CONFIG_SNAPCLIENT_PLAY_LED_PIN);
	ret = ret_tmp;
  } else {
    gpio_set_level(CONFIG_SNAPCLIENT_PLAY_LED_PIN, 0);
    ESP_LOGI(TAG, "Setup PLAY LED %d success", CONFIG_SNAPCLIENT_PLAY_LED_PIN);
  }
#else
  ESP_LOGI(TAG, "PLAY LED Pin not specified");
#endif

#if CONFIG_SNAPCLIENT_IDLE_LED_PIN != -1
  gpio_reset_pin(CONFIG_SNAPCLIENT_IDLE_LED_PIN);
  gpio_config_t io_conf_idle;

  io_conf_idle.intr_type = GPIO_INTR_DISABLE;
  io_conf_idle.mode = GPIO_MODE_OUTPUT;
  io_conf_idle.pin_bit_mask = (1ULL << CONFIG_SNAPCLIENT_IDLE_LED_PIN);
  io_conf_idle.pull_down_en = 0;
  io_conf_idle.pull_up_en = 0;

  ret_tmp = gpio_config(&io_conf_idle);
  if (ret_tmp != ESP_OK) {
    ESP_LOGE(TAG, "IDLE LED gpio config failed for pin %d", CONFIG_SNAPCLIENT_IDLE_LED_PIN);
	ret = ret_tmp;
  } else {
    gpio_set_level(CONFIG_SNAPCLIENT_IDLE_LED_PIN, 0);
    ESP_LOGI(TAG, "Setup IDLE LED %d success", CONFIG_SNAPCLIENT_IDLE_LED_PIN);
  }
#else
  ESP_LOGI(TAG, "IDLE LED Pin not specified");
#endif

#if CONFIG_SNAPCLIENT_MUTE_LED_PIN != -1
  gpio_reset_pin(CONFIG_SNAPCLIENT_MUTE_LED_PIN);
  gpio_config_t io_conf_mute;

  io_conf_mute.intr_type = GPIO_INTR_DISABLE;
  io_conf_mute.mode = GPIO_MODE_OUTPUT;
  io_conf_mute.pin_bit_mask = (1ULL << CONFIG_SNAPCLIENT_MUTE_LED_PIN);
  io_conf_mute.pull_down_en = 0;
  io_conf_mute.pull_up_en = 0;

  ret_tmp = gpio_config(&io_conf_mute);
  if (ret_tmp != ESP_OK) {
    ESP_LOGE(TAG, "MUTE LED gpio config failed for pin %d", CONFIG_SNAPCLIENT_MUTE_LED_PIN);
	ret = ret_tmp;
  } else {
    gpio_set_level(CONFIG_SNAPCLIENT_MUTE_LED_PIN, 0);
    ESP_LOGI(TAG, "Setup MUTE LED %d success", CONFIG_SNAPCLIENT_MUTE_LED_PIN);
  }
#else
  ESP_LOGI(TAG, "MUTE LED not specified");
#endif

#if CONFIG_SNAPCLIENT_ERR_LED_PIN != -1
  gpio_reset_pin(CONFIG_SNAPCLIENT_ERR_LED_PIN);
  gpio_config_t io_conf_err;

  io_conf_err.intr_type = GPIO_INTR_DISABLE;
  io_conf_err.mode = GPIO_MODE_OUTPUT;
  io_conf_err.pin_bit_mask = (1ULL << CONFIG_SNAPCLIENT_ERR_LED_PIN);
  io_conf_err.pull_down_en = 0;
  io_conf_err.pull_up_en = 0;

  ret_tmp = gpio_config(&io_conf_err);
  if (ret_tmp != ESP_OK) {
    ESP_LOGE(TAG, "ERR LED gpio config failed for pin %d", CONFIG_SNAPCLIENT_ERR_LED_PIN);
	ret = ret_tmp;
  } else {
    gpio_set_level(CONFIG_SNAPCLIENT_ERR_LED_PIN, 0);
    ESP_LOGI(TAG, "Setup ERR LED %d success", CONFIG_SNAPCLIENT_ERR_LED_PIN);
  }
#else
  ESP_LOGI(TAG, "ERR LED not specified");
#endif
//Disable Powermanagement for LED Pins (The wil flicker)  
#if CONFIG_PM_ENABLE
  #if CONFIG_SNAPCLIENT_MUTE_LED_PIN != -1
    gpio_sleep_sel_dis(CONFIG_SNAPCLIENT_MUTE_LED_PIN);
  #endif
  #if CONFIG_SNAPCLIENT_PLAY_LED_PIN != -1
    gpio_sleep_sel_dis(CONFIG_SNAPCLIENT_PLAY_LED_PIN);
  #endif
  #if CONFIG_SNAPCLIENT_IDLE_LED_PIN != -1
    gpio_sleep_sel_dis(CONFIG_SNAPCLIENT_IDLE_LED_PIN);
  #endif
  #if CONFIG_SNAPCLIENT_ERR_LED_PIN != -1
    gpio_sleep_sel_dis(CONFIG_SNAPCLIENT_ERR_LED_PIN);
  #endif  
#endif
return ret;
}

esp_err_t stateleds_deinit(void) {
    ESP_LOGI(TAG, "deinit stateleds success");
	esp_err_t ret = ESP_OK;
#if CONFIG_SNAPCLIENT_PLAY_LED_PIN != -1
	ret = gpio_reset_pin(CONFIG_SNAPCLIENT_PLAY_LED_PIN); 
#endif
#if CONFIG_SNAPCLIENT_IDLE_LED_PIN != -1
	ret = gpio_reset_pin(CONFIG_SNAPCLIENT_IDLE_LED_PIN);
#endif
#if CONFIG_SNAPCLIENT_MUTE_LED_PIN != -1
	ret = gpio_reset_pin(CONFIG_SNAPCLIENT_MUTE_LED_PIN);
#endif
#if CONFIG_SNAPCLIENT_ERR_LED_PIN != -1
	ret = gpio_reset_pin(CONFIG_SNAPCLIENT_ERR_LED_PIN);
#endif
#if CONFIG_PM_ENABLE
  #if CONFIG_SNAPCLIENT_MUTE_LED_PIN != -1
    gpio_sleep_sel_en(CONFIG_SNAPCLIENT_MUTE_LED_PIN);
  #endif
  #if CONFIG_SNAPCLIENT_PLAY_LED_PIN != -1
    gpio_sleep_sel_en(CONFIG_SNAPCLIENT_PLAY_LED_PIN);
  #endif
  #if CONFIG_SNAPCLIENT_IDLE_LED_PIN != -1
    gpio_sleep_sel_en(CONFIG_SNAPCLIENT_IDLE_LED_PIN);
  #endif
  #if CONFIG_SNAPCLIENT_ERR_LED_PIN != -1
    gpio_sleep_sel_en(CONFIG_SNAPCLIENT_ERR_LED_PIN);
  #endif  
#endif
return ret;
}

esp_err_t stateleds_setplay(bool enabled){
  esp_err_t ret = ESP_OK;
#if CONFIG_SNAPCLIENT_PLAY_LED_PIN != -1
  gpio_set_level(CONFIG_SNAPCLIENT_PLAY_LED_PIN, enabled);
  ESP_LOGD(TAG, "Set PLAY LED pin %d to %d", CONFIG_SNAPCLIENT_PLAY_LED_PIN, enabled);
#else
  ESP_LOGD(TAG, "PLAY LED Pin not specified");
#endif
  return ret;
}


esp_err_t stateleds_setidle(bool enabled){
  esp_err_t ret = ESP_OK;
#if CONFIG_SNAPCLIENT_IDLE_LED_PIN != -1
  gpio_set_level(CONFIG_SNAPCLIENT_IDLE_LED_PIN, enabled);
  ESP_LOGD(TAG, "Set IDLE LED pin %d to %d", CONFIG_SNAPCLIENT_IDLE_LED_PIN, enabled);
#else
  ESP_LOGD(TAG, "IDLE LED Pin not specified");
#endif
  return ret;
}


esp_err_t stateleds_setmute(bool enabled){
  esp_err_t ret = ESP_OK;
#if CONFIG_SNAPCLIENT_MUTE_LED_PIN != -1
  gpio_set_level(CONFIG_SNAPCLIENT_MUTE_LED_PIN, enabled);
  ESP_LOGD(TAG, "Set MUTE LED pin %d to %d", CONFIG_SNAPCLIENT_MUTE_LED_PIN, enabled);
#else
  ESP_LOGD(TAG, "MUTE LED not specified");
#endif
  return ret;
}

esp_err_t stateleds_seterr(bool enabled){
  esp_err_t ret = ESP_OK;
#if CONFIG_SNAPCLIENT_ERR_LED_PIN != -1
  gpio_set_level(CONFIG_SNAPCLIENT_ERR_LED_PIN, enabled);
  ESP_LOGD(TAG, "Set ERR LED pin %d to %d", CONFIG_SNAPCLIENT_ERR_LED_PIN, enabled);
#else
  ESP_LOGD(TAG, "ERR LED not specified");
#endif
  return ret;
}