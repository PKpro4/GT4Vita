#!/bin/bash
# Builds and runs the VIF1 unpack equivalence test on the PC (synthetic data only): vif.cpp's unpack_inner (fast paths on) against a copy of the original.
set -e
cd "$(dirname "$0")/../../.."
OUT=${TMPDIR:-/tmp}/vifunpack_test
tools/host-clang++ -std=c++20 -O2 -g -Iengine/runtime/include -Iengine/runtime/src -Iengine/host \
  -Wl,--unresolved-symbols=ignore-all -fno-pie -no-pie native/tools/vifunpack/test.cpp -o "$OUT" 2>&1 | grep -E 'error' | head -20 || true
"$OUT" "$@"
