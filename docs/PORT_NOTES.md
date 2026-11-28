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
| 1 Linux baseline | **done**; the owner said "go phase 2" | 2026-11-07 |
| 2 Portability | **done**; the owner said "continue" (go for Phase 3) | 2026-11-07 |
| 3 Vita bring-up | **done**: boots on hardware, menus, input and a race work; race about 1 fps. The owner said go | 2026-11-07 |
| 4 Vita renderer | **in progress**: vitaGL hardware GS renderer (D8), built and checked on Linux GLES2 first | 2026-11-08 |

## Phase 4: real Vita renderer (in progress)

The owner said "continue with phase 4" after the Phase 3 report (2026-11-08).

### D8: vitaGL, a hardware GS renderer of our own, developed against Linux GLES2

- **The engine's WebGPU renderer cannot run on the Vita.** It emulates GS memory in a storage
  buffer with compute shaders (`gs/gpu/gs.wgsl`: atomics, swizzle tables). The SGX543 has
  no compute shaders.
- **vitaGL rather than raw GXM.** vitaGL is already in the hardfp SDK, built with its GLSL
  translator. It compiles shaders on the device through vitaShaRK and
  `ur0:data/libshacccg.suprx`. The owner's ACM port (Godot GLES2 on vitaGL) already needs
  that file, so it is very likely installed. Raw GXM would need precompiled GXP shaders.
  The SDK has no compiler for them, so we would need the same libshacccg at runtime anyway.
  It would also mean about three times the code (memory, sync, display queue, shader
  patcher), none of it testable off the hardware.
- The renderer is written against the **GLES2 subset vitaGL implements**, so the same code
  runs on Linux through Mesa EGL without a window. Every frame can be compared with the
  software GS (the reference that matches upstream bit for bit) before the Vita sees it.
- **Architecture:**
  - GS memory stays in RAM and stays the master for image transfers, CLUT loads, local
    copies and GS→EE readback (the existing CPU code).
  - Render targets live as GL textures with a depth/stencil renderbuffer. They are
    downloaded into GS memory when the CPU or a texture of another format needs those
    bytes, and re-uploaded when RAM writes hit them.
  - Textures are decoded on the CPU into a cache keyed by address, format and CLUT. Cache
    entries are invalidated per 8 KB page.
  - A target sampled in its own format is used directly as a texture.

### What GT4 asks of the GS (capture survey, 2026-11-08)

`PS2_CAPTURE` on Linux, replaying the owner's card: the movie, the title, the 3D car
viewer and a Nürburgring race, two frames each.
- **Race:** about 1,040 draw batches, 10,500 primitives and 157 render-target switches per
  frame. The main scene is in a CT32 640×448 buffer (block 0D2), post-processed into
  CT24 display buffers 000/08C. Small targets are 1EA (640×32), 15E (256-wide), 1D4/1DE
  (64-wide) and 17E (drawn with PSM Z24 as colour).
- **Features in use:**
  - Textures: T4/T8 with CT32 CLUTs, CT32.
  - Blending: additive (`(Cs-0)*FIX+Cd`), normal (`(Cs-Cd)*As+Cd`), destination-alpha
    weighted (`(Cs-0)*Ad+Cd`), and constant mixes.
  - Alpha test with AFAIL `rgb_only` and `zb_only`. DATE on 6–16% of primitives.
  - FBMSK on whole bytes (alpha-only and colour-only passes) and, in the car viewer, **on
    single alpha bits**: the car is drawn into two 320-wide buffers once per bit
    (self-shadowing).
  - Region clamp and region repeat. Mipmaps on about 3% of race primitives.
  - Targets read back as textures: same format (post-processing), **CT32 read as T8**
    (palette colour remap of the frame) and a Z24-format target read as T4.
- **Car viewer:** 44,000 primitives per frame.
- **Title:** 500 primitives. **Movie:** IPU frames uploaded as CT24 images.
- vitaGL lacks `glBlendColor` (FIX is carried in the shader's output alpha) and framebuffer
  fetch (blends GL cannot express and single-bit masks read a copy of the target instead).

### What exists

`PS2_GS=hw` selects the renderer; without it nothing changes (the regression below).
- `engine/runtime/src/gs/hw/`: `hw.cpp` (the renderer, about 1,400 lines), `hw.hpp` (the
  calls `gs.cpp` makes), `gl.hpp` (GLES2 headers, or `vitaGL.h` on the Vita).
- `gs.cpp` sends draws to it and tells it before the CPU reads or writes GS memory (image
  transfers, CLUT loads, local copies, the display read, state saves).
- Linux: GLES2 through Mesa EGL without a window (`EGL_PLATFORM_SURFACELESS_MESA`).
- Vita: `host/window.cpp` starts vitaGL when `PS2_GS=hw`. It falls back to the software
  renderer (one frame per emulated second) when `ur0:data/libshacccg.suprx` is missing or
  vitaGL does not start. `host/vita.cpp` now writes `PS2_GS=hw` as the default option and
  replaces an untouched 00.03 `options.txt`; an edited one is kept. VPK version 00.04.
- `tools/build_vitagl.sh` builds vitaGL into `upstream/vitaGL` (gitignored, see the table of
  upstream projects); CMake links it when the library is there.

How it follows the GS (the software rasterizer is the reference):
- One fragment shader per feature set, generated from defines: texture functions,
  fog, alpha test, the wrap modes, RGB24 alpha from TEXA, DATE, FBA.
  - Region repeat is done as the GS does it, `(u & MINU) | MAXU`. GT4 uses masks that are not
    2^n−1 (CLAMP `0x3F73` in the race's colour-remap pass).
- Blending:
  - GL blending where the GS equation maps onto it.
  - Ad (where the GS's 0x80 means 1.0) as two DST_ALPHA passes.
  - FIX carried in the output alpha.
  - Everything else, and FBMSK that masks single bits, runs in the shader against a copy of
    the target ("fetch"). The car viewer's bit-by-bit alpha passes come out exact.
- Alpha test fail modes (`fb_only`, `zb_only`, `rgb_only`) as extra passes with colour and
  depth masks.
- Targets:
  - A texture plus a 24-bit depth/stencil buffer per frame buffer address, width and format.
  - Downloaded into GS memory when the CPU or a texture of another format needs those
    pages, and re-uploaded when RAM writes land on them (page generation counters).
  - A target read in its own format is sampled directly; a copy is made when it is also the
    target being drawn.

vitaGL findings (all handled in `hw.cpp` or the vitaGL build):
1. **Depth is lost on every target switch** in the SDK's vitaGL build. It needs
   `STORE_DEPTH_STENCIL=1` (`tools/build_vitagl.sh`). GT4 switches targets about 157 times a
   frame and comes back to the 3D scene's depth.
2. **`glTexSubImage2D` moves a texture sampled in the last 4 frames to new memory**, but the
   framebuffer it is attached to keeps the old address. Uploads into targets therefore write
   the texture memory directly on the Vita.
3. **`glReadPixels` only waits for the GPU on the framebuffer being drawn right now.** The
   renderer calls `glFinish` before the CPU reads or writes any target (only when draws are
   pending). `glCopyTexSubImage2D` is a CPU readback plus an upload in vitaGL.
4. **The GLSL translator rewrites with macros:** `mod` becomes Cg `fmod` (wrong for negative
   values), and `s`, `t`, `st` become swizzles. The shader avoids those names and has its own
   `mod`. It runs at full float precision.

### Verified on Linux (Mesa 26.2.6 GLES2, Intel UHD 620), 2026-11-08

`PS2_GS=hw` against `PS2_GS=cpu`, the same input, every 60th frame compared:
- **Boot and movie** (1,100 frames): no pixel differs by more than 8; PSNR 52–99 dB.
- **Replay to a Nürburgring race** (5,300 frames, 88 compared frames: menus, car select,
  car viewer, race start):
  - The worst frame has 0.65% of pixels differing by more than 8 (PSNR 38.9 dB); race frames
    are at 39–40 dB.
  - Before the region-repeat fix, race frames were 42–48% off.
- Work over those 5,300 frames:
  - 71,944 batches, 4.15 million primitives, 730 targets made.
  - 6,311 downloads (542 Mpx) and 143,473 uploads (3.5 Gpx).
  - 31,538 texture decodes, 4,085 direct target samples, 12,509 copies, 10,560 fetch batches.
- **Not exact yet** (the log says so once each):
  - The darken pass `Cd*FIX>>7` rounds where the GS floors (+1 or +2).
  - Z buffers live only on the GPU. GT4 copies the race Z buffer into a colour buffer once
    a frame (not used later in the frame we captured), reads it as a texture, and draws one
    target with two Z buffers.
- **The software path is unchanged:** the 7,200-frame `tools/regress.sh` run (GS=none) gives
  the same hashes as before Phase 4.
- **Not verified:** anything on the Vita (shader translation on the device, speed, memory).

### Hardware test 3 (2026-11-08 to 11-10): VPK 00.04 with `PS2_GS=hw`

First try (2026-11-08, 12:42): the vitaGL loading logo spun with no sound.
- The log said "vitaGL did not start", then SDL's GXM init failed.
- Cause: `vglInitExtended` returns whether it **lowered the resolution**
  (`res_fallback` in vgl.c), not whether it started. `window.cpp` read the normal `false` as a
  failure, switched to the software renderer, and SDL then tried to start GXM a second time.
- Fixed by ignoring the result.
- `ur0:data/libshacccg.suprx` is present (the check passed).

Second try (13:15, commit a4bd8f7): **the renderer runs on the Vita** and draws every frame.
The owner: faster, still laggy, rough sound, then a crash (C2-…) while loading into a race.
- `[hw] GLES2 renderer: SGX543MP4+ / OpenGL ES 2.0 VitaGL`; 64 MB of user RAM free after vitaGL
  took its share.
- Speed (the `[speed]` lines):
  - Boot and menus: 2.6–3.2 fps, about what 00.03 did while drawing only 1 frame in 60. The
    menus are bound by emulation, not drawing.
  - Car viewer: 0.5 fps (00.03: 2.2 fps drawing 1 frame in 60).
  - Car viewer work, over about 120 frames: 685 targets made, 1,600 downloads and 3,668 uploads
    (about 1 Mpx each way per frame, every pixel through the GS swizzle), 5,832 copies.
- Shaders: 26 built, **14 s in total (about 0.5 s each)**: a stutter at every new effect.
- Crash dump: a data abort inside SceGxm, called from `glClear` in `find_target` while a new
  target was being cleared.
  - Likely cause: vitaGL ran out of memory. It frees a deleted texture, framebuffer and depth
    buffer only 4 frames later.
  - The renderer was making about 6 targets a frame, each with its own GXM render target and
    depth buffer.
  - It also made 48 copies a frame through `glCopyTexSubImage2D`, which is a readback into a
    temporary buffer plus a texture upload, so each copy allocates two buffers the size of
    the target.

Changes for the third try:
- Targets are kept and reused. When another target draws over their pages, they hand their
  pixels to RAM and go stale; they are reloaded from RAM when drawn into again. The least
  recently used go beyond 8 Mpx.
- The decoded-texture cache is also capped at 8 Mtexels.
- Copies are drawn on the GPU into scratch framebuffers that only grow: no CPU wait, no
  temporary buffers.
- Downloads on the Vita read the texture memory directly.
- vitaGL is rebuilt with `HAVE_SHADER_CACHE=1`: shaders built once are kept in
  `ux0:data/shader_cache/GT4V00001`.
- vitaGL is also rebuilt with `LOG_ERRORS=1`. `host/vita.cpp` replaces `sceClibPrintf`, so
  vitaGL's messages (GL errors, failed allocations) land in log.txt, the first 300.
- `tools/build_vitagl.sh` now forces the hardfp SDK. The shell's `VITASDK` points at the
  softfp one, and the first rebuild came out softfp and did not link.

1. With the owner's OK, copy `engine/build/vita-gt4/eboot.bin` to `ux0:app/GT4V00001/`.
   An untouched `options.txt` switches itself to `PS2_GS=hw`.
2. The owner plays as in test 2 (title, menus, car viewer, a race) for a few minutes.
3. Read `ux0:data/gt4vita/log.txt`:
   - the `[window]` line: vitaGL started, or why not (`libshacccg.suprx` missing);
   - `[hw] shader compile failed` lines (the translator on the device);
   - the `[speed]` lines (fps, free memory);
   - the `[hw]` counter line once a minute (shader count and build time).

Third try and a retest (2026-11-10, same eboot md5 f54b6c37…): **crashed both times while
loading a race**.
- Menus ran at up to 5.2 fps, the car viewer at 0.4–0.6 fps.
- The log ends with vitaGL's own messages: `Failed to create a rendertarget of size 256x128 ...
  (SCE_GXM_ERROR_OUT_OF_RENDER_TARGETS)`, then `sceGxmBeginScene` failed with
  `SCE_GXM_ERROR_INVALID_POINTER`, and the app crashed.
- Cause:
  - vitaGL gives every framebuffer its own GXM render target the first time it is drawn into.
  - The Vita has only a few dozen of them; vitaGL itself plans on 47 for framebuffers when
    built with `SHARED_RENDERTARGETS`.
  - A deleted or resized framebuffer's render target is freed only when vitaGL's garbage
    collector runs, 4 presented frames later.
  - The renderer kept one framebuffer per target, and GT4 has 70 targets alive by the time a
    race starts (Linux replay of the same route).

### Changes for test 4 (VPK 00.05)

- **Targets are textures, framebuffers are lent** (`hw.cpp`, `Slot`, `target_fbo`):
  - Each target is a texture whose rows are rounded up to a power of two, so targets of one
    width share sizes. The GL coordinates use the texture's rows, RAM the target's own.
  - A target being drawn into borrows a framebuffer from a pool of at most 32 and keeps it
    until a target of the same size needs one and none is free.
  - Each framebuffer has its own depth buffer: vitaGL keeps depth with the framebuffer, not
    the renderbuffer. A target that lost its framebuffer keeps its pixels and starts with
    cleared depth, as a new target does.
  - The renderer counts every render target that may exist against 40: framebuffers, the 2
    scratch copies, the display, and those deleted or resized in the last 6 vblanks (the Vita
    presents once per vblank in both thread modes; the count advances on the render side, at
    `kVblank` or `gs::vblank`). Past that it skips a draw (logged once) instead of crashing.
  - A target that grows within its texture keeps it and loads only the new rows from RAM.
- **Three cores** (`host/window.cpp`, `host/vita.cpp`): the runtime's threaded mode, used on
  Linux since Phase 1, is now the Vita default.
  - The main thread runs the GS, vitaGL and input on core 0, emulation runs on core 1 and VU1
    on core 2.
  - Threads get 2 MB stacks; pthread's default is far smaller than the translated code needs.
  - The main loop calls `vglSwapBuffers` after each frame it presents.
  - The thread rings are 4 MB each on the Vita (32 MB on Linux).
  - An untouched 00.04 `options.txt` is replaced by the new default. `PS2_ONE_THREAD=1`
    brings back the single thread.
- **Wake-up fix in `gs/queue.cpp`**: without futexes (the Vita, macOS) a consumer waits on a
  condition variable, but `Ring::post` woke it with `atomic::notify_all`. So the VU1 and GS
  threads slept until their timeouts (50 ms and 4 ms) whenever work arrived while they were
  idle. Posts now wake the condition variable.

Verified on Linux (headless Mesa GLES2, the test-3 race route, 5,300 frames, one thread):
- All 88 snapshots are byte-identical to the 00.04 renderer except one. In that one, 2
  colour values differ by 1, in one spot: rounding from the new texture heights.
- The renderer counters are unchanged: 71 targets made, 6,311 downloads, 143,473 uploads.
- At most 32 framebuffers (lent 75 times) and 36 render targets counted; no draw skipped.
- That route draws only 2 frames in 60 (`PS2_DRAW_EVERY=60`), which hides how fast targets
  come and go. The same route drawing every frame, as the Vita does:
  - First try: 197,120 draws skipped. The deleted-framebuffer count advanced only when a frame
    was shown, and headless runs show one only per snapshot. It now advances per vblank.
  - Then: 32 framebuffers lent 2,352 times and resized 4 times, at most 35 render targets
    counted, **no draw skipped**.
  - Snapshots every 300 frames against the software GS (`PS2_DRAW_EVERY=60`, so complete at
    those frames): menus 52–59 dB, garage and race 39.5–42.8 dB, as before. Frames 300, 1200
    and 4200 differ more: they catch fades at another step.
  - Per frame, that route costs the renderer about 35 downloads (3 Mpx), 29 uploads (0.9 Mpx)
    and 1.8 M decoded texels. That GPU-to-RAM traffic is what costs the most on the Vita (the
    0.5 fps car viewer); it is the next thing to cut.
- Threaded mode on Linux (`SDL_VIDEODRIVER=dummy`, SDL's CPU copy of each frame): runs into
  the race (4,500 frames) without a hang.
- The condition-variable wait path, forced on for one Linux build: same speed and the same
  state hashes at frames 500–2000 as the futex path.

### Hardware test 5 (2026-11-10): VPK 00.05, eboot md5 5e8003b2…

**Crashed at the start** (frame 55, in the boot logos). The one `[speed]` line before it read
10.9 fps (00.04: about 3 there), with the GS thread "idle 176%".
- The dump: the main thread (GS, vitaGL) died in newlib `_free_r`, freeing a `std::function`
  in `render_pending`. So the heap was already corrupted.
- Cause: `__gthread_active_p` in the eboot is `movw/movt r0, #0`. libgcc and libstdc++ decide
  whether threads exist through a weak reference to `pthread_cancel`, and the static link
  left it at 0. As a result:
  - emulated TLS (`__emutls_get_address`) keeps one copy for all threads;
  - `std::mutex` locks nothing.
- So `thread_local Role g_role` (`gs/queue.cpp`) was shared. When the main thread set Render,
  the emulation thread also posted straight into the render ring, while the VU thread was
  forwarding into it. Two producers on a one-producer ring corrupted it, then the heap.
  - The "idle 176%" is the same bug: the other threads' waits were counted as the GS
    thread's.
- `pthread_once` and the `pthread_cond_*` functions behind `std::condition_variable` were weak
  and undefined too (address 0).
- Fix (`engine/CMakeLists.txt`, Vita only): `--undefined=` for `pthread_cancel`,
  `pthread_once` and the five `pthread_cond_*` functions. In the new eboot
  `__gthread_active_p` loads `pthread_cancel`'s address, and no weak pthread reference is left
  but `_pthread_stack_default_user` (an optional setting).
- Not testable on Linux: glibc has no such weak-reference split.

### Hardware test 6 (2026-11-10): eboot md5 21a47406… (threads linked properly)

**It runs on three cores**: no crash, but the owner reported 2 fps in the menu and then a
freeze.
- Boot logos: **16–28 fps** (00.04: about 3).
- From frame 731: 2.0 fps, with the render thread never idle (`gs 0%`) while emulation and
  VU1 wait about half the time. So the render thread is the bottleneck there. On the Linux
  replay those frames are the opening movie (IPU), which the GS gets as a full-screen image
  transfer every frame.
- The log stops at frame 819, with no dump: a hang, not a crash. It gives no clue where.

Changes for test 7 (diagnosis first):
- Without futexes, `queue::wait` and `queue::notify` now use one mutex and condition
  variable, not libstdc++'s `atomic::wait` pool (one suspect less for the hang). Linux with
  that path forced on: same hashes and speed.
- Each wait names itself. A watchdog thread (Vita) logs `[stall]` with what each thread waits
  on, and whether each ring has work, once frames have stopped for 8 s.
- Every 30 s the log gets the render thread's time per message type (`[gs]`: GIF packets,
  present, downloads) and per renderer stage (`[hw]`: draw, texture decode, upload, download,
  GPU wait, present).

### Hardware test 7 (2026-11-10): eboot ff0309ff… (watchdog and timings)

- Menus at 0.1–2 fps, then a **hang** at frame 1586. The watchdog caught it: emulation waits
  for space in the VU ring, VU waits for space in the render ring although its counter had
  moved (seen 1276825, now 1278006), and the render thread waits for work in an empty ring.
  So a wakeup was lost. The render thread's 4 ms timed waits also lasted minutes.
  Conclusion: the Vita's pthread condition variables are not reliable here.
- Per 60 s in the menus: GIF packets 42.7 s, draw 30.8 s (texture decode 5.4 s), download
  about 32 s, upload 2.5 s, GPU wait 1.9 s. The render thread is the bottleneck, and
  downloads (GL → GS memory) are most of it.

Changes for test 8:
- `queue.cpp`: without futexes, every wait now polls its counter every 100 µs
  (`sceKernelDelayThread` on the Vita), and `notify` does nothing. No condition variables
  are left in the queue. Linux with the portable path forced on gives identical state
  hashes.
- `hw.cpp` counts downloads by reason (`[hw] downloads since last:`). On the full-draw
  race replay (Linux, whole run) textures caused 11.4 Gpx (486 s) and CLUTs 3.1 Gpx (140 s)
  of 15.8 Gpx; overlap, CPU writes and the rest are small.
- **Partial downloads**: `Target::dirty` is now a bit per row of pages (64 at most). A
  draw marks the page rows its bounding box covers inside the scissor. Texture, CLUT and
  CPU reads and writes download only the dirty page rows that hold the bytes they need
  (`rows_in`). Overlap, eviction and growth still download everything.
  - Full-draw race replay: all 18 frames byte-identical to the previous build. Downloads
    fell from 15.8 to 5.8 Gpx (textures 11.4 → 2.6 Gpx), and their time from 687 s to 343 s.

### Hardware test 8 (2026-11-10): eboot 745dc21f… (polling waits, partial downloads)

- No hang. The owner quit twice in the opening movie (frames 554 and 871); it never reached
  the menus. No crash dump.
- Movie (frames 660–870): 1.8–2 fps, render thread never idle. Per 30 s: texture decode
  13.9 s and about 15 s more in GIF packets (mostly the image transfers of the decoded
  frames, through `write_pixel`). There are about 900 texture decodes (104 Mtexels) per
  30 s: about 134 ns per texel.
- Sound crackles: audio is made at game speed, so at 2 fps there are gaps. It will improve
  only with speed.

Changes for test 9:
- `gs.cpp`: `read_row` / `write_row` do a run of pixels in one row with the format switch
  and the page address once per page instead of per pixel (Cortex-A9 has no hardware
  divide). Image transfers (`feed_image`, all but 24-bit), texture decode, target uploads
  and downloads use them. Texture decode also converts the row with the format decided
  once (`texels`).
- `ipu.cpp`: the bit reader loads 8 bytes at once when it can, and the IDCT leaves zero
  coefficients out of its sums. Same doubles in the same order, so the results are
  identical.
- Checked: `tools/regress.sh` (GS none, 7200 frames through boot, movie, menus and the
  start of a race) gives hashes identical to the build before (IPU output and image
  transfers land in the hashed memory).
- Full-draw race replay: all 17 frames byte-identical to the build before.

### Hardware test 9 (2026-11-10): eboot 0ff18bbb… (row reads and writes, faster IPU)

- Owner: "1-2 fps better", the race "more like 0.9 fps" (was about 0.2). No crash, no hang.
- Opening movie: 4–5 fps (was 1.8–2). The emulation thread is now never idle there.
- Menu with the car model (frames 1366–1678): 0.7–1.3 fps; race (2032+): 0.5 fps. The render
  thread is busy all the time in both. Per 30 s in the menu: draw 21–25 s (texture decode
  2.5–5, download 4.5–6.7, upload 1–2.6, GPU wait 1.4–2), and 7–10 s more of GIF packets
  outside draw. In the race: texture decode 17.5 s, download 13 s.
- The owner noticed the overall CPU load is low (about 24%) at 1 fps: one thread (render)
  is maxed while the others wait for it.

Changes for test 10 and 11:
- **Region-clamped textures** (`wms`/`wmt` 2) decode and keep only MINU..MAXU,
  MINV..MAXV in a smaller GL texture at an offset (part of the cache key). The opening
  movie draws a 1024×256 texture with a 640×224 region, twice per frame: 45% fewer texels.
  Movie frames are identical. On the race replay one menu frame (1200) has 10 near-black
  pixels one step off (bilinear rounding with the new texture size); the rest are identical.
- **Texture fingerprints**: when a cached texture's pages changed, a 64-bit hash of its
  bytes (xxHash64's round) is compared before decoding again. It is skipped when the span
  is more than twice the texture's own bytes. Menu replay: 24357 decodes → 8326 (16031
  re-sent unchanged), with identical frames.
- The texture cache's entry limit is now `PS2_TEXTURE_ENTRIES` (768). 4096 changed
  nothing on the race (213149 vs 213122 decodes to frame 4400): decodes there come from
  changed pages, not eviction.
- More timers: draw now shows target copies, GL draw calls and framebuffer binding; GIF
  packets show image transfers, local copies and CLUT loads. Decodes are split into new
  entries and re-sent unchanged.
- Full-draw race replay with all of this (eboot 76d225b0… is the same source): all 17
  frames identical to the region build.
- Test 11 log (movie only, frame 812): 4–5 fps, render thread idle 30–40%; image
  transfers are 9.8 s of 17.4 s of GIF packets per 30 s. Emulation thread is the limit.

### Hardware test 12 (2026-11-11): eboot 76d225b0… (one launch: movie, menus, car screens, race)

| Part | fps | Limit |
|---|---|---|
| Movie | 4–5 | emulation thread |
| Menus | 3.5–4 | emulation thread |
| Car screens | 1.3–1.8 | render: target copies 7.8 s, GL draw calls 9.5 s per 30 s |
| Race | 0.5–0.6 | render: downloads 12.7 s (CLUT 5.1, texture 6.0; GPU wait 5 s), texture decode 8.3 s, upload 2.7 s |

- Race: about 1,300 CLUT downloads per 30 s of about 20 kpx each: a full 640-wide page row
  for a 16×16 CLUT. About 15.7k texture decodes per 30 s, nearly all new cache entries:
  the 8×32 PSMT8 texture drawn 560 times per frame with 560 different CLUTs (Linux texlog
  at frame 4800; no CLUT repeats between frames).
- `CLUT loads` in the `[gs]` line includes the batch flush that `before_read` does, so it
  overlaps draw time.

Changes for test 13 (eboot d73fb031…):
- **Dirty pages, not rows**: `Target::cols[row]` holds the dirty page columns of each row of
  pages; draws mark the pages their bounding box covers, and downloads take only the
  dirty pages the read touches (`pages_in`, `dirty_in`, `mark_dirty`).
- Race replay: all 17 frames identical. CLUT download pixels fell 1418.7 → 155.7 Mpx, but
  downloads rose from about 189k to 282k (CPU write 25.7k → 47.4k, texture 77k → 143k):
  pages left dirty next to a read get their own download later. On Linux every
  glReadPixels syncs, so download time rose (261 → 319 s). On the Vita a download waits
  for the GPU only after a draw, so the hardware test decides.
- glTexImage2D is 95 s of 136 s of texture decode on Linux.

## Phase 3: Vita bring-up (done 2026-11-07)

Goal: boots on the Vita, reads the owner's ISO from ux0:, reaches the menus with a minimal
renderer and logs to ux0:data. Decided at the start (the owner said "continue" after the
Phase 2 report, which recommended it): the Vita makes `core.elf` from the ISO itself.

### What exists (commit a9cdd40)

- `tools/build.sh vita` → `engine/build/vita-gt4/GT4Vita.vpk` (21 MB; TITLE_ID GT4V00001;
  `ATTRIBUTE2=12` for the extended memory budget; placeholder LiveArea art made by
  `tools/make_livearea.sh`, no game artwork). After a runtime-only change it rebuilds in
  about 3 minutes; the translated code is only recompiled when a `ps2/*.hpp` header changes.
- The app is the shared SDL2 frontend (`host/window.cpp`) plus `host/vita.cpp`. Everything
  lives in `ux0:data/gt4vita/`:
  - `log.txt`: everything the runner prints, line-buffered, rewritten at each launch. A
    `[speed]` line every 5 s gives the emulated frame, fps and free memory.
  - `options.txt`: `KEY=VALUE` lines set the `PS2_*` switches, lines starting with `-` are
    runner arguments. A default is written at the first launch: one thread, software GS
    with `PS2_DRAW_EVERY=60`.
  - While `card.ps2` does not exist, the app adds the press schedule from a blank card to
    the title menu (below). A card with the save skips those dialogs, so the presses would
    land on other screens; from the second launch the pad is the owner's.
  - `gt4.iso` (the owner copies it; `GT4_ISO=` in options.txt to use another path),
    `core.elf` (made from the disc's CORE.GT4 at the first launch), `card.ps2`.
  - On a FAT32 card (no file of 4 GB or more) the ISO is split into `gt4.iso.0`,
    `gt4.iso.1`, ... (`split -b 2G -d -a 1 gt4.iso gt4.iso.`). `disc::open` reads the parts
    as one image when `gt4.iso` itself is missing and logs `[disc] ... is split into N parts`.
  - ARM 444 MHz, newlib heap 128 MB, main thread stack 1 MB. Idle timers are reset every
    5 s so an unattended run does not dim or suspend.
- `--extract-core` (any platform) writes `<elf>` from the disc's CORE.GT4 if it is missing.
  The C++ port of `gt4_core.py` gives a byte-identical file (6,123,004 bytes).
- `PS2_DRAW_EVERY=n`: rasterize only the two frames before every nth vblank and present only
  those, so the software GS costs about 2/n of its full price. Checked on Linux against
  WebGPU frames (identical screens at the same frames; the movie renders too).
- The guest's argv[0] is now the program's bare name: a `ux0:` path looked like a PS2 device
  to `ps2::boot`. Same result on Linux (regression unchanged).

### Verified on Linux, not yet on the Vita

- Regression unchanged by all Phase 3 code (72/72 checkpoints), also with the ISO read as
  six 999,999,999-byte parts (not sector-aligned, so many reads cross a part boundary).
- The Vita's default press schedule reaches the title menu (Arcade Mode / Gran Turismo
  Mode) from about frame 4100: 300 start, then cross at 600, 760, 840, 960, 1150, 1350,
  1500, 1750, 2000, 2250, 2500, 2700, 2900, 3100, 3300, 3820, 3940 (Start), 4060 (skips the
  opening movie), with left at 720 and right at 800 and 1450.
- Boot to title on this PC: 17.5 ms/frame with `PS2_GS=none`, 21.8 ms/frame with the
  snapshot renderer (`cpu` + `DRAW_EVERY=60`).
- Memory on 32-bit Linux (closest to the Vita): peak resident 88 MB, data 53 MB of which
  40.5 MB is the static guest memory. The runtime's heap use is about 13 MB.

**Estimate, not a measurement:** at 15–25× slower than this PC, the Vita needs 0.3–0.55 s per
frame on the way to the title: a snapshot every 20–33 s and 25–40 minutes to the menu.

### First hardware test (owner)

1. Free 5.5 GB on ux0:. The owner's card is FAT32, so the ISO goes in as three parts.
2. With VitaShell (USB mode or FTP): create `ux0:data/gt4vita/`, copy the ISO there as
   `gt4.iso` (exFAT) or as the split parts `gt4.iso.0/.1/.2` (FAT32), copy `GT4Vita.vpk` to
   `ux0:Homebrew/` and install it (X on the file). Done for the owner on 2026-11-07 over USB:
   the VPK was read back identical, and the parts were checked by SHA-256 after test 1.
3. Start GT4Vita from LiveArea with the charger connected and leave it. Snapshots should
   follow the Sony logo, name entry ("L"), card dialogs and the introduction, then the
   title menu. At the menu, try the D-pad and X (hold each for about a second).
4. Send back `ux0:data/gt4vita/log.txt`, any `ux0:data/psp2core-*.psp2dmp` from that day,
   a photo of the screen, and any error code the Vita shows.

What the log answers: whether the 46 MB executable loads at all (`[vita] GT4Vita start` line
with free memory), whether 64-bit disc reads work (`[disc] ... layer 1 at 1317040`), CORE
extraction (`[core] CORE.GT4: 2 segments`), and the real speed (`[speed]` lines).

### Hardware test 1 (2026-11-07, owner's Vita, FAT32 256 GB card, VitaGrafix plugin loaded)

- **Launch 1 crashed** (C2 error; data abort). It wrote options.txt, made `core.elf` from the
  ISO in about 2 s (6,123,004 bytes, identical to the PC's), then faulted in `strlen` under
  `fprintf` in `extract_gt4_core`. Cause: the Vita's newlib has no C99 length modifiers.
  It printed `%zu` as the text "zu" and skipped the argument, so the following `%s` read
  the entry address as a string. The log shows the same thing harmlessly ("split into zu
  parts"). Fixed: every `%zu` in Vita-built code is now `%llu` with a cast (`ll` works),
  and `tools/build.sh vita` refuses `z`/`j`/`t`/`hh` formats. Found from
  `ux0:data/psp2core-*.psp2dmp` with a small standard-library reader of the dump
  (layout from xyzz/vita-parse-core) plus `arm-vita-eabi-addr2line`.
- **Launch 2 ran:** boot, Sony screens, name entry, card format and save, introduction and
  opening movie, all through the press schedule, with sound. The log reached frame 4043
  (title menu) after **580 s** and ran on to frame 4654 (12.3 min in all).
- Memory: 147.0 MB user memory free at start (after 46 MB code, 40.8 MB bss, 128 MB heap),
  134 MB free while running, flat. CDRAM 112 MB free.
- Speed (measured, `[speed]` every 5 s): 3–12 emulated fps on the way to the title, mostly
  4–10; **about 3.5 fps at the title menu** (2.3–3.8), including the snapshot every 60
  frames. Average to the title: 143 ms per frame, 6.6× this PC (21.8 ms), against my
  15–25× estimate. The windows that hold a snapshot run at about half the rate of the
  others, so one software-GS frame costs very roughly 1–1.5 s on the Vita.
- Owner: "very laggy, sound works but very rough"; "0fps but loads and somehow made a
  save". The save is the press schedule's card format and system data. Sound plays at
  game speed (6–20% of real time), so it comes in bursts.
- Read back from the card after the run: the three ISO parts together give the ISO's
  SHA-256 (`e4d22e96…`), and the Vita's `core.elf` has the PC's MD5.
- The `CPU`, `GPU` and `RAM` fields of the `[speed]` line are meaningless on the Vita (no
  getrusage); `free` is the real figure.

### Hardware test 2 (2026-11-07, card with the save, owner pressing the buttons)

- New build (91b8e44): no crash, `[disc] ... split into 3 parts, 146 files`. The log says
  `ARM 500 MHz`: an overclock plugin on the owner's Vita overrides our 444 MHz request.
- The owner pressed X every few seconds from about 3 minutes in, as asked. 34 minutes
  logged, up to frame 5296. No crash, memory flat (134 MB free).
- **Input works**, shown by replaying the owner's `card.ps2` on Linux. With no presses
  the opening movie plays on past frame 5400. With X every 34 frames from frame 913, the
  screens change at the same frames where the Vita's speed changes. Movie skipped and GT
  logo loading at 1000–1110 (Vita: jumps to 13–15 fps). Title and Arcade car selection
  at 1140–1320 (3.4 fps). Then the 3D Ford Ka car viewer from 1320 (2.2 fps for 19 min).
  Continuing the replay with more presses from 3860 gives colour, driving options,
  loading Nürburgring Nordschleife and a race. The Vita's matching steady 1 fps from frame
  4944 fits a race, but the owner's exact press frames are unknown.
- Measured speed, emulated frames per second (full speed is 60):

  | Screen | Vita (500 MHz, snapshot every 60) | PC, `GS=none`, one thread | Vita/PC |
  |---|---|---|---|
  | Boot to title, first run | 7.0 average (143 ms) | 21.8 ms (cpu + DRAW_EVERY=60) | 6.6× |
  | Title menu | 3.4–3.5 | | |
  | 3D car viewer (Ford Ka) | 2.2 (about 440 ms) | 51.3 ms | about 8.6× |
  | Race (probably) | about 1.0 (about 1000 ms) | 49.5 ms (frames 4980–5280 of the replay) | about 20× |

  In the race, a 5-second window with a snapshot holds a single frame. So the two
  software-GS frames cost several seconds, and the frames without drawing still take
  about 1 s each. That cost is CPU (EE, VU1, IOP and runtime), not drawing.

### Phase 3 end report

- **Works on hardware:** the VPK installs and runs. It makes `core.elf` from the owner's
  ISO and reads the ISO split across three files on a FAT32 card. Boot, memory card
  format and save, movie, menus, the 3D car viewer and (very probably) a race all run.
  Input works, sound plays, the log goes to ux0:data, and no crash after the fix. Memory
  is not a concern: 134 MB stays free.
- **Does not work well:** speed. Menus run at about 6% of full speed, the car viewer at
  about 4%, a race at about 1.7%. The screen shows one picture per emulated second, so
  it looks frozen, and sound comes in bursts.
- **What the next phases can and cannot fix (estimate, not a measurement):**
  - A GXM renderer (Phase 4) shows every frame and removes the software-GS cost, which
    is about half the time in menus. It does not touch the CPU cost that dominates races.
  - Phase 5 levers: NEON for the scalarized VU1 code, the runtime's threaded mode across
    the Vita's three app cores, compiler work.
  - Even if those gave 5–10×, races would reach roughly 5–10 fps and menus perhaps
    20–30 fps. Full-speed races on the Vita look out of reach for the recomp approach.
    That needs the native-code route (decomp plus native renderer) named in Phase 0.
- **Go/no-go:** Phase 3 is a go: its goals are met. Phase 4 is a conditional go: worth it
  for a watchable, slow game with smooth pictures, but not on its own a path to playable
  races. The owner decides.

## Phase 2: portability (`engine/` = ps2-web-recomp `e026b9713240` + GT4Vita commits)

The base now lives in the repo. `engine/` is upstream's tree unchanged in commit 6e40385
(minus `docs/media/`, which is GT4 footage), and every later change is a GT4Vita commit on
top (`git log -- engine/`). Game inputs and outputs are gitignored by `engine/.gitignore`:
`engine/games/gt4` (core.elf, disc/, vu1/ recordings, disc.iso symlink, copied from the
Phase 1 run), `engine/generated/gt4` and `engine/build/`. `upstream/ps2-web-recomp` stays
untouched as the Phase 1 reference build.

How to build and check (all targets read the same generated C++):
- `tools/build.sh <linux|i386|gcc|vita>` translates `core.elf` and the VU1 recordings, then
  builds `engine/build/{native,i386,gcc,vita}-gt4/ps2run`. For `vita` it also runs
  `vita-elf-create` and `vita-make-fself` (→ `eboot.bin`).
- `tools/regress.sh <ps2run> <out.txt>` boots a blank card through the Phase 1 race input
  schedule to frame 7200 (name entry, card format, opening movie, menus, about 10 s of race)
  and records hashes of EE, IOP and SPU2 RAM, GS memory and VU0/VU1 data memory every 100
  frames (`PS2_HASH_EVERY`), plus final RAM and the memory card. `GS=none` (default) skips
  rasterizing; `GS=cpu` uses the software rasterizer and also hashes the displayed frames.
  Compare two outputs with `diff`.

### What changed in engine/

- **Platform layer (D6).** The runtime already talked to its host through a small API
  (`ps2/system.hpp`: pad state, audio sink, frame output, vblank hook), and the Linux host
  `host/window.cpp` is plain SDL2 (window, keyboard and game controllers, audio queue,
  frame pacing). vitasdk-hardfp has SDL2, so input, audio and pacing need no new layer.
  What the runtime itself took from the OS is now in `ps2/platform.hpp`:
  - a read-only file with 64-bit offsets for the disc: `platform/posix.cpp` (open/pread with
    `_FILE_OFFSET_BITS=64`) and `platform/vita.cpp` (sceIoOpen/sceIoPread, 64-bit SceOff);
  - the wall clock for the PS2 RTC, with `PS2_RTC=<seconds>` to fix it.
  Monotonic timing stays `std::chrono::steady_clock` and threads stay `std::thread`. The
  GS/VU queues use a futex on Linux and C++20 `std::atomic::wait` elsewhere (upstream code).
- **32-bit bug fixed.** `disc.cpp` read the ISO with `fseeko(off_t)`. `off_t` is 32-bit on
  newlib ARM (the Vita) and on 32-bit Linux, and GT4's layer 1 starts at sector 1,317,040
  (2.6 GB in), so half the disc was out of reach there. `posix.cpp` static-asserts a
  64-bit `off_t`; that assert fired for the Vita target, hence its own file.
- **Clang-only builtins** in `vu_ops.hpp` (`__builtin_elementwise_min`,
  `__builtin_reduce_or`) replaced with vector-extension code GCC also accepts.
- **CMake:** `PS2_WGPU` and `PS2_WINDOW` options; the sampling profiler only on 64-bit x86
  Linux; `Threads::Threads` linked explicitly (only wgpu pulled pthread in before).
- `host/window.cpp`: no `getrusage` on the Vita (title CPU figure only).
- **Determinism.** The only wall-clock input to the emulation was the RTC (CDVD
  `sceCdReadClock` and the cdvdfsv RPC), which ends up in save timestamps. With `PS2_RTC`
  fixed, headless runs repeat bit for bit.
- `PS2_GS=none`: no rasterizing, everything else kept (GS registers, image transfers, CLUT
  loads, local copies). It is the fast regression mode and a stub renderer for bring-up.

### Verified (this machine)

| Check | Result |
|---|---|
| Upstream, software GS, run twice | 72/72 frame hashes and cycle count identical; final RAM and card differ (host clock in save timestamps) |
| engine/ x86-64 clang, `GS=none`, run twice | identical (all hashes, RAM, card) |
| engine/ x86-64 clang vs **unchanged upstream**, software GS | **all 72 frames identical**, same cycle count |
| engine/ **i386** clang (`-m32 -msse2 -mfpmath=sse`, no wgpu or SDL) vs x86-64 | **identical**: all 72 checkpoints incl. VU0/VU1, RAM, card |
| engine/ x86-64 **GCC 16.2** vs clang | **identical**: all 72 checkpoints incl. VU0/VU1, RAM, card |
| engine/ Linux windowed (threads, WebGPU, SDL audio) | runs: 60 fps in boot/menus, audio queue steady at about 85 ms |
| **Full Vita build**: runtime + 336 generated units + `host/main.cpp`, vitasdk GCC 15.2 | **builds and links**, 0 errors; `vita-elf-create` and `vita-make-fself` accept it. **Not run** (Phase 3) |
| SDL2 frontend (`host/window.cpp`) linked for the Vita with SDL2/vitaGL/Sce stubs | **links**; `vita-elf-create` accepts it. Not run |
| `std::thread`, `std::atomic::wait`, steady_clock, fstream, `<filesystem>` on vitasdk | link (small test program). Not run |

`GS=none` vs `GS=cpu` on the same build: EE/IOP/SPU2 state is identical through frame
5600 and differs from frame 5700, around race start. **The game reads rendered pixels
back** (in this runtime the only GS-to-EE data path is `gs::read_image`: VIF1 reverse DMA
and BUSDIR reads). A stub renderer therefore changes game state from there on, and the
real renderer must support readback. `GS=none` stays valid for comparing two builds,
since both run the same stub.

### Measured (i5-8250U; the machine was running 8–10 jobs during most of these)

| What | Value |
|---|---|
| x86-64 clang build (WebGPU + SDL2), -j5 | 23:40, 6,173 CPU-s; text 60.7 MB (incl. wgpu) |
| i386 clang build, headless, -j4 | 21:05, 4,723 CPU-s; text 45.4 MB, bss 40.5 MB |
| x86-64 GCC 16 build, headless, -O3, -j2 | 1:42:00, 11,571 CPU-s; text 54.4 MB |
| **Vita build**, GCC 15.2 `-O2 -fno-schedule-insns -fno-gcse`, -j5 | **2:08:12, 36,505 CPU-s (10.1 CPU-hours)**; 336 units |
| Vita ELF | **text 44.9 MB** (one R+X segment at 0x81000000), data 5 KB, **bss 40.8 MB**; 757 long-branch stubs (Thumb-2 B.W reaches ±16 MB); `.velf` 80 MB; `eboot.bin` 21 MB (compressed fself, 86 s to make) |
| x86-64 bss | 108 MB, of which 64 MB is the sampling profiler's tables (not in other builds) |
| Software GS, headless, car selection | **124.7 ms/frame** vs 10.1 ms with WebGPU; 88% of samples in `gs::raster`, `read_pixel`, `write_pixel` |
| `tools/regress.sh` | `GS=none` 390–530 s, `GS=cpu` 5,702 s (both under load) |

### Findings that shape Phase 3 and later

- **The software GS is not a Vita renderer**, only a correctness reference. At 125 ms/frame
  on x86 (per-pixel swizzled VRAM access) it would cost seconds per frame on an A9. Phase 3
  bring-up should run with `PS2_GS=none` plus a cheap view of the display buffer (FMV and 2D
  uploads still land in GS memory). Phase 4 needs the native GXM renderer, with readback.
- **GCC and giant functions.** Each generated unit is one function covering 16 KiB of guest
  code (about 5,000 lines, 700 labels). GCC 15 ARM at `-O2` on one 280 KB unit: 292 s and
  249 MB (loaded machine). `-ftime-report`: first-pass scheduling 36%, RTL PRE 14%.
  `-O2 -fno-schedule-insns -fno-gcse`: 125 s with the same code size (136,934 vs 138,078
  bytes). `-O1`: 80 s, 3% larger. Runtime effect of those flags: unmeasured (hardware).
  The recompiler's unit size is a constant (`unit_bits = 14` in `recomp/codegen.hpp`) if
  smaller functions are ever needed. A full ARM rebuild takes about 2 hours here; headers
  the generated code includes (`ps2/*.hpp`) trigger one, runtime `.cpp` changes do not.
- **ARM code size ≈ x86-64 for EE code** (Thumb-2 138 KB vs 169 KB and 169 KB vs 169 KB for
  two units; whole binary 44.9 MB vs 45.4 MB i386).
- **VU1 AOT code is scalarized on ARM.** GCC maps vector-extension float math to NEON only
  under `-funsafe-math-optimizations` (NEON is not IEEE: it flushes denormals). vu1_003 has
  5,752 scalar VFP `.f32` ops and no NEON q-register float ops; 677 KB vs 418 KB on x86-64;
  668 s and 553 MB to compile. VU1 was 30% of a race frame in Phase 1. Fix in Phase 5: NEON
  intrinsics in `vu_ops.hpp` (the VU flushes denormals too, and `vfix` already does).
- **`char` is signed** on arm-vita-eabi (`CHAR_MIN` = -128), the same as on x86, so no
  signedness class of bugs. Target defaults: `armv7-a+simd`, Thumb-2, hard float, NEON,
  tuned for Cortex-A9.
- The runner needs `core.elf` (the decrypted CORE.GT4) at runtime for its data sections.
  On the Vita, either the owner makes it on a PC with `scripts/gt4_core.py`, or the runtime
  decrypts CORE.GT4 from the ISO itself. The second keeps "only your own ISO" literally true.
- A Vita app has no environment: the many `PS2_*` getenv switches need a config file (e.g.
  `ux0:data/gt4vita/options.txt`, loaded with `setenv` at startup).
- vurecomp rewrites its outputs unconditionally; `tools/build.sh` only runs it when the
  recordings change, otherwise each build recompiles the 7 VU1 units (11 min for vu1_003
  on ARM).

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
| [Rinnegatamante/vitaGL](https://github.com/Rinnegatamante/vitaGL) | `2bdbe895ddc6` (the commit the hardfp SDK ships) | LGPL-3.0 | OpenGL on GXM for the Vita | Linked into the VPK (static, unmodified source). Rebuilt with `STORE_DEPTH_STENCIL=1` by `tools/build_vitagl.sh`. The LGPL's relinking terms apply when a binary is shared; the VPK is personal use only (D3). |
| [matt-pulsipher/GT3-revisited](https://github.com/matt-pulsipher/GT3-revisited) | `9214e88450fd` (11-06) | MIT | Clean reimplementation of the GT3 engine (about 150k lines), reads the disc at runtime | Full game playable on Windows, macOS, Linux, Android (arm64), iOS and Quest. Reference for structure only (GT3 formats ≠ GT4). |

### Hardware test 14 (2026-11-11): eboot f044c914… (per-page downloads, vitaGL e1473ff)

Test 13's eboot (d73fb031…) never ran; 14 adds the vitaGL update to it.

| Part | fps | Limit |
|---|---|---|
| Movie | 4–5 | emulation thread |
| Car screens | 0.8–1.7 (mostly 1.1) | render: target copies 13.0 s of 21.4 s draw; download 5.4 s; upload 2.0 s |
| Race | 0.6 (test 12: 0.5) | render: texture decode 12.2 s (21.9k new entries, 129 Mtexels), downloads 10.4 s (CLUT 3.7, texture 4.4; GPU wait 6.7 s), upload 3.3 s |

- vitaGL e1473ff runs: no crash, no shader errors (only "unreferenced local" warnings).
  Pinned in `tools/build_vitagl.sh` (914f458).
- Per-page downloads: race CLUT downloads went from 26.3 Mpx to 3.6 Mpx. But the count of
  downloads per stats line rose from about 2,900 to 5,600, and each one after a draw waits
  for the GPU.
- Reading texture memory runs at about 20 MB/s (the overlap downloads: 7.7 Mpx in 1.5 s),
  so it is uncached. A sync costs about 1.7 ms (CLUT downloads: 2.1 ms each for one
  2 kpx page).
- Once, before the race, vitaGL ran short of mapped memory: a 4 MB allocation needed 4
  garbage-collection cycles. Nothing failed.

Changes for test 15:
- **Palettes on the GPU**: an indexed texture (PSMT8/8H/4/4HL/4HH) is decoded once, as
  CLUT indices in red, with the CLUT left out of the cache key. Each distinct palette, in
  the colours `texel()` gives (16-bit CLUTs expanded with TA0/TA1/AEM), gets a row of a
  256×1024 RGBA texture (`g_palettes`). Rows are looked up by fingerprint plus memcmp and
  handed out in order; before reuse they wait for the GPU. The shader looks the index up
  in the row. When filtered, it looks up four texels and blends them, since GL would blend
  indices; region repeat (wrap mode 3) stays on the CPU. On the Vita, rows are written
  straight into the texture memory.
- **Deferred per-page uploads**: CPU writes mark the target pages they touch
  (`Target::need`, `need_cols`). Those pages go to GL when the target is next drawn into,
  displayed or sampled directly (`upload_needed`). Many writes then cost one GPU wait, and
  only written pages are sent. This also fixes a latent bug from per-page downloads: an
  upload of whole rows could overwrite GPU drawing in the row's other pages before it
  reached RAM.
- **Shared read copies**: a draw that reads its own frame (fetch, DATE) reuses
  `g_scratch[0]` when nothing was drawn or uploaded over the pixels it reads since the
  copy. A new copy takes the whole scissor area so later draws can share it. Each copy
  makes vitaGL switch render targets, which waits for the GPU.
- Vita downloads copy each row out of texture memory in one block before converting it,
  and uploads build each row in cached memory and store it in one block.
- The stats show why textures were downloaded instead of sampled in place, by format.
- Full-draw race replay (Linux, 17 frames against the test 13 run):
  - Palettes, unfiltered only: all frames identical. Decodes 807,506 → 264,416, new
    entries 741,011 → 7,774, decode time 136 → 53 s.
  - Plus deferred uploads and shared copies: all frames identical. Uploads 151,216 →
    29,559 (4.76 → 2.21 Gpx); copies 372,027 → 183,994, with 188,033 draws sharing one.
  - Plus filtered palettes (eboot 51d576fa…, copied for test 15): 1,826,773 palette draws
    (627,131 palettes), 247,400 decodes. Frames are within 1–2 levels except isolated
    pixels on fine high-contrast textures (the chain-link fence: up to 68 in a few
    pixels). The shader blends with float weights; GL's filter rounds its weights
    coarser. PSNR is 55.6–84.9 dB.
  - Texture downloads, why not sampled in place: PSMT8 from 32-bit targets 131,393; PSMCT32
    with another buffer width 10,466; PSMT4HH 969. Next: read GPU-drawn PSMT8 from its
    32-bit target in the shader, without a download.

### Hardware test 15 (2026-11-11): eboot 51d576fa… (palettes, deferred uploads, shared copies)

The owner stopped at the car screen (frame 1124); no race data.

| Part | fps | Notes |
|---|---|---|
| Movie | 4–5 | as before |
| Menus | 3.5–5 | as before (emulation thread) |
| Car screen | 0.8–1.9 (mostly 1.0) | interval: copies 590 made + 516 shared, 8.1 s (test 14: 13.0 s); upload 4.5 s; download 3.3 s |

- No crash, no shader errors, no dropped passes.
- **Shader builds cost about 0.8 s each on the Vita**: 28 shaders, 22 s. The 8 s stall at
  frame 1060 is the car screen's new shaders, and they are counted in "GL draw calls"
  (18.3 s that interval). vitaGL's cache (`HAVE_SHADER_CACHE`,
  `ux0:data/shader_cache/GT4V00001/v3`, 84 .gxp) is keyed on the source text, so every
  build that changes the shader template rebuilds them all once. Later launches of the
  same build load them. Keep the template stable between test builds where possible.
- Linux replay of menus and car screens: the car screen ping-pongs three targets over the
  same pages: 640×224 at bp 9984, 320×128 at 11936 and 320×224 at 12224, about 83 times
  each per 1,400 frames. Before, each take-over downloaded the other target whole, made it
  stale, and uploaded it whole later.

Changes for test 16:
- **PSMT8 read from 32-bit targets in the shader (`kRemap`)**: a 128×64 table (`g_remap`,
  from `address8`/`address32`) gives, per PSMT8 texel of a page, the 32-bit pixel and
  byte holding it. The shader finds the page in the target from u_rp (first page, texture
  pages per row, target pages per row) and looks the index up in the palette. Used when
  the texture's pages lie inside one PSMCT32 target, TBW is even and TBP is page-aligned.
  It replaces the race's texture downloads (131k of 143k on the Linux replay).
- **Targets share pages instead of going stale**: a target that takes over pages downloads
  only the other targets' dirty pages it covers. Any download marks the pages as needed
  by every other target over them (`mark_needed`), so they are uploaded before that
  target is used again. Menus and car screens (Linux, 1,400 frames, frames identical):
  download pixels 60.5 → 51.1 Mpx, upload pixels 53.5 → 43.6 Mpx.
- The stats show which targets took pages of which (`targets taking pages of others`).

### Hardware test 16 (2026-11-11): eboot 13b6902f… crashed starting the race (C2-12828-1)

- The log ends with SceShaccCg errors: "expected an identifier but found keyword 'row'".
  `row` is reserved in the Vita's Cg, and the kRemap shader used it as a variable. The
  dump shows the crash in SceGxm, called from glLinkProgram. vitaGL (VGL_MODE_POSTPONED)
  compiles GLSL at link time, reports GL_COMPILE_STATUS true before that, and links even
  when the compile failed.
- Fixes (eboot 4b60d360…, test 17):
  - The kRemap locals are renamed (rm_*). Both shader variants pass glslangValidator.
  - `tools/vitagl-link-guard.patch` (applied by `tools/build_vitagl.sh`): glLinkProgram
    returns with the program unlinked when a shader did not compile, and logs it. Our
    GL_LINK_STATUS check then drops that program's draws instead of crashing.
- Linux, full race replay with kRemap plus page sharing: all 17 frames identical to the
  palette build. 197,079 palette draws read from a 32-bit target. Texture downloads of
  PSMT8: 131,393 → 65,683. Downloads 3.28 → 2.59 Gpx, uploads 2.21 → 1.63 Gpx (overlap
  1,063 → 511 Mpx).

### Hardware test 17 (2026-11-11): eboot 4b60d360… (no crash; race about 1.0 fps)

- No crash. The race runs at 0.9–1.0 fps (frames 1177–1270), up from 0.6 in test 15.
  The car screen is about 2 fps (frames 1125–1136).
- Each race interval (about 35 frames, render thread): draw 14–15 s (texture decode
  4.4–4.6 s, GL calls 2.1–2.3 s), upload 2.7–2.9 s, download 8.6–9.3 s.
- Downloads per interval: CLUT 2,364–2,625 (6.2–6.9 s, about 2.6 ms each, almost all of
  it the GPU wait). Texture 2,280–2,485, almost all "PSMT8 odd TBW" (psm 13).
- Two stalls of about 8 s (frames 774 and 1113), probably shader builds.
- Copies on menus and car screens (Linux, 1,400 frames): 5,148 batches copy their own
  frame for a partial FBMSK with normal alpha blending (abcd 0101), and 642 for DATE.

### Changes for test 18 (2026-11-11; eboot ef915c97…; owner: no PC checks, straight to the Vita)

- **kRemap for odd TBW**: texture pages per row are max(1, TBW / 2), as `page_address`
  counts them. It was limited to even TBW, which left the race's 2,400 PSMT8 texture
  downloads per interval. **Not checked on the PC** (the owner asked to skip PC checks);
  the full replay was stopped at frame 3,300.
- More in the log (to see what and why on the Vita):
  - `CLUT downloads since last`: the CLUT page, the target holding it and the last draw
    into that target.
  - `partial write masks since last`: the FBMSK values that force copies.
  - `uploads since last`: new target, grown, RAM changed (count, Mpx, ms).
  - `texture decodes since last, slowest first`: by TBP, format and size, new or
    changed.
  - `shader N built in X ms`: one line per shader build.
  - `slow frame`: any frame over 3 s, with where the render thread's time went.

### Hardware test 18 (2026-11-11): eboot ef915c97… (no crash; race 0.9–1.0 fps)

- No crash. Shader builds take 5–15 ms each now (cached); one shader took 566 ms. One
  slow frame (3.1 s, 1.6 s of it texture decodes). The 8 s stalls of test 17 were first
  builds of shaders.
- Menus run at about 4 fps, limited by emulation (emu idle 0 %, gs idle 60–80 %). The
  race is limited by the render thread (gs idle 0 %, emu idle 82 %).
- Race interval (about 32 frames): draw 14.9 s (decode 4.6 s, GL calls 2.1 s), upload
  2.7 s (all "RAM changed"), download 8.8 s. CLUT downloads 2,304 (6.0 s). Texture
  downloads 2,290, now "PSMT8 mid-page" (odd TBW is fixed).
- The CLUT downloads come from a target at bp 16064 (bw 10): GT4 draws a 64x32 sprite of
  an 8-bit texture there (each time another one), loads a CLUT from it, then draws with
  that CLUT. 8x32 PSMT8 textures in the same pages (tbp 16100) are decoded about 1,000
  times per interval. Some CLUT downloads came from a page next to the CLUT (the CLUT
  range was rounded to whole pages).
- The car screen (about 1.5 fps): target copies take 8.9 s of a 20.8 s draw. Six
  partial write masks (FBFFFFFF … 7FFFFFFF) write one alpha bit each, 480 times each per
  interval.
- Texture decodes: Z24 640x448 at tbp 0 and 2240 (a texture reads a Z buffer) take
  1.2 s per interval; PSMT8H 640x224 0.36 s.

### Changes for test 19 (2026-11-11; eboot 14845365…; no PC checks)

- **CLUT loads read back only the CLUT's blocks** (4 blocks for a 32-bit 256-entry CLUT,
  2 for 16-bit, 1 for 16 entries), not whole pages.
- **Small draws into CLUT pages run on the CPU** (`draw_on_cpu`, `raster.cpp`): a page is
  marked when a CLUT load had to wait for GL there. Primitives touching marked pages run
  on the CPU rasterizer when they cover at most 16,384 pixels, use no depth, draw a
  colour format and do not read their own frame. RAM then has the pixels at once and
  the CLUT load needs no GPU wait. A draw the CPU does not take clears the pages it
  touches (they go back to GL). Targets do not get marked pages from RAM until GL draws
  or samples there (`upload_needed` holds them); the shown frame is never marked.
- New log lines: `draws on the CPU since last`, `uploads by target since last`,
  `partial-mask batches since last` (what the car screen's copies draw).

### Hardware test 19 (2026-11-11): eboot 14845365… (no crash; race slower, 0.7 fps)

- No crash. CLUT downloads in the race are gone, but the CPU took 80,662 primitives
  (13 Mpx) per race interval (12 frames): marks spread from page to page with each CPU
  draw, so GT4's many small triangles in the same bw 1 targets (14688, 16064: probably
  shadows) ran on the CPU rasterizer too. The race fell from 0.9–1.0 to 0.7 fps.
- Menus: about 4 fps, emulation-bound (emu idle 0 %, gs idle 10–30 %). Per 30 s the
  render thread spends 14.6 s converting image transfers and 5.2 s in texture decodes; a
  640x448 32-bit image at tbp 6720 changes about every 1.6 frames (a movie, probably).
- Car screen: its partial-mask batches are small (about 30x5) alpha-bit draws from a
  PSMT4 texture (tbp 14176) into 320-wide targets (bp 12224, 14496), where GT4 then
  loads CLUTs.

### Changes for test 20 (2026-11-11; eboot a01d29eb…; no PC checks)

- **CPU draws only for sprites of at most 4,096 pixels**, and only pages where a CLUT
  load waited are marked (a CPU draw no longer marks its pages).
- **IPU IDCT in integers** (2.14 fixed-point cosines, 64-bit sums in the second pass)
  instead of doubles, which the Vita's ARM does slowly. Output can differ from the
  double version by one level in rare pixels.
- **Emulation sampler (Vita)**: every 2 ms a thread on core 2 notes whether the
  emulation thread runs game code (and the last guest PC), decodes movies (IPU), paces,
  or waits (and on what). Every 30 s: `[ee] emulation thread over N frames`, `[ee] game
  code by last guest PC`, `[ee] game code by 4 KB area`.
- `[gs] image transfers since last by format`: MB and pieces per format.

### Hardware test 20 (2026-11-11, owner: "nothing really changed", race not captured)

- Menus only in the log. The emulation thread is never idle: game code 56-71%, movie
  decoding (IPU) 22-33%, waits on the render thread to present 7-12%. Guest frames 7-12
  per second; the menu movie runs at about 3.2 video frames per second.
- Game code is led by the game's MPEG library (guest 0x00563000-0x00569FFF, about a
  third of game code): motion compensation (block copies and half-pel averages with
  MMI). GCC already turns the MMI lane loops into NEON, so there is no cheap win there.
  The PCs 0x00001010 and 0x00000000 (10-20% while loading) are the idle marker
  (`kIdle`): IOP work runs then, so they were not game code.
- IPU cost: about 80 us per 16x16 macroblock (BDEC plus CSC). The DCT lookups used
  full 2^16-entry tables (256 KB each), so nearly every coefficient missed the caches.
  The matrix IDCT was 64 multiplies per row and column.
- Render thread: image transfers took 3-9 s of every 30 s (the movie's 640x448 32-bit
  frames, 72-120 MB, in 1 KB pieces; up to 160 MB with loading). `feed_image` unpacked
  each pixel with `memcpy(&v, p, bits / 8)`, a library call per pixel since the size is
  not a constant. Decoding the movie texture costs about 18 ms per video frame.

### Changes for test 21 (2026-11-11; eboot 61784fa6…; no PC game runs)

- **IPU tables in two levels**: the first 8 bits pick an entry, and only longer codes read
  on into a copied block of the full table. A check of every bit pattern against the full
  tables found no difference; each DCT table is now about 5 KB instead of 256 KB.
- **IPU IDCT by the Chen-Wang algorithm** (11 multiplies per row or column, a shortcut
  for DC-only rows and columns), laid out as in the MPEG Software Simulation Group's
  reference decoder (credited in `runtime/src/ipu/NOTICE`). The 181/256 step runs in 64
  bits: in 32 bits, large coefficients overflowed. Against the exact double formula on
  5 million random samples (inputs up to +-2048): never more than one level off, mean
  square error 0.005-0.023 (IEEE 1180 allows 0.02 overall at +-300; we get 0.015 there).
- **IPU CSC** copies the 384 input bytes at once when the bit position is on a byte
  (it was 384 `get(8)` calls), and **colour conversion** uses a luma table, writes straight
  into the output, and skips the alpha thresholds when both are zero. Same output.
- Dequantisation stops at the last coefficient read (the rest are zero).
- **Image transfers unpack by size** (a block copy for 32-bit, loops for 16/8/4-bit), not
  a `memcpy` call per pixel. Same pixels.
- Log: `[ipu] last 30 s:` every 30 s with each IPU command's count and host time, the
  macroblocks and microseconds per macroblock for BDEC, IDEC and CSC, how often a command
  waited for input, and the MB in and out. The `[ee]` line now separates the sound/disc
  processor (IOP, run on the emulation thread) and "no thread ready" (the idle marker)
  from game code.

### Hardware test 21 (2026-11-11, owner: "it got even worse")

- Menus only. IPU 40-53% of the emulation thread (was 22-33%). The new `[ipu]` line
  showed why: about 1.2 million FDEC commands per 30 s (GT4's movie library reads its
  bits through the IPU: a "show bits" FDEC and a "skip bits" FDEC per read, around a
  wait on IPU_CTRL; 58 per macroblock), and every command was timed with
  `std::chrono::steady_clock`. On the Vita that is newlib's `gettimeofday`, a system
  call of about 5-6 us (FDEC and VDEC both came out at 6.5-7 us each, which is the clock,
  not the work). The timing cost about 12 s of every 30 s.
- The faster IPU itself worked: BDEC 30 us per macroblock and CSC 24 us per macroblock,
  each including a clock read. Image transfers ran at 50-80 MB/s (were 13-30).
- The IOP took 6-14% of the emulation thread (now shown on its own).

### Changes for test 22 (2026-11-11; eboot 20f0664b…; no PC game runs)

- `platform::clock_us()`: at start the Vita build times 20,000 calls each of
  `sceKernelGetProcessTimeWide`, `sceKernelGetSystemTimeWide` and `gettimeofday`, logs the
  cost of each (`[vita] clock cost per call: …`) and uses the cheapest. The render
  thread's per-packet, per-draw, per-image-piece and per-CLUT-load timers, the queue
  waits, the VU idle time and the IPU use it.
- The IPU times only BDEC, IDEC and CSC; the other commands are only counted.

### Hardware test 22 (2026-11-12)

- `[vita] clock cost per call: sceKernelGetProcessTimeWide 694 ns, sceKernelGetSystemTimeWide
  1854 ns, gettimeofday 5528 ns`: the process time is now used for every timer.
- Menus back above test 20: 389, 301 and 270 emulated frames per 30 s on the same screens
  (test 20: 368, 272, 206). IPU 15-21% (BDEC 23-35 us and CSC 24 us per macroblock), IOP
  9-16%, game code 61-71%.
- The intro movie (640x224 frames) reads its bits with 3-4 million FDEC per 30 s (65 per
  macroblock); its game code is led by the bit-reader functions at 0x00563158-0x005632B8
  (show bits: wait on IPU_CTRL, FDEC 0, wait, read IPU_CMD; flush bits: FDEC n). The
  menu movie (640x448) is led by motion compensation (0x00568000, 0x00564000).
- Compiled game code is about 7 ARM instructions per EE instruction in copy loops (each
  guest register write is a 64-bit store, registers are reloaded after every guest RAM
  store, budget and the PS2_WATCH flag are loaded per iteration). `Cpu &__restrict c`
  in a unit changed nothing in GCC's output.
- The race was barely reached (log ends at frame 1142, loading into the race).

### Hardware test 22, second run (2026-11-12, owner: red stripes, purple block)

- A race this time: 0.6-0.8 fps; the emulation thread waits on space in the VU ring 99%
  (render-bound). In the last 30 s window: CPU draws 27,090 (4.1 Mpx) caused 6,230
  downloads (4.4 s) and 9,418 "RAM changed" uploads (7.5 s, mostly bp 15904/16224/16064
  bw 10), plus 6.9 s GPU wait. Test 18 had no CPU draws and ran 0.9-1.0 fps. Other costs:
  texture decodes of tbp 0/2240 as PSMZ24 640x448 (about 37 ms each, 23 per 30 s) and of
  tbp 0/4480 as PSMT8H 640x224 (alpha as index), both from downloads ("other format"),
  CLUT loads 4.8-6.8 s (including the flushes they force).
- Owner: red stripes during the race that grow, shrink and come back; a purple block at the
  top of the screen at the race start that then goes away. At the race start the log says
  `not exact yet: a frame buffer format the renderer has no target for`.

### Changes for test 23 (2026-11-12; no PC game runs; eboot 48f0a240…)

- **CPU draws off** (`kCpuDraws`): CLUT pages are no longer marked, so draws stay on GL and
  CLUTs drawn by GL are downloaded again, as in test 18.
- The "no target" warning names the frame buffer (fbp, fbw, psm) whose draws are skipped,
  for the purple block at the race start.
- The Vita build leaves the PS2_WATCH check out of every guest store (`watched()` in
  `memory.hpp`); `init_watch` says so if PS2_WATCH is set in options.txt.
- Sampler: sound mixing (SPU2 ticks) is told apart from IOP code, and `[ee] IOP code by
  64-byte span` lists where the IOP interpreter runs.
- Render-thread sampler: every timed part of the render thread also names itself
  (`RenderDoing`, innermost wins: GIF packets, image transfers, CLUT loads, CPU raster
  draws, draw setup, GL draw calls, texture decodes, glTexImage2D, uploads, downloads, GPU
  wait, target copies, framebuffer setup, present). Every 30 s: `[gs] render thread
  (sampled, innermost part): …` with shares of time, waits, and time between jobs.

### Hardware test 23 (2026-11-12)

- Race 1.0-1.2 fps (test 22: 0.6-0.8), still render-bound: GPU wait 43% of the render
  thread; about 72 CLUT downloads per frame from page 382 (CLUTs drawn by GL) and 2,520
  texture downloads per 30 s from PSMT8 textures that start mid-page (tbp 12260).
- Movie menus 4.7-6.1 fps, limited by the emulation thread: game code 67% (motion
  compensation 0x00568000 22%, macroblock loop 0x00564000 14%), IPU 23% (BDEC 31-48 us and
  CSC 24 us per macroblock), IOP 8%. In `[speed]`, "vu" and "gs" are the VU1 and render
  threads' idle shares (79% and 34-58% here), so neither of them limits the menus.
- The purple block: at the race start the game draws with FBW 0 (`no target for (fbp 0 fbw 0
  psm 00)` and fbp 4480), page by page over pages 0-209; those draws were skipped.

### Changes for test 24 (2026-11-12; no PC game runs; eboot 988f58e3…)

- **Native movie functions** (`runtime/src/natives.cpp`, list in `runtime/src/natives.txt`,
  passed to `eerecomp --natives` by `tools/build.sh`): the translated function first calls
  `native_call`, which does the work in C++ or declines (then the translated code runs). Four
  libmpeg functions: residual add/clamp 0x00563E10, luma prediction 0x00568B40, chroma
  prediction 0x005692C0, reference gather 0x00569938 (together about 24% of the emulation
  thread in movie menus by the test-23 sampler). They decline unaligned or overlapping
  buffers. Checked on the PC against the translated functions (compiled before the hooks)
  on random inputs, comparing all of guest RAM, the scratchpad and the saved registers:
  residual 4,000, luma 20,000, chroma 20,000, gather 30,000 cases, no differences; the check
  caught each deliberate error tried (rounding, clamping, 16-bit wrap, window offsets). The
  callers reload every temporary register after these calls, so leaving them unchanged is
  safe. `PS2_NO_NATIVES=1` (options.txt) turns them off; `[native] last 30 s: …` counts them.
- **FBW 0 draws** (purple block): a draw with FBW 0 goes into the target that holds its page
  (vertices moved by the page's offset) or onto a one-page target, instead of being skipped.
  Only draws without depth are moved. Logged once per kind (`FBW 0 draw (…)`), counted in
  `[hw] FBW 0 (page by page) draws so far`.
- `[trace]`: once 4,000 GL-drawn CLUTs have been downloaded, 500 render events in a row
  (uploads, downloads with the last draw, CPU reads and writes, draws with their texture
  path, presents), to see why the race reads CLUTs back.
- IPU: its output goes to RAM in runs instead of 16 bytes per call (`dmac::ipu_push_many`).
- Sampler: `[vu] VU1 thread (sampled, innermost part)` (VIF1 unpacks, microcode, XGKICK,
  PATH3); `[ee] movie decoding (IPU) by part` (commands by type, IDCT, CSC pixels, input,
  output); render-thread draw setup split into target lookup, texture lookup and palette
  rows. Every IOP module load is logged with its name and address.

### Hardware test 24 (2026-11-13)

- The purple block at the race start is gone (owner); 1,680 FBW 0 draws moved into the
  target holding their page.
- Movie menus 5.8-7.9 fps (test 23: 4.7-6.1); the natives were taken every time, none
  declined. Still slowish per call (luma about 11 us, residual about 9.5 us). IPU by part:
  BDEC coefficients 6.3%, CSC 5.7%, IDCT 2.8%, input 2.6%, output 1.5% of all samples.
- Car menus 1-1.8 fps, render-bound: per 30 s, target copies 9.5-13 s, downloads 5.5-7.3 s,
  GPU wait 4.7-6.8 s; 1,800-3,500 partial-mask batches reading their own frame.
- Race 1.0-1.2 fps. Per 30 s: 2,610 CLUT downloads (6.6 s), 2,649 texture downloads (2,590 of
  them "PSMT8 mid-page"), GPU wait 10.2 s. The trace showed the pattern, repeated about 90
  times a frame: three draws of 64 x 32 pixels into page 0 of target bp 15936 bw 10 (or
  16288), which are eight CLUTs side by side; then eight 8 x 32 strips into the frame, each
  with the PSMT8 texture at tbp 15972 (page 1 of that target) and the next of those CLUTs.
  Each pattern downloaded page 0 (the first CLUT) and pages 1-2 (the texture), two GPU waits.
  GL never drew pages 1-2: a draw's drawn area was taken one pixel too far right and down
  (64 x 32 counted as 66 x 34), so the next page counted as drawn.

### Changes for test 25 (2026-11-13; no PC game runs; eboot 311860ce…)

- **Drawn area exact** (`run`): a triangle fills pixel i only when i < max x - 0.5 (vertices
  are at GS x + 0.5; right and bottom edges are left out); points and lines up to the pixel
  holding max x. Pages next to a draw no longer count as drawn, so the race's strip texture
  in page 1 is no longer downloaded (and no longer decoded again each time).
- **CLUTs kept on the GPU** (`clut_on_gpu`, `materialize_clut`): a 256-entry 32-bit CSM1 CLUT
  load from pages that one target drew (and RAM lacks) is not downloaded. The renderer notes
  where its 16 x 16 pixels are in that target (checked address by address against what
  `load_clut` reads; the race's CLUTs at bp 15936/16288 + 0, 4, … 32 all qualify, checked on
  the PC with the GS address tables), and palette draws read the colours there (shader bit
  `kPalTarget`, uniform `u_pc`; same entry order as `load_clut`, checked for all 256). The
  CLUT comes to `g_state.clut` (straight from the GL pixels, one GPU wait) before anything
  changes those pixels in GL (a draw over them, an upload, the target dropped), before a
  partial CPU CLUT load, a draw that needs the colours on the CPU (another format, filtered
  region repeat), a draw into the CLUT's own target, and a save state. A full CPU load
  replaces it with no wait. Expected in the race: no GPU wait for the strip pattern at all.
  `PS2_NO_GPU_CLUT=1` (options.txt) turns it off. Logged: `[hw] CLUTs kept on the GPU since
  last: …` (kept, palette draws reading one, replaced, brought to RAM by reason, not kept by
  reason); `[trace]` now starts at the 4,000th kept CLUT (or 4,000th CLUT download).
- Not done: PSMT8 textures starting mid-page read in place (not needed for this pattern
  once the page is no longer counted as drawn; `PSMT8 mid-page` in the texture download line
  shows if it still happens).

### Hardware test 25 (2026-11-13)

Owner: no wrong colours or stripes, "fps the same I think". Log (race, 30 s intervals):
- CLUTs kept on the GPU: 26,320 per 30 s, every one read by palette draws, none
  downloaded; 47 brought to RAM for a partial CPU load. The CLUT downloads are gone.
- The race went from 1.0-1.2 fps (test 24) to 1.5 fps: a small gain, as the owner saw.
- Render thread per 30 s: draw 20.3 s (texture decode 5.5, GL draw calls 5.8),
  upload 4.1 s, download 3.4 s, GPU wait 5.2 s. 130,536 batches.
- Downloads: CPU write 957 (1.5 s), texture 54, overlap 141 (1.0 s).
- The trace (from the 4,000th kept CLUT) shows the frame start. GT4 sends its textures
  over 0x2FC000-0x3FE000, where target bp 12224 bw 10 psm 30 (640 x 224) was drawn. Each
  transfer downloaded the pages it touched first (about 20 a frame).
- Every frame bp 6720 bw 2 (128 x 256) and the frame bp 6720 bw 10 take the same 16 pages
  from each other: each way is a download and an upload (47 each in 30 s).
- bp 12224 psm 30 is uploaded whole every frame (RAM changed: the textures) and then drawn
  whole (5.3 Mpx in 30 s).

### Changes for test 26 (2026-11-13; no PC game runs; eboot f2f7e9ca...)

- **CPU writes that replace whole pages do not download them** (hw.cpp forget_overwritten,
  called by before_write, which now takes the transfer rectangle). This covers formats that
  write every bit of a word: 32, 16, 16S, T8, T4, Z32, Z16 and Z16S. GL's pages there stop
  counting as drawn; RAM gets the transfer and the target is sent it before GL uses it
  again. Risk: a transfer that ends early (less data than its rectangle) would leave those
  pages with old RAM; GT4 has not been seen to do that. Off: PS2_NO_WRITE_SKIP=1.
- **Targets of the same format whose pages line up hand pages over on the GPU** (move_pages,
  called by find_target). These are the drawn pages of the other target in the new one's
  span. They are copied with the copy shader into the new target after its uploads, so
  there is no download, upload or GPU wait. The other target's pages go back to "needed".
  The fallback is the RAM way, as before: different formats, pages that don't line up,
  RAM also changed there, or no render target. Off: PS2_NO_PAGE_MOVES=1.
- **New log line:** "[hw] since last: pages a CPU write replaced whole, so not read back
  first: N; pages handed to another target on the GPU instead of through RAM: M (in K
  copies)".
- **New log lines "[hw] Z-format target draw N"** (draws 3001-3012 into a format-3x target):
  the full draw, the uploads just before it, and its first six rectangles. They show whether
  bp 12224's whole-frame upload can be skipped (only if the draw writes every pixel).
- Trace lines for CPU writes now include the transfer format and rectangle.
- Checked: Vita and Linux syntax checks are clean, and the Vita build and pthread check
  pass. Not run on the PC or on hardware.
- Expected: about 20 fewer downloads a frame and two fewer GPU waits mid-frame. That is
  roughly a tenth of the race frame, not a big jump.

### Hardware test 26 (2026-11-13)

The owner raced (a different race than test 25: two format-30 640 x 224 targets, bp 12224
and 14112). Log, per 30 s of the race:
- Both changes work: 2,000-3,100 pages per 30 s were not read back because a CPU write
  replaced them whole, and 960-1,370 pages went between targets on the GPU (60-87 copies).
  Downloads for CPU writes fell from 957 (1.5 s) to 180-550 (0.5-1.0 s). Overlap downloads
  fell from 141 to 42-60.
- Speed is still 0.9-1.4 fps. The emulation thread waits on the VU ring 98% and VU1 waits on
  the render ring 100%, so the render thread is the limit. Its sampled inner parts: GL draw
  calls 30%, GPU wait 12%, CLUT loads 10%, draw setup 9%, texture lookup 7%.
- 36,700 batches per 30 s, of which 16,800-24,000 are palette strips reading kept CLUTs:
  one GL draw per 8 x 32 strip.
- No "Z-format target draw" lines: only a few such draws happen per frame, and the 3,000th
  was never reached.

### Changes for test 27 (2026-11-13; no PC game runs; eboot 47ac443f...)

- **Strips reading kept CLUTs share a batch.** Setup::gpu_clut is now the uid of the target
  holding the CLUT (Target::uid, never reused), not one id per CLUT. Each vertex carries its
  CLUT's first pixel (Batch::pc, attribute 3 `a_pc`, varying `v_pc` in PALTARGET shaders;
  u_pc keeps only 1/size). clut_on_gpu no longer flushes when the open batch reads kept CLUTs
  and does not draw where the new CLUT lies. A whole CPU CLUT load no longer flushes.
  update_setup recomputes the Setup when its kept CLUT is gone. make_setup sends draws into
  the CLUT's own target to the CPU palette. evict_targets keeps the CLUT target of the batch
  being drawn. Expected: up to 8 strips in one GL draw, so 15,000-20,000 fewer batches per
  30 s. Off: PS2_NO_GPU_CLUT=1, as before (it turns the whole kept-CLUT path off).
- The CLUT stats line adds "sent to GL as N batches" and any batches whose CLUT target was gone.
- The Z-format draw lines now come from the 151st such draw.
- Checked: Vita and Linux syntax checks are clean, and the Vita build and pthread check
  pass. Not run on the PC or on hardware. Risks: the new shader attribute on vitaGL, and
  wrong strip colours if an origin is wrong.

### Hardware test 27 (2026-11-13)

- Strip batching worked: race batches fell from about 19,600 to 2,381 per 30 s, and the race
  reached up to 2.5 fps. But the race colours broke on the Vita (owner's screenshots: striped,
  wrong-coloured blocks).
- The same code run with PC GL drew correct frames, so vitaGL mishandles the new vertex
  attribute `a_pc` (location 3). Lesson: on vitaGL, reuse existing vertex slots; do not add
  attributes.

### Changes for test 28 (2026-11-13; PC race replay identical to before; eboot 98732853...)

- The kept CLUT's first pixel now rides in the fog slot (GLVertex::f, `a_tex.w`) as
  x / 8 + y / 8 * 256, and pal_colour decodes it. That works because a draw reading a kept
  CLUT never has fog (make_setup), and clut_on_gpu only keeps CLUTs at multiples of 8 with
  y / 8 < 256. `a_pc` is gone. The PC race frames are pixel-identical to test 26's.
- Capture tooling (PS2_CAPTURE with PS2_CAPTURE_VERTS=1):
  - draws.tsv also lists each draw's vertices (`v` lines) and every CLUT load (`clut` lines);
  - gsmem_start.bin and gsmem_end.bin hold GS memory at the start and end of the capture.

### Changes for test 29 (2026-11-13): the race colour filter as one lookup

- **What GT4 does.** Each race frame, GT4 puts its 640 x 224 picture through a colour curve,
  one 64 x 32 page ("block") at a time, 70 blocks. Each block takes 11 GS draws:
  - 3 passes of 16 sprites read the page as a PSMT8 texture (each byte of a pixel is an
    index), look each byte up in one CLUT, and draw red, then blue, then green into a
    temporary page (FBMSK keeps alpha; passes 2 and 3 add);
  - then 8 sprites of 8 x 32 each load 256 pixels of the temporary page as a CLUT and draw
    them back over the picture through an 8 x 32 index texture that undoes the shuffle.

  On the Vita that was about 1,500 GL batches and 140 target switches per frame.
- **How it was worked out.** From a capture of one race frame (`re_block.py` / `sim_filter.py`
  in the session scratch, not in the repo), the GS layouts and the draws' exact sprite
  coordinates were followed for every pixel. All 2,048 pixels of a block come back to
  themselves with each channel looked up: out.r = clut[in.r].r, out.g = clut[in.g].g,
  out.b = clut[in.b].b, alpha untouched. All 70 blocks of the frame use the same sprites;
  only the page differs. Nothing else reads the temporary page.
- **What the port does now** (hw.cpp `filter_draw`):
  - it recognises the 56 sprites of a block one by one (formats, blend, colours, exact
    coordinates, CLUT blocks), and leaves them out;
  - at the block's first sprite it checks the strips' index texture in GS memory. The texture
    must equal the one that restores every pixel, which is worked out at run time from the GS
    layouts (strip_indices), so no game data is in the code;
  - with the last sprite it draws the block as one sprite into the picture. The sprite reads a
    copy of the picture and looks up each channel in the passes' CLUT (shader bit kLut, a
    palette row); the frame's blocks share one GL draw;
  - CPU CLUT loads between blocks no longer close that batch (batch_spares), unless they read
    where it draws;
  - if a block's sprites break off, it stays unfiltered and the log says so.
- Off: PS2_NO_FILTER_HLE=1. Log line: "[hw] race colour filter since last: N blocks …".

### Hardware test 29 (2026-11-13): eboot e1fa4ca5… (race colour filter as one lookup)

- No crash. Race about 1.8 fps (test 25: 1.5, test 26: 0.9–1.4). No new screenshots (the three
  on the card are the test-27 ones, same hashes).
- The filter replacement worked: 4,200 blocks per 30 s in 60 GL draws, 0 blocks broke off.
- Still render-bound (GS and VU1 threads never idle, emulation idle 75%). Per 30 s of race:
  CLUT loads 9.1 s, texture decodes 7.6 s, GPU waits 7.1 s, uploads 6.9 s, downloads 1.7 s,
  GL draw calls only 1.2 s.
  - CLUT loads: the strips' 8 CLUT loads per filter block still ran on the CPU (the temporary
    page is no longer drawn, so they read stale pixels for strips that are left out).
  - Decodes: tbp 0 and tbp 2240 read as PSMZ24 640 x 448 (2.3 s, plus a download each);
    PSMT8H 640 x 224 reads of the picture's alpha.
  - Uploads: the Z buffer area (bp 12224/12544, 640 x 224) comes back from RAM whole every
    frame, because GT4 streams textures into it during the frame.

### Changes for test 30 (2026-11-13)

- **What GT4 does with the Z buffer** (capture of race frame 5100, draws 289–292): after the
  3D scene it copies the previous picture (bp 0) into the Z buffer's memory (bp 12544) as
  PSMZ24 to PSMZ24, 32-pixel strips, Z test always, Z writes off; then copies the new scene
  (bp 6720) over the picture as CT24 and blends it. Between frames the same memory holds
  textures (PSMT4/PSMT8 uploads), so it is not a depth buffer all the time.
- **Z-format textures sampled in place** (hw.cpp bind_texture, shader bit kZSwap): the GS keeps
  Z block (x, y) of a page where the colour formats keep block (x ^ 4, y ^ 2) (checked for all
  32 blocks of kBlock32/kBlockZ32), so texel u, v of a PSMZ32/Z24 texture is pixel
  u ^ 32, v ^ 16 of a CT32 target (and the reverse). Unfiltered draws only. Saves the frame's
  download (and GPU wait) and the 640 x 448 decode.
- **PSMT8H indices sampled in place** (shader bit kAlphaIdx): the index is the alpha byte of the
  CT32 pixel at the same place. Filtered draws too: each of the 4 taps is wrapped or clamped in
  the shader as the texture's own texels.
- **Strip CLUT loads skipped** (filter_skips_clut, called from gs.cpp load_clut): only the load
  for the strip filter_draw expects next (cbp = temporary page + kStripClut[j]).
- Not done: the remaining "below" download (the 640 x 448 region also covers the other field's
  target; whether the draw's last row touches it depends on GL edge rules, so it stays).
- Off switches: PS2_NO_IN_PLACE=1 (both in-place reads), PS2_NO_CLUT_SKIP=1.
- Log: "[hw] textures sampled in place since last …", "strip CLUT loads skipped" in the
  filter line, shader lines show "zswap" and "alpha index".
- PC checks (race replay, PS2_GS=hw):
  - every frame 4900–5300 against the test-29 build: 401 frames identical (in that run the
    per-frame dumps keep RAM current, so the Z swap itself is not taken there);
  - frames every 25: identical to the test-29 build with 482 Z swaps and 57 PSMT8H reads in place;
  - PS2_FRAME_GSMEM=1 (new: GS memory hashed in 16 pieces at each dumped frame, after bringing
    GL's pixels to RAM), PS2_NO_IN_PLACE on against off: all 212 checkpoints identical
    (461 Z swaps, 56 PSMT8H reads), so the Z-buffer copy and the alpha lookups match the
    decode path byte for byte.
- Vita eboot 0606d7b2…; pthread check: pthread_cancel/once/cond_*/key_create all linked (T).

### Hardware test 30 (2026-11-13): eboot 0606d7b2… (owner: picture fine)

- No crash, no warnings. Race only about 45 frames at its start (1.3–1.5 fps, with a 12.7 s
  shader-building frame): render-thread work per 30 s fell from 31 s to 21 s (CLUT loads
  9.1 → 5.1 s, decodes 7.6 → 3.9 s, uploads 6.9 → 3.7 s, GPU waits 7.1 → 4.7 s), and the
  render thread now waits for work about 25% of the time; the emulation thread is idle 75%.
  No sampler lines covered the race: they came every 15,000 sleeps of "2 ms", minutes apart.
- One of the two Z24 reads per frame still decodes (21 x tbp 2240 640 x 448, 0.8 s).
- Movie menus about 6 fps, emulation-bound: game code 61% (the movie library at
  0x563000–0x569FFF about 37%, of which about 10% inside the natives: the sampler shows
  their return points 0x568A9C/ACC/AF4), IPU 25–29% (BDEC 10%, CSC 6%, IDCT 4%), IOP 7%.
- Car screens 1–2 fps, render-bound: GPU copies about 9 s per 30 s for 3,720 batches that
  write one alpha bit each (FBMSK 7F/BF/DF/EF/F7/FBFFFFFF, 6 passes of a mesh, tbp 14144
  PSMT4, into bp 12224/14464 bw 5). vitaGL has no framebuffer fetch, so each needs a copy.
  "CLUT loads" there (14 s) mostly times draws that a CLUT load sends out (flush inside).

### Changes for test 31 (2026-11-14)

- Sampler lines ([ee], [gs] render thread, [vu] VU1 thread) every 30 s by the clock, with
  the seconds and fps of the interval.
- IPU CSC (`convert`) without the lookup table and the keyed branch, chroma expanded per
  row: GCC 15 vectorises the pixel loop for NEON. Differential test against the old code
  (800,000 random and extreme macroblocks, thresholds 0 and random, RGB32 and RGB16; GCC and
  clang): identical; two mutations caught.
- Vita: `-fschedule-insns -fgcse` back on for the runtime and the frontend (D7 turned them
  off for every file; the generated units keep them off, so no 2-hour rebuild).
- PC: `tools/regress.sh` (GS none, 7,200 frames, 75 hash checkpoints incl. the opening
  movie, menus and race start) identical to the test-30 build.
- Menus at 30 fps (owner's goal): not reachable this way. Movie menus spend about 2/3 of the
  emulation thread in the movie decoder (game code + IPU) and 1/3 in other game code and
  the IOP; even a free decoder would give about 17 fps. The next big step there is a native
  decoder for the whole movie frame (reverse-engineering mpegif 0x54C240–0x54FFD4 and the
  macroblock loop).

### Hardware test 31 (2026-11-14)

- Movie menus 7.0–7.6 fps by the new 30 s sampler lines (test 30: about 6): game code
  53–69%, IPU 24–37%, IOP 4–9%. The race reached 2.1–3.1 fps where test 30 showed 1.0–1.5
  (render-bound: uploads of the Z area bp 12224 6–7 s, GPU waits 6–7 s, the Z24 "below"
  download and decode 1.6 s per 30 s). Car screens 1–2 fps, the VU1 thread waiting on the
  render thread.
- CSC still 26–27 us per macroblock on the Vita (test 30: 24): the vectorised conversion
  did not change it, so the time is elsewhere in the command (input, output).
- The sampler's "last guest PC" is set only when a function returns, so 0x00568A9C (5%)
  and 0x005642DC (4%) in the menus were mostly the luma and residual natives themselves:
  about 13 us per luma prediction (byte loops with a branch per pixel at -O2).

### Changes for test 32 (2026-11-14)

- Movie natives (`runtime/src/natives.cpp`): luma/chroma prediction rewritten with GCC
  vector types (one variant per half-pixel/average case; NEON on the Vita, no byte loops),
  residual add as a branch-free loop (vectorised). Same results and budget: harness of
  test 24 (both compilers) 0 mismatches; rounding, clamp, wrap and average mutations caught.
- New exact natives (same registers, stack stores, MMIO accesses and budget as the
  translated code): the 384-byte macroblock copies 0x00569848/0x00569EB8 (harness: 40,000
  cases, budget equal, mutations caught) and libmpeg's IPU bit reader: get/show/flush
  bits, show 24, byte align, macroblock_type, motion_code, dmvector, macroblock address
  increment and the start-code search (0x00562D20, 0x00563158–0x00563298, 0x00563868,
  0x005684E0–0x005686AC). The guest waits on IPU_CTRL around every command; the natives
  run only while the IPU is idle with at least 128 input bits buffered (`ipu::buffered_bits`),
  so no command can starve, and inside their loops they call preempt where the translated
  loops do and hand over to the translated code at the round's return point when input
  runs short.
- `PS2_NATIVE_SHADOW=n` (PC check): every n-th call of each exact native saves the whole
  machine, runs the native, restores, runs the translated function and compares the two
  machine states byte for byte (`snapshot_state`/`restore_state` in system.cpp).
- PC checks: `tools/regress.sh` 7,200 frames, all 75 checkpoints (EE/IOP/SPU2 RAM, GS, VU,
  card) identical to test 31. Shadow runs through the opening movie and the menus (every 97th call: 14,086
  compared; every 7th call of each native: 5,846 by the time of the copy): all identical,
  none differed, none handed over. PC run time of movie + menus (2,400 frames) 111.4/111.9 s
  → 110.0/110.9 s; the PC spends little in the movie, the Vita (about 40% there) should
  show more.
- Vita eboot 90d1d379…; pthread check passed.


### Hardware test 32 (log of 2026-11-21)

- Movie menus ran at 6.5–8.9 fps (test 31: 7.0–7.6). The EE was still the limit (emulation
  thread 0% idle): game code 59–68%, IPU 13–23%, IOP 9–18%.
- All the natives were taken; a few bit reads were declined (19–229 per 30 s), and no shadow
  differences were logged.
- IPU per macroblock on the Vita: CSC 26–27 us, BDEC 21–39 us.
- Game code outside the movie decoder: 0x004ABA50 starts a DMA channel (the emulator walks
  the chain in that store) and 0x004AB548 is the VIF1 handler, about 10% together. 0x00491FC0
  draws one text glyph (5%).
- The ISO was gone from the PC (the owner deleted it). PC runs now read the split image on
  the Vita card: `engine/games/gt4/disc.iso.0/.1/.2` are symlinks to
  `/run/media/paul/3435-786B/data/gt4vita/gt4.iso.N` (only while the card is mounted).

### Changes for test 33 (2026-11-22)

- **IPU CSC in 16-bit NEON lanes.**
  - In the test-31 build GCC had vectorised only parts of `convert`; the pixel loop stayed
    scalar, about 25 instructions a pixel.
  - Now explicit GCC vector types work on 8 pixels at a time: about 9.5 instructions a pixel,
    all NEON.
  - The arithmetic is rewritten exactly: with Y' = max(Y − 16, 0), 149 Y' + k = 2 (74 Y' + k/2)
    + Y', so the value is ((74 Y' + k/2) + (Y' >> 1)) >> 6, which fits 16 bits. Blue gets
    16512 added in unsigned lanes.
  - Checked: identical to the old code for all 2^24 (Y, Cb, Cr) values and 400,000 random
    macroblocks, on clang and GCC; a mutated constant is caught.
  - PC menu run to frame 1000: all 40 frames identical to the test-30 build.

### Upstream check (2026-11-11, owner asked)

- ps2-web-recomp `76554ba` (2 commits): GT3 support (i.Link registers, SIF reads from the
  scratchpad, ExitDeleteThread). Nothing GT4 needs; it touches `ps2/state.hpp` (a 2 h
  rebuild of the translated code). Not taken.
- gt4-staticrecomp `b0008e8`: main changed only AGENTS.md and a decision record.
  `linux/main` is a plan document (10-19). The active branches are its Windows/Vulkan
  renderer, HUD, mods and an Android launcher: nothing portable to the Vita.
  `docs/gsdx-pipeline-study` (`docs/gsdx/GS-THREAD-CPU-COST.md`, 11-11, MIT, ideas only)
  measures a GT4 race at about 1,553 CLUT loads and about 50 texture decodes per vblank.
  Its renderer looks palettes up on the GPU (a palette texture per CLUT) instead of
  decoding a texture per CLUT. It also skips a draw's state when unchanged, and notes that
  readbacks split the GPU's passes, which costs most on tilers.
- gt4-decomp `b681fa3` (6 commits of matching), WaimateWihongi fork unchanged,
  gt4-native unchanged (`65e10e4`).
- vitaGL master: 38 commits since `2bdbe89`. Relevant: glUseProgram skips dirty flags
  when the program is unchanged; uniform fast paths; repeated glFinish/glFlush are skipped
  after the first; GLSL translator fixes (compare ops, negative mod); `vglSetupTexture`
  (a texture over caller-owned memory); paletted-texture fixes. Candidate for the next
  build, on its own so its effect can be measured.

### GT4Recomp revisited for speed (2026-11-08, owner asked)

Still at `59f27aa` (no newer commits). Its `docs/FRAME-COST-STUDY.md` (2026-10-21) measured
a headless day race on a Ryzen 7 5700X:
- **8.2 ms a frame**, of which translated game code (with what it calls) is **2.9 ms**.
- The rest is emulation plumbing: VIF1 posting 1.2, GS stream 0.8, run loop 0.8, IOP 0.5,
  and 1.4 ms waiting for the VU1 worker thread.

What it means here (estimate):
- The Vita ran a race about 20× slower than this laptop (Phase 3), and a 5700X core is
  about 1.5–2× this laptop's. So their whole frame would be roughly 250–330 ms on one Vita
  core (3–4 fps).
- **The game code alone would be about 90–115 ms, a ceiling near 10 fps** even if every
  other cost went to zero.
- Their work does not make races playable on the Vita. It does point at real Phase 5
  gains, all in their own MIT code:
  - VU1 on its own core (MTVU), with VIF1 jobs coalesced per DMA chain (their per-job
    overhead made MTVU slower until batched);
  - the night flare readback deferred;
  - NEON for the 4-wide float helpers (a fifth of EE time in races on arm64, per their
    Android plan).
- Not usable directly: it is Windows and Vulkan only, its build needs private files, and
  its renderers need Vulkan compute or storage images (the Vita has neither).
- A decompilation-based source port is out of scope for that project too.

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
- **D6 Platform layer** (Phase 2): the host frontend owns window, input, audio and frame
  pacing through SDL2 (Linux now, the Vita's SDL2 port in Phase 3 unless it proves too
  slow), driving the runtime through `ps2/system.hpp`. The runtime's own OS needs (64-bit
  disc file, wall clock) sit behind `ps2/platform.hpp` with one file per OS. No wider
  abstraction until a second frontend needs it.
- **D7 Vita compiler flags**: `-O2 -fno-schedule-insns -fno-gcse` for the generated code
  (2.3× faster to compile, same size). Revisit with hardware timings in Phase 5.
- **D8 Vita renderer: vitaGL** and a GS renderer of our own, tested against Linux GLES2
  (Phase 4 section).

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
3. Code size on ARM, now measured: a 44.9 MB text segment and 40.8 MB bss. Whether the Vita
   loader accepts an executable this large is **untested** (first Phase 3 hardware check).
   I-cache thrash is likely regardless.
4. Build cost, measured: a full Vita build is about 2 hours (10 CPU-hours) on this machine;
   peak about 550 MB per GCC job (VU1 units).
5. The game reads rendered pixels back from GS memory (diverges at race start without
   drawing). A stub or native renderer must provide readback or game state differs.
6. Upstream churn: every base is weeks old, AI-assisted, and changes daily (GT4Recomp: 1,436
   commits in 5 weeks). Pin SHAs.
7. Decomp path, if taken later: TImode types (212 files) and 64-bit `long` (437 files) on
   ARM32, about 270 real asm sites, 600 KB unmatched, 71% of data unlifted. Mapping PS2 RAM
   at its original address (Waimate's trick) is **unknown on the Vita**: kubridge has
   `kuKernelMemReserve`, but whether a low fixed address is allowed needs a hardware test.

## Dev machine

Bedrock Linux (arch stratum), i5-8250U (4c/8t, up to 3.4 GHz), UHD 620 (Mesa Vulkan 1.4),
7.5 GB RAM, 16 GB free on /home. Phase 1 prerequisites found: clang 23.1.4, cmake, ninja,
SDL2 2.32 and SDL3 3.4 dev files, Vulkan. ps2-web-recomp downloads wgpu-native v29.0.1.1 from
GitHub releases. No `ld.lld` installed (not needed for the GCC path). GCC 16.2.1 is the host g++;
lib32-glibc/lib32-gcc-libs allow `-m32` builds (no 32-bit SDL2 or wgpu). No `bc`, no
`/usr/bin/time` (use zsh `TIMEFMT` with `%M` for peak memory).

### Hardware test 33 (log of 2026-11-22)

- Movie menus ran at 7.1–9.0 fps (test 32: 6.5–8.9). The EE was still the limit: game code
  63–67%, IPU 8–20%, IOP 12–19%.
- CSC took about 17 us per macroblock (test 32: 26 us); BDEC 21–28 us.

### Changes for test 34 (2026-11-22)

- **Native movie slice decoder** (0x00563F98, natives.cpp `decode_slice`).
  - It covers the whole slice loop of libmpeg (gt4-decomp func_00563F98, an mpeg2decode
    slice()) and its callees: slice header, macroblock address, modes (0x00564368, read
    from the disassembly), quantiser, motion vectors (0x005686B0/0x005687A0/0x005688C8),
    BDEC request (0x00568248, read from the disassembly), prediction (0x00568940/0x00568A38)
    and residual add.
  - The IPU registers are called directly, in the guest's order; DMA channel 3 is set up
    with the same stores; the pixel work goes to the existing natives, and to the
    translated code if one of them declines.
  - A macroblock starts only when 2 KB of input, or the input up to the next start code, is
    in reach without the game's help (`ipu::input_ready`, `dmac::ipu_peek`). Otherwise, or
    when preempt asks, the translated loop goes on from 0x00564314 with the guest's frame
    and registers.
  - The budget charged per slice is now about the guest's. Temporaries are not kept.
  - PS2_NO_SLICE=1 turns it off.
- **Checks:**
  - Shadow (PS2_NATIVE_SHADOW=3 PS2_SHADOW_ONLY=563f98, comparing without the budget,
    temporaries and the dead stack): 1,943 slices, 0 different.
  - The native ran 10,718 slices to frame 2400; 62 were declined at entry and 225 handed
    over mid-way.
  - Menu frames to 1000 identical to the test-30 build.
  - PC menu run to 2400: 182 s → 177 s.
- **PS2_MUTE=1** (options.txt): no sound output. The SPU2 still mixes, so the game runs the
  same.

### Hardware test 34 (log of 2026-11-22; owner's screenshots in the car showroom)

- Movie menus ran at 7.9–10.9 fps (test 33: 7.1–9.0). The slice native ran 1,500–4,400
  slices per 30 s, with 4–14 declined and 39–59 handed over mid-way. No starve message.
- The car showroom (a 3D car model) ran at about 1 fps, and the EE waited on the render
  thread 98% of the time. Render thread: target copies 40%, GPU wait 20%, GL draw calls 17%,
  present 9%.
  - Before that scene: 336 batches per 30 s read their own frame with partial write masks
    (fbmsk with one bit clear: FBFFFFFF … 7FFFFFFF, 56 each), plus 40 DATE batches.
  - The owner's overlay showed the CPU cores at 20–55%: the showroom is limited by graphics,
    not by the CPU.

### Changes for test 35 (2026-11-22)

- **Framebuffer fetch instead of target copies** (hw.cpp `Fetch`, `fetch_probe`).
  - Draws that read the pixel they write (partial FBMSK, blends done in the shader, PABE)
    read it in the fragment shader instead of from a copy of the target. On the Vita each
    copy makes vitaGL switch render targets and wait for the GPU. DATE draws (GL blending,
    reading only alpha) do too when the blending check passes.
  - At start, fetch_probe tries the ways to read the frame on an 8 x 8 target:
    - the Vita's programmable blending: a Cg input with the FRAGCOLOR semantic, which
      vitaGL's macro translation of GLSL passes through; three spellings are tried;
    - GL_EXT_shader_framebuffer_fetch on Mesa.
  - The probe works out the component order and scale of the read. A variant is used only
    when the probe gets back the clear colour exactly, and when two draws that each add 10
    add 20 (in-scene reads work). The DATE check also tests discarding by alpha with
    GL_ONE/GL_ONE blending. Each result is logged.
  - When nothing passes, the copies stay as before. PS2_NO_FB_FETCH=1 turns it off.
- **PC race replay to frame 5300** (Mesa, which passes both checks):
  - target copies 184,848 → 3,833 (the rest sample their own target as a texture);
  - all 17 frames identical to the test-34 build;
  - with PS2_NO_FB_FETCH=1, also identical and 184,848 copies.
- The laptop lost power during a link: ninja kept a truncated 8 MB ps2run as up to date.
  After a crash, delete the outputs and the objects written since.

### Hardware test 35 (2026-11-22)

- Framebuffer fetch: all three Vita variants failed to link (empty program log) and the
  copies stayed. vitaGL's GLSL patcher rewrites every line holding "varying" and adds its
  own semantic; the uniform forms are not Cg inputs.
- Showroom 2 fps in the owner's screenshot (test 34: 1). Race 1–1.9 fps. The emulation
  thread waited 39% on the render thread to present; the render thread spent 30% on image
  transfers and 30% on GPU waits. In one 30 s window the EE waited 73% on GS downloads while
  the render thread spent 69% in GL draw calls.

### Changes for test 36 (2026-11-22; not run on the PC, by the owner's rule)

- **PS2_FRAMESKIP=n** (gs.cpp): of every n + 1 frames, n are not drawn or presented.
  - A frame ends at a display-buffer flip (DISPFB changes). While the buffer shown is
    one whose drawing was skipped, the last drawn picture stays on the screen.
  - With no flip for 3 vblanks, everything is drawn again.
  - Transfers, CLUT loads and downloads still run. Draws in skipped frames are dropped, so
    effects that read older frames, and EE readbacks, see older pictures.
  - Logged with the render-thread lines.
- **PS2_MOVIE_SKIP_B=1** (natives.cpp `decode_slice`): slices of B frame pictures are not
  decoded.
  - The skip happens only when the whole slice is in reach (64 KB or two start codes).
  - The bitstream goes on to the next start code, and the slice's row of macroblocks is
    copied from the forward reference (0x654D74 → 0x654D7C), so a skipped B repeats the
    picture before it.
  - Logged as "[mpeg] B-picture slices skipped".
- **Vita fetch** is retried as `vgl in ... : FRAGCOLOR` (the header defines vgl as varying,
  so the patcher leaves it alone) in four types. On a link failure the shaders' compiler logs
  are printed now: vitaGL compiles GLSL when linking.
- Both switches are on in the owner's options.txt.

### Hardware test 36 (2026-11-22)

- Black screen after the vitaGL logo, but the game ran: menus at 4–5 fps, 2,048 B slices
  skipped, 273 of 549 frames not drawn.
- Cause: GT4 shows a buffer the frame after it is drawn. Deciding by the frame that had just
  ended presented exactly the buffers whose draws were skipped, which were never drawn.
- Fetch: the Cg compiler said "using 'FRAGCOLOR' requires the entry function to be declared
  as '__nativecolor'".

### Changes for test 37 (2026-11-22; not run on the PC)

- Frame skip: each draw marks its frame buffer (FBP) as skipped or drawn. A present is shown
  only when the buffer DISPFB shows was drawn, and never held more than 6 vblanks.
  With double buffering and n = 1, one buffer is always drawn and shown, and the other never.
- Vita fetch variants put `__nativecolor ` before `void main()` (`Fetch::entry`, `with_entry`).

### Hardware test 37 (2026-11-22)

- **Picture:** back on screen.
- **Frame skip:** it is not faster and breaks the race.
  - The race showed large purple, red and green rectangles: GT4's colour-curve passes need
    the draws of every frame.
  - The showroom stayed at about 1 fps, and the race at 0.6–1.1 fps.
  - The render thread spent 10.5 s of 30 on CLUT loads (test 35: about 1%), and target
    copies and GL draws remained.
  - Skipping at the GS level drops only the draws; the transfers, CLUT loads and readbacks
    stay, and they got slower.
  - It is off in the owner's options from test 38.
- **Movie B skip:** no visible problem. The menus ran at 9–16 fps (test 34: 7.9–10.9),
  with IPU 6–22% of the emulation thread.
- **Fetch:** the Cg compiler: "if __nativecolor is used, the 'COLOR' output must be declared
  with the additional '__regformat' specifier", and "'FRAGCOLOR' varyings must be declared
  with the additional '__regformat' specifier".

### Changes for test 38 (2026-11-22; not run on the PC)

- **tools/vitagl-native-color.patch** (applied by tools/build_vitagl.sh): a fragment shader
  containing `__nativecolor` gets `VGL_NATIVE_OUT` defined before vitaGL's header. Its
  gl_FragColor is then `__regformat half4`, or `__regformat unsigned char4` when
  "VGL_OUT_UCHAR4" is in the source.
- **Fetch variants** (`Fetch::conv`, `with_entry`):
  - half4 written as is;
  - unsigned char4 written as round(x × 255);
  - half4 written as round(x × 255).
  - With a conversion, main becomes vgl_body writing a static vgl_color, and a new
    __nativecolor main converts it.

### Hardware test 38 (2026-11-22)

- All three fetch variants compiled with the vitaGL patch:
  - half4 as is: the read works (scale 1), but the output does not write;
  - unsigned char4 × 255 + 0.5: 61 121 180 241 for 60 120 180 240 (the cast rounds);
  - half4 × 255: garbage (raw bits).
- Copies were still used. The race colours were normal again with frame skip off.
- Menus 9–28 fps (B skip on), race about 1.4–1.6 fps, showroom 0.6–1.5.

### Changes for test 39 (2026-11-22; not run on the PC)

- Fetch variants unsigned char4 floor(x × 255 + 0.5) and unsigned char4 x × 255.


### Hardware test 39 (2026-11-22)

- **Fetch works on the Vita** with the unsigned char4 floor(x × 255 + 0.5) variant (the probe
  reads back exactly). GL blending is not applied to a `__nativecolor` shader, though: the
  probe's blend test ("alpha 100 twice") gave 1 1 1 1, so `g_fetch.blend` is false and DATE
  draws still used copies.
- Race about 1.7 fps: the emulation thread waited on the render thread 79% of the time. On
  the render thread, target copies took 38% (mostly the DATE copies) and GPU waits 25%.
- Showroom, per 30 s: about 938 CPU-write downloads (8 s); 622 copies and 294 page-move
  batches (6–14 s); GPU waits 7–10 s; uploads 3 s.
- Menus: the IOP took 18–24% of the emulation thread (LIBPDI 0xC9100/0xC8F00, SIO2D 0x4C800,
  stubs 0x1000, MCMAN 0x24C00).

### Changes for test 40 (2026-11-22; checked on the PC)

- **DATE through fetch** (hw.cpp): with fetch on and no GL blending, DATE draws take the
  fetch path: blend, destination alpha test and channel masks are all done in the shader, so
  their copies go. PC check with `PS2_FETCH_NO_BLEND=1`: 12 of 17 race frames differ by at
  most 2–4 per channel (one 14-pixel highlight by 55): the shader blends as the GS does,
  where GL rounded.
- **Fresh blocks** (hw.cpp, `g_fresh`; `PS2_NO_FRESH=1` turns them off): a CPU write of
  whole 8 × 8 blocks over pages a 24/32-bit colour or Z target has drawn on no longer reads
  the target back first. Its blocks are marked fresh (RAM newer than GL), sent to GL before
  the target is next used, kept across downloads, and reads they cover need no download.
  `pixel_address()` (gs.cpp) finds the exact blocks a small texture lies in. Showroom on the
  PC: CPU-write downloads 11,148 → 1,640; texture downloads 3,996 → 3,231 (21.6 → 17.1 s);
  all 44 sampled frames identical to before.
- **No downloads under in-place textures:** targets that lie under a texture's declared span
  while the texture is sampled in place from another target are no longer downloaded
  (20,960 skipped in the showroom run).
- **vitaGL glFinish fix** (tools/vitagl-finish.patch, as upstream vitaGL 74c5a4a,
  2026-11-16, LGPL-3.0): glFinish ends the scene and waits instead of beginning an empty scene
  on the bound framebuffer, which loaded and stored a whole target on every GPU wait. Not
  taken: the rest of vitaGL master (45 files), HAVE_GC_ON_FINISH, READBACKS_SPEEDHACK,
  DEPTH_STENCIL_HACK.
- **IOP** (iop/cdvd.cpp, cdvdfsv.cpp, kernel.cpp/.hpp): the hot spans are where IOP threads
  wait (the sampler sees the pc they stopped at), not busy loops. The time underneath was
  host work: sectors copied into IOP RAM a byte at a time, std::map lookups in `current()` and
  `best_ready()`, and an out-of-line `switch_pending()` after every instruction. Now: direct
  disc reads, cached thread lookups, inline check. About 36% less IOP time in the menus on
  the PC; EE/IOP/SPU2/GS/VU hashes every 50 frames unchanged.
- **Loop natives** (natives.cpp, natives.txt): the game's inflate loop (0x005733E8, menus
  3–5% and loading screens up to 17% of the emulation thread in test 39) and the symbol-map
  search (0x003271D0, 1.3–2.1%) run as natives that start at the loop head. A native runs
  whole rounds exactly as the translated code would and hands back any round it can't do
  exactly. They were written from the game's code, and a differential harness checked them
  against the translated code for registers, stores and budget.
- Logging: CPU writes that read a target back, page hand-offs between targets, and texture
  downloads by texture, each with where they came from.

### Hardware test 40 (2026-11-22)

- No new picture faults. The foggy showroom car (it fades in) and the cyan grid before the
  race were the same in test 39.
- Speed about the same:
  - menus 7–17 fps;
  - showroom about 1 fps;
  - race 1.5–1.6 fps.
- **Showroom:** CPU-write downloads went from about 938 to 0 per 30 s, but the time moved:
  - uploads 10.6 s for 10.6 Mpx;
  - GPU waits 11 s;
  - target copies 11 s.
- **Race:** the DATE copies are gone (0 copies). Target copies are still 44% of the render
  thread. All of it is page hand-offs between the effect buffers (bp 12576/11936 bw 5 h 128
  ↔ 12224 bw 5 and 9984 bw 10): 348 batches cost 7.2 s, about 20 ms each. Test 39's DATE
  copies cost the same per copy. So the cost is the switch of framebuffer, a GXM scene, not
  the pixels.
- With `STORE_DEPTH_STENCIL`, vitaGL gives every framebuffer a hidden DF32M + S8 surface and
  loads and stores it whole on every scene: 5 bytes a pixel against the colour's 4.

### Changes for test 41 (2026-11-22; checked on the PC)

- **Depth on demand** (hw.cpp `Slot::depth_on`, `depth_on()`;
  tools/vitagl-depth-off.patch `vglSetFramebufferDepthOff`):
  - A lent framebuffer begins its scenes without a depth surface.
  - It gets one, cleared to 0 as a lend always started, at its first pass that writes depth
    or tests it with anything but ALWAYS.
  - On the PC, 10–20% of lends ever needed depth.
  - The depth renderbuffer on the Vita has no stencil (nothing uses it).
  - Showroom (44) and race (17) frames are identical on the PC.
  - `PS2_DEPTH_ALWAYS=1` brings back the old behaviour.
- Logging: draws into another framebuffer than the last (each a GXM scene on the Vita) with
  the target pixels summed, and lends that were given depth.

### Hardware test 41 (2026-11-22)

- No picture changes, and no speed change (race 1.5–2.7 fps, menus 7–17).
- Depth on demand worked as designed: in the race, 0 of about 100–160 lends per 30 s needed
  depth. So per-scene depth load/store was not the brake.
- There were 800–1,400 framebuffer switches per 30 s, about 20–30 per race frame.
- The PSVshell overlay shows the GPU at 100% in the race and showroom. Whether that is shading
  work or scene/sync overhead is the open question (docs/PLAN.md, phase 0).
- Next steps are in docs/PLAN.md.

### Hardware test 42 (2026-11-25)

- **The Vita crashed on start, with an empty log (0 bytes).** The crash happened before the
  first log line reached the card, during the kubridge fixed-address probe, which then ran on
  every start. So kubridge is installed and loaded (the probe runs only when tai config lists
  it).
- A kernel-level reserve at a low address can take the whole system down, so it can't be
  probed in place: one address a run, with the log closed (written to the card) before each
  call.
- Test 43 = test 41 behaviour; the probe runs only with `PS2_PROBE_ADDR=1`.

### Hardware test 44 (2026-11-25): the fixed-address probe

- No crash in three starts (test 42's crash came from something else in that build: it tried
  all seven ranges in one start, including 0x00000000, 0x40000000 and 0x50000000).
- `kuKernelMemReserve` (kubridge) at **0x00100000 size 0x01F00000, 0x01000000 size 0x01000000
  and 0x10000000 size 0x02000000: all returned 0x80024804**, nothing reserved. So an app cannot
  own the PS2's low address range through kubridge, and the native build (docs/PLAN.md, B)
  must relocate the game's pointers (or add a base to every access), not rely on fixed
  addresses as the Windows port of the decomp does.
- Not yet tried: ranges 4-7 (0x20000000, 0x40000000, 0x50000000, 0x00000000); probe_next.txt on
  the card holds 3, and `PS2_PROBE_ADDR=1` is commented out in options.txt.
- Log: free memory at start: user 145 MB, cdram 112 MB, phycont 26 MB; ARM clock reported 500 MHz.

### Native build, pointer study (helper agent, 2026-11-25; numbers not re-checked by me)

Full report: scratch `agent_ptr/REPORT.md`. Main findings:

- The decomp's `.data` (779 KB) is about 99.6% byte-proven typed C under `data/`, not raw blobs;
  `.bss` is 1.9 MB of zeros. The Windows port ignores that C and loads the original image.
- 40,257 of 194,783 aligned `.data` words look like addresses. 26,457 of them sit in tables written
  as symbols (25,470 function pointers, 736 string pointers), so the ARM linker relocates them for
  free. About 428 table words are still raw `(void*)0x...`; about 1,213 plain-integer entries are
  confident pointers; about 990 are ambiguous; 696 are certainly integers.
- Recommended design, ranked: (1) link-time symbolisation plus a small runtime fix-up: keep the
  PS2's relative layout of data and bss in the ARM link script, rewrite the ~430 raw words and the
  confident entries as `(char*)&D_x + off`; find the real pointers by linking the PS2 build at two
  bases and diffing the images (about 2,000 words to review by hand); (2) a load-time pointer map as
  the fallback; (3) a fault handler only as a debug net; (4) a software memory base is not
  recommended (a compiler pass over 30k functions, slower on every access).
- Still fixed-address in the Windows port: 25,556 jmp thunks at PS2 function addresses, hardware
  pages (scratchpad 0x70000000, EE/GS registers 0x1000xxxx-0x1200xxxx, VU memory 0x11000000), and
  DMA address maths (`& 0x0FFFFFFF`, `| 0x20000000`) in about 110 source files. These need an
  emulation layer on the Vita. 291 asm functions need replacing (197 are kernel-call stubs).
- Main risk: the ~1,000 ambiguous words, and the hardware-page and DMA constants.

### Native build on Linux 32-bit (helper agent, 2026-11-25; not re-run by me)

Files: `native/linux32/` (README with the commands, REPORT.md). Reproduces the Windows port of the
decomp on this PC as a 32-bit static program: compiles (29,501 of 30,497 sources, the same 996 that
fail for ARM), links (12.7 MB, 29,220 functions with host code), maps PS2 RAM at 0x00100000, writes
the thunks, reaches `main` and the static constructors, then crashes in function 0x00574D78.
Reason (the Windows README's own known blocker): the matching decomp declares some functions
without the arguments the PS2 code passes in registers (`func_00572048(void)` calls
`func_00574D78()` without the pointer it was given). The fix is a tool that derives each
function's real arity from the retail code and rewrites the C; this is the main piece of work
before the game can run natively anywhere. Linux-only bug fixed: 82 game objects define libc
names (malloc, read, ...) and override glibc in a static link (`tools/collide.py` renames them).

## Native build: the missing-argument problem (2026-11-25)
- `native/tools/arity.py` reads the retail executable and finds, per function, which argument
  registers ($4-$11, $f12-$f19) are read before being written, counting calls (fixpoint, 9 rounds,
  28 s). 24,943 functions; 21,686 read at least one register.
- `native/tools/arity_fix.py` rewrites COPIES of the decomp sources: 2,490 definitions declared
  fewer args than the code reads; 1,613 definitions, 4,145 declarations and 4,131 calls extended.
  3,013 pass-throughs proven by the machine code; 1,179 "leaks" (register set by other code) get 0
  and are listed in report.json; 145 functions with float args skipped.
- ARM compile of the rewritten files (PRE=... in build_vita2.py): 3,732 / 4,076 compile. Left:
  header declarations in include/ not rewritten (hObject__send etc.), type conflicts between
  declarations (int vs void*), destructors, a few bogus_type. Next: rewrite include/*.h too,
  then rerun native/linux32 and check it passes func_00574D78.
- PC 32-bit run with the arity fixes (3,656 files overlaid, no new compile failures): the static
  constructors now pass func_00574D78 and `main` is reached (previously crashed there).
  Next crashes, each fixed in turn: (1) D_00616F24 (the .ctors table, in the code segment's tail)
  was linked as a code stub: resolve.py now treats every D_ name as data; (2) modern g++ ends a
  function that falls off its end with ud2, ee-gcc just returns: build_objects.py compiles C++ to
  assembly and turns ud2 into ret.
- Linux32 run, later steps: leave+ret (not bare ret) for the ud2 fix; resolve.py now finds C++
  methods by their func_ADDR file name (class names like D_00689E00 look like data addresses).
  Static constructors now run far enough to hit the real blocker below.
- **Blocker B-vtables (found 2026-11-25 night):** the decomp's C++ classes are compiled by modern
  g++ (Itanium layout: vptr -> 4-byte slots), but `_ZTV<class>` symbols are linked to the PS2's
  own vtable DATA at its PS2 address (ee-gcc 2.96 layout: 8-byte entries {s16 delta, s16 index,
  u32 fn}), and hand-written C (func_00577948 etc.) reads that PS2 layout (`vtbl + 0x10`, `->delta`).
  A host `base->reset()` therefore reads the wrong word and jumps into data (crash at
  func_004B14D0 -> func_0060B408 -> reset()). Both layouts cannot share one table. Options:
  (a) rewrite the manual VEntry code to host virtual calls and generate Itanium vtables;
  (b) make host virtual calls PS2-style (a compiler plugin / source rewrite of `virtual` calls to
  `CALL_VIRT(obj, idx)` reading the PS2 table) and keep the PS2 data tables; (b) is more
  mechanical and keeps pointers in game data valid. Not started.

- **B-vtables, size of the problem (2026-11-26):** the decomp has 490 `__vtable` data symbols, and 1,726 source
  files hold hand-written PS2-layout dispatch (`struct VEntry {s16 delta; s16 index; fn}`), against ~2,300
  files that use real `virtual`. So the manual style is the common one: the least work is option (b), keep the
  PS2 tables and make the few real-`virtual` call sites read them, not (a) rewriting 1,726 files.
- **Renderer map:** see docs/RENDERER_MAP.md (first static pass: only 89 of 3,641 render-unit functions touch
  DMA/VIF/GIF/GS registers).
- **Movie B-skip freeze:** not solved. Needs a PC run (recipe: games/gt4 + disc.iso rebuilt from the card's
  gt4.iso.0-2, `PS2_MOVIE_SKIP_B=force`, `--frames-dir`) that prints the buffers at 0x654D70/74/7C while
  skipping. Not done because the PC has no disc image and disk was nearly full.

- **B-vtables, first working approach (2026-11-26, native/linux32):** the `_ZTV<class>` symbols are no longer aliased
  to the PS2 tables. `resolve.py` collects them, `tools/vtmap.py` asks g++ (`-fdump-lang-class`) for the Itanium
  layout of each class and maps every Itanium slot to the PS2 slot (ee-gcc 2.96 has one slot per virtual destructor,
  Itanium two), `tools/genvt.py` writes `gen/vtables.c` (54 host tables, all 54 classes mapped), and `runtime/main.c`
  fills them at start-up from the PS2 tables (an 8-byte entry {s16 delta, s16 index, u32 fn} per slot, the first entry
  = typeinfo, functions from table + 8). The PS2 data tables stay valid for the hand-written VEntry code.
  Two more resolve.py fixes: constructors/destructors of classes named after a data address (`D_00689D90`) map to
  their `__asm__("func_ADDR")` label, and a method named `func_ADDR` takes that address, not its class's.
  Result: the 32-bit Linux build now gets through all static constructors and runs game code from `main`
  (func_00107F08 -> 004AE1B8 -> 004ACC68); the next crash is a null `this` (fault address 0x3c) in func_004B0708.

- **Native build, next blocker (2026-11-26 evening): functions with no host C.** After the vtable fix, `main` runs game
  code and stops at func_00578968 (a C-like SDK/libc function in 0x55xxxx-0x57xxxx, no decomp source yet):
  its logging stub returns 0 and the caller dereferences it (null + 0x3c). 1,222 PS2 functions have no host C
  (20 were hit before this crash: 005763B8, 00572438, 005B28F0, 00572C40, 00568230, 0055E948, 005B72A8, 00576140,
  00556BB8, 0057FBEC, 00327578, 00576418, 00576640, 002E3100, 0025C560, 001C53C8, 0012C250, 005B1028, 00578968).
  Two ways forward: (1) write each by hand from the MIPS (thread/semaphore/heap wrappers are small, the
  kernel.c pthread layer already exists), or (2) a hybrid: our own recompiler's output (engine/generated/gt4/unit_*.cpp)
  already contains every function; a stub could load its arguments into a `Cpu`, call the generated
  `unit_XXXX(c, block, 0)` and return `v0`, if `g_ram` is made the identity mapping (PS2 RAM mapped at its own
  addresses in the Linux32 process, which it already is). (2) would remove the whole 1,222-function gap at once
  but couples the two runtimes; try it on one function first (func_00578968).

- **Native build, 2026-11-26 night (native/linux32): 996 compile failures -> 34, static init + ADHOC init run clean.**
  What it took, in the order found (each is a tool in native/linux32/tools, run by `pipeline.sh N` / `relink.sh N`):
  1. *PS2-only inline asm* (hostfix.py): sqrt/abs/min/max/rsqrt/cvt/mtc1/mfc1, sync/ei/di/nop, gp moves, mfc0/cfc2 ->
     plain C; 128-bit `mode(TI)` typedefs -> the port's 16-byte struct; `__builtin_stdarg_start` -> `va_start`;
     duplicate libc prototypes dropped; `throw()` on virtual destructors dropped. Compiles a rewritten copy
     (build/port/hostsrc), the decomp sources stay untouched.
  2. *SGI STL headers* (stlfix.py + the map/set/list forward declarations): modern g++ needs `this->` for members of a
     dependent base, `typename` in two out-of-line definitions, and the friend `operator==<>` templates declared first.
  3. *void functions whose PS2 callers read $v0* (retuse.py finds them from the disassembly, retfix.py makes 185 of
     them `return` their last call).
  4. *Constructors with an `__asm__("func_ADDR")` label* (ctorlabels.py): g++ ignores asm labels on constructors, so
     each object's undefined `_ZN7ManagerC1Ev` is renamed to the label its own source gives (class names repeat).
  5. *ODR clash* (localweak.py): hundreds of sources declare their own `struct Base/Elem/Container/Str`; the linker
     merged the inline members, so func_00327A80 ran another file's Container constructor and left the pool object
     without a vtable. Weak functions nobody else references are made local, COMDAT groups dissolved. A 3-file test
     reproduces it (11 instead of 12).
  6. *Missing arguments* (native/tools/arity_fix.py with arity.json, 272 files): `func_005779C8(void)` called
     `func_00577A90()` without the pointer that on the PS2 is still in $a0.
  7. *SDK functions without C* (runtime/sdk_host.c, from Ghidra): thread object creation, SIF init, a few helpers.
  Run 12: all static constructors and the ADHOC pool init pass with no stub hit; the next crash was fixed by step 6.
  Remaining compile failures: ~14 sources with VU0 macro-mode asm (lqc2/sqc2/vmadd*), 4 C++ exception sources.
  Iteration is slow (a relink is ~15 min: nm over 30,000 objects; now cached) - batch changes.

- **Native build blocker found (2026-11-26 22:00): the C++ object layout differs from ee-gcc 2.96.** `func_00577948`
  (hand-written VEntry code) reads the vtable pointer at object offset 4 (ee-gcc 2.x puts the vptr AFTER the data
  members declared before the first `virtual`, `struct func_00577DF0 { s32 m0; virtual ~...(); }` -> vptr at 4);
  modern g++ (Itanium ABI, and MSVC) puts it at offset 0. A class built by a host-compiled constructor (here
  `D_00689E00::D_00689E00`) is then read wrongly by every raw-offset function that touches the same object
  (run 15 crashes jumping into a host stack word). At least 288 sources have data members before the first
  `virtual` (1,510 mention `virtual`). Fix options, none cheap: (a) build the C++ with a gcc 2.95/2.96-ABI i386 compiler
  (old front end = same layout and old mangling, but gcc 2.95.3 must first be built on a 2026 host); (b) a source
  rewrite of those classes to explicit `void *vptr` members at the PS2 offset plus hand-written virtual calls
  (it undoes what the decompilers chose to write); (c) a g++ plugin/patch for vptr placement (none exists).
  The Vita ARM build has the identical problem (arm-gcc is Itanium), so this decides track B's feasibility, not the
  PC spike. Everything else on the way (compile errors, STL, ODR, arity, SDK functions) was solvable and is scripted.

- **Track A experiment switch (2026-11-27, untested on the Vita):** `PS2_SKIP_FBP=11936,12576` in options.txt drops every
  draw into those frame-buffer bases (hw.cpp, `draw`). It is a measuring switch: the picture is wrong on purpose. Compare
  the race fps in log.txt with and without it, one list per run, to see which post-effect buffers cost the frame rate
  (bases seen in the race: 11936, 12224, 12576, 14464). Off unless set.

- **PC race replay, what costs the render thread (2026-11-27, frames 0-5300, last 300-frame interval, Mesa):**
  render thread 108 s of draw work: texture decodes 27 s (glTexImage2D 17.5 s), GL draw calls 20.6 s, downloads 39.9 s,
  uploads 12.5 s. `PS2_SKIP_FBP=12224,12576,11936` (the effect buffers) cut batches only 14% (framebuffer switches 95k -> 73k),
  so those three are not the main cost. Downloads are 37% of the render thread and ~45 a frame; each is a GPU wait, which is
  what hurts on the Vita:
  - CPU writes that read a target back: 8,403 (11.9 s): small 8x2 / 24x24 / 216x24 writes at bp 14688-16200 over
    64x64 / 64x192 targets (HUD-sized textures the game draws into, then patches).
  - Texture downloads (stats line fixed: it now counts only real downloads): top is `tbp 7760 psm 14 64x64 filtered` read from
    the 640x224 target at bp 7744, 1,812 times (6 a frame). It is PSMT4 at a half-page offset (block 16), so the PSMT8
    in-place path (`kRemap`, page aligned) does not apply; a PSMT4 version needs a second table (address4) and a
    sub-page start. Others: `tbp 12354/12358 psm 14 64x32` from bp 12224 (217+95), `tbp 2240 1024x512` (138).
  - CLUT downloads: page 243 in bp 7744, 13,270 times; page 507 in bp 0, 4,901.
  - Decodes: `tbp 10884 psm 13 512x512` 1,184 times (4.3 s), the Z copy `tbp 2240 psm 31 640x448` 498 (2.3 s).
  Not changed tonight: every one of these paths was tuned in tests 36-41 and a change cannot be checked on the Vita now.
  Next candidates, in order: (1) PSMT4 in-place read at a sub-page offset (kills ~2,600 downloads per 300 frames),
  (2) the page-243 CLUT downloads (13,270), (3) CPU-write patches into small targets by a sub-upload instead of a read-back.

- **PSMT4 textures read in place from a 32-bit target (2026-11-27, for test 47):** a PSMT4 texture whose pages lie inside
  a PSMCT32 target is no longer downloaded and decoded: the shader (`pal_index`, `u_rp.w = 1`) finds each texel's nibble
  with a 128 x 160 table (`make_remap4_table`: texel -> word/byte/nibble of its 8 KB page, and word -> pixel of a CT32
  page), adding the texture's block offset, so any sub-page start works (the PSMT8 path needed page alignment).
  PC race replay (0-5300 frames, same presses): texture downloads 4,623 -> 2,797 (26.8 s -> 9.6 s), but CLUT loads now
  read the same target back themselves: CLUT downloads 24 -> 2,492 (0.08 s -> 5.4 s); render thread download time
  39.9 s -> about 27 s. All 17 saved frames (every 300) are pixel-identical to the run without it.
  `PS2_NO_REMAP4=1` in options.txt turns it off. Needs the Vita to check that its shader compiler takes the new branch.

### Hardware test 47 (2026-11-27) and the test 48 benchmark build

- Test 47 (PSMT4 in-place read): the new shader compiled on the Vita (8 programs with `remap 1`, none FAILED) and the race frames
  look right (screenshots at the race start). No speed gain: race 1.5-2 fps, about the same as test 46 (log_test46: 2.0-2.1).
  The render thread per 30 s: draw 14 s, GPU wait 11.5 s, download 8.6 s (CPU writes 5.4 s of it), uploads 4 s.
  So the GPU, not the read-backs, is the limit; ~18 framebuffer switches per race frame at ~35 ms each is still the open question.
- Test 48 (self-running measurement, `PS2_BENCH`, options.txt on the card): one launch plays the PC replay's menu path into the race
  and changes a switch every 100 emulated frames: flat shader (`flat=1`), no draws at all (`all=1`), the effect buffers' draws
  dropped (`skip=12224+12576+11936`), the PSMT4 read off (`remap4=0`). `[bench]` lines in log.txt carry the frame and clock
  (ms) of each change; the speed of a stretch = frames / clock difference. `--run 6000` ends it. On the PC the same timetable ran
  (flat 12.2 s, normal 12.4 s, no draws 8.2 s per 150 frames, one-thread replay).

### Hardware test 48 (2026-11-27) and the changes for test 49 (not run on the PC, by the owner's rule)

Test 48: the benchmark never started. Its timetable counted shown frames from boot (5250+), the
race was on screen by about frame 1650, and the run was stopped at 1750. Race 1.3-1.5 fps. The
cyan striped frame at the race start (screenshots of tests 47 and 48) is older than the PSMT4 change.
Render thread per 30 s in the race: draw 15.1 s, upload 7.3 s (1,341 uploads, mostly small
targets bp 16064 and 15872), GPU wait 8.8 s, download 2.5 s.

Changes (each switchable from options.txt):
- **Uploads without a GPU wait.** A target that has its framebuffer gets RAM's pixels by a draw
  from a staging texture instead of glFinish + a CPU write into its texture memory
  (`PS2_UPLOAD_WAIT=1`: the old way). The log line "uploads since last" ends with how many went
  this way.
- **Small CPU writes without a read-back** (`PS2_NO_PARTIAL=1` off): a PSMCT32 image transfer of
  at most 64 x 64 pixels over a page a 32-bit target drew on, forming one rectangle in it, is
  sent to GL as those pixels once RAM has them (apply_written). Log: "small CPU writes sent to GL".
- **PSMT4 in place from PSMZ32 targets** (the race's effect buffer bp 12224): `u_rp.w = 2` and
  columns 64-127 of the remap4 table. **CLUTs kept on the GPU in PSMZ32 targets** (bp 13664).
- **CLUT loads:** 256-entry 32-bit CSM1 loads read a fixed table of 256 offsets.
- **Game float maths on the VFP unit** (ps2/fpu.hpp, `PS2_EXACT_FPU=1` turns it off). The EE
  and VU1 threads set FPSCR to round toward zero + flush to zero (the PS2's rounding; PCSX2
  does the same) and fp::add/sub/mul use one hardware operation, falling back to the exact
  integer code for exponent-255 inputs, results at the largest float, and subtractions where
  the PS2 drops 1 bits of the smaller operand (it keeps one guard bit). Checked on the PC with
  SSE in the same mode: 40 million random pairs (26.5 million adds on the fast path), 0
  differences from the exact code for add and mul; without the subtraction rule 11 million adds
  differ, so the test sees them. The render thread (vitaGL) keeps the normal mode.
- `PS2_BENCH_RACE=1` makes PS2_BENCH frames count from the first race colour filter draw;
  `PS2_TRACE_FRAME=N` logs every GS event of frames N and N+1 (with GPU waits and framebuffer
  switches).
- Vita link: vita-elf-create failed with "Cannot allocate 4392 bytes for SCE data at end of
  segment 0". Fixed by linking with 64 KB pages and an 8 KB pad (engine/host/vita.cpp).

### Native build: the C++ layout compiler (2026-11-27)

- ee-gcc 2.96 (decompme's build, `~/tools/ee-gcc2.96`) on small test classes: the vtable pointer
  goes after ALL data members of the class that introduces virtuals, wherever the first virtual is
  declared (`struct{int a; virtual f(); int b;}` -> vptr at 8; `struct{virtual f(); int a;}` -> 4;
  `struct D: P {int d; virtual f(); int e;}` -> 12). Bases are laid out in declaration order, and a
  later polymorphic base shares its vptr (`struct F: P, A` -> A at 4, vptr at 12).
- GCC 15.2 with vitasdk's patches plus a class.cc change (`~/tools/gcc-vptr`): with
  `GCC_PS2_VPTR=1` in the environment, cc1plus places the vptr after the data members, and only the
  first direct base may be the primary base. Classes from system headers keep the Itanium layout.
  It warns ("PS2 layout: ...") for the two cases that still differ from ee-gcc: a polymorphic base
  that is not the first base, and virtual bases.
- **Checked over the whole game (2026-11-27):** the 1,495 sources of the waimate fork that use
  `virtual`, compiled for the Vita with the patched cc1plus (`native/arm-compile/build_vita2.py`,
  `GCC_PS2_VPTR=1 GCC_PS2_VPTR_REPORT=1`, `-fsyntax-only`): 1,491 compile (the same 4 failures as
  before the patch), and the only classes the patch cannot give the ee-gcc layout are `istream` and
  `ostream` of the game's own old iostream library (virtual bases; 49 files of src/libstream). No
  game class has a polymorphic base after a non-polymorphic one. The probe classes give the same
  sizes, vptr stores in constructors and virtual-call loads as ee-gcc. Matching by class name against
  the retail constructors (`native/tools/retail_vptr.py`, 477 classes; 274 store the vptr at 4, 42
  at 0) only works for 17 classes, because the decomp's local classes have generic names (Obj, Base).
  Next for track B: build the linux32 objects with this layout too (needs the same patch on an
  i386/x86-64 GCC) or go straight to the Vita link, and the pointer relocation (the Vita refused the
  PS2 address range in test 44).
- **Cyan striped frame at the race start (tests 47, 48), lead only:** in that stretch of the test 48 log
  the only "not exact" draws are ~280 FBW 0 page-by-page draws that write the frame's alpha only
  (fbmsk 00FFFFFF, PSMT8 texture tbp 14852, 64 x 32 / 56 x 32 / 8 x 32 boxes), which into_page moves
  into the target holding each page; it picked the 1024-wide bp 0 bw 16 view, not the 640 x 448 frame.
  The glitch is on the same 64 x 32 page grid and looks like a destination-alpha crossfade with wrong
  alpha. Needs a PS2_TRACE_FRAME trace of the transition frames to confirm.
- **Lead for the 20-35 ms framebuffer switches (2026-11-27, from the vitaGL source, not yet on
  the Vita):** vitaGL creates every framebuffer's GXM render target with `scenesPerFrame = 1`
  (gxm.c `gxm_fbo_rt_size`). That value is how many scenes on one render target GXM can have
  in flight; with 1, a new scene on a target has to wait for the GPU to finish that target's
  previous scene. GT4 draws into its effect buffers several times a frame, so each hop would
  drain the GPU pipeline, which fits "the cost is the switch, not the pixels" (tests 40-48).
  window.cpp now calls `vglSetupRenderTargetScenesNum(1, 8)` before vglInitExtended (4 if 40
  targets at 8 scenes would need more than 32 MB; the log prints GXM's figure), and
  `PS2_FBO_SCENES=1` gives the old behaviour for an A/B run. This is a hypothesis to measure:
  compare race fps and "GPU wait" with and without it.
  **Correction (same day):** test 48's render-thread lines show "GL draw calls" (where a
  vitaGL scene-start wait would be counted) at only 0.8-3.2 s per 30 s, against GPU waits
  (glFinish) of 8.8-16.8 s and uploads of 3-12 s. So this can only be a small gain; the 20-35 ms
  per switch of test 40 was measured on page hand-offs, which wait for the GPU themselves. The
  main question stays what the GPU spends its time on (every glFinish waits for all of it):
  test 49's GPU time line (per target) and the flat-shader benchmark answer it.
- **Fetch shaders without the bit loops (2026-11-27, compile-checked, not yet on the Vita):** every
  FETCH program (blend, DATE or FBMSK done in the shader) ran the FBMSK step as 8 calls of `band()`,
  a 10-step loop of floors and divides per call: several hundred GPU instructions a pixel, even when
  the mask was all 0 or all 255. Whole-byte masks never reach the shader as partial ones
  (`partial` in run()), so only programs with a mask that keeps single bits now get them
  (`kMaskBits`, bit 30); the others do `o = mix(o, d, u_mask / 255.0)`, which gives the same bytes.
  Plus a debug line "pixels shaded by program": the triangle area each program covered in the
  last 30 s, so the next log says which shaders the GPU spends its time on.
- **Native build: the compiler now reads PS2 vtables (2026-11-27, native/gcc-ps2-layout patch
  0002, `GCC_PS2_VTABLE=1`).** Virtual calls on game classes load the 8-byte ee-gcc entry
  (vptr + 8 * (K + 1)), pass this + delta, and destructors take (this, flags); GCC no longer
  emits its own tables for those classes, so `_ZTV<class>` can be linked to the game's table - 8.
  This removes the need for the linux32 start-up tables (genvt.py), which could not be right for
  an object made by host code and then dispatched by hand-written code (both styles touch the
  same classes). Checked by running ARM code under qemu-arm (tests/run.sh): all 8 checks pass.
  Left: generated `func_ADDR(this, flags)` destructor entry points, the link-time `_ZTV` aliases.
- **Test 49 VPK on the card (2026-11-27 19:09).** The options.txt on the card is the self-running
  benchmark (copy in options_bench49.txt; options_normal.txt is the normal one): menu path as in
  test 48, then from the race start (`PS2_BENCH_RACE=1`) a switch every 100 race frames: flat
  shader, back, no draws, effect buffers skipped, back, PSMT4 read off, back. What to read in
  log.txt: `[bench]` lines (fps of each stretch), "GPU time since last" (busy ms per target, from
  the GPU's own scene-done writes), "pixels shaded by program", "[window] framebuffer render
  targets: N scenes" and the GXM render-target sizes. Contains everything listed under test 48's
  changes plus the vitaGL scene hook, 8 scenes per render target, and the band()-free fetch shaders.

### Hardware test 49 (2026-11-27): the race is held by the VU1 thread, not the GPU

Self-running benchmark from the race start, 100 race frames per stretch:

| stretch | time | fps |
|---|---|---|
| flat shader | 77.6 s | 1.29 (41 new shaders built during it, 9 s) |
| normal | 68.5 s | 1.46 |
| **no drawing at all** (`all=1`) | 68.5 s | **1.46** |
| effect buffers skipped | 68.8 s | 1.45 |
| normal | 68.5 s | 1.46 |
| PSMT4 read off | 69.2 s | 1.45 |

- Drawing nothing gives the same speed, so GPU shading and the render thread do not set the
  pace. Without drawing, the render thread is idle 64% (normal: 23%) and its timed work falls
  from ~25 s to ~8 s per 33 s.
- `[speed]`: emulation idle 78% (it waits on space in the VU ring), **VU1 idle 0%**. PSVshell
  shows core 2 (the VU1 thread) at 100%, the others at 26-69%. So the VU1 thread (VIF unpacks +
  VU1 microprograms + GIF output) is the limit.
- The sampled lines are misleading here: the sampler only gets the CPU when the threads on its
  core block, so it saw the VU1 thread "waiting on the render ring 100%" and the render thread
  "in present 90%". Timed counters are needed (added for test 50: `[vu] VU1 thread ms since last
  (timed ...)` and `[vu] VU1 programs since last`, per entry address, waits taken out).
- GPU time line works: 10.7-16.8 s busy per 33 s, 60-70% of it on the 640 x 448 frame (bp 6720).
  Pixels by program: palette programs (bits ..0AB9) shade the most, about 650 Mpx per 33 s.
- The 8-scene render targets cost 624 KB each (GXM's figure; 1 scene: 140 KB).
- Still visible: the red/cyan striped frame at the race start and a smeared block in the
  bottom-left corner of the race (by the fuel gauge).
- **Cause found for the slow VU1 code:** the VU float helpers (`vu_ops.hpp`, GCC vector types)
  compiled to 4 scalar VFP instructions per 4-lane op, because GCC only uses NEON for float
  vectors with -funsafe-math-optimizations. vu1_002.cpp: 2,971 scalar float instructions,
  339 KB of code.

## Test 50 results (VU1 in NEON), test 51 and test 52 builds (2026-11-27)

Test 50 (NEON VU1 maths + VU1 timing), race benchmark, 100 race frames per stretch:

| stretch | time | fps |
|---|---|---|
| flat shader (built during it) | 42.8 s | 2.34 |
| normal | 43.0 s | 2.32 |
| no drawing at all | 31.2 s | 3.21 |
| effect buffers skipped | 29.4 s | 3.41 |
| normal | 38.0 s | 2.63 |
| PSMT4 read off (remap4=0) | 33.6 s | 2.98 |

- The NEON change took the race from 1.46 to 2.3-3.4 fps. The race screenshots are intact.
- The race is now limited by the render thread (GPU 17.5 s busy per 30 s, 891 Mpx shaded: about 50 Mpx/s,
  so the fragment shaders are the cost) and, with no drawing, by the VU1 thread (about 3.2 fps).
- VU1 programs by time (30 s window): entry 27A8 3.4-5.0 s (140 us a call), 1C78 1.2-2.6 s,
  2978, 2908, 10A8, 2058, 2300, 0B48, 1C50, 0080. They are 12 variants of one mesh program.
- Menus (no movie): the emulation thread is the limit: game code 57%, IOP 15%, GS download waits 15%,
  waits on present 8%. The profile is flat. See docs/STUDY_MENUS.md for the study agent's analysis.

Test 51 (built, on the Vita, backup GT4Vita_test51.vpk): cheaper NEON clamp (`vclamp`), lane broadcast
(`vlane`), `vftoi` in NEON, scheduling and GCSE on for the VU1 units. The hottest VU1 loop (entry 10A8)
went from 803 to 507 ARM instructions. Plumbing for hand-written VU1 programs, checked on the Vita
against the translated ones every PS2_VU_NATIVE_CHECK-th call (default 64), exists but no program is
registered yet (a second hand-generated version would gain about 1.5x on a VU1 that is no longer the
race limit).

Test 52: flip cycle 2 outside races (PS2_MENU_FLIP2=0 turns it off; only on the retail GT4
executable: the setter at 0x107AB8 is checked), `dispatch.cpp` shifts instead of dividing, and new
log lines for the IOP: `[ee] IOP code by exact PC`, `[ee] IOP code by thread entry` and
`[iop] 100000 library calls ... most called`. They tell which IOP thread keeps the IOP busy
(about 40% of its time in menus).

What the flip cycle does: the game waits for 2 vblanks per turn instead of 1 (as it does itself in
its media scenes). The vblank counter ("fps" on the overlay) roughly doubles because each picture is
shown for two vblanks; the number of new pictures per second does NOT go up, and IOP work per turn
doubles (it follows emulated time). Game speed relative to real time goes up.

### Track B: full ARM compile and symbol census (2026-11-28)

- `build_vita2.py` over all 30,497 waimate sources with the arity-fixed copies (PRE), the patched
  cc1plus (`GCC_PS2_VPTR=1 GCC_PS2_VTABLE=1`) and the Vita hardfp compiler: **30,455 compile, 42 fail**
  (the same 42 as before: 10 asm constraints, 3 `__builtin_args_info`, 2 `__builtin_eh_return`,
  2 `unable to emulate TI`, VU0 `vcallms`, a few strictness cases).
- Symbols over all 30,456 objects (nm): 35,566 defined, 45,014 referenced, **29,830 referenced but
  not defined**: 25,018 `D_xxxxxxxx` (game data and bss not lifted to C; they live in the retail
  image), 2,141 `func_xxxxxxxx` (asm and non-lifted functions), 1,604 `_Z...` (C++ library and
  vtables), the rest libc/libgcc/`__aeabi_*`. 1,825 symbols are defined more than once (the
  decomp's local statics and per-file helpers; they need `localweak`/rename as in linux32).
- Meaning: the code side builds. What stops a run is the data side: 25,018 data symbols must be
  placed in a guest-memory image at their PS2 offsets, and the Vita cannot map 0x00100000
  (test 44). So the next gate is the pointer scheme: either relocate the image's absolute pointers
  by a load-time base (`native/tools/pointer_map.py` classifies them) or put a base add in every
  access. Not decided; each needs a real link and a Vita run to prove.
- Not done tonight: the link, the kernel/SIF/GS layer, the renderer. No game code was run.

### Track B: the study, the pointer decision and test 54 (2026-11-28)

- `docs/STUDY_DECOMP.md` (study agent, 478 lines) is the reference now. Main points: no scheme that
  needs the Vita to grant PS2 addresses can work; the **biased-pointer hybrid** is the chosen path:
  keep the recompiled runtime as the base, run decomp-compiled ARM functions on guest memory through
  typed guest pointers (guest address = host address - constant, one add per access), replace
  functions one at a time, each checked by the shadow harness. Host-pointer link-time symbolisation
  stays the all-or-nothing alternative (8-14 weeks, needs ~1,950 functions that have no C).
- New blockers found there and handled/queued: `-fno-short-enums` added to build_vita2.py (done);
  `long` is 64-bit in ee-gcc (1,182 files, not done); 140 files with literal PS2 addresses.
- Honest expectation: the first hybrid natives (inflate, libstream locks, symbol lookups, SPEC
  rows) are worth 12-20% of menu time together, not 30 fps; race fps needs the render/VU1 side.
- **Test 54** (on the card as GT4Vita.vpk and GT4Vita_test54.vpk) = test 53 plus one log line,
  `[vita] address map: code, data, stack, malloc 1/32 MB, mem block 32 MB, g_ram`. It answers where
  the Vita puts this app's memory (study step 1) on the owner's next normal run.

### Test 54 results (2026-11-28): address map, race bench

- Address map of the app: code 0x81054369, data/bss 0x83c03d48, `g_ram` 0x83c11dc0, stack 0x866ffd60,
  malloc 0x86a06160 / 0x86b06168, a 32 MB mem block 0x8e800000. All user memory is in 0x81000000-0x8FFFFFFF;
  nothing near 0x00100000, so only the biased-pointer scheme works (guest a = host - g_ram).
- Race bench (100 race frames per stretch): flat shader 2.67 fps, normal ~2.2, **no drawing 4.6**, effect
  buffers skipped 3.8, normal again ~2.2-2.6. So the VU1/emulation ceiling is now ~4.6 fps (was 1.46) and
  skipping the blur/bloom buffers is worth about +50%. Emulation thread waits 89-92% on the VU ring.
- Next lever for races: less geometry per frame (draw distance, LODs): study agent writes docs/STUDY_LOD.md.

### Test 55 files (2026-11-28, no new VPK): LOD pokes via the existing --patches option

docs/STUDY_LOD.md (study agent, static analysis, nothing measured): the game's own draw-distance
controls are data words. `patches_lod.txt` (card: data/gt4vita/) pokes `tex_level` 0x6238B0 = 1
(scenery level 1, every vblank), `farClip` 0x623890 = 1 (cull instead of clip at the far plane) and the
in-model LOD threshold 0x6238A4 = 400.0. `options_lod.txt` = options_fast_race.txt + `--patches`.
To try: rename it to options.txt, play a race. Compare race fps with test 54's 3.8 (effects skipped
only). Code-word patches in the study (jr ra for mirrors/shadows) do NOT work on the recompiled
game (translated code is not read from guest memory); they would need native hooks.

### Test 55 results (LOD pokes) and test 56 build (2026-11-28)

- LOD pokes (tex_level 1, farClip 1, threshold 400.0) with effect buffers skipped: race 2.0-2.8 fps, VU1
  calls per 30 s fell (301k -> 218-263k) but each call got slower (27A8: 103 -> 128 us) and total
  VU1 time stayed ~10-12.6 s. No gain over test 54 (effects skipped alone: 3.8 fps in its stretch;
  the stretches are different parts of the race, so this is not a clean A/B). The pokes are kept as
  patches_lod.txt but options.txt is back to the test 54 bench.
- The log shows the real limit now: the **render thread is 100% busy** (GIF packets 31.6 s per 30 s):
  CLUT loads 10.2 s, image transfers 3.0 s, sampled: GIF packets 34%, texture decodes 15%, CLUT loads
  11%, GPU wait 10%, draw calls 8%. VU1 thread waits 12.4 s on the render ring. GPU busy 10.6-12.6 s.
  CLUT downloads are only ~0.5 s, so the 10 s are CPU work inside `load_clut` (the 256-entry copy
  should be ~1 us each).
- Test 56 (on the card as GT4Vita.vpk / GT4Vita_test55.vpk file name is the same build) adds
  `[gs] CLUT loads since last: N seen, N left on the GPU or skipped, N done on the CPU, X ms in
  before_clut_load/before_read`. Read that line next: if X is most of the 10 s the cost is the flush
  inside before_read, if not it is the copy loop or the timer reads.

### Test 55 results and the test 56 build (2026-11-28)

- Test 55 log (bench options of test 54, with the CLUT counters): 86,154 CLUT loads seen per 30 s,
  58,392 left on the GPU or skipped, 27,762 done on the CPU; before_clut_load/before_read take
  2.0-2.7 s of the 4.6-5.3 s "CLUT loads" time. Render thread, same window: draw 13.2-14.5 s (texture
  decode 3.9-4.3), uploads 6.2-7.3 s (26.8 Mpx of 29.5 Mpx into the 640 x 224 Z-format effect buffer
  bp 12224, 3,810 uploads), downloads 2.6-4.0 s, GPU wait 7.0-8.4 s; GPU busy 16.8-17.3 s, 70% of it
  on the 640 x 448 frame. Bench stretches (100 race frames): flat 2.7 fps, normal 2.2, no drawing 4.6,
  effect buffers skipped 3.9, normal 2.7.
- **Test 56 = the one final build** (GT4Vita.vpk, copy GT4Vita_test56.vpk): in a race (colour filter
  drew in the last 2 s) draws into the effect buffers bp 12224/12576/11936 are dropped by default
  (`PS2_FAST_RACE=0` keeps them); VIF1 V4-32 unpacks without skipping copy whole runs of quadwords;
  CLUT counters as in 55. options.txt on the card is the normal one (bench options saved as
  options_bench55.txt). Expected: races 2.2 -> ~3.9 fps if the stretch result carries over; not yet seen.

### Test 57 (2026-11-28): wild experiments, all switchable (owner away: "just try")

- `PS2_NEAREST_PAL=1` (step `nearest=1`): palette textures (PSMT8/T4) are read without bilinear, 2 dependent
  reads a pixel instead of 8; blockier textures. `PS2_SKIP_FB=6720:2+...` (step `skipfb=`): draws into a base
  with that width are dropped (bp 6720 bw 2 = the 128 x 256 map, 2.4-2.9 s of 17 s GPU time in test 55; cars may
  look wrong). `PS2_FAST_RACE=0` / step `fast=0`: effect buffers drawn again.
- Card: options.txt = self-running race bench (copy options_bench57.txt): from the race start, 100 frames each:
  fast race (baseline), nearest palettes, nearest + skip 6720:2, baseline, fast race off, fast race on. Read the
  `[bench]` clock lines for fps per stretch. options_wild.txt = both experiments on for normal play;
  options_safe.txt = normal (test 56 behaviour).

### Lower internal resolution: what I looked at while the owner was away (2026-11-28, nothing built)

Owner finding: a lower display setting made the menus run faster. The race frame is 640 x 448 (bp 6720 bw 10), GPU
time on it 8-12 s of 17 s per 30 s. Options considered for a renderer-side "render scale":
1. Real scaler (target allocated at s * size, viewport/scissor scaled): touches 23 GL sites in hw.cpp (viewport
   at 1577, 2109, 3076, 3993; scissor 3083; uploads, downloads, target copies, texelFetch users such as the
   CLUT-in-target reads and the PSMT8 remap). Only safe for a target nobody reads by texel or from the CPU;
   the 640 x 448 frame is also read back (texture downloads 4-5 Mpx per 30 s, crossfade copies). Needs a
   resample on every upload/download of a scaled target. Largest change, best saving (shading cost / s^2).
2. Field rendering by `discard` on alternate rows: does NOT save shading on the SGX (discard masks output, the
   shader still runs), and leaves combing. Rejected.
3. Field rendering by a stencil stripe mask (stencil test fails before shading on a tile-based GPU): would save
   half the pixels, but needs a stencil surface on the frame target and a stripe mask per frame; unknown in
   vitaGL's depth/stencil handling. Not tried.
Plan: option 1 for the main frame only, behind PS2_RENDER_SCALE (off by default), after the test 57 bench says
how much the cheaper palette reads already give.

### Test 57 results (brother's run) and the test 58 build (2026-11-28)

- Bench stretches (100 race frames): baseline 1.82 fps (warm-up), nearest palettes 1.9, nearest + skip 6720:2 2.6,
  baseline again 3.2, fast race off 2.5. GPU cost per Mpx fell ~28% with nearest palettes (18.7 vs 26 ms/Mpx) but
  fps did not rise: the render thread is the limit (36 s of GIF packet time per 30 s with nearest on). So the
  GPU is not what holds the race; nearest palettes are not worth their look. Fast race confirmed (+28%).
- Render thread sampled: GPU wait 36%, GIF packets 16-25%, texture decodes 13%, uploads 10%, image transfers 8-14%.
  RAM-changed uploads: 1,715-5,809 per 30 s costing 8.3-9.6 s, 4.8 ms each, because each does `gpu_wait()` (writes
  straight into texture memory); 31 of 33.6 Mpx go to the effect buffer bp 12224 even though its draws are dropped.
- Test 58 (GT4Vita.vpk; copy GT4Vita_test58.vpk): `PS2_NO_EFFECT_UPLOAD=1` / step `noup=1` drops those uploads in a
  race; `PS2_PAL_CPU=1` / step `palcpu=1` decodes palette textures that live in RAM with their CLUT on the CPU (once
  per texture and CLUT) and samples them with hardware bilinear. options.txt on the card = the bench (options_bench58.txt):
  baseline, noup, palcpu, baseline, both, baseline.

### Test 58 results and the test 59 build (2026-11-28)

- Test 58 log (short, 2 bench steps): the race was a different one, with the effect buffers at bp 13632/13664/13696
  (Z-format, 640 x 224), not 12224/12576/11936, so "fast race" and "noup" did nothing there (1.8-1.9 fps). The bases depend on
  the race. Test 59 recognises them by format instead: a 640-wide Z-format (PSMZ32/Z24) colour target, 224 high.
- Test 59 bench (options.txt on the card, copy options_bench59.txt): old behaviour, effects off, + no uploads, + CPU
  palette decode, no uploads only, old behaviour again.

### Test 59 results, test 60 build (2026-11-28)

- Test 59 bench (clock-time per 100 race frames): old 1.88 fps, effects off 2.53, + no effect uploads 2.57, + CPU palettes 2.45, no uploads
  again 3.88 (later on the track, so stretches are NOT comparable: the same setting ran 1.5x faster further on). Conclusions: effects off by
  format works (+35%); noup and palcpu do nothing measurable (upload cost is per-upload GPU waits on the small 64-wide targets, not the
  effect buffer); nearest palettes only cheapen the GPU, which is not the limit. Screenshot of a race with these on looks right (Nuerburgring).
- Menus: CORRECTION (owner, same day): menus run at about 20 fps on the overlay, not 35-45 (I had read early log windows that were intro movies). The goal of a stable 30 is NOT reached. The race (2.5-3.9 fps)
  is the open problem, and it is held by the VU1 thread plus the render thread together. Only a renderer that bypasses VU1 + GS emulation
  gets far beyond this (docs/STUDY_DECOMP.md 4.2).
- Test 60: `PS2_DUMP_RAM=<n>[:path]` writes the guest RAM (32 MB) and scratchpad once, n race vblanks in. options.txt on the card has it
  (race.ram / race.spr in data/gt4vita). For reading one race frame's display list and models offline. Never committed (game data).

### Hybrid converter and the next VU1 step (2026-11-28)

- native/arm-compile (agent): `GP<T>` guest pointers + `native/tools/biasptr.py` convert decomp functions to run on guest memory; 7 real functions
  (map::find 0x5F1CA0, SPEC decode 0x449440, unlock 0x576640, free-list insert 0x5758B0, path normaliser 0x577AF0, heap walk 0x572A68, s16 interpolation
  0x56D698) give identical results to the original on 2,800 random RAM images (x86 original vs ARM under qemu-arm, synthetic buffers). Code is 12-20% larger
  than plain ARM. A GCC patch for biased pointers (0003) was judged not worth it before ~100 converted functions (3-5 weeks).
- Hooking one in needs its address in natives.txt, which means re-translating and recompiling the 337 EE units (hours), and the expected win for these
  functions is small (menus ~1-5%, races none: the EE thread is idle there). So the hybrid conversions wait until a batch is worth one retranslation.
- Doing now instead: a hand-written native VU1 program for entry 27A8, the hottest (stage 1 of the native renderer plan), checked on synthetic chunks.

### Test 61/62 (2026-11-28): menu log of test 60, native VU1 27A8, faster image writes and fingerprints

- Menu log (test 60, 30 s windows): emulation 31 fps with 27% waiting on the render thread, so the menu is render-thread-bound again: GIF packets 28.6 s of 30 s
  (image transfers 14.6 s, CLUT loads 7.8 s of which 2.5 s in before_clut_load, texture decodes 8.7 s). Image traffic per 30 s: psm 13 (8-bit) 210 MB in 12.6k pieces,
  psm 00 75 MB, psm 14 26 MB. Texture decodes: ~4.2k real decodes (~0.7 ms each, 8 index images re-sent every frame) plus ~21k fingerprint hits; the fingerprint
  (scalar 64-bit xxHash rounds) is estimated at ~6 s of the 8.7 s.
- Test 62 changes: `write_row8_raw` / `write_row32_raw` in gs.cpp for PSMT8 / PSMCT32 image transfers (no widening, page base once per run; equal to write_row on
  random data, native/tools/gswrite); NEON fingerprint in hw.cpp (4 x 32-bit lanes, 64 B a step; only compared with itself); VIF1 unpack counters.
- Test 61: native VU1 entry 27A8 (PS2_VU_NATIVE=1, PS2_VU_NATIVE_CHECK=1 checks every call), see native/tools/vu1native/REPORT.md.

### Test 63 result (2026-11-28 evening)

- Native VU1 (27A8, 1C78, 1C58, 1C50, 1C48, 2978, 2908): 584,624 calls, 9,134 checked, 0 differed. Menus and the car-selection map were drawn wrong (ghosted layers, wrong colours,
  blue minimap), which test 62 did not show: the suspect is PS2_CLUT_NOFLUSH (a CLUT load no longer closed the open batch, so draws in that batch saw the next CLUT). Removed
  from options; kept native VU1 on. Slow-motion audio (PS2_AUDIO_RT=2, rate 0.23, 4-7% of real time produced) sounds like a horror film: not usable; removed.
- Entries 2978/2908: 'buffer overlap' shape fallbacks are 26-29% of their calls (41,916 of 157,637; 45,215 of 173,910): the shape check is too strict there.

### Test 64 (2026-11-28 evening): what was built, measured and guessed

Measured (test 63 log, race, 30 s): render thread sampled GPU wait 23-38%, GIF packets 28-36% (about 13 us / 5,800 cycles per primitive, ~640,000 primitives, ~25,000 batches), image transfers 8%,
CLUT loads 3-4%; GPU busy 15.7-16.6 s of 30 s, of which the main 640x448 frame (bp 6720 bw 10) 11.7-12.5 s in 600-700 scenes (~19 ms each). Native VU1 (test 63): 27A8 63 us a call vs 107 translated.
Test 63 broke colours with PS2_CLUT_NOFLUSH (removed) and its slow-motion audio was unusable (removed).
Built (each has a switch; proof = synthetic harness on the PC, nothing run on a Vita):
- PS2_FAST_GIF (default on): 32-bit PACKED decode + inline kick, serial counter instead of a 220-byte Setup memcmp, no clock read per effect-buffer draw. native/tools/gifpath: 1.2M packets, logs
  byte-identical. Estimated saving only 150-250 cycles of 5,800 per primitive; the new sampler label 'primitives into batches (hw::draw)' will show where the rest goes.
- PS2_FAST_UNPACK (default on): fast paths for masked / offset / fill VIF1 unpacks; native/tools/vifunpack 1M random commands, 0 mismatches. Est. 0.2-0.4 s of the VU thread per 30 s.
- PS2_FAST_IMAGE (default on): whole-block swizzle for PSMT8/PSMCT32 image transfers, direct writers for the other formats; native/tools/gswrite, 0 mismatches. Est. 1.5-6 s saved in menus. T8 block coverage in the test is thin.
- VU1 natives: 2978/2908 overlap pre-check made exact (was ~16 qwords of slack; fallbacks were 26-29% on the Vita), 1M chains 0 mismatches. 2058/2300/1508/10A8 natives: not yet.
- PS2_GPU_FRESH_MERGE (default OFF in code, try with options_try_merge.txt) and PS2_GPU_EPOCH_WAIT (default OFF, options_try_epoch.txt): GPU-side, docs/RENDERER_GPU_NOTES.md. Unproven on a Vita.
- options_bench64.txt: A-B-A-B race bench of dropping bp 6720 bw 2 (the 128x256 target, 1-1.8 s GPU per 30 s).
Not done: render scale (needs the GL sites the GPU agent just edited), framebuffer-switch merging (order proof), faster convert().

### Upstream update and project search (2026-11-28)

- upstream/gt4-decomp fast-forwarded to 9bcd578cb (31 new commits): 30,394 of 30,874 functions match (98.4%), 93.1% of code bytes (README, commit 0aef39dff). upstream/GT3-revisited to fb5b7b6 (166 commits).
  upstream/gt4-decomp-waimate and vitaGL: no new commits. The Track B compile census was run on the older decomp commit; re-run it before relying on the counts.
- Search results (news only, not verified at the repos): ran-j/PS2Recomp (PC static recompiler, C++), a 'GT4Recomp' fan project reported by gamegpu.com (Windows, v1.2.3, claims 60 fps, repo not found),
  erinxocon/gitaroo-man-native (a PS2Recomp port), snuri00/ps2-web-recomp (ours already has it in upstream/), Vita3K (tiled-GPU Vulkan renderer notes), vitaGL perf work (wololo.net, Dec 2024). Nothing found for PS2 on Vita/ARM.

### Test 65 (2026-11-28 night, built blind, test 64 log not yet read)

- VU1 natives added: 2058, 1B88, 1508 (1M chains each, 0 mismatches; 2300 and 10A8 not written). Note engine/games/ is gitignored: vu1_natives.* are not in git.
- PS2_RENDER_SCALE (hw.cpp, docs/RENDER_SCALE_NOTES.md, native/tools/renderscale): 640-wide PSMCT32 targets at bp 6720 only, snaps to eighths 0.5-1.0; 1.0 = identity by code argument, not binary compare. Estimated GPU time on the frame 40-55% at 0.5, 65-75% at 0.75. options_test65.txt has 0.75; options_noscale.txt / options_scale50.txt.

### Test 64 result (read 2026-11-28 17:30) and test 65 additions

- Test 64 on the Vita: pictures correct (race screenshot fine, minimap white). FAST_GIF/UNPACK/IMAGE all ran ('on' lines), natives 0 differed in 25,845 checked, 2978/2908 shape fallbacks 0 (was 26-29%).
- Race render thread (sampled): primitives into batches (hw::draw) 22%, GPU wait 17-19%, GIF decode 16-17%, texture decodes 8-9%, image transfers 6-8%, present 4-8%.
  Still full (GIF packets 29.5 s of 30). CLUT loads 7.4-7.6 s per 30 s: ~90,000 loads, half left on the GPU, 3.3-3.9 s of 'deciding keep-on-GPU' (flushes included) and 2.8-3.8 s in before_clut_load/before_read.
  GPU waits: before upload writes 243 x 21 ms = 5.1 s; before download reads 239 x 6.9 ms = 1.6 s (PS2_GPU_EPOCH_WAIT off: skipped 0).
  VU thread: hand-written 8.0-8.2 s, VIF1 transfer/unpack 6.8-7.2 s, translated microcode 3.7-4.3 s, waits on space in the render ring 7.2-8.1 s (render thread bound). Image transfers: C32 blocks 262 MB in 2.9 s.
- Test 65 adds: sprite_rect's 8 std::fmod calls per colour-filter sprite (about 215,000 sprites per 30 s; libm call on 32-bit ARM) replaced by an integer test, equal on 20M doubles (native/tools/gifpath/whole_test.cpp);
  options_test65.txt turns on PS2_GPU_EPOCH_WAIT=1 (the 5.1 s + 1.6 s of waits above are what it targets) and PS2_RENDER_SCALE=0.75.
