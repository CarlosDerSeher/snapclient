#!/usr/bin/env python3
"""Does a board refuse changes from other websites? See README.md:

  python3 test/cross_site/cross_site.py HOST [--restart] [--factory-reset]
"""
import argparse
import http.client
import sys

# Requests that change nothing on a board without the check: names that don't
# exist, empty bodies.
NAME = 'cross_site_test'
REQUESTS = [
    ('POST', f'/post?param={NAME}&value=1', b''),
    ('DELETE', f'/delete?param={NAME}', b''),
    ('POST', '/api/ota/upload', b''),
    ('POST', '/api/dac/settings', b'{"%s": 1}' % NAME.encode()),
    ('POST', '/api/eq/settings', b'{"%s": 1}' % NAME.encode()),
    ('POST', '/api/pair', b'{"action": "%s"}' % NAME.encode()),
    ('POST', '/api/auth/claim', b''),
    ('POST', '/api/auth/password', b''),
    ('POST', '/api/auth/remove', b''),
]
RESTART = ('POST', '/restart', b'')
FACTORY_RESET = ('POST', '/api/factory_reset', b'')

NOT_BUILT_IN = (404, 405)


def send(host, method, path, body, headers):
    conn = http.client.HTTPConnection(host, timeout=10)
    try:
        conn.request(method, path, body, headers)
        resp = conn.getresponse()
        resp.read()
        return resp.status
    except (OSError, http.client.HTTPException) as e:
        return f'no answer ({e})'
    finally:
        conn.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('host', help='address of the board: IP or .local name, with :port if not 80')
    ap.add_argument('--restart', action='store_true',
                    help='also try /restart: a board without the check restarts')
    ap.add_argument('--factory-reset', action='store_true',
                    help='also try /api/factory_reset: a board without the check ERASES ALL SETTINGS')
    args = ap.parse_args()
    host, failed = args.host, 0

    def check(what, request, headers, good):
        nonlocal failed
        method, path, body = request
        status = send(host, method, path, body, headers)
        # The answer to an address that isn't there can get lost: the web server closes the
        # connection without reading the body. Not for the two that would do something.
        for _ in range(3):
            if isinstance(status, int) or request in (RESTART, FACTORY_RESET):
                break
            status = send(host, method, path, body, headers)
        if status in NOT_BUILT_IN and request is not REQUESTS[0]:
            result = 'skipped, not in this firmware'
        elif good(status):
            result = 'ok'
        else:
            result = 'FAILED'
            failed += 1
        print(f'{result:8} {status}  {method} {path.split("?")[0]}  {what}')
        return result != 'FAILED'

    # What must keep working. 401: a password is set, 400: there is no such name.
    allowed = lambda status: status in (200, 400, 401)
    check('without Origin (scripts, apps)', REQUESTS[0], {}, allowed)
    check("from the board's own page", REQUESTS[0], {'Origin': 'http://' + host}, allowed)

    others = [('from another website', {'Origin': 'http://other.example'}),
              ('from a page without an address', {'Origin': 'null'}),
              ('from a website whose name points to the board (DNS rebinding)',
               {'Origin': 'http://other.example', 'Host': 'other.example'})]
    requests = (REQUESTS + [RESTART] * args.restart + [FACTORY_RESET] * args.factory_reset)
    for request in requests:
        for what, headers in others:
            if not check(what, request, headers, lambda status: status == 403) and \
                    request in (RESTART, FACTORY_RESET):
                print('stopped: the board did it')
                break
        else:
            continue
        break

    print('FAILED: %d' % failed if failed else 'all refused')
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
