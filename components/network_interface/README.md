# network_interface

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

Wi-Fi and Ethernet, the change between them, mDNS and the clock (SNTP).

| File | |
|---|---|
| `network_interface.c` | starts the interfaces, tells them about playback, one MAC for both |
| `wifi_interface.c` | station, saved and compiled login, power save, start and end of Improv |
| `eth_interface.c` | internal EMAC or SPI Ethernet, DHCP or static IP, takeover from Wi-Fi |
| `network_mdns.c` | announces the web UI, logs the results of a server lookup |
| `network_sntp.c` | date and time for the web UI; audio sync doesn't use it |

Call `network_events_init()` before `network_if_init()`. The connection to the snapserver itself is
in `main/connection_handler.c`.

## Behavior worth knowing

- **Ethernet wins.** When it gets an IP address it takes over from Wi-Fi, with the same MAC, so the
  board keeps its address. This is put off while audio plays, until 2 s after it stopped. Without
  Ethernet, Wi-Fi comes back.
- **Power save** is off while playing (`CONFIG_WIFI_DYNAMIC_POWER_SAVE`) and reduced while looking for
  the server, because the answers can be multicast.
- **Wi-Fi login:** without Improv, the saved login is tried first, then the compiled one. A login is
  saved only once it works.
- **IPv6** is used for the snapserver only with `CONFIG_SNAPCLIENT_CONNECT_IPV6` (Snapclient
  Configuration). Then Wi-Fi gets a link-local address too, and both interfaces a global or unique
  local one if a router announces a prefix. With the stereo pair built in, IPv4 is tried first.
- **Ethernet without an address:** if a cable is plugged in but no DHCP server answers, the client
  waits 10 s and then connects over Wi-Fi.

## Options

- *Snapclient Ethernet Configuration*: `CONFIG_SNAPCLIENT_USE_INTERNAL_ETHERNET` or
  `CONFIG_SNAPCLIENT_USE_SPI_ETHERNET`, with the PHY or module and its pins.
- *Wifi Configuration*: Improv ([`improv_wifi`](../improv_wifi/README.md)) or a compiled login,
  retries, power save, TX power.
- *Network time (SNTP)*: `CONFIG_SNAPCLIENT_SNTP_ENABLE`, server, port, server from DHCP.

IP settings of Ethernet and the TX power are stored by
[`settings_manager`](../settings_manager/README.md) and set in the web UI.

## Test

[`test/ethstress`](../../test/ethstress/README.md) runs the change between Ethernet and Wi-Fi, also
under load. Its link test needs `CONFIG_SNAPCLIENT_ETH_LINK_TEST`.
[`test/netsim`](../../test/netsim/README.md) simulates bad Wi-Fi. Measurements are in
[network.md](../../doc/network.md).
