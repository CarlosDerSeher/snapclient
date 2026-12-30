#!/usr/bin/env python3
"""Work on the web UI without flashing.

  tools/webui_dev.py BOARD [-p PORT]     BOARD: IP address or name, e.g. snapclient.local

Then open http://localhost:8000/. The pages come from components/ui_http_server/html,
so a reload shows an edit. All other requests go to the board, which has to run a
firmware that fits the pages. The login works as on the board, with its password.
Only this PC can reach the server. Needs nothing but Python.
"""
import argparse
import gzip
import http.client
import http.server
import os
import subprocess
import sys
import tempfile
import threading

UI = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'components', 'ui_http_server')
HTML = os.path.join(UI, 'html')
TYPES = {'.html': 'text/html', '.js': 'application/javascript', '.css': 'text/css',
         '.svg': 'image/svg+xml'}
# belong to one connection, not to the request
HOP = {'connection', 'keep-alive', 'proxy-connection', 'transfer-encoding', 'upgrade', 'te',
       'trailer'}
CHUNK = 16 * 1024


def noble():
    """noble.js, made from the vendored files as in the build"""
    with tempfile.TemporaryDirectory() as d:
        out = os.path.join(d, 'noble.js.gz')
        subprocess.run([sys.executable, os.path.join(UI, 'third_party', 'bundle_noble.py'), out],
                       check=True)
        with open(out, 'rb') as f:
            return gzip.decompress(f.read())


class Handler(http.server.BaseHTTPRequestHandler):
    # HTTP/1.0 to the browser: one request per connection, its end is the end of the answer

    def handle_request(self):
        # no other name, so that no website can get here over DNS rebinding
        if self.headers.get('Host') not in self.server.hosts:
            self.send_error(403, 'open this as http://localhost')
            return
        name = self.path.split('?')[0][1:] or 'index.html'
        if self.command == 'GET' and name == 'noble.js':
            self.send_page(noble(), '.js')
        elif self.command == 'GET' and name in os.listdir(HTML):
            with open(os.path.join(HTML, name), 'rb') as f:
                self.send_page(f.read(), os.path.splitext(name)[1])
        else:
            self.forward()

    do_GET = do_POST = do_DELETE = do_OPTIONS = handle_request

    def send_page(self, data, ext):
        self.send_response(200)
        self.send_header('Content-Type', TYPES.get(ext, 'application/octet-stream') +
                         '; charset=utf-8')
        self.send_header('Content-Length', str(len(data)))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        self.wfile.write(data)

    def forward(self):
        board = self.server.board
        left = int(self.headers.get('Content-Length') or 0)
        with self.server.slots:
            conn = http.client.HTTPConnection(board, timeout=30)
            try:
                conn.putrequest(self.command, self.path, skip_host=True, skip_accept_encoding=True)
                conn.putheader('Host', board)
                for k, v in self.headers.items():
                    if k.lower() == 'origin' and v.partition('://')[2] in self.server.hosts:
                        v = 'http://' + board  # another site stays visible, the board refuses it
                    if k.lower() not in HOP | {'host'}:
                        conn.putheader(k, v)
                conn.putheader('Connection', 'close')
                conn.endheaders()
                refused = False
                while left > 0:
                    data = self.rfile.read(min(left, CHUNK))
                    if not data:
                        return  # the browser gave up
                    left -= len(data)
                    if not refused:
                        try:
                            conn.send(data)
                        except (BrokenPipeError, ConnectionResetError):
                            refused = True  # the board may have answered before the end
                resp = conn.getresponse()
                self.send_response(resp.status, resp.reason)
                for k, v in resp.getheaders():
                    if k.lower() not in HOP | {'date', 'server'}:
                        self.send_header(k, v)
                self.end_headers()
                while data := resp.read(CHUNK):
                    self.wfile.write(data)
            except (OSError, http.client.HTTPException) as e:
                # just close: for the page this is a lost connection, as without this server
                self.log_error('%s %s: %s', self.command, self.path, e or type(e).__name__)
            finally:
                conn.close()


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('board', help='IP address or name of the board')
    p.add_argument('-p', '--port', type=int, default=8000)
    a = p.parse_args()
    server = Server(('127.0.0.1', a.port), Handler)
    server.board = a.board.removeprefix('http://').rstrip('/')
    server.hosts = {f'localhost:{a.port}', f'127.0.0.1:{a.port}'}
    server.slots = threading.Semaphore(4)  # the board keeps only a few connections
    print(f'http://localhost:{a.port}/ -> board {server.board}, Ctrl-C stops', flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == '__main__':
    main()
