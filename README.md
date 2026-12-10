# GT4Vita

Work in progress: Gran Turismo 4 (PS2, NTSC-U SCUS-97328) as native PS Vita homebrew.
The game boots and is playable on a real Vita, but slowly (see Status). Details, measurements and
decisions are in [docs/PORT_NOTES.md](docs/PORT_NOTES.md).
Lessons from the author's PaRappa the Rapper 2 Vita port, which runs at ~60 fps: [docs/PARAPPA2_LESSONS.md](docs/PARAPPA2_LESSONS.md).

## Status (2026-12)

| Area | State |
|---|---|
| Boots, menus, races on a real Vita | yes |
| Menus | about 15-25 fps |
| Races | about 1.6-4.4 fps (goal: 10+) |
| Audio | off by default; emulation is far below real time, so it stutters |
| Linux PC build | runs from the original disc image (reference for correctness) |

**Why it is slow.** The port recompiles the PS2 EE code and emulates the Graphics Synthesizer (GS) on
top of OpenGL (vitaGL). In a race the render thread is full: roughly 640,000 primitives per 30 s at
about 13 us each, plus about 90,000 palette (CLUT) loads that force GPU flushes and waits. The VU1
thread is the second bottleneck. The PS2 GS memory model is imitated faithfully, which is exactly
what makes it expensive on a Vita.

### Done so far
- Dropped unused effect buffers in races (+35%).
- Hand-written, bit-exact native versions of 10 VU1 programs (checked against the translated
  versions on the device: 0 differences in about 25,000 checks per run).
- Fast paths for GIF packet decoding, VIF unpack and image transfers; NEON texture fingerprints.
- Exact overlap pre-check (fallbacks to the slow path went from 26-29% to 0).
- Timing instrumentation (per-stage sampler, CLUT counters) so every change is measured on the Vita.
- Hybrid-code experiments: biased guest pointers and a converter (`native/tools/biasptr.py`).
- Upstream refresh: gt4-decomp now matches 30,394 of 30,874 functions (98.4%).

### Tried and rejected
- Skipping flushes around CLUT loads: broke colours (ghosted menus, blue minimap). Off for good.
- Real-time audio pacing: slow-motion audio. Off.
- Nearest palettes, palette caching on the CPU, LOD pokes: no measurable gain.

### Unproven (off or experimental, switches in options.txt)
- `PS2_GPU_EPOCH_WAIT` (fewer GPU waits; one screenshot showed stripe corruption, suspect).
- `PS2_GPU_FRESH_MERGE`, `PS2_RENDER_SCALE` (resolution scaling did not engage yet).

## Plan
1. **A Vita-native renderer** instead of GS emulation: translate the game's display lists into
   Vita-friendly draw calls with real textures and palettes resolved once, no GS memory imitation.
   Design in [docs/NATIVE_RENDERER_DESIGN.md](docs/NATIVE_RENDERER_DESIGN.md). This is the real fix and
   weeks of work; it is staged so each step can be verified on the device.
2. Until then: reduce CLUT-load flushes, write the remaining VU1 natives, find why one track
   interprets an unrecompiled VU1 program, debug render scale.
3. Hook native functions from the decompilation into the recompiled code (one batched
   retranslation, since each retranslation takes hours).
4. Audio only after the game runs near real time.

Honest outlook: with the current design, 10 fps in races is unlikely; the native renderer is what
could get there.

**No game data is included or will be.** You need your own disc image; the port reads it at runtime.
How to build a VPK from your own disc: [docs/BUILD_YOUR_OWN.md](docs/BUILD_YOUR_OWN.md).
Never commit the ISO, extracted files, translated/generated game code or dumps.

## Credits

This port builds on the work of others (exact revisions in PORT_NOTES.md):

| Project | Author | License | Role here |
|---|---|---|---|
| [ps2-web-recomp](https://github.com/snuri00/ps2-web-recomp) | snuri00 | MIT | base: EE recompiler and PS2 runtime, vendored and modified in `engine/` |
| [gt4-staticrecomp](https://github.com/moesuito/gt4-staticrecomp) (GT4Recomp) | João Alano (moesuito) and contributors, from Kaezzey's original | MIT | GT4-specific reference (VU1 microcode, fixes, studies) |
| [gt4-decomp](https://github.com/gustavocanepa/gt4-decomp) | Gustavo Canepa and contributors | MIT | names, layouts and engine knowledge; source for native code |
| [gt4-decomp fork](https://github.com/WaimateWihongi/gt4-decomp) | WaimateWihongi | MIT | native-host experiment (reference) |
| [GT3 Revisited](https://github.com/matt-pulsipher/GT3-revisited) | Matt Pulsipher | MIT | structural reference for a multi-platform GT engine |
| [Gran Turismo Modding Hub](https://nenkai.github.io/gt-modding-hub/) | Nenkai and the GT modding community | - | file formats, VU1 microcode encryption |

Gran Turismo and PlayStation are trademarks of Sony Interactive Entertainment. This is an unofficial
fan project, not affiliated with or endorsed by Sony Interactive Entertainment or Polyphony Digital.
