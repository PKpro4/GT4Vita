#!/usr/bin/env bash
# Adds the hot-function natives (native/arm-compile/hot/natives_hot.txt) to engine/runtime/src/natives.txt and,
# only with --go, runs the full translation + build for the Vita with them linked (PS2_HOT_NATIVES=ON).
# The translation re-does every EE unit whose text changes and takes HOURS; without --go this script only
# edits natives.txt and prints what it would run. Undo: remove the lines it added (marked "hot natives").
# usage: bash tools/retranslate_natives.sh [--go] [vita|i386]
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
go=0; target=vita
for a in "$@"; do case "$a" in --go) go=1 ;; vita|i386) target=$a ;; *) echo "usage: $0 [--go] [vita|i386]" >&2; exit 2 ;; esac; done
list=$here/native/arm-compile/hot/natives_hot.txt
nat=$here/engine/runtime/src/natives.txt
added=0
while read -r addr rest; do
    case "$addr" in ''|'#'*) continue ;; esac
    if ! grep -qiE "^0*${addr}([[:space:]]|\$)" "$nat"; then
        printf '%s  # hot natives: %s\n' "$addr" "${rest#\# }" >> "$nat"; added=$((added+1))
    fi
done < "$list"
echo "natives.txt: $added address(es) added"
cmd="PS2_EXTRA_CMAKE=-DPS2_HOT_NATIVES=ON bash tools/build.sh $target"
if [ "$go" -ne 1 ]; then echo "not translating (needs --go, takes hours). It would run: $cmd"; exit 0; fi
# tools/build.sh calls cmake with fixed flags; PS2_HOT_NATIVES is passed through the environment as an extra define
cd "$here" && PS2_EXTRA_CMAKE="-DPS2_HOT_NATIVES=ON" bash tools/build.sh "$target"
