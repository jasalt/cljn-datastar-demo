# ClojureNative Datastar demo

Historical plan for the first blocking prototype. See [libevent](docs/libevent.md) for the current transport decision and [README](README.md) for usage.

Proposed scope: a loopback HTTP/1.1 server with one finite, interactive SSE example. Demonstrate the Ring handler boundary and actual incremental delivery, not a complete Ring adapter or Datastar SDK.

## Reference points

- [commons/cpp-httplib-sys](https://github.com/clojurenative/commons/tree/main/cpp-httplib-sys): Leiningen dependency `org.jank-lang.commons/cpp-httplib-sys` `2026.10-1`. Raw `httplib.h`; the example tests client interop, not server callbacks.
- [datastar-clojure hello-world](https://github.com/starfederation/datastar-clojure/tree/6326a636a6e087e90179ff21e89772482c10dc07/examples/hello-world): follow its delay signal and progressively patched greeting. Use the [adapter guide](https://github.com/starfederation/datastar-clojure/blob/6326a636a6e087e90179ff21e89772482c10dc07/doc/implementing-adapters.md) and SDK tests as behavioral references, not JVM dependencies.

## Build order

1. **Prove the native boundary first.** Start `httplib::Server` on `127.0.0.1`. Serve a plain response via a ClojureNative handler and two delayed SSE events via `Response::set_chunked_content_provider`. Use a small C++ bridge where callback interop requires it. Verify worker thread registration with the runtime/GC, rooting of handler and producer until release, exception containment, and graceful stop. Exercise repeated requests and disconnects before building abstractions.
2. **HTTP adapter.** One synchronous `handler` takes a request map with `:request-method` (keyword), `:uri` (path), `:protocol`, `:query-string`, `:query-params` (decoded string keys), `:headers` (lowercase string keys), `:body` (string). Return `{:status 200 :headers {...} :body ...}`. Body is a string or a tagged stream descriptor. Copy request data; keep native references out of application code. Route by method/path; provide 404 and pre-stream 500 responses.
3. **Streaming contract.** `->sse-response` returns a response with `text/event-stream`, `Cache-Control: no-cache` and a stream producer. Let httplib handle chunk framing. Invoke the producer once inside the provider with a scoped single-writer emitter. Write each complete event immediately. On normal return call `sink.done()` once; on failed write or exception stop production, abort the provider and release resources. Never retain the sink or send a second HTTP response. Each active stream occupies a worker; no broadcast or background writers in v1.
4. **Datastar subset.** Keep event formatting pure. Implement `patch-elements!` with default ID targeting, one `data: elements ...` per HTML line and a blank line terminating each `datastar-patch-elements` event. Decode GET signals from `[:query-params "datastar"]` using `clojure.data.json`. Default missing delay to 100 ms; reject malformed JSON or delay outside 0–500 ms before opening the stream. Defer signal patches and non-GET signal input.
5. **Browser demo.** `GET /` serves HTML with a pinned Datastar module, numeric `data-bind:delay`, button invoking `@get('/hello-world')`, and `#message`. `GET /hello-world` progressively patches that element to read “Hello, world!” and closes. No custom browser JS or shared state.

## Acceptance

- Test request conversion, invalid signals (400), routing, exact multiline event bytes and producer cancellation using a fake writer.
- `curl --http1.1 -N -i http://127.0.0.1:8080/hello-world` shows separate updates before EOF. Verify with compression-capable clients too; disable stream compression if it buffers events.
- While streaming, fetch `/` successfully. Abort a stream, repeat, and verify workers are released and shutdown completes.
- In a browser, change the delay and run twice. Confirm progressive DOM updates and no reconnect loop.
