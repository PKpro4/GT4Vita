# GT4Vita: what we know, piece by piece (2026-11-27)

One place for the facts that decide the next steps. Sources: docs/PORT_NOTES.md, docs/PLAN.md,
docs/RENDERER_MAP.md, upstream/gt4-decomp/knowledge/*, the vitaGL source (upstream/vitaGL, our
patches in tools/vitagl-*.patch) and the VitaSDK headers (/usr/local/vitasdk-hardfp).

## 1. The game (CORE.GT4, NTSC-U SCUS-97328 v1.01)

- Loads at 0x100000, entry 0x100008; code to 0x617A14, .data/.bss 0x617A80-0x6D5DFC.
- Shape: a thin C++ engine under a large **Adhoc script** program. Menus, game modes, garage,
  shop and race set-up are bytecode (`.adc`) run by the VM at 0x2EA548-0x32F028; the **race is
  native** (RaceBase and its modes, 0x32F028-0x44D40F). So the menus spend their time in the
  interpreter plus the UI tree (mWidget faces), and the race in dynamics + drawing.
- Main: func_00107F08. The frame's display list is built in memory and kicked **once a frame**
  by func_004ABA50 (from func_004A11F8); the ~40 GIF transfers per frame are chained from inside
  that list (RENDERER_MAP.md). The render back end is unit_00494578 (0x494578-0x54DBB8);
  only 89 of its 3,641 functions touch DMA/VIF/GIF/GS registers (the kick layer).
- Shared GS packet helper 0x49E5F8 -> register writer 0x4AB350 (dirty bits +0x1D8, enabled mask
  +0x1E8, cursor +0x1F8).
- Physics core (0x34E9A0-0x363B10, 0x364818-0x4074F0, 0x415E90-0x426600) has no RTTI, is float
  only and only ~5% matched. Race hot EE function: GT4Course::RunwayData::checkHit 0x3E5FD8.
- Scratchpad base 0x70002000 is used directly in many functions (also a porting hazard).
- Menu hot spots on the Vita are VIF/DMA interrupt handlers and kicks (004ABA50, 004AB548,
  004AB668) and an mpeg wait loop (00563F30), not game logic.
- A race frame (PC replay): ~290 passes, 239 GL batches, 7,450 primitives; 192 of 291 passes
  read an 8-bit CLUT texture; ~6 downloads, ~5 uploads.

## 2. The decompilation (upstream/gt4-decomp, MIT; fork gt4-decomp-waimate, MIT)

- 30,354 function sources; matches ~98% of functions (89.6% of code bytes). Full build
  (tools/build.py) links every function at its PS2 address and compares with the original.
- **Works on this PC now** (2026-11-27): orig/ hashes checked (CORE.GT4.elf ca47e116...),
  compilers in ~/.local/share/gt4 (ee-gcc 2.96 profiles via tools/install_compilers.py),
  splat 0.50.1 + rabbitizer in ~/.local/share/gt4/venv, MIPS binutils without root in
  ~/tools/mipsbin/bin (Debian .debs unpacked; wrappers set LD_LIBRARY_PATH). Run with
  `PATH=~/tools/mipsbin/bin:$PATH ~/.local/share/gt4/venv/bin/python tools/build.py --jobs N`.
  Its work dir ~/.local/share/gt4/full keeps link.ld and objects for re-links.
- Knowledge files worth reading first: knowledge/architecture.md (subsystem map),
  classes.md, script-engine.md, runtime-types.md, ee-gcc-2.96.md (compiler behaviour).
  gt4.md is mostly rules for byte-matching (not needed for porting).
- ee-gcc 2.96 C++ ABI: vptr after all data members of the class that introduces virtuals;
  bases in declaration order; a later polymorphic base shares its vptr; vtable entries are
  8 bytes {s16 delta, s16 index, u32 fn}, first entry typeinfo; one slot per virtual dtor.
  1,726 files use hand-written VEntry dispatch on that layout.
- Matching sources often declare fewer arguments than the code passes in registers (fine on
  MIPS, wrong on ARM/x86): native/tools/arity.py + arity_fix.py fix copies.
- waimate's Windows port: keeps PS2 addresses as host addresses (reserves 0x00100000-0x02000000),
  jmp thunks at every PS2 function address, kernel.c (threads one at a time, 60 Hz vblank).

## 3. Track A (the running port)

- Recompiled EE code + our runtime; GS emulated by the vitaGL renderer hw.cpp. Three busy threads:
  EE (emulation), VU1, render. Race is **render-thread / GPU bound** (EE ~75% idle waiting);
  menus are EE bound (interpreter + synchronous DMA/VIF).
- Speeds (tests 39-48): menus 7-28 fps, showroom ~1-2, race 1.3-2.7.
- Render thread per 30 s in the race (test 48): draw 15 s, upload 7.3 s, GPU wait 8.8 s,
  download 2.5 s. ~800 framebuffer switches per 30 s (~18 per race frame, 2.7 Mpx of targets),
  each "costing" 20-35 ms: the CPU is waiting for a GPU that is at 100%; the switch is just
  where the wait shows. Test 41: depth was not the cause.
- Fixed so far: DATE copies, CPU-write read-backs, depth load/store, PSMT4/8 in-place reads,
  staging-texture uploads (no glFinish), small partial writes, CLUT fast path, VFP floats.
- Test 49 (on the card / being built): race-relative benchmark (`PS2_BENCH_RACE=1`) that
  compares flat shader vs normal vs no draws, and (rebuild pending) the GPU time per target.

## 4. Track B (native build)

- Status: linux32 build runs static init + ADHOC init; patched GCC (native/gcc-ps2-layout,
  `GCC_PS2_VPTR=1`) gives ee-gcc's vptr layout, and with `GCC_PS2_VTABLE=1` (patch 0002) virtual
  calls read the game's own PS2 tables (tested as ARM code under qemu-arm, tests/run.sh); 1,491 of 1,495 virtual sources compile for ARM;
  only istream/ostream (virtual bases, 49 libstream files) differ.
- The Vita refuses the PS2 address range (test 44, kuKernelMemReserve 0x80024804), so game
  pointers must be relocated. Plan: link the decomp's PS2 build with relocations kept
  (native/tools/pointer_map.py, `ld -q`) and/or at two bases and diff; ~430 raw words + ~1,213
  confident integer pointers + ~990 ambiguous to settle.
- Still fixed-address in the port: hardware pages (scratchpad 0x70000000, EE/GS regs
  0x1000xxxx-0x1200xxxx, VU mem 0x11000000) and DMA address maths in ~110 files; 291 asm
  functions (197 kernel-call stubs); 1,222 PS2 functions without host C (hybrid: call our
  recompiler's output for them).
- The renderer is the bulk: replace the kick layer / parse the one per-frame display list
  natively (RENDERER_MAP.md), which is also what track A phase 2 needs.

## 5. vitaGL (Rinnegatamante, LGPL-3.0; our build e1473ff + 5 patches, tools/build_vitagl.sh)

- A GL framebuffer "name" is the vitaGL framebuffer pointer (glGetIntegerv returns it).
- Every draw goes through scene_reset(): if the bound framebuffer changed it ends the scene
  (scene_end: `query_fence.value++`, sceGxmEndScene with query_fence as the fragment
  notification) and begins a new one on the new target. All scene ends use query_fence, so its
  memory word (sceGxmGetNotificationRegion) is a GPU-written "scenes finished" counter.
  hw.cpp now reads it (tools/vitagl-scene-hook.patch, `vgl_scene_hook`) to time scenes.
- BeginScene is called with validRegion NULL and no sync objects for FBOs; the colour surface
  covers the whole texture. sceGxmColorSurfaceSetClip / a valid region would limit tiles, but
  the measured switches are small targets, so this is not the brake.
- Vertex/index data per draw: a 32 MB circular pool split per display buffer
  (vgl_reserve_data_pool); when it runs out it falls back to a mapped alloc + deferred free.
- Texture re-specification defers the old storage's free (mark_as_dirty), so glTexImage2D into
  a staging texture is safe without a wait.
- Init: vglInitExtended(0, 960, 544, 64 MB, no MSAA); parameter buffer = GXM default 16 MB;
  ring buffers GXM defaults (VDM 128 KB, vertex 2 MB, fragment 512 KB, fragment USSE 16 KB).
  If the parameter buffer overflows, GXM renders the scene in parts (partial render), which
  is slow; there is no retail way to see it (Razor needs the devkit module
  ur0:data/librazorcapture_es4.suprx), so a bigger buffer (vglSetParamBufferSize before init)
  is the cheap experiment.
- Built with STORE_DEPTH_STENCIL=1, HAVE_SHADER_CACHE=1 (ux0:data/shader_cache/GT4V00001),
  LOG_ERRORS=1. Our patches: link guard, __nativecolor regformat, glFinish ends the scene
  (as upstream 74c5a4a), per-framebuffer depth off, scene hook.
- Shaders: GLSL translated and compiled at link time on the Vita (~0.5 s each), then cached.
  hw.cpp builds one program per state-bit combination (kTex..kAlphaIdx), so no uber-shader.

## 6. VitaSDK / the hardware

- 4 ARM Cortex-A9 cores (apps get 3 fully), SGX543MP4+ GPU. Clocks set at start
  (host/vita.cpp): ARM 444 (500 reported with PSVshell), bus 222, GPU 222, crossbar 166:
  already the maximum the API allows.
- Free at start (test 44): user 145 MB, CDRAM 112 MB, phycont 26 MB.
- Threads: sceKernelCreateThread priority 64 (highest) .. 191 (lowest); sceKernelDelayThread
  in microseconds. ARM FPSCR can do the PS2's round-to-zero + flush-to-zero (fpu.hpp).
- kubridge is installed; it cannot reserve 0x00100000+ (or 0x01000000, 0x10000000).
- vita-elf-create needs room for SCE data at the end of segment 0 (64 KB page link + 8 KB pad).

## 7. Tricks found, ranked (what to try next)

0. **Render targets with more scenes in flight** (window.cpp, test 49+): vitaGL's default of
   1 scene per framebuffer render target makes each new scene on a target wait for the GPU;
   now 8 (`PS2_FBO_SCENES=1` = old). Probably a small gain only: in test 48 the draw calls
   (where such waits show) took 0.8-3.2 s per 30 s; GPU waits took 8.8-16.8 s.
1. **Measure the GPU per target first** (done in code, test 49+): the GPU time line says
   which targets the GPU spends its time on, from the GPU's own completion writes.
2. **Palette textures converted on the GPU once**: 2/3 of race passes do a palette lookup in
   the shader (bilinear = 4 index reads + 4 palette reads, dependent reads that the SGX does
   slowly). Rendering each (texture, CLUT) pair once into an RGBA texture and sampling that with
   hardware filtering turns most draws into one plain texture read. Worth it only where the pair
   is reused across frames (track/car textures); needs reuse counts from a test.
3. **Bigger parameter buffer** (e.g. 32 MB, vglSetParamBufferSize) against partial renders in
   scenes with many draws; costs memory we have (CDRAM 112 MB free).
4. **Fewer scenes**: effect-buffer ping-pong (bp 12576/11936 <-> 12224/9984) is a scene per hop;
   a native post-effect chain (PLAN.md phase 2) does it in a few passes.
5. Testing ARM code on the PC without the Vita or the game: qemu-arm user mode
   (~/tools/qemu, unpacked .deb) runs freestanding ARM programs from the Vita compiler
   (native/gcc-ps2-layout/tests). Usable for compiler checks and single game functions.
6. Track B pointer map from the decomp's own relocations (pointer_map.py, after build.py).

## 8. Menus: where the EE time goes (test 48 log, 15.6 fps stretch)

- Game code 62%, IPU (movie) 12%, IOP 15%, waiting on the render thread 9%.
- Hot area 0x563000 (17%) is the menu background movie: libstream's software MPEG decoder
  (mpeg2decode-style, driving the IPU register by register: func_00563420 picture loop,
  func_00563F30 slice loop, func_005637A8 header scan). The slice decoder (0x563F98) and the
  bit readers are already natives (natives.txt), so the time sampled at 005634B0/00563F78/
  00563890 is native decode work booked at the caller's PC, not spinning.
- PC 00000000 (10.4%) is time with no guest PC (natives or kernel HLE without one); worth
  splitting in the profiler before guessing.
- Remaining menu levers: the movie (decode cost is real; a whole-picture native or a lower
  decode rate), the IOP (15%), the interpreter (0x2EA548-0x32F028 shows only ~1-3% per spot).

## 9. The IOP in the menus (test 48: 15% of the emulation thread)

- 22 modules are loaded, including the whole network stack (INET, NETCNF, INETCTL, DEV9,
  RTINETB) and USB (USBD, PDIUSB, USTORAGE), which the port never uses.
- Hot spans: 0x000C9100 / 0x000C8F00 (2.4% + 2.1%) are in LIBPDI (Polyphony's IOP library,
  0x0C7100-0x0C9A60), 0x00001000 is the IOP kernel area, 0x0004C800 SIO2D (pad/card polling),
  0x00024C00 MCMAN. Test 40 showed these are where IOP threads wait; the cost is our host work
  around them. Candidate: not starting the network/USB modules (or answering their RPCs from
  the HLE) if they wake up periodically; needs a check that the game does not wait for them.

## 10. The fragment shader, read for GPU cost (2026-11-27)

- All texture reads are dependent (coordinates computed in the shader: STQ divide, wrap, page
  remaps), so the SGX cannot fetch them ahead of the shader. Palette + bilinear = 4 index reads + 4
  CLUT reads; PSMT4 in place = 3 reads per tap (12 + 4).
- FETCH programs ran 8 `band()` loops (10 steps each) for FBMSK on every pixel: now only when a
  mask byte is partial (kMaskBits); otherwise one mix (exact).
- Idea, not done: let the hardware do the GS perspective (gl_Position.w = 1/Q, varyings S/Q, T/Q),
  so plain textured draws read without a dependency. Not exact for Gouraud colours (they would get
  perspective too; the GS interpolates them linearly on screen), so only for flat/sprite draws.
- Idea: palette textures converted to RGBA on the GPU once per (texture, CLUT) and sampled with
  hardware bilinear: 8 dependent reads become 1. Needs reuse counts.

## 11. Track B: vtables at link time (2026-11-27)

- 157 `_ZTV` references in 142 objects (GCC_PS2_VTABLE=1), all in GCC constructors/destructors;
  everything else in the game reaches vtables through the game's own data. 142 of 157 are mapped
  to the game's table (native/tools/vtable_links.py); the 15 left are the old iostream classes
  (virtual bases).
- MIPS scanning rule learnt the hard way: the instruction after `jal`/`jr` (delay slot) runs
  before the jump; ee-gcc often puts the vptr store there. retail_vptr.py had this bug (12
  classes missed, none of the earlier results changed).
- Two waimate network sources (func_004A2B10, func_004A2B58) hang the x86 linux32 compile
  (MIPS `max.s` asm with `"+f"`, which on x86 means the x87 stack; hostfix.py's regex only
  knows the 3-operand form). The ARM rewrite handles them. Two RaceCarModel virtuals fail to
  assemble for ARM (`qmfc2.ni` inline asm not rewritten yet).

## 12. VU1, read for speed (2026-11-27, after test 49 showed the race is VU1-bound)

- engine/recomp/vurecomp.cpp (ours) translates each recorded VU1 program (games/gt4/vu1/*.bin,
  72 images, 86 entries) into C++ (generated/gt4/vu1_00N.cpp). Exits through `vu::interpret`
  chain back into translated code via run_entry/lookup (not the interpreter).
- Per instruction: `++fl.t`, an NEON op (since test 50; before: 4 scalar VFP ops), a 16-byte
  store of the result to r.vf (mem may alias r, so GCC keeps them), `vfix` on every value loaded
  from VU memory. DIV: fp::div in double + bit repacking (~60-80 cycles), Q pipeline emulated
  (begin_q/end_q/flush_q). CLIP: clip_value with 3 integer key compares.
- The biggest programs (~700 lines, ~600 VU instructions, about 12 variants) are one mesh
  renderer family. Inside: a polygon clipper against 6 planes (six 39-instruction loops,
  0x31D0-0x3B98 in EA8D51D75C3E157A): walks an edge list, intersects with a plane (one DIV).
- Plumbing for hand-written programs is in (register_native_program + on-Vita check every
  PS2_VU_NATIVE_CHECK-th call). Which programs to write: from test 50's
  "[vu] VU1 programs since last" line.
- VU1 batches cannot simply run on two cores: programs keep state across batches (matrices in
  VF registers, TOP/ITOP double buffers).

## 13. EE code generation, measured (2026-11-27 night)

- unit_011D.cpp compiled to ARM: 33k instructions, 17% loads, 12% stores. Guest registers live
  in the Cpu struct (strd to [r4,#off], each 32-bit result sign-extended to 64 bits), each
  guest RAM access is: compare against 32 MB, movw/movt g_ram, add, access.
- GCC reloads guest registers (e.g. r29) after RAM stores. `Cpu &__restrict c` on the unit
  function gave byte-identical code (tested with -S): c escapes through the calls to other
  units, and the slow-path calls (slow_ld/st*) may touch anything, so no hint helps.
- Menu profile is flat (no function above ~6%); "last guest PC" shows call sites, native
  calls (movie slices at 0x563F78) show as their caller.
