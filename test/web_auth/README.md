# web_auth: device password tests

Runs `components/web_auth/web_auth.c` on the PC, with ESP-IDF's own SRP code and mbedTLS, and
logs in with the client in `tools/web_auth.py`. No board needed.

- `test_web_auth.py`: builds the board program and runs the tests.
  - First password: right, wrong and no setup code, a claim without a setup session, the closed
    window, other host names, a new code at every start that isn't in the log, a restart, a
    factory password, a fake board that doesn't know the code, and a fixed code from the
    build (`CONFIG_SNAPCLIENT_WEB_AUTH_SETUP_CODE`), also one that isn't valid.
  - Sessions: logout closes only its own session, a password change keeps the own one and closes
    the others, refused or malformed requests close none.
- `host_board.c`: `web_auth.c` as a small HTTP server, NVS blobs as files, a clock that can be
  moved forward.
- `stubs/`: the few ESP-IDF headers it needs.

```sh
pip install cryptography
IDF_PATH=/path/to/esp-idf python3 test/web_auth/test_web_auth.py -v
```

Needs gcc. It builds with the address and undefined behaviour sanitizers.

Not covered: the web pages, the board's hardware SHA/AES/bignum, heap and stack use.
