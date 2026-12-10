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


## Status table (Worker R, after the test 66 log)

Root cause of "0 batches" in test 66: both batch decoders (`gs::native_packet`, `render::geometry_packet`) only accepted GIF tags with
REGS = ST/RGBAQ/XYZ2 (0x512). The real GT4 VU1 chunks are ST/RGBAQ/**XYZF2** (0x412, NATIVE_RENDERER_DESIGN.md row 0xF1: z is 24 bit
in bits 4..27 of word 2, fog in bits 4..11 of word 3). Nothing ever matched, so state dropping ran alone. Both decoders now take 0x412
(own fog per vertex, no patching from the GS fog register) and 0x512; PC check covers both shapes (200 + 200 packets, vertex-level compare).

| Item | State | Switch |
|---|---|---|
| VU chunk -> vertex batch on the VU thread (XYZF2 + XYZ2) | done, fixed this round, PC-checked, never run on the game | PS2_RENDERER=native |
| Lazy-leader GS state dropping | done (worked in test 66: about 18-40% of writes dropped) | PS2_RENDERER=native |
| GS feature counters | done (test 66: only CT32 textures, modulate, DATE, alpha common) | always with native |
| PS2_RENDER_DEBUG: per reason counts (why a chunk was not converted / why the draw was refused), sampled batch-vs-original compare, `[render-debug]` line every 30 s | done | PS2_RENDER_DEBUG=1 |
| Skip VU1 work for repeated chunks: whole-state memo (regs + 16 KB memory + TOP/ITOP hashed, outputs and kicks replayed, every 32nd hit re-run and compared, self-off after 3 mismatches), `[vu-memo]` line | done, risky, never run | PS2_VU_MEMO=1 |
| Cached per-model vertex buffers + GPU matrix transform + GPU clip/cull | **not built, and cannot be finished safely without a run.** It needs (1) the pre-transform model data of every 27A8 variant (6 draw variants, morph, lit kinds, strip table, clipper fan) re-expressed as a vertex shader that matches the VU1 program bit for bit in fixed point, (2) the VU1 program skipped with its live-out registers replayed, (3) a way to compare picture against the oracle. The memo line (hit rate on real races) and `[render-debug]` compare are what decide whether it is worth it: if repeated inputs are rare in races, a VBO cache gains nothing. | none yet |
| NEON draw stage | not written (not useful while the render thread is the limit) | - |

Honest completion: about 75% of the scope is written; the remaining 25% is exactly the part that needs a measured Vita log first.

Next Vita test: `PS2_RENDERER=native PS2_RENDER_DEBUG=1 PS2_VU_MEMO=1`; read `[render-debug]` (tried / succeeded / reasons) and `[vu-memo]` (hit rate, MISMATCHES).

### Update: shadow compare, and the precise blocker of the GPU transform

* **PS2_RENDER_SHADOW=1** (`render/model.cpp`, hook `shadow_call` in vu_micro.cpp): every 16th 27A8 call is run with its input copied and its kicks recorded; a CPU model of the draw
  stage (matrix, divide, clamp, viewport, FTOI4, strip ADC) is computed from the INPUT layout of NATIVE_RENDERER_DESIGN.md 1.4/1.5/2.3 and compared word by word with what the program kicked.
  The `[render-shadow]` line says: chunks, layout wrong?, vertices compared, x/y/z/fog words exact / off by 1 / <16 / bigger (and the max), ST exact/close/bad, colour words differing, cull agreement
  for both winding conventions. Read it first: it tells whether the input layout I assumed is right and how close a float model gets, which is exactly what a vertex shader has to reach.
* **GPU transform + per-chunk VBO + GPU clip/cull: blocked, precisely.** The existing hw vertex shader (hw.cpp ~1411) takes screen-space `a_pos`; a model-space shader is a SECOND vertex shader,
  and every fragment-program variant that hw.cpp links (per TFX/alpha/test/fog/wrap/palette key) would have to be linked a second time, plus uniforms for M0..M3/S/O/C, plus the speed agent's GL state
  cache made aware of the new program. That is a rewrite of the program-variant plumbing in a 280 KB file and cannot be validated without drawing a frame. Order to do it: (1) read `[render-shadow]`
  (layout and rounding must match), (2) read `[vu-memo]` hit rate (if repeated inputs are rare, a VBO cache gains nothing), (3) then add the second vertex shader behind its own switch.
  Everything it needs on the CPU side (extraction, model math, compare) exists now in model.cpp.

Honest completion: about 80%. The remaining item is blocked on the two log lines above, not on more code reading.

### Update (Worker P3): PS2_RENDER_GPU_XFORM=1 (default off), data path only

`render/model.cpp`: on the sampled 27A8 calls (same hook as PS2_RENDER_SHADOW, every 16th call, `shadow_on()` is now true for either switch) the static chunk input (positions, ST+strip table,
colours, GIF tag; matrix block excluded) is hashed (FNV-1a 64) into a model buffer cache (packed VBO-style vertices, raw copy kept so a hash collision is caught, 4 MB budget, cleared when full).
Each sampled call is computed twice on the CPU, from the cached buffer + live matrix and directly from live memory (must be bit identical), and the cached result is compared with the real kick.
`[render-gpuxf]` lines: hit/miss/fallback, hits with a new matrix (the case a GPU matrix uniform gains), MB uploaded, MISMATCH cache/real; auto-off after 8 mismatches. Compile-checked (Linux, Vita) and run on a synthetic chunk only.
**Not built:** skipping the VU1 program (needs a hook in vu_micro.cpp and the live-out replay) and the model-space GL vertex shader in hw.cpp. So this measures whether a cache would hit and proves the buffer+matrix data path; nothing is faster yet. Nothing measured on device.
