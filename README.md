# ClojureNative × Datastar

An HTTP/1.1 server with Ring-like handlers and Datastar SSE streams. The browser sends the delay as a Datastar signal. The server sends 13 HTML patches, one per letter or punctuation mark, then closes the stream. A shared click counter is broadcast to every open tab over long-lived streams.

## Run (Linux)

Install ClojureNative (`jank` on PATH), Bash, pkg-config and libevent 2.1 development files (`libevent-devel` on Fedora, `libevent-dev` on Debian). Check `pkg-config --modversion libevent`. From this directory:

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

The binary links libevent dynamically. For Nix, set `PKG_CONFIG_PATH="$(nix build --no-link --print-out-paths nixpkgs#libevent.dev)/lib/pkgconfig"` and export it. Without a flake registry, use `nix build --no-link --print-out-paths --impure --expr 'with import <nixpkgs-path> {}; libevent.dev'` instead. Override the compiler with `JANK=/path/to/jank` and optimization with `OPT=2`. Remove `target/native-cache` to reset the module cache.

If a binary exits with `symbol lookup error ... GLIBC_PRIVATE`, its loader and libc come from different glibc builds (seen with a Nix-built jank on Fedora). List the glibc and libstdc++ directories that `ldd "$JANK"` shows in `RUNTIME_LIBS`, colon-separated, and rebuild.

With Leiningen, `lein compile` builds `target/cljn-datastar-demo` through lein-jank; `jank-build.bb` adds `src/` and libevent via pkg-config.

## REPL

Run `./build repl` instead of starting the binary. It sets the same native include and link paths and compiles definitions eagerly.

```clojure
(require '[demo.http :as http] '[demo.core :as app])
(def handler app/handler)
(def stop (http/run-server #'handler {:port 8080}))
;; Visit /, then redefine the Var and refresh:
(defn handler [_] {:status 200 :body "Hello from the REPL"})
(stop)
```

Stop from the REPL, not inside a handler. The stop function waits for workers to finish. Passing `#'handler` picks up changes on subsequent requests; existing streams keep their callbacks. For a CLI process use `:join? true` to block until SIGINT/SIGTERM.

## Test

```sh
./test/run
python3 test/repl.py   # real REPL, concurrent greetings, redefine, stop and rebind (18091)
python3 test/load.py   # Linux, port 8080, allow >2,000 file descriptors per process
```

Requires Python 3 and free loopback ports 7331, 8080 and 18081. If `datastar-sdk-tests` is on `PATH`, in `~/go/bin` or set as `DATASTAR_SDK_TESTS`, the run ends with Datastar's cross-SDK golden suite against `test/demo/sdk.jank`; install it with `go install github.com/starfederation/datastar/sdk/tests/cmd/datastar-sdk-tests@latest`. `./build test` runs the `clojure.test` unit tests in `test/demo/unit.jank` under the JIT. Other tests cover signal decoding, exact event bytes, cancellation, HTTP mapping, error responses, incremental delivery, a concurrent request, repeated disconnects and shutdown. The browser check above is separate.

## Design

- `src/demo/core.jank` routes with a `routes` map of path to method to handler Var: `GET /` (and `HEAD`), `GET`/`POST /hello-world`, `GET /counter` and `POST /counter/inc`. Unknown paths give 404, other methods on a known path 405 with `Allow`. Missing delay defaults to 100 ms. Invalid signals return 400 before streaming starts. Counter streams are kept in an atom and get an SSE comment every 15 s, so that writes to a vanished client eventually fail. A click increments and enqueues under `http/locking`, so concurrent clicks arrive in order.
- `src/demo/html.jank` renders Hiccup-style vectors (`[:div#id.class {:attr v} & children]`) and escapes text and attribute values; `h/raw` inserts trusted markup. It is a ~50-line subset rather than Hiccup or Chassis, which depend on JVM protocols and types.
- `src/demo/datastar.jank` follows the [datastar-clojure Hello World example](https://github.com/starfederation/datastar-clojure/tree/6326a636a6e087e90179ff21e89772482c10dc07/examples/hello-world). It ports the SDK's event API: `patch-elements!`, `patch-elements-seq!`, `remove-element!`, `patch-signals!`, `execute-script!`, `console-log!`, `console-error!`, `redirect!`, all options, `id`/`retry`, action helpers and `read-signals` (query for GET/DELETE, body otherwise). Script attributes and bodies are inserted verbatim, as in the SDK; the console and redirect helpers JSON-escape their argument.
- `src/demo/http.jank` converts requests to maps and accepts `{:status ... :headers ... :body ...}`. `:status` defaults to 200; a header value may be a vector, sent as repeated fields. Body is a string, a seq of strings, nil, or `(http/stream {:on-open f :on-close g :on-exception h})`; `d*/->sse-response` builds one, with the SDK's `:status`, `:headers` and callback options. Requests carry the Ring keys `:server-port`, `:server-name`, `:remote-addr`, `:scheme`, `:uri` (raw path), `:protocol` and `:query-string`. Request headers use lowercase keys, with repeats joined by `, `. `:query-params` and, for URL-encoded bodies, `:form-params` are separate; repeated names give a vector.
- `src/demo/server.hpp` keeps sockets on one libevent loop. `:threads` (default 4) controls the registered application workers, not the connection count. `:max-streams` (default 2048) limits open streams; excess streams get 503 and `Retry-After: 1`. Requests are limited to 1 MiB bodies and 64 KiB headers. New work can also get 503 under queue pressure.
- `on-open` may return without closing. Call `(sse bytes)` from any thread to enqueue, `(sse)` to finish, or `http/after!` to schedule one pending continuation per stream. Sends, closes and `after!` deadlines wake the loop through an eventfd and a libevent timer; libevent's close callback reports clients that leave, including idle streams. `on-close` runs on a worker after the active callback returns. Stop producing on a false send: the stream is closed or the pending plus transport-buffered data exceeded 1 MiB. A successful send means queued, not delivered.
- This is a loopback demo. Blocking handlers still occupy workers and can delay shutdown. Browsers also limit concurrent HTTP/1.1 connections to one origin; a TLS reverse proxy such as Caddy can serve HTTP/2 to browsers.

See the [libevent decision and measurements](docs/libevent.md) and [runnable transport comparison](spike/README.md). The previous server is tagged `blocking-httplib`.
