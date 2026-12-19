#ifndef _DSP_PROCESSOR_H_
#define _DSP_PROCESSOR_H_

#ifdef __cplusplus
extern "C" {
#endif

#include "esp_err.h"
#include "dsp_types.h"
#include "freertos/FreeRTOS.h"

enum filtertypes {
  LPF,
  HPF,
  BPF,
  BPF0DB,
  NOTCH,
  ALLPASS360,
  ALLPASS180,
  PEAKINGEQ,
  LOWSHELF,
  HIGHSHELF
};


void dsp_processor_init(void);
void dsp_processor_uninit(void);
// dsp_processor_worker() results besides -1 (no data)
#define DSP_PROCESSOR_VOLUME_APPLIED 0
// The active flow has no filters, so the software volume was left to the
// player (player_set_output_volume()), which applies it when the chunk is
// played instead of a whole buffer later: set the chunk's softVolume flag.
// Flows with filters keep applying it before the filters, for headroom.
#define DSP_PROCESSOR_VOLUME_DEFERRED 1

int dsp_processor_worker(char *pcmChnk, uint16_t len, uint32_t samplerate, int ch);
esp_err_t dsp_processor_update_filter_params(filterParams_t *params);

void dsp_processor_set_volome(double volume);

// Set the volume curve dB range (0 = linear, the default; 40-60 is a good
// range to try; 90 = max).
// Maps slider [0,1] to amplitude [10^(-dB/20), 1.0].
// Takes effect immediately; caller is responsible for persisting to NVS.
float dsp_processor_get_volume_curve_db_range(void);
void dsp_processor_set_volume_curve_db_range(float db_range);

/**
 * Set parameters for a specific flow (without switching to it)
 * This allows updating parameters for a flow that's not currently active
 * @param flow The DSP flow to set parameters for
 * @param params The parameters to set
 * @return ESP_OK on success
 */
esp_err_t dsp_processor_set_params_for_flow(dspFlows_t flow, const filterParams_t *params);

/**
 * Switch to a different DSP flow
 * This activates the flow and applies its stored parameters
 * @param flow The DSP flow to switch to
 * @return ESP_OK on success
 */
esp_err_t dsp_processor_switch_flow(dspFlows_t flow);

#ifdef __cplusplus
}
#endif

#endif /* _DSP_PROCESSOR_H_  */
