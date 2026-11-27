# Study: what keeps the menus below 30 fps (2026-11-27, from test 50 and the source)

Study only. Nothing was built or run; no existing file was changed. Numbers come from the test 50 log
(`scratchpad/t50/log.txt`), from the source, and from compile-only checks (`arm-vita-eabi-g++ -S`,
files in `scratchpad/study/`). Where I guess, I say so.

## 0. The one thing to know first: what "fps" means here

- The fps in the log is **emulated vblanks per real second**, not new pictures. Presents are posted once per
  emulated vblank (`gs.cpp:1479 post_present`, called from `window.cpp:678`).
- Guest time moves only by the budget counter (1 per instruction, 300 per syscall: `kernel.cpp:481`).
  A vblank is 4.92 M budget units (`system.cpp:104 frame_cycles`). When the game finishes early the thread
  idles and time jumps (`system.cpp:165 idle`), so a fast machine is idle and a slow one just runs
  the game in slow motion. 8.7 fps in the menu window means the game runs at 14.5% speed.
- The game's main loop (`func_001016E8`, `src/startup/unit_00101400`) ends each turn with
  `func_00107878`, which calls `func_004A22C0(-D_006186E4)`: wait until the vblank counter has moved by
  `D_006186E4` ("flip cycle", address 0x006186E4, initial value 1 in core.elf, so **menus run at 60 Hz**).
  The wait sleeps through `func_005ADBC0` (a syscall), so it does not spin.
- Per-turn cost in the no-movie menu window (window at log line 308, 262 vblanks in 30 s = 115 ms per turn):
  game code 57% (66 ms), IOP 15% (17 ms), SPU2 2%, waits on a GS download 15% (17 ms), waits on the render
  thread to present 8%, waits on the VU ring 4%.
  To show 30 new pictures per second at full speed the whole turn must cost 33 ms (flip cycle 2) or 16.7 ms
  (flip cycle 1). So **we need about 3.5x less per turn even with flip cycle 2**. No single item below gets
  there; section 6 adds them up.

## 1. Per-instruction and per-block overhead in the generated code

Measured on `unit_011D.cpp` (the inflate unit), compiled with the build's flags
(`scratchpad/study/base.s`; the lead's `u011D_plain.s` is the same code):

| item | number | where |
|---|---|---|
| guest instructions in the unit (sum of `c.budget -= n`) | 3876 | unit_011D.cpp |
| host instructions in the unit | 32,956 (**8.5 per guest instruction**) | base.s |
| loads/stores of guest registers (`[r4, #n]`, ldrd/strd) | about 8,000 (24% of all) | base.s |
| budget updates: ldr + sub + str on `c.budget` (`[r4,#552]`) | 718 sites, 3 instructions each = 2,150 (6.5%), one per basic block (5.4 guest instr/block) | codegen.cpp:263 |
| RAM check: `cmp #32M; bcs; movw; movt; add` before each ld/st | 815 sites with movw/movt of `g_ram`, about 4,000 instructions (12%) | memory.hpp:48 `fast()` |
| scratchpad/MMIO slow path | `lsrs #14` + compare, then `slow_*` call (cold) | memory.hpp |
| memory accesses **not inlined** (a `bl st64` etc.) | **664 call sites against 770 inlined** (46% are calls) | base.s |
| call into another function | `unitXXXX(c, entry, depth+1)` then `if (c.pc != ret) return`; entry via a `switch` jump table (about 460 cases in this unit); a prologue saving r4-r11 for a unit that is a 16 KB function | codegen.cpp:301 |
| indirect call (jalr, vtables) | `call()` -> `dispatch()` with a **software divide** (`__aeabi_uidiv`, A9 has no hardware divide) | dispatch.cpp:121, below |
| backward branch | `if (c.budget < 0 && preempt(c))` (cheap, rare) | codegen.cpp:277 |
| syscall | 300 budget units charged, plus `handle_syscall` (switch, `ld32` of the custom table, `has_code`) | kernel.cpp:479 |

### 1.1 Finding A: GCC stops inlining `ld*/st*` inside the big unit functions

In `base.s` the 64-bit store `st64` is a call at 305 sites and inlined at 58 (`slow_st64` appears 58 times);
`st32` 135 calls vs 218 inlined; `ld64` 102 vs 275; `ld32` 85 vs 208; plus 66 calls of `sdl/sdr/ldr` and 20 `st128`.
Reason (my reading): the unit is one huge function and GCC's growth limit for inlining into it
(`large-function-growth`) runs out partway through. Each out-of-line access costs a `bl`, the callee's
`cmp/bcs/movw/movt/add/ldr`, a `bx lr`, and the caller must keep its live values in callee-saved registers
or spill them (an `ldrd r2,[r4,#256]` before every `bl st64` is visible in the listing).

Test (compile-only, copy of memory.hpp with `always_inline` on ld/st, `scratchpad/study/inc2`):

| variant | host instructions | calls to ld/st functions | compile time |
|---|---|---|---|
| as built | 32,956 | 664 | 70 s |
| `always_inline` | 48,683 (**+48%**) | 0 | 100 s |
| `always_inline` + `cold,noinline` on `slow_*` | 48,545 (no better) | 0 | about 100 s |

So plain `always_inline` removes the calls but makes the code 48% bigger (each inlined slow path sets up
arguments). Code that is 89 MB in total with a 32 KB L1 instruction cache, so size matters. Do not do
plain `always_inline` without the cold-slow-path variant. Expected gain: **3-6% of game-code time**
(guess: about 3 instructions and one call/return pair saved on 46% of 2.5 accesses per guest instruction).
Risk low (same semantics). Effort: small, one header (`engine/runtime/include/ps2/memory.hpp`), but a full
rebuild of 337 units (about 2 hours per the notes).

### 1.2 Finding B: `dispatch()` divides

`dispatch.cpp:104 unit_for`: `(pc - g_origin) / g_unit_size` where `g_unit_size` is a run-time variable
(always 16384, `table.cpp` line 6). Compiling dispatch.cpp for ARM gives `bl __aeabi_uidiv` in `dispatch`
(dispatch.s line 2456) and `has_code` (1819). That is about 20-40 cycles per indirect call. Indirect calls are
virtual calls and function pointers (the script VM and UI tree do many). My guess is under 1-2% of the
total. Fix: store `g_unit_shift = 14` and shift, or make it `constexpr`. Gain 0.5-1.5%, risk none, effort
5 minutes, files: `engine/runtime/src/dispatch.cpp` (this one needs no unit rebuild, runtime only).
Also `instance_for` / `module_unit` are linear searches but only run for modules (not the menu hot path).

### 1.3 What is already fine

- Budget counting is once per block, not per instruction; preempt only on backward branches.
- Returns are `c.pc = t; return;` and cost a compare in the caller, no dispatch.
- Direct jumps between units are `musttail` calls.
- Register access in `c.r[]` memory: the lead is testing `__restrict`; this study cannot add to that.

### 1.4 Bigger structural idea: guest RAM base in a register (not tried)

Each memory access spends `movw/movt/add` (3 of 6 instructions) forming `g_ram + a`. If the units were
compiled with `-ffixed-r10` and `register uint8_t *ram asm("r10")`, the fast path would be `cmp; bcs; ldr
r, [r10, a]` (3 instructions). That is up to 12% of the host instructions in the units. Risks: r10 must be
set before the first unit runs and survive native calls (it is callee-saved in the AAPCS, so it does),
needs one rebuild and a differential run. Gain guess 6-10% of game-code time; effort medium. Not
verified; compile-only check would show the instruction count.

## 2. Scheduling and pacing choices

What was read: `system.cpp` (refill, preempt, idle, run), `iop/kernel.cpp:613 run`, `iop/spu2.cpp`, `window.cpp`.

1. **Slice length.** `kMaxSlice = 20000` (`system.cpp:49`), so `preempt` runs at least every 20,000 guest
   cycles = 246 times per vblank (14,750 per emulated second). Each preempt does `run_due_events`
   (`sync_iop` + `sif::pump` + a `min_element` over the event vector of `std::function`s) and `refill`.
   My estimate is 1-3 us each, so 0.25-0.75 ms per turn, **under 1%**. Raising the slice to 100,000 would cut
   it but delays IOP and DMA events by up to 340 us of emulated time; not worth the risk for under 1%.
2. **IOP is run lazily in slices of up to 512 IOP cycles** (`iop/kernel.cpp:37 kSlice`), caught up each preempt.
   It is a plain interpreter (`iop/cpu.cpp` switch per instruction). Idle IOP time is skipped
   (`kernel.cpp:652`), but a thread that polls or spins costs full price. Test 50: IOP 10-16% of the
   emulation thread. Hot IOP spans: 0x1000 (4.4%, the HLE stub area, so calls into our emulated IOP libraries),
   0xC9100 / 0xC8F00 (LIBPDI, 5.9% together), 0x4C800 (SIO2D pad polling 1.3%). The IOP cost is
   proportional to **emulated time**: at flip cycle 2 a turn lasts two vblanks and the IOP bill per turn doubles.
   This is the reason flip cycle 2 alone does not give 2x.
   - Ideas (none verified, IOP binaries are not on this machine): (a) not starting the network/USB modules
     (22 modules loaded; notes, KNOWLEDGE.md section 9); (b) find what loops in LIBPDI 0xC8F00-0xC9100 and make
     the HLE stub for the call that wakes it cheaper or park it; (c) count IOP instructions per vblank (add a
     counter, one log line) before deciding. Gain: up to 10% of wall time if the IOP can be cut to a third.
     Risk medium (the game may wait for those modules). Effort: (c) small, (a)/(b) medium.
3. **SPU2 mixing is on the EE thread**: a tick every 32 samples = 24,576 IOP cycles = 0.67 ms of emulated time
   (`spu2.cpp:24-25`), 25 ticks per vblank, scalar mixing up to 48 voices. Test 50: 1-4%. Moving it to
   another thread is possible but needs care with the SPU2 RAM writes from the IOP. Gain 1-4%, risk medium,
   not a priority. Cheaper: skip the mixing arithmetic for ticks with no key-on voice (check `active` first).
4. **Waits on other threads (the real pacing problem in menus)**:
   - `post_present` blocks when more than 2 presents are unfinished (`gs.cpp:1480`): 8-12% in menu windows
     (30-40% in the car-viewer windows).
   - **GS downloads: 15% in the no-movie menu window.** The EE reads GS memory (`CPU writes that read a target
     back`: 459 downloads, 1.6 Mpx, 6,656 ms of render-thread time per 30 s, 14.5 ms each; plus 71 texture
     downloads of one 512x512 PSMT8 mid-page texture, 7,912 ms). A read-back of an SGX framebuffer waits for all
     queued GPU work, then the EE thread waits for that. This is the biggest single wait. See idea G1 below.
   - VU ring waits (64-97%) are the car-viewer windows and belong to the VU1 work the lead is doing.
5. **vitaGL vsync is on.** `vgl.c:126 vsync_interval = 1`; the swap path calls `sceDisplayWaitVblankStartMulti`
   (`gxm.c:279`, `scene_end` at `gxm.c:596` in system mode). Nothing in `engine/host/window.cpp` calls
   `vglWaitVblank(GL_FALSE)`. At 60 Hz this is invisible while we are below 20 fps; once frames approach
   16.7 ms the render thread's swap rounds up to the next hardware vblank (30 / 20 / 15 fps steps), which
   is what a **stable** 30 fps needs to avoid. Call `vglWaitVblank(GL_FALSE)` (tears) or only swap when the
   game flipped. File: `engine/host/window.cpp` near line 127 (`vglInitExtended`). Gain: 0 now, protects the
   last steps. Risk: tearing. Effort: one line.
6. `pace()` (`window.cpp:339`): with an audio device it waits while more than 80 ms of sound is queued.
   Below real time the queue is empty, so no wait (log: pacing 0%). When the game becomes fast enough this
   will pace to 60 emulated vblanks per second, correct behaviour.

## 3. Does the menu logic run per vblank at 60 Hz or 30 Hz?

**60 Hz (flip cycle 1), but the game has a native 30 Hz mode.**

- Main loop: `func_001016E8` (0x1016E8; `src/startup/unit_00101400/func_001016E8.cpp`):
  `do { func_004A0690 (lock); func_001077F8 (swap buffer pair); ...; func_00107878(...) } while`.
- `func_00107878` (0x107878): GS/display-list close (`func_004AA4A0`, `func_004A1C98`), wait for VIF1/GIF idle
  (`func_004A20C8`, spin loops on VIF1_STAT/GIF_STAT with a 0x1000000 timeout), then **the frame pacing**:
  `D_006186DC != 0 ? func_004A22C0(-1) : func_004A22C0(-D_006186E4)`, then kicks the display list
  (`func_004A11F8` -> `func_004ABA50` DMA kick).
- `func_004A22C0` (0x4A22C0): `while (now - last < target) func_004A21F0();` where `func_004A21F0`
  sleeps on a semaphore-like counter (`func_005ADBC0` = SleepThread) that the vblank handler increments.
- `D_006186E4` is the "flip cycle": getter `PlayStation3::RenderLoopGetFlipCycle` (0x107AC8), setter
  `func_00107AB8` (0x107AB8). Callers: `func_001C8990` (0x1C8990) sets 2 (a media scene), its destructor
  `func_001C8778` sets 1, the race sets it in `func_003D8A60`, `func_003DA150` (1) and
  `RacePS2Base::virtual_141` (a1: the race's own 30/60 choice). Initial value 1 in `core.elf`.
- So the game already supports 2 vblanks per turn and sets it itself in some scenes. Menus use 1.

What flip cycle 2 would do in the menus:
- Game speed (guest time per real second) improves by up to 2x because each turn spans 2 vblanks
  of emulated time at the same host cost per turn. The vblank counter in the log (what we call fps)
  would double, **but the number of new pictures per real second stays the number of turns per second**,
  and IOP + SPU2 + vblank work per turn doubles. So it is "menus run at full game speed with fewer
  turns", not "twice the pictures". With 115 ms per turn, 17.4 vblanks/s = 29% speed instead of 14.5%.
- Animations in menus that count turns would look at double speed per turn but the same per real second,
  so they must look right (the game's 30 Hz scenes are designed for it). Unknown: any menu script that
  assumes 60 turns per second for timers (pad repeat, timeouts); needs one hardware look.
- How: a hook or patch that changes the argument of `func_00107AB8` to 2 when its caller is not race code, or
  the existing per-vblank patches (`apply_patches(false)` at `system.cpp:233` writes 4 bytes every vblank; set
  `0x006186E4 = 2`, but then also during races, where the game sets its own value: gate it on
  "not in race", e.g. only until `func_003D8A60` runs). Files: `engine/runtime/src/system.cpp` (patch), or a
  native in `engine/runtime/src/natives.cpp` + `natives.txt` at 0x107AB8.
- Risk medium (menu timing, race physics if applied there; never apply in the race). Gain: game speed 2x
  for free, but see the table in section 6: it is a prerequisite for a 30 fps target, not a speed-up.

Skipping frames safely: `PS2_FRAMESKIP` (gs.cpp, "off" since test 37 broke race colours) drops *drawing* of
frames. In the menus the render thread is idle 54% of the time (window 308), so GS drawing is not what
limits the EE thread; frame skipping would not help there. Skipping the guest's turn is not possible
without changing the game (the loop is its own state machine).

## 4. What runs in the menus every turn, and what is heavy

Sampled PCs are call and return points (the profiler only records those), so the time shows at a call site that
leads into a native, a syscall, a DMA kick or a wait. Mapping with `build/functions.csv`
(`scratchpad/study/fn.py`):

| PC (share in the no-movie menu window / movie windows) | function (start, size from functions.csv; name) | what it is |
|---|---|---|
| 0x574A18 6.1% / 1.8%, 0x573738 3.5%, 0x573470 2.3%, 0x5733E8 2.3%, 0x574188 0.9%, 0x57667C, 0x576490 | **inflate**: `func_00573898` (0x573898, 4680 bytes, zlib inflate main with window flush), `func_00573360` (0x573360, 1336 bytes, `inflate_codes`), and stream lock `func_00576418` / `func_00576640` | **14-18% of all samples in the no-movie menu window = about 30% of game code.** The native `inflate_codes` (natives.cpp:992, loop head 0x5733E8) is exact (registers, budget, every store) and does one literal or match per round; the flush (0x573360 end, call at 0x574A18) and refill rounds stay translated |
| 0x563F78 / 0x5634B0 / 0x563890 (movie windows 9-11%, 10%, 5%) | `func_00563F30` (0x563F30 slice loop, call of the native slice decoder), `func_00563420` picture loop, `func_00563868` start-code scan | libstream MPEG-2 decode, with IPU 16-26% on top |
| 0x491FC0 2.8% (+0x492AF0 1.1%) | `func_00491F98` -> `func_004AA168`; `func_004924B8` | waits and kicks on DMA/VIF/GIF: our DMAC/VIF/GIF processing runs inside the guest's `sync`/store here |
| 0x4AB548, 0x4AB6D8 (3-9% in render-bound windows), 0x4ABA80 1% | `func_004AB350` (0x4AB350, 1504 bytes, GS register writer with dirty bits) and `func_004ABA50` (DMA kick) | draw-list building and kick; per frame, called thousands of times |
| 0x3E6184/0x3E61D4 (`GT4Course::RunwayData::checkHit`), 0x34E9C8, 0x3606A8, 0x3957A8 | race physics | this window shows a live track (preview); not menu code |
| 0x4494DC 1.1% | `func_00449440` (0x449440, 208 bytes: bit-unpack loop calling `func_00449510` per entry: a SPEC_DATABASE row decoder) | table row reads, per car list entry |
| 0x327198 1.2-2.3% | `MSymbolMap::getSymbolName` (0x327178) | already native (loop head 0x3271D0, 1001 walks per 30 s) but the natives are still "exact" so they cost 25 instructions per round |
| 0x5AE068 3% (movie windows), 0x5ADB98 | syscall stubs (16 bytes) | lock/unlock pairs in libstream (`func_00576418`, `func_00576640`: DI/EI, GetThreadId, ChangeThreadPriority = 4-5 syscalls per lock) |
| 0x455790, 0x4559A0 | `ModelSet2::render` (0x455708, 4264 bytes) | draw |
| 0x4A8EE4, 0x4A79xx, 0x49A0E0 | pgl draw-list helpers | draw |

Ranked candidates for hand-written natives with a differential check (the existing `shadow_loop`
harness, `PS2_NATIVE_SHADOW`, natives.cpp:941):

1. **Whole-block fast inflate** replacing the exact round-by-round native at 0x5733E8. Why: 30% of game code in
   the no-movie window; the existing native pays for exact registers, budget and stores per symbol. A fast
   one would decode a whole block (or until the input or output window runs out) with a table-driven loop
   and `memcpy`/word copies for matches, charging the budget by a formula, and leave the registers as the
   function's return would. The differential check can compare only the output bytes, the stream
   struct fields (value, bits, in, pos, out) and a budget within a few percent, as `shadow_slice` does.
   Expected: the 14-18% of samples drops to 3-5%, so **10-14% of wall time**. Risk low-medium (the shadow
   run exists). Effort medium-large (one to two days). Files: `engine/runtime/src/natives.cpp` (inflate_codes),
   `natives.txt`. Even better, if the callers give whole buffers (the buffer-to-buffer use at 0x574B18
   needs no refill or flush), a whole-function native at 0x573898 using the same code; check how often the
   stream is windowed.
2. **MPEG movie frame** (movie menus only): full-picture native for 0x563420 so the slice loop, header scan
   and IPU bookkeeping are one native (the PORT_NOTES plan). The bigger lever is not decoding all of it:
   see section 5, M1.
3. **Locks in libstream** (`func_00576418` 0x576418, `func_00576640` 0x576640): they do 4-5 syscalls per call
   for a lock that is never contended in our single-core guest. A native could do the same state changes
   without five syscalls (each 300 budget plus about 100-300 host cycles). Gain 1-3%, risk low-medium
   (must keep thread-wake semantics when contended: decline then).
4. `func_00449440` (0x449440) row decode: 1.1%. Small; the native would be a straight loop plus the callee
   at 0x449510. Gain about 0.5-1%. Low priority.
5. getSymbolName: make a non-exact fast native (walk the tree in host C++ without per-round exactness): 1-2%.
6. memset/memcpy/strlen: none showed up as hot PCs in the menu windows (checked the top 16 PCs of each window), so no gain claimed.

## 5. Other big-win ideas

- **M1: movie background, partial decode.** Movie windows spend about 45% of the emulation thread on the movie
  (game code at 0x563xxx ~25-30%, IPU 16-26%). The B-skip experiment (`PS2_MOVIE_SKIP_B=force`,
  natives.cpp:822) is known broken: "stays one flat grey" (comment at line 826). The cause is not found. An
  alternative with the same effect: decode only every second *group* (skip a whole picture plus its dependants
  and show the previous picture). It needs the same fix as B-skip (the buffer pointers at 0x654D74/78/7C
  after a skipped picture) before it can work. Gain: 15-25% of wall time in the movie windows. Risk
  medium (visual glitches; the owner may accept a lower movie frame rate in menus, a decision for them). Effort
  medium (needs a PC run to debug, the notes say the PC has no disc image now).
- **G1: avoid read-backs when the EE writes into a GS area the GPU holds.** 459 CPU writes per 30 s each cost
  14.5 ms, and the EE waits (15% of wall time in the no-movie window; the render thread GPU wait 14.5 s).
  The log shows the writes are small paletted images (24x12 psm 14, 160x24 psm 13) landing in a 5-page-wide
  target. The existing path "small CPU writes sent to GL as their pixels" handles 239; extending its size
  limit or its conditions would cut downloads. Gain up to 15%, plus smoother frames. Risk medium (rendering
  correctness, compare on the PC replay). Effort medium. Files: `engine/runtime/src/gs/hw/*` (the
  "CPU writes kept as fresh blocks" logic; this was not read in this study).
- **I1: IOP (10-16%)**: see section 2.2.
- **F1: flip cycle 2 in menus**: section 3.
- **V1: vsync off / swap only on flip**: section 2.5.

## 6. Adding it up (honest)

Per turn in the no-movie menu window, 115 ms now:

| item | saves (ms per turn, guess) | confidence |
|---|---|---|
| fast inflate native | 10-14 | medium |
| ld/st inlining without code growth | 2-4 | medium (compile check pending) |
| RAM base in a register | 4-6 | low (not measured) |
| dispatch divide | 0.5-1.5 | medium |
| GS read-back avoidance | 10-17 | medium |
| IOP trimmed to a third | 8-11 | low |
| libstream locks | 1-3 | low |
| **total** | **about 35-55 ms** | |

That is about 60-80 ms per turn left: **9-16 turns per second at best, about 12-14 on average**. Flip cycle 2
would make that about 50% of real speed, not 100%. A stable 30 fps in menus is not reachable with these items
alone. It needs the whole menu to cost about 33 ms per turn, which needs something larger: the VU1 and render
work the lead is doing for the viewer scenes, and for movie menus dropping the movie decode (M1) or running a
cheaper background. I did not find a hidden single cause (like a spin loop) that would give 2x by itself:
the guest idles properly (SleepThread), the IOP skips idle time, and the slice and preempt costs are under 1%.

## 7. Ranked plan

1. **GS read-back reduction (G1)**, no-movie menus: up to 15%, medium effort, medium risk.
2. **Fast inflate native**: 10-14%, medium-large effort, low-medium risk. Differential harness exists.
3. **Count IOP work, then trim it** (22 modules, LIBPDI polling): 5-10%, small effort to measure.
4. **ld/st header change** (`always_inline` fast path + cold slow path): 3-6%, needs a rebuild; do it in the same rebuild as other generated-code changes.
5. **dispatch.cpp shift instead of divide**: 0.5-1.5%, 5 minutes, runtime-only.
6. **vitaGL vsync off** (one line) so a 30 fps result is not rounded to 20: protective only.
7. **Flip cycle 2 in menus** (patch/native on 0x107AB8, not in races): game speed 2x; gate on a hardware look.
8. **Movie partial decode (M1)** for movie menus after the B-skip bug is understood: 15-25% in those windows.
9. RAM base in a register: biggest generic gain in the generated code, but also the most invasive.

## 8. Update: compile check of the cold-slow-path variant

Done: `always_inline` plus `cold,noinline` on the slow paths gives 48,545 host instructions (against 48,683
without cold, 32,956 as built), 0 ld/st calls, 1,514 slow-path calls. Marking the slow path cold did not
shrink the code, so the growth is the inline fast path itself (and the slow-call set-up), not GCC layout.
Conclusion: the inline fix trades 664 calls for +15,700 instructions of code size. Whether that wins depends on
instruction-cache behaviour, which cannot be judged without hardware. Treat Finding A as **unproven (0 to
6%)**; a better test is `-finline-limit` / `--param large-function-growth` on a few hot units only, or making
the fast path smaller (the RAM base in a register, section 1.4, shrinks it by about a third). Lower its
rank in the plan below item 5.
