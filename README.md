# ClojureNative × Datastar

An HTTP/1.1 server with Ring-like handlers and Datastar SSE streams. The browser sends the delay as a Datastar signal. The server sends 13 HTML patches, one per letter or punctuation mark, then closes the stream. A shared click counter is broadcast to every open tab over long-lived streams.

## Run (Linux)

Install ClojureNative (`jank` on PATH), Bash, curl, sha256sum and unzip. From this directory:

```sh
./build
./target/core
```

Open <http://127.0.0.1:8080/> and click **Stream greeting**. Change the delay (0–500 ms) and repeat. Open a second tab and click **Shared clicks** to watch both update. The browser loads Datastar v1.0.5 from jsDelivr. No JS build is needed. Stop with Ctrl+C.

To inspect the stream without the frontend:

```sh
curl --http1.1 -iN -G --data-urlencode 'datastar={"delay":150}' \
  http://127.0.0.1:8080/hello-world
```

`./build` downloads and verifies [cpp-httplib-sys](https://github.com/clojurenative/commons/tree/main/cpp-httplib-sys) 2026.10-1 from Clojars and uses its bundled cpp-httplib 0.56.0 header directly. Set `HTTPLIB_DIR` to an existing directory containing the full `httplib.h` to build offline. Override the compiler with `JANK=/path/to/jank` and optimization with `OPT=2`. Remove `target/` to reset build artifacts.

Alternatively, `lein compile --name lein-demo` uses the commons native build via lein-jank. Run `target/lein-demo` with the resulting `libcpp-httplib` and its dependencies on the dynamic loader path. This route needs the commons build tools (including Babashka and CMake), OpenSSL development headers visible to jank, and compatible system libraries. Prefer the direct build if mixing Nix and host tools.

## Test

```sh
./test/run
```

Requires Python 3 and free loopback ports 7331, 8080 and 18081. If `datastar-sdk-tests` is on `PATH`, in `~/go/bin` or set as `DATASTAR_SDK_TESTS`, the run ends with Datastar's cross-SDK golden suite against `test/demo/sdk.jank`; install it with `go install github.com/starfederation/datastar/sdk/tests/cmd/datastar-sdk-tests@latest`. Other tests cover signal decoding, exact event bytes, cancellation, HTTP mapping, error responses, incremental delivery, a concurrent request, repeated disconnects and shutdown. The browser check above is separate.

## Design

- `src/demo/core.jank` routes `GET /` (and `HEAD`), `GET`/`POST /hello-world`, `GET /counter` and `POST /counter/inc`. Missing delay defaults to 100 ms. Invalid signals return 400 before streaming starts. Counter streams are kept in an atom and written from the request thread that handles a click.
- `src/demo/datastar.jank` follows the [datastar-clojure Hello World example](https://github.com/starfederation/datastar-clojure/tree/6326a636a6e087e90179ff21e89772482c10dc07/examples/hello-world). It ports the SDK's event API: `patch-elements!`, `patch-elements-seq!`, `remove-element!`, `patch-signals!`, `execute-script!`, `console-log!`, `console-error!`, `redirect!`, all options, `id`/`retry`, action helpers and `read-signals` (query for GET/DELETE, body otherwise). Script attributes and bodies are inserted verbatim, as in the SDK; the console and redirect helpers JSON-escape their argument.
- `src/demo/http.jank` converts requests to maps and accepts `{:status ... :headers ... :body ...}`. Body is a string or `(http/stream {:on-open f :on-close g})`; `d*/->sse-response` builds one. Headers use lowercase keys, with repeats joined by `, `. `:query-params` and, for URL-encoded bodies, `:form-params` are separate; repeated names give a vector.
- `src/demo/server.hpp` owns httplib callbacks, GC registration and rooting, and the stream lifecycle. As in the SDK, a stream stays open after `on-open` returns, until `close-sse!`, a disconnect or shutdown, and then `on-close` runs. The generator `sse` may be kept and called from any thread: the owning worker writes directly, and other threads queue under a mutex for the worker to drain in order. Sends return false once the stream is closed, the client left, the server is stopping or more than 1 MiB is pending. Idle streams check for disconnects every 200 ms.
- Each open stream still holds a worker. `run-server` takes `:threads` (default 8), workers kept for ordinary requests, and `:max-streams` (default 32), extra workers for streams; beyond that stream responses get 503 with `Retry-After`. SIGINT/SIGTERM closes open streams within about 200 ms. This is a demo, not a high-fan-out server: thousands of streams need an event-driven server.

## Limits of the blocking server

See the [REPL transport comparison](spike/README.md) for separate, runnable libevent, RESTinio and Boost.Beast experiments.

The tag `blocking-httplib` marks this design. cpp-httplib dedicates a blocking worker to each connection, with no event-loop mode, so:

- Each open stream holds a worker until it closes.
- Idle keep-alive connections hold a worker too, for up to 5 s. Once every worker is held, the next request waits; with 5 workers and 20 idle clients it took 5.1 s.
- Browsers allow 6 HTTP/1.1 connections per site, shared by all tabs, so a few tabs with open streams can stall a browser's other requests.

A reverse proxy fixes the last two. Behind Caddy 2.11 with a plain `reverse_proxy 127.0.0.1:8080`, 20 idle clients added no delay, events arrived unbuffered, 503s passed through, and browsers can use HTTP/2. It does not change the stream limit, since each stream keeps one backend connection open. Caddy logs a harmless warning when a client leaves mid-stream.
