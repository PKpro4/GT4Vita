# Renderer rewrite (PS2_RENDERER=native, default OFF)

Written in the PaRappa 2 spirit (docs/PARAPPA2_LESSONS.md). Status: compile-checked (Linux and Vita runtime) and the
VU-thread logic checked on the PC with a stubbed queue (`bash native/tools/render_check/build.sh`). **Never run on the game
or the Vita.** The old hw renderer stays the oracle and the fallback; the switch off means the old path, byte for byte.

## What is native now

| PaRappa 2 item | State here |
|---|---|
| VU1 chunk straight to a vertex batch, no GIF round trip per vertex | **Done** (`render/render.cpp`, `geometry_packet`): at `gif::out` on the VU thread a chunk packet (one PRE tag, PACKED ST/RGBAQ/XYZ2) becomes ONE `queue::kNativeBatch` message of ready `gs::Vertex` structs. The render thread (`render::apply_batch` -> `gs::native_vertices` -> `hw::draw_strips`) only patches fog/UV from its registers and draws. This moves the per-vertex decode (about 16-17% of the render thread, which is full) onto the VU thread, which waits 7-8 s of every 30 s on the render ring. |
| Lazy-leader state cache: identical state is not applied again | **Done** (`state_packet`): the VU thread keeps a shadow of the A+D registers the render thread holds. A state packet is cut to the registers that really changed; if none did it is not sent. No `g_setup_generation` bump for an unchanged register, so the Setup cache (PS2_STATE_CACHE) stays valid. |
| Only the GS features the game really uses; fall back for the rest | **Counters done** (`[render] GS features` line every 30 s: TEX0 formats, TFX, ALPHA common/other, alpha test, DATE, PABE, FBA, COLCLAMP, dither, FBMSK, fog, PRIM bits). The fallback is the old emulation. Read the numbers from a real log before deciding what a later native fragment shader must implement. |
| GL submission thread with a command ring | **Already present**: the render thread and its rings (`gs/queue.cpp`) are exactly this; the VU thread now feeds it batches. |
| GL state + sampler caches | **Already present** (speed agent, `PS2_GL_CACHE`, default on). |
| Texture/CLUT cache keyed on CLUT content stamps | **Present, off**: Track A/C pieces (`PS2_CLUT_CACHE`, `PS2_CLUT_SAME`, `PS2_STATE_CACHE`). Not redone. |
| Per-model cached vertex/index buffers (VBOs) with GPU matrix transform, clip/cull on the GPU | **NOT built.** It needs (a) the chunk BEFORE the VU1 program runs (pre-transform positions + matrix block), (b) a new vertex shader variant in hw.cpp that takes model space positions and the MVP matrix, and (c) skipping the VU1 program, which means emulating its live-out registers (`NativeLiveOut` in vu_micro.cpp), because later programs reuse the matrix registers when the operand says "no reload". None of that can be written safely without running it. Design: NATIVE_RENDERER_DESIGN.md 3.2 and 4.3. Do this after the numbers from this step. |

## Safety rules the code follows

* A state packet is cut only when **every** register in it is a plain store (CLAMP, TEX1, XYOFFSET, SCISSOR, ALPHA, TEST, FRAME,
  ZBUF, FBA, PABE, COLCLAMP, DTHE, DIMX, TEXA, FOGCOL, MIPTBP, ...). TEX0 only with CLD=0. TEX2, TEXFLUSH, transfer registers,
  SIGNAL/FINISH/LABEL: the whole packet goes through unchanged and the shadow is forgotten (`invalidate`).
* Anything that is not a recognised state or geometry packet (PATH2/PATH3 data, other tags, reset/state-load queue messages) forgets
  the shadow. `note_other` in `run_vu_thread` covers queue messages in the exact order the VU thread sees them.
* A geometry packet that is not exactly the chunk shape (ADC vertex, no PRE, other register list, > 700 vertices) is posted as the
  original GIF packet. A batch the render thread cannot draw natively (CPU raster draw, vertex outside the GS range, half-built
  primitive in the queue) is **rebuilt into the identical GIF packet** (`rebuild_packet`) and walked the old way. The PC check
  proves the rebuilt packet equals the original on 200 random packets.
* No game code or data is read or changed; no VU1 program is skipped.

## How to verify (when a test is allowed)

1. Same race, `PS2_RENDERER=native` off vs on, **same screenshot** at the same frame (capture::prim logs from `PS2_GS` capture
   also work: draws per frame must match).
2. Read the `[render]` lines: `came back as GIF packets` should be near 0, `dropped` percent shows the lazy-leader gain.
3. Render-thread share "GIF packets" in the sampler should fall, VU thread "waits on render ring" should fall too.
4. If the picture differs: switch off. Suspect order: state dropping (a register with a hidden side effect), then batches.

PC check: `bash native/tools/render_check/build.sh` (no game, no GL).
