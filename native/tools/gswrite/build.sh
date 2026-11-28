#!/bin/bash
# Builds and runs the GS image transfer equivalence test on the PC (synthetic data only): fast paths and the switched-off paths against the write_row reference.
set -e
cd "$(dirname "$0")/../../.."
OUT=${TMPDIR:-/tmp}/gswrite_test
tools/host-clang++ -std=c++20 -O2 -g -Iengine/runtime/include -Iengine/runtime/src -Iengine/runtime/src/gs -Iengine/host \
  -Wl,--unresolved-symbols=ignore-all -fno-pie -no-pie native/tools/gswrite/test.cpp -o "$OUT" 2>&1 | grep -E 'error' | head -20 || true
"$OUT" "$@"
