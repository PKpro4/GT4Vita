# PROGRESS (read first; says where to continue)

Updated 2026-12-09. Assignment: docs/NEXT_TASK.md. Owner's later instructions (override NEXT_TASK):
no Vita3K, no VPK handed to the owner, work autonomously without asking.

## Which test levels exist on this machine
1. PC/Linux build: the build exists (engine/build/i386-gt4/ps2run) but NO disc image is on the PC
   (deleted earlier; the disc was read from the Vita card). Cannot run a race here. Missing: ISO.
2. Vita3K: not used (owner said no).
3. Real Vita: seen on USB (054c:05d3, Sony "PS Vita" mass storage type), but the memory card is not
   mounted, there is no vitacompanion/FTP, and installing needs a VPK, which the owner does not want.
   Not used.

Consequence: nothing can be MEASURED right now, and NEXT_TASK rule 1 says an unmeasured change does
not count. So no renderer/game-code changes were made today. Not guessed on purpose.

## What unblocks work (needs the owner, one thing is enough)
- put a disc image on the PC again (even temporarily, outside the repo) -> level 1 works fully, or
- allow level 3 (VPK/eboot copy to the connected Vita), or
- mount the card so existing logs/dumps (race.ram, race.spr, log.txt) can be read for Track B ranking.

## Next steps once unblocked (in order)
Track A step 1 (counters per MSCAL operand: chunks, vertices, clip chunks, culled triangles; model vs 2D
draws; distinct GS states per frame) in the `[vu] VU1 programs` line (engine/runtime/src/system.cpp
report_vu_time). Track B step 1 (rank hot EE functions over a race with the existing sampler).

## Track B (worker, 2026-12-09): hot EE functions, ranked
Source: `[ee] game code by last guest PC` lines in the card logs (log_test47/48/50: races and menus), PCs mapped
to the enclosing function with upstream gt4-decomp (`src/**/func_XXXXXXXX.*`, `config/symbol_addrs.txt`).
Percent = best share of all emu-thread samples in one window (the window varies; no single function dominates).
No game was run for this. "Waiting loop" = time spent waiting, nothing to speed up natively.

| # | Function | Hot PC (%) | What | Decomp src | Native candidate |
|---|---|---|---|---|---|
| 1 | 0x563F30 (libstream) | 563F78 10.9 | spin/poll loop in libstream (cf. 0x563420 below) | yes (405 B src) | no: waiting loop |
| 2 | 0x563420 (libstream) | 5634B0 10.1 | same family as 1 | yes | no: waiting loop |
| 3 | 0x491FC0 | 491FC0 5.6 | engine, whole function hot on its entry PC | yes (1475 B) | yes, first look (see below) |
| 4 | 0x4AB548 VIF1 handler | 4AB548 1.5 | interrupt handler, render-bound windows | yes | no: interrupt context |
| 5 | 0x573898 (libstream) | 574A18 6.1 | stream/lock code | yes (3.5 KB) | maybe |
| 6 | 0x573360 (libstream) | 573738/573470/5733E8 3.5/2.3/2.3 | same unit as 5 | yes (5 KB) | maybe |
| 7 | 0x3E5FD8 RunwayData::checkHit | 3E6184 3.2 (+3E61D4 2.3, 3E6174, 3E6204) | ray vs course triangles | NO src | top race candidate, needs MIPS reading (T7) |
| 8 | 0x5AD6C0 (syscall stubs) | 5AE068 3.0 | libstream locks | yes (asm blob) | no |
| 9 | 0x563868 | 563890 4.9 | libstream | yes (244 B) | no: waiting loop |
| 10 | 0x395760 (race) | 3957A8 1.9 | race code | yes (746 B) | yes |
| 11 | 0x4ABA50 | 4ABA80 1.6 | network unit, per-frame bookkeeping | yes (1037 B) | yes |
| 12 | 0x54FBB8 | 54FC3C 2.3 | libstream | yes (1089 B) | maybe |
| 13 | 0x49A080 | 49A0E0 1.9 | engine/network unit | yes (444 B) | yes |
| 14 | 0x327178 MSymbolMap::getSymbolName | 327198 2.3 | script symbol lookup | NO src | MIPS reading |
| 15 | 0x2F6EC8 hFileIO::read | 2F6EC8 1.4 | file read | NO src | no (I/O) |
| 16 | 0x492748 | 492AF0 1.1 | engine | yes (1915 B) | yes |
| 17 | 0x576418 / 0x576640 | 576490, 57667C 0.9/1.6 | libstream | yes | maybe |
| 18 | 0x5F1CA0 | 5F1CF0 1.0 | script engine lookups | yes (1058 B) | yes |
| 19 | 0x34E9A0 | 34E9C8 1.4 | race | yes (433 B) | yes, small: best first conversion |
| 20 | 0x455708 ModelSet2::_render | 455790/4559A0 0.5 | per-model packets, VU0 macro | NO src | key renderer function, Ghidra first |

Reading: after removing waiting loops (1,2,4,8,9) the real work is spread flat: no function above ~6%, so Track B
alone gives single-digit percent per function. Best order: 0x34E9A0 (433 B), 0x395760, 0x49A080, 0x491FC0, then
the no-source ones (checkHit, getSymbolName) via Ghidra.

### Track B step 2 (compile check only, nothing run)
- 0x491FC0 converted with `native/tools/biasptr.py` and compiled for ARM: OK (only shim warnings). But it is a thin
  wrapper (font-manager state, 3 calls, a few float ops), so even the whole 5.6% hot sample is mostly the sampler
  landing on its entry; native gain expected ~0. Hook stays OFF, not added to natives.txt.
- 0x34E9A0 is a 3-call wrapper too: no own work.
- Honest result: the hot list has no cheap big native win. Waiting loops (libstream 0x563xxx, ~25% of samples in
  some windows) are the largest block and cannot be made faster natively; the render-thread wait (63-68% of the emu
  thread in test50) is Track A's job. Candidates and next picks: `native/arm-compile/hot/natives_candidates.txt`.

## Track B2 (worker, 2026-12-09): next candidates, compile check only
Nothing was run. Converter: `native/tools/biasptr.py`, compiler arm-vita-eabi-g++ -std=gnu++11 -O2.
| Function | Result |
|---|---|
| 0x395760 (race) | converted, compiles: `native/arm-compile/hot/func_00395760.cpp`. It only copies a float triple and calls RunwayData::search + func_003956F8; the time is in the callees, so no gain unless those are native. Hook OFF. |
| 0x49A080 | not viable: 3-call wrapper; converter output fails to compile (`spr_base()` returns a host pointer, shim lacks a GP constructor for it). |
| 0x4ABA50 | not viable: writes PS2 DMA channel registers and `sync` (hardware); nothing a native version can speed up. |
| 0x492748 | not viable: per-glyph text draw calling a guest function pointer (needs the dispatcher); cheap body. |
| 0x5F1CA0, 0x449440, libstream 0x576640 etc. | already converted and proven equal earlier (BIASED_POINTERS.md); not re-done. |
No shadow harness was built for 0x395760: its input (RunwayData::search result) comes from guest callees, so a
standalone PC comparison would only test float copies. Honest result: the decomp-backed hot functions are wrappers
or hardware/waiting code; the real Track B wins (checkHit 0x3E5FD8, ModelSet2::_render 0x455708, getSymbolName 0x327178)
have no decomp source and need Ghidra/MIPS reading (T7). That is the next real step.
## Track B3 (Ghidra reading of the source-less hot functions; nothing was run)
- Scratch Ghidra project copy lives outside the repo; only own rewritten C++ is committed.
- RunwayData::checkHit 0x3E5FD8: the gt4-decomp tree DOES have an (unmatched) functional attempt;
  checked it against the Ghidra reading of the real code and fixed 2 differences (type/flags are floats,
  start constant 0x7FFFFFFF is a NaN on ARM). Rewrite: native/arm-compile/hot/checkHit_3E5FD8.cpp, ARM
  compile ok, synthetic triangle test ok. Hook OFF; needs shadow check (tolerance 1-2 ulp).

- MSymbolMap::getSymbolName 0x327178: hand-written on the red-black-tree node layout (not the STL
  templates), native/arm-compile/hot/getSymbolName_327178.cpp, ARM compile ok, hook OFF. Keeps the
  original quirk (missing id: dump called, then end() node's key read).
- ModelSet2::_render 0x455708: bytecode interpreter + VU0 frustum cull; analysed, NOT rewritten (low share,
  cost is in callees): native/arm-compile/hot/ModelSet2_render_455708.md.

## Track A (written 2026-12-09, NOT run or measured: owner said no testing; all switches default OFF)
Compile-checked only (Linux i386-gt4 runtime library; Vita runtime library, see commit message).
| switch (options.txt) | what | log line | status |
|---|---|---|---|
| `PS2_TRACKA_COUNTERS=1` | step 1: per MSCAL entry calls / XGKICKs / GIF tags / qwords per 30 s (`vu_micro.cpp` note_entry_call, xgkick; printed by `vu::print_entry_counters` after the `[vu] hand-written` lines) | `[tracka] per MSCAL entry since last: ...` | off, unmeasured |
| `PS2_NATIVE_BATCH=1` | step 2: `gs::native_strips()` / `hw::draw_strips()`: native code hands strips of finished vertices to the renderer without GIF decode; clip pre-pass (vertex x/y outside 16 bit -> returns false, caller uses the translated path). **No caller yet**: the 27A8 native lives in the ignored `games/gt4/vu1_natives.cpp` (Track B area); it has to build `gs::Vertex[]` (12.4 fixed xy, z, rgba, s,t,q) and call `gs::native_strips` after the first GIF writes set the state, falling back when it returns false | `[gs] PS2_NATIVE_BATCH on/off` | off, no caller |
| `PS2_STATE_CACHE=1` | step 3 (first part): the CLUT hash that every new GS Setup computes (16 or 256 entries) is remembered per palette until `g_state.clut` changes (`g_clut_stamp`, bumped in load_clut, state restore, hw materialize). Every 256th hit is recomputed and compared | `[hw] PS2_STATE_CACHE ... hits/misses/mismatches` | off, unmeasured |

Not done: a full Setup cache per (TEX0, CLUT, ALPHA, TEST) key (make_setup has side effects on the GPU-kept CLUT, so it needs
the oracle run first), static model buffers, CLUT/texture cache keyed on contents (steps 4-6).
Continue: with a way to run (disc image on the PC or the Vita), turn each switch on separately and read its line against the
baseline; for step 2 write the 27A8 caller.

## Track C (CLUT cache, VU1 natives 2300 / 10A8) - code only, nothing run

### PS2_CLUT_CACHE (default OFF; in engine/runtime/src/gs/hw/hw.cpp, commit 665a945 carried the code)
Why the earlier PS2_CLUT_NOFLUSH broke colours: a batch resolves its palette (palette_row, texel/texels) when it is
FLUSHED, from the live g_state.clut. Leaving a batch open across a CLUT load made it read the NEW palette.
Fix (instead of skipping the flush blindly): before g_state.clut changes, the open batch's palette is copied to
`g_clut_snap`; the batch's flush reads the copy (`clut_now()`), then drops it (`ClutSnapScope` in flush()).
- Used only when the open batch reads a CPU palette (indexed texture, no kept-GPU CLUT, no colour filter) and draws
  nowhere in the CLUT's bytes (same span test as batch_spares), at the two places that used to flush for a CLUT:
  `clut_on_gpu` and `before_read(kWhyClut)`. Every other read/write still flushes as before.
- A draw with different CLUT colours has a different Setup (CLUT content hash) so it cannot join the batch: it ends it,
  and that flush uses the copy. Equal colours join; the copy holds equal data.
- Log: `[hw] PS2_CLUT_CACHE on/off` at start, and `... since last: N CLUT loads left the open batch open` per report.
- Compile-checked only (`clang -fsyntax-only` for the Linux runtime, no warnings from the new code). NOT measured, NOT
  compared to the oracle path. To try: `PS2_CLUT_CACHE=1` in options.txt; if colours look wrong, remove it.
- Known limit: the copy is 2 KB per CLUT load that needs it (cheap vs a GL submit); the 32-bit FNV hash collision risk
  of the Setup compare already existed.

### Track C: VU1 native for entry 10A8 (done) and 2300 (not done)
- 10A8 (key 6CD954479A2A5D0E, stage B environment/specular lighting loop): hand-written in the gitignored
  engine/games/gt4/vu1_natives.cpp (`entry_10A8`, registered as "entry 10A8", on with PS2_VU_NATIVE=1 like the others, limit
  with PS2_VU_NATIVE_ONLY). Made by mechanical conversion of the translated function (same operations/order, registers as locals,
  no flag pipe: the program reads no MAC/STATUS/CLIP). ERLENG's P uses the translated one's host-float formula; RSQRT's Q is
  visible at 1218 as in the translated one. Synthetic harness only (no game, no device): `LIGHT=1 bash native/tools/vu1native/build.sh
  200000 7` -> 200000 chunks, 0 mismatches (all vf, acc, vi, q/p/i, memory, escape pc; STATUS excluded as for the others).
  Harness change committed (native/tools/vu1native/harness.cpp: entry 10A8, LIGHT mode). Vita compile of the natives object: ok.
  Speed not measured. Not on the device yet: first Vita run should keep PS2_VU_NATIVE_CHECK=1 for a while.
- 2300 (clip draw loop, no cull): NOT written. Unlike 10A8 it reads CLIP flags (FCGET/FCAND history), has a Q pipeline (DIV, latency 7),
  stalls and a clipper escape (L2FE0), so it needs the analytic latency model that 27A8 got from long testing, not a mechanical
  conversion; expected gain is small (VU1 is not the race limit). Do it after the render thread is fixed.

## Track B/C final (2026-12-09, written only, nothing run on the game)
- **Hook for checkHit (0x3E5FD8) and getSymbolName (0x327178):** `engine/runtime/src/hot_natives.cpp` wraps the two rewritten
  functions (`native/arm-compile/hot/`) with guest-register argument passing (5th argument of checkHit on the guest stack at sp+16),
  callee thunks into the translated code (lock/unlock, dump, free, Out ctor, heap name) and a rough budget charge. `natives.cpp` reaches it
  through a weak `hot_native_call` in its default branch, so builds without it are unchanged. Linked only with CMake `-DPS2_HOT_NATIVES=ON`
  (32-bit: ARM or -m32), run-time switches `PS2_HOT_CHECKHIT=1` / `PS2_HOT_SYMNAME=1`, both default OFF. Syntax-checked with
  `host-clang++ -m32`; the two sources still compile for ARM. Note: 0x3271D0 (loop head inside getSymbolName) is already a native;
  with `PS2_HOT_SYMNAME=1` the function-entry hook takes over before the loop is reached.
- **Retranslation prepared, not started:** `native/arm-compile/hot/natives_hot.txt` + `tools/retranslate_natives.sh`. Without `--go` it only
  appends the two addresses to `natives.txt` (marked "hot natives") and prints the command; with `--go` it runs `tools/build.sh vita` with
  `PS2_EXTRA_CMAKE=-DPS2_HOT_NATIVES=ON` (new pass-through in `tools/build.sh`). That translation takes hours. natives.txt is NOT changed in the repo yet.
- **PC shadow harness with synthetic inputs:** `bash native/tools/hotshadow/build.sh [iterations] [seed]` (32-bit). checkHit is compared with a
  double-precision one-sided Moller-Trumbore (facing learned from the hits, near-edge cases classified by the ray/edge functions);
  getSymbolName on random binary-search-tree-shaped maps in synthetic guest RAM, including missing ids (dump called once, free once, lock/unlock balanced).
  Seeds 1-4, 20,000 each: checkHit 0 wrong (35-47 near-edge cases skipped), getSymbolName 0 wrong. This proves the logic against a reference, not
  equality with the recompiled original (that needs PS2_NATIVE_SHADOW on a real run, with a 1-2 ulp tolerance on checkHit).
- **2300 VU1 native: NOT written.** The program is a 280-line software-pipelined clip loop with the CLIP flag pipeline in its address
  calculation; unlike 10A8 it reads CLIP/FCAND, so it cannot be derived by dropping the flag pipe, and 27A8's native (clip + cull A) differs by 419
  disassembly lines (cull part, strip tests). A faithful version needs the same latency analysis 27A8 got. Left as the first VU1 item after the native renderer decision.

## Track A final (2026-12-09, written in one go, nothing run; Linux and Vita runtime libraries compile, no VPK handed out)
All switches default OFF, each logs one line at start. Full list for a test: docs/options_all_on.txt.
- `PS2_NATIVE_BATCH=1` (gs.cpp `native_packet`, hooked at the top of `gif::render`): a whole VU1 chunk packet (one tag, PACKED,
  regs ST/RGBAQ/XYZ2 = 0x512, qwc = 1 + 3*NLOOP, triangles or one strip, no ADC vertex, nothing in a half-built primitive)
  is turned into Vertex strips without the per-qword GIF walk and drawn via `native_strips` -> `hw::draw_strips` (guard-band
  clip pre-pass, CPU-raster draws and anything else fall back to the GIF path). Output of the 27A8 native goes through the
  XGKICK packet, so the 27A8 program and every other program kicking this shape are covered; no change in vu1_natives.cpp was
  needed for it. Last vertex's colour/ST/Q and the strip queue are left in State as the GIF path leaves them. Log: `[gs] PS2_NATIVE_BATCH: n tried, n drawn natively`.
  Unproven: pixel identity vs the GIF path (strip winding does not matter, GS has no culling; flat colour uses the last vertex).
- `PS2_STATE_CACHE=1` (hw.cpp `make_setup_cached`): the full Setup cache, direct mapped 256 entries, key = PRIM attrs, TEXA, FOGCOL,
  COLCLAMP, PABE, DIMX/DTHE and both contexts' TEX0/CLAMP/TEX1/TEX2/XYOFFSET/MIPTBP/SCISSOR/ALPHA/TEST/FBA/FRAME/ZBUF plus the CLUT stamp.
  Not used while a CLUT is kept on the GPU, nor for invalid Setups. Every 64th hit recomputed and compared; mismatch logged and fresh value used.
  The old CLUT-hash memo is still there (same switch).
- `PS2_CLUT_SAME=1` (gs.cpp `load_clut`, CPU CSM1 8-bit case): a CLUT load that brings the same 256 colours leaves `g_clut_stamp`
  alone, so the hash memo and the Setup cache stay valid. Logs the share of unchanged loads. (Step 6; the texture cache itself already keys on the CLUT hash.)
- `PS2_STATIC_MODELS=1` (vu1_natives.cpp, gitignored): step 4 is only MEASURED, not built. It counts how many 27A8 chunks repeat their input
  from an earlier chunk. A static vertex buffer + matrix draw needs that number first (rule 1), and it needs the pre-transform input and the
  camera matrix at the VU1 boundary, which the translated packet no longer has.
- Not written: GPU-side matrix transform of static buffers (step 4 proper) and the NEON draw stage (step 5; no fps change while the render thread limits).

## Speed agent (2026-12-09)
Nothing was run, measured or built into a VPK; every change compiles (Vita syntax check of hw.cpp and window.cpp, Linux
32-bit syntax check of hw.cpp). All four code changes below are output-identical by design, so they are ON by default; a
switch turns each off. Level 1/2/3 numbers: none yet (owner: no tests). Expected effect: small each (fewer GL calls, fewer clock
reads, -O3 on the hot files, shorter late frames); big wins still need the native renderer (Track A) and hooks (Track B).

| Change | Switch | Status |
|---|---|---|
| GL shadow-state cache: binds, program, colour/depth masks, depth func, blend, enable bits, texture sampler params per texture id skipped when the value is already held; draw state forgotten on framebuffer change, sampler params forgotten on glTexImage2D and glDeleteTextures. hw.cpp is the only file that calls GL, so the shadow cannot go stale. Log line `[hw] GL cache: N skipped, M passed` | PS2_GL_CACHE (default 1) | on |
| Stats timers read the clock every 8th section (weighted x8); the rare slow ones (GPU wait, uploads, downloads) are always timed | PS2_TIMER_EVERY (default 8, 1 = as before) | on |
| Adaptive vsync: a frame later than 16.8 ms is shown without waiting for the blank (vglWaitVblankStart(FALSE)); on-time frames still wait | PS2_ADAPTIVE_VSYNC (default 1) | on |
| Hot runtime files (hw, gs, gif, queue, vif, vu_micro, dmac) at -O3 on the Vita (the release flags were -O2) | CMake PS2_RUNTIME_O3 (default ON) | on |
| Render scale "targets made 0": no bug found in the code. The log that showed it was a menu session (frame targets at bp 0 and 4480, none at 6720, the only base the scale is allowed on). It now logs every 640-wide PSMCT32 base it passes over. To engage it in menus try PS2_RENDER_SCALE_BP="0 4480 6720" (untested, off) | log only | open |
| PS2_GPU_EPOCH_WAIT stripes | - | left OFF (not in options_all_on.txt); remove `PS2_GPU_EPOCH_WAIT=1` from options_test65.txt |

### PaRappa 2 checklist (docs/PARAPPA2_LESSONS.md sections 3-6)
- Per-range state cache with lazy leaders: in progress by the Track A worker (PS2_STATE_CACHE, Setup cache); not duplicated here.
- GL state cache and sampler parameter cache: done (above).
- VBOs for static model nodes kept bound: skipped here (Track A step 4 only measures it: needs the pre-transform matrix at the VU1 boundary).
- GL submission thread with a ring: already present (render thread with 4 MB rings, not 8: the Vita heap is 128 MB; EE core 1, VU1 core 2, GS/vitaGL main thread core 0). Audio core not changed.
- Timers only every 8th frame: done (PS2_TIMER_EVERY, per section, not per frame).
- Hot files at -O3: done (they were -O2 in the Vita build; no -O0 anywhere).
- Texture cache with hash pre-filter and CLUT content stamps: already present (NEON fingerprint, g_clut_stamp, PS2_CLUT_SAME from Track A).
- Row-run image uploads: already present (PS2_FAST_IMAGE write_row/write_band). Pages marked changed only when a pixel changes: decodes compare a fingerprint of the indices (the log's "changed indices"); not reworked.
- glReadPixels only for rows drawn: already present (the Vita reads the texture memory of the drawn rows only).
- Adaptive vsync: done (above).
- 444 MHz clocks: already present (host/vita.cpp: ARM 444, bus 222, GPU 222, xbar 166).
- Not done: merging draws of identical state (the Track A state cache owns it), the interpreted VU1 program (needs a log that names its entry), -ffast-math (not bit-exact).
## Renderer rewrite (2026-12-09)
- New module `engine/runtime/src/render/` (render.cpp, render.hpp), switch `PS2_RENDERER=native`, default OFF, in docs/options_all_on.txt.
- Done: VU-thread batches (kNativeBatch), lazy-leader dropping of identical GS state writes, GS feature counters (`[render]` lines).
  Reuses Track A `native_strips`/`draw_strips`; one refactor in gs.cpp (`native_draw` shared by `native_packet` and the new `native_vertices`).
- Hooks (all small): gif.cpp `out()`, system.cpp `run_vu_thread` + `report_vu_time`, gs.cpp dispatch case, queue.hpp enum (appended).
- Checked: Linux + Vita runtime compile; PC check `native/tools/render_check/build.sh` passes (state drop/forward rules, batch -> rebuilt
  packet identical). Not run on the game/Vita.
- Not built: model VBOs with GPU matrix transform (needs pre-VU1 chunk + shader variant + live-out emulation); see docs/RENDERER_REWRITE.md.

## Speed agent 2 (2026-12-09, nothing run; Linux+Vita objects compile-checked)
- `PS2_DISC_CACHE` (on): disc::read serves requests up to 256 KB from 8 cached 256 KB chunks (LRU) instead of one sceIoPread each. Same bytes.
- `PS2_RING_SPIN=400` (on; 0 off): ring waits on the Vita (futex-less path) polled with a 100 us sleep; they now spin ~10-30 us first. Also steady_clock replaced by platform::clock_us in wait_for_work.
- `PS2_SPEED_DEBUG=1`: `[speed2]` lines every 30 s (disc chunk hits/loads/direct reads; ring waits ended in spin vs slept).
- Already present, no change: clocks 444/222/222/166, core affinity (render core 0, emu 1, VU 2), GL state cache, VBO-less client arrays (vitaGL copies either way).
- Skipped (needs a run): thread priorities (Vita priority encoding uncertain), GPU waits before uploads (EPOCH_WAIT is Worker S's), uniform cache (about 0.3% by call count), NEON texture row decode (gather from swizzle table, no NEON gain).
## Worker S (stripes, test 66 log + screenshots)
- Test 66 race: 2.4 fps, picture fine except vertical stripes bottom-left (HUD strip; a 640x57 4-bit texture, tbp 7679, is re-decoded ~4x/s). EPOCH_WAIT and render scale were OFF, so the stripes are not from them.
- Log: STATE_CACHE 0 mismatches, VU natives 0 differed, `PS2_RENDERER=native` 0 batches / 0 dropped (did nothing), NATIVE_BATCH 0 kicks (never engaged).
- Code review found no certain bug in CLUT_CACHE / CLUT_SAME / GL_CACHE / Setup cache; they stay the suspects (CLUT_CACHE and CLUT_SAME first: new palette logic, stripes look like wrong palette lookups).
- Added `PS2_GS_DEBUG=1` ([gsdbg] lines every 30 s): GL_CACHE (skipped/passed, forced forgets, sampled compare with real GL state), CLUT_CACHE (spared/declined, palette copy vs batch hash), STATE_CACHE (CLUT memo + Setup cache hits/misses/diffs), CLUT_SAME (loads/same), texture 'unchanged' verdicts re-decoded (STALE lines). Read these first in the next log.
- `docs/options_test67.txt` = test 66 minus CLUT_CACHE, CLUT_SAME, RENDERER=native, NATIVE_BATCH, STATIC_MODELS, plus GS_DEBUG.
- Bigger finding (not stripes): 'GPU waits before download reads' 215 waits = 18.2 s of 30 s in one race window. That wait is the real speed killer, not VU1.

## Worker V (VU thread cost) - nothing run, compile-checked only
Test 66 race log: VU1 14.9 s in 408,746 calls per window; 27A8 94 us, 10A8 114 us, 1C78 79 us, 2978 29 us (39k calls), 2908 24 us (43k calls).
Per program call the profile did 4 clock reads (0.7 us each on the Vita) + 3 mutex locks + a hash-map insert, and every XGKICK/VIF1 section did 2 more clock reads + a mutex.
- Lock-free VU profile (always on, output identical): parts and per-entry counters are atomic arrays, no mutex/map in the hot path (system.cpp `vu_charge`, `vu_note_program`); the program's own time now reuses the VuDoing clock reads (2 reads per call instead of 4).
- `PS2_VU_TIMING_EVERY=N` (default 1; all_on: 4): only every Nth call is timed and charged; calls are all counted; times scaled by N. Diagnostic only.
- `PS2_VU_CHECK_THROTTLE=1` (default on): after 4096 clean checks the every-64th-call check of the hand-written programs (two program runs + three 16 KB copies) runs 16x less often.
- `PS2_VU_DEBUG=1`: `[vu-debug]` lines per change every 30 s (registry `vu::register_debug`, other workers can add theirs).
- Not done (blind): skipping/merging repeated 27A8 chunks (40% of chunks had inputs seen before) needs a replay cache of kicks + live-out registers; not safe to write without a run. 10A8 vs translated speed is checked by the PC harness bench (see below if recorded).

## Worker R
XYZF2 (0x412) decoders fixed (root cause of 0 batches), PS2_RENDER_DEBUG, PS2_VU_MEMO; GPU transform not built (see RENDERER_REWRITE.md status table). Commit 1eb16d6.

## Stability worker (code only, nothing run)
New `engine/host/stability.cpp/.hpp` (Vita build, started from `host/vita.cpp` after options.txt is read):
- **Crash report:** kubridge exception handlers (data abort, prefetch abort, undefined instruction) write `data/gt4vita/crash.txt`
  (host pc/lr/sp, fault address, r0-r12, guest EE pc, IOP pc), then hand the fault back so the system's own dump still happens.
  Needs kubridge (weak stub: logs "crash report off" without it). An uncaught C++ exception is logged with its `what()` (set_terminate).
- **Log safety:** stderr is flushed every second and synced to the card every `PS2_LOG_SYNC=15` s (0 = never sync).
- **Watchdog:** `[watchdog]` line (EE/IOP guest pc, render task, what each thread waits on) when nothing changed for 5 s, every 5 s, max 20 lines.
- **PS2_SAFE=1:** removes every experimental switch (RENDERER, NATIVE_BATCH, STATE_CACHE, CLUT_CACHE, CLUT_SAME, STATIC_MODELS, GPU_EPOCH_WAIT,
  GPU_FRESH_MERGE, RENDER_SCALE, CLUT_NOFLUSH, AUDIO_RT, HOT_*, VU_MEMO, VU_CHECK_THROTTLE) and sets the default-on speedups (GL_CACHE,
  ADAPTIVE_VSYNC, DISC_CACHE, RING_SPIN) to 0. New switches by other workers must be added to `kExperimental` in stability.cpp.
- **Typos:** `[stability] unknown option PS2_X ... did you mean ...` from `engine/host/known_options.inc` (generated by
  `tools/gen_known_options.sh`; rerun after adding a switch).
- **Caches:** the texture cache already had entry/texel caps and eviction; it now logs `[hw] texture cache capped` (first 5, then every 100th).
  No abort()/terminate paths in gs/vu/vif/disc; the only throws are savestate checks.
- Not done: no thread-priority or memory-pressure (free MB) eviction; unverified on a device.

Worker R link fix: vu::memo_report_impl was declared inside an anonymous namespace but defined outside it (Vita link error); fixed. Vita (GT4Vita.vpk) and Linux (ps2run) both link. GPU transform: blocked as written in RENDERER_REWRITE.md; PS2_RENDER_SHADOW gives the data to unblock it.

## Worker G (GPU waits before CPU reads)
- Test 66 race window: 215 waits before download reads = 18.2 s of 30 s (85 ms each = the GPU's own queue, not a stall of its own), upload writes 69-122 waits 1.0-3.2 s. vitaGL has no fence (only sceGxmFinish), so the wait itself cannot be made async without patching vitaGL; the only cut that is safe from here is not waiting when the GPU holds no work on that target.
- PS2_GPU_EPOCH_WAIT (already written in Test 65) is now default ON. The stripes (bottom-left gauge area) appear in test 66 with it off, so the "epoch wait causes stripes" suspicion is not supported. Off: PS2_GPU_EPOCH_WAIT=0.
- New check (PS2_GS_DEBUG=1): every 32nd avoided download wait does glFinish afterwards and re-hashes the target's texels; a change logs "[gsdbg] STALE DOWNLOAD ..." and counts in "[gsdbg] GPU_EPOCH_WAIT: avoided / checks / STALE". If STALE > 0 a gpu_sampled/gpu_drew call is missing: fix that site or set PS2_GPU_EPOCH_WAIT=0.
- Not done (needs a run or a vitaGL patch): async read-back with fence, CPU shadow copy per dirty rect, batching several reads into one wait. Biggest remaining downloads in test 66: CLUT downloads (pages 496-507, ~120 per 30 s) and "texture downloads (below)" of the 640x224 effect target at bp 4480.
- Vita and Linux (ps2run) builds link. Edit: gs/hw/hw.cpp only (counters ew_*, g_wait_skipped, download()).

## Worker H (GPU fence + GPU load), 2026-12-10
Nothing run; compile/link checked only.
- **PS2_GPU_FENCE=1 (off; needs libvitaGL rebuilt: `bash tools/build_vitagl.sh`, done here, symbol `vglSceneFlush` present).**
  `tools/vitagl-fence.patch` adds `vglSceneFlush()`: ends the open scene like glFinish but does not wait; returns the fence value
  the GPU will write to `query_fence`. vitaGL already notes each scene's framebuffer + final fence value in `vgl_scene_hook`
  (scene-hook patch); hw.cpp maps framebuffer -> slot owner target -> last scene value (`gpufence::g_scene`). `gpu_wait_for`
  for a CPU READ (not a write) now polls `*query_fence.address` for that one scene instead of glFinish; a target with no known
  scene, a scene newer than the flush, or a wait over 2 s falls back to glFinish. Uploads (CPU writes) still use the old wait.
  Weak symbol: a libvitaGL without the patch simply leaves the switch inert. Needs PS2_GPU_EPOCH_WAIT on (default).
  Check: Worker G's PS2_GS_DEBUG sampled stale-read check runs every 32nd avoided wait (real glFinish + re-hash, `STALE DOWNLOAD`
  line). Log: `[gsdbg] GPU_FENCE: N download waits ended at one scene (X ms waiting), M already done, K fell back`.
  Honest limit: the 85 ms waits were the GPU working through its queue; a scene wait only shortens them when other targets' scenes are
  queued behind the one being read. If `already done`+`ended at one scene` is small and K large, switch it off.
- **GPU load (job 2): no code change.** The tools already there (depth-off patch, scene timing per target in the `[hw] GPU time` lines,
  effect-buffer drop) cover what can be done blind; tests 40/41 found framebuffer-switch and per-overlay cost not reducible by ordering.
  Further load/store (GXM surface load/store flags, discard of unused attachments) cannot be judged without the per-scene times of the next
  log: read the `[hw]` scene time lines of test 67/68 first.

## Worker X (crash, test 67)
- Cause of the test 67 crash: Vita newlib does not support `%zu`/`%zd`: it prints "zu" and does NOT consume the argument, so every later
  argument is shifted. In `[vu-memo]` the final `%s` (" (SWITCHED OFF)") got the bits of a double as its pointer -> data abort in the
  string function (fault address 9374BC68, r0/r1 consecutive, pc in libc). That also explains the garbage numbers ("hashing cost 7295...",
  "4853313044736 direct reads"): shifted arguments, not memory corruption.
- Fixed all `%zu`/`%zx` uses (disc.cpp, vu_micro.cpp, host/profile.cpp, host/stability.cpp): cast to unsigned long long + `%llu`.
- `PS2_VU_MEMO`: stays default OFF, removed from options_all_on.txt (test 67: 0.2% hits, 16 s replay cost per 30 s); now switches itself off
  after 20000 calls if under 5% hit.
- crash.txt works (it was written; it just had not synced when first listed). The log is flushed every second, so the last lines are in log.txt.

## Worker W (showroom 1-2 fps), test 67 log
Findings (log_test67.txt, showroom windows): EE thread waits on the render thread to present 80-81% of the time; render thread
sampled: draw setup 20-28%, "between jobs" 34-43%, GPU wait 10%, GIF packets 4-7%. Loading windows: 6,645 CLUT loads per 30 s
(1.5 s in before_clut_load/before_read, 3.5-4 s "deciding keep-on-GPU" incl. flushes), 143 MB of image transfers in 109,473
pieces (avg 1.3 KB, 3.4 s), one 5.4 s on-the-fly shader build in a slow frame. Ring waits: 511,507 slept vs 9,049 ended in the spin.
Changes (both compile; nothing run):
- `PS2_DRAW_STATS_EVERY` (default 8, 1 = old): the per-draw report maps (`g_fetch_why`, `g_partial_masks`, and a
  snprintf'd string key per partial-mask draw in `g_partial_draws`) are fed by every 8th draw. Picture unchanged. `[speed3]` line with PS2_SPEED_DEBUG.
- `PS2_RING_SPIN_LONG=6000` (default off; in options_all_on): spin ~150 us before the 100 us sleep.
Not done (needs a run): fewer CLUT-load flushes (CLUT_CACHE suspected of stripes), coalescing 1.3 KB image pieces, shader prebuild/cache.
Note: add PS2_RING_SPIN_LONG to kDefaultOn/kExperimental in engine/host/stability.cpp (another worker has uncommitted edits there).

## Worker N (native batches, from the test 67 log)
Test 67 log: `native draw: tried 0 ... not path 1 N; register list is not ST/RGBAQ/XYZ(F)2 M`.
- **"not path 1"** is correct bookkeeping, not a bug in the path flag: XGKICK output does arrive as path 1 (`vu::xgkick` -> `gif::transfer(1,...)`).
  Those counts are packets from VIF1 DIRECT (path 2) and DMA ch2 (path 3): texture/image streams and 2D, not model geometry.
  The debug line now splits them per path.
- **Why nothing was converted:** the VU1 programs kick packets with several tags (state tag with EOP=0, then geometry tag(s), EOP only on
  the last). `vu_packet` only looked at the first tag and required EOP, so every real kick fell into "register list".
  Fix (`render.cpp` `split_packet`): the packet is cut at tag borders; each piece goes the single-tag way (state: identical writes dropped,
  geometry: batch, anything else forwarded unchanged and the shadow forgotten). EOP is set on every piece (PATH1 has no arbitration).
  A tag running past the packet end or a reserved FLG leaves the whole packet to the GIF walker. New info reason "multi-tag packet cut into pieces".
- **Debug:** `[render-debug] packets that were not path 1: path 2: n, path 3: n; first-tag signatures ...` lists the 6 most common first-tag shapes of
  packets still not converted (FLG, NREG, EOP, PRE, REGS, qwc) so the next log shows exactly what is left.
- **[tracka] "0 kicks"** was a misreading: the log line was cut at 300 chars and only listed programs that never kick (setup programs).
  Programs that draw show kicks (27A8: 9411 kicks, 1,001,303 qwords per 30 s in test 67). No counter fix needed.
- **PC check** (`bash native/tools/render_check/build.sh`): added multi-tag cases (state+geometry -> 2 posts, state dropped + ADC geometry -> 1 GIF post,
  overrunning tag -> untouched). All checks pass. Vita and Linux builds compiled; nothing run.

## Worker P3 (GPU transform / model buffer cache), 2026-12-10
- `render/model.cpp`: PS2_RENDER_GPU_XFORM=1 (default off). Model buffer cache keyed by content hash of the static chunk input, matrix separate; sampled 27A8 calls (every 16th, shared hook with PS2_RENDER_SHADOW) are transformed from the cached buffer and directly, compared with each other and with the real kick; `[render-gpuxf]` lines (hit/miss/fallback/bytes/MISMATCH), auto-off after PS2_RENDER_GPUXF_MAX (8) mismatches, fallback on any odd layout/clipped chunk.
- Not done: VU1 skip (vu_micro.cpp hook, other worker's file) and GL model-space vertex shader (hw.cpp). Nothing measured on the Vita; only a synthetic PC check. Read `[render-gpuxf]` hit% and "hits with a new matrix" first: low hit% means a VBO cache gains nothing.

## Worker P1 (GS emulation cost, compile-checked only, nothing run or measured)
- `PS2_IMG_MERGE=1` (default off): render-thread GIF walker stages consecutive pieces of one image tag (<= 256 KB) and feeds them to feed_image once; flushed before any tag/register write, non-GIF queue item, other-path packet, or end of render_pending. Same VRAM, only write timing differs. `[gsdbg] IMG_MERGE` counts pieces per feed.
- `PS2_CLUT_SAME_CHECK=1` (needs PS2_CLUT_SAME=1, default off): every 64th CPU CLUT load re-reads the palette with read_pixel and compares with the fast table read; `[gsdbg] CLUT_SAME MISMATCH`. No new CLUT flush-skip was written: flushes (before_read) dominate and need GPU state; PS2_CLUT_CACHE remains the only thing that spares them.
- `PS2_SHADER_WARM=hexbits[,hexbits]` (default off): builds those programs at renderer init. Every build over 1 s prints `[hw] shader warm candidate: PS2_SHADER_WARM=XXXXXXXX`; copy it from a log. Add the three switches to kDefaultOn/kExperimental in host/stability.cpp (not mine).

## Worker P4 (GS render-thread CPU cost per primitive, compile-checked only, nothing run or measured)
- Already in the tree before P4: consecutive primitives with an equal Setup already share one batch (g_batch, sprites as 6 vertices, one glDrawArrays per pass), PS2_FAST_GIF (default on) decodes PACKED runs, PS2_GL_CACHE shadows binds/enables/masks/blend, PS2_STATE_CACHE memoises the Setup. So no new merger or GIF decode path was written; strip joins and indexed quads were not done.
- New switches (all default off, hw/hw.cpp): `PS2_P4_VIEWPORT` skips glViewport/glScissor that repeat the held box (forgotten on a framebuffer change); `PS2_P4_UNIFORMS` skips glUniform of the draw pass when the program already holds that value (per-program shadow, 15 slots); `PS2_P4_PROGRAM_MEMO` remembers the last program(bits) lookup (skips the unordered_map find); `PS2_P4_LEAN_DRAW` keeps the target's "last drawn" text as raw ints and formats it only when a log line prints it (no snprintf per batch).
- Counters: `[gsdbg] P4 (totals): prims in, batches out, GL passes; viewport/scissor in/skipped; uniforms in/skipped; program memo hits; drew text formats avoided` (needs PS2_GS_DEBUG-style stats call, printed with the hw stats when any P4 switch is on).
- Added to kExperimental (stability.cpp) and docs/options_all_on.txt. Expected gain unknown: needs a Vita run.

## Worker P2 (VU1 natives / VIF unpack / hot shadow) - nothing run on device; PC synthetic tests only
- **10A8 native vs translated (PC, x86-64, synthetic chunks, incl. 16 KB copy): 2.66 us vs 2.85 us = 1.07x** (`LIGHT=1 BENCH10A8=1 bash native/tools/vu1native/build.sh 200000 5 bench`; 200,000 chunks, 0 mismatches). Not meaningfully faster on the PC; the Vita gain is unmeasured and may be about zero. Compiler already drops unused entry loads; no safe reduction found. Switch it off with `PS2_VU_NATIVE_OFF=6CD954479A2A5D0E` if the device shows no gain. Harness gained `BENCH10A8=1` (bench kind 4).
- **2300 native: not written.** Not in the hot list (hot: 27A8, 10A8, 1C78, 2978, 2908); needs the CLIP/Q latency model (see Track C); no blind version.
- **VIF unpack**: `unpack_fast` has a new no-skip path (wl == cl): runs up to the VU memory wrap with no per-quadword cycle/wrap bookkeeping, same per-element conversion. `native/tools/vifunpack/build.sh`: 1,000,000 random commands, 0 mismatches. Counters unchanged (`[vu]` unpack path lines). Speed unmeasured.
- **PS2_NATIVE_SHADOW for hot natives**: checkHit (0x3E5FD8) and getSymbolName (0x327178) now go through the masked `shadow_slice` (temporaries r1-r15/r24/r25, budget, 2 KB below sp ignored, v0 kept). Before they were compared byte for byte, so the native's rough budget charge and dead temporaries always "differed". Log: `[native] hot shadow <name>: N checks, D differing, budget per call native X, translated Y` (use it to calibrate the 80/200 charge). Use: `PS2_HOT_CHECKHIT=1 PS2_HOT_SYMNAME=1 PS2_NATIVE_SHADOW=1`, PC (-DPS2_HOT_NATIVES=ON build). checkHit may differ in float rounding vs the recompiled original; judge the first lines. Vita (hardfp) `-fsyntax-only` of natives.cpp, vif.cpp: clean. Not run.

## Worker P7 (27A8 native per-call cost) - PC synthetic tests only, nothing run on device
- **Local-only change**: `engine/games/gt4/vu1_natives.cpp` is gitignored; the edits below exist only on the dev machine and reach the Vita only when the owner's build recompiles it into the VPK.
- `DIV` (Q = 1.0/w, once per vertex) no longer does a double divide: `recip()` estimates 2^47/M in float and fixes it with two 64-bit multiply checks (exact floor, same value as `fp::div(1.0, w)` truncated to 23 bits; extreme exponents still call `fp::div`). Checked against `fp::div` on 1/3 of all 2^32 inputs: 0 differences. Expected gain on the Cortex-A9 (vdiv.f64 about 30 cycles); not measured there.
- `clip_step` (CLIPw history, once per vertex) is now vector code (`vkey` + masks) instead of a per-lane scalar loop. Same result.
- Harness (`native/tools/vu1native/build.sh 200000 5`; generated units precompiled separately to save build time): 200,000 chunks seeds 5 and 9, 0 mismatches (all 27A8/1C78/2908/2978 chain entries, memory/VF/VI/ACC/MAC/CLIP/kicks). Debug counters and `PS2_VU_NATIVE_OFF=936075FFBE07F724` untouched.
- PC bench (27A8 inside chunks incl. 16 KB copy): native 7.4-8.6 us old vs 8.4-13 us new, ranges overlap; the machine was loaded (load 6-8) so +-20% noise hides any difference. x86 has a fast double divide, so no PC gain is expected. The Vita gain is unmeasured and may be small.
- **Duplicate-chunk shortcut: not done.** Reproducing a repeat needs all of memory writes (up to ~700 qwords), kicks, registers and ACC/MAC/CLIP history; STATUS is already not reproduced, and the input compare (3+ KB) plus a stored output would cost a good part of the 94 us. Not safe to write without device timings.

## Capture (2026-12-10)
Frame capture for developing and checking the native VU1 renderer offline: `PS2_CAPTURE=1`, trigger L+R+SELECT held 1 s (or
`PS2_CAPTURE_AFTER_S`), writes `ux0:data/gt4vita/capture/cap_NNN.bin` plus `cap_NNN_fK.tga` screenshots of what was displayed;
`PS2_SHOT_EVERY_S` takes periodic gameplay screenshots. PC tool: `native/tools/capreplay` (info / replay / native / dump / render).
Format and all switches: docs/CAPTURE_FORMAT.md. Hooks: engine/runtime/src/framecap.cpp. Verified on a synthetic capture only
(replay clean, deliberate corruption detected); nothing has run on the Vita yet: the glReadPixels back-buffer read and the 96 MB
allocation (Vita heap is 128 MB) are untested there.

## Low effects (PS2_LOW_FX, 2026-12-10; compile-checked only, nothing run or measured)

- `PS2_LOW_FX` (default 1; 0 = exact old behaviour; PS2_SAFE=1 turns it off) in `engine/runtime/src/gs/hw/hw.cpp` (`lowfx_drop`, called from `draw()` right after `update_setup` and the PS2_SKIP_* checks: before the colour filter, vertex conversion, batching and state setup). Only while a race is on (same 2 s `g_race_seen_us` window as fast race).
- Map: draws into bp 6720 bw 2 (128x256) are kept only every `PS2_LOW_FX_MAP_EVERY`-th frame (default 4, 0 = never), dropped in between (reflections stale).
- Post passes (`PS2_LOW_FX_POST`, default 1): sprites into the race frame (bp `PS2_LOW_FX_FRAME_BP`, default 6720, bw 10, colour format) with texturing + blending, covering >= 90% of 640x448 and whose texture base is a live render target are dropped. The final display copy (other target, no blending), opaque clear and HUD are not matched.
- Log: one startup `[lowfx] on: ...` line; every stats period `[lowfx] map draws dropped X kept Y, post passes dropped Z (prims P)`.
- NOT done: skipping image uploads/CLUT loads (not provably only used by dropped draws; PS2_NO_EFFECT_UPLOAD measured no gain, test 59); other effect targets (the 640-wide effect buffers are already dropped by PS2_FAST_RACE); the frame base is fixed (6720) unless PS2_LOW_FX_FRAME_BP is set, since another race had other bases.

## Low effects (PS2_LOW_FX, 2026-12-10; compile-checked only, nothing run or measured)

- `PS2_LOW_FX` (default 1; 0 = exact old behaviour; PS2_SAFE=1 turns it off) in `engine/runtime/src/gs/hw/hw.cpp` (`lowfx_drop`, called from `draw()` right after `update_setup` and the PS2_SKIP_* checks: before the colour filter, vertex conversion, batching and state setup). Only while a race is on (same 2 s `g_race_seen_us` window as fast race).
- Map: draws into bp 6720 bw 2 (128x256) are kept only every `PS2_LOW_FX_MAP_EVERY`-th frame (default 4, 0 = never), dropped in between (reflections stale).
- Post passes (`PS2_LOW_FX_POST`, default 1): sprites into the race frame (bp `PS2_LOW_FX_FRAME_BP`, default 6720, bw 10, colour format) with texturing + blending, covering >= 90% of 640x448 and whose texture base is a live render target are dropped. The final display copy (other target, no blending), opaque clear and HUD are not matched.
- Log: one startup `[lowfx] on: ...` line; every stats period `[lowfx] map draws dropped X kept Y, post passes dropped Z (prims P)`.
- NOT done: skipping image uploads/CLUT loads (not provably only used by dropped draws; PS2_NO_EFFECT_UPLOAD measured no gain, test 59); other effect targets (the 640-wide effect buffers are already dropped by PS2_FAST_RACE); the frame base is fixed (6720) unless PS2_LOW_FX_FRAME_BP is set, since another race had other bases.

## GS traffic on real capture (test 70 race capture, 2026-12-10; offline numbers, nothing run on the Vita)
Tool: `native/tools/capreplay/gs_analysis.cpp` (own main; `bash native/tools/capreplay/build_gs_analysis.sh`, then `gs_analysis cap.bin`; `PS2_GS=hw gs_analysis cap.bin` runs the real hw renderer headless on Mesa and prints its stats; default PS2_GS=none is fast). Capture data stays under ~/gt4caps.
- **The capture records PATH3 twice** when the VU1 thread is on: role 0 (emulation thread, when the packet is queued: 788,690 qw = 12.6 MB) and role 1 (VU thread after the MSKPATH3 hold logic = the order the GIF really sees: 589,623 qw = 9.4 MB over 3 frames). The "390k-590k qwords per frame" is both roles added; the real PATH3 is about 3.0 MB per frame, 586,772 of the 589,623 qw are IMAGE data (172 / 172 / 103 transfers per frame; frame 2 is cut off). `capreplay replay/render` feeds both roles, so its PATH3 stream is garbage (replayed picture has a broken HUD, `hw` counts 7,586 downloads that do not exist). Fix in capreplay.cpp / framecap.cpp (not mine): skip PATH3 records with role 0 when flags & 2 (gs_analysis does).
- **Uploads vs GS memory**: only 1.2% of the 8.96 MB (8 + 8 + 1 of 447 transfers) is byte-identical to what GS memory holds at the destination. Content is identical frame to frame instead: every transfer of frame 1 (3.19 MB) and frame 2 (3.01 MB) has content that an earlier frame uploaded, 99% to the same destination, but the slots (dbp 12224-16064, 64 wide, rotating textures) are overwritten by other textures in between, so a memory compare cannot see it. A texture-content cache (hash per transfer, lazy VRAM write) is the only way to remove it; not written.
- `PS2_UPLOAD_SAME_SKIP=1` (default off; gs.cpp `up_begin/up_piece/up_compare`, `hw::upload_ram_current` in hw.cpp): identical uploads skip the VRAM write and the `hw::before_write` (deferred from TRXDIR to the first differing piece; only when no live render target / open batch overlaps; PSMCT32/16/16S/T8/T4). `PS2_UPLOAD_SAME_CHECK=1`: every 8th eligible transfer is written the old way and its verdict compared with whether memory changed (`[gsdbg] UPLOAD_SAME MISMATCH`). Replay with hw (443 eligible transfers): 3 skipped whole (0.7%), 14 declined (target overlap), 55 self-checked, 0 MISMATCH, GS memory and picture hashes equal with and without. Expected saving on this race: about 0.1 MB / 3 frames, 3 invalidations: not worth turning on.
- **Targets** (FRAME writes): race frame bp 6720 bw 10 PSMCT32 h 448 (~54.6k vertex kicks per frame); map bp 6720 bw 2 h 256 (2.4k, same base); bp 11200 bw 4 h 256 (1.3k); bp 15968 bw 10 (3.9k); bp 15872 / 14688 / 16064 bw 1; Z bp 13664 bw 10. Display: DISPFB2 alternates bp 4480 (0x948C) and bp 0 (0x9400), bw 10, PSMCT24; the display copy is a sprite into 4480/0 reading tex bp 6720 bw 10 psm 00.
- **Low effects / render scale (test 70 log)**: both did engage once the race ran (log: `[lowfx] map draws dropped 9512 kept 3520`, `render scale: target bp 6720 bw 10 h 448 drawn at 6/8 (made 1)`); the zero lines were the menu phase before the race window opened. The scale target was then given back: `goes back to full size (read as an index or 16-bit texture); this base stays at 1.0` (T4 / T8 sprites read from tbp 6752 etc. inside the frame's pages: the map's palette passes), so scaling lasted about 100 frames. Not changed.
- `PS2_RACE_DETECT` (default on, 0 = old): hw.cpp `race_detect`: a bw 2 PSMCT32 draw at the base of a bw 10 target with >= 32 draws opens the race window (same `g_race_seen_us` as the colour filter, once per frame) and learns the frame bp (`g_race_fbp`); `lowfx_drop` uses it instead of 6720 (PS2_LOW_FX_FRAME_BP still overrides). Replay of the capture: `[lowfx] race detected from the draws: frame bp 6720`. This also lets fast race (effect buffers dropped) start earlier. PS2_RENDER_SCALE_BP unchanged (6720).
- **CLUT / readbacks** (faithful replay, 3 frames): 475 / 475 / 429 CLUT loads per frame, all by TEX2 with CLD (no TEX0 CLD), 40% repeat the previous CBP with no upload in between; 4 per frame have a CBP inside the race frame (cbp 6724 x1, 6949 x3, T4). Downloads: 9 in 3 frames (display 1, CPU write over the frame 2, overlap 2, grow 4), 0 CLUT downloads, 0 TRXDIR 1/2. `PS2_CLUT_CACHE=1 PS2_CLUT_SAME=1`: batches 2599 -> 2561 (-1.5%), same end state: no gain. So CLUT loads and readbacks are not the race cost on this capture; per frame it is ~870 batches / 1,060 passes, 54.6k kicks into the frame and the 3 MB texture stream.

## Render thread profile on capture (test 70 race capture, 2026-12-10; PC replay, i386 build, Mesa Intel iris; nothing run on the Vita)
Benchmark: `GSA_BENCH=N PS2_GS=hw gs_analysis cap_000.bin` (`native/tools/capreplay/gs_analysis.cpp`, build with `build_gs_analysis.sh`): replays the 3 captured frames N times through the real hw renderer (role-1 PATH3 only; the role-0 duplicate is skipped), snapshot restored each loop (`GSA_NORESTORE=1`: replay again on the end state, warm caches = closer to a steady race), prints the render thread's CPU time per frame (CLOCK_THREAD_CPUTIME_ID, GL driver included) and the oracle after every loop: FNV hash of GS memory and of the displayed picture. `GSA_STATS=1` prints the hw stats line, `GSA_PROF=file` samples the PC with SIGPROF (perf/valgrind are not installed; resolve with nm, see the script idea in this section). Oracle for the capture: **mem F40EEBDA61828536, pic 5C8B5AA283A3DE0F**, equal in every loop, restored or warm, before and after the changes below.
- **Hot list (warm replay, share of samples, self time)**: Mesa driver (libgallium) 35%; libc (memcpy of texture uploads, snprintf) 11%; `ps2::gs::read_row` (texture/target decode, swizzle walk) 9%; `hw::run` (batch to GL passes, mostly inlined GL calls) 8%; kernel vsyscalls (GPU ioctls) 7%; `write_packed_run` 3.4%; `hw::draw` (per-primitive convert) 3.4%; `vertex_fast` 2.4%; `read_pixel` 1.9% (CLUT load); `palette_row` 1.5%; `image_fast` 1.4%. Of the decode: 4.4 M texels per 3 frames are decoded cold (303 new textures per loop, 4 PSMT4 512x512 index textures ~18 ms each), 750 re-sent unchanged by fingerprint.
- **Changes** (output identical, oracle equal): (1) `hw.cpp` `glcache::p4_lean()` default ON (`PS2_P4_LEAN_DRAW=0` = old): the "last drawn" stats text of a target was formatted with snprintf on every batch (~2.5% of samples in vfprintf); now only when a log line asks. (2) `gs.cpp` `read_row`: PSMCT32/CT24/CT16/T8/T4 walk 16-bit offset tables (`g_o32_16` etc.) over a per-page pointer without the per-pixel wrap (a page wrapping past GS memory is copied first), T4 nibble branchless: less cache for the tables on the Vita's small L1.
- **Before/after** (same machine, interleaved runs, warm; the box was shared with other builds so absolute ms swing 2x between runs, medians of 11 loops): before 72 / 83 / 90 ms per frame, after 63 / 77 / 79 ms (about -10%); the stats-text change alone measured about -8% on a quiet run. The remaining cost is the GL driver and the texture upload stream, not the GS decode; on the Vita glTexImage2D of 3 MB indices as RGBA32 per frame and the 870 batches x GL state calls are the next targets. Not changed here: PS2_P4_UNIFORMS / PS2_P4_VIEWPORT / PS2_P4_PROGRAM_MEMO (default off, hashes equal on the capture, no measurable gain on the PC).

## Native path on real capture (Worker, 2026-12-10; offline on ~/gt4caps/t70/cap_000.bin, nothing run on the device)
Tool: `capreplay replay|native|nativecheck|modelcheck cap.bin` (use `PS2_GS=none` for replay/native: 2 s instead of minutes; `nativecheck` and `modelcheck` take about 5 s).
* **replay**: the old compare paired program N of the recording with program N of the replay. With the VU1 thread the capture starts with queued backlog and the record order of thread-crossing events is approximate,
  so the sequences were shifted (11,650 of 17,561 calls "mismatched", 34% matched, mostly empty-vs-output). Now the program sequences are aligned (banded edit distance on the pc) and PATH3 records of role 0 are
  skipped when the VU thread was on (they are recorded twice). Result: 17,558 of 17,561 calls paired; **17,054 (97.1%) byte-identical**, 486 differ only by float rounding (every word within 2 units or 0.25%; 27A8 365, 2058 69, 2978 39, 2908 13: device ARM
  vs x86), **18 real mismatches** (99.90% match incl. rounding): 2 are mispaired backlog calls, the rest differ in a few words of 2908/2978 (garbage bits above the ADC bit of XYZF2 word 3, and one ST word). The translated and the hand-written replay give the same numbers.
  `bytes in` in `info` now comes from a replay and credits a VIF1 record to the first program started inside it (the recording order cannot say; approximate).
* **ADC in the native decoder** (`render::decode_tag`, `plan_runs`, planned batch form `BatchHeader.pad = runs`): a vertex with ADC is queued but kicks nothing (GS: `kick(draw=false)`); strips become runs of drawn triangles
  (a lone triangle between culled ones goes to a list run, the last run keeps the tag's strip type), lists and fans a list run; a chunk whose kicks all have ADC is consumed without a draw (counter `all-ADC chunks dropped`).
  Fallback of a run that the render thread refuses = rebuilt GIF packet of that run.
* **nativecheck** (reference = the real GS vertex kick: `gif::render` on every tag with PS2_GS=cpu, the rasteriser entry point is wrapped at link time and records the triangles): 6,060 path-1 packets, 6,900 tags, 4,936 geometry tags.
  Before (no ADC, as on the device): 0 converted (all real tags carry ADC). After: **4,376 of 4,936 geometry tags (88.65%; 97.5% of their vertices) converted, 0 mismatches** (44,659 triangles GS = native, identical x y z f rgba s t q).
  Not converted: 560 tags (11.3%), all `flg 1 REGLIST, no PRE` UV/XYZ2 sprite tags (PRIM 6 from earlier state, e.g. regs 53D353D3): needs PRIM tracking on the VU thread, not done (unsafe without it).
  1,558 of the converted tags are all-ADC (culled chunks: nothing is drawn).
* **27A8 CPU model (render-shadow / gpuxf)**, wrong in three ways: (1) the matrix, viewport and clamp constants were read from VU memory TOP+0xC1..: the stub only reloads them when its operand says so, otherwise they are in
  vf28..vf31 (M), vf25 (S), vf26 (O), vf24 (clamp) from the previous call (memory was right for ~50% of calls) -> hook now passes VF0..31 (`model_shadow(..., vf)`, vu_micro.cpp shadow_call);
  (2) the clamp vector holds NaN in x/y/z (= no clamp): VU MINI compares as integers, `fp::min`; the plain `<` picked the NaN and every coordinate became 0 / 2^31 saturation; (3) operation order and VU float rules (translation added last, `fp::div` truncated Q, fin/fout).
  `capreplay modelcheck` runs the model on all 2,251 27A8 calls: x, y, z, ST **100% exact** (80,582 vertices), fog byte 80,532 exact / 50 off by 1, colour 0 differing, gpuxf self-check 0 mismatches (was 1,846 real).
  Not solved: the cull model (which triangle gets ADC) agrees only ~58-64%: the program's cull flag is software pipelined with the previous iteration (`cullf`, 2910/28B0 in vu1_natives.cpp); the shadow counters for it remain informational.

## vitaGL readback + texture upload switches (Worker, 2026-12-10; nothing run on the Vita)
- `PS2_GPU_BOUNCE=1` (default off, experimental): `download()` (`hw.cpp`, Vita branch) reads each dirty run of a non-scaled target with `vglReadTexRect` (GPU transfer into an uncached-RAM bounce buffer) after the GPU wait; GL_FALSE or a libvitaGL without the symbol (weak) = old direct CDRAM read. The stats line prints `[hw] gpu bounce: N reads, X MB, xfer Y ms, copy Z ms, MB/s` per period: it must beat ~20 MB/s to stay.
- `PS2_TEX_SUBIMAGE=1` (default off, experimental): decoded textures and the upload staging texture that already have the same size are refilled with `glTexSubImage2D` instead of `glTexImage2D`; `[hw] texture reallocs avoided ...` counts them. Default off because vitaGL's `glTexSubImage2D` (textures.c `_glTexSubImage2D`) is NOT free of reallocation: a texture sampled within FRAME_PURGE_FREQ frames is first copied whole into a new block, so it only wins for idle textures; needs a device A/B. CLUT tables/scratch/target allocations are not hot (allocated once) and unchanged.
- PC oracle (`GSA_BENCH=3 PS2_GS=hw`, t70 cap_000): mem F40EEBDA61828536, pic 5C8B5AA283A3DE0F with PS2_TEX_SUBIMAGE 0 and 1.

## Native batch path vs plain GIF path on the real capture (Worker, 2026-12-10; PC replay on Mesa, nothing run on the device)
- `GSA_NATIVE=1 PS2_GS=hw GSA_BENCH=N gs_analysis cap_000.bin` (`gs_analysis.cpp`): sets PS2_RENDERER=native + PS2_NATIVE_BATCH=1, starts the render ring, and feeds every path-1 packet through `render::vu_packet` with role Vu exactly like `gif::out` (consumed = batch / dropped state on the ring; refused = plain kGif message); the main thread plays the render thread (`render_pending`, drained before any non-path-1 record). Time of `vu_packet` (VU thread work, about 9.5 ms/frame on x86) is printed apart and NOT counted. State loads between loops run on a helper thread (the load is a ring message). `GSA_PPM=file` writes the displayed picture of the last loop.
- **Picture: identical.** GS memory F40EEBDA61828536 and picture 5C8B5AA283A3DE0F in every loop, restored and warm, with and without the native path; the two PPMs are byte-identical (`~/gt4caps/out/plain.ppm`, `native.ppm`). 8,454 batches / 181,977 vertices per run (8,454 with ADC -> 23,679 draw runs, 4,674 all-ADC chunks dropped), 0 came back as GIF packets. hw sees the same work in both modes: 5,198 batches, 6,386 GL passes, 105,000 primitives.
- **Render thread ms/frame** (warm, `GSA_NORESTORE=1`, interleaved 3 pairs x 8 loops, medians): plain 82.3 / 81.9 / 81.1, native 85.1 / 78.1 / 78.6 (box noise +-5 ms): about -3% at best, i.e. in the noise. Samples: `vertex_fast` + `write_packed_run` (the GIF walk, ~6% of samples) vanish, `apply_batch` + ring costs eat part of it. The render thread is GL driver / texture bound (the same 6,386 passes), so the native path gains only on the VU-thread-offloaded decode, not on the render thread itself.
- Not done: the 560 REGLIST sprite tags (PRIM 6 from earlier state, UV/XYZ3/UV/XYZ2): needs PRIM tracked on the VU side (state packets with reg 0 are "side effect" today) and a sprite entry in gs/hw (`draw_strips` takes types 3/4 only), i.e. a gs/ change.

## Why batches end + PS2_PAL_VTX (Worker, 2026-12-10; PC replay on Mesa of ~/gt4caps/t70/cap_000.bin, nothing run on the Vita)
Counters (always on, printed by the hw stats line, cleared each period): `[hw] batch breaks by reason`, `[hw] state-change breaks by differing fields`, `[hw] extra GL passes from batches` (`hw.cpp` `g_brk`, `brk_setup`, `setup_diff`). `GSA_MEMDUMP=file` in gs_analysis dumps GS memory after the last loop (to diff two runs).
**Ranked table, plain GIF path, 3 race frames, 2,599 batches / 3,193 passes (PS2_PAL_VTX off):**
| rank | why the batch ended | batches | share | verts/batch |
|---|---|---|---|---|
| 1 | CLUT load looked for a CLUT in a target (`clut_on_gpu`: flush before the search, every TEX2 CLD) | 1,826 | 69.8% | 46.7 |
| 2 | Setup (draw state) changed | 402 | 15.4% | 91.7 |
| 3 | CPU CLUT load read (`before_read` kWhyClut) | 357 | 13.6% | 158.8 |
| 4 | image upload (before_write) | 31 | 1.2% | 67 |
| 5 | display read | 1 | 0.0% | 36 |
So 83% of all breaks are CLUT loads (475 per frame), not texture or blend changes: the batch reads g_state.clut when it is flushed, so every CLUT load had to close it, and the CLUT hash in the Setup also made each new palette a new Setup. Every CLUT-ending batch was an indexed textured batch with fog on (race), 658 also bilinear. Of the 402 Setup changes only ~120 involve a CLUT; the rest are tex params / blend / alpha test / depth / frame.
Extra passes (3,193 passes - 2,599 batches): alpha-write-later passes 552 (blend alpha_c/twice), blend-twice 121, alpha-test stages 24. These are real GS semantics (RGB then A written separately); not changed.
**Implemented: `PS2_PAL_VTX=1` (default off, experimental).** (a) `Setup::palv`: an indexed texture read through the palette shader gets no CLUT hash in its Setup (csa zeroed for 8-bit); (b) each vertex names its palette row of the shared `g_palettes` texture in the fog slot as `fog + 256 * (row - palbase)` with groups of 64 rows (`Batch::palbase`, uniform `u_palrow` = group start; a batch ends when the next draw's row lies in another group, counter "palette row group full"; fog stays exact to ~0.001 in highp); the row of the current CLUT is made at draw time (`palv_index`, memo per CLUT stamp), a wrap of the 1024 rows draws the open batch first; shader bit `kPalVtx` (bit 31); (c) a batch with palv, or one that reads no CPU palette, no longer ends on a CLUT load (`batch_spares`) unless it draws over the CLUT's pages.
**Result (same capture, PC, warm):** batches 2,599 -> 1,581 (-39%), GL passes 3,193 -> 2,175 (-32%), primitives equal; render thread median 71.9 -> 66.2 ms/frame (-8%; Mesa draws are cheap, the Vita pays tens of us per draw so more there). Oracle equal in restored, warm and GSA_NATIVE=1 runs: **GS memory F40EEBDA61828536, picture 5C8B5AA283A3DE0F**. (A first version with a 0.05 fog guard and 128-row groups changed 83 words of memory by 1 in G through fog rounding; guard 0.01 and 64 rows fix it.) Remaining breaks: 1,544 Setup changes (tex address/size + tex params + blend...: the next lever is texture arrays/atlas, 276 x tex addr+CLUT(T4 csa/cpsm)+tex params), 48 uploads, 6 CLUT loads over the batch's own target.
Why default off: the fog-slot encoding needs one Vita check (colours of fogged indexed draws; precedent: gpu_clut already puts up to 65535 in the same highp varying). Switch listed in known_options.inc, stability.cpp, options_all_on.txt.

## PS2_TEX_ATLAS: small indexed textures in shared atlas pages (Worker, 2026-12-11; PC replay on Mesa of the t70 capture, nothing run on the Vita)
- Ranking (PAL_VTX=1, per 3 frames, 1,544 state-change breaks): same texture again 341, A-B-A 219, one of the last 8 textures 175, new texture 809. Only the texture address/CLUT differs in 115 breaks, so an atlas alone can only join a minority; many breaks also change wrap/clamp, tex params, blend, depth/frame/scissor. New stats lines: "state-change breaks by texture sequence / by atlas use / into non-atlas draws by texture kind", "texture atlas: ...".
- Design: PSMT8/PSMT4 textures up to 256x256 with wrap REPEAT/CLAMP/REGION_CLAMP are decoded into slots of 1024x1024 index pages (default 6, PS2_TEX_ATLAS_PAGES up to 8, ring reuse with flush + gpu_wait). Each vertex carries attribute 3 (slot origin, size, wrap mode, texture size); the fragment shader wraps/clamps each of the 4 manual bilinear taps inside the region, so no gutter. The ST scaling stays in the shader (folding it on the CPU changed rounding). Needs PS2_PAL_VTX=1. Default OFF.
- Numbers (3 frames): batches 1,581 -> about 1,350 (-15%), GL passes 2,175 -> about 1,900. ms/frame on the noisy box about 63-68 -> 55-70, not a clear win. PAL_VTX=0: atlas is not used (hash unchanged F40EEBDA61828536).
- **Memory hash bug fixed (2026-12-11):** with atlas on, GS memory was 394402EDEA255F95 (picture equal). Root cause: not the joining of the textures but the target height. A batch runs with `find_target(..., bottom+1)`; when a later batch needs more rows than the target has (here bp 6720 bw 2, 128 x 256: first draws reach y 96, the next ones y 384 -> 224 rows), `find_target` downloads, drops and remakes the target, and the depth buffer (lives with the target on the GPU only) is made again. The old path (one batch per texture) therefore ran the second batch with a fresh Z; a joined batch sizes the target for all its draws at once and keeps Z across them, so the Z test (GEQUAL, zmsk 0) now rejected pixels (153 to 1,576 differ, rows 77-95). Found by hashing the 128 x 256 target after every flush and limiting joins by count (first bad join = draws 22 -> 23, textures 12224 region clamp -> 12362 repeat). Check: forcing the target to 256 rows made atlas-off, atlas-joins-off and atlas-on agree except for one other page (bp 992), which the fix below also removes.
- Fix (`hw.cpp` `atlas_would_grow`, used in `draw` right before the batch is opened): a draw that would join an open atlas batch under another slot ends the batch first when it has Z on (`zte`) and its rows (page-rounded `min(scay1, ceil(maxy)) + 1`) are more than the open batch's rows and the target's current height (the old path would have grown the target there). Result in the t70 capture (PAL_VTX=1): mem F40EEBDA61828536, pic 5C8B5AA283A3DE0F with atlas on and off, restored and warm (`GSA_NORESTORE=1`), and with `GSA_NATIVE=1`; synced hash equal to atlas off (2BC8236D373F5CB8). 3 frames: batches 1,581 -> 1,337 (atlas off -> on), GL passes 2,175 -> 1,895 (the check costs about 12 batches). Default stays OFF.
- Note for later: the oracle (F40E...) itself depends on this depth-loss-on-grow behaviour (a target forced to 256 rows gives 9C1942F99A0F056A with atlas off too). If `find_target` ever keeps the depth buffer when it grows, the oracle changes and the check can go.
- Hash: picture 5C8B5AA283A3DE0F equal in every run. GS memory hash is NOT equal with the atlas (394402EDEA255F95 vs F40EEBDA61828536) when draws with different textures are joined; with a flush between atlas draws it is equal. Narrowed to one plain draw after two joined atlas draws: 153 pixels of an effect target differ (dark values) although vertices, uniforms, palette rows, texture 6, Z buffer and colour pre-state are all identical, so the cause is not found. Therefore the switch stays off and is only commented in options_all_on.txt.
- gs_analysis: GSA_SYNC=1 also prints a hash of GS memory after reading every GPU page back; GSA_MEMDUMP is now written exactly as hashed. Vita: the atlas shader and the 4th vertex attribute were not run on the device.

## PS2_KEEP_DEPTH: target regrow keeps the depth buffer (Worker, 2026-12-11; PC replay on Mesa of the t70 capture, nothing run on the Vita)
- Problem: `find_target` for a draw needing more rows than the target's texture has (`ah`, a power of two >= 64) downloaded, dropped and remade the target, and its Z (a renderbuffer of the framebuffer slot, GPU only) started cleared. The PS2 keeps Z in VRAM at ZBP.
- Fix (`hw.cpp` `keep_depth_on`, `make_target`): vitaGL has no depth texture sampling / gl_FragDepth path worth using here, so no depth copy. Instead, with PS2_KEEP_DEPTH=1 a new target's texture is made at least min(512, rows VRAM leaves from its base) high; a larger draw then grows it in place (existing path: slot and depth buffer are sized by the texture and survive, new rows are filled from RAM). Cost: small targets (128x64 and so on) become 512 rows of texture and depth (e.g. 128x512x4 = 256 KB), and slots of one size are shared by more targets (a slot lent to another target clears depth). Default OFF; in known_options.inc, stability.cpp kExperimental, options_all_on.txt (commented).
- Stats: "since last: targets made again for more rows (depth lost): N, grown inside their texture (depth kept): M". t70, 3 frames: 8 remakes + 8 in-place growths without the switch, 0 + 16 with it.
- Oracle (PAL_VTX=1, atlas on and off agree in every case): switch off mem F40EEBDA61828536 pic 5C8B5AA283A3DE0F synced 2BC8236D373F5CB8; switch ON mem E942675E95D33D25 pic 5C8B5AA283A3DE0F (picture unchanged) synced 0F06A78C3DBD5347. CPU rasteriser (PS2_GS=cpu): mem 013BCEB8457098F5.
- Versus the CPU reference (GS memory after read-back, `GSA_MEMDUMP=<p>` now also writes `<p>.sync`): effect target bp 6720 bw 2 (128x256): pixels differing from the CPU 14,479 -> 13,399; of the 1,294 pixels that the switch changes there, 1,080 now equal the CPU and none did before. The rest of the 128x256 difference is other hw-vs-CPU gaps (not depth regrow). Final picture: hash identical with the switch on and off (it does not touch the displayed frame in this capture); hw differs from the CPU picture either way.
- Caveat: the switch also changes 61,440 pixels of bp 4480 bw 10 (640 wide, 96 rows), where the off result equals the CPU for 56,561 of them. That target is drawn with two Z buffers sharing one hw depth buffer ("not exact yet" line), so keeping Z across the grow makes draws with different ZBP see each other's Z; the old reset hid it. Not in the displayed picture of these 3 frames; a per-ZBP depth would be the real fix. Hence default stays OFF until a device race looks right.

## PS2_DEPTH_PER_ZBP + PS2_GPU_GROW: Z per ZBP, target grow without a download (Worker, 2026-12-11; PC replay on Mesa of the t70 capture, Vita build links, nothing run on the device)
- **PS2_DEPTH_PER_ZBP=1** (default off): `hw.cpp` `g_zdepth` pool of Z renderbuffers keyed by (ZBP, ZPSM, texture width), up to 24 (8 on the Vita), LRU. A batch that uses depth (`depth_attach`, called where `depth_on` was) swaps the right renderbuffer into its slot's framebuffer (`Slot::attached`); a new one is cleared once. A slot lend re-attaches the slot's own renderbuffer (sizes always fit). Z now survives a slot being lent to another target and two ZBPs drawn into one colour target no longer share Z. Not "one FBO per (colour, depth) pair": on the Vita an FBO costs a GXM render target (kRenderTargets 40), an attachment swap costs none. Off the Vita a Z buffer is made at least 512 rows tall (unscaled), so a target growing keeps its Z; on the Vita a renderbuffer must match its colour texture, so the key includes the rows there (grown target = new Z, lost). Risk (Vita, unrun): re-attaching a renderbuffer to a vitaGL framebuffer and `vglSetFramebufferDepthOff` order.
- **PS2_GPU_GROW=1** (default off): `grow_on_gpu`: a target whose draw needs more rows than its texture has (find_target's old download + drop + make) gets a taller texture in place (same Target object: uid, dirty/need/cols, kept CLUT, pointers), its colour rows `[0,h)` copied by a draw (copy shader, as `move_pages`), old texture deleted, new rows filled from RAM (`upload kUpGrow`) as for the in-texture growth. No readback, so no fence and the RAM/GL bookkeeping (`dirty` = GL newer than RAM) is untouched. Scaled targets and a failed `target_fbo` fall back to the old path. Stats line `Z buffers made ... targets grown by a GPU copy N`.
- **Oracle** (PAL_VTX=1, GSA_SYNC=1; thread on and off agree for each): base mem F40EEBDA61828536 pic 5C8B5AA283A3DE0F synced 2BC8236D373F5CB8; DEPTH_PER_ZBP mem 3FA7C85707809436 pic same synced 198EABC41B7D34E8; GPU_GROW mem 739740C684C9C952 pic same synced B50EAE92EC800AD0; both mem 297C639BA0DD7E92 pic same synced 53DDD176B604ED20 (= KEEP_DEPTH + DEPTH_PER_ZBP). CPU reference mem 013BCEB8457098F5.
- **Differing pixels vs the CPU rasteriser** (synced GS memory, words): effect target bp 6720 bw 2 (128x256): base 14,479; PER_ZBP 10,028 (also bp 6944 area: page 217-223 9,293 -> 6,164); GPU_GROW alone 14,479 (unchanged, it loses Z as before); both 10,028. KEEP_DEPTH alone was 13,399. Total all memory: 623,652 -> 619,201 (PER_ZBP). Final picture hash unchanged in every combination (5C8B...).
- **bp 4480 bw 10 (pages 140-169) is not a depth regression, it is aliasing.** Those draws never use Z (ztst ALWAYS, zmsk 1), and PER_ZBP alone leaves it at 4,879. With GPU_GROW (and KEEP_DEPTH) it goes to 60,721 because pages 140-169 are also inside the Z buffer at ZBP 2240 (pages 70-209): the CPU reference ends with the Z clear pattern 0x00668626 there; hw never writes Z to RAM, so what the region holds depends on when the target's dirty colour pages reach RAM. The old regrow download-then-remake wrote the colour early and the later Z-pattern from the capture's initial RAM image survived; with the colour kept dirty the end-of-run read-back writes it over. Proof: GPU grow plus a download in `grow_on_gpu` gives exactly the base oracle (F40E...). The KEEP_DEPTH note about two ZBPs sharing a buffer was wrong for this target. Excluding that Z-aliased region everything is equal or closer to the CPU.
- **Fences** (GL thread on, 20 loops x 3 frames): download fences 420 -> 280 (7.0 -> 4.7 per frame; the 'grow' downloads were 80 targets made again per 20 loops, now 0, replaced by 80 GPU copies); producer wait for downloads 813 -> 472 ms. No deadlock, GSA_BENCH=20 hashes identical across loops.

## PS2_GL_THREAD: GL submission thread (Worker, 2026-12-11; PC replay on Mesa of the t70 capture, Vita build links, nothing run on the device)
- **Switch** `PS2_GL_THREAD=1` (default off, experimental; also `PS2_GL_THREAD_CORE` default 2 = the VU1 core, `PS2_GL_RING_MB` default 6 Vita / 16 PC, `PS2_GL_AHEAD` default 2 presented frames of GL work in flight). Files: `gs/hw/gl_thread.hpp/.cpp` (new), `gl_names.inc`, hw.cpp, queue.* (`Ring::reserve/publish`, role Gl), `system.cpp gl_thread_post`, `window.cpp` (the swap runs on the GL thread).
- **Design.** hw.cpp stays the producer (GIF decode, state, texture decode, batch building, glcache shadow state). Every GL name in hw.cpp is `#define`d to `glt::name` (gl_names.inc). Off: a plain call. On: (a) value-only void calls (glDrawArrays, glUniform*, glBindTexture, glViewport, ...) are POD records (`Rec<P...>`: run function, GL function pointer, args tuple) written in place into a chunk of a 3rd `queue::Ring` and run later by the GL thread; (b) client memory is copied into blobs in the same chunk and the record points at the copy: vertex arrays (copied at glDrawArrays from the glVertexAttribPointer shadow, one copy shared by all passes of a batch), glTexImage2D/glTexSubImage2D pixels, id lists, and `glt::tex_rect` (decoded rows for uploads, palette rows, atlas slots; on the Vita the GL thread memcpy's into vglGetTexDataPointer as before); (c) fences (`glt::sync`: publish, GL thread runs everything before and then the call, producer waits): glGen*, glGetUniformLocation, shader build, glReadPixels, glFinish when the CPU reads next (download), vglGetTexDataPointer reads, vglReadTexRect, vglSceneFlush, make_context. glGenTextures hands out ids from a pool of 32 (one fence per 32). The GPU wait before CPU texture *writes* (`gpu_wait(true)`) is a recorded glFinish (no producer stall). Chunks publish at 32 KB, when the GL thread is idle after a batch, at render_pending exit and present. Present records a frame marker and the producer waits only when the GL thread is more than PS2_GL_AHEAD presents behind; the Vita buffer swap (`swap_adaptive`) is posted to the GL thread. A blob and the records naming it always land in one chunk (SkipRec/pad records in the chunk walk).
- **Threads.** Vita: main core 0 = render/producer, EE core 1, GL thread core 2 (shares VU1's core: it waits ~246 s per run), 2 MB stack. vitaGL has no thread-local state (grep of upstream/vitaGL: only its own GC thread), so one serialized caller thread is enough. PC: the GL thread makes the surfaceless EGL context current.
- **Oracle** (GL thread on): mem F40EEBDA61828536, pic 5C8B5AA283A3DE0F in every loop for GSA_BENCH=20 restored, 20 warm (NORESTORE), PAL_VTX=1, PAL_VTX+TEX_ATLAS warm, GSA_NATIVE=1 restored, GSA_NATIVE+PAL_VTX warm; no deadlock. Off: unchanged.
- **ms/frame** (PC, quiet box, warm, plain path): single render thread 63-65; producer thread CPU 37-40; GL thread CPU 43; wall 54 (the rest is fences: ~3 downloads/frame drain the queue). That producer figure is the bound for the Vita render thread's non-GL work; there the GL part is larger. gs_analysis prints the split per loop. Stats line `[hw] GL thread since last:` (commands, chunks, MB, blobs MB, fences + producer wait ms, ring/frame waits, vertex copies shared/made, GL thread commands and busy ms).
- **Zero-copy step (2026-12-11, `PS2_GL_ZEROCOPY=0` turns it off).** (a) Texture decode: `decode` binds the texture first, then decodes straight into a `glt::stage` blob and `glTexImage2D` recognises that pointer (`take_blob`: same chunk, no copy; a blob that outlived its chunk aborts with a message); 214 MB decoded in place in 36 frames vs 11.6 MB still copied (small rects: palette rows, atlas slots, scaled uploads). (b) Vertices: a batch of >= 16 KB (and under a 3 MB Vita / 24 MB PC cap of lent capacity) is not copied: `flush` swaps `g_batch.v` with a pooled vector, the draws name the lent memory and a release record on the GL thread returns the vector (cleared) to the pool; 74 MB lent in 1572 batches vs 57 MB still copied (smaller batches) in 36 frames, so the producer memcpy fell from ~11 MB to ~2 MB a frame. (c) Texture ids: the pool of 32 is refilled by a record the GL thread runs into a shared buffer before it runs dry (`gen_request/gen_collect`), so glGenTextures fences fell from 119 to 51 per 36 frames (the rest are the first loop's burst). (d) `[hw] GL thread fences by kind since last:` splits fences (download / CLUT read / GL objects / scene flush / uniform locations / other) with the ms the producer waited, plus the blob copy / in-place MB.
- **Downloads (task 2, no change).** Per frame on t70: ~5 downloads (display 0.3, CPU write 0.7, overlap 0.7, grow 1.3, texture-from-target 2.0; 7 read fences, ~10 ms of producer wait, the GL thread is idle after each until the producer feeds it again). None was made GL-local: overlap with equal format is already a GPU page move (`move_pages`), the CPU writes need the bytes, 'texture other width psm 00' re-decodes the target's pixels with the PS2 page layout (a plain GL copy cannot reinterpret width), and 'grow' downloads to drop and re-make the target from RAM (a GPU copy into the bigger texture would also have to keep the RAM/need/dirty state, left for later). CLUT reads from a target (materialize_clut) are CPU consumers. So the fence stays for all of them.
- **ms/frame after** (PC, same binary A/B with PS2_GL_ZEROCOPY 0/1, warm, 3 runs x 16 loops, medians): producer CPU 39.0-40.9 -> 37.6-39.0; GL thread 45.0-46.3 -> 43.9-46.0; wall 56.1-58.5 -> 54.4-56.0 (box not quiet; the gain is the memcpy cost, larger on the Vita where memcpy is slow). Oracle mem F40EEBDA61828536 / pic 5C8B5AA283A3DE0F in every loop for GSA_BENCH=20: restored, warm, PAL_VTX, PAL_VTX+TEX_ATLAS, GSA_NATIVE, GSA_NATIVE+PAL_VTX warm; no deadlock; thread off also identical.
- **Risks (Vita, unrun).** (1) ~11 MB/frame of blob memcpy on the producer (vertices ~3.5 MB, texture pixels ~6 MB): done above (was: next step) building batch vertices and decoding textures straight into the ring. (2) Downloads/CLUT-from-target/readbacks drain the queue (fence = no overlap): 3 per frame here. (3) GL thread shares core 2 with the VU1 thread and `sample_emulation`; PS2_GL_THREAD_CORE to try 0/1. (4) swap_adaptive's vsync wait now blocks the GL thread, not the main thread; screenshots (PS2_CAPTURE) show the buffer one swap late. (5) glcache `PS2_GS_DEBUG` checks (glGetIntegerv) are fences. (6) `gpu_time` scene labels are set at record time, a frame earlier than the scene hook sees them (profile only). (7) Shader compile (cg) runs on the GL thread with a 2 MB stack.

## PS2_GPU_REINTERPRET investigation: texture-from-target downloads on the t70 capture (Worker, 2026-12-11; PC replay on Mesa, Vita build links, nothing run on the device)
- **Finding: the capture has no texture-from-target download to replace, so the GPU reinterpret pass was NOT written (no switch added, nothing to verify the oracle against).** The "texture-from-target 2.0/frame" in the GL thread section was read from `[hw] texture downloads since last, why not sampled in place: other width psm 00 6`; that line counts every target under a texture that is not the sampled-in-place one (`g_texture_why`), including the ones `bind_texture` then skips. Real downloads (`g_why[kWhyTexture]`, `g_texdown_from`) are 0 in 1 and 2 loops, with and without PS2_GL_THREAD / GPU_GROW / PAL_VTX / DEPTH_PER_ZBP / PAL_CPU / GSA_NATIVE.
- New stats line `[hw] texture-from-target reinterpretations by format pair since last:` (key: target psm/bw -> texture psm/bw, outcome skipped / fresh in RAM / DOWNLOAD). t70: 6 per loop (2 per frame), all `target psm 00 bw 10 -> texture psm 00 bw 2: skipped, another target sampled in place` (the bw 2 effect target at bp 6720 is sampled directly; the bw 10 frame under the same pages is not read). No PSMT8/PSMT4/16-bit combo occurs (PSMT8/PSMT4 from PSMCT32 already go through the remap shader path).
- The ~4.7 download fences/frame: 14 fences per loop for 5 real downloads (display 1, CPU write 2, overlap 2; plus grow 4 without PS2_GPU_GROW), because a download is one `glReadPixels` fence per row run. So the remaining fences are CPU writes, overlap and display; none is a reinterpretation. Oracle unchanged: mem 739740C684C9C952 with GROW (F40EEBDA61828536 base), pic 5C8B5AA283A3DE0F.
- If a race on the device does log DOWNLOAD lines of this stats line (the Vita log prints it), implement the convert pass against that combo list; the capture cannot test it.

## PS2_UPLOAD_TO_TARGET: CPU writes into the target's texture instead of a read-back (Worker, 2026-12-11; PC replay on Mesa of the t70 capture, Vita build links, nothing run on the device)
- **Switch** `PS2_UPLOAD_TO_TARGET=1` (default off, experimental; known_options.inc, stability.cpp kExperimental, options_all_on.txt). `hw.cpp upload_to_target` (after `partial_write` in `before_write`): an image transfer of CT32/CT16/CT16S/T8/T4 (<= 256x256 px) over pages ONE 32-bit colour target holds drawing on. The write's nibbles are grouped by 32-bit word; every word that is on a page GL holds newer and that the write sets whole (or whole bytes of it) is a target pixel; those pixels go to GL from RAM in `apply_written` (the `g_partial` route, rectangles by byte mask), the rest of the page stays GL's, RAM keeps the uploaded bytes, `dirty/need` unchanged (a page GL draws on is never sent whole). Words set only in part of a byte (one nibble) -> old read-back. Words set in some bytes only (the capture: T4 80x20 sets the low 16 bits of each word) are drawn with `glColorMask` (`g_up_mask`, the staging-texture draw of `upload`, needs the target's framebuffer: `target_fbo` at decision time, else read-back; `PS2_UPLOAD_WAIT` -> read-back).
- **Result on t70: no fence saved by this alone.** The 2 'CPU write' downloads per loop (T4 80x20 at bp 6720 bw 2 over the bw 10 frame, page 210) are gone, but the next CLUT load (16 entries, cbp in block 4 of page 210, drawn by the GPU) reads that same page: the download moves to 'CLUT' (`downloads since last: CLUT 40, display 20, overlap 40, grow 80` vs `display 20, CPU write 40, overlap 40, grow 80`). 4-bit CLUTs have no GPU CLUT path (`clut_on_gpu` is PSMT8 only), so that read stays. Download fences 420/60 frames (7.0 per frame) before and after; producer wait 772 -> 784 ms (noise).
- **Overlap downloads found** (`targets taking pages of others`): 40 per 20 loops = target bp 6720 bw 2 h 224 taking pages from bp 6720 bw 10 h 448 (the 60 other direction are already page moves). `each_move` refuses because `o.need` is set on pages 217-223 (CPU writes: 16x16 CT32 at 6952, 64x192 at 6752: fresh blocks on a dirty page; `move_pages` calls `flush_fresh(o)` first, so the move would be right). `PS2_MOVE_NEED=1` (needs the first switch) lets `each_move` ignore that: overlap downloads 40 -> 0, download fences 420 -> 340 (5.7 per frame), producer wait 772 -> 671 ms. Picture identical (5C8B...), but GS memory is NOT: mem 116C75365937D725, synced 071E5A04BCDDEE13; 13,568 words of pages 217-223 differ from the RAM route, 4,642 of them equal the CPU reference vs 4,276 for the RAM route (total differing words vs the CPU 623,652 -> 623,286), so it is no worse but not bit-equal; left off.
- **Oracle** (GSA_BENCH=20, plain and PS2_GL_THREAD=1, 20/20 loops equal, no deadlock): switch on = mem F40EEBDA61828536 pic 5C8B5AA283A3DE0F, GSA_SYNC synced 2BC8236D373F5CB8 (same as off); with PS2_GPU_GROW=1 mem 739740C684C9C952 pic same (= GROW alone), synced B50EAE92EC800AD0 (same as GROW alone). The switch is exact on this capture.
- **Next**: a GPU path for 4-bit CLUTs (or a read of just the 8x8 block) is what would make the capture's CPU-write cost go away; PS2_MOVE_NEED needs a device look at pages 217-223 (effect buffer).
