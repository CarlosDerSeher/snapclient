# Vendored JavaScript

Unmodified files from npm, used by `html/auth.js` for the device password login
(`components/web_auth/README.md`). Pages served over plain HTTP have no `crypto.subtle`, so
SHA-2, HKDF and AES-GCM come from these audited, dependency-free libraries.

| Package | Version | npm integrity | Licence |
|---|---|---|---|
| @noble/hashes | 2.5.0 | sha512-SJV8dKyHXdSX3YveupF9LGoP5fzCZVsB0uC9m30zc0b3/K6yElQq4VKAaCnw06yr2/sznoE7FrBBFRVtiUi7nA== | MIT (`noble-hashes/LICENSE`) |
| @noble/ciphers | 2.5.0 | sha512-8GB6VZwFrAex77/Mu3UBHhoTKxod8lc0yXxoGyhhyp9uXDLBVE4LoIQCJyOcQInmU7s7GcT0jqa3Vm7aTu7Xww== | MIT (`noble-ciphers/LICENSE`) |

Only the files needed are kept (from the packages' ESM build): `_u64.js utils.js _md.js
sha2.js hmac.js hkdf.js` and `utils.js _polyval.js aes.js`.

`bundle_noble.py OUT.js.gz` turns them into one script (`window.noble = {sha256, sha512,
hkdf, gcm}`) at build time; the firmware serves it gzipped at `/noble.js`. The files are not
changed: the bundler only rewrites the `import`/`export` lines and leaves out the comments and
the functions that these four don't use, such as the other AES modes (70 KB → 16 KB gzipped).

## Update

```sh
npm pack @noble/hashes@VERSION @noble/ciphers@VERSION
# check the integrity printed by npm against the registry, unpack, copy the files above
# from package/esm/, update the table
```

Set `NOBLE_VERSION` in `html/auth.js`: browsers keep the script for a day. Check the
changelogs for changes to the exports used and test the login in a browser.
