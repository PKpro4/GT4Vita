# Hand-written VU1 entry 27A8 (clip + cull A draw loop)

Files: `engine/games/gt4/vu1_natives.cpp/.hpp` (the program, key `936075FFBE07F724`), `native/tools/vu1native/harness.cpp`
and `build.sh` (PC test), small hooks in `engine/runtime/src/vu_micro.cpp/.hpp`, `system.cpp`, `engine/CMakeLists.txt`.
No game run, no game data: the harness uses synthetic chunks only.

## What it is
The translated program with the same operations, operands and order (same `vu_ops.hpp` primitives, so the same rounding), minus the
VU pipeline model. Registers are locals; flag/Q latency is replaced by what the model works out to on this code (checked by the
tests): FCGET/FCAND see the newest CLIP, FMAND sees the newest OPMSUB (or the MAC=0 of the `ADD vf0` at 28A8), every Q read sees
the newest DIV. Of the cross product only the Z lane is computed (the cull test reads MAC & 0x22; the result goes to vf0).

## Bit-exact (1,000,000 random chunks, 0 mismatches; a deliberately broken native build is caught at once; no ASan/UBSan result, the sanitizer build of the generated unit did not finish in time)
All 16 KB of VU1 memory; vf0-vf31, ACC, vi1-vi15, Q, I, P, R, MAC, CLIP, TPC, CMSAR0; kick list (address + packet bytes at kick
time, state packet first when vi14 != 0) and the escape PC. Live-out mask (`NativeLiveOut`, `register_native_program(key, fn, &live)`):
everything except **STATUS**.

## Not reproduced
* STATUS (sticky flag accumulation over every flag-setting op). No instruction of the 16 KB image reads STATUS (only FMAND/FCAND/FCGET
  occur; `grep` of the disassembly), so it is excluded from the check. Value after the native run differs from the translated one.
* The polygon clipper. A triangle with clip flags whose three vertices do not share an outside plane (the 0x2A58/0x2A98 paths that
  go to 0x2E08) makes the native program hand the call to the translated program from the unchanged registers. Nothing was kicked
  at that point; memory written so far is a prefix of what the translated program writes again (the pre-check keeps the output
  buffer clear of the inputs and of qword 870). Triangles fully outside one plane (trivial reject) stay native.
* Pre-check refusals (fall back to translated): strip count 0 or > 63, a strip-table entry < 3, not a multiple of 3 or > 300, output
  buffer overlapping the input qwords or qword 870. Real chunks satisfy all of these.

## Counters (printed in the `[vu] hand-written entry 27A8:` line each report)
chunks, vertices (GIF NLOOP), strips, culled triangles, trivially rejected triangles, clipper fallbacks, shape fallbacks. The ratio
chunks : clipper fallbacks on the Vita decides the gain (T3 of the design doc). In the synthetic mix 76% of "inside" chunks stay native
(random chunks mostly clip, which is not representative).

## Speed (PC, x86-64, g++ -O2, generic vectors, no NEON; `build.sh N seed bench`)
Typical frustum-inside chunks: native 1.5x to 1.9x faster than the translated function (best of 5; varies with chunk size).
Cost split on x86: DIV (double division through `fp::div`, kept for exactness) ~12%, CLIP ~7%. The Vita (NEON, FlagPipe and the
register round trips cost more there) was not measured: the NEON path is compile-checked only (vitasdk g++), not run. Expect more
than on the PC, not less, but treat that as unmeasured. Not done: NEON-specific tuning, a faster exact DIV, the stub entries
1C78/1C48/1C50/1C58 (own keys, same loop body inside) and the sibling entries 2978/2908 (mid-loop entries, other keys).

## Enabling on the Vita
1. Build as usual (`tools/build.sh vita`); `games/gt4/vu1_natives.cpp` is picked up by CMake automatically.
2. Set environment `PS2_VU_NATIVE=1` for the run (however the Vita host passes options; the log then shows
   `[vu] hand-written VU1 program enabled: entry 27A8`). Without it the translated program runs, as before.
3. Every 64th call is checked against the translated program (`PS2_VU_NATIVE_CHECK=n`; 1 = every call, 0 = never; first run: use 1).
   Mismatches print `[vu-native] mismatch ...` (first 10); the summary line shows calls/checks/differed.
4. `PS2_VU_NO_NATIVE=1` turns it off again.

## Test on the PC
`bash native/tools/vu1native/build.sh [chunks=100000] [seed] [bench]` (builds into `$VU1NATIVE_BUILD`, default `/tmp/vu1native_build`).
Chunk modes: inside, random, mirrored (winding flip), collapsed (all vertices equal: all culled), extreme (1e-30..3e38, denormals,
+-0), on-plane (|x|=w exactly, w+1ulp), zero w, near/far, outside (trivial rejects); 1-4 strips, 3-14 vertices each (up to 62 total),
random garbage everywhere else in memory, random initial registers/CLIP, vi14 on/off.

## Update: more entries (2908, 2978, 1C78, 1C58, 1C50, 1C48) and the guard-band hand-over
* The "clipper" 2E08 starts with a guard-band test (three vertices * vf23, CLIP, FCAND). If the triangle passes, the translated code just
  returns (JR vi15) to 2908 or 2978 (vi15 = 0x521 / 0x52F). The native code now does that part itself and leaves with the same escape pc,
  so 2908/2978 (own keys) are hand-written too (same loop body, entered from the registers; pre-check `shape_resume`). Only a triangle that
  fails the guard-band test (real clipper) goes to the translated program from the unchanged registers (counter "clipper fallbacks").
* 1C78/1C58/1C50 do the stub (XTOP, LQI vf2, vi14) on a register copy and run the same core; 1C48 = loader + escape to 1C58.
* Shape fallback: the old +8 slack in the output-overlap test rejected 62/63-vertex chunks on the second buffer (TOP=435: output ends at 870 =
  the scratch qword). Now exact (total+1). Counters split the reasons (strip count / table / overlap / state).
* Test: `build.sh N seed bench` runs random chunks through the whole chain (27A8 or a stub, then the escapes 2908/2978/1C58) and compares each
  step; 1/6 of the resume steps are fuzzed (denormals, vi7, vi9, vi8, ...). 1,000,000 chunks, seed 11 (seed 1 degenerates, rs becomes 0): 0 mismatches.
* PS2_VU_NATIVE_ONLY=27A8,2978 limits the set.
