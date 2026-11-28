#!/usr/bin/env bash
# Build and run the harness: native/tools/vu1native/build.sh [chunks] [seed] [bench]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); root=$(cd "$here/../../.." && pwd)
out=${VU1NATIVE_BUILD:-/tmp/vu1native_build}; mkdir -p "$out"
CXX=${CXX:-g++}
$CXX -std=c++20 -O2 -DPS2_VU1NATIVE_HARNESS -I"$root/engine/runtime/include" -I"$root/engine/games/gt4" \
  "$here/harness.cpp" "$root/engine/games/gt4/vu1_natives.cpp" "$root/engine/generated/gt4/vu1_003.cpp" -o "$out/harness"
"$out/harness" "${@:-100000}"
