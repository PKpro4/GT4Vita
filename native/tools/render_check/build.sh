#!/bin/bash
# Builds and runs the PC check of the native renderer's VU-thread logic (stubbed queue, no game, no GL).
set -e
cd "$(dirname "$0")/../../.."
out=${TMPDIR:-/tmp}/render_check
g++ -std=c++20 -O1 -g -Wall -Iengine/runtime/include -Iengine/runtime/src native/tools/render_check/test.cpp engine/runtime/src/render/render.cpp engine/runtime/src/render/model.cpp -o "$out"
"$out"
