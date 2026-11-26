# What GT3 Revisited's Vita port teaches us (read 2026-11-26)

Source: github.com/jib123w/GT3-revisited, branch `vita`, `docs/dev/VITA.md` (MIT code; vitaGL LGPL-3.0). It is a
native re-implementation of GT3 (not emulation) that reads the owner's disc image. Their numbers on a real Vita:
about 27-30 fps in a race (Trial Mountain, 6 cars) with "Max performance", low car detail, "fast" physics; race
load 45-53 s before their fixes. Nothing in it is GT4-specific, and it has no PS2 display-list/VU1 parts.

## Already the same in our port
vitaGL on GXM; libshacccg shaders; clocks 444/222 MHz (host/vita.cpp); shader cache; 960x544.

## Worth trying in ours (none done yet, each is a switchable Vita test)
1. **Shaders that can `discard` turn off the GPU's hidden-surface removal** (PowerVR). They make a plain variant
   (no discard) for opaque draws. Our PS2 shader has alpha-test variants (`atst`); if opaque draws use the
   discard variant, overdraw costs more than needed. Checked in hw.cpp: `discard` is emitted only for ATST 1-6 and DATE 1-2, so
   opaque draws without those are already discard-free. What remains to count is how many race draws carry
   ATST (alpha test) or use FBFETCH/framebuffer reads, which also cost on a tile GPU.
2. **vitaGL build flags**: `HAVE_GC_ON_FINISH=1` (glFinish also frees the GPU queue), and their patches:
   16-bit packed attribute offsets (vertex data past 64 KB read wrong), mip stride, unchecked
   `sceGxmReserveVertexDefaultUniformBuffer` (crash). Our cyan/green stripe glitch (test 46 screenshot)
   could be one of these; compare vitaGL's source with their `cmake/patches`.
3. **Render targets are scarce**: vitaGL gives every framebuffer its own GPU render target and the GPU has few.
   They share one framebuffer per cube and keep colour attached on copy framebuffers (detaching throws the
   target away). Our "169 targets made, 3,832 downloads" in a race is the same family of cost.
4. **Dynamic resolution** (75% down to 50% in 5% steps, driven by measured GPU wait) and a **frame-rate lock
   at 30**: a 30 fps lock is their default.
5. **No instancing, no base-vertex draws, no cube-face attachments, `glCopyTexSubImage2D` = glReadPixels +
   glTexSubImage2D (a GPU stall)**: avoid these calls in our hw layer.
6. **Threads**: core 0 main + all GL, core 1 audio, core 2 workers (physics, decode, music prefetch).
   Matches our 3-thread layout.
7. **Loading**: cache decoded things, prefetch the big program data while the menu is up.
8. **Files > 2 GB**: use sceIoOpen/sceIoPread; newlib fseeko is 32-bit. (Our split iso already avoids this.)
9. Memory: extended memory mode `ATTRIBUTE2=12`, newlib heap 256 MB.

## Not applicable
Their physics speed-ups (round-toward-zero "fast" mode) apply to a re-implementation; we run GT4's own code.
Their renderer replaces display lists with their own scene draw; ours still consumes GT4's GS packets until
track B.
