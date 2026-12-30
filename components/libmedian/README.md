# libmedian

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

Median of the last N values, a copy of
[accabog/MedianFilter](https://github.com/accabog/MedianFilter) (MIT, see `LICENSE`), changed to
64-bit values.

The caller provides the array for the N values, so there is no heap allocation.

The player ([`lightsnapcast`](../lightsnapcast/README.md)) uses it for:

- the short and the mini median of the playback error, on which the sync corrections are based;
- the time to the server, instead of [`timefilter`](../timefilter/README.md), if
  `CONFIG_SNAPCLIENT_USE_TIMEFILTER` is off (not the default).

It has no menuconfig options of its own.
