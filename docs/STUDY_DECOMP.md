# Study: the GT4 decompilation as a base for the Vita port (2026-11-28)

Read-only study. Nothing under `upstream/` was changed, no game was run (PC or qemu), nothing pushed.
No game data or extracted assets are quoted; the only data file read was the owner's own `core.elf`
(disassembled with the MIPS binutils in `~/tools/mipsbin`, kept in the scratchpad, never in the repo).
Helper scripts and raw tables: `/tmp/claude-1000/-home-paul/a3579e3b-bc54-4cef-9391-b61602d1136a/scratchpad/study2/`.

## 0. Summary

1. Pointers: ARM32 and the PS2 both have 4-byte pointers, so struct layouts survive. The retail image is
   0x100000-0x8A215C (code to 0x617A14, .data to 0x6D5E00, .bss to 0x8A215C); the heap is the rest of 32 MB
   (about 23 MiB, up to a 32 KB main stack at 0x1FF8000). 40,255 of 194,783 `.data` words point into the image
   (36,702 code, 2,737 data, 816 bss); 25,470 of them are function pointers already written as symbols.
2. Two real schemes: (A) host pointers (link-time symbolisation, as the earlier agent proposed) or (B) "biased
   pointers": guest address = host address - constant, done by a compiler pass. I now recommend B for the first
   year of work (section 1.5): it keeps the whole existing runtime, the data, the heap, the files and the DMA
   tags unchanged, and lets decomp-compiled ARM functions replace translated ones one at a time. A is the
   all-or-nothing path and needs ~1,950 functions that have no C at all (583 KB, 11% of code bytes).
3. The earlier "no raw addresses in the sources" claim is wrong: 140 files hold 980 literal pointer casts
   to ~679 distinct PS2 addresses (`(void **)0x6187A8`), 52 files hold literal scratchpad addresses.
4. New build blockers not in PORT_NOTES: `long` is 64-bit in ee-gcc and 32-bit on ARM (1,182 files use bare
   `long`, and `unsigned long` bitfields/`>> 32` code depends on it); the Vita GCC defaults to short enums
   (`__ARM_SIZEOF_MINIMAL_ENUM 1`; 414 files use enums). `build_vita2.py` passes neither fix.
5. Of the 25,018 "undefined" `D_` symbols, 22,439 are defined by the decomp's own `data/` tree (34,149 C files)
   that the ARM census never compiled. The real gaps are 2,579 interior addresses, ~1,950 functions with no C,
   175 asm functions and 1,604 `_Z..func_XXXX` C++-mangled references to C functions.
6. Hot game code: menus: libstream inflate (0x573898/0x573360), text drawing (0x491FC0/0x492748), kick/handler
   code (0x4ABA50, 0x4AB548, 0x4AB668), libstream locks (syscall stubs 0x5ADB30...), script-engine lookups
   (0x327178, 0x5F1CA0). Race: `RunwayData::checkHit` 0x3E5FD8, engine curves, course lookups. In the race the
   EE thread is idle 70-98% of the time, so natives for these do not move race fps until the render/VU1 path moves.
7. Renderer boundary: one per-frame display list (kick 0x4ABA50), built by a "pgl" facade of ~311 entry points
   in 0x494578-0x4C4000 that outside code calls (race 1,422 call sites, camera/model 425, UI 209).
8. Hybrid is feasible and measurable with the existing shadow harness; first candidates are in section 7.
9. Not verified: the Vita's real address map for this app, any ARM -O2 speed, GCC plugin effort, the
   ambiguous ~1,000 pointer words, VU1 microcode behaviour.
10. Recommended next steps: section 10.

## 0.1 Method and trust

- Disassembly of the owner's `core.elf` (segments: LOAD 0x100000 size 0x517A14, LOAD 0x617A80 size 0xBE37C),
  `objdump -m mips:5900`, 1.33 M lines. Function starts: 28,778 of ~30.8 k (from `functions.csv`, `symbol_addrs.txt`
  and `func_XXXXXXXX` file names), so sizes below are "to the next known start" and can be too large by a few
  hidden functions.
- Profile logs: `t50/log.txt`, `t49/log.txt`, `vita_backup/test40..44/log.txt` in the scratchpad: 16 menu
  windows and 7 race windows of "game code by last guest PC", each only the top 16 PCs. The sampler records
  the PC of the last call/return the translated code passed, so time spent in our emulation after a `sync`,
  a syscall or a DMA kick is charged to that PC. The numbers rank places, they do not prove that the guest function's
  own instructions are slow. Builds differ (different natives), so shares are indicative.
- Counts of "files/hits" are over `src/` (30,211 files) plus `nonmatching/` (287 files) of the waimate fork,
  comments stripped where stated.

## 1. POINTERS

### 1.1 Layout facts (from the crt0 at 0x100008-0x10022C and the data scan)

- crt0 clears 0x6D5E00-0x8A215C, calls syscall 60 (SetupThread: gp 0x6DDDF0, stack 0x1FF8000, size 0x8000 as I read
  the registers) and 61 (SetupHeap(0x8A215C, -1)), so the heap runs from 0x8A215C to the stack: about 24.4 MB.
  `func_00575C78` re-derives the heap from `D_0065586C`/`D_00655870` and zero-fills it; the heap object is at
  `D_008744D0` (`func_005725A8`, a first-fit allocator; `malloc` is a 2-line wrapper). Tagged allocator wrappers:
  `func_00326750/798`. All sizes are `s32`, pointers are 32-bit ints: nothing assumes more than 32 bits.
- Retail code never needs 64-bit pointers. 5 words in `.data` point into the scratchpad (0x7000xxxx); ~396 distinct
  words look like 0x1000xxxx-0x12FFFFFF values but only the DMA channel table (`D_00629DC8`, channel register bases
  0x10008000/9000/A000/B000/B400/C000...) is a real hardware pointer table; the rest are integers.

### 1.2 Pointers by source

| Source | What is there | Count / evidence | Native consequence |
|---|---|---|---|
| Executable `.data` | function pointers (vtables, handler tables, script registration), string pointers, data pointers | 36,702 words -> code, 2,737 -> data, 816 -> bss. 26,457 are written as symbols in the decomp's `data/` C (25,470 functions, 736 strings), so a linker relocates them; ~428 raw `(void*)0x...` table words; ~1,213 confident pointers stored as plain integers; ~990 ambiguous; 696 certainly integers (earlier agent, `agent_ptr/REPORT.md`; I re-scanned the image and the 36,702+2,737+816 = 40,255 total matches its 40,257) | A: relink with symbols; B: no change (guest values stay) |
| Vtables | 490 `__vtable` symbols; ee-gcc entries are `{s16 delta, s16 index, u32 fn}` | 1,726 files hand-write `VEntry` dispatch, ~2,300 use `virtual` | solved for ARM at compile time by `native/gcc-ps2-layout` patches 0001/0002 (tested under qemu-arm): the compiler reads the game's own tables |
| Static code constants | `lui/addiu` of D_ addresses; jump tables (7,826 words, 7,463 jump-table entries regenerated by gcc from `switch`) | function-constant region | A: linker handles; B: D_ symbols as absolute guest addresses (below) |
| Disc files, self-relocating | header holds a base, loader adds `new_base - header.base` to each pointer field | ~23 sources contain relocators: RT03 blocks `func_00485D68`->`00485CD8/CA8` (magic 0x33305452), gpb1 blocks `func_0048F008`->`0048EFD8` (0x31627067), course data `func_003E7360`, `func_003E6D00`, `func_003BEB58`, animation `func_00499418` (offsets from file start + load base), model/texture block walkers `func_00458400/458008/45FD48/460488/459100`, `func_00474B08/479BB8/47EEC8/47FA40`, the ELF/ERX loader `func_00589128` (`RelocatorBase`) | works for any 32-bit base, both schemes. I did not enumerate every format; SpecDB/VOL tables look offset based (not checked) |
| Heap | allocator blocks, STL nodes (SGI STL, `map<String,...>` nodes with parent/left/right pointers), script objects (`hObject` ref-counted), UI widget tree, display lists | made at run time | values are whatever the allocator returns: automatically consistent in A (host heap) and B (guest heap) |
| Stack | frames; `Tag tags[16]` DMA chains built on the stack (`func_004A12B8`) | seen | B needs native code to run ON the guest stack (section 1.5) |
| DMA / VIF / GIF | DMA tags `{qwc, ADDR (31 bit), SPR bit}`; the game writes `address & 0x0FFFFFFF` (30 files) and sets bit 31 when `(addr & 0x70000000) == 0x70000000` (scratchpad), and reads memory through `(p & 0x0FFFFFFF) | 0x20000000` (uncached alias; 75 files, e.g. `func_0054FBB8`). VIF UNPACK/MSCAL data is inline; REF tags point to model vertex data in RAM. GIF tags and GS registers contain no host pointers (texture addresses are GS VRAM block numbers, VU1 data addresses are VU memory offsets) | DMA/VIF/GS-touching functions: 89 in the render unit, 137 in total (hwmap) | A: tags then hold host addresses, the DMAC must re-add the arena's top nibble and the `\|0x20000000` idiom must become an identity macro; B: tags stay guest addresses, but the uncached alias idiom still needs a macro (the biased pass cannot map 0x2xxxxxxx) |
| Scratchpad 0x70000000-0x70003FFF | game state block at 0x70002000: dirty bits +0x1D8, enabled mask +0x1E8, packet cursor +0x1F8 (a pointer into the display list), flags +0x2C0, per-channel records +0x60 | `spr_base()` in 112 files, literal 0x7000xxxx in 52 files, 183 functions touch it (178 in the render unit) | needs a fixed fake "guest address" for a 16 KB host array in both schemes; literals are mostly in `nonmatching/` m2c output |
| Literal PS2 addresses in C | `(void **)0x6187A8`, `M2C_FIELD((void*)0x70002000, ...)` | 140 files, 980 casts, 679 distinct addresses (top: 0x659FA8 x78, 0x659E20 x48, 0x6187A8 x34). 85 files are `nonmatching/`, 55 are `src/` | A: rewrite to `&D_x` with the data map (a tool, 2-3 days); B: works unchanged |

### 1.3 What a Vita can do with the address space (facts and gaps)

- Measured (test 44): `kuKernelMemReserve` at 0x00100000 (0x1F00000), 0x01000000 and 0x10000000 all return
  0x80024804 (meaning not looked up by me). The ELF text segment is at 0x81000000 (PORT_NOTES line 665; text 44.9 MB,
  bss 40.8 MB with `g_ram[32 MB]` in bss). So the app's own memory is in the 0x8xxxxxxx range; I could not verify
  heap/stack addresses (no log prints them). A one-line probe is step 1 of the plan.
- (c) "guest = host - K": that is exactly what link-time symbolisation produces if the whole PS2 image is one bss
  segment (host = guest + K, K known only after the loader relocates the segment, a relocated `movw/movt`
  constant, as `g_ram + a` is today). It costs nothing for pointers stored as symbols, but the 25 k+ hardware
  pointers and DMA masks still need translating. The 256 MB-nibble fact matters: user addresses 0x81-0x9F...
  keep `& 0x70000000 != 0x70000000` (no false scratchpad hit) and `& 0x0FFFFFFF` leaves a unique offset only if
  the arena stays inside one 256 MB window (a 32 MB array in the main module's bss does).
- A kernel plugin mapping VA 0x00100000 is not excluded by anything I read, but I have no evidence it can work
  and it would change the install story. Not recommended without a probe.

### 1.4 Option A: host pointers + link-time symbolisation (earlier agent's design, re-assessed)

- Needs: compile `data/` (34,149 files, 136 MB of C, 18,875 bss variables) for ARM and link them in PS2 address
  order with a linker script (the `ld -q` / two-base-diff method of `native/tools/pointer_map.py`); settle ~2,000
  words by hand; generate the PS2-address -> ARM-function table for pointers that remain integers; rewrite 980
  literal casts; macros for 30+75+110 files (DMA masks, uncached alias, hardware registers); fake register
  blocks; the DMAC/VIF/GIF/SIF emulation must accept host addresses.
- Blocker for running anything: every function must exist as ARM code: 1,950 have none (583,000 bytes, median
  64 B, largest 12 KB at 0x2556B0, 0x12D648, 0x4DF620, 0x4FB698, 0x4E35A8; including the render DMA builders
  `func_0049A150` and `func_004A9470`), plus 175 asm functions. They would have to come from our recompiler
  re-targeted to host pointers (hi/lo pairs need symbol info from the splat asm) or be written by hand.
- Estimate: 8-14 weeks to a first menu, high risk because nothing runs until all pieces exist. Gain: no
  emulation of EE code, no `ld/st` range checks.

### 1.5 Option B: biased pointers (recommended)

Idea: keep guest memory exactly as now (`g_ram`, guest addresses 0-32 MB, hardware emulation untouched). Compile
decomp functions so that every pointer VALUE is a guest address and every dereference adds `K = (uintptr_t)g_ram`:
`*(T*)p` becomes `*(T*)(p + K)`; `&obj` of a guest object is `host - K`. All arithmetic is modulo 2^32, so this is
a constant offset and stays consistent for pointer differences, comparisons, `(int)p & 0x0FFFFFFF`, and raw
`(void*)0x6187A8` literals (these become correct without any rewrite).

- Needed pieces (design, none built):
  1. A GCC GIMPLE plugin or patch (we already carry patched cc1plus for vptr layout, `native/gcc-ps2-layout`):
     MEM_REF/TARGET_MEM_REF with a pointer SSA base: add K; address-of a guest object -> constant guest
     address; address-of a native stack local -> host - K; builtin memcpy/memset/strlen etc. args un-biased.
  2. All `D_xxxxxxxx` extern data = guest objects at absolute addresses: an `ld` script of 25 k assignments
     (`D_x = 0x659FA8;`) and the plugin treats `D_*` decls as guest (no `data/` compile needed at all).
  3. Function pointers: `&func_x` as a value = PS2 address; an indirect call goes through
     `ps2::dispatch`-like thunk (native table else translated code). Same mechanism the natives already use.
  4. Run native code ON the guest stack: the trampoline sets `sp = g_ram + guest_sp` so address-taken locals have
     valid guest addresses (needed for stack-built DMA tags such as `func_004A12B8`).
  5. Macros for the uncached alias (75 files), scratchpad (assign 0x70002000 a fake guest window, e.g. the top 16 KB
     of the arena; 164 files), hardware registers (110 files): same work as A, smaller.
- Cost at run time: one extra `add` per pointer dereference (ARM has no reg+reg+imm form), my estimate +5-15% on
  pointer-heavy code (not measured). The generated MIPS->C++ code today pays 8.5 host instructions per guest
  instruction (STUDY_MENUS 1) and 3 instructions of base add per access.
- Why it fits: the 1,950 + 175 missing functions stay translated and keep working through the existing mixed-mode
  dispatch (`natives.cpp` already does this for ~20 loop heads); the shadow harness (`PS2_NATIVE_SHADOW`) proves
  each function against the translated one; nothing needs a Vita build until a function is ready.
- Estimate: plugin 3-6 weeks (high variance; I have not written a GCC plugin here), ABI fixes 1-2 weeks
  (section 6), first 10 natives 1-2 weeks. Risk: plugin bugs on rare patterns (unions, bitfields over pointers,
  `va_arg`, inline asm), and exactness of float code (section 7).
- Cheaper start without the plugin: a typed guest pointer `template<class T> struct GP{u32 a; T* operator->()...}`
  put by hand into copies of 3-10 sources, same struct layouts (the member is 4 bytes either way); ~0.5-1 day per
  function; proves the whole path before betting on the plugin.

### 1.6 Recommendation and first 3 steps

Recommend B (staged). Keep A as the end-state option only if later profiles show the bias add or the
translated leftovers matter; A can reuse everything done in B (ABI fixes, macros, shims).
1. Vita address probe (owner test, 1 h of work): log `&g_ram`, a malloc'd block, `sceKernelAllocMemBlock` base,
   a thread stack, the text base, so K and the 256 MB nibble are known; no behaviour change.
2. On the PC i386 engine build (pointers are 32-bit like ARM): hand-port `GT4Course__RunwayData__checkHit` and the
   inflate pair with `GP<T>`, register them in `natives.txt`, run the shadow harness. 2-3 days. Gate: shadow
   checks identical, then Vita timing.
3. Prototype the biased compile on a toy with the existing qemu-arm test (`native/gcc-ps2-layout/tests/run.sh`
   style): one GIMPLE pass, 5 test functions (struct walk, array index, builtin memcpy, vtable call, address-taken
   local). Gate: all tests pass under qemu-arm before touching GT4 sources.

## 2. HOT FUNCTIONS

Method: 16 menu windows (game code >= 15% of samples) and 7 race windows from the logs above; each function's value
is the mean over windows of the shares of PCs inside it (first-16 PCs only, so ~35-45% of each window is visible).
"Source": M = matching (`src/`), N = nonmatching (`nonmatching/`), - = none. "ARM" = compiled for ARM in the
full census (`full_arm/obj`, -O0). Hardware/VU0/syscall columns are my own disassembly counts.

| # | addr | name / what it does | where hot | source | touches | ARM-callable from `natives.cpp`? | win / safety |
|---|---|---|---|---|---|---|---|
| 1 | 0x573898 (4,664 B) | libstream inflate main (zlib `inflate`, window flush; RoFS page inflater) | menu 1-6%, race 4.5% | M | guest memory only | yes; uses a bare `long` (1) | high win (STUDY_MENUS 10-14% wall), safe (pure) |
| 2 | 0x573360 (1,336 B) | `inflate_codes` loop (head 0x5733E8 already a native) | menu 1-3%, race 5% | M | memory only | yes | as above |
| 3 | 0x563F30 / 0x563420 / 0x5637A8 / 0x563868 | libmpeg slice loop, picture loop, header/start-code scan | movie windows 10-30% | M | IPU registers, scratchpad, DMA to/from IPU | partly native already | win only in movie menus; medium risk (needs IPU emulation behind it) |
| 4 | 0x4ABA50 (176 B) | DMA kick of the per-frame display list; frame end | menu 5% (older tests), 1.6% (t50) | M | DMA channel regs via `D_00629DC8`, scratchpad | not useful alone: time is the emulated DMA | do NOT port; replace the kick layer as a whole (section 4) |
| 5 | 0x4AB548 (288 B) | VIF1 interrupt handler (stall/ending bookkeeping on VIF1_STAT/FBRST/CODE) | render-bound windows 3-9% | M | VIF1 regs, scratchpad, `ei` | no (interrupt context) | 0 win natively; its cost is emulated interrupts |
| 6 | 0x4AB668 (712 B) | GS interrupt handler (GS_CSR write, busy counter) | 0.5% | M | GS priv reg 0x12001000, `ExitHandler` | no | as above |
| 7 | 0x491FC0 (472 B) | UI text draw: walks a string, per glyph calls `func_0049CC48`/`func_00499948`/`func_004A6668` | menu 2-6%, race HUD 2% | M | float, calls the pgl facade | yes but calls translated callees | medium win (text is per-frame); needs mixed-mode calls |
| 8 | 0x492748 (1,888 B) | glyph quad builder (width/advance, shadow, 60 FP ops, 20 MMI ops) | menu 0.5% | M | MMI 128-bit | no (MMI needs C shim) | low |
| 9 | 0x54FBB8 (320 B), 0x550140 (72 B), 0x550188 (768 B) | libstream ring buffer put (lock, `memcpy` via uncached alias, unlock); lock bracket; SIF/DMA wait (reads 0x1000B400..) | menu 1-10% (older tests) | M | syscalls (WaitSema/SignalSema), DMA regs in 550188 | 54FBB8/550140 yes after the alias idiom is handled | low-medium |
| 10 | 0x54D888 (120 B) | spin `while (IPU_BP.fifo==0) hook()` | movie windows 1% | M | IPU reg 0x10002020 | no | emulation artefact |
| 11 | 0x327178 `MSymbolMap::getSymbolName` (448 B) | script engine: linear walk of `map<String,int>` by id (loop head already native) | menu 1-2% | M | memory only | yes | 1-2%, safe |
| 12 | 0x5F1CA0 (200 B) | `map<String,...>::find` (lower_bound + `func_005C2A50` string compare) | menu 0.3% | M | memory only | yes | small, safe |
| 13 | 0x329050 (184 B) + 0x576788/0x5767C0 | tagged allocator front end: lock, `func_00578CF0` (heap alloc), counters, unlock | script VM allocation path | M | locks (syscalls) | yes | medium; allocations are everywhere |
| 14 | 0x576418 (312 B) / 0x576640 (328 B) | libstream lock/unlock: DI/EI (`func_005B72A8`), ChangeThreadPriority, WaitSema; 4-5 syscalls each | menu 0.3-1.6% | M | syscalls 41/68..., `di/ei` | yes (decline when contended) | 1-3% |
| 15 | 0x5ADB30, 0x5AE060, 0x5ADCC0, 0x5ADCE0, 0x5ADB90 | syscall stubs `li v1,N; syscall; jr ra` (ChangeThreadPriority 41, WaitSema 68, ...) | menu ~3% | asm (listed in `asm_functions.txt`) | kernel | n/a | cost is the emulated syscall (300 budget units each) |
| 16 | 0x2F6EC8 `hFileIO::read` (280 B) | script file read, virtual 49 | 0.4% | none in `src/` by name; sample is inside it | calls file layer | no source found | low |
| 17 | 0x449440 (208 B) + 0x449510 | SPEC_DATABASE bit-unpacked row decoder (one entry per call of 0x449510) | menu/race 1.1% | M | memory only | yes | ~1%, safe |
| 18 | 0x1FD6E0 / 0x1FD860 (384 / 264 B) | UI image/photo face: loops 16x16 blocks calling `func_004A4DE0` (texture block upload by DMA) | menu 0.1-0.3% | M | pgl facade -> DMA | no | maybe the source of the 459 small CPU writes into GS memory per 30 s (unproven link) |
| 19 | 0x4A4DE0 (360 B) | texture/image block upload builder (writes a REF/DIRECT packet with GIF A+D + image) | menu 0.2% | N (m2c draft) | scratchpad 0x70002000 cursor | no | candidate for the native renderer, not for ARM |
| 20 | 0x455708 `ModelSet2::_render` (4,176 B) | per-model draw: transforms with VU0 macro code, builds VU1 packets | menu 0.1%, race 0.1% (sampled at call points only) | none in `src/`; 34 COP2 instructions | VU0 macro, scratchpad, DMA | no | key renderer function; not liftable without C |
| 21 | 0x49A080 (208 B) | render helper that calls `func_0049A150` (no source); touches the scratchpad once | 0.7-0.9% | M | scratchpad | partly | unknown purpose, low |
| 22 | 0x4A8CB8 (704 B) | pgl helper | 0.1% | N | FP, 1 DMA reg | no | low |
| 23 | 0x3E5FD8 `GT4Course::RunwayData::checkHit` (1,592 B) | ray vs course triangles: per triangle 3 cross/dot products, then shade/grip interpolation; uses `min.s/max.s/rsqrt.s` | race 7.5% of race-window game-code samples (1.4-3.2% of the emu thread) | M | guest memory (course data: pointers `vertices/triangles/sections` inside self, rebased by `func_003E7360`), FPU | yes with a guest-pointer shim | top race native; exact float needed (RZ/FZ mode) |
| 24 | 0x3E5BC8 `traverse` (888 B), 0x3E6858 `getVCoord` (512 B), 0x3955E8 `RaceCourse::getVPosition` (272 B), 0x395760 (144 B, calls `RunwayData::search`) | course lookups for the position of wheels/cars | race 0.1-1.8% | M | memory, FPU | yes | small but safe |
| 25 | 0x360520 (608 B) | top speed search: for each speed step walks gear ratios, calls engine curve 0x34E9A0/0x34EA68/0x359830 | race 2.1% | M | float | yes | 2%, medium (float exactness) |
| 26 | 0x34E9A0 (104 B) | engine torque lookup `func_00359568(obj,x) * func_00350868(table,p)` | race 1.3% | M | float | yes | as above |
| 27 | 0x34F3F8 (680 B) | builds an engine torque/power curve (rpm grid per 100 rpm) | race 0.16% | M | float | yes | skip |
| 28 | 0x458AB8 (648 B) | scales model vertex streams (sqrt per vertex), bounding boxes | race 0.1% | M | float | yes | skip |
| 29 | 0x4AB350 (504 B), 0x49E5F8 (1,160 B), 0x49FE28 (192 B) | GS register writer / packet appender from the shadow state at 0x70002000 | menu 1.5%, 3-9% in render-bound windows | M | scratchpad in, display list out | yes in memory terms | the heart of the boundary in section 4; 9 packets per call, thousands per frame |
| 30 | 0x4A5400 / 0x4A53F8 (134 callers each) | `vcallms 0x930` / `vcallms 0x900` (VU0 micro programs), plus 12 more `vcallms` entries (26 call sites, 14 entries) | called from race 1,422 sites | M | VU0 micro memory | needs a VU0 helper | candidate for NEON matrix code |

Reading the table:
- In the race the EE thread is waiting on the render thread / VU1 ring 70-98% (t49 windows: "waits on the render
  thread to present 98%" and "waits on space in the vu ring 65%"). The total game-code share in those windows is
  1-27%. So natives 23-28 give nothing visible until the render/VU1 side is fixed; keep them as safe early
  exercises of the hybrid path.
- Menus are EE-bound: game code 47-58%, IOP 7-15%, GS download waits 15%. There the wins are inflate, the lock/
  syscall stubs, text drawing and the script engine lookups, as STUDY_MENUS already concluded; this study adds the
  names and the confirmation that every item from 1 and 11-14 is pure guest-memory C that compiles for ARM.
- VU1 microprogram time (t50 log): 9.7 s of 30 s at the worst window, entries 0x2058 (2.6 s, 192 us/call),
  0x27A8, 0x10A8, 0x05B0, 0x1508, 0x0B48, 0x1EC8, 0x2978, 0x2908, 0x0960. 86 VU1 entries in total.
  Their code is not in the decomp (VU1 images sit in the executable's text segment, XOR-obfuscated per PORT_NOTES).

## 3. HARDWARE LAYER

Census of the EE binary (my disassembly scan; numbers are functions): 107 touch 0x1000xxxx (timers, IPU, DMA
channels, GIF, VIF), 11 the 0x1001xxxx DMAC globals, 25 VU memory 0x1100xxxx, 10 GS privileged registers
0x1200xxxx, 183 the scratchpad (178 in the render unit), 94 COP2 VU0 macro code (60 render, 18 camera/model,
16 race; the decomp's hwmap counts 119) and 26 `vcallms` sites into 14 VU0 micro entries, 80 functions with
`syscall`, 59 `ei`, 60 `sync`, 24 `mfc0`. 167 syscall instructions, ~120 distinct numbers; 138 in the SDK block
0x59BE80-0x5B9F00 (most are 16-byte `li v1,N; syscall; jr ra` stubs), 29 elsewhere (crt0: SetupThread/SetupHeap, 0x5B7xxx).
`config/asm_functions.txt` lists 289 asm functions (164 with `syscall`).

| Group | What the game does | Vita replacement must provide | Already in `engine/runtime`? |
|---|---|---|---|
| EE kernel syscalls | threads (ChangeThreadPriority 41, Wake/Sleep, semaphores WaitSema 68 / PollSema / SignalSema, event flags), interrupt handlers (AddIntcHandler for VIF1/GS/vblank/DMA), `di/ei`, SetupThread/Heap, alarms | table of ~120 calls; threads must stay cooperative (guest contexts) because the game spins on flags | `kernel.cpp` (920 lines, 133 syscall cases, threads with a budget-based preempt, vblank at 4.92 M budget units) |
| DMA (DMAC) | channel regs through `D_00629DC8[n]`; chains with REF/CALL/RET tags; scratchpad channels (fromSPR/toSPR) | emulate channels 0-9 incl. chain mode, interrupts | `dmac.cpp` (565 lines) |
| VIF0/VIF1 | UNPACK, MSCAL/MSCNT, DIRECT (path 2), stall control, FBRST/STAT/CODE polls (0x4AB548) | packet decoder, VU1 program start | `vif.cpp` (419) |
| GIF / GS | A+D register packets via the shadow-state writer; GS CSR/IMR/PMODE/DISPFB/DISPLAY | GIF path 1/2/3, GS rasteriser, privileged regs | `gs/gif.cpp`, `gs/gs.cpp` (1,727), `gs/hw/hw.cpp` (4,433, vitaGL renderer) |
| VU1 | 86 microprogram entries (72 images) | microcode interpreter/JIT or native rewrite | `vu_micro.cpp`, `vu_jit.cpp`, generated `vu1_*.cpp`, NEON maths since test 50 |
| VU0 macro (COP2) and micro (`vcallms`) | matrix/vector math in 94 functions, 14 micro entries | `lqc2/sqc2/vmadd...` helpers on a vf register file; micro program runner | `cpu.hpp` `Vu0Regs`, `vu_micro.cpp::vcallms` (translated code); NOT available to ARM C compiled from the decomp (21 of the 42 compile failures) |
| IPU / MPEG | libmpeg bit reader, BDEC, CSC, DMA to/from IPU (0x562D20-0x56A..) | IPU emulation or a software MPEG-2 decoder | `ipu/ipu.cpp` (939) plus ~16 natives for the movie path |
| SIF / IOP RPC | `sceSifCallRpc`, SIF DMA 0x1000C000/C400, `sceSifWriteBackDCache`; IOP modules loaded from the disc (22 IRX: sio2man, mcman, mcserv, sio2d, dbcman, libsd, usbd, inet, netcnf, inetctl, dev9, smap, msifrpc, libpdi, pdicdvd, pdispu2, pdistr, pdiusb, ustorage, lgdev, powoff, rtinetb, eyetoy, pdinetcnf, + 2 ERX printer drivers) | RPC server side for each used IRX (HLE or the R3000 interpreter) | `iop/sif.cpp`, `iop/cpu.cpp` (R3000 interpreter), `iop/libs.cpp` (HLE libs), real IRX images run from the owner's disc |
| CD/DVD | libcdvd (`sceCdStRead`, `CdSearchFile`, callbacks, 3 semaphores), the VOL volume (RoFS, page inflate) | file reads from the card (disc image), streaming | `iop/cdvd.cpp`, `cdvdfsv.cpp`, `disc.cpp` |
| Memory card | libmc over mcserv/mcman | virtual card file | `iop/libs.cpp`, `card.ps2` on the card |
| Pad | SIO2D (IOP) via the pad IRX: DualShock 2 | input mapping | `iop/sio2.cpp` (447) |
| Sound | SPU2 on IOP (`libsd`); EE side only RPC + `SDDRV` sequencers | mixer + voices | `iop/spu2.cpp` (652) |
| Net / USB / EyeToy | inet, dev9, smap, usbd, lgdev (wheels), eyetoy, DNAS/Medius code | stubs; online is dead; wheel/eye optional | IRX load kept; could be skipped |
| Timers / vblank | vblank handler at 60 Hz, EE timers 0x10000000.. | 60 Hz virtual time | `system.cpp` (frame_cycles, idle skip) |
| Scratchpad | 16 KB at 0x70000000 | host array + fake guest window | `g_spr` in `memory.hpp` |

What native game code needs from this: the runtime's accessors take guest addresses, so scheme B (section 1.5)
reuses all of it as-is; scheme A needs address translation in every one of them. In both, the SDK block
(528 functions in unit 0x59BE80, 89% matched) is better replaced by HLE: calls like `sceSifCallRpc`, `sceCdRead`,
semaphores and thread calls map to the runtime's kernel/SIF directly instead of running their MIPS bodies that
poke DMA registers. A first list of 29 non-SDK syscall sites (crt0) and the 138 stub sites is in the scratchpad
(`study2/hwcat.json`).

## 4. RENDERING

### 4.1 How a frame is built (decomp names + RENDERER_MAP + my call-graph walk)

- Main loop `func_001016E8` (0x1016E8): lock; swap buffer pair (`func_001077F8`); `GameObject::internal_update`
  (0x101308: virtual +0x30 update, +0x28/+0x38, `func_00109948`; this drives the script VM and the UI tree);
  `GameObject::render` (0x101148: builds `GSBuffer` temporaries with `func_00105250/280/378`, calls a render virtual
  at +0x78); `func_00107878`: close display list (`func_004AA4A0`, `func_004A1C98`), wait VIF1/GIF idle
  (`func_004A20C8`, spin on VIF1_STAT/GIF_STAT), pace `func_004A22C0(-D_006186E4)`, kick `func_004A11F8 ->
  func_004ABA50` (one VIF1 + one GIF DMA pair per frame, ~9,380 pairs in a PC run); the ~40 GIF transfers per
  frame are chained inside that list (RENDERER_MAP.md).
- The display list is built in main memory with a cursor at scratchpad state +0x1F8. State changers write bits
  into shadow registers (dirty +0x1D8, enable mask +0x1E8, mask accumulate +0x1E0); `func_0049FE28`/`func_0049E5F8`
  call the register writer `func_004AB350` (504 B, 36 supported GS register bits), which emits the GIF A+D payload
  and advances the cursor; packets carry a DMA tag + VIF UNPACK/DIRECT header (tag word `0x10000000|n`, `0x6C00C000`).
- 3D models: `ModelSet2::begin/render/end` (0x455370 / 0x455528 / 0x4554D0) loop over `Table.count` (+0x16) entries
  of 40 bytes (pointer at +0x18), `ModelSet2::_render` (0x455708) transforms with VU0 macro code (34 COP2 ops, 79
  calls) and builds VIF packets whose REF tags point at the model's vertex data in RAM; VU1 microprograms
  (86 entries, e.g. 0x2058, 0x27A8, 0x10A8) transform/light/clip and emit GIF packets via XGKICK.
  `BillboardSet`, `ParticleManager` and `PGLXshapeBuilder` (0x494500) are siblings.
- Race: `RacePS2Base::render` 0x33D970 calls virtuals 104-107 (`render_world` 0x33DEA8 into a work buffer,
  `render_post_effect` 0x33F890 (motion blur `func_004A9378` -> worker `func_004A9470`, no source; crossfade
  `func_004A3998(6, s)`), `render_panel` 0x33FA40 (HUD), `render_other` 0x33FA98), then `func_00105AD8` copies the
  whole work buffer into the output with a full-screen sprite every frame (RENDERER_MAP).
- Full-screen passes: `func_004A3998(type, strength)` with 10 types (ALPHA 0x62/0x68/0xA8/0xA9/0x64/0x44, multi-pass 8).
- PC replay numbers (RENDERER_MAP): 239 GL batches, 291 passes, 7,450 primitives per race frame; 192 of 291
  passes read an 8-bit CLUT texture; ~6 downloads and ~5 uploads per frame.

### 4.2 The boundary: where "what to draw" ends and GS packets begin

My call-graph pass (all `jal` targets) shows: outside the render unit, 311 distinct functions in 0x494578-0x4C4000 are
called. The most used (callers): `func_004A5400` 134 / `func_004A53F8` 134 (VU0 micro wrappers), `func_004A1638` 128 and
`func_004AB040` 127 (the shadow-state setter switch, cases 0-0x6C, bit twiddling at 0x70002000+),
`func_004A2808` 87 (set a colour/alpha value), `func_004A7454` 85, `func_004A7844` 73, `func_004AA1D8` 68,
`func_004A5348` 64, `func_004A4550` 63 (render-state setter, switch on 0..N writing 0x1B8/0x1C0 fields), `func_004A29A8` 58,
`func_004AA168` 54 (background colour), `func_004A79B0` 53, `func_004A79D8` 51 ... `func_004A6788` (textured sprite quad, N, 15 callers),
`func_004A4DE0` (image block upload), `func_004A3998` (full-screen pass). Callers by region: race 1,422, camera/model
425, other 299, start-up 245, UI 209.

So the boundary for a native renderer is a three-level cut, from cheap to deep:
1. Keep the game's state-setter and facade calls running (they only write scratchpad shadow state and the cursor) and
   intercept at the flush functions (`func_0049FE28`, `func_0049E5F8`, register writer `func_004AB350`) plus the
   kick (`func_004ABA50`, `func_004A12B8`): a native renderer can parse the list the game just built (VIF/GIF
   packets, no GS emulation). This is what RENDERER_MAP calls the smaller job.
2. Intercept above the packet builders, on the semantic facade: `func_004A6788` (sprites), `func_004A4DE0` (uploads),
   `func_004A3998` (full-screen passes), the `GSBuffer` family (0x105xxx: alloc/lock/release of VRAM buffers), text
   (0x491FC0 -> 0x499948/0x4A6668) and `ModelSet2::render`/`BillboardSet`. These carry the draw intent (matrix,
   model id, texture, colour) before VU0/VU1 touch it.
3. Race scene: `RacePS2Base::render_world/post_effect/panel/other` (virtual slots 104-107) and the motion blur/
   crossfade functions are where the effect structure is explicit (the post-effect chain of PLAN.md phase 2).
VU1 microcode stays the last thing to replace: packets from `ModelSet2::_render` assume the exact VU1 program layout
(UNPACK addresses and ITOP/XTOP double buffering). None of this was traced through to a draw call in this study.

### 4.3 Honest limits

- `func_0049A150` (1,840 B, 8 DMA/VIF refs) and `func_004A9470` (3,168 B) have no source; `ModelSet2::_render` has none.
  A native "what to draw" cut at 2/3 therefore depends on reading MIPS (Ghidra) for those three.
- unit_00494578 is 78.3% matched (3,364 of 3,646 functions, 742 KB); the "network" directory name is a misnomer:
  0x494578-~0x4C4000 and 0x539718, 0x54C8F0-0x54DA18 are the graphics/DMA layer, the rest is the online stack.

## 5. MENUS / UI

- Structure: menus, game modes, garage, shop, race setup are Adhoc bytecode (`.adc`) executed by the VM at
  0x2EA548-0x32F028 (`hInst` subclasses, one per opcode, ref-counted `hObject` values); the UI is a retained
  `mWidget` tree built from `.mproject/.mwidget` layouts (3,416 functions in `m*` units, 96% matched; faces:
  `mTextFace`, `mImageFace`, `mFlashFace` (Flash runtime `strobe::`), `mMovieFace`, `mSceneViewFace`,
  `mModelFace`); input through `mUpdateContext(PS2)`, drawing through `mRenderContext(PS2)`.
- Main loop and pacing: section 4.1 and STUDY_MENUS 3: 60 Hz turn (flip cycle `D_006186E4` = 1), `func_004A22C0`
  sleeps on a vblank counter; one display-list kick per turn.
- Cost centres per turn (STUDY_MENUS, no-movie window, 115 ms/turn): game code 57% (66 ms), IOP 15%, GS download
  waits 15%, present waits 8%. Inside game code (this study's names): inflate 0x573898/0x573360 (14-18% of
  samples, about 30% of game code), text 0x491FC0/0x492748, libstream locks and syscall stubs
  (5 syscalls per lock, `func_00576418/640`, 3% in the older logs), the script engine (`getSymbolName` 0x327178,
  `map::find` 0x5F1CA0, allocator `func_00329050`), SPEC_DATABASE row decode 0x449440.
- Likely why inflate runs in a steady menu: RoFS pages (`RoFS2::Deflated::PageManager`, `IInflator`) are
  inflated on demand while list items and thumbnails load; this is my inference from the names, not traced.
- Skippable or simplifiable (all unmeasured except where marked):
  1. flip cycle 2 in menus (the game itself uses 2 in media scenes); gate on "not in race" (STUDY_MENUS 3);
  2. fast uncontended path for the libstream lock (`func_00576418/640`): 1-3%;
  3. do not load the 12-14 IRX modules menus never use (inet, netcnf, inetctl, dev9, smap, rtinetb, pdinetcnf,
     usbd, pdiusb, ustorage, lgdev, eyetoy, powoff, dbcman); the IOP spends ~6% in LIBPDI polling and 1.3% in SIO2D;
  4. the online/DNAS/Medius code (the 0x4C4000-0x54DB98 C stack, ~700 KB) never needs to be ported: stub it;
  5. per-frame `func_00105AD8` full-screen copy (race) and the alpha fill of `func_002160F8` (screen grab) can be
     dropped by a native renderer; in menus the UI text/sprite path (491FC0, 4A6788) is redrawn every turn;
  6. movie background in movie menus: 25-45% of the emulation thread (known, M1 in STUDY_MENUS).
- Not found: a spin loop or a per-frame polling loop that would give a free 2x. The decomp's own idle code is
  empty (`GameObjectPS2::idle`, `update` are empty stubs).

## 6. BUILD STATE (Track B) and the work list

### 6.1 What the numbers really mean

- 30,455 of 30,497 sources compile for ARM (at -O0, `-w`, no warnings read). Objects: 30,456, text 5.55 MB at -O0
  (PS2 code is 5.3 MB), so the ARM code is small enough for any scheme.
- Of 45,014 referenced symbols, 35,566 defined, 29,830 missing (my recount from `und.txt`/`def.txt`):
  D_ 25,018 (22,439 are defined by `data/` C files that were never compiled; 2,579 are interior/odd addresses: 2,275
  inside the data range, 303 in the code range (e.g. `D_00100220`, jump tables or code addresses used as data),
  1 bss); `func_XXXXXXXX` 2,125 (175 asm functions, 1,950 with no C: 583 KB; by region: UI/script/data 693, race 390,
  render 385, libstream/libc 149, runtime/STL 126, SDK 29, other ~350); `_Z..` 1,604 (many are `_Z13func_00100BB8v`:
  a C++ file declared a `func_` without `extern "C"`); 1,057 named aliases (987 are in `symbol_addrs.txt`:
  `mHttp__vtable`, `memcpy`, `strcpy`, `RaceBase__initialize`...) and 10 `__aeabi_*`.
- 1,825 symbols are defined more than once (local statics, per-file helpers; a `localweak` step exists in
  `native/linux32/tools/localweak.py`).
- The 42 failing sources: 21 VU0/MMI asm, 6 old gcc builtins, 6 g++ strictness, 7 one-offs, 2 real 128-bit arithmetic.

### 6.2 Correctness problems the compile census cannot see (new)

| Problem | Evidence | Fix |
|---|---|---|
| `long` is 64-bit in ee-gcc (`knowledge/ee-gcc-2.96.md` line 8: `sizeof(long) == 8`) | 1,182 files contain bare `long` (comments/strings stripped); `func_004AB350` has `unsigned long` fields at +0x1D8/+0x1E0/+0x1E8 and `s1 >> 32`; `u64 low:32` bitfields; PORT_NOTES line 1526 counted 437 files earlier | text pass `long` -> `long long` (not `long long`, `long double`), with `unsigned`/`signed` forms; check `%ld`/varargs; 2-4 days + layout probe |
| enums are 4 bytes in ee-gcc, 1 byte minimum on the Vita compiler (`__ARM_SIZEOF_MINIMAL_ENUM 1`) | 414 files with `enum`; `build_vita2.py` has no `-fno-short-enums` | add the flag; 0.5 day |
| char signedness | ee-gcc signed; `arm-vita-eabi-gcc -dM -E` shows no `__CHAR_UNSIGNED__`, so OK | none (verified by macro dump) |
| bitfield layout, packed structs, `lwl/lwr` unaligned code | 17 files with bitfields, 65 with packed attributes, 263 files mention `lwl/lwr/ldl/ldr` | struct layout probe: compile each struct with ee-gcc 2.96 and the ARM compiler and diff `sizeof/offsetof` (tool to write; ee-gcc is in `~/tools/ee-gcc2.96`); 3-4 days |
| varargs ABI (MIPS vs ARM), `setjmp` | 165 files use `va_arg/va_start`, 1 `setjmp` | review; the game's own libc and printf must match their callers |
| EE FPU semantics (no NaN/Inf, flush denormals, round toward zero) | `min.s/max.s/sqrt.s/rsqrt.s` stand-ins "not exact" (REPORT.md) | run natives with FPSCR FZ+RZ (`fpu.hpp` already does); `rsqrt` of 0 differs |
| `double` is soft-float on the EE | 331 files use double | only precision/rounding differences, acceptable except in replays |
| old-gcc builtins and exceptions | `__builtin_args_info`, `__builtin_eh_return`, 3-4 sources use `throw` | hand-fix 6 sources |
| arity: matching sources declare fewer args than the code passes in registers | 2,490 definitions fixed by `arity_fix.py` in copies; 1,179 "leaks" given 0; 145 float functions skipped; `include/*.h` not rewritten | finish: 2-3 days; the leaks need review |
| virtual layout/tables | solved by gcc patches 0001/0002; remaining: `istream/ostream` virtual bases (49 libstream files), generated `func_ADDR(this, flags)` destructor entry points (`tools/dtor_entries.py`), `_ZTV` link aliases (`tools/vtable_links.py`) | 3-5 days to finish |

### 6.3 Ordered work list (days = one person; ranges are guesses, not measurements)

For scheme B (recommended, hybrid):
1. Vita address probe, one owner test: 0.5 d.
2. ABI fixes in the compile pipeline (`long`, `-fno-short-enums`, struct layout probe, arity finish incl. headers): 8-12 d.
3. Hand-port `GP<T>` for the first 3-5 functions + shadow runs on the PC (i386 build): 3-4 d (section 7).
4. Biased-compile GCC pass prototype on the toy + qemu-arm: 10-25 d (high variance).
5. D_ symbols as absolute addresses (`ld` script from `symbol_addrs.txt` + `data/` names, interior addresses via the
   data map; 25,018 + 1,057 aliases + `_Z..func_` aliases), link of ARM natives as a static library the runtime calls
   by table: 4-6 d.
6. Macros for the PS2 idioms: uncached alias (75 files), DMA masks (30), scratchpad (164), hardware registers
   (110), rewrite of literals only where not biased: 5-8 d.
7. VU0 helper layer (vf registers on `Cpu.vu0`, NEON) for the 21 failing VU0 sources and 94 COP2 functions; the
   14 `vcallms` entries: 6-10 d.
8. Mixed-mode glue generator: argument registers <-> ARM ABI for each native, from `arity.json`; native calls
   into translated code; budget accounting: 4-6 d.
9. Enable natives in waves (menus first: inflate, lock, symbol lookups, UI text; then race lookups); each wave one Vita
   test: ongoing.
10. Decide A vs staying hybrid with data.

For scheme A (all-native) add: compile `data/` and a link script (5 d), pointer review of ~2,000 words (5-8 d),
literal rewrite (2-3 d), hardware/SDK replacement layer for ~120 syscalls + SIF/CD/pad/mc/IPU + fake DMAC (15-25 d),
threads on host threads with all spin loops converted (8-12 d), the 1,950 missing functions (re-targeted recompiler
or by hand: 15-40 d), the renderer (months). My earlier estimate: 8-14 weeks to a first menu with high risk.

## 7. HYBRID PLAN (recompiled runtime as base, decomp-compiled ARM for selected functions)

### 7.1 Mechanics (all from `natives.cpp`, `natives.txt`, `dispatch.cpp`)

- `eerecomp --natives natives.txt` inserts `native_call(c, pc)` at each listed function entry. A native reads
  arguments from `Cpu` (`r[4..7]` a0-a3, `f[12..]` float args, `r[29]` sp), writes `r[2]` (v0) / `f[0]`, sets `c.r[31]` /
  `pc`, charges `c.budget`, and returns true; false = run the translated function. `host(addr, n)` gives
  `g_ram + addr` (RAM) or `g_spr + off` (scratchpad). Shadow mode (`PS2_NATIVE_SHADOW`) runs both and compares
  registers, memory and budget.
- A native compiled from decomp C++ needs: (1) the argument marshalling (generator from `arity.json`, section 6.3
  step 8); (2) valid pointer semantics on guest memory; (3) all callees: either also native, or called back into
  translated code through `ps2::call(c, target, depth)` with a Cpu built from the ARM arguments (cost: ~50-100
  instructions per call, so only leafy functions pay off); (4) the same FPU mode (`fpu.hpp`: FPSCR FZ + RZ); (5) a
  budget estimate (instruction count of the guest function, e.g. from the disassembly size) so IOP/SPU2/vblank
  timing stays right.

### 7.2 Pointer solutions for the first natives

- GP<T> by hand (1 day per function): fields that hold pointers become `u32` wrappers; access `((T*)(g_ram + a))`.
  Struct layouts are the same (pointer = 4 bytes). Example: `Runway {char pad[0x74]; Vertex *vertices; Tri *triangles;
  Section *sections;}` and `Section::indices` in `checkHit`.
- Biased compile (section 1.5): same sources unchanged, plus SP trampoline.
- Not workable: "run it on a relocated copy" (the data is a graph spread through the heap; a copy would have to
  be rebuilt per call) and a fault handler (kubridge handler per access is far too slow; the earlier agent's own
  note says so).

### 7.3 First 10 candidates (address, why, guest-memory-only?)

| # | guest address | function | why first | notes |
|---|---|---|---|---|
| 1 | 0x573898, 0x573360 | libstream inflate main + `inflate_codes` | menu wall time 10-14% (STUDY_MENUS) | pure memory; `long` appears once (needs the fix); the loop head 0x5733E8 already has an exact native, replace the round-by-round one by whole-block code; compare only output bytes + stream fields |
| 2 | 0x576418, 0x576640 (via 0x576788/0x5767C0) | libstream lock/unlock | 1-3% of menus, 5 syscalls each | only when uncontended; keep thread-wake semantics when not (decline) |
| 3 | 0x3E5FD8 | `RunwayData::checkHit` | top race function, largest FP body in the hot list | needs `min.s/max.s/rsqrt.s` EE semantics; callees `outerProduct` and 0x3E5FA8 (dot) are small and can be inlined natively |
| 4 | 0x395760, 0x3955E8, 0x3E5BC8, 0x3E6858 | course position/search | same data as 3 | share the GP<T> definitions of the course structs |
| 5 | 0x327178 (`getSymbolName`), 0x5F1CA0 (`map::find`) | script engine lookups | menus 1-2% | pure memory; string compare `func_005C2A50` callee |
| 6 | 0x449440 (+0x449510) | SPEC_DATABASE row decode | 1.1% in menus and race | pure memory |
| 7 | 0x360520, 0x34E9A0, 0x34EA68, 0x359568, 0x350868, 0x359830 | engine/top-speed tables | race 2-3.5% | all float; exactness check on random inputs |
| 8 | 0x329050 + 0x578CF0 (allocator path) | tagged allocation | every script object | changes timing only; must keep exact heap state (`D_008744D0` layout) because other code reads it |
| 9 | 0x4AB350, 0x49E5F8, 0x49FE28 | GS shadow-state flush / packet append | thousands per frame | pure scratchpad -> RAM; the output is the display list; exact bytes can be checked with shadow mode; also the cut point of section 4.2 level 1 |
| 10 | 0x491FC0, 0x492748 | UI text draw / glyph quads | menus 2-6% | calls many translated callees (0x49CC48, 0x499948, 0x4A6668); needs call-back glue; MMI in 0x492748 needs C shim |

Expectations (honest): items 1, 2, 5, 6 are the ones with a plausible measured gain in menus (together
STUDY_MENUS estimates 12-20% of wall time); items 3, 4, 7 give nothing on the Vita race fps today (EE thread idle
70-98%) but are the right test cases for exact-float natives; 9 and 10 become useful together with a native
renderer, not as stand-alone speedups.

## 8. What GT3 Revisited can give us (ideas, MIT)

- Facts: a whole-game reimplementation of GT3 (not GT4): no GT4 code or formats appear anywhere in it (grep of
  `docs/` and `src/` finds no GT4 mention). Its Vita lessons are in `docs/GT3R_VITA_NOTES.md` (27-30 fps at max
  performance, discard-free shaders, scarce render targets, 30 fps lock, dynamic resolution, file reads > 2 GB).
- Reusable as code/idea: `src/video/` (own MPEG-2 decoder ~1,800 lines with IDCT and an `ipu.cpp`; a candidate for a
  NEON path instead of emulating IPU for the GT4 FMVs, same PSS container family); `src/base/ee_float.*`,
  `ps2_float.*` (bit-exact EE float operations: an oracle for our `fpu.hpp`); `src/formats/gs_memory.cpp` and
  `tex1.cpp` (GS texture swizzle/CLUT decode, useful for a native texture cache); `ps_adpcm`, an SPU2-style mixer
  with reverb (`audio/`); `docs/behaviour/physics.md` and `sim/exact/` as a cross-check for the GT4 physics
  (GT4 shares the family; the decomp's physics core is only ~5% matched in `unit_0034E9A0/364818/415E90`).
- Not reusable: the physics/AI/menus (GT3 behaviour, game data formats of GT3.VOL), the SDL3 GPU renderer.

## 9. Not verified / open

- The Vita user-space map for this app (only the ELF at 0x81000000 is documented); the meaning of 0x80024804.
- Whether a GIMPLE plugin can be built against the vitasdk's GCC 15.2 in this environment; effort numbers are guesses.
- ARM -O2 speed of decomp code (the census is -O0): the "5-8x fewer instructions than the translated code" figure
  I considered is a guess from 8.5 host instructions per guest instruction, not a measurement.
- The ~990 ambiguous pointer words and which of the 1,213 "confident" ones are real.
- Whether any disc file format keeps absolute pointers that are not rebased by a loader (I listed ~23 relocators
  from source names/comments; no full enumeration).
- Whether the game ever executes code that is not in `core.elf` (the recompiler has module support; none is
  registered for GT4 and the logs I read show no dispatch misses, but I did not run the whole game).
- Profile attribution (call-return sampling) and the very small windows (23 windows, top-16 PCs).
- VU1 microcode: not read; the 86 entries and their timings come from our own logs.
- The 0x0FFFFFFF/0x20000000 idioms were counted by text search (30 and 75 files), not classified one by one.
- The SetupThread arguments in crt0 are my reading of three register loads.

## 10. Recommended next 10 steps

1. Owner test: log the Vita addresses of the ELF segments, `g_ram`, malloc, a mem block and a thread stack (section 1.6).
2. Add `-fno-short-enums` and the `long` -> `long long` text pass to `native/arm-compile/build_vita2.py`; recompile the
   census; write the sizeof/offsetof probe against `~/tools/ee-gcc2.96` for the 3,000 largest structs.
3. Finish the arity pass for `include/*.h` and review the 1,179 leaks list.
4. Hand-port with `GP<T>` the inflate pair (0x573898/0x573360) and `checkHit` (0x3E5FD8); run shadow mode on the PC
   i386 build; then one Vita test with only the inflate native on.
5. Write the mixed-mode glue generator from `arity.json` (register <-> ARM ABI, budget estimate, call back into
   translated code).
6. Prototype the biased-pointer GCC pass on the toy with the qemu-arm harness (5 test functions).
7. Generate the absolute-address `ld` script for 25,018 D_ + 1,057 named aliases + `_Z..func_` references and link
   the ARM natives as a library (no execution).
8. Build the VU0 helper layer (vf regs, 14 `vcallms` entries) so the 94 COP2 functions can compile.
9. Menus wave: lock fast path (0x576418/0x576640), `getSymbolName`/`map::find`, SPEC_DATABASE decoder, flip cycle 2 test
   (STUDY_MENUS items), measured one by one.
10. Start the renderer cut at level 1 (section 4.2): dump one race frame's list at `func_004ABA50` and write the
    native parser for the packets of `func_0049FE28`/`func_004AB350`, while the hybrid wins accumulate.
