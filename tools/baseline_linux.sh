#!/usr/bin/env bash
# Phase 1 baseline: ps2-web-recomp's own scripts/port.sh, unchanged, turning the
# owner's GT4 ISO into the native Linux runner (upstream/ps2-web-recomp, pinned
# in docs/PORT_NOTES.md). Everything game-derived stays in upstream/ (gitignored).
#
# Workarounds for this machine only, neither touches upstream code:
#   CXX=tools/host-clang++  Bedrock picks the gentoo linker for arch clang
#   ninja -j$JOBS           7.6 GB RAM; port.sh runs ninja with its default -j
#
# usage: tools/baseline_linux.sh [port.sh options]   (GT4_ISO, JOBS override)
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
iso=${GT4_ISO:-$HOME/isos/gt4.iso}
jobs=${JOBS:-6}
shim=$(mktemp -d)
trap 'rm -rf "$shim"' EXIT
printf '#!/bin/sh\nexec /usr/bin/ninja -j%s "$@"\n' "$jobs" > "$shim/ninja"
chmod +x "$shim/ninja"
export CXX="$here/tools/host-clang++" PATH="$shim:$PATH"
cd "$here/upstream/ps2-web-recomp"
scripts/port.sh gt4 "$iso" --native-only "$@"
