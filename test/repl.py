"""Exercise the real REPL and worker callbacks, not a compiled test handler."""
from concurrent.futures import ThreadPoolExecutor
from http.client import HTTPConnection
from pathlib import Path
from subprocess import Popen, PIPE, run
from time import sleep


Path('target/loaded').unlink(missing_ok=True)
with Popen(['./build', 'repl'], stdin=PIPE, text=True) as repl:
    def evaluate(form):
        print(form, file=repl.stdin, flush=True)

    def expect(body, query='?datastar=%7B%22delay%22:0%7D'):
        for _ in range(300):
            assert repl.poll() is None, repl.returncode
            c = HTTPConnection('127.0.0.1', 18091, timeout=5)
            try:
                c.request('GET', '/hello-world' + query)
                if c.getresponse().read().endswith(body):
                    return
            except ConnectionRefusedError:
                pass
            finally:
                c.close()
            sleep(.1)
        raise AssertionError(body)

    def pipes():
        """Open pipe ends in the REPL process; each running server adds some."""
        proc = Path(f'/proc/{repl.pid}/fd')
        if not proc.exists():
            out = run(['/usr/sbin/lsof', '-nP', '-a', '-p', str(repl.pid), '-d', '0-9999'],
                      stdout=PIPE, text=True).stdout
            assert out, 'lsof listed nothing'
            return sum(' PIPE ' in line for line in out.splitlines())
        count = 0
        for fd in proc.iterdir():
            try:
                count += str(fd.readlink()).startswith('pipe:')
            except FileNotFoundError:
                pass
        return count

    def wait_for(done, message):
        for _ in range(200):
            assert repl.poll() is None, repl.returncode
            if done():
                return
            sleep(.1)
        raise AssertionError(message)

    try:
        evaluate("(require '[demo.core :as app] '[cljn-datastar.http :as http])")
        evaluate('(def handler app/handler)')
        evaluate('(spit "target/loaded" "yes")')
        wait_for(Path('target/loaded').exists, 'namespaces did not load')
        idle = pipes()
        start = "(def stop (http/run-server #'handler {:port 18091}))"
        evaluate(start)
        with ThreadPoolExecutor(12) as clients:
            jobs = [clients.submit(expect, b'Hello, world!</div>\n\n', '') for _ in range(12)]
            for job in jobs:
                job.result()
        assert pipes() > idle, 'a running server should hold its wakeup pipe'
        evaluate('(defn handler [_] {:status 200 :body "changed"})')
        expect(b'changed')
        evaluate('(stop)')
        evaluate('(defn handler [_] {:status 200 :body "rebound"})')
        evaluate(start)
        expect(b'rebound')
        evaluate('(stop)')
        # A callback that outlives stop runs on a detached worker. Once it returns,
        # nothing may keep its exchange, and so the server's pipe, alive.
        wait_for(lambda: pipes() == idle, 'pipe left open by a normal stop')
        evaluate('(def returned (promise))')
        evaluate('(defn handler [_] {:status 200 :body (http/stream {:on-open '
                 '(fn [sse] (sse "held") (cpp/jank.runtime.sleep 9000)) '
                 ':on-close (fn [_] (deliver returned true))})})')
        evaluate(start)
        wait_for(lambda: pipes() > idle, 'server did not start')
        c = HTTPConnection('127.0.0.1', 18091, timeout=5)
        c.request('GET', '/')
        assert c.getresponse().read(4) == b'held'
        evaluate('(stop)')
        evaluate('(spit "target/stopped" (str (realized? returned)))')
        evaluate('@returned')
        wait_for(lambda: pipes() == idle, 'a detached worker leaked its exchange')
        c.close()
        assert Path('target/stopped').read_text() == 'false', 'the callback did not outlive stop'
        repl.stdin.close()
        assert repl.wait(timeout=10) == 0
    finally:
        if repl.poll() is None:
            repl.kill()
print('REPL reload and restart passed')
