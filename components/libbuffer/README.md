# libbuffer

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

Reads and writes integers and byte arrays in a buffer that the caller provides, with a check of its
length. `lightsnapcast/snapcast.c` uses it for the snapcast messages.

Every function returns 0, or 1 if the buffer is too short; check it for anything that comes from the
network. The values are little endian, as in the snapcast protocol. No heap, no menuconfig options.
