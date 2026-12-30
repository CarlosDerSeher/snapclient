# opus

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

The Opus decoder. `opus/` is the upstream repository [xiph/opus](https://github.com/xiph/opus) as an
unmodified submodule; `CMakeLists.txt` and `config.h` build it for the ESP32.

- `config.h` selects the fixed-point code (`FIXED_POINT`).
- Compiled with `-O2` although the rest of the firmware uses `-Os`.
- The sources in `silk/fixed` and `silk/float` are not built (the two globs in `CMakeLists.txt` have
  a typo, `slik`). They belong to the encoder, which the client doesn't use.

The decoder keeps large arrays on the stack: with it the http task needs 13 KB of stack instead of
4 KB. Boards without PSRAM that don't play Opus should leave it out.

## Option

`CONFIG_SNAPCLIENT_DISABLE_OPUS` (menuconfig → Snapclient Configuration, off by default). The
firmware is then about 90 KB smaller and rejects Opus streams with an error in the log.

## Test

Play an Opus stream of a test server (`test/netsim/testserver.sh` has one, see
[`test/netsim`](../../test/netsim/README.md)). After an update of the submodule also check the stack of
the `http` task with `CONFIG_SNAPCLIENT_HEAP_DIAG`.
