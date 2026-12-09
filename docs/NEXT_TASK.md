# Assignment: make GT4Vita fast (native renderer + faster game code), autonomously

Read first: `docs/PARAPPA2_LESSONS.md` (what made the author's PaRappa 2 Vita port run at ~60 fps),
`docs/NATIVE_RENDERER_DESIGN.md` (sections 0, 4, 5), `docs/PLAN.md`, `docs/STUDY_DECOMP.md`, `docs/PORT_NOTES.md`.

## Goal
Races run at ~2.5-4 fps. Cause: the render thread is full (GIF packet decode per vertex, per-primitive GS state,
CLUT/texture VRAM emulation ~86k CLUT loads per 30 s) and the PS2 game code itself takes ~125 ms a frame.
Fix both, in parallel:
- **Track A, native renderer** (the PaRappa 2 move): take model geometry out of the GS emulation, do not just make
  the emulation faster.
- **Track B, faster game code**: compile hot decomp functions natively (biased-pointer hybrid).

## Working mode (owner's instruction): autonomous and fast
Do not ask for permission or confirmation: decide, build, test, measure, commit and push to main, continue.
- Run steps and both tracks in parallel where they do not touch the same files (subagents / worktrees).
- Put several independent changes into ONE test build, each behind its own switch in options.txt. Log each switch's
  effect separately so a bad change can be turned off without losing the rest.
- If a change breaks the picture (compare with the oracle path) or gains nothing: switch it off by default, note it
  in PROGRESS.md and move on. Do not stop to ask.
- Keep `docs/PROGRESS.md` current after every step and commit often (a startup hook shows it at every session start,
  including `claude --resume`; it must always say where to continue).
- Hard limits that stay: never commit game data, ISOs, dumps (`race.ram`, `race.spr`) or generated game code; do not
  delete the owner's files or rewrite git history; do not touch anything outside this repo.

## Testing without the real Vita (do this for EVERY build, before bothering the owner)
Use three levels, cheapest first. Record the results of each in PROGRESS.md.
1. **PC / Linux build** (reference for correctness, runs from the disc image; `tools/measure_linux.sh`,
   `tools/baseline_linux.sh`, `tools/regress.sh`): run a fixed race scenario (scripted pad input, fixed clock if
   possible), compare screenshots/`capture::prim` draw logs old path vs new path, report pixel differences.
   Device-independent numbers to track here: draws per frame, GL calls per frame, primitives per frame,
   CLUT loads, flushes, GIF bytes, time per stage of the sampler. These predict Vita gains better than any fps.
2. **Vita3K** (a Vita emulator). The owner works on **Linux** (triple boot with other systems): use the Linux
   build of Vita3K from https://github.com/Vita3K/Vita3K/releases (AppImage or the Ubuntu zip), install it under
   the owner's home (for example `~/tools/vita3k`; never system-wide, never with sudo), and check `--help` for the
   command line install/run flags. It needs a working Vulkan driver (`vulkaninfo`); if there is none, say so in
   PROGRESS.md and rely on level 1.
   Install the built VPK, put the game data where the VPK expects it, run a scripted race (pad script like the
   PaRappa 2 port) and read `log.txt` and the screenshots. Use it to find crashes, black/garbled pictures, wrong
   colours, hangs, missing functions and to get fps. **Honest limit:** Vita3K runs on the host CPU/GPU, so its fps is
   NOT the real Vita fps (the CPU-bound game is much faster there, GPU-bound parts differ). Use it for correctness
   and for *relative* comparison (build A vs build B, same machine, same scenario), never quote its fps as the
   Vita's. It may also crash for emulator reasons unrelated to the port (PaRappa 2 hit that: a Vita3K start crash
   after "GS created"); if so, say so in PROGRESS.md and rely on level 1.
3. **Real Vita, connected to this PC (the owner plugs it in; the game is installed on it, title id GT4V00001).**
   The owner has authorised you to use the connected Vita yourself for GT4Vita testing, without asking each time.
   Find out which connection exists and use the best one, in this order:
   - **vitacompanion** (if installed on the Vita; FTP on port 1337, command port 1338; commands like launching and
     closing an app by title id): fully automatic: push the new VPK/eboot and options.txt, launch GT4V00001, wait,
     pull `log.txt`, screenshots and any `*.psp2dmp`, close the app.
   - **VitaShell FTP over Wi-Fi** (VitaShell, press SELECT for the FTP address) or **VitaShell USB mode** (the Vita's
     `ux0:` shows up as a drive on Linux): copy files (`ux0:data/gt4vita/`: options.txt, patches, logs) automatically,
     but installing a new VPK and starting the game then needs the owner to press buttons on the Vita. Reduce that to
     the minimum: build so that the new eboot replaces the installed one by file copy into the app folder
     (`ux0:app/GT4V00001/eboot.bin`) when possible, and only a manual launch is left; or batch many switch-gated
     changes into one build so the owner has to do it as rarely as possible.
   - **No connection found** (check `lsusb`, `ip neigh`, ask nothing else): say so in PROGRESS.md and continue at
     levels 1-2.
   Per Vita run: record fps (the heartbeat/stage-sampler lines), the per-stage timings, crash dumps, and one
   screenshot if possible. Use real Vita numbers as the truth; use levels 1-2 to decide what to test next.
   Limits on the Vita (hard): only touch `ux0:app/GT4V00001`, `ux0:data/gt4vita`, `ux0:data/shader_cache/GT4V00001`
   and the ISO/logs there. Never touch other apps or their save data, never format, reboot or change firmware,
   plugins or settings (`ur0:`, `tai`), never delete files you did not create. If a copy would overwrite something
   outside these paths, stop and tell the owner. Keep a copy of the previous working eboot (`eboot.bin.prev`) before
   every replacement, so a broken build can be undone.

Every change is reported in PROGRESS.md as: switch name, what was measured at levels 1/2/3 before and after,
picture identical yes/no, status (on by default / off / reverted).

## Rules (from PaRappa 2)
1. Measure before and after every step. A step that does not move a measured number is reverted.
2. Keep the old path as an oracle behind a switch (default off until verified).
3. Only implement GS features a race really uses: count them first, fall back to the old path for the rest.
4. A speed-up counts only if a measurement shows it (level 1 counters, level 2 relative, level 3 real fps).
5. Earlier "skip the flush around CLUT loads" broke colours: make flushes unnecessary, do not skip them.

## Track A steps (T1-T6 in NATIVE_RENDERER_DESIGN.md section 5)
1. **Counters (T2).** Per MSCAL operand per 30 s: chunks, vertices, chunks needing clip, culled triangles; model
   chunks vs 2D/effect draws per frame; distinct GS states per frame. Print in the `[vu] VU1 programs` line.
2. **Batched draws (the PaRappa 2 move).** `hw::draw_strips(State, Vertex*, strip_lengths, n)` plus a hook so a
   chunk from the VU1 draw stage is posted as ONE batch instead of a GIF packet decoded vertex by vertex. Start with
   the most common program (27A8) with the clip pre-pass; fall back to the translated path if any vertex needs
   clipping. Switch `PS2_NATIVE_BATCH=1`.
3. **Resolve state once**: cache decoded GS state + texture/CLUT name per (TEX0, CLUT, ALPHA, TEST) key (lazy leader /
   range state cache). Count GL/GXM calls per frame before/after.
4. **Static model buffers**: upload vertices/indices once to GPU buffers, draw with a matrix (native 3D GPU
   transform). After 2-3 are verified.
5. **Hand-written NEON VU1 draw stage (T3-T4)**: useful only after 2-3 (it does not change fps while the render
   thread is the limit).
6. **CLUT/texture cache keyed on CLUT contents** (stamp per slot, hash pre-filter) so unrelated CLUT loads do not
   re-decode or flush.

## Track B steps: faster PS2 game code
The design doc (4.4) says EE time is ~125 ms a frame, so a perfect renderer alone stops at ~8-12 fps. The decomp
(~98% matched) has C++ source for most functions. Method already chosen: **biased-pointer hybrid**
(`docs/STUDY_DECOMP.md` 1.5 and 7, `PORT_NOTES.md` "Hybrid converter", `native/tools/biasptr.py`,
`native/arm-compile`): compile selected decomp functions for ARM, run on guest memory (guest = host - g_ram), hook them
in place of the recompiled function.
1. Rank the hot EE functions with the existing sampler over a race (known: `RunwayData::checkHit 0x3E5FD8`,
   `ModelSet2::_render 0x455708`, display-list builders; `0x4AB548/0x4AB6D8` are waiting loops). Report the top 20.
2. Convert one at a time, smallest hot function with decomp source first. Keep the recompiled version as `reference`.
3. Verify each with the shadow harness (native vs recompiled on the same input): 0 differences over many calls at
   level 1/2 before it is on by default; confirm at level 3 when the owner next tests.
4. Measure the share of frame time removed after each; drop functions that gain nothing.
5. Batch retranslations (they take hours): collect several hooks per build.
6. Functions without decomp source (e.g. `ModelSet2::_render`) need Ghidra/MIPS reading first (T7); never guess.
Expect wins from a handful of hot functions, not from converting the whole game.

## Start
First message: list the three test levels you can actually run on this Linux machine (PC build? Vita3K? ) and what is
missing for each, also say which Vita connection (vitacompanion / FTP / USB) you can see, then do Track A step 1 and Track B step 1 in parallel, and run them through levels 1 and 2.
