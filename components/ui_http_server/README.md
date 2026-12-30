# ui_http_server

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

The web UI: its pages, the HTTP API behind them and OTA updates.

| File | |
|---|---|
| `html/` | the pages, compressed at build time and embedded in the firmware |
| `ui_http_server.c` | server, API for settings, DSP, DAC, EQ and stereo pair |
| `device_info.c` | facts for the Device Info page |
| `ota_handlers.c` | upload of a firmware |
| `ota_validate.c` | confirms a new firmware once network, DAC and web server work, else goes back to the old one |
| `board_name.c` | board name in the firmware, to warn before an update for another board |

## API

| Request | |
|---|---|
| `GET /capabilities?tab=general`, `status`, `device` or `dsp` | current values as JSON |
| `GET /get`, `POST /post`, `DELETE /delete` with `?param=` | read, set or clear one setting |
| `POST /restart` | restart the board |
| `POST /api/ota/upload`, `GET /api/ota/status` | OTA update |
| `/api/dac/settings`, `/api/dac/schema`, `/api/eq/settings`, `/api/eq/schema` | TAS5805M |
| `GET /api/pair`, `POST /api/pair`, `GET /api/pair/devices` | stereo pair |

Apps and scripts use this API: keep existing requests and JSON fields working.

The settings themselves are stored by [`settings_manager`](../settings_manager/README.md),
[`dsp_processor_settings`](../dsp_processor_settings/README.md) and
[`tas5805m_settings`](../tas5805m_settings/README.md).

## Options (menuconfig → Snapclient Configuration → HTTP Server Setting)

| Option | Default | |
|---|---|---|
| `CONFIG_SNAPCLIENT_ENABLE_WEB_UI` | on | |
| `CONFIG_SNAPCLIENT_WEB_UI_STATUS` | on with PSRAM | runtime status page |
| `CONFIG_WEB_PORT` | 80 | |
| `CONFIG_HTTP_AUTH_ENABLE` | off | login for all pages and requests, unencrypted; change the default password |
| `CONFIG_SNAPCLIENT_WEB_OTA` | on | firmware upload |

The number of open connections follows from `CONFIG_LWIP_MAX_SOCKETS` and what the stereo pair and
the UDP logger need.

## Test

Work on the pages without flashing: `tools/webui_dev.py BOARD`, then open `http://localhost:8000/`. It
serves `html/` from disk and passes all other requests to the board. Reload a page a few times quickly
on a board without PSRAM: it has few connections, and the pages repeat dropped requests.
