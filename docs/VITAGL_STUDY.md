# vitaGL study (per-draw CPU cost, readbacks, build flags)

Nothing here was run on a device; the vitaGL build and VPK link were checked only. vitaGL is `upstream/vitaGL`
(commit e1473ff + six patches in `tools/`, built by `tools/build_vitagl.sh`). Source refs are to that tree.

## Costs found
- **Draw path** (`custom_shaders.c`, `_glDrawArrays_CustomShadersIMPL`): per draw it does
  `setup_frag_program`, a texture-unit loop (`sceGxmSetFragmentTexture` each draw), `align_attributes`, packed/unpacked
  analysis, `patch_vertex_program` (already an MRU + hash cache in `utils/gxm_utils.c` `vglCreateVertexProgram`),
  `upload_uniforms` (only when dirty), one `gpu_alloc_mapped_temp` + `sceClibMemcpy` of the client vertex array
  (circular pool, 32 MB; `vgl.c` `vgl_reserve_data_pool`), `sceGxmSetVertexStream`, `sceGxmDraw`.
  Most of this is a few compares; the GXM calls dominate. No profile data exists (`HAVE_PROFILING=1` adds a
  `sceKernelGetProcessTimeLow` per draw, a syscall, so it is not on).
- **Blend changes** (`setup_frag_program`): every blend-state change called `sceGxmShaderPatcherCreateFragmentProgram`
  and never released the result. The GS renderer changes blend modes constantly. FIXED (below).
- **Readbacks**: hw.cpp already reads texture memory directly after a fence wait (`download()` in hw.cpp ~2554-2640).
  Render-target textures live in CDRAM (`gpu_alloc_mapped_aligned_for_gpu_inner` tries VRAM first); the CPU
  reads that memory at about 20 MB/s (PORT_NOTES.md line 810). vitaGL's own `glReadPixels` does `sceGxmFinish` when the
  read fb is the bound one (framebuffers.c:775-781) and a transfer to a temp buffer; `glCopyTexSubImage2D` is a CPU copy.
- **Texture upload** (`glTexImage2D` -> `gpu_alloc_texture`, gpu_utils.c:393): frees and reallocates CDRAM and memcpys
  every time; `glTexSubImage2D` on a texture used in the last frames first copies the whole texture to a new block
  (textures.c ~983). hw.cpp avoids the latter by writing straight into texture memory.
- **Scene begin/end** (gxm.c `scene_reset`): every FBO switch ends and begins a GXM scene (sceGxmBeginScene with
  NULL sync objects); depth is force-loaded/stored (STORE_DEPTH_STENCIL) unless `vglSetFramebufferDepthOff`.
- vitaGL has no async readback: only `sceGxmFinish` or the query fence we exposed (`vglSceneFlush`).

## Changed: `tools/vitagl-fastpath.patch` (applied last by `tools/build_vitagl.sh`)
1. **Fragment program cache**: each program keeps 8 patched fragment programs keyed by blend raw + float-target flag
   (`vgl_rebuild_frag_program`, custom_shaders.c). Reset in `glCreateProgram` and `glLinkProgram`. Saves a patcher call per
   blend change (a hit is a loop of up to 8 compares). Programs are never released by vitaGL, so pointers stay valid.
2. **`vglReadTexRect(x, y, w, h, dst, dst_stride)`** (+ `vglReadTexRectStats`): for the bound GL_TEXTURE_2D (RGBA8888 only)
   runs `sceGxmTransferCopy` (linear to linear, the 2D unit, not the 3D queue) into a 1 MB GXM-mapped bounce buffer in
   uncached main RAM, `sceGxmTransferFinish`, then memcpys rows to `dst`. Returns GL_FALSE when not applicable
   (other format, rectangle outside, buffer failed): read the texture memory as now. The caller must still wait for the
   scene fence first. It is an experiment: uncached LPDDR reads may or may not beat CDRAM reads; the stats
   (xfer_us, copy_us, bytes) in the next log will say. No cache-invalidate call exists in the userland SDK, so a cached
   bounce buffer was not attempted.

## Build flags (unchanged, with reasons)
On: `-O3 -ffast-math -mtune=cortex-a9 -mfpu=neon` (Makefile default), STORE_DEPTH_STENCIL=1, HAVE_SHADER_CACHE=1, LOG_ERRORS=1.
Rejected:
- `NO_DEBUG` (SKIP_ERROR_HANDLING): saves a few compares per call, loses the GL error and allocation logs we rely on.
- `TEXTURES_SPEEDHACK`: stops `last_frame` tracking, so `glDeleteTextures` and `glTexSubImage2D` free memory the GPU may still read.
- `DRAW_SPEEDHACK` / `DRAW_SPEEDHACK=2`: pass client vertex pointers straight to the GPU; needs the vertex data in GXM-mapped memory (ours is not).
- `HAVE_VERTEX_LAYOUT_CACHE`: `glVertexAttribPointer` bumps the layout version whenever the pointer changes, and our client arrays change pointer on every batch, so it would only add misses.
- `SAMPLERS_SPEEDHACK`: dereferences texture-unit slots without a NULL check; saves one branch per unit.
- `HAVE_UNFLIPPED_FBOS`: flips FBO orientation and culling; would break the renderer's flip assumptions.
- `SINGLE_THREADED_GC`: moves frees from the GC thread onto the render thread, the bottleneck.
- `MATH_SPEEDHACK`, `PRIMITIVES_SPEEDHACK`, `INDICES_*`: fixed-function or index paths we do not use / negligible.
- `PHYCONT_ON_DEMAND`, `SHARED_RENDERTARGETS`: memory-layout changes, not CPU wins, untestable here.

## Integration steps for hw.cpp (for the lead; not edited)
1. In `download()` (hw.cpp ~2560-2630, `#ifdef __vita__` branch), after `gpu_wait_for(t, false, 1)` and `glBindTexture`:
   declare `extern "C" GLboolean vglReadTexRect(GLint,GLint,GLsizei,GLsizei,void*,uint32_t) __attribute__((weak));`
   and, behind an env switch (e.g. `PS2_GPU_BOUNCE=1`), replace the per-run `std::memcpy(g_row, in, w*4)` source: for each
   run `[x0,x1) x [y0,y1)` that is not `t.scaled`, call `vglReadTexRect(x0, y0, w, y1-y0, g_bounce, w*4)` into a
   `std::vector<uint32_t>` (w*h words) and set `in = g_bounce`, `stride = w`, `in_ram = true` (the existing flag already skips the row memcpy).
   If it returns GL_FALSE, fall through to the current code. The texel hash check (`texel_hash`) keeps reading texture memory; leave it.
2. Same for the CLUT 16x16 read at ~3350 (`glReadPixels` call site) if it is a texture-memory read there; per-call overhead of a transfer is small but one call per 16x16 may not pay: measure with the stats first.
3. Log once per window: call `vglReadTexRectStats(&calls,&bytes,&xfer,&copy)` and print deltas with `%llu` (cast to unsigned long long; never `%zu`).
   Compare MB/s = bytes / (xfer_us + copy_us) with the old ~20 MB/s; if worse, keep the switch off.
4. Further ideas needing GS-side changes (not done): sample the target through a GPU shader for CLUT lookups instead of downloading (CLUT downloads were
   ~120 per 30 s), and batch several reads of one target behind a single fence wait.
