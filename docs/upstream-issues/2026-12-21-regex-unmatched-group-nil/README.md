# Regex: an unmatched optional group is `""` instead of `nil`

Status: found 2026-12-21 while writing `demo.html`'s (now `cljn-datastar.html`) `:tag#id.class` parser in
cljn-datastar-demo; not reported yet.
Upstream: [clojurenative/clojurenative issues](https://github.com/clojurenative/clojurenative/issues).
Duplicate check: on 2026-12-21, GitHub searches of clojurenative/clojurenative for
`re-find`, `re-matches`, `re-groups`, `regex group` and `regex nil` found no
issue about this. Related, closed: [#452](https://github.com/clojurenative/clojurenative/issues/452)
(add regex support), [#486](https://github.com/clojurenative/clojurenative/issues/486)
(add `re-seq`), [#788](https://github.com/clojurenative/clojurenative/issues/788)
(`re-find` vector constructor; different problem). Other local regex draft:
`kmetia/docs/upstream-issues/2026-12-14-regex-quote-escapes` (`\Q...\E`; unrelated cause).

Local context: `cljn-datastar.html/parse-tag` wraps the groups in `not-empty` as a workaround.

Everything needed is in this directory. Run `./run.sh`, with `JANK=/path/to/jank`
if `jank` isn't on `PATH`. If babashka (`bb`) is installed, it also prints
Clojure's JVM-regex results for comparison.

---

## Issue draft

**Title:** `re-find`/`re-matches`/`re-groups`/`re-seq` return `""` for an optional group that did not match; Clojure returns `nil`

## Description

In Clojure, a capture group that does not participate in a match is `nil` in the
result vector. In jank it is `""`, so it can't be told apart from a group that
matched the empty string. Code that checks an optional group with `if-let`,
`when` or `some?` (a common idiom) takes the wrong branch, because `""` is
truthy.

## Reproduction steps

`repro.jank`:

```clojure
;; An optional group that does not participate in the match should be nil.
(ns repro)

(println "re-find   " (pr-str (re-find #"a(b)?" "a")))
(println "re-matches" (pr-str (re-matches #"a(b)?(c)" "ac")))
(println "re-groups " (pr-str (let [m (re-matcher #"a(b)?" "a")] (re-find m) (re-groups m))))
(println "re-seq    " (pr-str (re-seq #"x(y)?" "x xy")))
;; Common idiom: does the optional suffix exist?
(println "if-let    " (if-let [unit (nth (re-find #"(\d+)(px)?" "12") 2)] (str "unit " (pr-str unit)) "no unit"))
```

`control.jank`, where jank and Clojure agree:

```clojure
;; Groups that do participate are correct; so is an empty group that matched.
(ns control)

(println "matched   " (pr-str (re-find #"a(b)?" "ab")))
(println "empty     " (pr-str (re-find #"a(b*)" "a")))
```

`run.sh`:

```sh
#!/usr/bin/env bash
# Env: JANK (default: jank); BB (default: bb) for the Clojure reference, if installed.
cd "$(dirname "$0")"
JANK=${JANK:-jank}
BB=${BB:-bb}
for f in repro control; do
  echo "== jank $f.jank"
  "$JANK" run "$f.jank"
  echo "exit status: $?"
  if command -v "$BB" >/dev/null; then
    echo "== bb (JVM regex) $f.jank"
    "$BB" "$f.jank"
  fi
done
```

Actual:

```text
== jank repro.jank
re-find    ["a" ""]
re-matches ["ac" "" "c"]
re-groups  ["a" ""]
re-seq     (["x" ""] ["xy" "y"])
if-let     unit ""
exit status: 0
== bb (JVM regex) repro.jank
re-find    ["a" nil]
re-matches ["ac" nil "c"]
re-groups  ["a" nil]
re-seq     (["x" nil] ["xy" "y"])
if-let     no unit
== jank control.jank
matched    ["ab" "b"]
empty      ["a" ""]
exit status: 0
== bb (JVM regex) control.jank
matched    ["ab" "b"]
empty      ["a" ""]
```

Expected: jank prints the same as Clojure (the `bb` lines). An unmatched group
is `nil`; a group that matched the empty string stays `""`, as in the control.

## Possible fix

`smatch_to_vector` in `compiler+runtime/src/cpp/jank/runtime/core.cpp` boxes
`s.str()` for every sub-match without checking `std::sub_match::matched`.
`re-find`, `re-groups`, `re-matches` and `re-seq` all go through it.

```cpp
for(auto const &s : match_results)
{
  if(s.matched)
  {
    vec.emplace_back(make_box<obj::persistent_string>(s.str()));
  }
  else
  {
    vec.emplace_back(jank_nil);
  }
}
```

Checked against this jank by compiling the same loop through `cpp/raw`:
`#"a(b)?(c*)"` on `"a"` gives `["a" nil ""]`, as in Clojure.

The single-element branch (`case 1`, no groups) returns the whole match, which
always participates, so it needs no change.

## jank health check

jank built by Nix from `main` (store path `3bgzjjcdmngqj5kmjx92yq9anrx112bh-jank-git`),
clang and LLVM 23.1.0. `smatch_to_vector` is unchanged at upstream
[`5e6b01e`](https://github.com/clojurenative/clojurenative/commit/5e6b01ef10a64297abe0f05d9ee950ae38dd1843)
(2026-12-20).

```text
─ ✅ operating system: linux
─ ✅ default triple: x86_64-unknown-linux-gnu
─ ✅ jank version: jank-0.1-alpha
─ ✅ jank cmake build type: Release
─ ✅ configured clang path: /nix/store/zc59v8j8rz75vkg4dispqcrh50d0lf97-clang-wrapper-23.1.0/bin/clang++ (found)
─ ✅ jank runtime initialized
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
