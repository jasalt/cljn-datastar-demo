# Which listener feels most like Clojure?

**Try libevent first.** All three let us serve a Var, redefine it live, and
stop the listener without leaving the REPL. Only libevent let us keep response
construction and server setup in the ClojureNative `cpp/` DSL without building a
separate shared object. The regular demo still uses cpp-httplib.

## Try it

From the project root on Linux, put `jank` on PATH (or set `JANK`) and run
`spike/run event`. For RESTinio or Beast use `spike/run restinio` or
`spike/run beast` and require `transport.native` instead of `transport.event`.
Use a fresh process to switch native libraries; they export the same symbols.

```clojure
(require '[transport.event :as http])
(defn handler [{:keys [uri]}]
  {:status 200 :body [(str "data: " uri "\n\n")]})
(def stop (http/run-server #'handler {:port 18091}))
;; In another terminal: curl -iN http://127.0.0.1:18091/hello
(defn handler [_] {:status 200 :body ["data: changed\n\n"]})
;; Repeat curl without restarting the server.
(stop)
```

Pass `#'handler`, not `handler`: the Var resolves the latest definition on
**each** request. `run-server` waits for bind before returning. Call the stop
function from the REPL, not inside a handler: it joins the listener future.
No process-wide signal handlers or global server registry are needed.

## Comparison

Tested with jank 0.1-alpha, Linux x86-64. Counts include comments and blank lines,
exclude the common 15-line `transport/loop.jank` and the test harness, and include
`native.hpp` and `native.jank` for each Asio implementation. None uses `cpp/raw`.

| Transport | jank lines | Native lines | Where changes happen |
|---|---:|---:|---|
| libevent 2.1.13 | 30 | 23 | DSL binds, sets headers and emits chunks. A header adapts the C callback and bounds a dispatch turn. |
| RESTinio 0.7.10 | 22 | 59 | Compiled adapter owns server setup and chunked response builder. RESTinio manages HTTP sessions. |
| Boost.Beast 1.91.0 | 22 | 82 | Compiled adapter also implements accept, read, serialization, chunk writes and keep-alive via coroutines. |

Direct JIT inclusion of `restinio/all.hpp` or `boost/beast.hpp` failed here:
Clang diagnosed private member access in Asio's `service_registry.ipp`.
Separate-compilation defines got past parsing but left unresolved Asio symbols.
Compiling the transport separately kept those headers out of the JIT. Native
changes require rebuilding and restarting. RESTinio is the fallback if libevent
request ownership gets awkward; Beast buys explicit session control we don't
currently need. The counts measure these probes, not complete server ports.

## Reproduce

Install headers and shared libraries for the chosen backend. The launcher uses
`pkg-config` for libevent, or for RESTinio's fmt and libllhttp. Tested RESTinio
with standalone Asio 1.38, expected-lite 0.10, fmt 12.2 and llhttp 9.4.3.
For example, with Nix and jank already available:

```sh
nix shell nixpkgs#pkg-config nixpkgs#libevent.dev -c python3 spike/check.py event
# For the C++ alternatives use a matching C++20 compiler and development headers:
nix-shell -p pkg-config restinio asio expected-lite fmt llhttp boost --run \
  'python3 spike/check.py restinio && python3 spike/check.py beast'
```

Set `CXX` to a compiler compatible with jank's loaded C++ runtime. Here GCC 16's
Beast build needed `GLIBCXX_3.4.35`, unavailable in jank's GCC 15 runtime;
Clang 23 from jank's toolchain worked for both. Remove `target/lib{restinio,beast}.so`
after changing compiler or dependency versions. The runner caches those files.

Run `python3 spike/check.py NAME` one backend at a time with port 18091 free.
The JIT test holds 50 idle TCP connections, checks HTTP status, content type
and two finite SSE records, redefines the handler, checks the changed body,
stops and rebinds. Also tested live redefinition via `jank repl` for each.

## What the probes don't prove

- Only GET without query parameters is modeled. The request map hardcodes
  `:get` and uses the raw target as `:uri`; responses are finite sequences of
  nonempty strings with a fixed SSE content type. Neither delayed delivery nor
  long-lived fan-out is tested. These are local experiments, not general servers.
- One jank future drives each loop in 10 ms turns and calls the handler inline.
  A sleep or blocking handler stalls that loop, including shutdown. The Asio
  probes collect the entire response before writing. Don't run `greet!` here.
- Before replacing the demo, test a retained stream across loop turns, client
  disconnect and shutdown with writes pending. Keep native requests on the
  loop thread. Schedule delayed work rather than sleeping, bound queued **and**
  transport-buffered bytes, and preserve the existing generator and `on-close`
  semantics. Then run the existing HTTP and Datastar suites against that port.
