# dsp_processor_settings

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

Stores the settings of [`dsp_processor`](../dsp_processor/README.md) in NVS and writes them as JSON
for the web UI.

- `dsp_settings_init()` restores the saved flow, parameters and volume curve into the processor. Call
  it after `dsp_processor_init()`.
- `dsp_settings_write_json()` writes the flows with their limits and current values in small pieces,
  without heap allocation. The web UI builds its DSP page from it
  (`GET /capabilities?tab=dsp`), so a new parameter only has to be added to the tables in
  `dsp_processor_settings.c`.

NVS namespace `dsp_settings`: `active_flow`, and `flow_<flow>_<parameter>` such as `flow_5_fc_1`.
`<flow>` is the number in `dspFlows_t`: don't reorder that enum, or saved settings end up in another
flow.

It has no menuconfig options. To test: change values on the DSP page, restart the board and check
that they are still there.
