#!/usr/bin/env bash
# Builds vitaGL (Rinnegatamante/vitaGL, LGPL-3.0) for the Vita hardware GS renderer into
# upstream/vitaGL (gitignored): the commit the hardfp SDK ships (r1488), hardfp, with
#   STORE_DEPTH_STENCIL=1  each render target keeps its depth across target switches;
#   HAVE_SHADER_CACHE=1    compiled shaders are kept in ux0:data/shader_cache/GT4V00001
#                          (a shader takes about half a second to compile on the Vita);
#   LOG_ERRORS=1           vitaGL reports GL errors and allocation failures through
#                          sceClibPrintf, which host/vita.cpp sends to log.txt.
# VITAGL_SRC=<git url or local clone> overrides where it is cloned from.
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
dir=$here/upstream/vitaGL
commit=2bdbe895ddc6a7e410a9ea55a8f53d8173c61ad8
[ -d "$dir/.git" ] || git clone -q "${VITAGL_SRC:-https://github.com/Rinnegatamante/vitaGL}" "$dir"
git -C "$dir" checkout -q "$commit"
export VITASDK=/usr/local/vitasdk-hardfp  # the hardfp SDK, whatever the shell has set (as tools/build.sh)
export PATH=$VITASDK/bin:$PATH
make -C "$dir" clean > /dev/null
make -C "$dir" -j"$(nproc)" STORE_DEPTH_STENCIL=1 HAVE_SHADER_CACHE=1 LOG_ERRORS=1 > "$dir/build.log" 2>&1 || { tail -20 "$dir/build.log"; exit 1; }
echo "built $dir/libvitaGL.a"
