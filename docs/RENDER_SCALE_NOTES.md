# Render scale (PS2_RENDER_SCALE): design, GL sites, risks (2026-11-28)

Status: written and compile-checked only (Vita hardfp compile of hw.cpp: no errors, no warnings from the new code; PC
`g++ -fsyntax-only -Wall -Wextra`: clean). Nothing ran on a Vita or a PC game. The arithmetic is tested on the PC
(`native/tools/renderscale/run.sh`). Off by default: with the variable unset every changed line takes the old value.

## Switch

- `PS2_RENDER_SCALE=<0.5..1.0>` (options.txt like the other switches). Snapped to the nearest eighth: 0.5, 0.625, 0.75, 0.875, 1.0
  (k/8, k 4..8; k = 8 = off). Eighths make every 8 x 8 block and 64 x 32 page land on whole GL pixels, and 640 x k/8 a multiple of 8
  (the Vita texture row stride). Not a number: logged, off.
- `PS2_RENDER_SCALE_BP=6720[,bp...]` (default `6720`): the bases that may scale.

## What scales (and nothing else)

A new target is scaled only if ALL hold (`scale_for`): scale on; psm PSMCT32 (CT24 draws land in CT32 targets too); `bw == 10`
(640 wide); bp in the list; `fits()` (whole GL pixels, row multiple of 8); and the base was not given back earlier (`g_rs.refused`).
Everything else is exactly as before: the 128 x 256 map (bp 6720 bw 2), the 640 x 224 effect buffers (Z format), the bw 1/2/5 HUD and
CLUT targets, the display picture at bp 0 (not in the list; add `0` to PS2_RENDER_SCALE_BP to try it: the HUD text would blur).

A scaled Target keeps its logical size (`w`, `h`, `ah`: all bookkeeping, spans, dirty pages, RAM layout) and has a GL texture of
`gw x gh = (w x ah) * k/8`. Vertex coordinates are GS pixels mapped to NDC by `2/w, 2/ah`, which does not depend on the GL size, so
the only GL changes are the sizes and the pixel-unit calls (viewport, scissor, copies).

## Every reader of a scaled target, and what is done

| Reader | Code | Decision |
| --- | --- | --- |
| A draw samples the frame as a texture (CT32/CT24 or Z32/Z24 texture, same bw, "direct"; GT4's copy of the scene over the picture, the zswap copy into the Z buffer, effect passes) | `bind_texture` direct, `run` filter | Allowed. UVs are normalised by the logical size, so they land on the same picture; sampled with GL_LINEAR (`Bound::scaled_src`) so it is a smooth upscale, not blocks. |
| The same frame as its own texture (`into == t`) | `bind_texture` self copy, `copy_target` | Allowed. The copy is made in GL pixels; the texel scale `norm_w/h` is multiplied by k/8. |
| Framebuffer reads for blending (`copy_for_reads`, DATE, partial FBMSK; framebuffer fetch needs nothing) | `copy_target` | Allowed. Copy box rounded outward in GL pixels; `gl_FragCoord` and the copy share the GL grid; "drawn" boxes are padded by ceil(8/k) logical pixels (`rc_drawn`). |
| Present (display blit to the screen, GL_LINEAR, UVs normalised) | `present` | No change needed (log: `shown`). |
| PSMT8 / PSMT4 / PSMT8H indices read where GL drew them (remap, alpha index), and any 16-bit or index texture over its pages | `bind_texture` loop | NOT understood at reduced resolution: `demote_scale` (see below) and the texture is decoded from RAM as it would be without the in-place paths. |
| A CLUT kept on the GPU in the target (`clut_place`, `use_palette`) | `clut_place` returns false for scaled; `use_palette` ignores a scaled holder | Refused (CLUTs are read texel by texel). |
| A CLUT load that reads the target's pages (`kWhyClut`), or a host read of VRAM (`kWhyTransfer`) | `download` | Demote: these need the exact words. |
| Texture decode from RAM of pages the frame drew (CT32/Z32 formats), CPU writes that need the old pixels (`kWhyWrite`), CPU draws, overlap with another target (`kWhyOverlap`), eviction, growth | `download` | Allowed, resampled UP (bilinear, `scaled_download`). Blurrier than full size; counted as `scaled up to RAM`. |
| RAM changed under it (image transfers, fresh blocks, partial writes, new/grown target) | `upload` | Resampled DOWN: on the GPU by a draw from the staging texture with GL_LINEAR (a 2 x 2 box at k = 4), or on the CPU for the non-slot path (`upload_scaled_cpu`, box filter). Counted as `RAM down into scaled`. |
| GPU page moves with another target (the 128 x 256 map and the frame share pages every frame) | `each_move` / `can_move` | Refused when the scales differ: falls back to the existing download (resampled up) + upload path; counted `page moves sent through RAM`. Costs the 47 + 47 round trips per 30 s that test 26 had removed (about 0.5 s of render thread, estimated). |

### Demotion (`demote_scale`)

When a reader needs exact pixels the target is handed back in place: its dirty pages go to RAM (resampled up, once), its texture is
made again at full size, filled from RAM, the base goes on `g_rs.refused` and stays at 1.0 for the run. One log line each time.
The pixel data the first such read sees is the resampled one, so one frame may show a wrong index image or CLUT if GT4 does that
to this base (not expected for bp 6720 bw 10: its CLUTs are in the bw 1 targets, and its index images in 320-wide ones; this is the
conservative "not understood" exit, not an observed case). If it fires, the log line says why, and scaling this base is off.

## GL sites touched (hw.cpp, line numbers after the edit)

| Site | What changed |
| --- | --- |
| `Target` (~365), `make_target` (2328) | `scaled`, `sk`, `gw`, `gh`; texture `glTexImage2D` at `gw x gh` (equal to `w x ah` unless scaled); creation log |
| `upload` slot path viewport (1818-1870) | viewport `gw x gh`; staging texture GL_LINEAR when scaled; fb_switch_px by `gw*gh`; label gets k |
| `upload` non-slot path | `upload_scaled_cpu` (1749): box filter into texture memory (Vita) / `glTexSubImage2D` (PC) |
| `download` (2065) | texture row stride `gw`; scaled runs go through `scaled_download` (1775: copy needed GL rows, bilinear up); demote on CLUT / transfer reads |
| `target_fbo` (2251) | slot match, creation, resize and the depth renderbuffer use `gw x gh` |
| `evict_targets` | memory budget counts `gw*gh` |
| `each_move` / `can_move` / `move_pages` (2404, 2445) | scale mismatch refuses the GPU move; viewport `gw x gh` |
| `copy_target` (2938) | rect rounded outward to GL pixels; scratch sized in GL pixels; UVs by `gw/gh` |
| `bind_texture` (2986) | demote on index/16-bit reads; `scaled_src` flag; self-copy texel scale |
| `run` (3339) | viewport `gw x gh`; `glScissor` via `rscale::scissor` (nearest GL pixel edges, at least 1 wide); linear filter for scaled sources; stats; `rc_drawn` |
| `clut_place` (2859), `use_palette` (2892) | scaled targets never hold kept CLUTs |
| `present` (4480) | counter only (UVs were already normalised) |
| `gpu_time::label/report` | the key carries k; scaled scenes are marked `(scaled)` and summed on a `render scale GPU time` line |
| `stats` | `report_render_scale()` (4707) |

Not touched: CLUT flush / `batch_spares` / `before_read` logic, the shader sources, the display path, `materialize_clut`, GL object
creation of other targets.

## Identity at 1.0 (the default)

Unset or snapped to 8: `scale_for` returns 8, so every Target has `scaled == false, sk == 8, gw == w, gh == ah`. Every changed
expression is then value-identical: viewports/texture sizes/slot sizes use `gw/gh` (= `w/ah`); `copy_target` uses
`gl_floor/gl_ceil(v, 8) == v` for the non-negative coordinates it gets (checked in the harness) and the same float expressions;
scissor takes the old `else` branch; the filter test adds `|| false`; `rc_drawn` calls `read_copy_drawn(&t, ...)` as before; `download`
keeps the same row copy (the only structural change is `in`/`stride` becoming non-const); `each_move` compares `8 != 8`;
`gpu_time` keys add k only when k != 8. New state: one env read at the first target. `native/tools/renderscale/run.sh` checks the
arithmetic part (`k == 8` identity of scissor, box_down, bilinear_up, floor/ceil mappings over 100k random cases).
This is an argument from the code, not a binary comparison (no run was possible).

## Log lines (stderr)

- `[hw] render scale: PS2_RENDER_SCALE=... -> k/8 ...` once; `target bp .. drawn at k/8 ...: texture WxH instead of ...` per scaled target
  (first 8, then powers of two); `bp .. goes back to full size (why)` on a demotion.
- Every stats interval: `[hw] render scale k/8 since last: targets made, kept at 1.0, given back; resample edges: RAM down into scaled N
  (Mpx, how many as GPU draws), scaled up to RAM N (Mpx), page moves sent through RAM; draws into scaled targets N (Mpx on the PS2, Mpx shaded
  = x%); scaled targets sampled by draws / copied / shown`.
- GPU time lines: the scaled base shows `bp 6720 bw 10 psm 00 h 448 (scaled): N scenes X ms`, plus `render scale GPU time since last: scaled
  targets N scenes X ms (Y ms a scene)`. Compare Y with the ~19 ms a scene of the unscaled run.

## Estimate (an estimate, not a measurement)

The frame's 11.7-12.5 s of ~16 s GPU busy per 30 s is mostly fragment work (~600-700 scenes of ~19 ms, 207 Mpx of switches). Shading cost on the
scaled target scales with s^2: k = 4 shades 25% of the pixels, k = 6 56%. If 60-80% of a scene is fragment work and the rest is scene
load/store and vertex work, the frame's GPU time falls to about 40-55% at 0.5 (saving 5-7 s of 30) and 65-75% at 0.75 (saving 3-4 s). Costs
added: page-move round trips through RAM (~0.5 s), CPU resamples of the changed pages, more LINEAR sampling. The render thread also waits
on GIF packets and VU1, so fps gains are smaller than the GPU saving: the GPU wait share of the render thread was 23-38%.

## What to test on the Vita (and look for)

1. Default run (variable unset): must be identical to test 64 (fps, `[hw]` lines unchanged; no `render scale` lines except none at all).
2. `PS2_RENDER_SCALE=0.75`, then `0.5`, a race and the menus. Read the `render scale` lines: `kept at 1.0` or `goes back to full size`
   means a reader was not understood; paste the reason. `scaled up to RAM` should be small (a few Mpx per 30 s); `page moves sent through RAM`
   about 47 per 30 s.
3. Screenshots, race: (a) the 3D picture is softer (expected, a lower-resolution render smoothed by a bilinear upscale): at 0.5 look for
   2 x 2 stair-steps on car edges and shimmer on road texture (nearest texture lookups at lower sampling density); (b) HUD text and speedometer
   must be as sharp as before (they are drawn at full size into the picture after the scene; if they blur, the HUD is drawn into bp 6720 and that
   base should not be scaled: use PS2_RENDER_SCALE_BP to exclude); (c) the mini-map (128 x 256 at bp 6720 bw 2) must not be blurred or shifted
   (it goes through RAM now; blur means a resampled-up page reached it); (d) 1-pixel lines and points (GL lines/points are 1 GL pixel = 2 logical
   at 0.5) may look heavier; (e) flicker: a one-GL-pixel line at the top/left/bottom/right edge of the picture or of a HUD box would mean a scissor
   rounding problem (`rscale::scissor`, nearest edge); (f) the screen when entering/leaving a race: one wrong frame at a demotion.
4. Menus: the owner's gain came from a lower display setting; compare the `render scale GPU time` ms a scene and the menu fps. If the menu
   frame is not bp 6720 (it may live at bp 0), try `PS2_RENDER_SCALE_BP=6720,0` and look for blur of menu text.
5. Crossfades / movies: movie frames come in as image transfers (RAM down into scaled, box filter): fine; look for banding or a seam at 8-pixel
   block edges (it should be none at 0.5/0.75; other eighths have a 1 GL pixel rounding seam at non-aligned write rectangles).

## Known risks

- Exactness consumers not seen in the code reading (for example something reading the frame as PSMT8 in a part of the game not yet run) cause one
  frame of wrong data before the demotion takes effect.
- Down-resample of a GPU-drawn page that is round-tripped through RAM (map pages) loses detail once per trip; the moves are refused only to avoid
  doing this twice per frame on the map.
- Z-swap texture reads (Z24 texture over the colour frame) interpolate linearly across the swapped 32 x 16 block layout; at k = 4 this is the same
  2 x 2 box (pairs are in one block), at other eighths a 1 GL pixel blend at block edges.
- Sub-pixel geometry (thin lines, tiny triangles) disappears or thickens; there is no per-draw guard for it.
- Depth is also at the scaled size (the slot depth renderbuffer): z-fighting patterns change slightly.
- The `up_range` / `scaled_download` Vita path reads the texture memory a row at a time (uncached): bounded by the run size (640 x 32 rows at most).

## Harness

`native/tools/renderscale/run.sh` extracts the `RS-PURE-BEGIN/END` block of hw.cpp and runs `test.cpp`: snap, fits, identity at k = 8, constant colour
survives down/up for every k and random rects, the 2 x 2 box is the exact mean at k = 4, scissor against the pixel-centre rule, the rounded-out GL box
contains every GL pixel whose centre is inside, `up_range` is enough input for `bilinear_up`, a ramp survives a down/up round trip within 1 level.
