#!/usr/bin/env bash
# Print the source directory of cljn-datastar, fetching the pinned commit once.
# CLJN_DATASTAR: use a local checkout instead.
set -euo pipefail
cd "$(dirname "$0")"
url=https://github.com/jasalt/cljn-datastar
rev=1c9372bcae3a692794488a87476a3e046c35e450
dir=${CLJN_DATASTAR:-}
if [[ -z $dir ]]; then
  dir=deps/cljn-datastar
  if [[ $(git -C "$dir" rev-parse --verify -q HEAD 2>/dev/null) != "$rev" || ! -e $dir/.git ]]; then
    rm -rf "$dir"
    mkdir -p "$dir"
    git -C "$dir" init -q
    git -C "$dir" fetch -q --depth 1 "$url" "$rev"
    git -C "$dir" -c advice.detachedHead=false checkout -q FETCH_HEAD
  fi
fi
[[ -d $dir/src/cljn_datastar ]] || { echo "No cljn-datastar in $dir" >&2; exit 1; }
echo "$dir/src"
