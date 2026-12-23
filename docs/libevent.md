# Decision: use libevent for the Datastar server

The server and SDK described here now live in [cljn-datastar](https://github.com/jasalt/cljn-datastar), which also runs on macOS and wakes its loop with a pipe instead of an eventfd. File names and measurements below are from before the move.

All three [runnable spikes](../spike/README.md) passed live handler redefinition, stop/rebind, finite SSE and 50 idle sockets. libevent needs 23 native lines in the spike versus 59 for RESTinio and 82 for Beast. It alone loaded directly into this jank JIT without a compiled Asio adapter. Prefer the `cpp/` DSL, ordinary Ring maps and a stoppable `#'handler` listener over optimizing throughput. The historical design notes below describe alternatives, not requirements to implement all of them.

## Implementation checklist

- [x] Replace the blocking transport; preserve Ring conversion and SDK tests.
- [x] Separate socket ownership from bounded handler workers and support REPL stop/rebind.
- [x] Retain streams across loop turns; bound pending writes; clean up on disconnect and shutdown.
- [x] Schedule greetings without sleeping workers.
- [x] Verify 1,000 idle HTTP connections, 1,000 streams, broadcast, slow readers, thread and memory use.
- [x] Compare clean build and binary size to `blocking-httplib`; verify the browser and document operation.

## Implementation and evidence

See [run and test instructions](../README.md). These are local Linux x86-64 observations, not throughput or latency guarantees. The default pool has four application workers. A single libevent loop owns sockets. Workers never touch libevent: a send, close, finished handler or callback queues its exchange and writes an eventfd, and the loop advances only queued exchanges. `http/after!` arms a per-stream libevent timer. libevent's close callback reports clients that leave, including idle streams. The loop runs `event_base_dispatch` in 50 ms slices only to check whether it should stop. The pending-byte budget samples libevent's output buffer when the stream is advanced and when that buffer drains, so a partially draining reader can be cut off slightly early. An earlier version scanned every exchange in 10 ms turns and peeked sockets for EOF; it used about 7% CPU with 2,000 idle connections where this one uses none (see below). The loop never calls a Ring handler directly. `http/after!` allows one pending continuation per stream. Blocking application callbacks can still exhaust workers. On stop, handlers and stream callbacks get a 5 s grace period; a callback still running after that is abandoned, its worker detached and a warning logged, so stop always finishes. Its `on-close` runs on that worker once the callback returns, so it never runs if the process exits first (tested with a stream callback that sleeps for a minute).

- `test/run` passed the event, greeting, HTTP and official cross-SDK suites. The slow-reader probe sends 256 KiB blocks over multiple turns without consuming them. Its close callback must run before the client closes. The 1 MiB budget counts pending bytes and the sampled libevent output buffer, not kernel buffers or total process memory.
- `test/repl.py` passed with 12 concurrent timed greetings, live Var redefinition, stop and same-port restart. `run-server` now returns a stop function by default; CLI callers set `:join? true`. A response is passed explicitly to the adapter rather than stored in a JIT thread-local.
- `test/load.py` held 1,000 HTTP keep-alives **and** 1,000 SSE streams, delivered all five simultaneous counter updates in order to every listener and exited on SIGTERM in 134.4 ms with the clients connected. Serializing the increment plus enqueue fixed an observed out-of-order update. Thread count stayed at 12 including runtime threads.
- Polling versus event-driven loop, same machine, 2026-12-22, three `test/load.py` runs each (`-O0`):

  | Measure | 10 ms polling | Event-driven |
  |---|---:|---:|
  | Idle CPU, 1,000 keep-alives + 1,000 streams | 7.0–7.5% | 0.0% |
  | Ordinary GET with those open | 8.5–10.7 ms | 0.9–1.3 ms |
  | One click to 1,000 listeners, p50 / p99 | 56–65 / 58–66 ms | 41–46 / 42–48 ms |
  | SIGTERM with clients open | 115–127 ms | 163–203 ms |

  The broadcast now spends its time in the click handler and the client, not in waiting for a turn. Shutdown is slower because `(running)` is checked every 50 ms instead of every 10 ms.
- A two-tab Chromium check showed the complete greeting and shared clicks from 0 to 3, including another click after closing one tab. No page errors.

| Load stage | Process RSS | Increment per new connection | Ordinary GET |
|---|---:|---:|---:|
| Warm baseline | 34,148 KiB | — | — |
| +1,000 idle HTTP | 39,196 KiB | 5.05 KiB | 6.7 ms |
| +1,000 live counters | 42,632 KiB | 3.44 KiB | 7.6 ms |

RSS deltas include allocator and GC effects; they are not object sizes. With jank 0.1-alpha, `-O0`, installed dependencies and `target/native-cache` removed before each `./build core`, the blocking baseline took 70.14 s and produced 14,688,664 bytes. The libevent build took 47.63 s and produced 10,495,184 bytes. These are single runs; the new binary links libevent 2.1.13 dynamically, so its size excludes the shared library.

## Broader transport comparison (2026-12-22)

The first three spikes only served finite bodies, which doesn't separate transports. A second harness, [`spike/held_check.py`](../spike/held_check.py), holds streams open and asks four questions of each transport, in a single JIT process:

1. **Cross-thread push**: can a `future` push into a held stream after the handler returned, and how long does each event take to reach the client?
2. **Idle disconnect**: does a client that closes a silent stream reach `on-close` without the app writing?
3. **Drain bounding**: does a producer get refused when its client stops reading? A future pushes 64 KiB blocks, 1 ms apart, to a client with a 4 KiB receive buffer; the stream budget is 1 MiB of queued plus transport-held bytes.
4. **Stop with held streams**: does every one of 200 held streams end promptly when the listener stops, and can it then restart, three times in one process?

Every transport implements the same small `listener` interface ([`held.hpp`](../spike/transport/held.hpp), 171 lines, shared) behind the same jank namespace ([`held.jank`](../spike/transport/held.jank), 31 lines). `levent.cpp` mirrors the demo's eventfd design and is the reference. Libraries came from the nixpkgs revision jank was built with (`02f5696`); see the glibc note below. Each row below is from at least two runs.

| | libevent 2.1.13 | libmicrohttpd 1.0.6 | libwebsockets 4.5.8 | libsoup 3.6.6 | H2O 2.3 rolling |
|---|---|---|---|---|---|
| Native lines | 106 | 84 | 98 | 132 | 165 |
| Loop wakeup used | `eventfd` + `event` | `MHD_resume_connection` | `lws_cancel_service` | `g_main_context_wakeup` | `h2o_multithread_send_message` |
| 1 Push to client, p50 / max of 20 | 0.25–0.44 / 0.3–0.8 ms | 0.3–0.4 / 0.5–0.7 ms | 0.3–0.4 / 0.5–0.8 ms | 0.3–0.5 / 0.4–0.8 ms | 0.24–0.4 / 0.3–0.7 ms |
| 2 Idle stream closed by client | **seen at once** | not seen | **seen at once** | not seen | not seen |
| 2b Seen by a 100 ms heartbeat | at once | 0.20–0.21 s | at once | 0.10–0.11 s | 0.20–0.21 s |
| 3 Accepted before refusing a non-reader | 1.0–2.1 MiB | 1.0–2.7 MiB | 1.0–2.1 MiB | 1.0–2.7 MiB | 1.0–2.7 MiB |
| How the adapter counts transport-held bytes | output buffer length, zeroed on flush | none needed: reader is pulled | none needed: one block per writable | appended minus `wrote-chunk` | in flight until `proceed` |
| 4 Stop with 200 held, then restart x3 | 200 ended, ok | 200 ended, ok, after resuming all | 200 ended, ok | 200 ended, ok | 200 ended, ok, after closing idle conns |
| Idle CPU, 200 streams | 0.0–0.3% | 0.0–0.3% | 0.0% | 0.3–1.0% | 0.0–0.3% |
| Loads in the JIT directly | yes | header and call yes | header and call yes | header and call yes | **no**, static `.a` only |
| Compiled adapter size | 252 KiB | 171 KiB | 187 KiB | 212 KiB | 1.4 MiB |
| Runtime deps beyond libc | none | gnutls | libuv, openssl | glib, gio, libpsl, brotli, nghttp2 | openssl, zlib (static) |
| HTTP/2 server (not exercised here) | no | no | yes (`LWS_WITH_HTTP2` set; browsers need TLS) | yes (links nghttp2; has a server-side HTTP/2 path) | yes; the build includes QUIC code for HTTP/3 |
| Licence | BSD-3-Clause | LGPL-2.1-or-later | MIT | LGPL-2.0-or-later | MIT |

Reading it:

- **All five** push from another thread in well under a millisecond, bound a non-reader, and idle at nearly zero CPU. Those questions don't separate them; the old polling loop was the outlier, not the library. "Accepted" in row 3 is 1 MiB of budget plus whatever the kernel buffers absorbed before the transport noticed; the variation is the kernel's. Without the transport-held count the same libevent adapter accepted all 64 MiB, which is why the push-style adapters (libevent, libsoup, H2O) track it.
- **Idle disconnect** is the differentiator. libevent and libwebsockets keep reading a streaming socket and report EOF at once. libmicrohttpd documents why it can't ("MHD will not detect disconnects by the client" while a connection is suspended). libsoup and H2O showed the same behaviour; I didn't investigate their mechanism. For those three the app needs a heartbeat, which finds the loss at the next write.
- **Only a clean close is free.** Row 2 is a client that closes its socket. A client that vanishes without a FIN or RST (network drop, suspended laptop, NAT timeout) is invisible to every transport, including libevent, until a write fails or TCP keepalive gives up, which takes hours by default. So long-lived Datastar streams want a heartbeat in any case; with libevent and libwebsockets it is only for that, not for ordinary tab closes.
- **Stop with held streams** works everywhere and every stream gets its terminator, but it is never free. libmicrohttpd calls it an API violation to stop with suspended connections, so every stream is closed and resumed first. H2O's `h2o_context_request_shutdown` leaves keep-alive connections idle, and `h2o_evloop_destroy` asserts on their timers until `h2o_context_close_idle_connections` has run after the final chunks flush; the adapter reads H2O's private connection counters (`ctx._conns.num_conns`) to know when that is. libsoup needs a few loop iterations to emit the terminators. libevent and libwebsockets needed the least shutdown code.
- **JIT loading**: libmicrohttpd, libwebsockets and libsoup headers parse and a call resolves in the JIT once linked against libraries built with jank's glibc. I did not build direct-JIT versions of the held spikes; they are compiled adapters so the comparison is like for like. The GObject macros (`G_CALLBACK`, `g_signal_connect`) would need small wrappers in the JIT. H2O can't load: `libh2o-evloop.a` has `R_X86_64_GOTPC32_TLSDESC` relocations that the JIT's linker rejects, and nixpkgs ships only static libraries. A header that needs openssl (lws, H2O) also needs its include path, and H2O needs `-DH2O_USE_LIBUV=0` to avoid `uv.h`.
- **SIGPIPE**: libevent doesn't suppress it, so a write to a reset peer kills a process that hasn't handled it. Reading a streaming socket doesn't prevent this: a client that half-closes and then resets while a reply is pending killed this demo's binaries. The demo now blocks SIGPIPE on its loop thread only and discards any pending one before restoring the mask (`test/http_test.py` covers the reset). The libevent spike adapter doesn't. H2O doesn't watch a held stream's socket (row 2), so its next write goes to the closed peer: the heartbeat test (2b) killed the process until the adapter ignored SIGPIPE. That is a process-wide setting a library hosted in a REPL shouldn't change silently, so the H2O spike sets it and says so.

**glibc trap.** The first attempt used a newer nixpkgs (`0r7xswp`). Its gnutls (`__memset_explicit_chk`), which libmicrohttpd links, and its glib (`free_sized`, `free_aligned_sized`), which libsoup links, need `GLIBC_2.43`, but jank's JIT runs on 2.42. The load failed and surfaced only as `Symbols not found: [ MHD_get_version ]`, which looks like a header or flag problem. `objdump -T` on the dependencies shows the version requirement. Take dependencies from the nixpkgs that built jank (`flake.lock`). The AOT binaries hit the same mismatch at run time and need their runpath pointed at jank's glibc.

### Which one for which use

| Use | Pick | Why |
|---|---|---|
| This demo: SSE with a few thousand streams, REPL stop and rebind, minimal native glue | **libevent** | Only candidate that does everything above and loads in the JIT, so the transport stays in the `cpp/` DSL. Clean closes are seen at once without a heartbeat. No dependencies. |
| A general Ring server for ordinary request/response work | libevent first, **libmicrohttpd** if you want a more conventional, long-established server | MHD was quick to wire up, and its reader callback is pulled when the socket can take data, so a non-reader is bounded without extra bookkeeping. Streams need a heartbeat even for tab closes. LGPL is fine for dynamic linking. |
| WebSockets and HTTP/2 or TLS in the same process | **libwebsockets** | Smallest candidate with both, and idle disconnects work. The cost is a callback state machine that is easier to get wrong (our first version stalled until we re-armed `lws_callback_on_writable` after the final chunk). |
| An application already built on GLib (GTK, GNOME services) | **libsoup 3** | Drop into the existing `GMainContext`. It can serve HTTP/2 itself. Heaviest dependency tree and slightly higher idle CPU (0.3–1.0%; I didn't find the cause). |
| Throughput and HTTP/2 or HTTP/3 with TLS handled in-process | **H2O** | Upstream positions it for throughput and HTTP/2 and HTTP/3 (not measured or exercised here). It needs a compiled adapter, a 1.4 MiB static link, SIGPIPE ignored process-wide, and shutdown ordering that took the longest to get right and depends on private fields. Wrong size for a demo. |

None of them make cross-thread push, idle disconnect, drain bounding and stop *clearly simpler* than libevent does, so the demo stays on libevent. The nearest challenger is libwebsockets, which isn't simpler in code but would buy built-in TLS and HTTP/2.

### Options I did not spike

- **Mongoose.** Embedded server, a single `mongoose.c`/`mongoose.h` pair, event-driven; from its documentation, `mg_wakeup` is the cross-thread message path (not checked here). Licensed GPLv2 or commercial, which is a poor fit for a demo others should copy into closed code. It is not packaged: the nixpkgs `mongoose` attribute is an unrelated graph library, so it would have to be vendored. Worth a spike only if a single-file dependency matters more than the licence.
- **facil.io.** Event-driven C server that, per its documentation, has HTTP, WebSockets, SSE and pub/sub built in (none of it checked here). Not packaged in nixpkgs (I looked for the attribute in the pinned revision and found none); it would need vendoring or a fetch. If its pub/sub works as documented it would match Datastar's broadcast pattern. Handlers would likely run on its own worker threads, which would need BDWGC registration like the demo's pool. Not tested.
- **Fibers.** A cooperative scheduler lets handlers *look* blocking, which would let cpp-httplib's simple model scale to many idle SSE connections. As sections F and G below note, httplib's blocking socket calls are invisible to a scheduler, so this needs a transport that is already fiber-aware. That is a second, larger project, not a cheaper transport.
- **A stable C ABI with pull-based workers.** Today the native loop calls jank callbacks, which forces registered workers, rooted callbacks (`GC_malloc_uncollectable`) and care with exceptions. Invert it: the transport lives in a shared object exposing a few C functions (`next_request(timeout)`, `respond(id, status, headers)`, `push(id, bytes)`, `close(id)`), and jank worker threads pull. Nothing then crosses the boundary as a callback, any transport above can sit behind the same ABI and be swapped without touching jank, and the JIT stops needing the transport's headers. The price is one extra queue hop per request, and designing the ABI. Not built; the `listener` interface in `held.hpp` is a start but still uses `std::function` and `std::string`.
- **Reverse proxy.** Keep the loopback libevent server and put Caddy, nginx or HAProxy in front for TLS, HTTP/2 to browsers, slow-client and header-size protection, and compression. This removes the main practical reasons to prefer lws or H2O, and is what the README already suggests because browsers cap HTTP/1.1 at six connections per origin and SSE holds one per tab. It adds one process and one hop. Not benchmarked here.

## Original alternatives and design rationale

The good news is that the current separation between `server.hpp`, `http.jank` and `datastar.jank` makes this relatively straightforward. **We can replace the HTTP server without changing the Datastar SDK or the application-facing API.**

## 1. Alternative HTTP servers

| Library | Concurrency model | Dependencies | Integration effort | Suitability |
|---|---|---|---|---|
| **Boost.Beast + Asio** | Event loop, callbacks or C++20 coroutines | Boost | Medium–high | Excellent |
| **RESTinio** | Asynchronous, Asio-based | Asio, fmt, llhttp, others | Medium | Excellent |
| **libevent** | Event loop, callbacks | libevent | Medium | Very good |
| **libhv** | Event loop, callbacks | libhv | Medium | Very good |
| **uWebSockets** | Event loop, per-thread sockets | uSockets, optionally libuv | Medium | Excellent performance |
| **Drogon** | Event loops, callbacks, coroutines | Trantor, JsonCpp, others | Medium–high | Good |
| **libuv + llhttp** | Event loop, callbacks | libuv, llhttp | High | Excellent control |
| **GNU libmicrohttpd** | Internal or external event loop | libmicrohttpd | Medium | Worth investigating |
| **Custom epoll** | Linux-native event loop | HTTP parser | Very high | Educational |
| **Current cpp-httplib** | Blocking worker per connection | Single header | Already done | Limited |

All of the event-driven alternatives can avoid dedicating a thread to an idle SSE connection, provided we integrate them appropriately.

## 2. My shortlist

### A. Boost.Beast + Asio

- https://www.boost.org/library/latest/beast/
- https://www.boost.org/library/latest/asio/

Probably the most conventional C++ solution.

Beast handles HTTP parsing and serialization. Asio handles asynchronous sockets, timers and scheduling.

```cpp
asio::io_context io;

asio::co_spawn(io, listen(port), asio::detached);

io.run();
```

Conceptually, a stream becomes a coroutine:

```cpp
// Illustrative pseudocode
awaitable<void> serve_stream(stream_ptr stream) {
    co_await write_headers(stream);

    while (stream->open()) {
        auto event = co_await stream->next_event();
        co_await write_chunk(stream, event);
    }

    co_await finish_response(stream);
}
```

While waiting for an event, the coroutine is suspended. Its thread is available to serve other connections.

**Advantages**

- Mature, established libraries.
- Native C++20 coroutine support.
- Asynchronous reads, writes, timers and cancellation.
- Explicit control over backpressure.
- Portable.
- All the necessary mechanisms for SSE.

**Disadvantages**

- Considerably more C++ code than httplib.
- Heavy templates and potentially expensive compilation, particularly relevant to jank.
- We own the HTTP session lifecycle.
- Boost dependency.

I'd consider putting the implementation in a separately compiled native library rather than making jank compile Beast through `cpp/raw` or a large included header.

### B. RESTinio

- https://github.com/Stiffstream/restinio

RESTinio is particularly interesting for our use case because it provides a higher-level HTTP API over asynchronous Asio primitives.

It supports asynchronous request processing and incremental chunked responses.

Conceptually:

```cpp
auto response =
    req->create_response<restinio::chunked_output_t>();

response.append_header(
    "Content-Type", "text/event-stream");

response.append_chunk(event);
response.flush();
```

The response lifecycle can extend beyond the initial request handler.

**Advantages**

- Less HTTP machinery to implement ourselves.
- Asynchronous by design.
- Incremental chunked responses.
- Supports standalone Asio as an alternative to Boost.Asio.
- Conceptually close to our existing Ring adapter.

**Disadvantages**

- Multiple dependencies.
- Another framework-specific API to understand.
- Need to verify its precise cross-thread response ownership, disconnect detection and backpressure semantics.

**This is one of the first libraries I'd spike.** It may give us most of Beast's benefits with substantially less implementation work.

### C. libevent

- https://libevent.org/
- https://github.com/libevent/libevent

An interesting option specifically because we are using ClojureNative.

libevent exposes a relatively small C API, including an HTTP server with incremental response support:

```cpp
evhttp_send_reply_start(req, 200, "OK");

evhttp_send_reply_chunk(req, buffer);

// Later, when another event arrives:
evhttp_send_reply_chunk(req, buffer);

evhttp_send_reply_end(req);
```

Combined with its event loop:

```cpp
event_base_dispatch(base);
```

**Advantages**

- Mature, widely available.
- Small C API.
- Straightforward native interop.
- No heavy C++ templates.
- Built-in HTTP support.
- Native timers and asynchronous socket handling.
- Available through normal Linux package managers and Nix.

**Disadvantages**

- Lower-level callback-oriented programming.
- Explicit resource lifetime management.
- Need to handle cross-thread scheduling carefully.
- Need to bound libevent's own output buffering as well as our queues.

For **ClojureNative specifically**, this might be the best trade-off between simplicity, compilation cost and concurrency.

### D. uWebSockets

- https://github.com/uNetworking/uWebSockets

Despite the name, this is also a high-performance HTTP server.

Its programming model is well suited to long-lived connections:

```cpp
app.get("/counter", [](auto* res, auto* req) {
    res->writeHeader("Content-Type", "text/event-stream");

    res->onAborted([/* ... */] {
        // Remove stream.
    });

    res->write("data: connected\n\n");
});
```

Other threads schedule work onto the owning event loop using `defer`.

**Advantages**

- Designed for large numbers of concurrent connections.
- Explicit backpressure mechanisms.
- Very efficient event loop.
- Good fit for broadcasts.
- Native disconnect callbacks.

**Disadvantages**

- Strict thread affinity and lifetime rules.
- More complicated build and dependency integration.
- Need to be particularly careful about retained native pointers.
- Performance is probably unnecessary for this demo.

I'd choose it if the primary objective were demonstrating high-throughput native Datastar applications.

## 3. Other architectural options

Replacing httplib isn't the only possibility.

### E. Keep httplib and delegate SSE to a separate service

For example, [Mercure](https://mercure.rocks/), which is available as a Caddy module.

```text
                    Caddy
                   /     \
                  /       \
           HTTP requests   SSE subscriptions
                 |                |
             jank app         Mercure hub
                 |                |
                 +--- publish ----+
```

The jank application publishes events to the hub. The hub owns the persistent browser connections.

**Advantages**

- No persistent browser connections in jank.
- Broadcast infrastructure already implemented.
- Can support multiple application instances.
- No need to write an asynchronous HTTP server.

**Disadvantages**

- Additional service and protocol.
- Changes the programming model.
- Datastar request/response semantics are not automatically equivalent to hub subscriptions.
- Less suitable for demonstrating a standalone ClojureNative Datastar SDK.

Useful for a production architecture, but not my first choice for this project.

### F. Cooperative fibers over httplib

Libraries such as Boost.Fiber or cooperative user-space schedulers can provide lightweight execution contexts.

However, httplib performs blocking socket operations. A fiber scheduler cannot automatically turn those into asynchronous operations.

We'd need to intercept or replace blocking I/O, including synchronization primitives.

**I wouldn't pursue this.** It introduces considerable complexity without removing the underlying architectural problem cleanly.

### G. Linux-native epoll or io_uring

We could write our own event-driven transport:

```text
epoll
  ├── listening socket
  ├── HTTP connections
  ├── SSE connections
  ├── eventfd for cross-thread writes
  └── timerfd for scheduled work
```

Using an existing HTTP parser such as llhttp rather than implementing HTTP parsing ourselves.

This would give us complete control over scheduling, buffering and memory.

However, we'd also be responsible for HTTP framing, partial reads and writes, keep-alive, malformed requests, cancellation, connection lifetime and shutdown.

Interesting as a native runtime experiment, but disproportionate for a Datastar demo.

## 4. The architecture I'd aim for

Regardless of the HTTP library, I'd separate **network concurrency** from **application concurrency**.

```text
                      Browser connections
                     HTTP / SSE / keep-alive
                              │
                              ▼
                 ┌─────────────────────────┐
                 │     Native event loop   │
                 │                         │
                 │  HTTP parsing           │
                 │  Socket reads/writes    │
                 │  Connection lifecycle   │
                 │  Timers / cancellation  │
                 │  Backpressure           │
                 └────────────┬────────────┘
                              │
                       Request queue
                              │
                              ▼
                 ┌─────────────────────────┐
                 │   jank worker pool      │
                 │                         │
                 │  Ring handlers          │
                 │  Datastar events        │
                 │  Application logic      │
                 │  on-open / on-close    │
                 └────────────┬────────────┘
                              │
                       Response queue
                              │
                              ▼
                       Native event loop
```

The critical property is that **no jank worker is needed for an idle connection**.

| Resource | Current httplib | Event-driven design |
|---|---|---|
| 1,000 idle HTTP connections | Requires up to 1,000 workers or queues connections | Event loop |
| 1,000 idle SSE streams | Requires 1,000 workers | Event loop |
| 1,000 simultaneous broadcasts | Workers drain individual queues | Event loop drains ready sockets |
| Slow receiver | Can block its worker | Asynchronous write with bounded buffering |
| Disconnect detection | Periodic checks for idle streams | Socket readiness and close notifications |
| Application handlers | Connection workers | Separate bounded worker pool |

## 5. What can we reuse?

Quite a lot of the current implementation.

| Component | Action |
|---|---|
| `src/demo/datastar.jank` | Keep |
| `src/demo/core.jank` | Keep initially |
| `src/demo/http.jank` | Keep public API; adapt native boundary |
| `src/demo/server.hpp` | Replace HTTP transport and stream lifecycle internals |
| Stream IDs | Keep |
| Cross-thread event queues | Reuse or adapt |
| 1 MiB queue limit | Keep, accounting for native transport buffering |
| `on-open` / `on-close` | Keep |
| `close-sse!` | Keep |
| `with-open-sse` | Keep |
| Ring request and response maps | Keep |
| Datastar conformance tests | Keep |
| HTTP integration tests | Keep and extend |

Application code should continue looking exactly like this:

```clojure
(defn counter [request]
  (d*/->sse-response request
    {:on-open
     (fn [sse]
       (swap! watchers conj sse)
       (d*/patch-elements! sse (count-html @clicks)))

     :on-close
     (fn [sse]
       (swap! watchers disj sse))}))
```

The application doesn't need to know whether the underlying transport is blocking, callback-driven or coroutine-based.

## 6. There's a second concurrency problem

Even after replacing httplib, our greeting implementation contains:

```clojure
(cpp/jank.runtime.sleep delay-ms)
```

That still blocks an application thread.

An asynchronous HTTP server solves connection concurrency, but not blocking application logic.

Eventually, we should consider a scheduler API along these lines:

```clojure
(http/after! 100
  (fn []
    (d*/patch-elements! sse html)))
```

Or:

```clojure
(http/every! 100
  (fn []
    (send-next-letter! sse)))
```

Native timers would schedule callbacks onto the jank worker pool without dedicating a sleeping thread to each greeting.

There is also a ClojureNative-specific consideration: BDWGC thread registration and rooting. I'd initially keep the event-loop threads entirely native and execute jank callbacks only on a fixed set of registered application workers. That makes GC ownership and callback lifetime easier to reason about.

## 7. How I'd evaluate the alternatives

We've already tagged `blocking-httplib`, so we have a good baseline for comparative experiments.

I'd use the same tests and measurements against each implementation.

| Benchmark | Target |
|---|---|
| Existing HTTP integration tests | All pass |
| Datastar cross-SDK conformance | All pass |
| Browser behaviour | Unchanged |
| 1,000 idle keep-alive connections | No worker starvation |
| 1,000 idle SSE connections | No worker starvation |
| Ordinary GET with 1,000 open streams | Low latency |
| Broadcast to 1,000 clients | Complete, correctly ordered delivery |
| Slow client | Bounded memory |
| Client disconnect | Prompt `on-close` |
| SIGTERM with open connections | Prompt shutdown |
| Native thread count | Independent of idle connection count |
| Memory consumption | Measure per connection |
| Clean AOT build time | Compare with httplib |
| Binary size | Compare with httplib |

The last two are especially relevant for jank, where C++ template-heavy dependencies can have significant compilation costs.

## Original shortlist (evaluation complete)

The three candidates were:

| Priority | Library | Reason |
|---|---|---|
| **1** | **libevent** | Small native interface, built-in incremental HTTP responses, relatively simple jank integration. |
| **2** | **RESTinio** | Higher-level asynchronous HTTP API, potentially the least application-specific transport code. |
| **3** | **Boost.Beast + Asio** | Most flexible and conventional long-term C++ architecture. |

The libevent spike won. Keep `blocking-httplib` as the comparison baseline.