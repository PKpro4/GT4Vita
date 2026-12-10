#!/bin/bash
# Builds capreplay against the i386 build's runtime and game libraries (engine/build/i386-gt4, run `ninja` there first).
# Usage: native/tools/capreplay/build.sh   -> $CAPREPLAY_OUT (default /tmp/capreplay_build)/capreplay
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); root=$(cd "$here/../../.." && pwd)
b=$root/engine/build/i386-gt4
out=${CAPREPLAY_OUT:-/tmp/capreplay_build}; mkdir -p "$out"
"$root/tools/host-clang++" -m32 -msse2 -mfpmath=sse -std=c++20 -O2 -I"$root/engine/runtime/include" -I"$root/engine/runtime/src" -I"$root/engine/runtime/src/gs" \
  "$here/capreplay.cpp" "$root/engine/games/gt4/vu1_natives.cpp" -o "$out/capreplay" \
  -Wl,--wrap=_ZN3ps22gs6raster4drawERKNS0_5StateEPKNS0_6VertexEi "$b/libps2game.a" "$b/libps2runtime.a" /usr/lib32/libz.so /usr/lib32/libGLESv2.so /usr/lib32/libEGL.so
echo "built $out/capreplay"
