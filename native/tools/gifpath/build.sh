#!/bin/bash
# Equivalence harness for PS2_FAST_GIF (docs: engine/runtime/src/gs/gs.cpp write_packed_run, gif.cpp walk_fast,
# hw.cpp draw): feeds one synthetic GIF stream (no game data) to the reference path (PS2_FAST_GIF=0) and to the
# fast path, in two runs of the same binary, and compares what each leaves: the whole GS State after every
# chunk, the open batch, and every batch handed to run() (vertices, Setup, box) with the chunk it was flushed in.
# Usage: bash native/tools/gifpath/build.sh [packets]   (default 1,200,000)
set -e
cd "$(dirname "$0")/../../.."
OUT=${TMPDIR:-/tmp}/gifpath_test
mkdir -p "$OUT"
# A copy of hw.cpp whose run(Batch &) hands the batch to the harness instead of drawing (the test never has a GL).
sed 's|^void run(Batch &b) {|void run(Batch \&b) { gifpath_capture(b.v.data(), b.v.size(), \&b.s, sizeof b.s, b.minx, b.miny, b.maxx, b.maxy); }\nvoid run_unused(Batch \&b) {|' \
    engine/runtime/src/gs/hw/hw.cpp > "$OUT/hw_patched.cpp"
grep -q gifpath_capture "$OUT/hw_patched.cpp"
tools/host-clang++ -std=c++20 -O2 -g -DPS2_HW -Iengine/runtime/include -Iengine/runtime/src -Iengine/runtime/src/gs -Iengine/runtime/src/gs/hw -Iengine/host \
  -Dhw_cpp_path=\"$OUT/hw_patched.cpp\" -Wl,--unresolved-symbols=ignore-all -fno-pie -no-pie -Wno-unused-function \
  native/tools/gifpath/test.cpp -o "$OUT/gifpath" 2>&1 | grep -E 'error' | head -20 || true
N=${1:-1200000}
"$OUT/gifpath" 0 "$N" "$OUT/log0.bin" > "$OUT/run0.txt" 2>/dev/null
"$OUT/gifpath" 1 "$N" "$OUT/log1.bin" > "$OUT/run1.txt" 2>/dev/null
cat "$OUT/run0.txt" "$OUT/run1.txt"
if cmp "$OUT/log0.bin" "$OUT/log1.bin"; then echo "gifpath: PASS (reference and fast logs identical, 0 mismatches)"; else echo "gifpath: FAIL"; exit 1; fi
"$OUT/gifpath" race
