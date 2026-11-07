# GT4Vita: port notes (single source of truth)

Gran Turismo 4 (PS2, NTSC-U SCUS-97328) as native PS Vita homebrew. This file holds every
decision, status line and known issue, so a fresh session can continue from it alone.

## Ground rules (from the owner, 2026-11-07)

- The owner's own disc only. **Never** put the ISO, files extracted from it, translated or
  generated game code, RAM dumps or game screenshots in the repo or a commit.
  `.gitignore` covers `*.iso`, `*.elf`, `*.VOL`, `*.irx`, `extracted/`, `gamedata/`,
  `work/`, `upstream/` and build output.
- The port loads the game from the owner's files at runtime, as GT3 Revisited does (but see
  decision D3: a static recomp puts translated code in the binary).
- Gated phases. At the end of each phase: report what works, what doesn't, measured numbers,
  risks and a go/no-go. Don't start the next phase without the owner's "go".
- Commit after each working step. Never push anywhere public unless asked.
- Never claim "works" without verifying it. If something only compiles, say "builds". If it
  needs hardware, give exact test steps and say which logs or screenshots to send back.
- If a phase is infeasible, say so plainly with evidence.
- Credit upstream projects and respect their licenses.

Phases (the owner's plan; parts of the brief arrived garbled, this is the reconstruction):
0 recon → 1 run the chosen base unchanged on Linux with the owner's ISO (baseline) →
2 portability (32-bit/ARM cleanliness; platform layer for file I/O, input, audio, timing;
still runs on Linux) → 3 Vita bring-up (boots, reads the ISO or extracted files on ux0:,
reaches menus with a minimal or stub renderer, logs to ux0:data) → 4 real Vita renderer
(vitaGL or GXM, choice justified; GS/VU1 emulation replaced by native paths where needed) →
5 performance on real hardware (NEON, LOD, resolution, 444 MHz; stable framerate, reported
honestly).

## Status

| Phase | State | Date |
|---|---|---|
| 0 Recon | **done**; the owner said go and accepted D1–D4 | 2026-11-07 |
| 1 Linux baseline | **done**, report delivered, waiting for go/no-go | 2026-11-07 |
| 2 Portability | not started | |

## Phase 1: Linux baseline (ps2-web-recomp `e026b9713240`, upstream code unchanged)

How to reproduce (all game-derived output stays in `upstream/ps2-web-recomp/{games,generated,build}`,
gitignored there and here):

- `tools/baseline_linux.sh` runs upstream `scripts/port.sh gt4 ~/isos/gt4.iso --native-only`.
  Workarounds for this machine only: `tools/host-clang++` (D5) and `tools/bin/ninja` (a `-j6`
  cap; it needs a stable path because CMake caches it).
- Upstream's default exploring input presses only Cross. GT4's first-run name entry needs a
  letter plus Enter, so that run never left the name screen and recorded no VU1 programs.
  The second run passed the race input schedule through upstream's own `--press`/`--frames`
  options: blank card → name "L" → format → intro → Arcade → Single Race → Nürburgring
  Nordschleife → Ford Ka '01 → race. The schedule is in the session notes below.
  That run recorded 86 VU1 programs (14 of them jump targets) and found 0 new code entry
  points.
- Save states and cards are in `games/gt4/p1/`: `name_entry.state` (frame 700),
  `intro.state` + `card_intro.ps2` (3790), `carsel.state` + `card_carsel.ps2` (4980),
  `race.state` + `card_race.ps2` (6600, mid-race). States are only valid for this build.
- `tools/measure_linux.sh <state> <card> [frames] [hold]` uses upstream `bench.sh`'s method
  (PS2_TIME, then the PS2_PROFILE sampler) plus held input. It also splits VU1 AOT code out
  of upstream's "game code" group.
- Windowed FPS: `LD_PRELOAD` of `tools/title_to_stderr.c` (prints the runner's title stats)
  with `SDL_AUDIODRIVER=disk` (silent, real-time paced).

Verified on this machine (frame dumps, logs, measurements; no human play yet):
- IOP reboot with IOPRP300, and all 22 IRX modules from the disc load. No BIOS file needed.
- Memory card: format, game data creation, "Save successful", autosave notice.
- Name entry, intro dialogs, the opening movie (IPU/MPEG-2), title, Arcade menus, track and
  car selection.
- A race with 5 AI cars, 3D track, cars and HUD rendered correctly by eye.
- Audio is produced: 48 kHz stereo, RMS 2,364 over a race (it has gaps when the
  emulation is too slow).

Not verified: listening quality, keyboard/pad input in the window, GT Mode, license tests,
replays, long sessions.

| Measurement (i5-8250U, UHD 620) | Value |
|---|---|
| Translation (eerecomp) | 9 s → 328 units, 1,742,470 lines, 87 MB C++ |
| Full native build, -j6 | 963 s; peak system RAM used 2.2 GB; about 190 MB per clang job. Incremental (VU1 units): 47 s |
| Binary | `ps2run` 67.7 MB. Translated EE code is 49.6 MB of x86-64 text; runtime 1.1 MB; wgpu-native 9.2 MB |
| Headless, single thread, ms/frame | 2D menu **5.9**; car selection **9.6**; race **81.7** |
| Race profile split | VU1 AOT 29.9%, GS 19.0%, outside the binary (libc, Mesa) 17.1%, runtime plumbing (VIF/DMA/dispatch) 15.4%, **EE game code 9.6%**, VU runtime 4.9%, IOP 3.0% |
| VU1 interpreter vs AOT | the same race segment ran about 2.4× slower with the interpreter |
| Windowed (threads) | menus **60 fps** at about 0.9 cores. Race **14–22 fps** (mostly 16–20) at 1.6–2.2 cores; GPU 1–2% busy; the GS thread is never idle and is the critical path |
| Memory | headless race peak RSS 275 MiB; windowed 334–353 MiB (includes wgpu/Mesa) |
| Disk | games/ 559 MB (states and dumps), generated/ 89 MB, build/ 230 MB |

So the unchanged base is **not full speed in races on this laptop**: about 30%, running in
slow motion. GT4Recomp's published numbers suggest its optimized fork needs roughly 3–5×
less CPU per frame (different scene, rough comparison).

Vita implication (estimate): the race costs 81.7 ms of work on one i5-8250U core. Even if one
A9 at 444 MHz were only 10× slower (15–30× is more likely), that is ≥ 817 ms of work per
16.7 ms frame. Spread perfectly over 3 cores that is ≥ 270 ms, so **≤ 6% speed (realistic
2–4%)**. Menus at 5.9–9.6 ms would be 60–290 ms, so 6–28% speed. Phase 3's "reaches menus" is
reachable in slow motion. Races are not playable on this path.

Race input schedule (absolute frames from boot, blank card): `300:start 600:cross
720:left 760:cross 800:right 840:cross 960:cross 1150:cross 1350:cross 1450:right
1500:cross`, then `:cross` at 1750 2000 2250 2500 2700 2900 3100 3300 3820 3940 4060 4180
4300 4420 4540 4660 5000 5120 5240 5360 5480 5600 5720 5840 5960 6080 6300 6500 6700 6900
7100.

## The owner's disc (verified 2026-11-07, read-only)

- Path: **`~/isos/gt4.iso`** (moved there from `~/GT4Vita/` on 2026-11-07 with the owner's OK).
  Scripts take the path from `GT4_ISO` and default to `~/isos/gt4.iso`.
- 5,314,478,080 bytes, dual layer. CRC32 `d1d25931` = **Redump disc 955**, the dump gt4-decomp
  names. SHA-256 `e4d22e964729739e89099d42828a55b75cd0e1ff702ea85a3a5d793733dc1981`.
- `SYSTEM.CNF`: `BOOT2 = cdrom0:\SCUS_973.28;1`, `VER = 1.01`, `VMODE = NTSC`.
- `SCUS_973.28` SHA-1 `1df6f08c348e55f66c3a38e1774a9a989ce7d6ba`; `CORE.GT4` SHA-1
  `30031137ce494323816bb707b90d3ec0d07937d2` (SHA-256 `85d26aa8…`). Both match gt4-decomp's
  expected v1.01 hashes **and** the "v2.00" pins of gt4-staticrecomp: the game code is
  byte-identical. GT4Recomp's pinned disc differs only in `SYSTEM.CNF` (VER 2.00) and the
  whole-image hash. Its launcher accepts a disc whose `CORE.GT4` matches, labelled "not the
  qualified version".
- `CORE.GT4` is raw deflate. It loads at 0x00100000 with entry 0x00100008 (decomp).
  `GT4.VOL` (2.46 GB on layer 0) holds the assets.

## Upstream projects (cloned to `upstream/`, gitignored, pinned here)

| Project | Commit (date) | License | What it is | Status |
|---|---|---|---|---|
| [gustavocanepa/gt4-decomp](https://github.com/gustavocanepa/gt4-decomp) | `6ac7a9a074d1` (11-05) | MIT (+ newlib, libio GPLv2 w/ exception, gcc-runtime, Expat, MT19937 notices in THIRD_PARTY.md) | Matching decomp of `CORE.GT4` v1.01 | 30,243/30,875 functions (98.0%), 89.6% of code bytes; 29% of .data/.bss byte-proven from source; full build reproduces the ELF (SHA-1). Runs only as a PS2 ELF. |
| [WaimateWihongi/gt4-decomp](https://github.com/WaimateWihongi/gt4-decomp) | `d9e9f05d2633` (11-04) | MIT | Fork, 2 commits ahead and 59 behind: `nonmatching/` tier plus `port/`, a 32-bit MinGW Windows host | Links 29,485 objects and maps PS2 RAM at host address 0x00100000. Runs static constructors until the first ABI bug. Not playable. |
| [gustavocanepa/gt4-native](https://github.com/gustavocanepa/gt4-native) (not cloned) | `65e10e4b0edc` (10-19) | **GPL-3.0** (MIT up to `5799594b`) | The decomp author's native 64-bit PC port | Planning stage: 15 original functions run over a guest-memory model. Not playable, idle since 10-19. Don't copy code from it unless we accept GPL. |
| [moesuito/gt4-staticrecomp](https://github.com/moesuito/gt4-staticrecomp) (GT4Recomp) | `59f27aa16598` (11-07) | MIT (third-party: ps2-web-recomp MIT, paraLLEl-GS LGPL-3.0+, Granite MIT; the GSdx fork is GPL-3.0 in a separate process). Launcher bundles official GT4 logo and cover art: **don't copy** | Windows x86-64 static recomp of GT4, forked from ps2-web-recomp | Release 1.2.5, beta 1.3.0-rc15 (11-06). 60 fps on PC. **Windows only** (clang-cl, VS2022, Win32/WinMM, Vulkan 1.2); its build also needs files the repo marks private. Linux and Android are plans only. |
| [snuri00/ps2-web-recomp](https://github.com/snuri00/ps2-web-recomp) | `e026b9713240` (10-29) | MIT (`runtime/src/ipu/tables.hpp` BSD-2 from Play!) | Generic PS2 static recomp: C++ to WASM, plus a **native Linux/macOS runner** (SDL2 + wgpu-native/Vulkan) | GT4 (PAL) plays boot to races. God of War II also runs. `scripts/port.sh` goes from ISO to binary. About 25k lines for recompiler, runtime and host. |
| [matt-pulsipher/GT3-revisited](https://github.com/matt-pulsipher/GT3-revisited) | `9214e88450fd` (11-06) | MIT | Clean reimplementation of the GT3 engine (about 150k lines), reads the disc at runtime | Full game playable on Windows, macOS, Linux, Android (arm64), iOS and Quest. Reference for structure only (GT3 formats ≠ GT4). |

### How each handles the PS2 hardware

| | GS (graphics) | VU1 microcode | VU0 | EE game code | IOP, sound, movies |
|---|---|---|---|---|---|
| gt4-decomp | the original's code: EE builds DMA/VIF/GIF packets; the render back end is unnamed and mostly in `unit_00494578` (78% of bytes matched) | **not covered**: it's a data blob in the ELF | macro mode as inline asm (119 functions use COP2; 44 VU0 functions unmatched) | C/C++ sources, one function per file | the original's SIF/RPC calls to IRX modules |
| GT4Recomp | CoreGS 2.0: own Vulkan renderer emulating GS memory in storage images, or GSdx | the whole VU1 image is one **XOR-encrypted 16 KiB blob** in the ELF (offset 0x525DD0, Nenkai's keystream); 102 entries AOT-compiled to C++, interpreter fallback | macro → inline C++ helpers; micro → interpreter | AOT-translated C++ (346 units, 1.78M lines); bit-exact soft-float FPU | IOP R3000 interpreter running the disc's IRX modules + HLE kernel; SPU2; IPU |
| ps2-web-recomp | WebGPU compute (wgpu-native natively); GS VRAM on the GPU in swizzled layouts; software rasterizer as reference | programs recorded in exploring runs → AOT SIMD C++; interpreter; WASM JIT on the web only | as GT4Recomp (it's the donor) | as GT4Recomp | as GT4Recomp; no BIOS file needed |
| GT3-revisited | none emulated: native renderer (SDL_GPU on Vulkan/Metal, own GLES3 path); PS2 textures decoded through a `GsMemory` model | none: geometry decoded from the file formats | n/a | reimplemented | own SPU2-style mixer, own MPEG-2 decoder |

### How much is PS2-hardware-specific

- **Decomp** (`knowledge/hwmap.md`): 622 of 31,164 functions (2%) touch hardware directly:
  201 scratchpad, 166 syscall, 146 sync/ei/di/cache, 137 DMA/VIF/GIF/GS registers, 119 VU0.
  They cluster in the render back end and the SDK block. That is a small, contiguous layer.
  But the code above it is matching-oriented, not portable:
  - 751 files contain inline asm, mostly symbol aliasing (`__asm__("func_X")`), which is
    harmless. About 270 sites are real FPU (`min.s`, `sqrt.s`, …), sync/ei, MMI or VU0
    instructions.
  - 212 files use 128-bit `mode(TI)` types. **These don't compile on 32-bit ARM**: GCC 15.2
    says `unable to emulate 'TI'` (tested).
  - 437 files use bare `long`, which is 64-bit on ee-gcc and 32-bit on ARM.
  - Each file declares its own padded structs.
  - 600 KB of code is still unmatched, including large render and physics functions.
  - 71% of `.data` is not lifted to source. It contains absolute PS2 pointers and g++ 2.96
    vtables.
- **Recomps**: the game code is generic C++ (no Win32, no x86 intrinsics). All hardware
  is emulated in the runtime (GT4Recomp `native/`: about 99k lines, Windows-specific, renderer
  is Vulkan compute; ps2-web-recomp: about 25k lines, portable).

## Vita hardware vs the PS2 workload

- Vita: 4× Cortex-A9 (3 usable by apps), 333 MHz default, 444 MHz max. PowerVR SGX543MP4+
  through GXM (vitaGL = GL-style layer on GXM). Tile-based, **no compute shaders**.
  512 MB LPDDR2 total, of which an app gets roughly 256–365 MB depending on memory mode
  (**to measure in Phase 3**). 128 MB CDRAM (VRAM).
- PS2 guest memory a recomp must hold: EE RAM 32 MB, IOP 2 MB, SPU2 2 MB, GS VRAM 4 MB, VU
  memories 40 KB, so about 41 MB. Plus the translated code: GT4Recomp's x86-64 exe is
  94–102 MB including its renderer. **ARM size is unmeasured; my estimate is 50–100 MB.**
  Plus runtime caches (ps2-web-recomp keeps a 16 MB GS texture cache). Estimated total:
  120–200 MB. That fits, but the code size is a risk (loader, 32 KB I-cache).
- A native decomp build would need far less: about 5–8 MB of code plus the game's own 32 MB
  heap budget.
- The ISO (5.3 GB) can sit on ux0: (exFAT allows files over 4 GB).

### Performance estimate (recomp on Vita): an estimate, not a measurement

Inputs are GT4Recomp's own measurements (`docs/FRAME-COST-STUDY.md`,
`docs/NATIVE-VARIABLE-FPS-STUDY.md`), on a Ryzen 7 5700X:
- Race EE thread: 6.5–12 ms per frame, of which translated game code is only 1.4–2.9 ms.
- VU1 worker: 3.3–8.5 ms per frame.
- Process CPU per VBlank: about 10 ms.
- On an i5-7200U laptop: 27.6 ms CPU per VBlank.

My assumption: one A9 at 444 MHz is **25–40× slower** than one Zen 3 core on this
workload. That is about 10× from clock speed, 2.5–4× from IPC, plus far weaker
caches and memory.

| Scenario | Estimated CPU per 16.7 ms frame on the Vita | Speed |
|---|---|---|
| Recomp as is (EE thread) | 160–480 ms, plus 80–340 ms of VU1 on another core, plus GS, which has no fast path on SGX | **3–10%** |
| Recomp, perfect native renderer (VU1, GS and plumbing cost 0) | 35–116 ms of translated game code alone | 14–48% |
| Native game code (decomp) | PS2: under 16.7 ms on a 295 MHz in-order R5900 | hypothesis: fits |

GT4 runs physics at a fixed 1/60 s step and already has an update/render split. Its
main loop is `func_001016E8`, and `RaceBase::updatePlay` already runs N fixed steps
per frame, so a mode that renders at 30 fps while simulating at 60 Hz is structurally
possible. Replays, ghosts and the lap clock depend on bit-exact 1/60 physics. The
recomps emulate the EE FPU bit-exactly in integer code, which is expensive on the A9.
Native floats would desync license-test demos recorded on the PS2.

## Decisions

- **D1 Base: snuri00/ps2-web-recomp** (MIT) for Phases 1–3. The owner accepted it on
  2026-11-07. Reasons:
  - It's the only candidate that runs GT4 on **Linux** unchanged today. Its native
    runner and `port.sh` take an ISO, which is exactly what Phase 1 needs.
  - The runtime is small (about 25k lines), generic and portable:
    - guest RAM is a plain array indexed by a 32-bit address (no fixed mappings, no
      page tricks);
    - only 3 pointer-to-int casts, no x86 intrinsics, 2 clang-only builtins;
    - **9 runtime source files passed an ARM syntax check** with vitasdk GCC 15.2 for
      Cortex-A9 Thumb-2. `vu_ops.hpp` fails on `__builtin_elementwise_min` and
      `__builtin_reduce_or`, both easy to replace.
  - The generated code needs guaranteed tail calls (`[[clang::musttail]]`, 7 codegen
    sites). vitasdk GCC 15.2 accepts them and emits `b.w`. GCC 10.3 (softfp SDK) ignores
    them.
  - It needs no BIOS file.
  - GT4Recomp is the better GT4 specialist, but it is Windows-only, needs files its repo
    marks private to build, and its renderer is useless on the Vita. Use it as a reference
    and cherry-pick its MIT fixes with credit: VU1 decryption, license-demo cipher, GT4
    hooks, its performance studies.
  - gt4-decomp is the map (names, class layouts, the main loop) and the **source for native
    replacements** of hot functions later. On its own it can't run on any host yet.
  - GT3-revisited is the model for structure: VFS over the VOL, SDL3 platform layer, own
    MPEG-2 and SPU2.
- **D2 Toolchain: `/usr/local/vitasdk-hardfp`** (GCC 15.2.0, built 2026-08-25; hardfp
  vitaGL, SDL2, SDL3, vitashark, mathneon, kubridge, libpib, zlib). This is native
  homebrew; nothing forces softfp. The global `VITASDK` stays on the softfp SDK for the
  `~/vita` so_loader projects, so this project sets `VITASDK` in its own build scripts.
- **D3 Translated code in the binary: accepted** by the owner on 2026-11-07. A static recomp
  translates the game's executable at build time and links it into the binary, so the VPK
  contains game-derived code. It is **personal use only and never shared or committed**.
  Assets are still read from the ISO at runtime.
- **D4 Repo license: MIT** (accepted 2026-11-07; `LICENSE`). Any copied upstream file keeps
  its own notice.
- **D5 Host build on this Bedrock machine**: use `tools/host-clang++`. Plain `clang++` picks
  `x86_64-pc-linux-gnu-ld`, which `/bedrock/cross` resolves to the gentoo stratum's binutils,
  and that linker can't find arch's crt files or libstdc++. ps2-web-recomp's `cxx.sh` then
  silently falls back to g++, which fails on clang-only builtins. The wrapper passes
  `--ld-path=/usr/bin/ld`. Ninja is capped at 6 jobs (`JOBS`) because of 7.6 GB RAM.
  `tools/baseline_linux.sh` runs upstream's `port.sh` unchanged with both workarounds.

## Risks (ranked)

1. **Race performance on the recomp path.** Phase 1 measured 81.7 ms/frame single-thread
   on the laptop and 14–22 fps windowed, which projects to 2–6% speed on the Vita. Phases
   1–3 are reachable.
   Phase 5's "stable framerate in races" is very likely **not** reachable unless most of
   the race loop runs as native code (decomp-derived) and VU1/GS are replaced by a native
   GXM renderer. That is research-level work.
2. GS emulation on SGX543: tile-based, no compute. GT4 reinterprets framebuffers as
   palettes and reads back a flare buffer every frame at night. A faithful GS on GXM is a
   project in itself. A native renderer needs GT4 scene and model knowledge the decomp
   hasn't named yet.
3. Code size of the translated game on ARM (unmeasured; estimated 50–100 MB): loader limits,
   I-cache thrash.
4. Build cost: about 1.8M lines of generated C++ through GCC 15 on this machine (i5-8250U,
   7.5 GB RAM, 16 GB free disk).
5. Upstream churn: every base is weeks old, AI-assisted, and changes daily (GT4Recomp: 1,436
   commits in 5 weeks). Pin SHAs.
6. Decomp path, if taken later: TImode types (212 files) and 64-bit `long` (437 files) on
   ARM32, about 270 real asm sites, 600 KB unmatched, 71% of data unlifted. Mapping PS2 RAM
   at its original address (Waimate's trick) is **unknown on the Vita**: kubridge has
   `kuKernelMemReserve`, but whether a low fixed address is allowed needs a hardware test.

## Dev machine

Bedrock Linux (arch stratum), i5-8250U (4c/8t, up to 3.4 GHz), UHD 620 (Mesa Vulkan 1.4),
7.5 GB RAM, 16 GB free on /home. Phase 1 prerequisites found: clang 23.1.4, cmake, ninja,
SDL2 2.32 and SDL3 3.4 dev files, Vulkan. ps2-web-recomp downloads wgpu-native v29.0.1.1 from
GitHub releases. No `ld.lld` installed (not needed for the GCC path).
