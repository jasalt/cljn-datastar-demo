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
