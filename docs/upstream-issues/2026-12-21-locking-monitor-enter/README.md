# Feature request: implement `clojure.core/locking`

Status: found 2026-12-21 while serializing a broadcast counter in cljn-datastar-demo; not reported yet.
Upstream: [clojurenative/clojurenative issues](https://github.com/clojurenative/clojurenative/issues).
Duplicate check: on 2026-12-21, GitHub searches of clojurenative/clojurenative for
`locking`, `monitor-enter`, `mutex` and `synchronized` found no issue about this.
Related, closed: [#580](https://github.com/clojurenative/clojurenative/pull/580)
(internal locking for lazy seqs), [#994](https://github.com/clojurenative/clojurenative/pull/994).

Local context: `cljn-datastar.http/locking` in [cljn-datastar](https://github.com/jasalt/cljn-datastar) is the workaround. It is a macro
over a boxed `std::mutex`, taking an explicit lock object rather than any value.

Everything needed is in this directory. Run `./run.sh`, with `JANK=/path/to/jank`
if `jank` isn't on `PATH`.

---

## Issue draft

**Title:** `locking` fails: `clojure.core/monitor-enter` could not be resolved

## Description

`clojure.core/locking` is defined, but it expands to `monitor-enter` and
`monitor-exit`, which jank doesn't provide, so any use fails to analyze. jank
now has `future`, `promise` and threads; code ported from Clojure that guards
a read-modify-write or a sequence of side effects with `locking` has no direct
equivalent. Atoms cover pure state transitions, but not "update state and
enqueue writes in the same order", which needs mutual exclusion.

## Reproduction steps

`repro.jank`:

```clojure
;; clojure.core/locking expands to monitor-enter/monitor-exit, which jank
;; doesn't define. Using it anywhere fails to analyze.
(ns repro)

(def counter (atom 0))

(defn bump! []
  (locking counter
    (swap! counter inc)))

(bump!)
(println "counter" @counter)
```

`control.jank`:

```clojure
;; A native std::mutex through the cpp/ DSL works as a lock today.
(ns control)

(def lock (cpp/box (cpp/new cpp/std.mutex)))
(def counter (atom 0))

(defn bump! []
  (let [m (cpp/unbox (:* std.mutex) lock)]
    (cpp/.lock m)
    (try (swap! counter inc)
         (finally (cpp/.unlock m)))))

(bump!)
(println "counter" @counter)
```

`run.sh`:

```sh
#!/usr/bin/env bash
# Env: JANK (default: jank).
cd "$(dirname "$0")"
JANK=${JANK:-jank}
for f in repro control; do
  "$JANK" run "$f.jank"
  echo "$f.jank exit status: $?"
done
```

Actual:

```text
─ analyze/unresolved-symbol ────────────────────────────────────────────────────
error: The symbol `clojure.core/monitor-enter` could not be resolved.

5095 │          (monitor-enter locklocal#)
     │           ^^^^^^^^^^^^^ Found here.
  8  │   (locking counter
     │   ^ Expanded from this macro.
repro.jank exit status: 1
counter 1
control.jank exit status: 0
```

Expected: `repro.jank` prints `counter 1`, like `control.jank`.

## Possible approach

Clojure locks the JVM monitor of any object. jank objects have no monitor, so
options include:

1. A runtime-owned striped table of recursive mutexes keyed by object address
   (`monitor-enter`/`monitor-exit` as runtime functions). Same semantics as
   Clojure, including any object as the lockee; reentrant, like JVM monitors.
2. A mutex field on selected reference types only (atoms, vars, volatiles),
   with a clear error for other lockees.

Either keeps `locking` source compatible. The workaround above is not reentrant
and needs a dedicated lock object.

## jank health check

jank built by Nix from `main` (store path `3bgzjjcdmngqj5kmjx92yq9anrx112bh-jank-git`),
clang and LLVM 23.1.0. Upstream `core.jank` at
[`5e6b01e`](https://github.com/clojurenative/clojurenative/commit/5e6b01ef10a64297abe0f05d9ee950ae38dd1843)
(2026-12-20) still defines `locking` this way and has no `monitor-enter`.

```text
─ ✅ jank version: jank-0.1-alpha
─ ✅ jank cmake build type: Release
─ ✅ configured clang path: /nix/store/zc59v8j8rz75vkg4dispqcrh50d0lf97-clang-wrapper-23.1.0/bin/clang++ (found)
─ ✅ jank can jit compile c++
─ ✅ jank can aot compile working binaries
```

## Machine information

```text
Linux lima-default 6.19.10-300.fc44.x86_64 #1 SMP PREEMPT_DYNAMIC Wed Mar 25 18:23:49 UTC 2026 x86_64 GNU/Linux
```

## I acknowledge that
- [ ] I have searched the jank repository (both open and closed Issues) and confirm this is not a duplicate of an existing issue.
- [ ] I have checked the "Preview" tab on all text fields to ensure that everything looks right, and have wrapped all configuration and code in code blocks with a group of three backticks (` ``` `) on separate lines.
