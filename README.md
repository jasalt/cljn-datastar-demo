# ClojureNative × Datastar

An HTTP/1.1 server with Ring-like handlers and a finite SSE stream. The browser sends the delay as a Datastar signal. The server sends 13 HTML patches, one per letter or punctuation mark, then closes the stream.

## Run (Linux)

Install ClojureNative (`jank` on PATH), Bash, curl, sha256sum and unzip. From this directory:

```sh
./build
./target/core
```

Open <http://127.0.0.1:8080/> and click **Stream greeting**. Change the delay (0–500 ms) and repeat. The browser loads Datastar v1.0.5 from jsDelivr. No JS build is needed. Stop with Ctrl+C.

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

Requires Python 3 and free loopback ports 8080 and 18081. Tests cover signal decoding, exact event bytes, cancellation, HTTP mapping, error responses, incremental delivery, a concurrent request, repeated disconnects and shutdown. The browser check above is separate.

## Design

- `src/demo/core.jank` routes `GET /` and `GET /hello-world`. Missing delay defaults to 100 ms. Invalid signals return 400 before streaming starts.
- `src/demo/datastar.jank` follows the [datastar-clojure Hello World example](https://github.com/starfederation/datastar-clojure/tree/6326a636a6e087e90179ff21e89772482c10dc07/examples/hello-world). It implements GET signals and default ID-based `patch-elements!`, not the complete SDK.
- `src/demo/http.jank` converts requests to maps and accepts `{:status ... :headers ... :body ...}`. Body is a string or `(http/stream producer)`. Headers use lowercase request keys. Duplicate field names collapse to a single value.
- `src/demo/server.hpp` owns httplib callbacks, GC registration and rooting. A producer runs synchronously on one worker and gets a scoped `send!` function. Stop on a false write. Return true to finish normally or false to abort; never retain the writer. Each open stream occupies one of eight workers. This is a local demo, not a broadcast server.
