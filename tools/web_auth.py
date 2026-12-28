#!/usr/bin/env python3
"""Device password tools for the snapclient web UI (components/web_auth/README.md).

  web_auth.py provision [-n COUNT] [-o DIR]   passwords + NVS CSVs for the factory
  web_auth.py provision --shared [-n COUNT]   one password for all your own devices
  web_auth.py claim HOST                      set the first password
  web_auth.py remove HOST                     remove the password
  web_auth.py login HOST                      check a password
  web_auth.py request HOST METHOD PATH [BODY] signed request, prints the answer
  web_auth.py ota HOST FIRMWARE.bin           firmware update over the web API

The password is read from $SNAPCLIENT_WEB_PASSWORD or asked for. request and ota work without
one while the board has none.
Needs the 'cryptography' package (pip install cryptography).
"""
import argparse
import getpass
import hashlib
import json
import os
import secrets
import string
import sys
import time
import urllib.error
import urllib.request

from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from cryptography.hazmat.primitives.kdf.hkdf import HKDF

USER = 'admin'
SETUP, SETUP_PASSWORD = 'setup', 'SETUP'  # public, for the login that sets the first password
N = int(
    'FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B139B22514A0879'
    '8E3404DDEF9519B3CD3A431B302B0A6DF25F14374FE1356D6D51C245E485B576625E7EC6F44C42E9A637ED6B'
    '0BFF5CB6F406B7EDEE386BFB5A899FA5AE9F24117C4B1FE649286651ECE45B3DC2007CB8A163BF0598DA4836'
    '1C55D39A69163FA8FD24CF5F83655D23DCA3AD961C62F356208552BB9ED529077096966D670C354E4ABC9804'
    'F1746C08CA18217C32905E462E36CE3BE39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9DE2BCBF6'
    '955817183995497CEA956AE515D2261898FA051015728E5A8AAAC42DAD33170D04507A33A85521ABDF1CBA64'
    'ECFB850458DBEF0A8AEA71575D060C7DB3970F85A6E1E4C7ABF5AE8CDB0933D71E8C94E04A25619DCEE3D226'
    '1AD2EE6BF12FFA06D98A0864D87602733EC86A64521F2B18177B200CBBE117577A615D6C770988C0BAD946E2'
    '08E24FA074E5AB3143DB5BFCE0FD108E4B82D120A93AD2CAFFFFFFFFFFFFFFFF', 16)
G = 5
LEN = 384
HKDF_INFO = b'snapclient web auth v1'


def H(*parts):
    return hashlib.sha512(b''.join(parts)).digest()


def b_of(n):
    """minimal big-endian bytes (mbedtls_mpi_write_binary with mpi_size)"""
    return n.to_bytes((n.bit_length() + 7) // 8, 'big')


def n_of(b):
    return int.from_bytes(b, 'big')


def pad(b):
    return b.rjust(LEN, b'\0')


def srp_x(salt, password, user=USER):
    return n_of(H(salt, H(f'{user}:{password}'.encode())))


def make_verifier(password, salt=None, user=USER):
    salt = salt or secrets.token_bytes(16)
    return salt, b_of(pow(G, srp_x(salt, password, user), N))


def random_password(length=16):
    # no look-alikes (0/O, 1/l/I): it goes on a label
    alphabet = ''.join(c for c in string.ascii_letters + string.digits if c not in '0O1lI')
    return ''.join(secrets.choice(alphabet) for _ in range(length))


class Session:
    def __init__(self, host, sid, key):
        self.host, self.sid, self.key, self.seq = host, sid, key, 0
        self.reason = None

    def request(self, method, path, body=b'', upload=False, timeout=20):
        """Signed request; the body is encrypted, or with upload=True (OTA)
        sent as is and its SHA-256 is signed.
        Returns (status, response bytes); self.reason is the X-Auth-Error
        header of the answer or None."""
        self.seq += 1
        nonce = bytes(4) + self.seq.to_bytes(8, 'big')
        aad = f'snapclient-auth-v1\n{method}\n{path}\n{"H" if upload else "B"}\n{len(body)}'
        sha = hashlib.sha256(body).hexdigest() if upload else ''
        if upload:
            aad += '\n' + sha
        sealed = AESGCM(self.key).encrypt(nonce, b'' if upload else body, aad.encode())
        wire = body if upload else sealed[:-16]
        hdr = f'{self.sid.hex()}.{self.seq}.{sealed[-16:].hex()}' + ('.' + sha if upload else '')
        status, resp, self.reason = http_reason(
            self.host, method, path, wire or None,
            {'X-Auth': hdr, 'Content-Type': 'application/octet-stream'}, timeout)
        return status, resp


class AuthError(RuntimeError):
    """The board refused a login step; reason is its X-Auth-Error header."""

    def __init__(self, text, reason):
        super().__init__(text)
        self.reason = reason


def http_reason(host, method, path, body=None, headers=None, timeout=20):
    """(status, response bytes, X-Auth-Error header or None)"""
    req = urllib.request.Request(f'http://{host}{path}', data=body, method=method,
                                 headers=headers or {})
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, r.read(), None
    except urllib.error.HTTPError as e:
        return e.code, e.read(), e.headers.get('X-Auth-Error')


def http(*args, **kwargs):
    """(status, response bytes)"""
    return http_reason(*args, **kwargs)[:2]


def post_json(host, path, data):
    status, body, reason = http_reason(host, 'POST', path, json.dumps(data).encode(),
                                       {'Content-Type': 'application/json'})
    if status != 200:
        raise AuthError(f'{path}: {status} {body.decode(errors="replace")}', reason)
    return json.loads(body)


def login(host, password, tries=5, user=USER):
    """The board has only one login open: when another client starts one in
    between, start again."""
    while True:
        try:
            return login_once(host, password, user)
        except AuthError as e:
            tries -= 1
            if e.reason != 'login_replaced' or not tries:
                raise
            time.sleep(0.2 + 0.8 * secrets.randbelow(1000) / 1000)


def login_once(host, password, user=USER):
    a = n_of(secrets.token_bytes(64))
    A = b_of(pow(G, a, N))
    r1 = post_json(host, '/api/auth/start', {'user': user, 'A': A.hex()})
    salt, Bb = bytes.fromhex(r1['salt']), bytes.fromhex(r1['B'])
    B = n_of(Bb)
    if B % N == 0:
        raise RuntimeError('bad B')
    Nb, gb = b_of(N), b_of(G)
    k = n_of(H(Nb, pad(gb)))
    u = n_of(H(pad(A), pad(Bb)))
    x = srp_x(salt, password, user)
    S = pow((B - k * pow(G, x, N)) % N, a + u * x, N)
    K = H(b_of(S))
    hng = bytes(p ^ q for p, q in zip(H(Nb), H(pad(gb))))
    M = H(hng, H(user.encode()), salt, A, Bb, K)
    r2 = post_json(host, '/api/auth/verify', {'login': r1['login'], 'M': M.hex()})
    if H(A, M, K).hex() != r2['M2']:
        raise RuntimeError('the device could not prove it knows the password')
    sid = bytes.fromhex(r2['sid'])
    key = HKDF(hashes.SHA256(), 32, sid, HKDF_INFO).derive(K)
    return Session(host, sid, key)


def claim(host, password):
    """Set the first password. The setup login isn't secret: it only keeps those
    who listen from reading the new verifier."""
    salt, v = make_verifier(password)
    return login(host, SETUP_PASSWORD, user=SETUP).request(
        'POST', '/api/auth/claim',
        json.dumps({'salt': salt.hex(), 'verifier': v.hex()}).encode())


class Board:
    """Requests to a board, signed when a password is set on it. Logs in on
    first use and again when the board forgot the session (restart, idle
    timeout). Password: argument or $SNAPCLIENT_WEB_PASSWORD. With a password
    given, a board without one is an error: it may be another board, or somebody
    has erased the password."""

    def __init__(self, host, password=None):
        self.host, self.session, self.auth = host, None, None
        self.password = password or os.environ.get('SNAPCLIENT_WEB_PASSWORD')

    def request(self, method, path, body=b'', upload=False, timeout=20):
        """(status, response bytes); upload=True sends body as is (OTA)."""
        for attempt in range(2):
            if self.auth is None:
                self.auth = password_set(self.host)
            if not self.auth:
                if self.password:
                    raise RuntimeError('no password is set on the board: set it again, '
                                       'or unset SNAPCLIENT_WEB_PASSWORD')
                status, resp, reason = http_reason(self.host, method, path, body or None,
                                                   timeout=timeout)
            else:
                if self.session is None:
                    if not self.password:
                        raise RuntimeError('the board needs the device password: '
                                           'set SNAPCLIENT_WEB_PASSWORD')
                    self.session = login(self.host, self.password)
                elif upload:
                    # The board refuses an upload without reading it, which may show as
                    # a lost connection only: log in again before, if the session is gone.
                    self.session.request('POST', '/api/auth/check')
                    if self.session.reason:
                        self.session = self.auth = None
                        continue
                status, resp = self.session.request(
                    method, path, body, upload=upload, timeout=timeout)
                reason = self.session.reason
            if attempt == 0 and reason in ('session_expired', 'login_required', 'no_password'):
                self.session = self.auth = None  # also when the password was set or removed
                continue
            return status, resp


def password_set(host):
    status, body = http(host, 'GET', '/api/auth')
    if status == 404:  # older, or built without the login
        return False
    if status != 200:
        raise RuntimeError(f'/api/auth: {status}')
    return json.loads(body)['password_set']


def password_from_env(confirm=False):
    pw = os.environ.get('SNAPCLIENT_WEB_PASSWORD')
    if pw:
        return pw
    pw = getpass.getpass('Device password: ')
    if confirm and getpass.getpass('Repeat: ') != pw:
        sys.exit('passwords differ')
    return pw


def cmd_provision(args):
    shared = None
    if args.shared:
        # Own devices only: a password shared by all devices of a product is
        # a universal default password (ETSI EN 303 645, EN 18031).
        shared = password_from_env(confirm=True)
        if len(shared) < 10:
            sys.exit('at least 10 characters')
    os.makedirs(args.out, exist_ok=True)
    labels = []
    for i in range(args.count):
        pw = shared or random_password()
        salt, v = make_verifier(pw)  # own random salt per device
        name = f'device{i + 1:04d}'
        with open(os.path.join(args.out, name + '_nvs.csv'), 'w') as f:
            f.write('key,type,encoding,value\n'
                    'factory,namespace,,\n'
                    f'auth_salt,data,hex2bin,{salt.hex()}\n'
                    f'auth_verifier,data,hex2bin,{v.hex()}\n')
        labels.append(f'{name},{pw}')
    if shared:
        print(f'{args.count} devices in {args.out}: <device>_nvs.csv for '
              f'nvs_partition_gen.py, all with the shared password (own devices '
              f'only, never for products)')
        return
    with open(os.path.join(args.out, 'labels.csv'), 'w') as f:
        f.write('device,password\n' + '\n'.join(labels) + '\n')
    print(f'{args.count} devices in {args.out}: <device>_nvs.csv for '
          f'nvs_partition_gen.py, passwords for the labels in labels.csv '
          f'(keep it secret, delete it after printing)')


def cmd_claim(args):
    pw = password_from_env(confirm=True)
    if len(pw) < 10:
        sys.exit('at least 10 characters')
    status, body = claim(args.host, pw)
    print(status, body.decode(errors='replace'))


def cmd_remove(args):
    status, body = login(args.host, password_from_env()).request('POST', '/api/auth/remove')
    print(status, body.decode(errors='replace'))


def cmd_login(args):
    login(args.host, password_from_env())
    print('login ok')


def cmd_request(args):
    b = Board(args.host, password_from_env() if password_set(args.host) else None)
    status, body = b.request(args.method, args.path, (args.body or '').encode())
    print(status, body.decode(errors='replace'))


def cmd_ota(args):
    image = open(args.image, 'rb').read()
    b = Board(args.host, password_from_env() if password_set(args.host) else None)
    status, body = b.request('POST', '/api/ota/upload', image, upload=True, timeout=300)
    print(status, body.decode(errors='replace'))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest='cmd', required=True)
    s = sub.add_parser('provision')
    s.add_argument('-n', '--count', type=int, default=1)
    s.add_argument('-o', '--out', default='web_auth_provision')
    s.add_argument('--shared', action='store_true',
                   help='one password (asked for, or $SNAPCLIENT_WEB_PASSWORD) for '
                        'all devices, each with its own salt; for your own devices '
                        'only, never for products')
    s.set_defaults(fn=cmd_provision)
    for name, fn in (('claim', cmd_claim), ('remove', cmd_remove), ('login', cmd_login)):
        s = sub.add_parser(name)
        s.add_argument('host')
        s.set_defaults(fn=fn)
    s = sub.add_parser('request')
    s.add_argument('host')
    s.add_argument('method')
    s.add_argument('path')
    s.add_argument('body', nargs='?')
    s.set_defaults(fn=cmd_request)
    s = sub.add_parser('ota')
    s.add_argument('host')
    s.add_argument('image')
    s.set_defaults(fn=cmd_ota)
    args = p.parse_args()
    try:
        args.fn(args)
    except RuntimeError as e:
        sys.exit(str(e))


if __name__ == '__main__':
    main()
