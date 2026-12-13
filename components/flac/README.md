# libFLAC

`flac/` is the upstream libFLAC repository as a submodule, at tag **1.5.0**, unmodified.
`CMakeLists.txt` compiles the decoder from it. It applies the patches in `patches/` (made with
`git format-patch`, each with its reason in the header) to copies in the build directory
(`build/esp-idf/flac/patched/`) with `git apply`, which stops the build when a patch doesn't
apply, so a libFLAC update can't drop one silently. To change one: apply them to a checkout of
the tag, commit, and `git format-patch --zero-commit --no-signature 1.5.0`.

| Patch | File | Why |
|---|---|---|
| `0001` Input buffer 8 KB → 1 KB | `bitreader.c` | The bitreader only holds a few hundred bits at a time and is refilled through the read callback. 7 KB less heap. |
| `0002` At most 2 channels (`FLAC__MAX_CHANNELS` 8 → 2) | `FLAC/format.h`, `stream_decoder.c` | The player takes 16-bit stereo only (`main.c` stops playback for anything else). Every `FLAC__Frame` holds `FLAC__MAX_CHANNELS` subframes: 3504 → 912 B, and the decoder keeps two of them. A frame header with more channels is unparseable (the decoder resyncs) before anything is indexed by its channel count. |
| `0003` No silence for missing frames | `stream_decoder.c` | New in 1.4.0: on a gap in sample numbers `read_frame_()` writes up to 50 frames of silence. It keeps a `FLAC__Frame` (3.5 KB) on the stack of the `http` task, `calloc()`s buffers in the audio path and plays silence the player didn't schedule. snapclient flushes the decoder when it drops chunks instead. |

All FLAC headers are copied to `build/esp-idf/flac/patched/include/FLAC/`, the only include
directory with FLAC headers. `flac/include` is on no include path; the `share/*.h` that libFLAC
needs from it are copied to the private `build/esp-idf/flac/patched/private/share/`. So libFLAC
and the code using it, like `main.c`, always see the patched `FLAC__MAX_CHANNELS` and the same
`FLAC__Frame` layout.

`metadata_iterators.c` is not built (it calls `lstat()`, which newlib lacks; the metadata
level 1/2 API is not used). `config.h` is the hand-written libFLAC configuration for the ESP32.

## Measured (ESP32 without PSRAM, FLAC 44.1 kHz, 750 ms buffer)

Compared with 1.3.3 (the version before): static RAM and IRAM unchanged, flash +5 KB, free heap
during playback +3.4 KB, `http` stack peak unchanged. Stock 1.5.0 instead needed about 2 KB more
heap and 2.3 KB more stack than 1.3.3. With Opus off (`http` stack 4 KB) the result is the same:
+3.2 KB free heap, 1496 B of the `http` stack left with both versions, no resyncs.

The patched decoder was also tested on a PC with AddressSanitizer: 1 and 2 channels decode as
before, 3 and 8 channel frames are rejected, a stream with a missing frame gets no silence, and
80,000 decodes of randomly corrupted streams ran without a memory error.
