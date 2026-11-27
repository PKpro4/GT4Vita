# Renderer map, first static pass (2026-11-26)

Where GT4's drawing code lives in `CORE.GT4`, found statically (no Vita needed): the rendering back
end is one unit, `unit_00494578` (0x494578–0x54DBB8, 3,641 functions; the decomp directory is
named `network/` but it is the render unit). Method: disassemble that range, count per function
the `lui` of DMA/VIF/GIF registers (0x1000xxxx/0x1100xxxx), GS registers (0x1200xxxx), scratchpad
(0x7000xxxx) and VU0 macro instructions; then list who calls those functions (`tools` script kept
in the scratchpad, rerunnable from `arity.json`).

Reading the result:
- Only **89 of 3,641** functions touch DMA/VIF/GIF/GS registers themselves. They are the "kick"
  layer: a native renderer replaces these and everything above them keeps working unchanged.
- The functions that call several of them are the packet builders / draw-list flushers: the
  second table. These are the first candidates to replace by native draws (phase 2 of PLAN.md).
- Most functions have no real names yet (RTTI names exist only for classes); naming them needs the
  runtime pass logs (which function issues which GS pass), which is the next step.

3641 functions in unit; with gif/dma/vif/gs register access: 89

## Functions that touch DMA/VIF/GIF/GS registers directly

| address | name | bytes | DMA/VIF/GIF | GS | SPR | VU0 | callers | called by (first 3) |
|---|---|---|---|---|---|---|---|---|
| 0049FE28 | func_0049FE28 | 192 | 2 | 0 | 1 | 0 | 22 | func_00496638, func_00497518, func_004976D0 |
| 0049E548 | func_0049E548 | 176 | 1 | 0 | 0 | 0 | 6 | func_00497838, func_0049BBF0, func_0049C2A8 |
| 0049E5F8 | func_0049E5F8 | 1160 | 1 | 0 | 0 | 0 | 6 | func_00497838, func_0049BBF0, func_0049C2A8 |
| 004A1FA8 | func_004A1FA8 | 144 | 2 | 0 | 0 | 0 | 4 | func_004A2038, func_004A5178, func_004AA4A0 |
| 004A1F60 | func_004A1F60 | 72 | 1 | 0 | 0 | 0 | 3 | func_004A2038, func_004A5178, func_004AAD78 |
| 004A4100 | func_004A4100 | 792 | 3 | 0 | 1 | 0 | 3 | func_00496638, func_00497200, func_004997B0 |
| 004A4CF0 | func_004A4CF0 | 240 | 1 | 0 | 0 | 0 | 3 | func_004A4CA8, func_004A4DE0, func_004A4F48 |
| 004A6140 | func_004A6140 | 336 | 3 | 0 | 1 | 0 | 3 | func_00497020, func_00497AF0, func_00497C48 |
| 0054D888 | func_0054D888 | 120 | 1 | 0 | 0 | 0 | 3 | func_0054D248, func_0054D2F8, func_0054D5C8 |
| 00497838 | func_00497838 | 696 | 2 | 0 | 1 | 0 | 2 | func_00497F48, func_00497F98 |
| 0049A150 | func_0049A150 | 1840 | 8 | 0 | 0 | 0 | 2 | func_00499FB0, func_0049A080 |
| 0049C140 | func_0049C140 | 360 | 2 | 0 | 0 | 0 | 2 | func_0049C2A8, func_0049C788 |
| 0049CC48 | func_0049CC48 | 400 | 1 | 0 | 1 | 0 | 2 | func_00497838, func_0049CEA0 |
| 0049FAC8 | func_0049FAC8 | 648 | 3 | 0 | 0 | 0 | 2 | func_0049FD50, func_0049FDA0 |
| 004A1950 | func_004A1950 | 96 | 2 | 0 | 1 | 0 | 2 | func_004A1638, func_004AB040 |
| 004A3308 | func_004A3308 | 792 | 5 | 0 | 0 | 0 | 2 | func_004A3230, func_004A3998 |
| 004A3910 | func_004A3910 | 136 | 3 | 0 | 0 | 0 | 2 | func_004A3230, func_004A3998 |
| 004A5B90 | func_004A5B90 | 80 | 2 | 0 | 1 | 0 | 2 | func_004961B8, func_00496638 |
| 004A6538 | func_004A6538 | 304 | 2 | 0 | 0 | 0 | 2 | func_004A6498, func_004A6668 |
| 004A72C0 | func_004A72C0 | 48 | 1 | 0 | 0 | 0 | 2 | func_00497838, func_0049FA20 |
| 004AB350 | func_004AB350 | 504 | 0 | 1 | 1 | 0 | 2 | func_0049E5F8, func_0049FE28 |
| 004ABA50 | func_004ABA50 | 176 | 1 | 0 | 2 | 0 | 2 | func_004A11F8, func_004A12B8 |
| 004961B8 | func_004961B8 | 720 | 1 | 0 | 1 | 0 | 1 | func_00496638 |
| 00499508 | func_00499508 | 312 | 1 | 0 | 1 | 0 | 1 | func_00499728 |
| 0049C2A8 | func_0049C2A8 | 1056 | 3 | 0 | 1 | 0 | 1 | func_0049C6C8 |
| 0049C788 | func_0049C788 | 992 | 3 | 0 | 1 | 0 | 1 | func_0049CB68 |
| 0049D1A0 | func_0049D1A0 | 360 | 1 | 0 | 0 | 0 | 1 | func_0049D328 |
| 0049D328 | func_0049D328 | 1608 | 3 | 0 | 0 | 0 | 1 | func_0049D308 |
| 0049DA60 | func_0049DA60 | 1176 | 2 | 0 | 0 | 0 | 1 | func_0049D328 |
| 0049F938 | func_0049F938 | 144 | 1 | 0 | 0 | 0 | 1 | func_0049FAC8 |
| 0049FEE8 | func_0049FEE8 | 80 | 0 | 2 | 0 | 0 | 1 | func_004A0398 |
| 0049FF38 | func_0049FF38 | 104 | 6 | 0 | 0 | 0 | 1 | func_004A0398 |
| 004A0D98 | func_004A0D98 | 248 | 3 | 0 | 1 | 0 | 1 | func_004A0398 |
| 004A12B8 | func_004A12B8 | 272 | 1 | 0 | 2 | 0 | 1 | func_004A0398 |
| 004A20C8 | func_004A20C8 | 296 | 7 | 0 | 0 | 0 | 1 | func_00499640 |
| 004A30B0 | func_004A30B0 | 384 | 3 | 0 | 0 | 0 | 1 | func_004A3230 |
| 004A3620 | func_004A3620 | 752 | 2 | 0 | 0 | 0 | 1 | func_004A3998 |
| 004A4DE0 | func_004A4DE0 | 360 | 3 | 0 | 1 | 0 | 1 | func_004A8F78 |
| 004A4F48 | func_004A4F48 | 376 | 2 | 0 | 1 | 0 | 1 | func_004997B0 |
| 004A70E8 | func_004A70E8 | 416 | 2 | 0 | 1 | 0 | 1 | func_004A7288 |
| 004A81A8 | func_004A81A8 | 2344 | 4 | 0 | 1 | 0 | 1 | func_004A7D90 |
| 004A8CB8 | func_004A8CB8 | 704 | 1 | 0 | 0 | 0 | 1 | func_004A7D90 |
| 004A9228 | func_004A9228 | 336 | 3 | 0 | 1 | 0 | 1 | func_004A9378 |
| 004A9470 | func_004A9470 | 3168 | 6 | 0 | 2 | 0 | 1 | func_004A9378 |
| 004AB930 | func_004AB930 | 144 | 2 | 1 | 0 | 0 | 1 | func_004AB668 |
| 004ABB88 | func_004ABB88 | 264 | 1 | 0 | 0 | 0 | 1 | func_004A5178 |
| 004ABC90 | func_004ABC90 | 80 | 1 | 0 | 1 | 0 | 1 | func_004A8CB8 |
| 004C0208 | func_004C0208 | 768 | 1 | 0 | 0 | 0 | 1 | func_004C0110 |
| 004C3850 | func_004C3850 | 200 | 1 | 0 | 0 | 0 | 1 | func_004C0D78 |
| 00539718 | func_00539718 | 112 | 3 | 0 | 0 | 0 | 1 | func_00539670 |
| 0054CDF0 | func_0054CDF0 | 440 | 20 | 0 | 0 | 0 | 1 | func_0054C8F0 |
| 0054D0F0 | func_0054D0F0 | 344 | 9 | 0 | 0 | 0 | 1 | func_0054C8F0 |
| 0054D3A8 | func_0054D3A8 | 200 | 5 | 0 | 0 | 0 | 1 | func_0054D0F0 |
| 0054D470 | func_0054D470 | 192 | 5 | 0 | 0 | 0 | 1 | func_0054D0F0 |
| 0054D530 | func_0054D530 | 152 | 3 | 0 | 0 | 0 | 1 | func_0054D0F0 |
| 00496638 | func_00496638 | 856 | 1 | 0 | 3 | 0 | 0 |  |
| 004998A8 | func_004998A8 | 696 | 2 | 0 | 2 | 0 | 0 |  |
| 00499B60 | func_00499B60 | 216 | 1 | 0 | 1 | 0 | 0 |  |
| 00499C38 | func_00499C38 | 200 | 1 | 0 | 1 | 0 | 0 |  |
| 00499D00 | func_00499D00 | 536 | 2 | 0 | 1 | 0 | 0 |  |
| 0049B540 | func_0049B540 | 784 | 4 | 0 | 1 | 0 | 0 |  |
| 0049B850 | func_0049B850 | 864 | 4 | 0 | 1 | 0 | 0 |  |
| 0049BBF0 | func_0049BBF0 | 1256 | 1 | 0 | 1 | 0 | 0 |  |
| 004A0398 | func_004A0398 | 616 | 0 | 4 | 1 | 0 | 0 |  |
| 004A0738 | func_004A0738 | 192 | 0 | 1 | 1 | 0 | 0 |  |
| 004A0808 | func_004A0808 | 136 | 0 | 1 | 1 | 0 | 0 |  |
| 004A0910 | func_004A0910 | 96 | 0 | 2 | 1 | 0 | 0 |  |
| 004A0C10 | func_004A0C10 | 240 | 0 | 6 | 1 | 0 | 0 |  |
| 004A1BB0 | func_004A1BB0 | 232 | 1 | 0 | 1 | 0 | 0 |  |
| 004A1D28 | func_004A1D28 | 224 | 1 | 0 | 1 | 0 | 0 |  |
| 004A1EB8 | func_004A1EB8 | 168 | 1 | 0 | 1 | 0 | 0 |  |
| 004A6290 | func_004A6290 | 520 | 2 | 0 | 1 | 0 | 0 |  |
| 004A6788 | func_004A6788 | 880 | 2 | 0 | 1 | 0 | 0 |  |
| 004A6AF8 | func_004A6AF8 | 352 | 2 | 0 | 1 | 0 | 0 |  |
| 004A6C58 | func_004A6C58 | 456 | 2 | 0 | 1 | 0 | 0 |  |
| 004A7D90 | func_004A7D90 | 1048 | 1 | 0 | 2 | 0 | 0 |  |
| 004AB548 | func_004AB548 | 288 | 6 | 0 | 1 | 0 | 0 |  |
| 004AB668 | func_004AB668 | 712 | 3 | 1 | 2 | 0 | 0 |  |
| 004AB9C0 | func_004AB9C0 | 144 | 5 | 1 | 0 | 0 | 0 |  |
| 0054C8F0 | func_0054C8F0 | 1280 | 27 | 0 | 0 | 0 | 0 |  |
| 0054CFA8 | func_0054CFA8 | 200 | 5 | 0 | 0 | 0 | 0 |  |
| 0054D070 | func_0054D070 | 72 | 1 | 0 | 0 | 0 | 0 |  |
| 0054D248 | func_0054D248 | 176 | 4 | 0 | 0 | 0 | 0 |  |
| 0054D2F8 | func_0054D2F8 | 176 | 4 | 0 | 0 | 0 | 0 |  |
| 0054D5C8 | func_0054D5C8 | 112 | 2 | 0 | 0 | 0 | 0 |  |
| 0054D638 | func_0054D638 | 248 | 8 | 0 | 0 | 0 | 0 |  |
| 0054D730 | func_0054D730 | 240 | 9 | 0 | 0 | 0 | 0 |  |
| 0054D9A0 | func_0054D9A0 | 120 | 3 | 0 | 0 | 0 | 0 |  |
| 0054DA18 | func_0054DA18 | 160 | 7 | 0 | 0 | 0 | 0 |  |

## Callers of those (likely draw/packet builders), by number of hardware functions they use

| address | name | bytes | hw callees | callers |
|---|---|---|---|---|
| 004A3998 | func_004A3998 | 1536 | 4 | 0 |
| 004A3230 | func_004A3230 | 216 | 4 | 0 |
| 004A5178 | func_004A5178 | 464 | 3 | 1 |
| 0049A080 | func_0049A080 | 208 | 2 | 0 |
| 00499FB0 | func_00499FB0 | 208 | 2 | 0 |
| 004A9378 | func_004A9378 | 248 | 2 | 0 |
| 004997B0 | func_004997B0 | 248 | 2 | 0 |
| 004A2038 | func_004A2038 | 144 | 2 | 2 |
| 004C0110 | func_004C0110 | 248 | 1 | 1 |
| 00497518 | func_00497518 | 440 | 1 | 1 |
| 004A1C98 | func_004A1C98 | 144 | 1 | 0 |
| 004976D0 | func_004976D0 | 168 | 1 | 1 |
| 0049FDF0 | func_0049FDF0 | 56 | 1 | 0 |
| 00497F48 | func_00497F48 | 80 | 1 | 2 |
| 00497F98 | func_00497F98 | 56 | 1 | 3 |
| 0049CEA0 | func_0049CEA0 | 480 | 1 | 0 |
| 004A11F8 | func_004A11F8 | 192 | 1 | 0 |
| 004C0D78 | func_004C0D78 | 440 | 1 | 1 |
| 0049C6C8 | func_0049C6C8 | 192 | 1 | 0 |
| 0049FA20 | func_0049FA20 | 168 | 1 | 1 |
| 0049FD50 | func_0049FD50 | 80 | 1 | 0 |
| 0049FDA0 | func_0049FDA0 | 80 | 1 | 0 |
| 00499640 | func_00499640 | 232 | 1 | 0 |
| 004A7288 | func_004A7288 | 56 | 1 | 0 |
| 004A4CA8 | func_004A4CA8 | 72 | 1 | 4 |
| 00497200 | func_00497200 | 152 | 1 | 4 |
| 00499728 | func_00499728 | 136 | 1 | 0 |
| 00539670 | func_00539670 | 24 | 1 | 4 |
| 0049D308 | func_0049D308 | 32 | 1 | 0 |
| 004A6498 | func_004A6498 | 160 | 1 | 2 |
| 004A6668 | func_004A6668 | 288 | 1 | 2 |
| 00497020 | func_00497020 | 384 | 1 | 1 |
| 00497C48 | func_00497C48 | 688 | 1 | 3 |
| 00497AF0 | func_00497AF0 | 344 | 1 | 0 |
| 004A1638 | func_004A1638 | 792 | 1 | 8 |
| 004AB040 | func_004AB040 | 624 | 1 | 7 |
| 004AAD78 | func_004AAD78 | 216 | 1 | 5 |
| 0049CB68 | func_0049CB68 | 208 | 1 | 0 |
| 004AAA20 | func_004AAA20 | 208 | 1 | 2 |
| 004AA4A0 | func_004AA4A0 | 184 | 1 | 0 |
| 004A8F78 | func_004A8F78 | 56 | 1 | 2 |

## Runtime finding: one flush function per frame (PC run, 2026-11-26)

`PS2_TRACE_DMA=2` (new, `engine/runtime/src/dmac.cpp`) prints, for every VIF1 (ch1) and GIF (ch2) transfer,
the return address and the code addresses found on the guest stack. A scripted PC run from boot to a race
(`--press` cross every 400 frames from frame 1800, `--run 9500`, PS2_GS=hw, PS2_ONE_THREAD=1; it passes the logos,
title, menu, car selection and reaches the Nürburgring; 18 frames saved) gave 399,412 transfers:

| who | transfers | meaning |
|---|---|---|
| `func_004ABA50` called from `func_004A11F8` (return into `func_00107878`) | 9,381 VIF1 + 9,380 GIF, about **one pair per frame** | the end-of-frame "kick the display list" call |
| `func_004AB668` | 56 + 28 | other kick path (used at scene changes) |
| return address 0 (started inside a handler or a DMA chain, no guest caller) | 380,567 GIF | path-3 / chained transfers: the bulk of the traffic, so it comes from **inside the display list**, not from separate game calls |

So the game builds each frame's display list in memory and hands it over once (`func_004ABA50`); the
~40 GIF transfers per frame come from inside that list. A native renderer therefore has two options:
read the list at that one call (parse the same VIF/GIF packets natively, no GS emulation), or replace
the functions that write the list. The first is the smaller job and is track B's "renderer fed from the
draw lists".

Next steps: per-frame kick counts for menu vs race (add the frame number to `[dmawho]`; `g_frames` is
private to system.cpp), then a dump of one race frame's list with the packet types, to see how many
draws use the post-effects (page 11936/12576/12224 buffers).

## What one frame costs (PC scripted run, `PS2_GS=hw`; run to 6,500 frames minus run to 9,500: the last 3,000 frames, mostly race)

Per frame: **239 GL batches, 291 passes, 7,450 primitives**; 47 texture decodes (of which 192 palette draws,
i.e. 8-bit CLUT textures, are the commonest kind of draw: **192 of 291 passes**), 6 downloads (GPU to RAM,
87 k pixels) and 4.8 uploads (170 k pixels).

So a race frame is about 290 draws of which two thirds read a palette (CLUT) texture. On the Vita each
CLUT draw is a shader doing a palette lookup, and each download/upload is a GPU sync. Candidate wins for
track A phase 2/3, to be checked against the Vita numbers: (1) convert CLUT textures to RGBA once per
(texture, palette) pair and cache them (the game re-sends the same 545 to 679 palettes), so most draws
become plain textured draws; (2) remove the 6 downloads per frame (what reads them back?); (3) batch
consecutive draws with the same state (239 batches for 7,450 primitives is already low, so this is
mostly done).

# The race frame from the decomp's names (2026-11-27, static reading, not yet checked on the Vita)

`RacePS2Base__render` (0x0033D970) calls four virtuals of the race object (vptr + 0x348..0x360,
slots 104-107), after an optional custom renderer at +0xD8C:

| slot | function | address |
|---|---|---|
| 104 | `RacePS2Base__render_world` (course, cars, reflections, shadows, mirror) | 0x0033DEA8 |
| 105 | `RacePS2Base__render_post_effect` | 0x0033F890 |
| 106 | `RacePS2Base__render_panel` (HUD) | 0x0033FA40 |
| 107 | `RacePS2Base__render_other` | 0x0033FA98 |

`render_post_effect` does two effects:
- **Motion blur**, `func_003429E0`: when +0xCF58 is set, the camera check passes and the strength
  +0xCF40 is not 0. It calls `func_004A9378(vram, vram + 0x23000, vram + 0x46000, 640, 224)`:
  three 640 x 224 buffers (field height) after the frame base at `D_0061850C + 0x134`. The worker
  is `func_004A9470` (3,168 bytes, no source yet), with packets from `func_004A9228` and
  `func_004A8F78` in a 0x2000-byte work buffer. The next decay is
  `max(1 - (1/60) / strength, 0)` (+0xCF3C).
- **Crossfade** (virtual at +0x180 of the camera object): `func_004A2980(0xFFFFFF)` (the argument
  is the write mask: FBMSK = ~arg, so RGB written and alpha kept), `func_004A29A8(0)`, then
  `func_004A3998(6, min(strength, 0.8))`. Pass type 6 = `func_004A3308` (set-up) +
  `func_004A3620(..., ALPHA 0x64, ...)`: (Cs - Cd) x FIX + Cd with FIX = strength x 128, a
  full-screen textured sprite.

`func_004A3998(type, strength)` is the shared full-screen pass drawer (types 0-9: ALPHA 0x62,
0x68, 0xA8, 0xA9, 0x64, 0x44, multi-pass 8). A native version is one GXM draw per type.

Screen grab: `func_002160F8` (`mRenderContextPS2` virtual 49, UI) first fills the frame's alpha
with 0x80 (write mask 0xFF000000, `func_004A3078(0x80ffffff)`), then copies RGB of both display
buffers into a capture view with sprites (`func_004A6788`). Lead for the striped race-start frame
(tests 47 and 48): the alpha-only draws there (fbmsk 00FFFFFF) have this shape.

`render_world` (when the work buffer is the output's size, the usual case):
1. the world is drawn into a work buffer `b` taken from the double buffer at `D_00618588`
   (`func_0033EAB8`, `func_0033E828`, `func_0033F1C8`, `func_0033F2E8`);
2. if the race object's virtual at +0x460 says so, `func_0033E6E0` draws a textured layer through
   a 640 x 224 copy (`func_00399550` plain or `func_00399998` blended), scaled with aspect 4:3 and
   placed at camera values (+0x68 x 1000, +0x58). Meaning not confirmed (glare or defocus);
3. `func_00105AD8(out, b)`: a full-screen sprite copy of `b` into the output buffer (bilinear,
   0.5-pixel offsets). One full-screen copy every frame that a native renderer can drop by drawing
   into the output directly.
Otherwise (`func_0033E520` path), the same with a 0x31-mode temporary buffer.
The `func_00105xxx` family (`GSBuffer`) allocates, locks and releases these VRAM buffers
(`func_00105280(buf, 2)` releases).
