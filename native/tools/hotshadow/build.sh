#!/usr/bin/env bash
# bash native/tools/hotshadow/build.sh [iterations] [seed]   (32-bit x86 build; the guest pointer shim needs 4-byte pointers)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); root=$(cd "$here/../../.." && pwd)
out=${HOTSHADOW_BUILD:-/tmp/hotshadow_build}; mkdir -p "$out"
${CXX:-$root/tools/host-clang++} -m32 -std=c++20 -O2 -Wno-return-type-c-linkage -I"$root/native/arm-compile/shim" -I"$root/native/arm-compile/hot" "$here/harness.cpp" -o "$out/harness"
"$out/harness" "$@"
