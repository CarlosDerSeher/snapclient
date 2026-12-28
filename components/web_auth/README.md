# web_auth: device password for the web UI

The device password is optional. While none is set, anyone on the network can change settings,
only changes from other websites are refused. Once one is set, changes over the web UI
(settings, restart, DSP/EQ/DAC, stereo pair, OTA upload) need a session opened with it. Reading
pages and status never needs a login. `CONFIG_SNAPCLIENT_WEB_AUTH` (default on) builds it in. It
replaces the old HTTP Basic Auth, which sent the password in plain text with every request.

The web UI runs over plain HTTP: HTTPS costs ~26 KB of internal RAM per connection, which
boards without PSRAM don't have while playing. So the password is never sent:

- **Login: SRP6a** (RFC 5054 3072-bit group, SHA-512), done by ESP-IDF's `esp_srp`
  (protocomm). The board stores only a salt and a verifier (NVS namespace `webauth`). Someone
  who listens on the network, or reads the flash, can't log in and can't test passwords
  offline without the verifier.
- **Requests: AES-256-GCM**, with a key from the SRP session key. A request that changes
  something carries `X-Auth: <sid>.<seq>.<tag>`. The body is encrypted. The URI is only signed:
  the values of `POST /post?param=...&value=...` can be read on the network, but not changed. So
  put anything secret into a body.
- **No replays**: each request has a new sequence number; the board accepts each once
  (64-wide window).
- **Failed logins** wait 1, 2, 4, then 8 s before the next try.

## Without a password

This is the state after flashing, and after an update from a version without the password.
Settings, OTA, scripts and apps work with plain requests, without `X-Auth`. The web UI shows a
note that no password is set.

**Changes from other websites are refused** (`cross_site`), also with a password and with
`CONFIG_SNAPCLIENT_WEB_AUTH` off. Otherwise any page open in a browser of the network could
change settings or erase them. Browsers send the address of the page in the `Origin` header: it
must be the board's own address (`Host`), and that one an IP address, a name without a dot or
one ending in `.local`, `.lan`, `.home`, `.home.arpa`, `.internal`, `.localdomain` or
`.fritz.box`. Other names could belong to a website on the internet that points to the board
(DNS rebinding). So a web page of your own that changes settings directly doesn't work, a script
or an app does, because it sends no `Origin`. Signed requests (see below) aren't checked for
this: only a client that knows the password can send them. `test/cross_site` checks a running board.

## Setting, changing and removing the password

- **Set**: General Settings in the web UI, or `tools/web_auth.py claim HOST`. Any time, nobody
  has to be at the board.
- **Change or remove**: the same place, needs the login. `tools/web_auth.py remove HOST` too.
- **Forgotten**: see the next section.

## Forgotten password

Three ways, all need someone at the board. The first two erase only the password the user set:
Wi-Fi and all other settings stay, a password from the factory works again, and the web UI says
that the password was erased. `GET /api/auth` tells which of them the firmware has.

- **Button** (`CONFIG_SNAPCLIENT_WEB_AUTH_RESET_BUTTON`): hold it for 10 seconds while the board is
  running. When you let go, the board restarts without the password. Pressing it during power-on
  doesn't work: with BOOT the ESP32 then goes into flash mode. The option is on for the boards
  with a button on a free pin:

  | Board | Button |
  |---|---|
  | ESP32-LyraT 4.2 and 4.3 | REC (GPIO36) |
  | Olimex ESP32-POE | BUT1 (GPIO34) |
  | Sonocotta Loud-ESP32-Plus, Loud-ESP32-S3-Plus | BOOT (GPIO0) |
  | MAX98357A on an ESP32-S2 | BOOT (GPIO0) |

  None of them has been tried on the board yet. On most others GPIO0 is the I2S MCLK or the
  Ethernet clock. For your own board set `CONFIG_SNAPCLIENT_WEB_AUTH_RESET_GPIO` to a pin nothing
  else uses. A level interrupt, also enabled as light-sleep wakeup, catches the press; only while
  the button is held is it checked every 250 ms.
- **Power** (`CONFIG_SNAPCLIENT_WEB_AUTH_POWER_RESET`, off by default), for boards without a button
  that can be reached: switch the power off and on 5 times. Leave it on for less than 10 seconds
  each time (about 3 is good), the 5th time it can stay on. Leave the option off when others can
  switch the board's power, e.g. with a smart plug.

  Only power-ons count, not restarts and crashes, so nobody in the network can do it. On most
  boards the reset button counts too, and so does the reset over USB when you flash or open the
  serial monitor. When the board has run for 10 seconds, the count starts again. It is kept in
  NVS, and only while a password is set. After an update, wait a minute first: a
  new firmware that loses its power before it is confirmed goes back to the previous one.
- **USB**: erase the flash, see [Factory reset](#factory-reset). This erases all settings.

If the board can't read the saved password (no memory, invalid data), it refuses every change
instead of being open. The ways above help then, too. One case it can't notice: NVS
deletes an entry whose checksum is wrong (flash damage), so the board is open as if no password
had been set.

## Password from the factory

For boards that are sold: a password that was written to the board before protects it from the
first start. It is only used if there is one.

`tools/web_auth.py provision -n COUNT` writes a random
password per device (`labels.csv`, for the label) and an NVS CSV with its salt and
verifier in the namespace `factory`, which a factory reset never erases. Build an NVS image
of the `nvs` partition's size and flash it at its offset (both from the partition table,
e.g. 80 KB):

```sh
python -m esp_idf_nvs_partition_gen generate device0001_nvs.csv nvs.bin 0x14000
esptool.py write_flash <nvs offset> nvs.bin
```

A board that was left out is open. The password must be a
different one per device, and `labels.csv` has to stay secret. Someone who can read the flash
gets the verifier: with it they can pretend to be that board and test guesses offline
(hopeless against the random 16 characters). Flash encryption and secure boot would close
that; this component doesn't set them up.

The image replaces the whole partition, so all saved settings.

For your own devices, `provision --shared -n COUNT` asks once for a password
(or takes `$SNAPCLIENT_WEB_PASSWORD`, never a command-line argument) and writes it to
every CSV, each with its own random salt. Never use it for products: one password on all
devices is a universal default password, which ETSI EN 303 645 and EN 18031 forbid.

A password the user sets is stored separately (namespace `webauth`) and is used instead. When it
is removed, erased at the board or by a factory reset, the one from the factory works again.
The one from the factory can't be removed over the web.

The firmware erases the whole NVS, this password included, when its format is unknown or it has
no free page left.

## Factory reset

Erases every NVS namespace except `factory`: Wi-Fi credentials, all settings and the user's
device password; then restarts. The board is then like a new one: Wi-Fi setup over Improv,
and no password, or the one from the factory.

- **Web UI** (General Settings → Factory reset): needs the login.
- **USB**: erase NVS (`esptool.py erase_region 0x9000 0x14000` for the default partition table, or a full
  erase). That also erases the factory password.

## Protocol

All hex is lowercase. Byte strings of numbers are minimal big-endian (no leading zeros), as
`esp_srp` writes them; `PAD(x)` pads to 384 bytes.

| Request | Body | Answer |
|---|---|---|
| `GET /api/auth` | – | `{password_set, removable, was_reset, reset_button_s, reset_power, user}` |
| `POST /api/auth/claim` | signed by a setup session, `{salt, verifier}` | `{}`; 409 when set |
| `POST /api/auth/start` | `{user: "admin" or "setup", A}` | `{login, salt, B}`; 429 + `Retry-After` while blocked |
| `POST /api/auth/verify` | `{login, M}` | `{sid, M2}`; 401 wrong password; 409 when the login was replaced |
| `POST /api/auth/password` | signed, `{salt, verifier}` | `{}`; closes all other sessions |
| `POST /api/auth/remove` | signed, empty | `{}`; closes all sessions; 409 `factory_password` |
| `POST /api/auth/check` | signed, empty | `{}`; does nothing else, tells whether the session is still open |
| `POST /api/auth/logout` | signed | `{}` |

`removable`: the password was set by the user, not at the factory. `was_reset`: it was erased at
the board, and no new one is set. `reset_button_s`, `reset_power`: what helps with a forgotten
password, holding the button for so many seconds (0: no button) or switching the power 5 times.

Only one login can be open. `login` is an ID (hex) that says which start a verify belongs to:
when another client started a login in between, verify answers 409 `login_replaced`. That is no
wrong password and doesn't count as one; wait a random moment below a second and start again.

### Errors

A refused request has the reason in the header `X-Auth-Error`. The text in the body is for
people and may change.

| `X-Auth-Error` | Status | Meaning |
|---|---|---|
| `login_required` | 401 | no `X-Auth` header |
| `session_expired` | 401 | log in again (idle too long, restart, logout, password changed, too many logins) |
| `replayed` | 401 | the sequence number was used before |
| `bad_auth` | 401 | malformed `X-Auth` or wrong tag |
| `wrong_password` | 401 | verify only |
| `wait` | 429 | too many wrong passwords, `Retry-After` has the seconds |
| `login_replaced` | 409 | see above; also when a login wasn't finished within 30 s |
| `no_password` | 403 | no password is set: send changes without `X-Auth`, only the user `setup` can log in |
| `password_set` | 409 | claim and setup login: there is one already |
| `factory_password` | 409 | remove: the one from the factory stays |
| `cross_site` | 403 | the request is from another website and isn't signed |
| `bad_request` | 400, 413, 414 | malformed or too large |

SRP (I = `admin` or `setup`, p = password, H = SHA-512, N, g = 5 from RFC 5054 3072):

```
x  = H(salt | H(I ":" p))          v = g^x mod N        (salt: 16 random bytes)
k  = H(N | PAD(g))                 u = H(PAD(A) | PAD(B))
client: a random, A = g^a          S = (B - k·g^x)^(a + u·x)
board:  b random, B = k·v + g^b    S = (A·v^u)^b
K  = H(S)
M  = H((H(N) xor H(PAD(g))) | H(I) | salt | A | B | K)
M2 = H(A | M | K)
```

The client checks `B mod N != 0`, `u != 0` and M2; the board refuses `A mod N == 0`. Note
`H(PAD(g))` in M: that is how `esp_srp` computes it.

### Setting the first password

1. Log in with start and verify as user `setup` with the password `SETUP`. Both are public and
   protect nothing by themselves. They are there so that nobody who listens on the network can
   read the new salt and verifier and test passwords offline.
2. `POST /api/auth/claim` as a signed request (mode `B`) in that session. It can do nothing
   else, and all setup sessions end with the claim.
3. Log in as `admin` with the new password.

### Signed requests

Session key: `key = HKDF-SHA256(ikm = K, salt = sid, info = "snapclient web auth v1", 32 B)`.

Signed request: `X-Auth: <sid hex>.<seq decimal>.<tag hex>`, seq starts at 1 and grows by one
per request (the board accepts each seq once, out of order within 64). In mode `H` a fourth
part follows: `.<SHA-256 of the body, hex>`.

```
nonce = 00 00 00 00 | seq (8 B big-endian)
aad   = "snapclient-auth-v1\n" METHOD "\n" URI "\n" MODE "\n" LENGTH          mode H: + "\n" SHA256
```

URI is the path with the query, as sent. MODE `B`: the body is the AES-GCM ciphertext of the
plain body, tag in the header, LENGTH is its length. MODE `H` (only the OTA upload, too large
to buffer): the body is sent as is, LENGTH is the body length and SHA256 its hash, as in the
header. The board compares the hash before it uses the image, so nobody can swap it on the way.
Send `POST /api/auth/check` before an upload: the board refuses an upload without reading the
image, and the client may then see only a lost connection instead of `session_expired`.

Notes for apps: ask `GET /api/auth` first. 404 (older firmware, or `CONFIG_SNAPCLIENT_WEB_AUTH`
off) or `password_set: false` mean plain requests. A password can be set or removed at any time:
on `login_required`, `session_expired` or `no_password` ask again. Someone in the network can
fake this answer. So remember which boards had a password, and ask the user before you send
plain requests to one of them.

Clients: `components/ui_http_server/html/auth.js` (browser; SHA-2, HKDF and AES-GCM from the
vendored noble libraries, `crypto.subtle` isn't available on http pages) and
`tools/web_auth.py` (Python, also used by `test/netsim/client.py`: password in
`$SNAPCLIENT_WEB_PASSWORD`). Test: `test/web_auth/`.

## RAM

Static: 0.4 KB (4 sessions); salt and verifier are read from NVS for each login. Measured on
an ESP32 without PSRAM (ADAU1961, Ethernet) while playing FLAC 44.1 kHz with a 750 ms buffer:

- A login start (3072-bit exponentiations in the httpd task, priority 5) takes ~185 ms and
  lowers free internal RAM by ~7 KB for that time (40.8 KB → ~34 KB). The playback queue
  stayed at its usual minimum (25 of 28 chunks), no resyncs, over 16 logins.
- The httpd task's stack peak stays below 3 KB (6 KB stack).
- A whole login takes ~230 ms from the PC.

Flash: +27 KB image (16 KB the gzipped noble bundle, only what the login uses, the rest SRP/bignum
code, auth.js and the handlers).

## Limits

- A session belongs to one client: two clients with the same one would use the same sequence
  numbers, so the same AES-GCM nonces. The web UI keeps it in the open page (`authHolder` in
  `auth.js`) and in `sessionStorage` only between two pages, so a duplicated tab gets none.
- A factory reset marks the data in NVS as erased, it can be read from the flash until its
  page is reused. Erase the flash over USB before giving a board away (this also removes a
  factory password).
- The web pages themselves come over plain HTTP: someone who can change traffic on the
  network can serve a page that steals the password when it is typed. An app avoids this: it
  brings its own login page, never sends the password, and every change (the firmware image
  included) is signed. It must check M2, so that it doesn't log in to a fake board.
- While no password is set, anyone on the network can set one and lock the owner out. The owner
  can erase it (see Forgotten password), and should look at the settings and the firmware then: the
  stranger could change these too.
- Someone who can change the traffic while the first password is set gets its salt and verifier,
  or sets another one.
- The waiting time after wrong passwords is the same for everyone, so somebody on the network can
  delay the owner's login by up to 8 s, again and again. Open sessions go on.
- Whoever can press the button, or switch the board's power with that option on, can erase the
  password.
- Random numbers (session IDs, SRP): the ESP32's generator is only a true one while
  Wi-Fi is on or after the entropy the bootloader collected. A board that uses only Ethernet
  relies on the latter.
- Answers of the board aren't signed: an active attacker can fake what a client reads.
- Reads are not protected; nothing secret is readable (Wi-Fi password, verifier).
- The stereo pair's follower commands between boards are not covered yet.
