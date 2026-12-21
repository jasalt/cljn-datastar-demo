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
