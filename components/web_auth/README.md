# web_auth: device password for the web UI

Changes over the web UI (settings, restart, DSP/EQ/DAC, stereo pair, OTA upload) need a
session opened with the device password. Reading pages and status needs no login.
`CONFIG_SNAPCLIENT_WEB_AUTH` (default on) turns it on. It replaces the old HTTP Basic Auth,
which sent the password in plain text with every request.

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
- **Failed logins** wait 1, 2, 4 … 64 s before the next try.

## First password

No password is set after flashing, and then nothing can be changed. Two ways to set one:

1. **With the setup code**: without a password, the board makes a random code at every start
   and prints it on its serial console (USB, 115200 baud):

   ```
   No device password yet. Set one in the web UI, setup code: 7KQ2M-XW9RD
   ```

   The web UI asks for the code and a new password when it opens; `tools/web_auth.py claim HOST`
   and apps can do the same. The code works in the first
   `CONFIG_SNAPCLIENT_WEB_AUTH_CLAIM_MINUTES` (default 10) after power-on, for one password.
   To set it later, restart the board first. A wrong code makes the next try wait like a wrong
   password, and the board prints the code again. Requests from pages of other sites are
   refused (Host is an IP address or `.local` name and the Origin matches).

   The code is what the two sides trust: only someone with access to the serial port can set
   the password, and the client sees that it talks to the board that printed the code. It is
   printed with `printf()`, not in the log, because the UDP logger sends the log over the
   network. What this doesn't cover is in *Limits*.

   **With Improv** (Wi-Fi setup over USB in the browser) nobody has to type the code: the link
   to the board that Improv shows at the end is `http://IP:PORT/#setup=CODE`, and the page fills
   it in. A browser doesn't send the part after `#` over the network, and the page takes it out
   of the address. The link goes over the same serial line as the code itself. It has no code when
   a password is set, after the 10 minutes, or with a fixed code (below).

   **Without access to the serial console** (e.g. an update over the air), build the firmware
   with a code of your own: `CONFIG_SNAPCLIENT_WEB_AUTH_SETUP_CODE`, 8 to 32 letters and digits.
   It is the same at every start and isn't printed; the 10 minutes stay. Choose one nobody can
   guess: whoever knows it can set the first password of a board that has none. It is weaker than
   the random code, because it can be read from the firmware image, and an update over the web
   sends the image unencrypted. So never use it in firmware that you publish or sell.
2. **At the factory** (products): `tools/web_auth.py provision -n COUNT` writes a random
   password per device (`labels.csv`, for the label) and an NVS CSV with its salt and
   verifier in the namespace `factory`, which a factory reset never erases. Build an NVS image of the `nvs` partition's size and flash it at its offset
   (both from the partition table, e.g. 80 KB):

   ```sh
   python -m esp_idf_nvs_partition_gen generate device0001_nvs.csv nvs.bin 0x14000
   esptool.py write_flash <nvs offset> nvs.bin
   ```

   Such a board has a password from its first start: it prints no setup code and accepts no
   setup login. Products depend on this step. A product without a reachable serial port and
   without it can't be set up at all. It must be a different password per device, `labels.csv`
   has to stay secret, and someone who can read the flash gets the verifier: with it they can
   pretend to be that board and test guesses offline (hopeless against the random 16
   characters). Flash encryption and secure boot would close that; this component doesn't set
   them up.

   The board never had a default password. The image replaces the whole partition. A
   password the user sets later is stored separately (namespace `webauth`) and is used
   instead of the factory one until a factory reset.

   For your own devices, `provision --shared -n COUNT` asks once for a password
   (or takes `$SNAPCLIENT_WEB_PASSWORD`, never a command-line argument) and writes it to
   every CSV, each with its own random salt. Unlike `claim`, it survives a factory reset.
   Never use it for products: one password on all devices is a universal default
   password, which ETSI EN 303 645 and EN 18031 forbid.

## Factory reset

Erases every NVS namespace except `factory`: Wi-Fi credentials, all settings and the user's
device password; then restarts. The board is then like a new one: Wi-Fi setup over Improv,
and the factory password or, without one, a setup code for the first password.

- **Web UI** (General Settings → Factory reset): needs the login.
- **Button** (`CONFIG_SNAPCLIENT_FACTORY_RESET_BUTTON`, off by default): hold the button on
  `CONFIG_SNAPCLIENT_FACTORY_RESET_GPIO` for `CONFIG_SNAPCLIENT_FACTORY_RESET_HOLD_S`
  (default 10) seconds. This is the way back for a forgotten password and needs someone at
  the board. A level interrupt, also enabled as light-sleep wakeup, catches the
  press; only while the button is held is it checked every 250 ms.
- **USB**: without a button, a forgotten password can only be reset by erasing NVS
  (`esptool.py erase_region 0x9000 0x14000` for the default partition table, or a full
  erase). That also erases the factory password.

## Protocol

All hex is lowercase. Byte strings of numbers are minimal big-endian (no leading zeros), as
`esp_srp` writes them; `PAD(x)` pads to 384 bytes.

| Request | Body | Answer |
|---|---|---|
| `GET /api/auth` | – | `{password_set, claim_open, claim_left_s, user}` |
| `POST /api/auth/claim` | signed by a setup session, `{salt, verifier}` | `{}`; 409 when set, 403 when the window is closed |
| `POST /api/auth/start` | `{user: "admin" or "setup", A}` | `{login, salt, B}`; 429 + `Retry-After` while blocked |
| `POST /api/auth/verify` | `{login, M}` | `{sid, M2}`; 401 wrong password; 409 when the login was replaced |
| `POST /api/auth/password` | signed, `{salt, verifier}` | `{}`; closes all other sessions |
| `POST /api/auth/check` | signed, empty | `{}`; does nothing else, tells whether the session is still open |
| `POST /api/auth/logout` | signed | `{}` |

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
| `wrong_password` | 401 | verify only; for the user `setup`: wrong setup code |
| `wait` | 429 | too many wrong passwords, `Retry-After` has the seconds |
| `login_replaced` | 409 | see above; also when a login wasn't finished within 30 s |
| `no_password` | 403 | no password set yet, only the user `setup` can log in |
| `password_set` | 409 | claim and setup login: there is one already |
| `claim_closed` | 403 | claim and setup login: the window after power-on is over |
| `cross_site` | 403 | claim and setup login: Host or Origin isn't the board |
| `bad_request` | 400, 413, 414 | malformed or too large |

SRP (I = `admin` or `setup`, p = password or setup code, H = SHA-512, N, g = 5 from RFC 5054 3072):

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

1. Log in with start and verify as user `setup`. The password is the setup code: remove
   dashes and spaces, make it upper case. The random one has 10 characters (digits 2-9, letters
   without I and O), a fixed one from the build 8 to 32 (A-Z, 0-9), so don't check more than that. Ask the user for it and check M2: only the real board can answer with the right one,
   so go on only then. The board accepts this login under the same conditions as a claim.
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

Notes for apps: `GET /api/auth` answers 404 on firmware without the login (older, or
`CONFIG_SNAPCLIENT_WEB_AUTH` off). Remember which boards have it and don't fall back to plain
requests on such a board, otherwise someone in the network can fake the 404 and read a Wi-Fi
password that is being set.

Clients: `components/ui_http_server/html/auth.js` (browser; SHA-2, HKDF and AES-GCM from the
vendored noble libraries, `crypto.subtle` isn't available on http pages) and
`tools/web_auth.py` (Python, also used by `test/netsim/client.py`: password in
`$SNAPCLIENT_WEB_PASSWORD`). Test: `test/web_auth/`.

## RAM

Static: 0.4 KB (4 sessions); salt and verifier are read from NVS for each login. Measured on an ESP32 without PSRAM (ADAU1961,
Ethernet) while playing FLAC 44.1 kHz with a 750 ms buffer:

- A login start (3072-bit exponentiations in the httpd task, priority 5) takes ~185 ms and
  lowers free internal RAM by ~7 KB for that time (40.8 KB → ~34 KB). The playback queue
  stayed at its usual minimum (25 of 28 chunks), no resyncs, over 16 logins.
- The httpd task's stack peak stays below 3 KB (6 KB stack).
- A whole login takes ~230 ms from the PC.

Flash: +35 KB image (16 KB the gzipped noble bundle, only what the login uses, the rest SRP/bignum
code, auth.js and the handlers).

## Limits

- A session belongs to one client: two clients with the same one would use the same sequence
  numbers, so the same AES-GCM nonces. The web UI keeps it in the open page (`authHolder` in
  `auth.js`) and in `sessionStorage` only between two pages, so a duplicated tab gets none.
- A factory reset marks the data in NVS as erased, it can be read from the flash until its
  page is reused. Erase the flash over USB before
  giving a board away (this also removes a factory password).
- The web pages themselves come over plain HTTP: someone who can change traffic on the
  network can serve a page that steals the password when it is typed. An app avoids this: it
  brings its own login page, never sends the password, and every change (the firmware image
  included) is signed. It must check M2, so that it doesn't log in to a fake board.
- The same goes for the first password: a changed page can steal the setup code together with
  the new password. So in the browser the code keeps strangers from setting the password, but
  doesn't protect against someone who changes the traffic while the owner types it. An app or
  `tools/web_auth.py claim` does protect against that.
- The Improv link carries the setup code, so whoever sees it within the 10 minutes can set the
  first password: the page that does the Wi-Fi setup (it gets the Wi-Fi password too), and
  someone who changes the traffic, already when the link is opened. A link with a made-up code
  only fills in a wrong code; the board refuses it.
- Whoever reads the serial console can set the first password. That includes everything the
  console is connected to, e.g. a serial-to-network bridge.
- Random numbers (setup code, session IDs, SRP): the ESP32's generator is only a true one while
  Wi-Fi is on or after the entropy the bootloader collected. A board that uses only Ethernet
  relies on the latter.
- Answers of the board aren't signed: an active attacker can fake what a client reads.
- Reads are not protected; nothing secret is readable (Wi-Fi password, verifier).
- The stereo pair's follower commands between boards are not covered yet.
