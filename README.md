# ClojureNative × Datastar

A demo of [cljn-datastar](https://github.com/jasalt/cljn-datastar), a Datastar SDK and libevent HTTP server for ClojureNative. The browser sends the delay as a Datastar signal. The server sends 13 HTML patches, one per letter or punctuation mark, then closes the stream. A shared click counter is broadcast to every open tab over long-lived streams.

## Run (Linux, macOS)

With Nix, the library's dev shell has everything:

```sh
nix develop github:jasalt/cljn-datastar
./build && ./target/core
```

Otherwise install Git, ClojureNative (`jank` on PATH), Bash, pkg-config and libevent 2.1 development files (`libevent-devel` on Fedora, `libevent-dev` on Debian). Check `pkg-config --modversion libevent`. `./build` fetches the library commit pinned in `deps.sh` into `deps/`; set `CLJN_DATASTAR=../cljn-datastar` to use a local checkout. From this directory:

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

The binary links libevent dynamically. For Nix without that dev shell, set `PKG_CONFIG_PATH="$(nix build --no-link --print-out-paths nixpkgs#libevent.dev)/lib/pkgconfig"` and export it. Without a flake registry, use `nix build --no-link --print-out-paths --impure --expr 'with import <nixpkgs-path> {}; libevent.dev'` instead. Override the compiler with `JANK=/path/to/jank` and optimization with `OPT=2`. Remove `target/native-cache` to reset the module cache.

If a binary exits with `symbol lookup error ... GLIBC_PRIVATE`, its loader and libc come from different glibc builds (seen with a Nix-built jank on Fedora). List the glibc and libstdc++ directories that `ldd "$JANK"` shows in `RUNTIME_LIBS`, colon-separated, and rebuild.

With Leiningen, run `./deps.sh` once; then `lein compile` builds `target/cljn-datastar-demo` through lein-jank; `jank-build.bb` adds the library's headers and libevent via pkg-config.

## REPL

Run `./build repl` instead of starting the binary. It sets the same native include and link paths and compiles definitions eagerly.

```clojure
(require '[cljn-datastar.http :as http] '[demo.core :as app])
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

Requires Python 3 and free loopback ports 8080 and 18091. These tests cover the demo: routes, signal validation, incremental delivery, cancellation, the shared counter and shutdown. The server and SDK tests, including Datastar's cross-SDK suite, are in [cljn-datastar](https://github.com/jasalt/cljn-datastar).

## Design

- `src/demo/core.jank` routes with a `routes` map of path to method to handler Var: `GET /` (and `HEAD`), `GET`/`POST /hello-world`, `GET /counter` and `POST /counter/inc`. Unknown paths give 404, other methods on a known path 405 with `Allow`. Missing delay defaults to 100 ms. Invalid signals return 400 before streaming starts. Counter streams are kept in an atom and get an SSE comment every 15 s, so that writes to a vanished client eventually fail. A click increments and enqueues under `http/locking`, so concurrent clicks arrive in order.
- The rest is [cljn-datastar](https://github.com/jasalt/cljn-datastar): [`core`](https://github.com/jasalt/cljn-datastar/blob/master/src/cljn_datastar/core.jank) (Datastar events), [`http`](https://github.com/jasalt/cljn-datastar/blob/master/src/cljn_datastar/http.jank) (Ring-like server and streams), [`html`](https://github.com/jasalt/cljn-datastar/blob/master/src/cljn_datastar/html.jank) (Hiccup-style rendering) and [`server.hpp`](https://github.com/jasalt/cljn-datastar/blob/master/src/cljn_datastar/server.hpp) (the libevent loop).
- This is a loopback demo. Blocking handlers still occupy workers and can delay shutdown. Browsers also limit concurrent HTTP/1.1 connections to one origin; a TLS reverse proxy such as Caddy can serve HTTP/2 to browsers.

See the [libevent decision and measurements](docs/libevent.md) and [runnable transport comparison](spike/README.md). The previous server is tagged `blocking-httplib`.

## License

[MIT](LICENSE), the same as [cljn-datastar](https://github.com/jasalt/cljn-datastar)
and [datastar-clojure](https://github.com/starfederation/datastar-clojure), whose
Hello World example this demo follows. Its copyright notice is included.
