# Next task: start the native renderer (the way it was done for PaRappa 2)

Read first: `docs/PARAPPA2_LESSONS.md`, `docs/NATIVE_RENDERER_DESIGN.md` (sections 0, 4, 5), `docs/PORT_NOTES.md`.

## Goal
Races run at ~2.5-4 fps because the render thread is full (GIF packet decode per vertex, per-primitive GS state,
CLUT/texture VRAM emulation). In PaRappa 2 the big win was NOT making the GS emulation faster; it was taking
model geometry out of it: cached vertex data, one batched draw per chunk, GS state resolved once. Do the same here.
Start the native renderer now, in small steps that can each be checked on the Vita.

## Rules (from PaRappa 2)
1. **Measure before and after** every step (the existing stage sampler / CLUT counters, fps, `[vu]` line). A step
   that does not move a measured number is reverted.
2. **Keep the old path as an oracle** behind a switch in options.txt (default off until verified). Compare
   screenshots / `capture::prim` draw logs old vs new on the same frame; report pixel differences.
3. **Only implement GS features that a race really uses.** Count them first (T2), implement only those, and
   fall back to the old path for everything else (clipped chunks, odd states).
4. One change per test build. Never commit game data, dumps (`race.ram`, `race.spr`), ISOs or generated code.
5. Do not claim a speed-up from reasoning alone: a speed-up counts only when a Vita `log.txt` or a PC measurement shows it.

## Steps (map to T1-T6 in NATIVE_RENDERER_DESIGN.md section 5)
1. **T2 counters (1 day).** Per MSCAL operand per 30 s: chunks, vertices, chunks needing clip, culled triangles;
   plus: how many draws per frame are model chunks vs 2D/effect, how many distinct GS states per frame.
   Print in the existing `[vu] VU1 programs` line. Report the numbers to me before going further.
2. **Stage 2 first (the PaRappa 2 move).** Add `hw::draw_strips(State, Vertex*, strip_lengths, n)` and a hook so a
   chunk produced by the (translated or later native) VU1 draw stage is posted as ONE batch instead of a GIF packet
   decoded vertex by vertex. Start with the single most common program (27A8, clip pre-pass, fall back to the
   translated path if any vertex needs clipping). Switch: `PS2_NATIVE_BATCH=1`. Acceptance: identical picture on a
   fixed recorded frame, and the "GIF packets" share of the render thread drops.
3. **Resolve state once.** Cache decoded GS state + texture/CLUT name per (TEX0, CLUT, ALPHA, TEST) key so repeated
   chunks do not re-resolve it (the "lazy leader / range state cache" from PaRappa 2). Count GL/GXM calls per frame
   before and after.
4. **Static model buffers.** For models whose vertex data does not change, upload vertices/indices once to GPU
   buffers and draw with a matrix; this is the PaRappa 2 "native 3D GPU transform" step. Only after 2-3 are verified.
5. **Hand-written NEON VU1 draw stage (T3-T4)** is useful only after steps 2-3 (the design notes it does not change
   fps while the render thread is the limit).
6. Palette/CLUT work: 86k CLUT loads per 30 s. Key the texture cache on the CLUT *contents* (stamp per slot), as in
   PaRappa 2, so an unrelated CLUT load does not re-decode or flush. Earlier "skip flushes" broke colours, so do not
   skip flushes; make them unnecessary.

## Working mode: autonomous and fast (owner's instruction)
The owner does not want to approve each step. Do not ask for permission or confirmation: decide, build, measure,
commit and push to main, then continue with the next step. Work as fast as possible:
- Run steps and both tracks in parallel where they do not touch the same files (use subagents / worktrees).
- Put several independent changes into ONE test build, each behind its own switch in options.txt, so a single Vita
  run tests many things. Log each switch's effect separately so one bad change can be turned off without losing the rest.
- Prefer measured, reversible changes. If a change breaks the picture (compare against the oracle path), turn its
  switch off by default and move on; do not stop to ask.
- Keep `docs/PROGRESS.md` current after every step and commit often, so work survives `--resume`.
- Only stop and wait for the owner for what only they can do: running a build on the real Vita and pasting
  `log.txt`. When you wait, say exactly which build/switches to test and which numbers to send back.
Hard limits that stay even in autonomous mode: never commit game data, ISOs, dumps (`race.ram`, `race.spr`) or
generated game code; do not delete the owner's files or rewrite git history; do not touch anything outside this repo.

## Track B (second track, after step 1): make the PS2 game code itself faster
The design doc (4.4) says the EE side alone is ~125 ms a frame, so even a perfect renderer stops at ~8-12 fps.
The game logic must be sped up too. The decomp (gt4-decomp, ~98% matched) has C++ source for most functions.
The repo already chose the method: the **biased-pointer hybrid** (docs/STUDY_DECOMP.md sec. 1.5 and 7,
PORT_NOTES.md "Hybrid converter", `native/tools/biasptr.py`, `native/arm-compile`): compile selected decomp functions
natively for ARM, run on guest memory (guest address = host - g_ram), and hook them in place of the recompiled
function. Everything else stays recompiled.
1. **Find the hot guest functions** with the existing sampler: rank EE functions by share of time over a race
   (already known: `RunwayData::checkHit 0x3E5FD8`, `ModelSet2::_render 0x455708`, display-list builders,
   `0x4AB548/0x4AB6D8` are waiting loops, not work). Report the top 20 with their share before converting anything.
2. **Convert one at a time**, smallest hot function that has decomp source first (`biasptr.py`). Hook it via the
   existing native-function mechanism with the recompiled version kept as `reference`.
3. **Verify every function with the shadow harness**: run native and recompiled on the same input and compare
   registers/memory results; 0 differences over many calls on the Vita before it is switched on by default.
4. Measure the frame time share removed after each function. Stop converting a function that gains nothing.
5. Batch the retranslation: a retranslation takes hours, so collect several hooks per build.
6. Functions without decomp source (e.g. `ModelSet2::_render`) need Ghidra/MIPS reading first (T7); do not guess.
Honest expectation: wins come from a handful of hot functions, not from rewriting everything. Do not try to
convert the whole game; convert by measured share.

## Keep docs/PROGRESS.md up to date
After every step write (or update) `docs/PROGRESS.md`: what is done, the measured numbers (before/after), the
switch names, what the next step is, and what you are waiting for from the owner (e.g. a Vita log). A startup hook
shows this file at the start of every session, including `claude --resume`, so it must always say where to continue.
