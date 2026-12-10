#!/usr/bin/env bash
# Builds vitaGL (Rinnegatamante/vitaGL, LGPL-3.0) for the Vita hardware GS renderer into
# upstream/vitaGL (gitignored): master of 2026-11-08 (e1473ff; the hardfp SDK ships 2bdbe89), hardfp, with
#   STORE_DEPTH_STENCIL=1  each render target keeps its depth across target switches;
#   HAVE_SHADER_CACHE=1    compiled shaders are kept in ux0:data/shader_cache/GT4V00001
#                          (a shader takes about half a second to compile on the Vita);
#   LOG_ERRORS=1           vitaGL reports GL errors and allocation failures through
#                          sceClibPrintf, which host/vita.cpp sends to log.txt.
# and tools/vitagl-link-guard.patch: glLinkProgram leaves a program unlinked when a shader
# did not compile (vitaGL compiles at link time and would crash in SceGxm), so the
# renderer skips those draws and logs it instead;
# and tools/vitagl-native-color.patch: a fragment shader with a __nativecolor entry (it reads
# the frame through FRAGCOLOR) gets its COLOR output declared __regformat, as the Cg compiler
# requires;
# and tools/vitagl-finish.patch: glFinish ends the scene instead of beginning an empty one on
# the bound framebuffer (as upstream 74c5a4a), so each GPU wait stops loading and storing a
# whole target for nothing;
# and tools/vitagl-depth-off.patch: vglSetFramebufferDepthOff(fbo, off) begins the
# framebuffer's scenes without a depth/stencil surface, so the renderer's targets that never
# use depth stop loading and storing it on every scene;
# and tools/vitagl-scene-hook.patch: vgl_scene_hook is told when each scene begins (with its
# framebuffer) and is submitted, so hw.cpp can time every scene on the GPU from query_fence.
# and tools/vitagl-fence.patch: vglSceneFlush() ends the open scene without sceGxmFinish and returns the fence value the GPU writes to query_fence (PS2_GPU_FENCE waits for one scene, not the queue).
# and tools/vitagl-fastpath.patch: glDrawArrays/Elements keep up to 8 patched fragment programs per program (blend state key)
# instead of calling the shader patcher on each blend change, and vglReadTexRect() reads a render-target rectangle through a
# GPU transfer into an uncached-RAM bounce buffer (CDRAM reads by the CPU run at ~20 MB/s). See docs/VITAGL_STUDY.md.
# VITAGL_SRC=<git url or local clone> overrides where it is cloned from.
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
dir=$here/upstream/vitaGL
commit=e1473ffa06246ca283a923cc4b92b0fbc80ec897
[ -d "$dir/.git" ] || git clone -q "${VITAGL_SRC:-https://github.com/Rinnegatamante/vitaGL}" "$dir"
git -C "$dir" checkout -q -- .
git -C "$dir" checkout -q "$commit"
git -C "$dir" apply "$here/tools/vitagl-link-guard.patch"
git -C "$dir" apply "$here/tools/vitagl-native-color.patch"
git -C "$dir" apply "$here/tools/vitagl-finish.patch"
git -C "$dir" apply "$here/tools/vitagl-depth-off.patch"
git -C "$dir" apply "$here/tools/vitagl-scene-hook.patch"
git -C "$dir" apply "$here/tools/vitagl-fence.patch"
git -C "$dir" apply "$here/tools/vitagl-fastpath.patch"
export VITASDK=/usr/local/vitasdk-hardfp  # the hardfp SDK, whatever the shell has set (as tools/build.sh)
export PATH=$VITASDK/bin:$PATH
make -C "$dir" clean > /dev/null
make -C "$dir" -j"$(nproc)" STORE_DEPTH_STENCIL=1 HAVE_SHADER_CACHE=1 LOG_ERRORS=1 > "$dir/build.log" 2>&1 || { tail -20 "$dir/build.log"; exit 1; }
echo "built $dir/libvitaGL.a"
