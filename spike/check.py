"""Exercise the JIT, not an AOT binary. Run from the repository root."""
import sys
from contextlib import ExitStack
from http.client import HTTPConnection
from subprocess import PIPE, Popen


def get(path, status, body):
    c = HTTPConnection('127.0.0.1', 18091, timeout=10)
    try:
        c.request('GET', path)
        r = c.getresponse()
        assert r.status == status, r.status
        assert r.getheader('Content-Type') == 'text/event-stream'
        assert r.chunked and r.read() == body
    finally:
        c.close()


with Popen(['spike/run', sys.argv[1], 'check'], stdin=PIPE, stdout=PIPE,
           text=True) as proc:
    def phase(name):
        line = proc.stdout.readline().strip()
        assert line == name, (line, name)

    try:
        phase('ready')
        with ExitStack() as stack:
            for _ in range(50):
                c = HTTPConnection('127.0.0.1', 18091, timeout=5)
                c.connect()
                stack.callback(c.close)
            get('/events', 200, b'data: first\n\ndata: second\n\n')
            get('/other', 404, b'missing')
            print(file=proc.stdin, flush=True)
            phase('redefined')
            get('/events', 200, b'data: changed\n\n')
        print(file=proc.stdin, flush=True)
        phase('restarted')
        get('/events', 200, b'data: changed\n\n')
        print(file=proc.stdin, flush=True)
        assert proc.wait(timeout=10) == 0
        print(sys.argv[1], 'passed')
    finally:
        if proc.poll() is None:
            proc.kill()
