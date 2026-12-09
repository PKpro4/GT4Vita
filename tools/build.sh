#!/usr/bin/env bash
# Build engine/ for one target from the owner's prepared game inputs.
#
# usage: tools/build.sh <linux|i386|gcc|vita>
#   linux  x86-64 clang, WebGPU + SDL2 window   -> engine/build/native-gt4/ps2run
#   i386   32-bit clang, headless, software GS  -> engine/build/i386-gt4/ps2run
#   gcc    x86-64 GCC, headless, software GS    -> engine/build/gcc-gt4/ps2run
#   vita   vitasdk-hardfp GCC, SDL2 frontend     -> engine/build/vita-gt4/GT4Vita.vpk
#
# Needs engine/games/gt4/{core.elf,vu1/} (game data, gitignored), made once by
# engine/scripts/port.sh (see docs/PORT_NOTES.md, Phase 1). Generated C++ goes to
# engine/generated/gt4 (gitignored). JOBS caps parallel compiles (default 6).
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
engine=$here/engine game=$engine/games/gt4 generated=$engine/generated/gt4
export PATH="$here/tools/bin:$PATH"
ninja=$here/tools/bin/ninja
target=${1:?usage: tools/build.sh <linux|i386|gcc|vita>}
[ -f "$game/core.elf" ] || { echo "missing $game/core.elf (see docs/PORT_NOTES.md)" >&2; exit 1; }

# host tools and translation (eerecomp rewrites only units whose text changed)
if [ ! -x "$engine/build/tools/eerecomp" ] || [ ! -x "$engine/build/tools/vurecomp" ]; then
    cmake -S "$engine" -B "$engine/build/tools" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_MAKE_PROGRAM="$ninja" -DCMAKE_CXX_COMPILER="$here/tools/host-clang++" > /dev/null
    ninja -C "$engine/build/tools" eerecomp vurecomp
fi
touch "$game/entries.txt"
"$engine/build/tools/eerecomp" "$game/core.elf" --entries "$game/entries.txt" \
    --natives "$engine/runtime/src/natives.txt" --out "$generated" | tail -1
# vurecomp rewrites its files unconditionally, which would recompile them every time
if [ ! -f "$generated/vu1_table.cpp" ] || [ -n "$(find "$game/vu1" -newer "$generated/vu1_table.cpp" | head -1)" ]; then
    "$engine/build/tools/vurecomp" "$game/vu1" "$generated" | tail -1
fi

common=(-G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_MAKE_PROGRAM="$ninja" -DPS2_GENERATED="$generated")
headless=(-DPS2_WGPU=OFF -DPS2_WINDOW=OFF)
case "$target" in
linux) dir=native-gt4; flags=(-DCMAKE_CXX_COMPILER="$here/tools/host-clang++") ;;
i386)  dir=i386-gt4; flags=(-DCMAKE_CXX_COMPILER="$here/tools/host-clang++" "${headless[@]}"
           "-DCMAKE_CXX_FLAGS=-m32 -msse2 -mfpmath=sse" -DCMAKE_EXE_LINKER_FLAGS=-m32) ;;
gcc)   dir=gcc-gt4; flags=(-DCMAKE_CXX_COMPILER=g++ "${headless[@]}") ;;
vita)  export VITASDK=/usr/local/vitasdk-hardfp
       # sched1 and RTL PRE take half of GCC's time on the one-function-per-16-KiB units
       # and barely change the code (PORT_NOTES, Phase 2)
       dir=vita-gt4; flags=(-DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" -DPS2_WGPU=OFF -DPS2_WINDOW=ON
           "-DCMAKE_CXX_FLAGS_RELEASE=-O2 -DNDEBUG -fno-schedule-insns -fno-gcse") ;;
*) echo "unknown target $target" >&2; exit 2 ;;
esac
build=$engine/build/$dir
cmake -S "$engine" -B "$build" "${common[@]}" "${flags[@]}" ${PS2_EXTRA_CMAKE:-} > /dev/null
if [ "$target" = vita ]; then
    # The Vita's newlib has no C99 printf length modifiers (z, j, t, hh): it prints them as
    # text and skips the argument, so a later %s reads a number and crashes (PORT_NOTES).
    if grep -rn -E '%[-+ #0-9.*]*(z|j|t|hh)[diouxXn]' "$engine/host" "$engine/runtime" | grep -v host/profile.cpp; then
        echo "the printf formats above crash on the Vita; use %llu and a cast" >&2; exit 1
    fi
    ninja -C "$build" GT4Vita.vpk
    "$VITASDK/bin/arm-vita-eabi-size" "$build/ps2run"
    echo "built $build/GT4Vita.vpk"
else
    ninja -C "$build" ps2run
    echo "built $build/ps2run"
fi
