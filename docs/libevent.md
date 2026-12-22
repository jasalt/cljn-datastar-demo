# Decision: use libevent for the Datastar server

All three [runnable spikes](../spike/README.md) passed live handler redefinition, stop/rebind, finite SSE and 50 idle sockets. libevent needs 23 native lines in the spike versus 59 for RESTinio and 82 for Beast. It alone loaded directly into this jank JIT without a compiled Asio adapter. Prefer the `cpp/` DSL, ordinary Ring maps and a stoppable `#'handler` listener over optimizing throughput. The historical design notes below describe alternatives, not requirements to implement all of them.

## Implementation checklist

- [x] Replace the blocking transport; preserve Ring conversion and SDK tests.
- [x] Separate socket ownership from bounded handler workers and support REPL stop/rebind.
- [x] Retain streams across loop turns; bound pending writes; clean up on disconnect and shutdown.
- [x] Schedule greetings without sleeping workers.
- [x] Verify 1,000 idle HTTP connections, 1,000 streams, broadcast, slow readers, thread and memory use.
- [x] Compare clean build and binary size to `blocking-httplib`; verify the browser and document operation.

## Implementation and evidence

See [run and test instructions](../README.md). These are local Linux x86-64 observations, not throughput or latency guarantees. The default pool has four application workers. A single libevent loop owns sockets. Workers never touch libevent: a send, close, finished handler or callback queues its exchange and writes an eventfd, and the loop advances only queued exchanges. `http/after!` arms a per-stream libevent timer. libevent's close callback reports clients that leave, including idle streams. The loop runs `event_base_dispatch` in 50 ms slices only to check whether it should stop. The pending-byte budget samples libevent's output buffer when the stream is advanced and when that buffer drains, so a partially draining reader can be cut off slightly early. An earlier version scanned every exchange in 10 ms turns and peeked sockets for EOF; it used about 7% CPU with 2,000 idle connections where this one uses none (see below). The loop never calls a Ring handler directly. `http/after!` allows one pending continuation per stream. Arbitrarily blocking application callbacks can still exhaust workers or delay stop.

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