# Study: what controls how much geometry a GT4 race frame draws (2026-11-28)

Read-only static study (decomp `upstream/gt4-decomp-waimate` src/ + config/ symbol files, MIPS disassembly of the
retail `core.elf`, the 72 recorded VU1 images). Nothing was run. Addresses are guest addresses. Every "original word"
below was read from core.elf (text segment file offset 0x1000 = 0x100000; data 0x518A80 = 0x617A80).
Verification command for any word: `python3 -c` reading `core.elf` at `0x1000 + (addr - 0x100000)` (code) or
`0x518A80 + (addr - 0x617A80)` (data), little endian.

## 0. Findings in one page

1. **Nothing in the game is a simple "draw distance" variable.** The visible set is baked into course data (VisionList
   Voronoi cells, see 2.3) and each model is then frustum-tested with its bounding box in `ModelSet2::_render`.
2. **Biggest lever found: scenery LOD is switched OFF in the normal one-screen race.** `RacePS2Base::virtual_109`
   (0x3403B8, the main course draw) calls `ModelSet2::texLOD(0)`; only the split-screen path (0x33FD88) and the back
   mirror call `texLOD(1)`. With it off, `ModelSet2::_render` always uses LOD level 0 (full detail). One code word
   at 0x3403D8 turns the game's own distance LOD on (section 1.1).
3. **Second lever: far-clip cull.** `ModelSet2::farClip(1)` (D_00623890) makes `_render` drop a model when any
   bounding-box corner is beyond the far plane, instead of sending it to the VU1 clip programs. The game only
   uses it for reflection cars. Forcing it on (two code words) removes the far-plane clip work for everything.
4. **Car side passes you can remove with one `jr ra` each**: back mirror (0x341CC8), car reflection pass
   (0x341710) and its lights (0x341A30), projection shadow (0x3411A8), post effects (0x33F890).
5. VU1 entry chooser found (0x4ABB00): entry = base 0x1B38 (model fully inside frustum, no clipping) or 0x1C28
   (needs clipping) plus 0 / 0x50 / 0xA0 for the face-cull mode. So **hot entry 1C78 = "needs clip" + cull variant**.
   27A8 / 2908 / 2978 are vertex loops with CLIP + DIV inside the clip-capable region 0x2058-0x2D48 (4.4).
6. Not found: a global far-plane distance, a global "number of opponents drawn", a particle count. Reasons in 7.

## 1. Controls that can be applied (ordered by expected value / safety)

All code patches follow `menu_flip_cycle`: check the original word(s) first, patch only if they match.
Patch semantics for a MIPS function entry: `03E00008` (jr ra) then a delay-slot word (`00000000` nop or
`0000102D` move v0,zero). The EE core executes the delay slot, so the second word is part of the patch.

### 1.1 Enable distance LOD for course objects in the one-screen race (best candidate)
- Code: guest 0x3403D8, original `0000202D` (`move a0,zero`, the argument of the `jal ModelSet2::texLOD` at 0x3403E8,
  whose delay slot is `lw s2,4(v0)`). New `24040001` (`li a0,1`).
- Verify in decomp: `src/race/RaceBGMPS2_RacePS2Base/RacePS2Base__render_course.cpp` calls `ModelSet2__texLOD(0)` first;
  `RacePS2Base__render_world_split.cpp` calls `ModelSet2__texLOD(1); ModelSet2__texLevel(arg2 ? 2 : -1)` before
  `CourseData__render_course`, and `RacePS2Base__render_back_mirror.cpp` does `texLOD(1); texLevel(1)`.
  `texLOD` stores to `tex_LOD_enabled` = 0x006238A8 (config/gthd_globals.txt). Disassembly: 0x3403B8 is slot 109
  (vtable +0x370) called from `func_0033EAB8` for the course; 0x3403E8 = `jal 0x456810` (ModelSet2::texLOD).
- What it does: in `ModelSet2::_render` (0x455708) at 0x4558B4: if `tex_LOD_enabled` is 0, level `s8 = 0`; else
  level = `tex_level` (0x6238B0) if >= 0, otherwise distance based (`func_00455040`: apparent size
  `d = K * radius / distance`; level 0 if `d > D_006238AC`, 1 if `d > limit/2`, 2 if `d > limit/4`, else 3), then
  clamped to the model's LOD count (`lhu 30(s6)`, 0x4558DC-0x4558E8). `s8` indexes the per-level draw tables
  (`lw a1,68(s6)`, 0x455C0C) so it is a geometry LOD, not only a texture one (the name "texLOD" is misleading).
- Normal value: 0 (off) in a 1-player race. Reduced: 1 (on). Side effect: `tex_LOD_enabled` stays 1 until another
  caller sets 0 (RacePS2Base::render_course does at its start); other ModelSet2 users (HUD models, pit crew) then
  also pick LODs, harmless for models with one level.
- `limit` D_006238AC is 400.0 at load (data), rewritten every frame by `func_0033E8E0` (0x33E8E0 -> `func_00456828`) from
  the course scene field +0x50 (per course, heap). So do NOT poke it; use 1.2 below to bias instead.
- Expected effect: fewer triangles for every distant roadside object; fewer VU1 mesh calls only if models are
  skipped, not just simplified, so the gain is in vertices per call (VU1 time per call, entries 27A8/2908/2978),
  not in call count. Unverified: how many scenery models actually have more than one level.
- Risk: visible LOD pops; none known for crashes (split-screen already runs this path).

### 1.2 Bias the distance LOD level by +N (use with 1.1)
- Code: 0x4558D8, original `0040F02D` (`move s8,v0` right after `jal 0x455040`). New `245E0001` (`addiu s8,v0,1`);
  `245E0002` for +2. The clamp that follows (0x4558DC-0x4558E8) limits the level to LOD count - 1, so a bias past the
  last level is safe. Only affects the distance branch (tex_level = -1); a forced `tex_level` is untouched.
- Normal 0, reduced +1 (conservative) to +2. Expected: roughly one LOD step coarser everywhere.
- Alternative (data): `tex_level` 0x006238B0 is -1 at load. Setting it to 1 or 2 forces that level for all
  course models whenever `tex_LOD_enabled` is 1. The game itself uses 2 for the second split-screen view and 1 for the
  back mirror, so both values are known-good. Nothing in the one-screen path rewrites it except the back mirror
  (sets 1, never restores), so a one-time data poke would also work; the code patch above is more predictable.

### 1.3 Far-plane cull instead of clip (two words)
- Code: 0x455868 and 0x455B98, both original `8C433890` (`lw v1,14480(v0)` with v0 = 0x620000, i.e. load of
  `D_00623890` = ModelSet2::farClip flag). New `24030001` (`li v1,1`).
- Verify: `src/engine/unit_00450248/ModelSet2__farClip.cpp` stores `D_00623890`; `RacePS2Base__render_reflection_cars.cpp`
  brackets its work with `ModelSet2__farClip(1)` ... `farClip(0)`. In `_render` (0x455708) the bounding-box corners are
  transformed by VU0 and `vclipw` flags accumulated (AND in t0 = all outside, OR in a3 = some outside);
  0x455864-0x45588C: if farClip is set and `a3 & 0x10` (the +z/far bit) the model is skipped (v1 = 0), if a3 is 0
  it is drawn unclipped (v1 = 1), otherwise clipped (v1 = 2).
- State id 17: `v1 == 1` calls `func_004AB040(17)` (reset), else `func_004A1638(17)` (set) at 0x45589x; id 17 sets
  scratch state byte +9, which the VU1 entry chooser (4.2) maps to base 0x1C28 (clip) instead of 0x1B38 (no clip).
- Normal value 0 (except in reflection cars). Reduced 1. Expected: models that cross only the far plane are not drawn
  at all; they are the ones that today go to the slow clip entries. Side clip planes still clip. Models (e.g.
  large sky/terrain meshes) that legitimately straddle the far plane will vanish. Risk medium: needs a visual check
  on a few tracks (long straights, a big terrain mesh).

### 1.4 Back mirror pass off (cockpit/bumper cameras)
- Code: 0x341CC8 `27BDFFE0` -> `03E00008`, and 0x341CCC `0000282D` -> `0000102D` (jr ra; move v0,zero).
- Verify: `RacePS2Base__render_use_back_mirror.cpp` (slot 117 = vtable +0x3B0 = 0x341CC8): true when mirror rate
  (always 1.0, 0x341D78) > 0.01, `self+0xCC8 == 0` and the camera virtual +0x1A0 says it has a mirror.
  `func_0033EAB8` only calls `render_back_mirror` (+0x3C0) when it returns true.
- `render_back_mirror` draws the whole course again (`CourseData__render_course` at texLOD 1/texLevel 1) and the
  cars (`+0x380`) into a small buffer, so it is a second world pass. Only with in-car cameras; normal value 1 there,
  reduced 0. Expected: removes one extra course + car pass per frame in those views (nothing in chase view).

### 1.5 Car reflection pass and its lights off
- Code: 0x341710 (`RacePS2Base::render_reflection_cars`, orig `27BDFC90 FFB30318`) and 0x341A30
  (`render_reflection_car_lights`, orig `27BDFFC0 FFB20010`): write `03E00008 00000000` at each.
- Verify: `RacePS2Base__render_reflection.cpp` (0x3411D0) calls them (+0x388, +0x390) when the course flags
  `scene+0x10 & 0x10000` / `& 0x20000` are set, and only if `course+0x24` or `course+0xC8` is nonzero. The cars
  function (`..._reflection_cars.cpp`) redraws up to 6 sorted cars (`RaceEntryBase::sortEntryCar`) into the
  reflection texture. Only courses with reflective ground use it.
- Normal: runs on such courses. Reduced: skipped, reflection texture shows no cars. Expected: up to 6 car draws
  fewer per frame on those tracks. Not measured how many tracks have the flags.

### 1.6 Projection shadow off (cheaper shadow path)
- Code: 0x3411A8 (`RacePS2Base::isUseProjectionShadow`, orig `8C85006C 3C060080`): `03E00008 0000102D`.
- Verify: the source returns `scene+0x10 & 0x800000`. Its only caller `func_00341068` (vtable +0x488) renders the
  shadow: result 0 takes `func_003D6980(...)`, nonzero renders a 256 x 256 projected shadow with a model draw
  (`func_0049CE00`, `func_003D6930`, `func_00397320`). The game has both paths (course flag), so 0 is a supported state.
- Expected: one fewer model draw + one 256 x 256 buffer per car per frame on courses that enable it. Not measured.

### 1.7 Motion blur / crossfade / defocus
- `RacePS2Base::render_post_effect` (0x33F890, slot 105): `03E00008 00000000` removes both (orig `27BDFFE0 FFB00000`).
  They are full-screen GPU passes (docs/STUDY_DECOMP.md 4), not VU1 work. Motion blur needs `self+0xCF58` set and
  camera conditions; defocus (`isUseDefocusEffect`) needs `self+0xCC8 != 0` (replay/photo style modes) and camera
  flag 0x4000; so they are probably already off in a normal race. Low value for VU1, listed for completeness.

## 2. How the frame is organised (verified reading)

### 2.1 Call chain (all from the decomp + vtable at 0x679378)
`RacePS2Base::render` (0x33D970) -> slot 104 `render_world` (0x33DEA8; the one-screen path is `func_0033EAB8` for the
world) -> `func_0033E8E0` (sets `D_006238AC` from scene+0x50), `func_00397CE0` (scene: `func_004568B0(scene+0x34)`,
`func_004568A0(scene+0x34 * scene+0x30)`), sky/background `func_00396B80(course, course+0x54, -1, 1.0, 1000.0)`,
course `func_00396D40`, then +0x370 (0x3403B8 course draw), +0x378 (0x3411D0 reflection), the cars at +0x380
(0x340950), +0x3D8/+0x3E0/+0x3E8 (pit/ghost/effects, in .data stubs at 0x5F3B30..), back mirror (+0x3C0),
spark/smoke sets (`func_003B7B68..003B88C8`, `func_003E5338` flares via ModelSet2). `func_00396B80`'s `1.0, 1000.0`
are near/far of the **sky** model projection only (it builds a GL-style depth matrix: mat[10], mat[14]).
Slot numbers: vtable offset = 8 * (slot + 1); verified: +0x348 -> 0x33DEA8, +0x370 -> 0x3403B8, +0x380 -> 0x340950,
+0x3B0 -> 0x341CC8, +0x498 -> 0x342EE0 (`python` read of 0x679378 + off + 4).

### 2.2 Cars (0x340950, no source; read from the disassembly)
- Calls `ModelSet2::farClip(1)` at the start (0x34099C) and `farClip(0)` at the end (0x341018): car bodies are
  already far-cull-only.
- Builds a `Sorter` of at most 6 entries (`func_00340738`, `Entry entries[6]`): only cars that pass the frustum box
  test `func_00340550` (position +/- 4.0 units, `func_0049B330`) and `Automobile::getDrawMode` (0x366678) are drawn.
  GT4 has at most 6 cars, so there is no "number of cars" variable; the cheapest way to draw fewer opponents is
  fewer entries in the race setup (menu/arcade), not a poke.
- `Automobile::getDrawMode` (`unit_00364818/Automobile__getDrawMode.cpp`): 3 = not in race, 0 = hidden, 1 = ghost-like,
  2 = normal. Computed per car from car-struct bytes (+0x441 etc.), so no global.
- Per car: up to `ctx` reflection/env passes (count at ctx+0x230, read at 0x340DC0): the player's car all passes,
  other cars at most 2 (`slti v1,s0,3; movz s0,2` at 0x340DE0). Passes call the car draw virtual at +0xD0.
- Car models are loaded from `car/lod/`, `wheel/lod/`, `tire/lod/`, `wing/lod/` in a race and from `.../menu/`
  in the showroom (`GT4Model__CarModel__get*FileName.cpp`, argument 1 = menu). So the race already uses the low
  detail car files; there is no further car LOD variable.

### 2.3 Course visibility
- `CourseData::render_course` (0x396E10): `VisionList::getVoronoi(x,y,z)` (0x4580F0) of the camera position returns
  a list: `u16 count; u16 modelIndex[count]` (read in `render_course_2` 0x396F00); each index goes to
  `ModelSet2::_render` (frustum box test, LOD, farClip). Billboards (trees/flags sprites) are drawn from the same
  list only if `flags & 1` (the `a2` argument = scene+0xF30 / +0xF34 / +0xF38 depending on caller).
- The list content and its order are course data (heap); I could not tell if it is sorted by distance. A cap on
  `count` would need a 3-instruction hook at 0x396F34 (`lhu s4,0(s3)`), i.e. a trampoline, not a one-word patch;
  untested and possibly visible (objects pop). Billboards (roadside sprites) can be skipped with one word: 0x396F8C
  `32A20001` (`andi v0,s5,1`, verified) -> `0000102D` (`move v0,zero`), so the following `beqzl v0` (0x396F90) leaves.
  This drops every billboard of the vision list (also the ones drawn through the `func_00450558`/`BillboardSet` calls);
  what they look like in game (trees, grandstand sprites?) is unverified.

## 3. Fixed globals involved (data/bss around 0x6238xx; written by the setters named)
| address | name / setter | load value | meaning |
|---|---|---|---|
| 0x00623890 | D_00623890, `ModelSet2::farClip` (0x4567B0) | 0 | 1 = cull instead of clip at far plane (1.3) |
| 0x00623894 | `func_004567C0` | 1 | ModelSet2 state: id 5 set/reset in `begin` (cull-face related); cleared by `func_00396B20` |
| 0x00623898 | `func_004567D0` | 1 | `begin/end`: `func_004A29A8(1)` colour write; 0 around some course parts |
| 0x0062389C / 0x006238A0 | `func_004568A0` / `func_004568B0` | 0 / 1.0 | `begin`: `func_0049F3C0(3,..)`, `(2,..)` set from scene+0x34*0x30 / +0x34 every frame |
| 0x006238A4 | `func_00456800`, never called | 200.0 | threshold of the in-model LOD-switch opcode (0x455D90-0x455E30): level 0 if apparent size > 200, then 100, 50. Constant in .data; **poke to 400.0 / 800.0 = coarser branch choice** (only models whose bytecode has that opcode) |
| 0x006238A8 | `tex_LOD_enabled`, `texLOD` | 0 | 1.1 |
| 0x006238AC | `func_00456828`, from scene+0x50 each frame | 400.0 | distance-LOD limit (rewritten every frame, do not poke) |
| 0x006238B0 | `tex_level`, `texLevel` (0x456838) | -1 | forced level; -1 = by distance (1.2) |
| 0x006238B4 / 0x006238B8 | `func_004567E0` / `func_004567F0` | 1 / 1 | ModelSet2 state toggles (concourse/pit parts set 0) |
Only 0x6238A4 is a clean "poke once" variable: nothing writes it after load. All other useful controls are rewritten by the game
each frame or are per-course heap data, hence the code patches.

## 4. VU1 entries (the six hot ones)
### 4.1 What the 72 files are
All 72 `engine/games/gt4/vu1/*.bin` are byte-identical (same md5) 16 KiB images: one VU1 micro-memory image
(2,046 non-empty 64-bit words, addresses 0x0000-0x3FE8). The file name suffix is just the entry address recorded.
So "entry" = which start address inside the same program. 17 XGKICK sites (0x17F8, 0x2040, 0x22B8, 0x25A8, 0x26F8,
0x2A10, 0x2D40, 0x3BC8, 0x3E58, 0x3FB0 ...), 47 CLIP instructions (0x2340-0x3D40), 38 DIV.
### 4.2 Entry chooser (verified in disassembly, 0x4ABB00)
State block at scratchpad 0x70002000; `func_004A1638(id)` (set) / `func_004AB040(id)` (reset) switch:
id 14 -> byte +8, id 15 -> byte +11 (then `j 0x4ABB00`), id 17 -> byte +9 (then `j 0x4ABB00`), id 18 -> byte +10.
`0x4A19B0(n)` stores +712 (cull mode 0..3) and `pglFrontFace` 0x4A19D8 stores +716, both then `j 0x4ABB00`.
`0x4ABB00`: base = 871 (byte+9 == 0) or 901 (byte+9 != 0); if byte+11 == 0 entry = base; else by +712:
0 or >3 -> base; 1 -> base+20 (front-face 0) / base+10; 2 -> base+10 / base+20; 3 -> 0 (nothing drawn).
Stored to state+20 and used as the MSCAL immediate (units of 8 bytes) by `0x49D328` (model part packet writer,
`or a3,s3,0x14000000`). In bytes: bases 0x1B38 (no clip) / 0x1C28 (clip), variants +0x50 / +0xA0:
**1B38, 1B88, 1BD8 and 1C28, 1C78, 1CC8**. `ModelSet2::begin` sets ids 15 and 17; `_render` resets 17 for models fully
inside the frustum (1.3). Hence **1C78 = clip-capable body program with one of the two culling variants** (very
likely back-face culling; unverified). Other bases come from other state paths (0x49E758.. selectors write
0xB48, 0x5B0, 0x788, 0x418, 0x290, 0xEA0, 0x960, 0x118 etc. as VU data addresses/entries); not followed.
### 4.3 Other entries, what the code looks like (my approximate VU decoder, treat as hints)
- 2058: 2-word stub (`ior vi11,vi0,vi0; b +4` / `iaddiu vi11,vi0,32; b +1`), i.e. a flag set then jump to shared code.
  1C78: stub with `b 355`/`bal -916` into shared code (consistent with 4.2: entry stubs choose a variant).
- 27A8, 2908, 2978: loop bodies with per-vertex CLIP and DIV, between XGKICK sites 0x2040 and 0x2A10: the
  perspective-transform/clip-flag/emit loop of the mesh renderer. 27A8 is the longest (140 us/call in the log),
  2908/2978 are adjacent variants (0x70 bytes apart).
- 10A8: begins with `lq` of constants from VU data memory (0, 0xCC, 0x40, 0xC9 ...) and an I-bit 0.5: a set-up/lighting
  entry. The numbers 533 (0x215 = 0x10A8/8) and 673 (0x2A1 = 0x1508/8) written at 0x49F1D0 / 0x49F14C are VU **data**
  addresses of light blocks (they follow `qmtc2` light matrices), not entries: coincidence, do not read it as a mapping.
- I could not map 27A8 / 2908 / 2978 / 10A8 / 2058 to a concrete object class (road, car, scenery) statically: the entry
  is stored in the model's own draw records, not in code.

## 5. Particles, tire, sparks
- Sparks: `ParticleManager`/`SparkParticle` (0x3C1430..), spawn `func_003C24A8(mgr,pos,vel,color,count)`; the one caller
  found (0x390C38 inside `RaceCarModel`) clamps `count` between the config object's +156 / +160 fields and scales
  by +164 (a per-car tuning struct, heap). Tuning table `particle_param_` at 0x00621B50 (172 bytes, bss; f10 spread,
  f14-f18 speed, f20-f24 size ...). Each spark is one `ThickLine2` immediate line, not a VU1 mesh program, so it is
  not a VU1 cost; no safe poke because the table is bss (filled at runtime) and I did not find the fill.
- Smoke: `RaceSmoke__update` (0x3E7A58) works on a pool `Pool{recs,head,freehead,cfg}`, 64-byte records; the pool
  size is where it is allocated (not found). Not a fixed global.
- Tire models: `LodTireManFL..RR`, `LodFuelMan` strings = pit-crew objects, not race tires.

## 6. Game's own options
Strings in core.elf: `quality_level` (MCarFace set/get, showroom face), `photo_quality`/`MPhotoRenderFace::setHighQuality`
(photo mode), `shadowOpacity`, `shadowDarkness0-3`, `shadowBlur0-3` (UI/shadow styling), `mirror` (UI text). None of them is
read by the race renderer paths above. The only per-course switches are course-data flags in `scene+0x10`:
0x800 flares, 0x8000/0x200000 (effects at +0x3F0/+0x3F8), 0x10000/0x20000 reflection cars/lights, 0x100000,
0x400000, 0x800000 projection shadow, 0x1000000 (`+0x378` render). They live in heap course data, so host pokes
need the object address (found through `RacePS2Base` vtable 0x679378 at object+0 and +0x64; see 8).
Replay / camera: no setting changes LOD; replay uses the same `render_world`. `RacePS2Base::checkReplayLoop`,
`initializeReplayStyle` only choose replay style. Defocus/motion blur: 1.7.

## 7. What I could not verify
- Any global far-plane or draw-distance value: the projection is built by `func_004A40B0(fov, aspect)` (0x4A40B0,
  stores fov/aspect and clip guard constants into scratchpad +4000..+4048 -> VF20-23) and `func_00397DA0`; the
  far plane value was not located. `func_00396B80`'s 1000.0 is the sky model only.
- The projection scale K in the LOD size test (`D_008465E4`, bss) and so the real distance of the LOD thresholds.
- How many scenery models have > 1 LOD level (1.1/1.2 gain), and the order of the vision lists.
- VU1 entry -> object class for 27A8, 2908, 2978, 10A8, 2058 (4.3); the +0x50/+0xA0 variant meaning (4.2).
- No patch was tried on a Vita or PC. All "expected effects" are reasoning from code, not measurements.
- `func_004A19B0` (cull mode setter) and cull-mode meaning are inferred from its use, not named in the symbols.

## 8. Suggested first experiment order (one change per test, per docs/KNOWLEDGE batch rule)
1. 1.1 + 1.2 (+1): check roadside object pops, check `[vu] programs` per 30 s and the 27A8 time.
2. 1.3 far cull: look at long straights and tunnels.
3. 1.4 (in-car view) and 1.5/1.6 together (car side passes), then 1.7.
4. 0x6238A4 poke 200.0 -> 400.0 as a gentle data-only variant of 1.2 for models with the LOD-switch opcode.
Gate each patch on the original word(s) like `menu_flip_cycle` (`ld32(addr) == orig`), e.g. check
`ld32(0x3403D8) == 0x0000202D && ld32(0x3403E8) == 0x0C115A04` (the jal to texLOD) before 1.1.
