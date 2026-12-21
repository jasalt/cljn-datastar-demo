# AOT: `deftest` `:test` metadata is an unevaluated list, so `run-tests` fails

Status: found 2026-12-21 while merging cljn-datastar-demo's unit tests into one
`clojure.test` namespace; not reported yet.
Upstream: [clojurenative/clojurenative issues](https://github.com/clojurenative/clojurenative/issues).
Duplicate check: on 2026-12-21, searched for `deftest`, `lazy_meta`,
`run-tests`, `clojure.test AOT` and `binding AOT`. The JIT counterpart,
[#197](https://github.com/clojurenative/clojurenative/issues/197) "`def` meta
should be evaluated and support arbitrary values", is closed and works under the
JIT. Related: [#812](https://github.com/clojurenative/clojurenative/issues/812)
(static runtime for AOT, closed), [#814](https://github.com/clojurenative/clojurenative/issues/814).
Related local draft: `jankyard/docs/upstream-issues/2026-12-02-jank-aot-var-metadata-size`
(also about AOT `with_lazy_meta`).

Local context: `./build test` runs `demo.unit` with `jank run-main` (JIT)
instead of compiling a test binary.

Run `./run.sh`, with `JANK=/path/to/jank` if `jank` isn't on `PATH`. It runs
[`src/repro/main.jank`](src/repro/main.jank) under the JIT, then compiles and
runs it AOT.

---

## Issue draft

**Title:** AOT: `deftest`'s `:test` metadata is an unevaluated `(fn [] ...)` list; `run-tests` throws

## Description

`deftest` puts its body in the Var's metadata as `:test (fn [] ...)`. Since
#197 the JIT evaluates `def` metadata, so `:test` is a function. In an AOT
binary, `def` emits `with_lazy_meta("<source>")`, and the metadata is read back
from source on first use without being evaluated, so `:test` is the list
`(clojure.core/fn [] ...)`. `test-var` then calls a list and every
`run-tests` in a compiled program fails.

## Reproduction steps

`src/repro/main.jank`:

```clojure
(ns repro.main
  (:require [clojure.test :refer [deftest is run-tests]]))

;; deftest stores its body in the Var's :test metadata as (fn [] ...).
(deftest passes (is (= 1 1)))

(defn -main [& args]
  (println "type of :test:" (type (:test (meta #'passes))))
  (println (select-keys (run-tests 'repro.main) [:test :pass :fail :error])))
```

`run.sh`:

```sh
#!/usr/bin/env bash
# Env: JANK (default: jank).
cd "$(dirname "$0")"
JANK=${JANK:-jank}
echo "== JIT"
"$JANK" --module-path src run-main repro.main
echo "exit status: $?"
echo "== AOT"
"$JANK" --module-path src compile repro.main --name repro >/dev/null && target/repro
echo "exit status: $?"
```

Actual:

```text
== JIT
type of :test: deferred_cpp_function

Testing repro.main

Ran 1 tests containing 1 assertions.
0 failures, 0 errors.
{:test 1, :pass 1, :fail 0, :error 0}
exit status: 0
== AOT
error: Invalid call to `persistent_list` with `0` args provided.
type of :test: persistent_list

Testing repro.main
Stack trace (most recent call first):
#4  in clojure.test/test-ns (arity 1) at core.jank:2816
...
#14 in clojure.test/run-tests (arity 1) at test.jank:756
exit status: 1
```

Expected: the AOT binary behaves like the JIT run: `:test` is a function and
the test passes.

## Notes

`cpp_processor.cpp` emits `->with_lazy_meta("{escaped meta source}")` for each
`def`, and `lazy_meta::get` produces the map with `_jank_eval_str`. The
`:test` value comes back as data, so the metadata map is read but its values
are not evaluated (as they would be for a `def`'s metadata). Values that need
evaluation (functions, here) could be emitted as code rather than in the lazy
source string, or the lazy source could be evaluated as an expression.

## jank health check

jank built by Nix from `main` (store path `3bgzjjcdmngqj5kmjx92yq9anrx112bh-jank-git`),
clang and LLVM 23.1.0. The `def` codegen and `lazy_meta::get` described above
are unchanged at upstream
[`5e6b01e`](https://github.com/clojurenative/clojurenative/commit/5e6b01ef10a64297abe0f05d9ee950ae38dd1843)
(2026-12-20).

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
