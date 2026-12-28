# web_auth: device password tests

Runs `components/web_auth/web_auth.c` on the PC, with ESP-IDF's own SRP code and mbedTLS, and
logs in with the client in `tools/web_auth.py`. No board needed.

- `test_web_auth.py`: builds the board program and runs the tests.
  - Without a password: changes work, but not from other websites, also with the login left out
    of the build; setting the first password. A body that isn't needed is ignored.
  - Removing the password; the client notices when one is set or removed.
  - With a password, too, changes from other websites are refused; `test/cross_site` against the
    simulated board and one without the check.
  - Erasing it with the button (without the pin itself).
  - Erasing it with 5 short power-ons, only with the build option; a long one, restarts and crashes; errors while counting.
  - A password that can't be read keeps the board closed.
  - Password from the factory; a fake board.
  - Sessions: logout closes only its own session, a password change keeps the own one and closes
    the others, refused or malformed requests close none. Waiting time after wrong passwords.
- `host_board.c`: `web_auth.c` as a small HTTP server, NVS blobs as files, a clock that can be
  moved forward, power-on or restart as the reset reason.
- `stubs/`: the few ESP-IDF headers it needs.

```sh
pip install cryptography
IDF_PATH=/path/to/esp-idf python3 test/web_auth/test_web_auth.py -v
```

Needs gcc. It builds with the address and undefined behaviour sanitizers.

Not covered: the web pages, the button's pin and timer, the board's hardware SHA/AES/bignum, heap and stack use.
