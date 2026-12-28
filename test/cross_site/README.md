# cross_site: does a board refuse changes from other websites?

Any website open in a browser of the network can send requests to a board. `cross_site.py` sends
such requests, with the `Origin` header of another website, to every address of the web server
that changes something, and expects a 403. It also checks that requests without `Origin` (scripts,
apps) and from the board's own page aren't refused.

```sh
python3 test/cross_site/cross_site.py HOST
```

`HOST` is the IP address or the `.local` name. Needs only Python 3 and a running board, with or
without a device password, also one built with `CONFIG_SNAPCLIENT_WEB_AUTH=n`. The exit code is
0 when everything was refused.

It changes nothing on a board without the check: the settings it sends don't exist, and the
firmware upload is empty. Two requests do something there, so they need an extra option:

- `--restart`: also tries `/restart`. A board without the check restarts.
- `--factory-reset`: also tries `/api/factory_reset`. **A board without the check erases all its
  settings and the Wi-Fi credentials.**

Addresses that aren't in the firmware (amplifier settings, stereo pair, login) are skipped. When
the web server gets a new address that changes something, add it to `REQUESTS`.

The same check without a board: `test/web_auth`.
