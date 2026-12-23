"""Exercise the compiled demo over real HTTP/1.1 connections."""
import socket
from contextlib import ExitStack, contextmanager
from http.client import HTTPConnection
from subprocess import Popen
from time import monotonic, sleep
from urllib.parse import urlencode


@contextmanager
def server(name, port):
    with Popen([f'target/{name}']) as proc:
        try:
            for _ in range(100):
                assert proc.poll() is None, f'{name} exited during startup'
                try:
                    conn = HTTPConnection('127.0.0.1', port, timeout=4)
                    conn.connect()
                    conn.close()
                    break
                except ConnectionRefusedError:
                    sleep(.05)
            else:
                raise TimeoutError('server did not start')
            yield port
        finally:
            proc.terminate()
            try:
                assert proc.wait(timeout=8) == 0
            finally:
                if proc.poll() is None:
                    proc.kill()


@contextmanager
def request(port, path, status=200, method='GET', body=None):
    conn = HTTPConnection('127.0.0.1', port, timeout=4)
    try:
        conn.request(method, path, body, {'Accept-Encoding': 'gzip', 'X-Test': 'yes'})
        with conn.getresponse() as res:
            assert res.version == 11 and res.status == status, (path, res.status)
            yield res
    finally:
        conn.close()


def endpoint(signals):
    return '/hello-world?' + urlencode({'datastar': signals})


with server('core', 8080) as port:
    for path in ['/missing', '/hello-world/']:
        with request(port, path, 404):
            pass
    with request(port, '/counter/inc', 405) as res:
        assert res.getheader('Allow') == 'POST'
    with request(port, '/', 405, method='DELETE') as res:
        assert res.getheader('Allow') == 'GET, HEAD'
    with request(port, '/', method='HEAD') as res:
        assert res.getheader('Content-Type').startswith('text/html') and res.read() == b''
    with request(port, '/hello-world', method='HEAD') as res:
        assert res.getheader('Content-Type') == 'text/event-stream' and res.read() == b''
    for raw in ['{', '[]', '{"delay":-1}', '{"delay":501}', '{"delay":"50"}', '{"delay":0.5}']:
        with request(port, endpoint(raw), 400) as res:
            assert res.getheader('Content-Type') == 'text/plain'
    for _ in range(2):
        with request(port, '/hello-world') as res:
            assert res.getheader('Content-Type') == 'text/event-stream'
            assert res.getheader('Transfer-Encoding') == 'chunked'
            assert res.getheader('Cache-Control') == 'no-cache'
            assert not res.getheader('Content-Encoding')
            assert res.readline() == b'event: datastar-patch-elements\n'
            start = monotonic()
            with request(port, '/') as home:
                assert b'data-bind:delay' in home.read()
            data = res.read()
            assert monotonic() - start > .5, 'events were buffered'
            assert data.count(b'data: elements ') == 13
            assert data.endswith(b'Hello, world!</div>\n\n')
    # More timers than workers: even while waiting for the second letter,
    # all first letters and an unrelated response must be served promptly.
    with ExitStack() as stack:
        start = monotonic()
        for _ in range(10):
            res = stack.enter_context(request(port, endpoint('{"delay":500}')))
            assert res.readline().startswith(b'event: ')
        with request(port, '/') as res:
            res.read()
        assert monotonic() - start < 1
    # More disconnects than workers: leaked producers would stall the next GET.
    for _ in range(12):
        with request(port, endpoint('{"delay":500}')) as res:
            assert res.readline().startswith(b'event: ')
    with request(port, endpoint('{"delay":0}')) as res:
        assert res.read().count(b'data: elements ') == 13
    # HTTP/1.0 streams end by closing the connection, even if keep-alive was requested.
    for extra in ['', 'Connection: keep-alive\r\n']:
        with socket.create_connection(('127.0.0.1', port), timeout=4) as raw:
            raw.sendall(f'GET {endpoint("{\"delay\":0}")} HTTP/1.0\r\n{extra}\r\n'.encode())
            with raw.makefile('rb') as f:
                head, _, data = f.read().partition(b'\r\n\r\n')
        assert b'keep-alive' not in head and b'Content-Length' not in head, head
        assert data.count(b'data: elements ') == 13, data
    # Non-GET Datastar actions send signals in the body.
    with request(port, '/hello-world', method='POST', body='{"delay":0}') as res:
        assert res.read().count(b'data: elements ') == 13
    with request(port, '/hello-world', 400, method='POST', body='{"delay":900}'):
        pass
    # Clicks are broadcast to every open counter stream.
    with request(port, '/counter') as a, request(port, '/counter') as b:
        for res in (a, b):
            assert res.readline() == b'event: datastar-patch-elements\n'
            first = res.readline()
            res.readline()
            assert res.readline() == b': keepalive\n'
            res.readline()
        n = int(first.split(b'>')[1].split(b'<')[0])
        with request(port, '/counter/inc', 204, method='POST'):
            pass
        for res in (a, b):
            assert res.readline() == b'event: datastar-patch-elements\n'
            assert res.readline() == b'data: elements <span id="count">%d</span>\n' % (n + 1)

# SIGTERM ends open streams promptly instead of waiting for them.
with Popen(['target/core']) as proc:
    for _ in range(100):
        try:
            conn = HTTPConnection('127.0.0.1', 8080, timeout=4)
            conn.request('GET', endpoint('{"delay":500}'))
            res = conn.getresponse()
            break
        except ConnectionRefusedError:
            sleep(.05)
    assert res.readline().startswith(b'event: ')
    start = monotonic()
    proc.terminate()
    assert proc.wait(timeout=8) == 0
    assert monotonic() - start < 1.5, monotonic() - start
    assert res.read().count(b'data: elements ') < 13
    conn.close()
print('HTTP integration tests passed')
