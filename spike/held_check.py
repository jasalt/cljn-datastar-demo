"""What distinguishes transports: push from another thread, idle disconnect,
stop with held streams, restart in one JIT process, idle CPU. Run from the root:
python3 spike/held_check.py mhd"""
import os
import re
import socket
import sys
import time
from http.client import HTTPConnection
from subprocess import PIPE, Popen

PORT = 18091
name = sys.argv[1]


def req(path, body=True):
    c = HTTPConnection('127.0.0.1', PORT, timeout=10)
    c.request('GET', path)
    r = c.getresponse()
    return c, r, (r.read() if body else None)


def ended():
    c, r, b = req('/ended')
    c.close()
    return int(b)


def cpu(pid):
    with open(f'/proc/{pid}/stat') as f:
        fields = f.read().rsplit(')', 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / os.sysconf('SC_CLK_TCK')


def wait_for(pred, seconds=3):
    start = time.monotonic()
    while time.monotonic() - start < seconds:
        if pred():
            return round(time.monotonic() - start, 3)
        time.sleep(.01)
    return 'not detected'


def raw_get(path, rcvbuf=None):
    s = socket.socket()
    if rcvbuf:  # must precede connect to limit the advertised window
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
    s.settimeout(5)
    s.connect(('127.0.0.1', PORT))
    s.sendall(f'GET {path} HTTP/1.1\r\nHost: x\r\n\r\n'.encode())
    return s


def read_until(s, marker, seconds=3):
    data = b''
    s.settimeout(seconds)
    while marker not in data:
        chunk = s.recv(4096)
        if not chunk:
            break
        data += chunk
    return data


results = {}
with Popen(['spike/run', name, 'held'], stdin=PIPE, stdout=PIPE, text=True) as proc:
    def phase(label):
        line = proc.stdout.readline().strip()
        assert line == label, (line, label)

    def next_phase(label):
        print(file=proc.stdin, flush=True)
        phase(label)

    try:
        phase('ready 0')
        c, r, b = req('/events')
        assert r.status == 200 and b == b'data: first\n\ndata: second\n\n', b
        assert r.getheader('Content-Type') == 'text/event-stream'
        c.close()

        # 1. A thread other than the loop pushes into a held stream.
        # Each event carries the pusher's CLOCK_MONOTONIC time; compare on arrival.
        s = raw_get('/late')
        s.settimeout(5)
        data, delays = b'', []
        while b'later' not in data:
            chunk = s.recv(4096)
            if not chunk:
                break
            now = time.monotonic() * 1e6
            data += chunk
            stamps = re.findall(rb'data: at (\d+)\n\n', data)  # complete events only
            delays += [(now - int(t)) / 1000 for t in stamps[len(delays):]]
        assert b'data: now' in data and b'data: later' in data and len(delays) == 20, data
        delays.sort()
        results['push p50/max (ms)'] = f'{delays[10]:.2f}/{delays[-1]:.2f}'
        s.close()

        # 2. A client leaves a held stream that never writes.
        before = ended()
        s = raw_get('/idle')
        read_until(s, b':\n\n')
        s.close()
        results['idle disconnect (s)'] = wait_for(lambda: ended() > before)

        # 2b. The same, but the app writes a heartbeat: a write may reveal the loss.
        before = ended()
        s = raw_get('/beat')
        read_until(s, b':\n\n')
        s.close()
        results['disconnect seen by next write (s)'] = wait_for(lambda: ended() > before)

        # 2c. A client that never reads: does the stream's queue stay bounded?
        s = raw_get('/flood', rcvbuf=4096)
        def accepted():
            c, r, b = req('/flooded')
            c.close()
            return int(b)
        wait_for(lambda: accepted() >= 0, 10)
        n = accepted()
        results['non-reader accepted (MiB)'] = 'unbounded (64+)' if n >= 64 << 20 else round(n / 1048576, 1)
        s.close()

        # 3. Idle CPU with 200 held streams open.
        socks = []
        for _ in range(200):
            x = raw_get('/idle')
            head = read_until(x, b':\n\n')
            socks.append((x, b'chunked' in head.lower()))
        time.sleep(.5)
        c0, t0 = cpu(proc.pid), time.monotonic()
        time.sleep(3)
        results['idle CPU, 200 streams (%)'] = round((cpu(proc.pid) - c0) / (time.monotonic() - t0) * 100, 1)

        # 4. Stop while those streams are still held, then start again.
        next_phase('ready 1')
        # Each held stream must be released promptly. Ending the body (the chunked
        # terminator, or EOF for a close-delimited body) is a clean stop; a reset
        # or a chunked body cut short is abrupt; still open is a failure.
        clean = reset = 0
        deadline = time.monotonic() + 3
        for x, chunked in socks:
            data = b''
            x.settimeout(max(deadline - time.monotonic(), .01))
            try:
                while chunk := x.recv(4096):
                    data += chunk
            except TimeoutError:
                raise AssertionError('a held stream stayed open after stop')
            except OSError:
                reset += 1
            else:
                clean += data.endswith(b'0\r\n\r\n') or not chunked
            x.close()
        results['stop, 200 held'] = f'{clean} ended, {reset} reset, {200 - clean - reset} cut'
        c, r, b = req('/events')
        assert b == b'data: first\n\ndata: second\n\n'
        c.close()
        s = raw_get('/late')
        assert b'later' in read_until(s, b'later')
        s.close()
        next_phase('ready 2')
        c, r, b = req('/events')
        assert r.status == 200
        c.close()
        print(file=proc.stdin, flush=True)
        assert proc.wait(timeout=20) == 0
        results['restart x3'] = 'ok'
        print(name, ' '.join(f'{k}: {v};' for k, v in results.items()))
    finally:
        if proc.poll() is None:
            proc.kill()
