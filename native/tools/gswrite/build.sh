#!/bin/bash
# Builds and runs the write_row8_raw/write_row32_raw equivalence test on the PC (synthetic data only).
set -e
cd "$(dirname "$0")/../../.."
OUT=${TMPDIR:-/tmp}/gswrite_test
tools/host-clang++ -std=c++20 -O1 -g -Iengine/runtime/include -Iengine/runtime/src -Iengine/runtime/src/gs -Iengine/host \
  -Wl,--unresolved-symbols=ignore-all -fno-pie -no-pie native/tools/gswrite/test.cpp -o "$OUT" 2>&1 | grep -E 'error' | head -20 || true
"$OUT"
