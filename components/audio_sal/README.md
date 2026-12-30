# audio_sal

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

Small helpers the other ESP-ADF components need: memory (`audio_mem.h`), error checks
(`audio_error.h`), mutexes, queues and threads. Taken from ESP-ADF v2.6. New code outside the ADF
components should use ESP-IDF and FreeRTOS directly.

`audio_malloc()`, `audio_calloc()`, `audio_realloc()` and `audio_strdup()` prefer PSRAM in builds
with PSRAM support.

## Changed from ADF

- If the PSRAM isn't there or has no room, these functions fall back to internal RAM. A PSRAM build
  on a board without PSRAM boots this way (with `CONFIG_SPIRAM_IGNORE_NOTFOUND`).
- Adapted to newer ESP-IDF versions.

It has no menuconfig options. `test/` is ADF's own unit test and isn't used here.
