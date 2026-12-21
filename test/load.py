"""Linux acceptance check: python3 test/load.py (requires >2000 fds)."""
import asyncio
import re
from pathlib import Path
from time import monotonic

N = 1000


def stats(pid):
    info = Path(f'/proc/{pid}/status').read_text()
    return tuple(int(re.search(key + r':\s+(\d+)', info)[1])
                 for key in ('Threads', 'VmRSS'))


async def connect(path='/', method='GET'):
    reader, writer = await asyncio.open_connection('127.0.0.1', 8080)
    writer.write(f'{method} {path} HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n'.encode())
    headers = await reader.readuntil(b'\r\n\r\n')
    assert headers.startswith(b'HTTP/1.1 ' + (b'204' if method == 'POST' else b'200')), headers
    if path == '/':
        length = re.search(rb'Content-Length: (\d+)', headers, re.I)
        await reader.readexactly(int(length[1]))
    return reader, writer


async def count(reader, n):
    line = await reader.readuntil(b'</span>\n\n')
    assert line.endswith(b'<span id="count">%d</span>\n\n' % n), line


async def exercise(pid):
    clients = []
    for _ in range(100):
        try:
            _, writer = await connect()
            writer.close()
            break
        except ConnectionRefusedError:
            await asyncio.sleep(.05)
    else:
        raise RuntimeError('startup timed out')
    threads, rss = stats(pid)
    print('baseline:', threads, 'threads,', rss, 'KiB')
    for path in ('/', '/counter'):
        for _ in range(N // 50):
            clients.extend(await asyncio.gather(*(connect(path) for _ in range(50))))
        if path == '/counter':
            await asyncio.gather(*(count(r, 0) for r, _ in clients[N:]))
        now, current = stats(pid)
        print(path, now, 'threads,', current, 'KiB;', (current-rss)/N, 'KiB/connection (RSS delta)')
        assert now == threads
        rss = current
        start = monotonic()
        _, writer = await connect()
        writer.close()
        elapsed = monotonic() - start
        print('ordinary GET:', round(elapsed*1000, 1), 'ms')
        assert elapsed < .5
    clicks = await asyncio.gather(*(connect('/counter/inc', 'POST') for _ in range(5)))
    for _, writer in clicks:
        writer.close()
    for n in range(1, 6):
        await asyncio.gather(*(count(r, n) for r, _ in clients[N:]))
    assert stats(pid)[0] == threads
    return clients


async def main():
    proc = await asyncio.create_subprocess_exec('target/core')
    try:
        clients = await asyncio.wait_for(exercise(proc.pid), 45)
        start = monotonic()
        proc.terminate()
        assert await asyncio.wait_for(proc.wait(), 3) == 0
        print('shutdown with clients open:', round((monotonic()-start)*1000, 1), 'ms')
        for _, writer in clients:
            writer.close()
    finally:
        if proc.returncode is None:
            proc.kill()
            await proc.wait()


asyncio.run(main())
