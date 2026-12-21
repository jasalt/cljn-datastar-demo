#!/usr/bin/env bash
# Env: JANK (default: jank).
cd "$(dirname "$0")"
JANK=${JANK:-jank}
for f in repro control; do
  "$JANK" run "$f.jank"
  echo "$f.jank exit status: $?"
done
