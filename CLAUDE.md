# CLAUDE.md — snapclient

## Context

- ESP32 Snapcast client, ESP-IDF **v5.5.5**.
- New work targets the **`develop`** branch, which is merged into `master` for releases.
- Goal: **minimum internal RAM use** (DRAM and IRAM), so that boards without PSRAM work well with `sdkconfig.defaults`.
- Reference stream: **FLAC, 44.1 kHz, 16 bit, 2 ch**. Snapserver FLAC uses a fixed blocksize of 1152 frames, so one chunk is 1152 × 4 B = **4608 B** of PCM (~26 ms).
- Server buffer (`buf_ms`, set on the server): aim to play the snapserver default of **1000 ms** without PSRAM as well as we can. It is unknown at build time, so no build-time buffer or pool budget in Kconfig.
- **IRAM is tight on some boards** (ESP32 with PSRAM in particular). Check the IRAM budget before and after any change to `sdkconfig.defaults*`, `CMakeLists.txt` or IRAM code, on all PlatformIO envs (`test/buildall/`).

## Hard rules

1. **No heap allocation in the audio path at runtime.** After the pool is built, decoding and playback must not call `malloc/realloc/free`. Variable-size allocations fragment the heap.
2. **IRAM is 32-bit access only.** Buffers that may live in IRAM (`MALLOC_CAP_32BIT | MALLOC_CAP_EXEC`) are only accessed with aligned `volatile uint32_t` reads/writes; addresses and lengths are multiples of 4. No byte/halfword access, no `memcpy` into or out of them with unaligned lengths, no structs with `bool`/`uint8_t` fields placed in IRAM. Existing code already follows this (`write_callback` copy loop, PCM parser, `dsp_processor_worker`); keep it that way.
3. **No fragmented PCM chunks** (the old `pcm_chunk_fragment_t` code is gone and must not come back): a chunk is always one contiguous pool slot.
4. A FreeRTOS task function must **never `return`** (ESP-IDF aborts). On fatal errors: log, clean up, `vTaskDelete(NULL)`.
5. **Tickless idle (`CONFIG_FREERTOS_USE_TICKLESS_IDLE=y`) stays on** in the defaults.
6. One priority item per branch/PR. Measure before and after (see *Build & verify*).
7. **Always check backward compatibility** and report the result, in the summary of the work and in the PR description: what stays compatible, and every breaking change with who is affected and how to migrate. If nothing breaks, say so. Check at least: saved settings (NVS keys and values), the HTTP API and its JSON, mDNS, OTA updates from older firmware (partition table, rollback), Kconfig options and `sdkconfig.defaults*`, and older snapservers and apps. Ask the maintainer before making a breaking change.
8. **Keep the documentation in sync with the code**, in the same commit or PR. After a change, search for the names and numbers you touched and update what is now wrong: the component's `README.md`, `doc/`, the main `README.md`, Kconfig help texts and header comments. Remove finished items from `TODO.md`. Write each fact in one place and link to it. If no document needed a change, say so in the summary.

## Build & verify

```sh
idf.py set-target esp32
idf.py build
idf.py size              # static DRAM/IRAM
idf.py size-components   # per component
```

At runtime, `CONFIG_SNAPCLIENT_HEAP_DIAG` (log tag `HEAPDIAG`) logs free heap, largest free block and stack high-water marks. A big gap between free size and largest block means fragmentation.

## RAM notes

PCM chunks come from a fixed pool (`pcm_pool`), IRAM first, then DRAM down to a 32 KB DRAM reserve. Every KB of code moved out of IRAM becomes buffer space.

## Implementation notes

Priorities and status live in **`TODO.md`**. Test tools are in `test/`, each with a README; add new ones there. Test results go into the matching doc or README, not into this file. CLAUDE.md is edited by the maintainer only, not in PRs.
