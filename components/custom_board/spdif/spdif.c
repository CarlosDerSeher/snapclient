#include "audio_hal.h"
#include "esp_err.h"

static esp_err_t spdif_initialize(audio_hal_codec_config_t *codec_cfg) {
  return codec_cfg != NULL ? ESP_OK : ESP_ERR_INVALID_ARG;
}

static esp_err_t spdif_deinitialize(void) { return ESP_OK; }

static esp_err_t spdif_ctrl(audio_hal_codec_mode_t mode,
                            audio_hal_ctrl_t ctrl_state) {
  (void)mode;
  (void)ctrl_state;
  return ESP_OK;
}

static esp_err_t spdif_config_iface(audio_hal_codec_mode_t mode,
                                    audio_hal_codec_i2s_iface_t *iface) {
  (void)mode;
  return iface != NULL ? ESP_OK : ESP_ERR_INVALID_ARG;
}

static esp_err_t spdif_set_mute(bool mute) {
  (void)mute;
  return ESP_OK;
}

static esp_err_t spdif_set_volume(int volume) {
  (void)volume;
  return ESP_OK;
}

static esp_err_t spdif_get_volume(int *volume) {
  if (volume == NULL) {
    return ESP_ERR_INVALID_ARG;
  }
  *volume = AUDIO_HAL_VOL_DEFAULT;
  return ESP_OK;
}

audio_hal_func_t AUDIO_CODEC_SPDIF_DEFAULT_HANDLE = {
    .audio_codec_initialize = spdif_initialize,
    .audio_codec_deinitialize = spdif_deinitialize,
    .audio_codec_ctrl = spdif_ctrl,
    .audio_codec_config_iface = spdif_config_iface,
    .audio_codec_set_mute = spdif_set_mute,
    .audio_codec_set_volume = spdif_set_volume,
    .audio_codec_get_volume = spdif_get_volume,
    .audio_hal_lock = NULL,
    .handle = NULL,
};
