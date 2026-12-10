# Reading the Vita log

`python3 tools/analyze_log.py log.txt [crash.txt]` (stdlib only) prints < 80 lines from `ux0:data/gt4vita/log.txt`
and the optional crash file. Sections that have no lines in the log are skipped. Line formats come from the
`fprintf(stderr, ...)` calls in `engine/` (window.cpp, render.cpp, model.cpp, hw.cpp, system.cpp, stability.cpp).
There is no `[timer]` tag in the engine: fps comes from `[speed] frame N: ... X fps CPU .. GPU .. RAM .. free ..` (every 5 s).

| Section | Meaning | Good |
|---|---|---|
| `[fps]`, `segN` | Per-5 s samples, split into segments where fps jumps 2x (menus / showroom / race show up as separate segments; scene names are not in the log). | Race > 15 fps; GPU% not pinned at ~100 with low fps means CPU/sync bound. Free MB stable. |
| `[render-debug]` | Native draw batches tried/succeeded, oracle compare (rebuilt batch vs original packet), why fallbacks happened. | ok% high, `differ` 0. |
| `[render-shadow]` | 27A8 shadow-compare of native vs real vertices: exact / off-by-1 / off<16 / big per axis, ST/colour mismatches. | `big` 0, `bad` 0, nearly all exact. |
| `[gpuxf]` | GPU-transform model cache: hit%, MISMATCH (cache vs direct, cache vs real), SWITCHED OFF. | hit% > 90, MISMATCH 0, not switched off. |
| `[gsdbg]` | Self-checks: DIFFERED / STALE / MISMATCH counts must be 0. IMG_MERGE = pieces per feed; GPU_FENCE = download waits ended at a scene (vs glFinish fallbacks); GPU_EPOCH_WAIT = waits avoided. | All checks 0; few fence fallbacks; many waits avoided. |
| `[speed2/3]` | Last line of each kind: disc cache hits, ring waits, draw-stat skips. | Disc cache hits >> loads; few ring sleeps. |
| `[vu]` | Top 8 VU1 entries by own time (summed over windows) with calls and us/call. Timing is per MSCAL entry; where the entry is a hand-written program the `PS2_VU_NATIVE_OFF=<key>` is shown (only 10A8 is known). "interp" = interpreted, slow. VU1 thread: run vs `waits on X` ms. | Few interpreted entries; native `differed` 0; no `[vu-native]/[vu-memo]/[vu-check]/[jit]` mismatch lines (shown as `!!`). |
| `[draw]` | Last report of: GPU busy time per window, pixels shaded per shader bits, CPU draws, GL cache. | CPU draws small; pixels dominated by few programs. |
| `[shader]` | Programs built, compile seconds, FAILED count, and `PS2_SHADER_WARM=` candidates (programs that took > 1 s), pasted ready to use in the options file. | 0 failures; after warming, no new candidates. |
| `[WARN]` | Unknown `PS2_*` option (typo), shader compile/link failures, out of GXM targets, texture cache cap, framebuffer incomplete. | None. |
| `[WATCHDOG]` | Stall reports (nothing changed for N s) with EE/IOP pc and what each thread waits on. | None. |
| `[CRASH]` | pc/lr/sp/fault address/FSR, guest EE/IOP pc, last 6 log lines. Fault addr near 0 = null deref. Symbolize host pc/lr with `arm-vita-eabi-addr2line -e eboot.elf`. | No crash; `[end]` shows the log tail instead. |
