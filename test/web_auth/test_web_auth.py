#!/usr/bin/env python3
"""Host test for components/web_auth (no board needed), see README.md:

  IDF_PATH=/path/to/esp-idf python3 test/web_auth/test_web_auth.py

Builds web_auth.c with ESP-IDF's SRP code and mbedTLS for the PC and logs in with
tools/web_auth.py. Needs gcc and the Python package 'cryptography'.
"""
import glob
import hashlib
import http.server
import json
import os
import re
import secrets
import subprocess
import sys
import tempfile
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..', '..')
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import web_auth  # noqa: E402

MBEDTLS = ('aes aesni bignum bignum_core cipher cipher_wrap constant_time gcm md '
           'platform platform_util sha256 sha512').split()
PASSWORD = 'first password'
tmp = tempfile.TemporaryDirectory()
BINARY = os.path.join(tmp.name, 'host_board')


def build(binary=BINARY, setup_code=None):
    """setup_code: CONFIG_SNAPCLIENT_WEB_AUTH_SETUP_CODE"""
    idf = os.environ.get('IDF_PATH')
    if not idf:
        sys.exit('set IDF_PATH')
    comp = os.path.join(idf, 'components')
    srp = os.path.join(comp, 'protocomm', 'src', 'crypto', 'srp6a')
    mbed = os.path.join(comp, 'mbedtls', 'mbedtls')
    cmd = ['gcc', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined',
           '-Wall', '-Wno-format', '-DMBEDTLS_CONFIG_FILE="mbedtls_host_config.h"', '-include', 'sdkconfig.h',
           '-I', os.path.join(HERE, 'stubs'),
           '-I', os.path.join(ROOT, 'components', 'web_auth', 'include'),
           '-I', srp, '-I', os.path.join(comp, 'protocomm', 'include', 'crypto', 'srp6a'),
           '-I', os.path.join(comp, 'json', 'cJSON'),
           '-I', os.path.join(mbed, 'include'), '-I', os.path.join(mbed, 'library'),
           os.path.join(HERE, 'host_board.c'),
           os.path.join(ROOT, 'components', 'web_auth', 'web_auth.c'),
           os.path.join(comp, 'json', 'cJSON', 'cJSON.c')]
    cmd += glob.glob(os.path.join(srp, '*.c'))
    cmd += [os.path.join(mbed, 'library', m + '.c') for m in MBEDTLS]
    if setup_code is not None:
        cmd.append(f'-DCONFIG_SNAPCLIENT_WEB_AUTH_SETUP_CODE="{setup_code}"')
    subprocess.run(cmd + ['-o', binary], check=True)


class Board:
    """A running board. nvs: directory that stays over a restart."""

    def __init__(self, nvs, binary=BINARY):
        self.log = tempfile.TemporaryFile()
        self.proc = subprocess.Popen([binary, nvs], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=self.log, text=True)
        self.console = ''
        self.host = '127.0.0.1:' + self.wait_for(r'PORT (\d+)\n').group(1)
        m = re.search(r'setup code: (\S+)', self.console)
        self.code = m and m.group(1)

    def wait_for(self, regex):
        while True:
            line = self.proc.stdout.readline()
            if not line:
                self.log.seek(0)
                raise RuntimeError('the board ended: ' + self.log.read().decode())
            self.console += line
            m = re.search(regex, line)
            if m:
                return m

    def advance(self, seconds):
        self.proc.stdin.write(f'advance {seconds}\n')
        self.proc.stdin.flush()
        self.wait_for('ADVANCED')

    def state(self):
        return json.loads(web_auth.http(self.host, 'GET', '/api/auth')[1])

    def stop(self):
        """Ends the board; returns its log."""
        if self.proc.poll() is None:
            self.proc.stdin.close()
            code = self.proc.wait(10)
            self.proc.stdout.close()
            self.log.seek(0)
            self.text = self.log.read().decode()
            self.log.close()
            if code != 0:
                raise RuntimeError(f'the board ended with {code}: {self.text}')
        return self.text


class Case(unittest.TestCase):
    def setUp(self):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        self.nvs = d.name

    def board(self, binary=BINARY):
        b = Board(self.nvs, binary)
        self.addCleanup(b.stop)
        return b

    def factory(self, password):
        """what tools/web_auth.py provision puts into NVS"""
        for key, data in zip(('auth_salt', 'auth_verifier'), web_auth.make_verifier(password)):
            with open(os.path.join(self.nvs, 'factory.' + key), 'wb') as f:
                f.write(data)

    def refused(self, reason, fn, *args, **kwargs):
        with self.assertRaises(web_auth.AuthError) as e:
            fn(*args, **kwargs)
        self.assertEqual(e.exception.reason, reason)

    def works(self, session):
        body = secrets.token_hex(8).encode()
        self.assertEqual(session.request('POST', '/post', body), (200, body))

    def expired(self, session):
        self.assertEqual(session.request('POST', '/post', b'x')[0], 401)
        self.assertEqual(session.reason, 'session_expired')


class Bootstrap(Case):
    def test_right_code(self):
        b = self.board()
        self.assertFalse(b.state()['password_set'])
        self.assertEqual(web_auth.claim(b.host, PASSWORD, b.code)[0], 200)
        self.assertTrue(b.state()['password_set'])
        self.works(web_auth.login(b.host, PASSWORD))
        # one use only
        self.refused('password_set', web_auth.claim, b.host, 'another one', b.code)

    def test_code_as_typed(self):
        b = self.board()
        self.assertRegex(b.code, r'^[2-9A-HJ-NP-Z]{5}-[2-9A-HJ-NP-Z]{5}$')
        typed = ' ' + b.code.lower().replace('-', ' ')
        self.assertEqual(web_auth.claim(b.host, PASSWORD, typed)[0], 200)

    def test_without_the_code(self):
        b = self.board()
        # the public password of earlier builds
        self.refused('wrong_password', web_auth.login, b.host, 'setup', user='setup')
        b.advance(2)
        wrong = ('A' if b.code[0] != 'A' else 'B') + b.code[1:]
        self.refused('wrong_password', web_auth.claim, b.host, PASSWORD, wrong)
        # each wrong one makes the next wait
        self.refused('wait', web_auth.claim, b.host, PASSWORD, wrong)
        self.assertFalse(b.state()['password_set'])
        # the owner still can
        b.advance(5)
        self.assertEqual(web_auth.claim(b.host, PASSWORD, b.code)[0], 200)

    def test_claim_needs_a_setup_session(self):
        b = self.board()
        salt, v = web_auth.make_verifier(PASSWORD)
        body = json.dumps({'salt': salt.hex(), 'verifier': v.hex()}).encode()
        for hdr, reason in (({}, 'login_required'), ({'X-Auth': 'x'}, 'bad_auth'),
                            ({'X-Auth': f'{"00" * 16}.1.{"00" * 16}'}, 'session_expired')):
            status, _, got = web_auth.http_reason(b.host, 'POST', '/api/auth/claim', body, hdr)
            self.assertEqual((status, got), (401, reason))
        self.assertFalse(b.state()['password_set'])

    def test_setup_session_only_claims(self):
        b = self.board()
        s = web_auth.login(b.host, web_auth.setup_code(b.code), user='setup')
        self.assertEqual(s.request('POST', '/post', b'x')[0], 403)
        self.assertEqual(s.reason, 'no_password')
        web_auth.claim(b.host, PASSWORD, b.code)
        self.expired(s)

    def test_window_closes(self):
        b = self.board()
        b.advance(601)
        self.assertFalse(b.state()['claim_open'])
        self.refused('claim_closed', web_auth.claim, b.host, PASSWORD, b.code)

    def test_other_host_name(self):
        b = self.board()
        body = json.dumps({'user': 'setup', 'A': '02'}).encode()
        for hdr in ({'Host': 'evil.example'}, {'Origin': 'http://evil.example'},
                    {'Origin': 'http://' + 30 * 'long.' + 'example'}):
            status, _, reason = web_auth.http_reason(b.host, 'POST', '/api/auth/start', body, hdr)
            self.assertEqual((status, reason), (403, 'cross_site'))

    def test_new_code_per_start_and_not_in_the_log(self):
        codes = set()
        for _ in range(3):
            b = self.board()
            codes.add(b.code)
            self.assertIn('no device password yet', b.stop())  # the log is captured ...
            self.assertNotIn(b.code, b.text)  # ... and the UDP logger can't send the code
        self.assertEqual(len(codes), 3)

    def test_restart_keeps_the_password(self):
        b = self.board()
        old = b.code
        web_auth.claim(b.host, PASSWORD, old)
        b.stop()
        b = self.board()
        self.assertIsNone(b.code)
        self.works(web_auth.login(b.host, PASSWORD))
        self.refused('password_set', web_auth.claim, b.host, 'another one', old)

    def test_factory_password(self):
        self.factory('from the label')
        b = self.board()
        self.assertIsNone(b.code)
        self.assertTrue(b.state()['password_set'])
        self.refused('password_set', web_auth.claim, b.host, PASSWORD, '22222-22222')
        s = web_auth.login(b.host, 'from the label')
        self.works(s)
        # the user's own one replaces it
        self.assertEqual(change(s, PASSWORD)[0], 200)
        b.stop()
        b = self.board()
        self.works(web_auth.login(b.host, PASSWORD))
        self.refused('wrong_password', web_auth.login, b.host, 'from the label')


class FixedCode(Case):
    def fixed(self, setup_code):
        binary = os.path.join(self.nvs, 'host_board')
        build(binary, setup_code)
        return binary

    def test_fixed_code(self):
        for code, typed in (('My-kitchen-42', 'mykitchen42'), ('A' * 32, 'A' * 32)):
            binary = self.fixed(code)
            for start in range(2):  # the same at every start
                b = self.board(binary)
                self.assertIsNone(b.code)
                self.assertIn('the setup code this firmware was built with', b.console)
                wrong = typed[:-1] + '9'
                self.refused('wrong_password', web_auth.claim, b.host, PASSWORD, wrong)
                self.assertNotIn('KITCHEN', b.console.upper())
                b.advance(2)
                if start:
                    self.assertEqual(web_auth.claim(b.host, PASSWORD, typed)[0], 200)
                    self.works(web_auth.login(b.host, PASSWORD))
                    self.refused('password_set', web_auth.claim, b.host, 'another one', typed)
                self.assertNotIn('KITCHEN', b.stop().upper())
            os.remove(os.path.join(self.nvs, 'webauth.login'))

    def test_window_closes(self):
        b = self.board(self.fixed('MYKITCHEN42'))
        b.advance(601)
        self.refused('claim_closed', web_auth.claim, b.host, PASSWORD, 'MYKITCHEN42')

    def test_invalid_code_means_a_random_one(self):
        for code in ('SHORT-7', 'A' * 33, 'KITCHEN!42'):
            b = self.board(self.fixed(code))
            self.assertRegex(b.code, r'^[2-9A-HJ-NP-Z]{5}-[2-9A-HJ-NP-Z]{5}$')
            self.refused('wrong_password', web_auth.claim, b.host, PASSWORD, code)
            b.advance(2)
            self.assertEqual(web_auth.login(b.host, web_auth.setup_code(b.code), user='setup')
                             .request('POST', '/post', b'x')[0], 403)
            self.assertIn('using a random code', b.stop())


class FakeBoard(http.server.BaseHTTPRequestHandler):
    """Someone in the network who answers for the board, without the code."""
    paths = []

    def log_message(self, *args):
        pass

    def do_POST(self):
        w, H, pad = web_auth, web_auth.H, web_auth.pad
        body = self.rfile.read(int(self.headers['Content-Length']))
        data = {} if self.path == '/api/auth/claim' else json.loads(body)
        self.paths.append(self.path)
        if self.path == '/api/auth/start':
            c = type(self)
            c.A, (salt, vb) = bytes.fromhex(data['A']), w.make_verifier('AAAAAAAAAA', user='setup')
            v, b = w.n_of(vb), secrets.randbits(256)
            k = w.n_of(H(w.b_of(w.N), pad(w.b_of(w.G))))
            B = w.b_of((k * v + pow(w.G, b, w.N)) % w.N)
            u = w.n_of(H(pad(c.A), pad(B)))
            c.K = H(w.b_of(pow(w.n_of(c.A) * pow(v, u, w.N), b, w.N)))
            out = {'login': '00' * 8, 'salt': salt.hex(), 'B': B.hex()}
        elif self.path == '/api/auth/claim':
            out = {}
        else:
            out = {'sid': '00' * 16, 'M2': H(self.A, bytes.fromhex(data['M']), self.K).hex()}
        out = json.dumps(out).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(out)))
        self.end_headers()
        self.wfile.write(out)


class Impersonation(unittest.TestCase):
    def claim(self, code):
        FakeBoard.paths = []
        srv = http.server.HTTPServer(('127.0.0.1', 0), FakeBoard)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        try:
            return web_auth.claim('127.0.0.1:%d' % srv.server_port, PASSWORD, code)
        finally:
            srv.shutdown()
            srv.server_close()

    def test_fake_board(self):
        with self.assertRaisesRegex(RuntimeError, 'could not prove'):
            self.claim('BBBBB-BBBBB')
        # the client stopped before it sent the new verifier
        self.assertEqual(FakeBoard.paths, ['/api/auth/start', '/api/auth/verify'])

    def test_fake_board_that_knows_the_code(self):
        # the fake itself is right: with the code it gets the claim
        self.claim('AAAAA-AAAAA')
        self.assertEqual(FakeBoard.paths[-1], '/api/auth/claim')


def change(session, password):
    salt, v = web_auth.make_verifier(password)
    return session.request('POST', '/api/auth/password',
                           json.dumps({'salt': salt.hex(), 'verifier': v.hex()}).encode())


class Sessions(Case):
    def setUp(self):
        super().setUp()
        self.factory(PASSWORD)
        self.b = self.board()

    def test_logout(self):
        a, other = (web_auth.login(self.b.host, PASSWORD) for _ in range(2))
        self.works(a)
        self.assertEqual(a.request('POST', '/api/auth/logout')[0], 200)
        self.expired(a)
        self.works(other)

    def test_password_change(self):
        a, mine, c = (web_auth.login(self.b.host, PASSWORD) for _ in range(3))
        self.assertEqual(change(mine, 'the new one')[0], 200)
        self.works(mine)
        self.expired(a)
        self.expired(c)
        self.refused('wrong_password', web_auth.login, self.b.host, PASSWORD)
        self.b.advance(2)
        self.works(web_auth.login(self.b.host, 'the new one'))

    def test_refused_change_closes_nothing(self):
        a, b = (web_auth.login(self.b.host, PASSWORD) for _ in range(2))
        self.assertEqual(a.request('POST', '/api/auth/password', b'{}')[0], 400)
        self.works(a)
        self.works(b)

    def test_malformed_header_closes_nothing(self):
        s = web_auth.login(self.b.host, PASSWORD)
        sid, tag = s.sid.hex(), '00' * 16
        for hdr in (sid, f'{sid}.1', f'{sid}00.1.{tag}', f'{sid[:-2]}.1.{tag}', f'{sid}.1x.{tag}',
                    f'{sid}.1.{tag}', f'{sid}.1.{tag}.{hashlib.sha256().hexdigest()}'):
            for path in ('/api/auth/logout', '/api/auth/password'):
                status, _, reason = web_auth.http_reason(self.b.host, 'POST', path, None,
                                                         {'X-Auth': hdr})
                self.assertEqual((status, reason), (401, 'bad_auth'), hdr)
        self.works(s)


if __name__ == '__main__':
    start = time.time()
    build()
    print(f'built in {time.time() - start:.0f} s')
    unittest.main()
