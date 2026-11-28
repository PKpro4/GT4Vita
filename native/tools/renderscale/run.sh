#!/bin/bash
# Extracts the pure arithmetic block of hw.cpp (between RS-PURE-BEGIN and RS-PURE-END) and tests it on the PC.
set -e
here="$(cd "$(dirname "$0")" && pwd)"
hw="$here/../../../engine/runtime/src/gs/hw/hw.cpp"
out="${TMPDIR:-/tmp}/renderscale_$$"
mkdir -p "$out"
{
  echo '#include <cstddef>'
  echo '#include <cstdint>'
  sed -n '/RS-PURE-BEGIN/,/RS-PURE-END/p' "$hw"
} > "$out/block.hpp"
g++ -std=c++20 -O2 -Wall -Wextra -I"$out" -o "$out/test" "$here/test.cpp"
"$out/test"
rm -rf "$out"
