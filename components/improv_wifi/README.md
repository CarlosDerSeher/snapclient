# improv_wifi

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

Sets the Wi-Fi name and password over the USB/serial console with
[Improv Wi-Fi](https://www.improv-wifi.com/serial/), e.g. from a web flasher.

- `improv-sdk-cpp/`: the protocol, a submodule ([improv-wifi/sdk-cpp](https://github.com/improv-wifi/sdk-cpp)).
- `improv_serial.cpp`: receive buffer, serial frames, commands (network scan, connect, device info).
- `wifi_provisioning.c`: the UART or USB-Serial-JTAG port and the Wi-Fi side.

A new login is saved only after it connected.

Improv takes about 7 KB of RAM and keeps the chip out of light sleep, so
[`network_interface`](../network_interface/README.md) starts it at boot and ends it again: 10 s after
the board has an IP address, or 1 minute after the last command if a browser is talking to it. Without
an IP address it keeps running. While it runs it owns the console's RX pin; a board with MCLK on that
pin starts playing only after it has ended.

## Options

`CONFIG_ENABLE_WIFI_PROVISIONING` (menuconfig → Wifi Configuration, on by default). Off: the login
comes from `CONFIG_WIFI_SSID` / `CONFIG_WIFI_PASSWORD`, see
[configuration.md](../../doc/configuration.md).

## Test

Within a few seconds after a reset, connect with a browser that has Web Serial, e.g. at
[web.esphome.io](https://web.esphome.io/), and set the Wi-Fi. Also try a wrong password: the old login
must still work.
