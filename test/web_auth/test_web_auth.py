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
NO_POWER = BINARY + '_no_power_reset'
NO_LOGIN = BINARY + '_no_login'


def build(binary=BINARY, define=None):
    """define: TEST_NO_POWER_RESET or TEST_NO_LOGIN, see stubs/sdkconfig.h"""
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
    if define:
        cmd.append('-D' + define)
    subprocess.run(cmd + ['-o', binary], check=True)


class Board:
    """A running board. nvs: directory that stays over a restart."""

    def __init__(self, nvs, binary=BINARY, reset='power'):
        self.log = tempfile.TemporaryFile()
        self.proc = subprocess.Popen([binary, nvs], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=self.log, text=True, env={**os.environ, 'RESET': reset})
        self.console = ''
        self.host = '127.0.0.1:' + self.wait_for(r'PORT (\d+)\n').group(1)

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

    def button(self):
        """the button for a forgotten password; the board must be started again after True"""
        self.proc.stdin.write('button\n')
        self.proc.stdin.flush()
        return self.wait_for(r'BUTTON (\d)').group(1) == '1'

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

    def board(self, binary=BINARY, reset='power'):
        b = Board(self.nvs, binary, reset)
        self.addCleanup(b.stop)
        return b

    def factory(self, password):
        """what tools/web_auth.py provision puts into NVS"""
        for key, data in zip(('auth_salt', 'auth_verifier'), web_auth.make_verifier(password)):
            with open(os.path.join(self.nvs, 'factory.' + key), 'wb') as f:
                f.write(data)

    def break_(self, what):
        """read, erase, task or timer, see host_board.c"""
        open(os.path.join(self.nvs, 'fail.' + what), 'w').close()

    def repair(self, what):
        os.remove(os.path.join(self.nvs, 'fail.' + what))

    def write(self, name, data):
        with open(os.path.join(self.nvs, name), 'wb') as f:
            f.write(data)

    def refused(self, reason, fn, *args, **kwargs):
        with self.assertRaises(web_auth.AuthError) as e:
            fn(*args, **kwargs)
        self.assertEqual(e.exception.reason, reason)

    def is_open(self, host):
        """changes work without a password"""
        body = secrets.token_hex(8).encode()
        self.assertEqual(web_auth.http(host, 'POST', '/post', body), (200, body))

    def closed(self, host):
        status, _, reason = web_auth.http_reason(host, 'POST', '/post', b'x')
        self.assertEqual((status, reason), (401, 'login_required'))

    def works(self, session):
        body = secrets.token_hex(8).encode()
        self.assertEqual(session.request('POST', '/post', body), (200, body))

    def expired(self, session):
        self.assertEqual(session.request('POST', '/post', b'x')[0], 401)
        self.assertEqual(session.reason, 'session_expired')


def post_from(host, origin, name=None, path='/post', body=b'x'):
    """a POST as a browser sends it: (status, reason)"""
    hdr = {'Origin': origin}
    if name:
        hdr['Host'] = name
    status, _, reason = web_auth.http_reason(host, 'POST', path, body, hdr)
    return status, reason


class NoPassword(Case):
    def other_sites(self, host):
        port = ':' + host.split(':')[1]
        for origin, name in (('http://' + host, None), ('http://192.0.2.7', '192.0.2.7'),
                             ('http://amped.local' + port, 'amped.local' + port),
                             ('http://amped.local', 'Amped.Local'), ('http://amped', 'amped'),
                             ('http://amped.fritz.box', 'amped.fritz.box')):
            self.assertEqual(post_from(host, origin, name), (200, None), origin)
        for origin, name in (('http://evil.example', None), ('null', None), ('', None),
                             ('https://evil.example', '192.0.2.7'),
                             ('http://evil.example', 'evil.example'),  # DNS rebinding
                             ('http://1.2.3.4.example', '1.2.3.4.example'),
                             ('http://evil-local', 'evil.local'),
                             ('http://.local', '.local'),
                             ('http://' + 30 * 'long.' + 'example', None),
                             ('http://' + 30 * 'long.' + 'local', 30 * 'long.' + 'local')):
            self.assertEqual(post_from(host, origin, name), (403, 'cross_site'), origin)

    def test_open(self):
        b = self.board()
        self.assertEqual(b.state(), {'password_set': False, 'removable': False, 'was_reset': False,
                                     'reset_button_s': 0, 'reset_power': True, 'user': 'admin'})
        self.is_open(b.host)
        self.assertEqual(web_auth.http(b.host, 'POST', '/post')[0], 200)
        self.assertEqual(web_auth.http(b.host, 'POST', '/post', b'x' * 1025)[0], 413)
        self.refused('no_password', web_auth.login, b.host, PASSWORD)

    def test_body_nobody_needs(self):
        """is ignored, as before there was a password: curl -d x=1"""
        for b in (self.board(), self.board(NO_LOGIN)):
            for body in (b'', b'x=1', b'x' * 128, b'x' * 8192):
                self.assertEqual(web_auth.http(b.host, 'POST', '/restart', body), (200, b'restart'))
            self.assertEqual(web_auth.http(b.host, 'POST', '/restart', b'x' * 8193)[0], 413)
            self.assertEqual(post_from(b.host, 'http://evil.example', path='/restart', body=b'x=1'),
                             (403, 'cross_site'))
        b = self.board()
        web_auth.claim(b.host, PASSWORD)
        self.assertEqual(web_auth.http(b.host, 'POST', '/restart', b'x=1')[0], 401)

    def test_other_sites(self):
        self.other_sites(self.board().host)

    def test_other_sites_without_the_login(self):
        b = self.board(NO_LOGIN)
        self.assertEqual(web_auth.http(b.host, 'GET', '/api/auth')[0], 404)
        self.is_open(b.host)
        self.other_sites(b.host)

    def test_other_site_sets_no_password(self):
        b = self.board()
        body = json.dumps({'user': 'setup', 'A': '02'}).encode()
        self.assertEqual(post_from(b.host, 'http://evil.example', path='/api/auth/start', body=body),
                         (403, 'cross_site'))
        s = web_auth.login(b.host, 'SETUP', user='setup')
        self.assertEqual(post_from(b.host, 'http://evil.example', path='/api/auth/claim'),
                         (403, 'cross_site'))
        self.assertEqual(s.request('POST', '/api/auth/claim', b'{}')[0], 400)
        self.assertFalse(b.state()['password_set'])

    def test_first_password(self):
        b = self.board()
        b.advance(24 * 3600)  # no matter when
        self.assertEqual(web_auth.claim(b.host, PASSWORD)[0], 200)
        state = b.state()
        self.assertTrue(state['password_set'] and state['removable'])
        self.closed(b.host)
        self.works(web_auth.login(b.host, PASSWORD))
        self.refused('password_set', web_auth.claim, b.host, 'another one')
        self.refused('wrong_password', web_auth.login, b.host, 'SETUP')
        b.stop()
        b = self.board(reset='restart')
        self.closed(b.host)
        self.works(web_auth.login(b.host, PASSWORD))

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
        s = web_auth.login(b.host, 'SETUP', user='setup')
        for path in ('/post', '/api/auth/password', '/api/auth/remove'):
            self.assertEqual(s.request('POST', path, b'x')[0], 403)
            self.assertEqual(s.reason, 'no_password')
        web_auth.claim(b.host, PASSWORD)
        for path in ('/post', '/api/auth/password', '/api/auth/remove'):
            self.assertEqual(s.request('POST', path, b'x')[0], 401)
            self.assertEqual(s.reason, 'session_expired')

    def test_waiting_time(self):
        b = self.board()
        web_auth.claim(b.host, PASSWORD)
        for wait in (1, 2, 4, 8, 8, 8):
            self.refused('wrong_password', web_auth.login, b.host, 'a wrong one')
            self.refused('wait', web_auth.login, b.host, PASSWORD)
            b.advance(wait)
        self.works(web_auth.login(b.host, PASSWORD))


class Remove(Case):
    def test_remove(self):
        b = self.board()
        web_auth.claim(b.host, PASSWORD)
        s, other = (web_auth.login(b.host, PASSWORD) for _ in range(2))
        self.assertEqual(web_auth.http(b.host, 'POST', '/api/auth/remove')[0], 401)
        self.assertEqual(s.request('POST', '/api/auth/remove')[0], 200)
        self.assertFalse(b.state()['password_set'])
        self.is_open(b.host)
        # its body may be encrypted, so it must not be taken as a plain one
        self.assertEqual(other.request('POST', '/post', b'x')[0], 403)
        self.assertEqual(other.reason, 'no_password')
        b.stop()
        b = self.board()
        self.is_open(b.host)
        self.assertEqual(web_auth.claim(b.host, 'the new one')[0], 200)
        other.host = b.host
        self.expired(other)

    def test_client_follows(self):
        """web_auth.Board notices that the password was set, removed or lost its session"""
        b = self.board()
        c = web_auth.Board(b.host)
        self.assertEqual(c.request('POST', '/post', b'a'), (200, b'a'))
        web_auth.claim(b.host, PASSWORD)
        with self.assertRaisesRegex(RuntimeError, 'needs the device password'):
            c.request('POST', '/post', b'b')
        c.password = PASSWORD
        self.assertEqual(c.request('POST', '/post', b'c'), (200, b'c'))
        b.advance(31 * 60)
        self.assertEqual(c.request('POST', '/post', b'd'), (200, b'd'))
        self.assertEqual(c.request('POST', '/api/auth/remove')[0], 200)
        with self.assertRaisesRegex(RuntimeError, 'no password is set'):
            c.request('POST', '/post', b'e')


class PowerReset(Case):
    def start(self, reset='power', seconds=0):
        b = self.board(reset=reset)
        if seconds:
            b.advance(seconds)
        state = b.state()
        b.stop()
        return state['password_set'], state['was_reset']

    def setUp(self):
        super().setUp()
        b = self.board()
        web_auth.claim(b.host, PASSWORD)
        b.stop()

    def test_five_short_ones(self):
        for _ in range(4):
            self.assertEqual(self.start(), (True, False))
        self.assertEqual(self.start(), (False, True))
        self.assertEqual(self.start('restart'), (False, True))  # shown until there is a new one
        b = self.board()
        self.is_open(b.host)
        web_auth.claim(b.host, 'the new one')
        self.assertFalse(b.state()['was_reset'])
        b.stop()
        for _ in range(4):  # counts from the start again
            self.assertEqual(self.start(), (True, False))

    def test_a_long_one_starts_again(self):
        for _ in range(3):
            self.start(seconds=9)
        self.start(seconds=11)
        for _ in range(4):
            self.assertTrue(self.start()[0])
        self.assertFalse(self.start()[0])

    def test_restarts_dont_count(self):
        for _ in range(10):
            self.assertTrue(self.start('restart')[0])
        for _ in range(4):
            self.start()
        for _ in range(5):
            self.assertTrue(self.start('restart')[0])
        self.start('restart', 11)  # a long one after a restart also ends the row
        self.assertTrue(self.start()[0])

    def test_normal_starts_never_count(self):
        """also when the count can't be erased at once"""
        for what in ('task', 'erase'):
            for _ in range(6):
                self.break_(what)
                b = self.board()
                b.advance(11)
                self.repair(what)
                b.advance(11)
                self.assertTrue(b.state()['password_set'], what)
                b.stop()
                self.assertFalse(os.path.exists(os.path.join(self.nvs, 'webauth.starts')))
        self.break_('timer')
        for _ in range(6):
            self.assertTrue(self.start()[0])

    def test_rest_of_a_count(self):
        """power lost between erasing the password and the count"""
        os.remove(os.path.join(self.nvs, 'webauth.login'))
        self.write('webauth.starts', b'\x04')
        b = self.board()
        web_auth.claim(b.host, PASSWORD)
        b.stop()
        for _ in range(4):
            self.assertTrue(self.start()[0])
        self.assertFalse(self.start()[0])

    def test_unreadable_password(self):
        """keeps the board closed, and the power still opens it"""
        login = os.path.join(self.nvs, 'webauth.login')
        with open(login, 'rb') as f:
            good = f.read()
        self.break_('read')
        b = self.board()
        self.closed(b.host)
        self.repair('read')
        self.works(web_auth.login(b.host, PASSWORD))
        b.stop()
        for bad in (b'', good[:-1], b'\xff' * len(good)):
            self.write('webauth.login', bad)
            b = self.board(reset='restart')
            self.assertTrue(b.state()['password_set'])
            self.closed(b.host)
            self.refused('password_set', web_auth.claim, b.host, 'a new password')
            with self.assertRaises(web_auth.AuthError):
                web_auth.login(b.host, PASSWORD)
            b.stop()
        for _ in range(5):
            state = self.start()
        self.assertEqual(state, (False, True))
        self.is_open(self.board().host)

    def test_without_a_password_nothing_is_written(self):
        os.remove(os.path.join(self.nvs, 'webauth.login'))
        for _ in range(6):
            self.assertEqual(self.start(), (False, False))
        self.assertEqual(os.listdir(self.nvs), [])


class ErasePassword(Case):
    def test_button(self):
        b = self.board(NO_POWER)
        self.assertFalse(b.button())  # nothing to erase
        self.assertFalse(b.state()['was_reset'])
        web_auth.claim(b.host, PASSWORD)
        self.assertTrue(b.button())
        b.stop()
        b = self.board(NO_POWER, reset='restart')
        state = b.state()
        self.assertEqual((state['password_set'], state['was_reset']), (False, True))
        self.is_open(b.host)

    def test_button_fails(self):
        b = self.board(NO_POWER)
        web_auth.claim(b.host, PASSWORD)
        self.break_('erase')
        self.assertFalse(b.button())
        self.repair('erase')
        self.works(web_auth.login(b.host, PASSWORD))

    def test_button_keeps_the_factory_password(self):
        self.factory('from the label')
        b = self.board(NO_POWER)
        self.assertFalse(b.button())
        self.assertEqual(change(web_auth.login(b.host, 'from the label'), PASSWORD)[0], 200)
        self.assertTrue(b.button())
        b.stop()
        b = self.board(NO_POWER, reset='restart')
        self.closed(b.host)
        self.works(web_auth.login(b.host, 'from the label'))

    def test_power_only_with_the_option(self):
        b = self.board(NO_POWER)
        self.assertFalse(b.state()['reset_power'])
        web_auth.claim(b.host, PASSWORD)
        b.stop()
        for _ in range(7):
            b = self.board(NO_POWER)
            self.closed(b.host)
            b.stop()


class OtherSites(Case):
    """with a password; without one: see NoPassword"""

    def test_with_a_password(self):
        b = self.board()
        web_auth.claim(b.host, PASSWORD)
        for path in ('/post', '/api/auth/claim', '/api/auth/password', '/api/auth/remove'):
            for origin, name in (('http://evil.example', None), ('null', None),
                                 ('http://evil.example', 'evil.example')):
                self.assertEqual(post_from(b.host, origin, name, path), (403, 'cross_site'), path)
        # the own page and scripts are told to log in
        self.assertEqual(post_from(b.host, 'http://' + b.host), (401, 'login_required'))
        self.closed(b.host)
        self.works(web_auth.login(b.host, PASSWORD))

    def script(self, host):
        r = subprocess.run([sys.executable, os.path.join(HERE, '..', 'cross_site', 'cross_site.py'),
                            host], stdout=subprocess.PIPE, text=True)
        return r.returncode, r.stdout

    def test_script(self):
        """test/cross_site finds a board with the check good, and one without it bad"""
        b = self.board()
        code, out = self.script(b.host)
        self.assertEqual((code, 'FAILED' in out), (0, False), out)
        web_auth.claim(b.host, PASSWORD)
        self.assertEqual(self.script(b.host)[0], 0)
        self.works(web_auth.login(b.host, PASSWORD))
        self.assertEqual(self.script(self.board(NO_LOGIN).host)[0], 0)
        srv = http.server.HTTPServer(('127.0.0.1', 0), OpenBoard)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        try:
            code, out = self.script('127.0.0.1:%d' % srv.server_port)
        finally:
            srv.shutdown()
            srv.server_close()
        self.assertEqual(code, 1)
        self.assertNotIn('/restart', out)
        self.assertNotIn('/api/factory_reset', out)


class OpenBoard(http.server.BaseHTTPRequestHandler):
    """A board without the check."""
    def log_message(self, *args):
        pass

    def do_POST(self):
        self.rfile.read(int(self.headers['Content-Length'] or 0))
        self.send_response(200)
        self.send_header('Content-Length', '0')
        self.end_headers()

    do_DELETE = do_POST


class Factory(Case):
    def test_factory_password(self):
        self.factory('from the label')
        b = self.board()
        state = b.state()
        self.assertEqual((state['password_set'], state['removable']), (True, False))
        self.closed(b.host)
        self.refused('password_set', web_auth.claim, b.host, PASSWORD)
        s = web_auth.login(b.host, 'from the label')
        self.works(s)
        self.assertEqual(s.request('POST', '/api/auth/remove')[0], 409)
        self.assertEqual(s.reason, 'factory_password')
        # the user's own one replaces it
        self.assertEqual(change(s, PASSWORD)[0], 200)
        self.assertTrue(b.state()['removable'])
        b.stop()
        b = self.board()
        self.refused('wrong_password', web_auth.login, b.host, 'from the label')
        b.advance(2)
        s = web_auth.login(b.host, PASSWORD)
        # and it is back when that is removed
        self.assertEqual(s.request('POST', '/api/auth/remove')[0], 200)
        self.expired(s)
        self.closed(b.host)
        s = web_auth.login(b.host, 'from the label')
        # or erased with the power
        self.assertEqual(change(s, PASSWORD)[0], 200)
        b.stop()
        for _ in range(5):
            b = self.board()
            state = b.state()
            b.stop()
        self.assertEqual((state['password_set'], state['removable'], state['was_reset']),
                         (True, False, True))
        self.works(web_auth.login(self.board().host, 'from the label'))

    def test_unreadable(self):
        self.factory('from the label')
        os.remove(os.path.join(self.nvs, 'factory.auth_verifier'))
        b = self.board()
        self.assertTrue(b.state()['password_set'])
        self.closed(b.host)
        b.stop()
        # removing the user's password doesn't open the board then
        self.factory('from the label')
        b = self.board()
        s = web_auth.login(b.host, 'from the label')
        self.assertEqual(change(s, PASSWORD)[0], 200)
        self.write('factory.auth_salt', b'short')
        self.assertEqual(s.request('POST', '/api/auth/remove')[0], 200)
        self.closed(b.host)


class FakeBoard(http.server.BaseHTTPRequestHandler):
    """Someone in the network who answers for the board, without its password."""
    def log_message(self, *args):
        pass

    def do_POST(self):
        w, H, pad = web_auth, web_auth.H, web_auth.pad
        body = self.rfile.read(int(self.headers['Content-Length']))
        data = json.loads(body)
        if self.path == '/api/auth/start':
            c = type(self)
            c.A, (salt, vb) = bytes.fromhex(data['A']), w.make_verifier('a guess')
            v, b = w.n_of(vb), secrets.randbits(256)
            k = w.n_of(H(w.b_of(w.N), pad(w.b_of(w.G))))
            B = w.b_of((k * v + pow(w.G, b, w.N)) % w.N)
            u = w.n_of(H(pad(c.A), pad(B)))
            c.K = H(w.b_of(pow(w.n_of(c.A) * pow(v, u, w.N), b, w.N)))
            out = {'login': '00' * 8, 'salt': salt.hex(), 'B': B.hex()}
        else:
            out = {'sid': '00' * 16, 'M2': H(self.A, bytes.fromhex(data['M']), self.K).hex()}
        out = json.dumps(out).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(out)))
        self.end_headers()
        self.wfile.write(out)


class Impersonation(unittest.TestCase):
    def login(self, password):
        srv = http.server.HTTPServer(('127.0.0.1', 0), FakeBoard)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        try:
            return web_auth.login('127.0.0.1:%d' % srv.server_port, password)
        finally:
            srv.shutdown()
            srv.server_close()

    def test_fake_board(self):
        with self.assertRaisesRegex(RuntimeError, 'could not prove'):
            self.login(PASSWORD)
        self.login('a guess')  # the fake itself is right


def change(session, password):
    salt, v = web_auth.make_verifier(password)
    return session.request('POST', '/api/auth/password',
                           json.dumps({'salt': salt.hex(), 'verifier': v.hex()}).encode())


class Sessions(Case):
    def setUp(self):
        super().setUp()
        self.b = self.board()
        web_auth.claim(self.b.host, PASSWORD)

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
    build(NO_POWER, 'TEST_NO_POWER_RESET')
    build(NO_LOGIN, 'TEST_NO_LOGIN')
    print(f'built in {time.time() - start:.0f} s')
    unittest.main()
