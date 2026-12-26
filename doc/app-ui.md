# App UI

[Deutsch](app-ui.de.md)

![Snapclient with the App UI on three phones](img/app-ui-hero.jpg)

A single page web UI for phones and desktops, in English and German, light and dark. It replaces the
settings pages when `CONFIG_SNAPCLIENT_APP_UI` is set (HTTP Server Setting in menuconfig). The
option is on for the Amped-ESP32-S3-Plus and off for all other boards. Boards with a
TAS5805M get an additional view for the [amplifier](#amplifier-louder-audio-brick). It can't be combined
with `CONFIG_HTTP_AUTH_ENABLE`.

The screens in the pictures show the real page with sample data.

## Quick start

1. Flash the firmware and connect the board to your Wi-Fi.
2. Open the board's IP address on a phone or PC.
3. **Network:** give the board a name and, if it isn't found by itself, enter the Snapserver.
   After a restart the page is also at `http://<name>.local/`.
4. **System:** set a password.
5. **Home:** play music for an hour and look at the dropouts.

## Home: signal, dropouts and buffer

![Home on a PC and a phone](img/app-ui-dropouts.jpg)

The chart shows the Wi-Fi signal of the last hour, one value per minute, with a dot where playback
dropped out. It is kept in RAM and starts empty after a restart.

- **Dropouts since start** counts interruptions of playback. A pause of the stream looks almost the
  same to the player, so an interruption counts only if it was shorter than 1 s, if audio arrived
  too late in the meantime, or if the connection to the server was lost. Restarts within 2 s are one
  dropout.
- **Traffic lights** rate two values:

  |              | good         | fair           | weak / low    |
  |--------------|--------------|----------------|---------------|
  | Wi-Fi signal | from -67 dBm | -68 to -75 dBm | below -75 dBm |
  | Buffer       | from 70 %    | 30 to 70 %     | below 30 %    |

  The buffer is rated against the buffer set on the server (`buffer` in `snapserver.conf`).

## Sound

![The Sound view with the frequency response](img/app-ui-sound.jpg)

The DSP modes neutral, bass and treble, bass boost and bi-amp (see [configuration.md](configuration.md)).
Changes are audible right away. The curve is simplified, it is not a measurement.

## Amplifier (Louder, Audio Brick)

The view Amp is there on boards with a TAS5805M or TAS5825M. Adjust it while music plays: without a
stream the chip has no clock and may not take over a value. The view has
been tried with sample data only, not with a real amplifier.

- **Status:** state of the chip and its faults, for example over temperature. The missing clock between
  two songs is not shown as a fault.
- **Output:** analog gain from 0 to -15.5 dB, and the channels (stereo, swapped, mono, left or right only).
- **Channel level:** -24 to +24 dB for each channel.
- **Equalizer:** 15 bands from 20 Hz to 16 kHz with +/-15 dB, the same for both channels or left and right
  separately. *Crossover* gives each channel a low-pass or high-pass from 60 to 150 Hz instead.
- **Expert:** speaker connection (BTL or PBTL), modulation, switching frequency and class D bandwidth.
  BTL or PBTL has to match the wiring of the speakers, otherwise the amplifier can be damaged.

The Sound view works in the ESP32, before the amplifier. If both change the bass, the effects add up.

## Password

![System and Network with password, update and SNMP](img/app-ui-monitor.jpg)

Off by default: anyone on the network can change the settings. Set a password of 8 to 64 characters
under System. It then protects everything except the empty page itself.

- The board stores a salted PBKDF2-SHA256 hash, not the password. The login is a session cookie that
  ends with a restart, a logout or a new password.
- The connection is plain HTTP. Someone who can read the network traffic sees the password, so use a
  separate one.
- Forgot it? Erase the flash over USB and flash the full image. This erases all settings.

## Power saving

The switch under Network is off by default. The radio and the CPU then stay awake, also while nothing
plays. Switched on, the board uses the Wi-Fi power save mode from menuconfig and light sleep while it
is idle.

## Automatic restart

- **System blocked:** the Amped-ESP32-S3-Plus defaults make the task watchdog restart the board after
  30 s (`CONFIG_ESP_TASK_WDT_PANIC`). A single task that only waits is not detected.
- **No network:** restart after 15 minutes without an IP address, if Wi-Fi credentials are stored.
  Each restart in vain doubles the time, up to 4 hours. There is no restart when only the server is
  away.
- **Regular restart:** off, weekly or monthly, under System. The time counts from the last start, and
  the board waits until nothing has played for 30 minutes.

System shows why the board started the last time.

## SNMP

A read-only SNMPv2c agent (`CONFIG_SNAPCLIENT_SNMP`) for monitoring systems. It is off until a
community is set under Network. SNMPv2c is not encrypted: don't use the password of the web UI.

It answers the system group of SNMPv2-MIB and, below `1.3.6.1.4.1.8072.9999.9999`:

| OID    | Value                                             |
|--------|---------------------------------------------------|
| `.1.0` | firmware version                                  |
| `.2.0` | connected to the server (1/0)                     |
| `.3.0` | playing (1/0)                                     |
| `.4.0` | buffered audio in ms                              |
| `.5.0` | dropouts since the start                          |
| `.6.0` | volume in %, -1 if not known yet                  |
| `.7.0` | muted (1/0)                                       |
| `.8.0` | Wi-Fi signal in dBm, measured once a minute       |
| `.9.0` | free internal RAM in bytes                        |
| `.10.0`| lowest free internal RAM since the start          |
| `.11.0`| free PSRAM in bytes                               |
| `.12.0`| reason of the last start (`esp_reset_reason_t`)   |

```
snmpwalk -v2c -c <community> <board> 1.3.6.1.4.1.8072.9999.9999
```

MIB file: [SNAPCLIENT-MIB.txt](SNAPCLIENT-MIB.txt). The project has no enterprise number, so the
values are in netSnmpPlaypen, which is meant for private use. Network traffic is not included.
[test/snmp](../test/snmp/README.md) checks the agent with the net-snmp tools.

## Scripts

Requests that change something need the header `X-Snapclient` (any value). Pages of other sites can't
send it, so they can't change the board. Firmware update without a password:

```
curl -H 'X-Snapclient: 1' --data-binary @build/snapclient.bin http://<board>/api/ota/upload
```

With a password, log in first. This reads it from the terminal, so it doesn't end up in the shell
history:

```
read -rs PW; printf %s "$PW" | curl -c cookies -H 'X-Snapclient: 1' --data-binary @- http://<board>/api/login
curl -b cookies -H 'X-Snapclient: 1' --data-binary @build/snapclient.bin http://<board>/api/ota/upload
```

`GET /api/live` returns the values of the Home view as JSON.

## Size

Amped-ESP32-S3-Plus, IDF 5.5.5, against `develop` at ce64d42 with the same options (stereo pair, TX power
control):

|                               | settings pages | App UI      | difference |
|-------------------------------|----------------|-------------|------------|
| firmware image                | 1305024 B      | 1148048 B   | -156976 B  |
| static internal RAM (DIRAM)   | 141283 B       | 141755 B    | +472 B     |

The page is stored gzip-compressed. SNMP and the automatic restart use no task of their own.

With a TAS5805M (Louder-ESP32-S3-Plus) the image is 141936 B smaller than with the settings pages and
takes 464 B more static RAM.
