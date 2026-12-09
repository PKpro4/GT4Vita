# Lessons from the PaRappa 2 Vita port (what made it run at ~60 fps)

Source: the port's git log and `port/docs/*.md` (sim_findings.md, renderer_status.md) in
`vita/parappa2-vita`. Numbers are from those notes (device logs and host sim runs).

Device speed history: menus 60 fps; stage 1 play ~32 fps (res 75%) -> mostly 60 fps at the end.
Intro scene: wall 43 ms/frame at round 14, ~1500 draws, ~6600 GL commands per frame, later cut a lot.

## 0. The big idea
Not an emulator and not a rewrite of the game. Keep the game's own decompiled C/C++, and replace only what
talks to PS2 hardware with a compatibility layer (`port/ps2shim`, `port/gs`, `port/render`, `port/audio`).
Exact matching of the code is not needed; functional C is fine.

## 1. Graphics: do NOT emulate the GS pixel by pixel
1. **GS emulation layer on vitaGL** (`port/gs/gs_gl.c`). The game builds GIF packets; the layer interprets them
   (PRIM, TEX0, ALPHA, TEST, FRAME/ZBUF, CLUT) and turns them into GL draws. Emulated 4 MB GS VRAM only for
   LOADIMAGE/STOREIMAGE.
2. **Only implement GS features the game really uses.** Counters (`GSFEAT`) over 9000 frames showed fog,
   PABE, DATE, FBMSK, FBA etc. are used 0 times, so they were skipped. Overbright (colour > 0x80) and region
   clamp were used and got special handling.
3. **Software reference renderer** (`gs_soft.c`) as an oracle. Every GL fix was checked by replaying recorded
   frames with both and comparing (mean abs error).
4. **GS command recorder + desktop replay** (`gs_rec.c`, `port/glreplay`): record frames on the Mac sim, replay
   with GL, soft, GL thread, VBO, merge, etc., and check "pixel identical" before putting anything on the device.

## 2. Replace the VU1 microcode (the biggest win)
- Models are drawn by VU1 microprograms fed by VIF/DMA chains. First step: a **software VU1 in C**
  (`port/render/pr_vu1.c`) that interprets the chains and outputs triangles.
- Then a **fast path**: indexed vertex arrays straight to `gs_draw_indexed()`, no GIF round trip (bit identical).
- Then a **native 3D path** (`port/native/pr_native.c`): each model node is compiled once into a cached
  vertex/index description; every frame only the matrix is applied. **GPU transform mode** (vertices
  transformed by GL with a matrix) halved the walk CPU (11.2 s -> 3.8 s over 6500 frames) and is the Vita
  default. Clip/cull on the GPU path, back-face sign from the chunk header (a wrong sign hid the whole stage 1 shop).
- Dynamic nodes (shape / cluster skinning) also native, positions refreshed per walk, NEON for the skin blend.
- NEON for refmap UVs (4 vertices at a time) and 4x4 matrix multiply.
- **Skip work that did not change**: skip `CalculateCurrentMatrix` when animation/time/base/flags unchanged
  (checked with a recompute+compare mode: 0 mismatches), skip nodes whose AABB is outside a clip plane,
  skip the node fingerprint check unless an epoch changed.

## 3. Cut GL calls (vitaGL is CPU-bound per draw)
- Draw cost was per call, not per pixel, so render scale alone did not help.
- **Per-range state cache with lazy leaders**: ranges with identical GS state skip writing registers
  (leader+begin skipped for 86% of ranges instead of 21%).
- **GL state cache**, **sampler parameter cache** (glTexParameteri 660 -> 180 per frame), blend/depth shadow state.
- **VBOs for static model nodes** (GL calls/frame 8432 -> 5768 on the intro), kept bound across ranges.
- Optional merge of small draws (left off: small pixel differences).
- Calls per intro frame went 4004 -> 3102 -> lower with each step; each step was verified with a GL call hash.

## 4. Threading
- **GL submission thread** (`gl_queue.c`): all GL calls go into an 8 MB ring and run on a GL thread on core 1,
  one frame behind the game. Game + EE threads pinned to core 0, audio on core 2.
- Loader: file reads + LZSS decode on a worker thread, texture transfers yield at a 7 ms frame budget.
- Audio: read-ahead thread, no file I/O under the audio lock, higher mixer priority.

## 5. Kill hidden per-frame costs (found with a profiler)
- Host profile (`P2_PROF`): 36% of samples were `clock_gettime` from per-walk/per-draw timers. Timers now run
  every 8th frame only.
- The noodle (menderer) effect did 4096 `sinf` + a 16 KB VRAM upload every frame; made it write once, later
  rebuilt as indexed triangle lists (title frames -45% host profile).
- Texture cache: 320 entries / 28 MB, hash pre-filter, CLUT content stamps (title cycled ~200 texture+palette
  variants and thrashed a 96 entry cache). Texture hash index, CLUT stamp memo.
- Image uploads written as row runs; pages only marked changed when a pixel really changes.
- VRAM read-back (glReadPixels) only for rows drawn, no glFinish in normal frames.
- Built the GS layer at -O3 (it was -O0 at the start!), prlib/nalib at -O3, 444 MHz clocks.
- Page-aligned local->local copy for the loading wipe (it copied 640x224 per pixel per frame).

## 6. Present / pacing
- Adaptive vsync: a frame over 16 ms is shown at once (20 ms frames = 50 fps, not 30). The "27 fps scenes"
  were vsync quantisation.
- Resolution option (100/75/50%) and 4:3 picture with bars.

## 7. Correctness bugs that looked like speed or "black screen" problems
- Back-face sign, Z32 depth mapped to the game's 24-bit range, far clip following camera depth,
  TIM2 alignment relative to file start, overlay packed fields rebased by mistake, NULL handle SIGSEGV on ARM
  (PS2 address 0 is readable), TEXA == 0 semantics, overbright excess pass.

## 8. Workflow (this mattered more than any single trick)
1. Host simulator on the Mac that runs the real game code with a null GL backend: deterministic, profiled,
   scripted pad input, `P2_FIXCLOCK` for repeatable runs.
2. Record GS streams, replay desktop, compare against the soft renderer.
3. Device heartbeat log every 5 s: logic / walk / flush / present / swap ms, draws, tris, GL commands, readbacks,
   GL thread busy/wait. Read it to know whether game thread or GL thread is the limit.
4. One change at a time, with an A/B check that output is identical, then a device test.

## 9. What transfers to GT4Vita, and what does not (suggestions, NOT tested on GT4)
Difference: PaRappa 2 was rebuilt from a matching decompilation, so the game's C++ code could be changed.
GT4Vita recompiles the EE binary and emulates the GS, so the rewrite points are the VU1 / GS boundary, not the game code.

Transfers directly:
- **Measure first.** Per-thread timing heartbeat (game thread / GL thread / swap / GL commands per frame) tells
  which side is the limit. GT4Vita already has a stage sampler and CLUT counters: keep every change A/B-checked.
- **Record GS/GIF frames of a race and replay them on the PC** against a software reference with a pixel-diff.
  This is what made risky GL changes safe in PaRappa 2.
- **VU1 -> native geometry.** The biggest PaRappa 2 win was cutting the VU1 microcode out: cached per-model
  vertex/index data, GL transforms with a matrix, no GIF round trip. In GT4 the cut point described in
  NATIVE_RENDERER_DESIGN.md (at the MSCAL) is the same idea.
- **Fewer GL calls, not fewer pixels.** vitaGL cost is per draw call: state cache, sampler cache, vertex buffers,
  lazy "leader" state (skip re-applying identical GS state). Render scale alone did not help PaRappa 2.
- **GL submission thread** with a command ring, one frame in flight, game on core 0, GL on core 1, audio on core 2.
- **Only implement the GS features the game uses** (count them over a long recording).
- **Texture/CLUT cache keyed on the sampled CLUT contents** with a hash pre-filter. GT4's ~90,000 CLUT loads per
  30 s that force GPU flushes are the equivalent of PaRappa 2's early CLUT-generation thrash; PaRappa 2 fixed it by
  stamping CLUT content per slot and not re-decoding textures when an unrelated CLUT changes.
- **Hidden per-frame costs**: look at the profiler for timers, per-frame uploads of unchanged data, -O0 files.
- Row-run image uploads, mark pages changed only if a pixel really changed, read back only the rows drawn.

Does not transfer: editing game logic (e.g. skipping matrix recomputation when unchanged) needs source, so it only
applies where GT4's decompilation is hooked in (README plan item 3).

Honest note: GT4 draws far more per frame than PaRappa 2 (README: ~640,000 primitives per 30 s), so expect the
native renderer to help but not reach 60 fps; EE side time must be attacked too.
