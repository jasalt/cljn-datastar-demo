"""Exercise the real REPL and worker callbacks, not a compiled test handler."""
from concurrent.futures import ThreadPoolExecutor
from http.client import HTTPConnection
from subprocess import Popen, PIPE
from time import sleep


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

    try:
        evaluate("(require '[demo.core :as app] '[demo.http :as http])")
        evaluate('(def handler app/handler)')
        start = "(def stop (http/run-server #'handler {:port 18091}))"
        evaluate(start)
        with ThreadPoolExecutor(12) as clients:
            jobs = [clients.submit(expect, b'Hello, world!</div>\n\n', '') for _ in range(12)]
            for job in jobs:
                job.result()
        evaluate('(defn handler [_] {:status 200 :body "changed"})')
        expect(b'changed')
        evaluate('(stop)')
        evaluate('(defn handler [_] {:status 200 :body "rebound"})')
        evaluate(start)
        expect(b'rebound')
        evaluate('(stop)')
        repl.stdin.close()
        assert repl.wait(timeout=10) == 0
    finally:
        if repl.poll() is None:
            repl.kill()
print('REPL reload and restart passed')
