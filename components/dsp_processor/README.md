# dsp_processor

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

Filters, software volume and mono mix on the decoded audio. The player calls
`dsp_processor_worker()` once per chunk in its own task, right before the chunk goes to I2S, so a
change is heard at once and not after the whole server buffer.

One flow is active at a time:

| Flow | |
|---|---|
| Stereo | volume only |
| Bass/treble EQ | low shelf and high shelf |
| Bass boost | low shelf |
| Bi-amp | left output low-pass, right output high-pass |

`dspf2DOT1` and `dspfFunkyHonda` are in the code but not implemented. The limits and defaults of the
parameters are in `include/dsp_types.h`. The filters are biquads from `espressif/esp-dsp`.

Rules for changes to the worker:

- 16-bit stereo, in place, no heap allocation (the filters are static).
- The chunk may be in IRAM: read and write whole aligned 32-bit words only.
- No log output above debug level: a line blocks the player task for milliseconds.

Other tasks change a flow with `dsp_processor_set_params_for_flow()` and
`dsp_processor_switch_flow()`; the worker takes the new values over at the next chunk. Storing them
is the job of [`dsp_processor_settings`](../dsp_processor_settings/README.md).

## Options (menuconfig → ESP32 DSP processor config)

| Option | Default | |
|---|---|---|
| `CONFIG_USE_DSP_PROCESSOR` | off | needed for everything below |
| `CONFIG_SNAPCLIENT_USE_SOFT_VOL` | off | for DACs without a volume control |
| `CONFIG_SNAPCLIENT_VOLUME_CURVE_DB_RANGE` | 0 | 0: linear, above: exponential curve of this many dB |
| `CONFIG_SNAPCLIENT_MIX_LR_TO_MONO` | off | both channels play the mix |
| `CONFIG_USE_DSP_SOFT_CLIP` | off | rounds peaks off instead of cutting them |
| `CONFIG_SNAPCLIENT_DSP_EQ_*` | 150 / 8000 Hz, 0 dB | EQ values until others are saved |

## Test

There is no automatic test. Change each value on the web UI's DSP page while playing; with
`CONFIG_SNAPCLIENT_SYNC_DIAG` the log must show no resyncs.
