# settings_manager

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

General settings in NVS (namespace `snapclient`), used by the web UI and by the components that read
them.

| Setting | NVS key |
|---|---|
| Name of the client | `hostname` |
| Find the server with mDNS | `mdns` |
| Server address and port | `server_host`, `server_port` |
| Ethernet: off, DHCP or static, and the static addresses | `eth_mode`, `eth_ip`, `eth_netmask`, `eth_gw`, `eth_dns` |
| Leader of the stereo pair | `pair_leader` |
| UDP logger on or off | `udp_log` |
| Wi-Fi TX power (`CONFIG_SNAPCLIENT_WIFI_TX_POWER_CONTROL`) | `wifi_tx_pwr` |

- Call `settings_manager_init()` first. The functions can be used from any task.
- A getter returns `ESP_OK` and a default if nothing is saved, mostly the value from menuconfig.
  `ESP_ERR_TIMEOUT` means that NVS was busy: use the default or try again.
- Don't rename a key or change its type: boards keep their settings over OTA updates.

Not stored here: DSP ([`dsp_processor_settings`](../dsp_processor_settings/README.md)), TAS5805M
([`tas5805m_settings`](../tas5805m_settings/README.md)) and the Wi-Fi login (Wi-Fi driver).

It has no menuconfig options of its own. To test: change a setting on the web UI's General page,
restart the board and check it.
