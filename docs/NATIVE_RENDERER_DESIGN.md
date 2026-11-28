# Native renderer design: bypassing VU1 and the GS emulation (2026-11-28)

Design study, read-only. Nothing in engine/, upstream/ or the card was changed, no game ran (PC or qemu), nothing built.
New files: this document and three tools in `native/tools/` (`vu1dis.py`, `vu1_entries.py`, `dl_dump.py`).
Sources: `docs/STUDY_DECOMP.md` (sec. 4), `RENDERER_MAP.md`, `KNOWLEDGE.md`, `STUDY_LOD.md`, the decomp under
`upstream/gt4-decomp-waimate`, the owner's `core.elf` (disassembled with `~/tools/mipsbin`, kept in the scratchpad),
`engine/runtime/src/{vif,vu_micro,dmac}.cpp`, `engine/runtime/src/gs/`, the 72 images in `engine/games/gt4/vu1/`, the Vita
logs of tests 50-59 (the card was unplugged during the last part of the work; `log.txt`/`log_test50.txt` were read before),
and `upstream/GT3-revisited` (MIT, ideas only; credited in sec. 7).

**No race dump existed** (`race.ram` / `race.spr` are written by test 60, which the owner has not run yet). Everything
about packet contents below is therefore derived from code (decomp, MIPS disassembly, VU1 microcode) and cross-checked
against GT3 Revisited's documentation of the sister game. Tags used throughout:

- **[V]** verified by reading code that does exactly that (decomp source, disassembly or microcode), or measured in a log.
- **[X]** cross-checked against GT3 Revisited's description of GT3's identical VU1 conventions (not GT4 data).
- **[D]** derived by reasoning from [V] facts, not seen in data.
- **[G]** guess / estimate.

## 0. Summary (what the study found)

1. **The VU1 programs are one 16 KB image with 86 entry points** (all 72 recorded `.bin` files are byte-identical; the
   suffix is the entry). It is Polyphony's mesh library: stage A "convert/morph the vertex data", stage B "light it",
   stage C "transform + (clip) + (back-face cull) + emit GIF packed data". The hot VU1 time is stage C only: the
   clip+cull variant (entries 1C78/27A8/2908/2978) is about 55% of all VU1 program time, then cull-only (2058/1B88), then the
   environment/specular lighting program (10A8). [V]
2. **The "entry chooser" at 0x4ABB00 is not a free choice**; it computes the MSCAL operand from four pgl flags
   (`clip-needed`, `cull enabled`, `cull face`, `front face`): operand 0x367/0x385 + {0, 0xA, 0x14}. [V] (table in 2.2)
3. **The model renderer `ModelSet2::_render` (0x455708) is a byte-code interpreter** (jump table at 0x6AABD0, 91 opcodes)
   over a per-model command stream. It tests the model's bounding points on VU0, then draws mesh commands through
   `0x49D308 -> 0x49D328`, which build a DMA chain of REF tags pointing at **pre-built VIF packets stored in the model
   data**. The vertices never exist as C++ data: they are UNPACK streams in the model file. [V]
4. **The cheapest native cut is at the MSCAL**: at that moment VU1 memory holds the unpacked chunk (positions, ST+strip
   table, colours/normals, GIF tag, matrix block, GS state packet) and the entry operand says which of 6 draw variants
   and how many lighting/convert stages apply. Replacing the program there needs no change to guest code. [D]
5. **Honest limits of any renderer work**: today the EE side alone (game code + display-list building + waits) is
   about 30% of 30 s at 2.5 fps = ~120 ms a frame, so a perfect renderer still tops out near 8-10 fps until the EE code
   gets faster (see 4.4). The renderer plan below removes the VU1/render-thread ceilings (4.6 fps -> ~8 for stage 1, more
   later); it does not by itself give 30 fps. [G, from sampled shares]
6. Stage 1 (hand-written NEON for the draw stage) has a concrete trap: `check_native` compares the whole register file
   and VU memory at exit, bit for bit, and the VU1 arithmetic of the port is round-to-nearest NEON with a double-based DIV.
   Section 4.1 says how to make it checkable.

## 1. The boundary: guest side

### 1.1 Frame life cycle [V unless noted]

```
GameObject::render (0x101148) ... ModelSet2::render / BillboardSet / sprites / text / full-screen passes
   each call mutates the pgl state in scratchpad 0x70002000 (spr_base()) and appends packets at the cursor +0x1F8
func_00107878: close list (0x4AA4A0, 0x4A1C98), wait VIF1/GIF idle (0x4A20C8), pace, kick:
   func_004A11F8(Pair*) -> func_004ABA50(1, p->a)  (VIF1 chain head, channel 1)
                        -> func_004ABA50(2, p->b)  (GIF chain head, channel 2)
```

`func_004ABA50(n, addr)` (0x4ABA50, 176 B) writes `DMA ch n .address = addr & 0x0FFFFFFF` (bit 31 set when the address
is in scratchpad 0x7xxxxxxx), `.count = 0`, `.control = (control & 0xFEC0) | 0x10000105` (chain mode, start). `Pair` =
`{int a, b}` is reached through scratchpad `+0x20C` (`State.current`) when the argument is null. One VIF1 chain per frame
(9,381 VIF1 kicks in the 9,500-frame PC run, RENDERER_MAP.md); the "~40 GIF transfers per frame" are inside it.

So the display list = **one VIF1 DMA chain of tags built during the frame**, in main RAM or scratchpad, cursor at
guest address 0x700021F8 (`*(Quad**)(0x70002000+0x1F8)`; in `race.spr` that is file offset 0x21F8 - 0x2000 + 0x2000 = 0x21F8).

### 1.2 The pgl state record at scratchpad 0x70002000 (fields found in decomp sources)

| offset | meaning | evidence |
|---|---|---|
| +0x04..0x10 | bytes cleared by `pglDisable`-like cases 0xA,0xB,0xD,0xE,0x10..0x17 (misc enables) | func_004AB040 [V], meanings unknown |
| +0x09 | `wide` = **clip programs wanted** (cap 0x11: `func_004A1638(0x11)` sets, `func_004AB040(0x11)` clears) | func_004A1638 case 0x11 [V] |
| +0x0B | `enabled` = **back-face culling on** (cap 0x0F, same pair) | case 0xF [V] |
| +0x14 | **MSCAL operand of the draw stage** written by `func_004ABB00` (the "entry chooser") | func_004ABB00 [V] |
| +0x18, +0x1C | `x`, `y`: ITOPS value of a mesh command = `x + y`, `x = 0x16`, `y = D_00624C88[kind >> 5]` (func_0049D080) | [V] |
| +0x20 | `value` (float): position scale of the current mesh command (scales the matrix block rows) | func_0049D328, 49E548 [V] |
| +0x48 | u16 flag word (bit 0: pending, bit 1 set after matrix refresh, ...) | func_0049E480 [V] |
| +0x120/+0x130/+0x1A0.. | GS context shadow registers (dirty bits at +0x1D8) | func_004AB040 [V] |
| +0x1D8 | dirty bits (u64), +0x1E0 mask accumulator, +0x1E8 enable mask (u64) | func_004AB350 [V] |
| +0x1F8 | **cursor**: next free quadword of the display list | func_0049E5F8/49FE28/4A6788 [V] |
| +0x20C | `Pair *current` for the kick | func_004A11F8 [V] |
| +0x2C0 | `outputFlags` (u64); `& 0xFFFF0000` non-zero means something GS-visible changed | func_0049FE28 [V] |
| +0x2C8 | **cull face mode** (`func_004A19B0(v)`; 1, 2, 3 = 3 means "cull everything", operand 0) | func_004A19B0, 4ABB00 [V] |
| +0x2CC | **front face** (`pglFrontFace`, 0x4A19D8 -> `alt`) | pglFrontFace.cpp [V] |
| +0xB10/+0xB14 | floats 255.0 / 128.0 (colour scale used by lit commands) | func_0049D080 [V] |
| +0xBD0 | a qword used when the model's colour-from-vertex flag (+0xE) is set | func_0049E480 [V] |
| +0xED0..+0xF40 | model/view/projection source matrices (8 qwords) | func_0049E480 [V] |
| +0xFA0..+0xFD0 | **4 qwords = viewport block**: scale, offset, clamp, guard-band factor (same four that `func_0049E3E0` loads into VU0 vf20-23) | func_0049E3E0/E548 [V] |

The facade functions (names are inferred from behaviour; the decomp only names `pglFrontFace`, `pglMatrixMode`,
`pglPushAttrib`, `pglGetColor1ui`, `pgluTexImage`, `pgluTexReset`):

| address | role |
|---|---|
| 0x4A1638 | enable(cap): 128 callers; sets `+9`/`+0xB`/... then calls 0x4ABB00 for caps 0xF/0x11 |
| 0x4AB040 | disable(cap): 127 callers; same |
| 0x4A19B0 | set cull-face mode (`+0x2C8`), calls 0x4ABB00 |
| 0x4A19D8 `pglFrontFace` | `+0x2CC = value`, calls 0x4ABB00 |
| 0x4ABB00 | **entry chooser** (2.2) |
| 0x49E480 | refresh the combined matrix: moves vf28-31 etc. and runs **VU0 microprogram `vcallms 0x858`** |
| 0x49E3E0 | load the viewport block (+0xFA0..) into VU0 vf20-23 |
| 0x49D308 -> 0x49D328 | **draw one mesh command** (1.3) |
| 0x49E548(obj, 0xC1, scale) | emits the 8-qword matrix block (1.4) |
| 0x49E5F8(obj, dest) | emits the pending GS state as a UNPACK + GIF A+D packet at VU1 address `dest` (0xD9) |
| 0x49FE28 | flushes pending GS state as a **DIRECT** A+D packet into the chain (used before 2D/PATH3 draws) |
| 0x4AB350 | register writer: for each dirty+enabled bit appends one A+D qword (data, reg id) |
| 0x4A6788 | textured sprite columns (2D), builds a GIF REGLIST DIRECT packet |
| 0x4A3998 | full-screen pass drawer (type 0-9) |
| 0x4A4DE0 | image block upload (the PATH3/image transfers of textures and effect buffers) |
| 0x49AC98 `pgluTexImage` | fills a TEX0/MIPTBP image from (addr, psm, width): TBP0 = addr>>6, TBW = width>>6 |

### 1.3 `ModelSet2::_render` (0x455708) and the mesh command (0x49D328)

`_render(set, index, arg)` takes a 40-byte table entry (`Table.count` at +0x16, entries at `*(set+0x38)`, 40 B each), reads
a **command stream pointer from entry +0x18** and a **bounding-point array** (`+4`, count `lbu +1`, 12 bytes per point,
three unaligned floats). [V]

1. *Visibility*: for each bounding point `vf1 = M * p` on VU0 (`vmulax/vmadday/vmaddaz/vmaddw` with the matrix in vf24-27),
   `vf2 = vf1 * vf23`, `vclipw` both, read the clip flags with `cfc2 $vi18`; AND of all flags (`t0`) != 0 means every point is
   outside one plane: model skipped. OR of the flags (`a3`) picks the variant: no flag = fully inside -> `func_004AB040(0x11)`
   (clear `wide`: **plain programs**), any flag -> `func_004A1638(0x11)` (set `wide`: **clip programs**). Flag bit 0x10 of the
   OR (far plane) is special-cased with the global `D_00623890` ("farClip", STUDY_LOD.md). [V]
2. *Interpretation*: `lbu opcode; if opcode < 91 -> jump through 0x6AABD0[opcode]`. Opcodes decoded (handler addresses):
   0 (0x455938) end, restoring `wide`; 1 (0x455900) nop; 2/3 (0x455958/0x455978) recurse `func_00455598(model, idx, 0)`
   with a 1/2-byte index (child model); **4/5 (0x4559A0/0x4559C0): 1/2-byte index into the model's mesh table (`+0x3C`) ->
   `func_0049D308(Cmd*)` = draw**; 53 (0x4559E8): blend two meshes (indices + 16-bit lerp parameter through `func_004A7B40`)
   and draw the nearer; 10 (0x455AA0): a group with its own bounding points (same test as step 1, may skip the group);
   43/44 (0x455BE8/0x455BF8): select a shape/material by LOD level (`s8`, table at `+0x44`), `func_00499728` makes its texture
   resident, `func_0049CE88` stores the shape id in `D_0084AF58`; 33/34/35: colour state set / push (`0x4A7C00`) / pop (`0x4A4050`);
   52: float argument to `0x456850`. The remaining opcodes (about 75 of 91 have handlers) were not decoded. [V for the
   ones listed, handler semantics beyond the call targets are [D]]
3. *Mesh command* (`Cmd`, from `func_0049D328.cpp`) [V]:
   ```
   struct Item { u32 addr; u16 count; u16 event; };           // REF target in main RAM, qword count, optional callback id
   struct Cmd  { int a; float value; u8 kind; u8 bits; u16 count, nc, nd; Item item[]; };
   ```
   `count` = number of items (chunks), `value` = position scale (0 = none), `kind & 0x1F` = lighting/shading type
   (0-6), `kind >> 5` = conversion stage selector (0-7), `bits & 0x40` selects the STMASK, `bits & 0x80` calls func_0049DA60 (event
   hooks), `nc/nd` accumulate statistics (`obj->nc`, `nd`).

`func_0049D328(Cmd*, obj)` emits, per item, [V from the decomp]:

```
(if state dirty)        func_0049E548: CNT tag + UNPACK 8 qwords -> TOP+0xC1  (matrix block, 1.4)         n -= 1 (first item only)
(if GS regs dirty)      func_0049E5F8(obj, 0xD9): CNT tag + UNPACK (count+1) qwords -> TOP+0xD9 (A+D packet) n -= 5
per item i:
   DMA tag qword  { u32 qwc|0x30000000 (REF), u32 addr, u32 vif0, u32 vif1 }
        i = 0 : vif0 = STMASK (0x20000000), vif1 = mask (0x3F3F3F3F if bits&0x40 else 0xC0C0C0C0)
        i > 0 : vif0 = ITOPS  (0x04000000 | (x + y)),  vif1 = MSCAL (0x14000000 | n)      <- starts the previous item
   (lit kinds: func_0049D1A0 adds a CNT tag + 0x7001C0F2 UNPACK = the morph/blend weight at TOP+0xF2, plus STMASK)
final CNT tag (qwc 0) { vif0 = ITOPS (x+y), vif1 = MSCAL n }                                                 <- starts the last item
```

`n` is `obj->count` (the operand from 0x4ABB00) minus 1 when the matrix block was just written (entry then does `BAL` to
load vf23-31) and minus 5 when a GS state packet is pending (entry then XGKICKs it first); both minus 6. So the entry
operand encodes **four independent things**: draw variant, load constants?, kick state?, plus (via ITOPS) the pre-stages.
The tags' upper 64 bits are VIF codes that the DMA transfers to VIF1 only when CHCR.TTE is set (our `dmac.cpp` does: line 248).
The REF data itself (the item) is **the model's own VIF stream** (UNPACKs, 1.5). [V; the item contents are [X]/[D]]

The scratchpad's `Cmd` list lives in the model data; the guest never copies vertices. The chain is therefore a list of
`(model-data pointer, qwc, entry)` records, which is excellent for a native renderer (1.7).

### 1.4 The matrix block (UNPACK V4-32, 8 qwords at TOP+0xC1) [V]

`func_0049E548(obj, 0xC1, s)` writes tag `CNT qwc 8`, VIF `UNPACK V4-32 num 8, flg 1, addr 0xC1` (`0x6C08C000|0xC1`):

| qword (TOP-relative) | VU1 register | content |
|---|---|---|
| 0xC1..0xC3 | vf28-30 | VU0 vf24..26 (the MVP matrix rows 0-2) **times `s`** (the mesh's position scale; if `s == 0` unscaled) |
| 0xC4 | vf31 | VU0 vf27 (translation row), unscaled |
| 0xC5 | vf25 | viewport scale (scratchpad +0xFA0): x,y,z scale + fog scale in w |
| 0xC6 | vf26 | viewport offset (+0xFB0): x,y,z offset (2048-centred GS coordinates) + fog offset in w |
| 0xC7 | vf24 | clamp vector (+0xFC0): applied with MINI to clip coordinates |
| 0xC8 | vf23 | guard-band factor (+0xFD0), multiplied into clip coords before the second CLIP test |

(the order and VU1 register numbers come from `LQ vf28,193(vi2)` .. `LQ vf23,200(vi2)` at VU address 0x0000-0x0040 [V]).

### 1.5 VU1 data memory layout of one chunk (TOP-relative qwords) [V from microcode; formats [X]]

TOP = the TOPS buffer base (`XTOP vi2`). Each UNPACK in the model stream uses `flg=1`, i.e. addresses are relative to TOP.

| qword | content | how the draw stage uses it |
|---|---|---|
| 0x00 .. 0x3E | positions, float xyz (w unused) | `LQI vf2,(vi2++)`, `vf3 = x*row0 + y*row1 + z*row2 + row3` (`MULA/MADDA/MADD vf31,vf0.w`) |
| 0x20.. (morph) | second key frame positions | stage A (L1990/L1A38) lerps with weight at TOP+0xF2 (`vf21`) |
| 0x40 + k | `.xy` = S,T floats of vertex k; **`.w` = strip table**: `[0x40].w` = number of strips, `[0x41+s].w` = 3 x (vertices of strip s - 2) | `LQI.xy vf9,(vi3++)`; `ILW.w vi9,-1(vi5)`; `ILWR.w vi8,(vi5)` |
| 0x80 + k | RGBA as 4 words (0..255 each, **0x80 = 1.0** under MODULATE), or normals (lit kinds) | `LQI vf11,(vi4++)`, stored as-is into the RGBAQ slot |
| 0xA0.. | second key frame normals (morph + lit) | stage A/B |
| 0xBF/0xC0 | **GIF tag** of the geometry: `NLOOP` = vertices, EOP=1, PRE=1, PRIM (triangle strip, Gouraud, TME/ABE/FGE vary), FLG=PACKED, NREG=3, REGS = ST,RGBAQ,XYZF2 (0x412) | `LQ vf22,192(vi2)`, copied to TOP+0xF1; `ILW.x vi9,192(vi2)` = vertex count (x2 in `IADD vi9,vi9,vi9`) |
| 0xC1..0xC8 | matrix block (1.4) | |
| 0xC9..0xD8 | lighting constants (light matrix vf14-16, colour matrix vf17-21, clamp vf22 = 255, eye position in the 10A8 program) | stage B |
| 0xD9 | **GS state packet**: GIF tag (A+D, NLOOP = n regs, EOP) + n x {data, reg id} | `XGKICK vi14` when `vi14 = TOP+0xD9` |
| 0xF1 | output: GIF tag, then **3 qwords per vertex: ST(S*Q,T*Q,Q), RGBAQ, XYZF2** | `SQI.xyzw` x3, `XGKICK vi7`, `vi7 = TOP+0xF1` |
| 0xF2 | morph weight (lit kinds; written by an extra masked UNPACK `0x7001C0F2`) | |
| 870..873, 931..947 (absolute) | clipper scratch (state of the in-progress triangle, polygon buffer) | `ISW .. 871(vi0)` etc. |

The same layout is documented for GT3 car models in `upstream/GT3-revisited/docs/formats/car_model.md` ("VIF packets":
GIF tag at 0xC0, positions V3-32 at 0x00, second key frame at 0x20, **strip table S-8 at 0x40 as `count, then per strip
(vertices-2)*3`**, normals/colours at 0x80, UV V2-32 masked at 0x40, always `usn=1 flg=1`, "under 0x80 vertices so it fits
in the double buffer") [X]. The STMASK values of `func_0049D328` (0x3F3F3F3F = write only `.w`, 0xC0C0C0C0 = write xyz, keep
`.w`) are exactly the trick that lets the strip table (S-8 into `.w`) and the UVs (V2-32 into `.xy`) share the 0x40 rows. [V/X]
GT4 adds integer formats: stage A (L1908/L1878/L1810, 6.3) converts **int positions with ITOF0 and int8 normals scaled by 1/127**
(`LOI 3C010204`) [V]; the positions then get their scale from the matrix block (`s` above). Buffer BASE/OFFSET are not known
from code read so far; `dl_dump.py` prints them from the first dump. The clipper scratch at 870+ would overlap a second buffer
based at 446 (0x1BE) only for chunks near the maximum output length: [G] the actual BASE/OFFSET are different.

### 1.6 The GS state packet (A+D) [V]

`func_004AB350(state, dest)` walks `dirty & enabled` (high bits at `>>32 & 0x3FF`, low 13 bits, bits 16-28) and, through
`func_004AB318` and three register tables in `.data` (0x62A040/0x62A050/0x62A060), appends one qword `{data, reg id}` per dirty
register. Decoded tables (GS register addresses, A+D ids):

- global (10): COLCLAMP 0x46, DIMX 0x44, DTHE 0x45, FOGCOL 0x3D, PABE 0x49, PRMODECONT 0x1A, SCANMSK 0x22, TEXA 0x3B, TEXCLUT 0x1C, TEXFLUSH 0x3F
- context 1 (13): FRAME_1 0x4C, FBA_1 0x4A, XYOFFSET_1 0x18, ZBUF_1 0x4E, SCISSOR_1 0x40, ALPHA_1 0x42, TEST_1 0x47, CLAMP_1 0x08, TEX2_1 0x16, TEX1_1 0x14, TEX0_1 0x06, MIPTBP1_1 0x34, MIPTBP2_1 0x36
- context 2: the same with the `_2` ids (0x4D, 0x4B, 0x19, 0x4F, 0x41, 0x43, 0x48, 0x09, 0x17, 0x15, 0x07, 0x35, 0x37).

Two ways it reaches the GS: **inside a mesh chunk** (`func_0049E5F8`: UNPACK V4-32 to TOP+0xD9, kicked by the draw program
before its own packet: "state then geometry" in one XGKICK pair) or **as a DIRECT packet** (`func_0049FE28`: CNT tag, VIF
`FLUSH 0x11000000`, `DIRECT 0x50000000|(count+1)`, GIF tag `NLOOP=count, EOP, A+D`), the form used by the 2D code. [V]

### 1.7 What a native renderer reads at each level

| level | where | gives | misses |
|---|---|---|---|
| L0 chain parse | the VIF1 chain at `func_004ABA50` (what `dmac.cpp` already walks) | everything (tags, codes, GS state, DIRECT 2D packets, model VIF streams) | needs the VIF/VU1 emulation or a re-implementation of the UNPACK addressing |
| **L1 MSCAL** | `vif::execute` op 0x14/0x15 in `vif.cpp`, VU1 thread, after the unpacks | VU1 memory image of the chunk, entry operand, ITOP, TOP | the Cmd level (model, kind) |
| L2 mesh command | `0x49D328` (hook the guest function) | Cmd, items, model, scale, kind, bits | needs a guest-side hook (hybrid build) |
| L3 model stream | `_render` 0x455708 | model id, LOD, visibility, draw order | same, and 91 opcodes to re-implement |
| 2D | `0x4A6788/0x4A3998/0x4A4DE0/0x49FE28` | sprite quads, passes, uploads (semantic) | asm functions without source (sprites, 3998 has source) |

L1 is where stage 1 and 2 hook (the recompiled game stays unchanged). L2/L3 belong to the track-B hybrid.

## 2. What the VU1 programs compute

### 2.1 Layout of the image (disassembled with `native/tools/vu1dis.py`; no unknown opcode)

| range | content |
|---|---|
| 0x0000-0x0040 | **constant loader** (`BAL`): LQ vf28-31, 25, 26, 24, 23 from TOP+193..200, returns by `JR vi15` |
| 0x0048 | **ITOP dispatcher**: `XITOP vi1; JR vi1` (the host picks the stage by ITOPS) |
| 0x0050-0x00B0 | stubs: `B L1908/L1878/L1810/L1990/L1A38` with `vi1 += 0xA/8/6/4/2`, and 0x00B0: `LQI vf2; JR vi15` (no stage) |
| 0x00B0-0x16F8 | **stage B, lighting programs** (about 30 entries: 0x00D8, 0x0118, 0x0250, 0x0290, 0x03D8, 0x0418, 0x05B0, 0x0788, 0x0960, 0x0B08, 0x0B48, 0x0E60, 0x0EA0, 0x1058, **0x10A8**, 0x14D8, 0x14F8, 0x1508, 0x16F8, 0x0080) |
| 0x1810-0x1B00 | **stage A, data conversion** loops (L1810/L1878/L1908: int to float, normals x 1/127; L1990/L1A38: two-key-frame lerp with weight vf21 at TOP+0xF2) |
| 0x1B08-0x1EC0 | **entry stubs** of stage C (5 slots each, see 2.2) |
| 0x1EC8-0x2058 | draw loop, **plain** |
| 0x2058-0x2300 | draw loop, **plain + back-face cull** (two variants: L2058 vi11=0, L2070 vi11=0x20) |
| 0x2300-0x27A8 | draw loop, **clip** (guard-band CLIP test, branch to clipper) |
| 0x27A8-0x2AD8, 0x2AD8-0x2F78 | **clip + cull A / clip + cull B** (L27A8 vi11=0, L2AD8 vi11=0x20) |
| 0x2F78-0x3D50 | **polygon clipper** (six 39-instruction loops 0x31D0-0x3B98: planes near, far, bottom, top, left, right) [X: order from GT3R guard_band.h; loops seen, plane order not traced] |
| 0x3D50, 0x3EA0 | two small programs (77 / 74 VU instructions: probably sprite/particle prep) [G] |

### 2.2 Entry operands: the chooser at 0x4ABB00 and the stub table [V]

```c
// func_004ABB00(Obj *o)  (0x4ABB00)
v = o->wide ? 0x385 : 0x367;                       // +9: clip programs when 'wide'
if (o->enabled) switch (o->mode) {                 // +0xB culling on; +0x2C8 mode
  case 1: v += (o->alt == 0) ? 0x14 : 0x0A; break; // +0x2CC front face
  case 2: v += (o->alt == 0) ? 0x0A : 0x14; break;
  case 3: v = 0; break; }                          // cull everything: MSCAL 0
o->value = v;                                      // +0x14
```
Operand x 8 = VU1 byte address. `native/tools/vu1_entries.py` prints the whole table; the essentials:

| operand | entry | main loop | meaning |
|---|---|---|---|
| 0x367 | 1B38 | L1EC8 | plain, no cull |
| 0x371 | 1B88 | L2058 | plain, cull A (back faces by sign of screen-space area) |
| 0x37B | 1BD8 | L2070 | plain, cull B (the other orientation) |
| 0x385 | 1C28 | L2300 | clip, no cull |
| 0x38F | **1C78** | **L27A8** | **clip + cull A (hottest)** |
| 0x399 | 1CC8 | L2AD8 | clip + cull B |

For each family the guest subtracts from the operand: **-1** (`+0x28` bytes before: `BAL L0000` first, reloading
vf23-31 from TOP+0xC1) and **-5** (the stub that sets `vi14 = TOP+0xD9`, so the state packet is XGKICKed before the
geometry); **-6** both. Example: 1C78 (0x38F) = no reload, no state; 1C48 (0x389) = reload + state. The second group of
stubs (entries 1CE8-1E88) does the same but sets `vi15 = 0x3D9/0x40B/0x40E/0x460/0x4F5/0x55B` (=
L1EC8/L2058/L2070/L2300/L27A8/L2AD8) and jumps to the ITOP dispatcher: these are the **lit / converted** draws. The host
chooses stage A/B by `ITOPS = 0x16 + D_00624C88[kind>>5]` where the signed-byte table (0x624C88) is
`{0,-2,-4,-6,-6,-8,-10,-12}` -> addresses 0xB0, 0xA0, 0x90, 0x80, 0x80, 0x70, 0x60, 0x50 (the stubs in 2.1). [V]
The chain after the conversion stub (`JR vi1` with `vi1 += n`) into the specific lighting program was not traced fully.
[D]

### 2.3 The draw stage (L1EC8 / L2058 / L2300 / L27A8): per-vertex arithmetic [V]

Constants in registers after `BAL L0000`: `M = {vf28..vf31}`, `S = vf25`, `O = vf26`, `C = vf24` (clamp), `G = vf23`.
For each vertex `k` (software-pipelined by 3 on the VU):

```
clip   = x*M0 + y*M1 + z*M2 + M3            (MULA/MADDA/MADDA/MADD, ACC, round to nearest in our emulation)
CLIPw.xyz clip, clip.w                       -> clip flags (6 bits: +-x, +-y, +-z against w), only in the 'wide' loops
Q      = 1 / clip.w                          (DIV, VU Q register, 7 cycles latency on the VU)
cc     = min(clip, C)                        (MINI, per lane, no lower clamp)
nd     = cc * Q                              (x/w, y/w, z/w, and w lane = min(w,C.w)/w)
scr    = nd * S + O                          (vf8; O.w has +2048.0 added for ADC, below)
xyzf   = FTOI4(scr)                          (12.4 fixed: X,Y; Z*16; w lane*16 = F fog byte in bits 4..11, ADC in bit 15)
ST     = (s*Q, t*Q, Q, 0)                    (vf10 = vf9*Q with vf9 = (s,t,1,0))
RGBAQ  = colour qword unchanged              (ints 0..255)
```
Output order per vertex: `SQI vf10 (ST)`, `SQI vf11 (RGBAQ)`, `SQI vf8 (XYZF)`. **ADC / draw-kick logic**: `O.w + I (I = 2048.0, LOI 45000000)` is vf27; `FTOI4` makes bit 15 (0x8000) of the packed w,
the GS "no kick" flag. Vertex 0 and 1 of every strip use vf27 (ADC set), the rest vf26. A strip of `n` vertices therefore draws `n-2` triangles. [V]

**Back-face cull** (L2058/L2070/L27A8/L2AD8): for each new vertex the program computes edge vectors
`vf16 = v(i)-v(i+1)`, `vf15 = v(i+1)-v(i+2)` (swapped on odd triangles: strip winding), `OPMULA/OPMSUB.xyz` (cross product, only the
MAC flags matter), `FMAND vi1,vi10` with `vi10 = 0x22` (Z-zero | Z-sign bits). If `(flags & 0x22) != vi11` the third vertex's
XYZF gets ADC (`ADD vf8,vf8,vf27`): **the triangle is dropped by suppressing the kick, the packet keeps its size.** vi11 = 0 (variant A): keep
only if the signed area is strictly positive; vi11 = 0x20 (variant B): keep only if strictly negative. [V]

**Clipping** (L2300 ...): after each vertex `CLIPw.xyz vf3, vf3.w` and `FCAND vi1,0x03FFFF` over the clip history (18 bits = 3 vertices x 6): if
any flag is set in the last triangle, `IBNE ... L2470`: a second CLIP test with `vf12 = clip * G` (guard-band factor) runs; if the triangle needs
real clipping the program stores its state at 871..873 (`ISW.x vi2,871(vi0)` ...) and jumps to the clipper at 0x2FE0 (`vi15 = 0x488/0x4A9/0x4D3` = resume addresses). The
clipper writes a fan of extra vertices as strips and patches the GIF tag's NLOOP. GT3's equivalent is "clip at |x|,|y| = 2w and near/far, emit as one strip" [X].
In the common case (all vertices inside the guard band) clip loops give the same triangles as the plain loops, so **a native version only needs the
clipper for the rare triangles beyond the guard band**. How rare is **not measured** (task T3).

### 2.4 Stage A and B (not the hot part)

- **Stage A** (0x1810-0x1B00): `L1908`: `ITOF0` of positions (TOP+0 .. ) and of normals (TOP+0x40 ..) `* 0.0078740157 (1/127)`, stored back in place as floats;
  `L1878/L1810`: variants with and without normals; **`L1990/L1A38`: lerp of two key frames** `A*(1-t) + B*t` with `t = TOP+0xF2.w` (vf21), positions at 0x00/0x20,
  normals at 0x80/0xA0; L1A38 also converts the colours (ITOF0 / FTOI0). [V code, meaning [D]]
- **Stage B** (lighting): per vertex, normal `n` (TOP+0x80+k, floats after stage A) dotted with the light matrix rows (`vf14-16 = TOP+0xC9..CB`) giving three
  light intensities, clamped `MAX 0`, raised to the 4th power (`MUL vf6,vf6,vf6` twice, i.e. a shininess-like shaping), combined with colour vectors
  (`vf17-21`: ambient + 3 light colours), `MINI vf7,vf22` (255) and `FTOI0` to ints written over the normal slot as the RGBA colour. Variants differ in the number of
  lights and branch tails (`B L1908 ...`). [V code, formula [D]]
- **0x10A8 (hot after the draw loops)**: view-dependent lighting: `ERLENG`, `RSQRT`, `SUB eye` (`vf16 = TOP+0xCC`), reflected vector, writes both **ST (environment-map coordinates,
  `SQI.xy vf9,(vi3++)`)** and colours; the entry at 0x12C8.. selects one of 6 cube faces (`LOI 6/2/4`). So `10A8` = car body reflection. [V code, meaning [D]]

### 2.5 VU1 time by program (logs of tests 50-59, 30 s windows at 2.3-2.7 fps) [V measured]

Per 30 s (a typical race window, test 59/60 build; the `[vu] VU1 programs since last` line, ms and calls per entry; "entry" = where the translated code was entered, which includes
tail fragments after a branch, so calls overcount MSCALs):

| entry (family) | time per 30 s | calls | per call |
|---|---|---|---|
| 27A8 (clip + cull A main loop) | 2.3-2.5 s | 21-22.5k | 110 us |
| 1C78 (stub of it) | 1.0-1.2 s | 7.5-8.7k | 131-135 us |
| 2978 / 2908 (loop continuations of 27A8) | 0.84-0.91 / 0.58-0.62 s | 19-21k / 21-23k | 42 / 28 us |
| 2058 (plain + cull A) | 0.5-1.1 s | 4.5-10k | 106-119 us |
| 10A8 (env/specular lighting) | 0.34-0.54 s | 3.1-4.9k | 108 us |
| 1B88 (stub of 2058) | 0.2-0.6 s | 1.3-3.8k | 162 us |
| 2300 (clip, no cull) | 0.28 s | 3.3k | 83 us |
| 0080 / 0418 (small stages) | 0.24-0.26 / 0.19-0.25 s | 16k / 4k | 15 / 47 us |
| total of all program calls | 8.1-9.4 s | 186-225k (=2,500-3,050 per frame) | |

Whole VU1 thread, same windows: microcode 7.5-8.4 s, VIF1 unpacks 3.8-4.2 s, PATH3 1.0 s, XGKICK 0.5 s, between jobs 0.55 s, **waits on space in the render
ring 15.4-16.6 s** (i.e. it is not the limit now). Over the whole of `log.txt` (357 s of "slowest-10" lists) the clip+cull-A family (27A8, 1C78, 2978, 2908) is
about 236 s (66%), cull-only (2058, 1B88) 43 s (12%), 10A8 25 s (7%), 2300 8.5 s, the stage A/B small programs under 8%.

## 3. A native replacement

### 3.1 Per-chunk CPU version (stage 1: same output as VU1) [D]

Input: `vu1_mem[16384]`, `TOP`, `operand`. Pseudo-code for the six draw variants (one template, three flags `clip`, `cull` in {none, A, B}):

```cpp
load M0..M3,S,O,C,G from TOP+0xC1..0xC8 (or reuse the previous call's if operand says no reload)  // 8 qwords
n = nloop(TOP+0xC0 low 15 bits)                       // vertices
tag copy: out[0] = qword(TOP+0xC0) ; out = TOP+0xF1
for each strip s: len = strip_table(s)/3 + 2         // [0x41+s].w
   for v in 0..len: p = pos[k], st = TOP+0x40+k, col = TOP+0x80+k
       c = M * p ; Q = div(1, c.w)  (identical rounding as fp::div) ; cc = min(c, C) ; scr = (cc*Q)*S + O
       xyzf = ftoi4(scr) ; adc = (v < 2) ; cull test every 3rd vertex (cross of the two previous screen-space edges)
       out += (st.xy*Q, Q ; col ; xyzf | adc<<15<<?)
   clip: any vertex of a triangle with clip flags != 0 -> run the translated program for this chunk (fallback, 4.1)
XGKICK(TOP+0xD9) if state kick ; XGKICK(TOP+0xF1)
```
NEON mapping: the matrix product is 4 `vmulq_n_f32/vmlaq_n_f32` chains (`vmlaq` is not fused on ARMv7, so it matches `vmaddn` rounding: mul then add);
`Q` needs the exact `fp::div` (double divide + repack, about 40 cycles on an A9: it is the one part that cannot be NEON-approximated if the output must stay bit-identical);
`FTOI4` is `vcvtq_n_s32_f32(x, 4)` (saturating, truncating: the port's `vftoi` already does this). Cull sign test: 2 vsub + one cross-product lane. Estimated 60-100 cycles
a vertex vs about 800 for the translated code (111 us a call / about 60 vertices at 444 MHz) [G].

### 3.2 GXM version (stage 3)

Vertex shader, per vertex attributes taken **straight from the chunk streams** (no GIF round trip): `pos` (float3), `st` (float2), `col` (u8x4, 0x80 = 1.0), optional `normal`.
Uniforms: `M` (4x4, already scaled by `value`), viewport scale/offset as NDC mapping, fog scale/offset. Output `gl_Position = M * pos` (let the hardware divide: **perspective-correct
(s,t) and a hardware depth buffer give the same image as the GS's S/Q interpolation and 24-bit Z**), varyings `st`, colour (linear in screen space on the GS, perspective-correct on the GPU:
only visible for very large polygons; GT3R's guard-band note [X] says the GS colour spans the clipped piece; negligible for cars/track), fog factor.
**Clip and cull move to the hardware**: the strip table gives triangles; back-face culling is `glCullFace` with the front face chosen from (mode, alt) of the chooser table (A/B
= the two windings); the guard band is not needed. Triangles that straddle the near plane are clipped by GXM itself (assumed; not verified on the Vita in this project).

Fragment shader (the part that must match the GS to draw the same pixels; every item is a field the GS emulator already decodes in `hw.cpp`):

| GS state | where it comes from | GXM mapping |
|---|---|---|
| TEX0 (TBP0, TBW, PSM, TW, TH, TCC, TFX, CBP, CPSM, CSM, CSA) | A+D `TEX0_1` of the chunk's state packet | texture lookup key; TFX 0 modulate (`Cv = Ct*Cc/128`, clamp 255), 1 decal, 2 highlight, 3 highlight2; TCC alpha source |
| TEX1 (MMAG, MMIN, MXL, LCM), MIPTBP1/2 | A+D | bilinear / nearest / mips (`s.bilinear` in hw.cpp) |
| CLAMP (WMS, WMT, MINU/V, MAXU/V) | A+D | GL wrap (repeat, clamp) or shader wrap for region modes (hw.cpp `wrap_mode`) |
| TEXA, COLCLAMP, PABE, FBA | A+D (global) | alpha expand for 16/24-bit, colour wrap vs clamp, per-pixel alpha blend enable |
| ALPHA (A,B,C,D,FIX) | A+D | blend equation; hw.cpp `map_blend`: the common (Cs - Cd)*As + Cd ones are fixed-function; others need framebuffer fetch (`__nativecolor`) |
| TEST (ATE, ATST, AREF, AFAIL, DATE, DATM, ZTE, ZTST) | A+D | alpha test (discard) / depth func (GEQUAL for the GS's reversed ZTST), DATE needs a destination-alpha read |
| ZBUF (ZBP, PSM, ZMSK), FRAME (FBP, FBW, PSM, FBMSK) | A+D | depth write, colour write mask (hw.cpp splits whole-byte masks to glColorMask, finer to the shader) |
| SCISSOR, XYOFFSET | A+D / constants | `glScissor`, offset 2048 already in O |
| FOGCOL + per-vertex F | A+D + vertex | fog mix `Cv*F + FOGCOL*(1-F)` when PRIM.FGE |
| PRIM (TME, FGE, ABE, AA1, FST, CTXT, FIX) | GIF tag PRE/PRIM at TOP+0xC0 | shader variant key |
| per vertex RGBA (0x80 = 1.0), ST, Q | streams | as above |

What does **not** exist natively: the GS local memory. Textures in the game are uploaded by image transfers (`0x4A4DE0`; test logs: 186-207 MB of CT32 and ~5 MB of T4/T8 per 30 s) into GS
VRAM at the `TBP0` the state names. A native renderer needs the same mapping **TBP0 -> texture object**, created at the *upload* site: either by hooking the
transfer (we know the source RAM pointer, psm, rectangle, and the CLUT upload: `CBP/CSA`) or, as hw.cpp does today, by decoding VRAM bytes on demand. The first is exact
and avoids the 5 s per 30 s of texture decodes and the 6.7 s of CLUT loads of the render thread; the second needs no guest knowledge and no changes. [D]

### 3.3 Things the native path must still handle

1. **Render-to-texture and effects**: the race builds the frame in a work buffer (`render_world`), then the motion-blur / colour filter / cross-fade / copy into the output, with
   up to ~18 target switches a frame. These are not mesh draws; they come from `func_004A3998` (10 pass types, source exists) and `func_004A9470` (3 KB, no source). Stage 3 must re-do
   them (PLAN.md phase 2). The "race colour filter" already special-cased in hw.cpp (309,680 sprites per 30 s folded into 79 draws) is part of this.
2. **Sprites and text** (`0x4A6788`: textured quad columns split at 512 px, REGLIST GIF): small; a CPU-side quad batcher is enough.
3. **Alpha-test/blend order** and Z: opaque first is not the game's order; keep the draw order of the chain. A tile GPU renders in submission order inside a target anyway.
4. **Texture formats** CT32/CT16/T8/T4 with CLUT and CSA: GT3R's `src/formats/gs_memory.cpp` and `tex1.cpp` (swizzle/CLUT decode, MIT) are a ready reference [X].

## 4. Staged plan with estimated gains

### 4.1 Stage 1: hand-written VU1 draw stage, same GIF output (CPU, NEON)

Scope: operands 0x367/0x371/0x37B/0x385/0x38F/0x399 and their -1/-5/-6 stubs (the draw stage only; stage A/B stay translated). Hook: the existing `register_native_program(key, fn)`
(`vu_micro.hpp`; programs are keyed by the hash of the code reachable from the entry, e.g. 27A8 = `936075FFBE07F724`, from the file names), `PS2_VU_NATIVE_CHECK` (default every 64th call).

**The check as it is cannot pass for a hand-written program**: `check_native` (vu_micro.cpp:829) compares **all 32 vf, ACC, vi, Q/P/I/R, MAC/status/clip, all 16 KB of VU memory, the kick list and the escape PC**.
The translated program leaves its dead temporaries (vf3-vf22, vi3-vi13, MAC, CLIP) in registers; a hand-written one would have to reproduce them. Two ways:
(a) give each native program a **live-out mask** (the VU state that later code reads: vf23-vf31 for non-BAL entries, vi14/vi15, memory ranges TOP+0xF1.., 870-873) and compare only that (small change in `check_native`);
(b) compute the dead values in an epilogue (the last iteration's values; mechanical but wasteful). **Recommendation (a)**, with the mask derived by the same liveness analysis the recompiler (`vurecomp.cpp`) already has for flags.

Clip fallback: before running, a native pre-pass computes the clip flags of the chunk's vertices (same matrix, same compare against G); if **any** vertex needs clipping the call goes to the translated program unchanged
(`reference` = the translated function exists when a native is registered: `e.reference`). So bit-exactness for the clipper is never at stake and the fast path stays simple. The fraction of chunks that need the fallback
decides the gain (T3 measures it).

Exactness details to reproduce: round-to-nearest NEON ops with `vfix` on loaded values and `vclamp` on results (`vu_ops.hpp`), `fp::div` exactly, `FTOI4` as `vftoi`.

Expected gain (estimate [G]): the draw stage family is ~85% of VU1 microcode time: 8.4 s per 30 s -> about 1-1.5 s with a 6-10x faster fast path (the fallback chunks keep their cost). VU1 thread busy time
14.3 s -> 7-8 s per 30 s (VIF unpacks 4.2 s, PATH3 1 s, XGKICK 0.5 s, between jobs 0.5 s remain). **Frame rate today: unchanged (~2.5 fps) because the render thread is the limit**
(GIF packets 30.0 s of 30 s). It moves the "no drawing" ceiling of the benchmark (test 54: 4.6 fps) to roughly 7-9 fps. Risk: low (checked live, switchable). Work: about 1-2 weeks including the check change.

### 4.2 Stage 2: skip the GIF/GS emulation for the mesh chunks

At the end of the native draw function, instead of writing the packet to VU memory and `xgkick`ing it into `gif::transfer` -> `queue::render()` -> `gs::kick` per vertex -> `hw::draw` per primitive (the
render thread works one primitive at a time: `gs.cpp:933 kick`, `hw::draw(State, Vertex*, count)`), the VU1 thread posts **one batch message**: `{GS state (decoded A+D of the chunk), vertex array in the GS Vertex struct,
strip table, draw kinds}`. New API in `hw`: `draw_strips(const State &, const Vertex *, const std::uint16_t *strip_lengths, int strips)`. The vertex struct and the whole texture/CLUT/target machinery
of hw.cpp stay (so the picture is the same), only the per-vertex register decode, the `Vertex` queue shuffling and `draw_on_cpu` checks per primitive disappear.

Expected gain [G]: of the render thread's sampled time (test 59/60: GPU wait 30%, **GIF packets 19-20%**, texture decodes 13-16%, uploads 6-10%, image transfers 4-6%, CLUT loads 3-4%, draw calls 3-4%,
draw setup ~8% in several parts) the packet decode and per-primitive setup is perhaps a quarter. If the render thread is the limit at 30 s of work for 74 frames, removing ~20-25% gives 2.5 -> **3.1-3.4 fps**.
Not transformative: the large costs (texture decode 5 s, uploads 4.9 s, downloads 4.8 s, GPU wait 6.9 s, CLUT loads 6.7 s) belong to the VRAM emulation, not to the vertex path. Work: 2-3 weeks. Risk: medium
(state decode must equal what the GS emulator derives from the same registers: validate with the capture facility `PS2_GS` capture/`gs.cpp capture::prim` that already logs draws).

### 4.3 Stage 3: the full native renderer

Replaces GS local memory by a texture registry and render targets by real FBOs with the game's frame structure, and handles the 2D/effect passes natively (3.3). The measured costs it removes: per 30 s,
texture decodes 5.0 s, CLUT loads 6.7 s (86 k loads a window), uploads 4.9 s (RAM-changed 5,083 uploads, 31 Mpx, most into the effect buffer that the port already drops), downloads 4.8 s, target copies/pages handed
between targets (2,528 pages in 158 copies per window), 1,401 framebuffer switches (172 Mpx of target each time summed), GPU work 16.3 s for 634 Mpx (palette lookup + bilinear = 8 dependent reads per pixel, fetch blends).
The shader work per frame (8.5 Mpx shaded a frame today) falls to about 3 Mpx of plain textured fills [G]. GT3 Revisited reports 27-30 fps with a *complete* re-implementation on the same device (docs/GT3R_VITA_NOTES.md),
so the GPU side of 30 fps is plausible; it needs the game logic too (4.4). Work: months (the 2D passes, `render_post_effect`, the model stream opcodes if the cut goes to L2/L3).

### 4.4 The ceiling no renderer lifts [G, from sampled shares]

Emulation thread over 30 s (74 frames): game code 24-25%, waits on the render thread to present 40-46%, waits on space in the VU ring 27-34%, IOP/SPU2 ~3%. So the EE itself is busy ~30%: ~9-10 s per 30 s = **~125 ms a
frame**, of which `0x4AB548/0x4AB6D8` (kick-side polling loops, 6-9%) is waiting disguised as game code, leaving about 60-80 ms of real game/display-list work. Therefore after stage 1+2 the race is limited
near **8-12 fps** by the EE emulation, and 30 fps needs the hybrid track B on top (decomp-compiled ARM for the hot guest code: physics `RunwayData::checkHit 0x3E5FD8`, `_render`, the list builders).

| stage | removes | fps (race), my estimate | confidence |
|---|---|---|---|
| now (test 59/60) | | 2.4-2.7 (up to 3.9 in some stretches) | measured |
| 1 | VU1 microcode 8.4 s -> ~1.5 s | 2.5 (render thread bound); VU/EE ceiling 4.6 -> 7-9 | medium |
| 1 + 2 | per-vertex GS decode | 3.1-3.4 | low |
| 1 + 2 + 3 | VRAM emulation, passes | 8-12 (EE-bound) | low |
| + track B EE speed-ups | game code | 15-30 | speculation |

## 5. First coding tasks (exact files)

None of these exist yet; paths are where they should go. Items marked (tool) can run on the PC without the game once the dump exists.

- **T1 (tool, today)** `native/tools/dl_dump.py race.ram race.spr --chain spr --mem`: walks the VIF1 chain, prints every tag, UNPACK, ITOPS, MSCAL (entry, ITOP, buffer), DIRECT GIF packets, histograms of UNPACK formats.
  Written, tested only on a synthetic chain. Run it on the owner's `race.ram` (read-only, **never copy the dump into the repo**) and fill the unknowns: BASE/OFFSET, MSCALs per frame, vertices per chunk, which formats each `kind` uses,
  the share of DIRECT (2D) packets vs mesh chunks, GS state per chunk. Update this document's [D] marks.
- **T2 (engine, 1 day)** `engine/runtime/src/vu_micro.cpp`: counters per MSCAL operand per 30 s (chunks, vertices (`NLOOP`), chunks that reach the clipper (`FCAND` taken at 0x2470/0x25C0/0x2710 and 0x2FE0 entered), triangles culled by ADC), printed in the existing `[vu] VU1 programs` line.
  This gives T3's numbers on the next Vita run.
- **T3 (engine, 1 day)** the same file: `check_native` gets an optional per-program live-out mask (`register_native_program(key, fn, mask)`), compare only masked registers/memory ranges.
- **T4 (engine, 3-5 days)** new `engine/games/gt4/vu1_natives.cpp` (add to the gt4 target in `engine/CMakeLists.txt` / `games/gt4`): `vu1_draw<Clip, Cull>()` template and registration for keys `936075FFBE07F724` (27A8) first,
  then 2058, 2300, 1EC8 (keys in `vu_entries.txt`/`vu1_table.cpp`); with the clip pre-pass and fallback; fast path in NEON with `vu_ops.hpp` primitives so rounding matches. Verify with `PS2_VU_NATIVE_CHECK=1` for the first Vita run, then 64.
- **T5 (engine, 2 days)** the same for the lighting program 10A8 (reflection; 0.3-0.5 s) and 0080/0418 only if T2 shows them heavy.
- **T6 (engine, 1-2 weeks)** `engine/runtime/src/gs/hw/hw.cpp` + `hw.hpp`: `draw_strips(...)` (stage 2) and a `vif.cpp`/`vu_micro.cpp` hook "if a native program produced the chunk, post `kBatch` instead of the packet". Compare screenshots (`capture::prim`) before/after.
- **T7 (guest-side study, 1 week)** hybrid hooks at L2: build `0x49D328` as a decomp-compiled ARM function (`src/network/unit_00494578/func_0049D328.cpp` exists and is matched) and `ModelSet2::_render` (no source: needs Ghidra on `~/tools`),
  to learn which Cmd/model draws what (names for debugging and for a model-level cache). Only after T1.
- **T8 (stage 3 prerequisite, tool)** hook list of texture uploads: from the dump and PS2_TRACE_DMA, which functions issue the `0x4A4DE0` transfers for model textures vs effect buffers (`func_004A4DE0`, `func_004A4CF0`).

## 6. Verified / guessed / unknown

**Verified [V]**: the VU1 image is one image; the stub/entry structure and the chooser table; the six draw loops and their arithmetic; ADC-based cull; the per-chunk memory offsets that the draw loops read and write; the Cmd/Item DMA
chain format of `0x49D328`; the matrix block of `0x49E548`; the A+D packet and the register tables; the kick of one VIF1 chain per frame; the bytecode nature of `_render` and opcodes 0, 1, 2-5, 10, 33-35, 43, 44, 52, 53; log numbers.

**Derived [D]**: the semantics of the lighting/convert stages; that mesh items are UNPACK streams in the formats of GT3 (positions float/int, ST floats, colours V4-8, strip table S-8); that the clip programs equal the plain ones for in-guard-band triangles;
what `vf24` (clamp) holds; the exact meaning of the F lane.

**Guessed [G]**: all fps and time estimates in section 4; the cost of the NEON version; the share of chunks that clip; GXM clipping behaviour; the BASE/OFFSET values; the 75 un-decoded `_render` opcodes; programs 0x3D50/0x3EA0.

**Unknown, to be answered by T1/T2**: how many MSCAL per frame and how many vertices; which fraction of GS primitives come from VU1 meshes vs DIRECT 2D (the render log shows ~8.7k primitives/frame, 245 batches, 285 passes: from the cumulative `[hw]` counters
744,636 -> 762,777 batches, 836,179 -> 857,247 passes, 28.01 M -> 28.65 M primitives over 30 s = 74 frames; the colour-filter sprites (309,680 per 30 s = 4.2 k a frame) may be counted inside the 8.7 k).

## 7. Credit and licences

- `upstream/GT3-revisited` (jib123w, MIT): `docs/formats/car_model.md` (VIF packet layout of GT3's models, strip-table convention, UNPACK addresses), `src/render/guard_band.h`/`.cpp` (guard-band clip description and the order
  near, far, bottom, top, left, right), `docs/dev/VITA.md` (Vita performance notes, already in `docs/GT3R_VITA_NOTES.md`), `src/formats/gs_memory.cpp`/`tex1.cpp` (GS swizzle/CLUT decode). Used here as **documentation of the sister game's identical conventions**; no code was copied, anything we reuse later keeps the MIT notice.
- `upstream/gt4-decomp-waimate` (MIT): all function sources quoted by address. Anything taken into the engine needs its notice.
- vitaGL (LGPL-3.0) as today.

Tools added: `native/tools/vu1dis.py` (VU1 disassembler: `vu1dis.py engine/games/gt4/vu1/936075FFBE07F724_27A8.bin --from 1B08 --to 1EC8`),
`native/tools/vu1_entries.py` (entry/stub classification and the 0x4ABB00 table), `native/tools/dl_dump.py` (display-list parser for the race dump).
