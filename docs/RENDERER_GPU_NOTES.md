# Renderer GPU-wait notes (hw.cpp upload / download / copy / gpu_wait)

Evidence: race log, 30 s windows, ~3 fps: render thread draw 11.3-12.2 s, upload 5.5-6.0 s, download 2.2-2.4 s,
GPU wait 7.2-7.75 s, 1,450 framebuffer switches (~20 ms each, 207 Mpx). Tests 25-41 removed one wait at a time and
the time moved to the others: the GPU is the bottleneck, so a removed wait only pays where the CPU has other work to
overlap. Estimates below are upper bounds.

## Candidates, ranked by estimated saving

1. Waits before CPU access to a texture the GPU is not using (PS2_GPU_EPOCH_WAIT=1, default OFF).
   Code: `upload()` non-slot path calls `gpu_wait()` (glFinish) before writing texture memory (~4.8 ms each);
   `download()` calls `gpu_wait()` first. `g_gpu_busy` only says "some GL work since the last finish".
   Change: `g_gpu_epoch` counts real glFinish calls; each Target records the epoch of the last GL work that sampled
   (`gpu_read_epoch`) or drew into (`gpu_write_epoch`) its texture. Download waits only if GL wrote the target in the
   current epoch; upload waits only if GL read or wrote it. Marks: target_fbo (every draw/lend), staging upload,
   move_pages (both targets), copy_target, bind_texture direct/remap/kept-CLUT, present blit.
   Same pixels: a skipped wait means no GL work issued since the last glFinish touches that texture, so the CPU
   access cannot race. A missed mark is a race (the risk), hence default off. Saving: up to the share of the
   4.8 ms waits whose target was idle; unknown, the counter line says (skipped vs waited with ms).
2. Fresh-block uploads merged (PS2_GPU_FRESH_MERGE, default ON, =0 off). `flush_fresh` sent every 8x8 fresh block as
   its own `upload()` (staging glTexImage2D + fbo bind + draw, or a gpu_wait + write on the non-slot path). Now the
   fresh blocks of a page go out as rectangles made of exactly the fresh blocks (row runs, extended downward where
   the next rows have the same run). Same bytes read from RAM, same target pixels, blocks are disjoint so their
   order is irrelevant; CLUT-hit check in upload sees the same union. Saving: (blocks - uploads) x (staging
   glTexImage2D + draw, ~0.1-0.3 ms each); log line shows both numbers.
3. Not implemented (unproven or in another agent's area):
   - glTexSubImage2D for non-lent targets instead of glFinish + direct write: vitaGL (textures.c
     `_glTexSubImage2D`) only moves the texture to new memory when `last_frame` says it was sampled recently;
     a texture only drawn into is written in place, so a GPU write in flight would race. Epoch tracking (1)
     is the safe form of this.
   - Double-buffered staging: the single static staging texture is re-specified per upload; vitaGL frees the old
     memory only after the GPU is done, so no wait results; no change needed.
   - Merging uploads across pages / targets, sorting draws to cut the 1,450 framebuffer switches: needs order
     proofs over overlapping draws; left to the draw() owner.
   - gpu_wait in palette row wrap-around (refresh of g_palettes): rare, kept.
   - CLUT paths: untouched on purpose (PS2_CLUT_NOFLUSH broke colours).

## Log line (every stats interval)

`[hw] gpu notes since last: fresh blocks N sent as M uploads (...); GPU waits (waited, ms; skipped ...) before upload
writes n, ms, skipped k; before download reads n, ms, skipped k (PS2_GPU_EPOCH_WAIT on|off)`.
"skipped" counts only cases where the GPU was busy and the wait would have happened without the switch.

## Vita test

Run 1: defaults (merge on). Compare fresh sent/uploads and the "uploads to GL" ms; picture must be identical.
Run 2: PS2_GPU_EPOCH_WAIT=1. Check skipped counts, GPU wait ms and fps; look for flicker / old textures in effects
(a symptom of a missing mark).

## Coverage audit for PS2_GPU_EPOCH_WAIT (every GL use of a Target's texture in hw.cpp)

Writes by GL (gpu_drew): target_fbo (all return paths; draw() and move_pages get their fbo from it), upload() staging
draw, move_pages (t). clear_depth touches depth only. Reads by GL (gpu_sampled): bind_texture direct and remap
(out.tex = t.tex), kept-CLUT palette (out.pal_tex), copy_target (source; also behind copy_for_reads and the
copy of the drawn-into target), move_pages source o, present blit. Everything else that names t.tex is glGen /
glDelete / glTexImage2D (creation, no GPU work), the CPU upload/download themselves, materialize_clut (CPU read,
keeps its unconditional gpu_wait), g_read_fbo (non-Vita). Textures from decode (g_textures) are not targets.
A bound texture sampled by a later batch flush is marked at bind time: if a glFinish falls between bind and
flush, the CPU write comes before the GL draw is issued, which is the order the code had already.
Left OFF by default regardless: it is unproven on hardware.

## Why PS2_GPU_FRESH_MERGE is identical (default on)

flush_fresh visited the fresh blocks of a page and called upload() for each; now it builds the same block set,
and uploads rectangles that are exact unions of those blocks (no non-fresh block is included, so no RAM
pixel that GL holds newer is overwritten). Source: read_row from RAM at upload time, as before; nothing writes RAM or GL
between the uploads of one page. Blocks are disjoint, so order is irrelevant. materialize_clut inside upload fires
before the first write that overlaps the CLUT in both versions (the check precedes the write; blocks or
rectangles before it do not overlap). read_copy_drawn records fewer, larger rectangles of the same pixels.
Set PS2_GPU_FRESH_MERGE=0 to restore the per-block path. The Vita compile of hw.cpp passes (no errors).
