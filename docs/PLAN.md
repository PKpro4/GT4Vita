# GT4Vita: the plan to PS2-like speed (written 2026-11-25, after test 41)

The aim is for GT4 to play on the Vita as close to the PS2 as the hardware allows. Time is not
the constraint; honesty about what the hardware can do is.

## Where we are (tests 39–41)

| Place    | Vita now  | PS2              |
|----------|-----------|------------------|
| Menus    | 7–17 fps  | 60               |
| Showroom | about 1   | 60               |
| Race     | 1.5–2.7   | 60 (30 in some modes) |

- Time goes to the GS emulation, not the game code. In the race the emulation thread waits on the
  render thread 80–96% of the time, and the VU1 thread waits on it too.
- The render thread's time goes to points where the CPU waits for the Vita GPU: GPU waits
  (glFinish), downloads (GPU → RAM), uploads after CPU writes, and target copies or page hand-offs.
  Each one drains the GPU's pipeline. Tests 36–41 each removed one kind (DATE copies, CPU-write
  read-backs, texture downloads, depth load/store), and the time moved to the others. The cause is
  architectural: PS2 VRAM is one shared byte array that the CPU, the textures and the render
  targets alias freely. A tile-based mobile GPU behind vitaGL can only keep that consistent by
  waiting.
- The PSVshell overlay shows the GPU at 100% in the race and showroom. It is not yet known how
  much of that is real shading work and how much is scene overhead. That is the first thing to
  measure (phase 0).

Conclusion: polishing the GS emulator further gives a few percent per test, as tests 36–41
showed. The big wins need us to stop emulating what GT4 does and start doing what GT4 means.

## The key fact: GT4 is already decompiled

- **upstream/gt4-decomp** (gustavocanepa, MIT): a matching decompilation of `CORE.GT4`.
  30,245 of 30,875 functions match (98%, 89.6% of code bytes), most sources are clean C++, and
  functions carry real names (RTTI, script-engine names). The full build reproduces the original
  executable.
- **upstream/gt4-decomp-waimate** (fork, MIT): working toward a native port.
  - Non-matching C for the remaining functions (`nonmatching/`).
  - A Windows 32-bit port that links (25,556 functions with host code) and boots into the game's
    static init.
  - It keeps PS2 addresses as host addresses (memory reserved at 0x00100000–0x02000000) and loads
    your own CORE.GT4 data there.
- **upstream/GT3-revisited**: a whole-game reimplementation of GT3, the same engine family, that
  runs on Android/iOS. It proves this engine family can run natively on phone-class GPUs.
- **Ghidra 12.2 + ghidra-emotionengine-reloaded** (Apache-2.0, installed in ~/tools, project in
  ~/tools/ghidra_projects) decompiles any address of the retail executable for cross-checking.
- **REA** is installed and registered with Claude Code, but refuses PS2 (R5900) executables: it only
  admits MIPS variants it has a verified profile for. It is used for other targets. An R5900 profile
  would have to come from the REA project.

So we don't need to reverse-engineer GT4 blind. We can read what every function does, by name.

## Strategy: two tracks

### Track A: inside the current port, replace GT4's expensive rendering paths with native code

This is near-term and builds on what works (tests 25–41). The recompiled game keeps running.
Where GT4's own functions produce the GS traffic that forces GPU waits, we replace those
functions (as natives.cpp already does for the movie decoder) with native Vita code that does the
same job on the GPU directly, so the GS emulator never sees that traffic.

0. **Measure properly (next 1–2 tests).**
   - A scripted benchmark on the Vita: the same button presses as the PC replay, from the
     options file, so every test measures the same menu → showroom → race path. Numbers are
     comparable test to test, and the owner only starts the game.
   - GPU cost per frame: GXM notifications per scene, and a `PS2_GL_FLAT=1` switch (one
     flat-colour shader) to separate shading cost from scene/sync cost.
   - Syncs per frame by cause, scenes per frame by target.
   - Gate: we know, in ms per race frame, how GPU shading, scene overhead, syncs and game code
     split.
1. **Map GT4's renderer with the decomp.**
   - Name the functions that build each race frame: scene draw, car, track, sky, shadows,
     reflections, and the post-effects chain (blur/bloom buffers bp 11936/12576/12224, colour
     filter, heat haze, the 8 × 2 CPU writes, the CLUT page 243 reads).
   - For each GS pass in a race frame, record which function issues it and why.
   - Output: `docs/RENDERER_MAP.md` with addresses, names, passes, and cost from phase 0.
2. **Native post-effects (biggest expected win).**
   - Replace the effect chain's functions with native code: one GXM pass per effect, reading the
     scene target directly, no page hand-offs, no downloads.
   - Each replacement is checked against the PC reference frames (pixel diff within a stated
     threshold) and can be switched off from the options file.
   - Gate: race frames look the same, and target copies, downloads and syncs per frame drop to
     near zero.
3. **CPU-side VRAM traffic.** CLUT and texture uploads that GT4 does every frame (palette
   animation, the 8 × 2 writes) become native updates of GPU textures without a sync.
4. **Geometry.**
   - GT4's VU1 microprograms transform and light car and track meshes. Their math moves into
     Vita vertex shaders, with meshes kept on the GPU (cached by source address and contents).
   - This removes VIF/VU1 emulation and GIF parsing for those draws.
   - It is harder: microcode is hand-written. The decomp and the existing vurecomp output tell us
     what each program does.
5. **Game code and IOP** (menus are EE-bound: game code 54–66%, IOP 13–18%). Hot functions
   become natives, checked by the differential harness from test 40 (shadow runs: same
   registers, memory and budget as the translated code).

Expected result of track A: an honest guess is race 10–20 fps and menus 30–60 once phases 2–4
land. Each phase is measured before the next.

### Track B: a native Vita build of the decompiled game (the "as good as PS2" path)

The only way to approach PS2 speed is to stop emulating altogether: compile GT4's decompiled C++
for the Vita's ARM CPU, with a renderer written for the Vita's GPU from the start, as GT3
Revisited did for GT3. Emulation overhead then disappears entirely. What remains is the cost of
the work itself.

Steps (each a gate; we stop and report if one fails):

- **B0, feasibility spike.** Two questions decide the design:
  1. Can a Vita app own the address range 0x00100000–0x02000000? Waimate's port relies on PS2
     addresses being host addresses, because the game's data holds raw pointers. If not, we
     compile with a pointer base (all game memory at one offset), which needs a compiler pass or
     source rewriting.
  2. Does the decomp's C++ build with the Vita's GCC/Clang for 32-bit ARM, given the 128-bit
     types, VU0 macro instructions and 289 hand-written assembly functions?
- **B1.** Follow waimate's port and contribute where it helps (MIT, with credit). Get the
  same "boots into static init" on the Vita.
- **B2, hardware layer.**
  - Kernel/threads (from the port, plus what our runtime already has).
  - Disc reading from the owner's own ISO (we have it).
  - IOP and sound replaced by native code (our HLE IOP work carries over).
  - GS/VIF/VU1 replaced by a native renderer fed from GT4's own draw lists, not from GS
    packets. This is the large part.
- **B3.** Menus, then the showroom, then a race, each compared with the PC reference.

Track B is months of work at least. It depends on the decomp, which is at 98% and still moving.
The renderer is the bulk of it, and track A phases 1–4 build exactly that knowledge and code. So
track A is not wasted: it is the renderer of track B, proven inside the working port first.

## Honest limits

- The PS2's GS draws pixels with huge raw bandwidth (48 GB/s on-chip). GT4 spends it on
  full-screen effects. The Vita GPU is far more capable per pixel, but has much less bandwidth.
  A native renderer can do the same effects more cleverly (fewer passes), which is why track B
  can get close. 60 fps in races everywhere is not something anyone can promise. 30 fps with
  everything on, or 60 with some effects simplified, is a realistic target for track B.
- The owner's rules stay: no game data, ISO or extracted assets in the repo; everything is
  loaded from the owner's own files at runtime. Upstream code is credited and its licence kept.
  The decomp and its fork are MIT, Ghidra and its PS2 extension are Apache-2.0, vitaGL is
  LGPL-3.0, and GT3-revisited is MIT.

## Order of work

1. Test 42: phase 0 measurement build (scripted benchmark, GPU split, flat-shader switch).
2. Renderer map (phase 1) from the decomp and Ghidra, cross-checked against our pass logs.
3. Native post-effects one by one (phase 2), one per test, each switchable.
4. In parallel, the B0 feasibility spike (no Vita test needed until it works on the PC).
5. Then phases 3–5 and B1–B3, ordered by what phase 0 measures.

## After test 49 (2026-11-27): replace VU1 work

Test 49 proved the race is held by the VU1 thread (same fps with no drawing; core 2 at 100%).
GT4 has 86 VU1 program entries (72 microcode images). Plan, in order:
1. Hand-written NEON natives for the hottest programs (named by test 50's "VU1 programs" line),
   checked on the Vita against the translated program every N-th call (log differences).
2. Spread VU1 batches over core 3 (11-14% busy in test 49), outputs kept in order.
3. Later (track B renderer): the transform/lighting maths in GXM vertex shaders.
Also allowed by the owner: fewer effects / shorter draw distance (less geometry for VU1); the
pass skips need natives (render_reflection 0x003411D0, projection shadow, back mirror).

## After test 50 (2026-11-27 night): what the owner's overnight run did and what is next

- Done: NEON VU1 maths (test 50, race 1.46 -> 2.3-3.4 fps), cheaper VU1 code (test 51), flip cycle 2 in
  menus, dispatch shift, IOP inline RAM access (tests 52-53), IOP sampling lines, options_fast_race.txt.
- Menus at a stable 30 fps need about 3.5x less cost per turn (115 ms -> 33 ms). docs/STUDY_MENUS.md
  lists what is left: GS read-back stalls 15%, inflate 10-14%, IOP 15% (find the busy thread first),
  RAM base in a register 6-10% (invasive), libstream locks 1-3%, movie partial decode 15-25% (movie
  windows). None of them alone gets there.
- Next test: read the IOP lines of test 52/53 (which thread, which PC, which library calls) and decide
  between a native for that loop and not loading modules the game never uses.

## After test 59 (2026-11-28): the hybrid + native renderer plan, with honest numbers

- Menus: about 20 fps on the overlay (owner's correction; goal 30 not reached). Race: 2.5-3.9 fps, held by the VU1 thread and the render thread together.
- docs/NATIVE_RENDERER_DESIGN.md (study agent, code reading only, nothing run): all 72 VU1 .bin are one 16 KB image; ~66% of VU1 time is the
  clip+cull variant (entries 1C78, 27A8, 2908, 2978), the guest never builds vertices (REF tags to VIF packets stored in the model data).
  Stages and guessed race fps: (1) native NEON draw stage replacing the hot VU1 entries: VU1 time 8.4 s -> ~1.5 s per 30 s, race stays ~2.5 (render thread
  full) but the VU/EE ceiling goes 4.6 -> 7-9; (2) skip per-vertex GS decode for known draw kinds: ~3.1-3.4 fps; (3) full native renderer without VRAM
  emulation: bounded by the EE side, ~8-12 fps; 30 fps would also need EE speedups (the EE alone is ~120 ms a frame in a race).
- So there is no single change that gets races to 30 fps; it is a sequence, each step measured on the Vita. Next coding tasks T1-T8 are in section 5 of
  the design doc (first: run native/tools/dl_dump.py on the race dump that test 60 writes; per-entry counters; a live-out mask for check_native; a
  hand-written 27A8).
- Hybrid (decomp-compiled functions on guest memory): a second study agent is building the converter (native/arm-compile/BIASED_POINTERS.md).
