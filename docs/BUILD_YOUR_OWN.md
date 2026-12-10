# Build your own VPK

This repository contains no game data, no translated game code and no VPK, and never will.
To run GT4Vita you build a VPK on your own PC from a disc image you own, and copy your own disc
to your own Vita. This guide describes the steps as they exist in the repo today. Anything marked
**not yet scripted** is done by hand or is not reproducible from the repo alone; none of it is
guessed here. Background and measurements: [PORT_NOTES.md](PORT_NOTES.md).

Status reminder: it boots and plays on a real Vita, but slowly (menus about 15-25 fps, races about
1.6-4.4 fps). Expect a technology demo, not a playable game.

## What you need

- A legal dump of Gran Turismo 4, NTSC-U (SCUS-97328). The development disc is Redump 955
  (PORT_NOTES, "The owner's disc"); other dumps are untested. The disc image goes in as `.iso`.
- A Linux PC. The scripts are bash and Python 3; the author uses Arch/Bedrock. Plenty of RAM and
  time: translating the game's EE code takes hours the first time (`tools/retranslate_natives.sh`
  says so; later builds only redo changed units).
- Host tools: `git`, `cmake`, `ninja` (or the `tools/bin/ninja` wrapper, which caps `-j6`;
  `tools/build.sh` puts it first on `PATH`), `clang++` (the scripts call `tools/host-clang++`,
  a wrapper written for the author's machine; edit or replace it if your clang links fine
  without it), `python3`, `p7zip` only if your image is a `.7z`.
- vitasdk, the **hardfp** build, at `/usr/local/vitasdk-hardfp` (GCC 15.2). `tools/build.sh vita`
  and `tools/build_vitagl.sh` force that path. How the hardfp SDK was built: **not yet scripted**
  (PORT_NOTES, decision D2). A stock softfp vitasdk is not what the build is tested with.
- vitaGL, built by `tools/build_vitagl.sh` (below). It needs `git` access to
  `https://github.com/Rinnegatamante/vitaGL` (or `VITAGL_SRC=<clone>`).
- A Vita with HENkaku/Enso and unsafe homebrew enabled (the VPK asks for the extended memory
  budget, `ATTRIBUTE2=12`), VitaShell, and about 6 GB free on `ux0:`.
  Optional: the kubridge plugin, needed only for `crash.txt` (see below).
- Check which of these you have before a multi-hour run: `ls /usr/local/vitasdk-hardfp/bin`,
  `cmake --version`, `ninja --version`.

## Where your own files go (never committed)

All of these paths are gitignored (`engine/.gitignore`: `/games/`, `/generated/`, `/build/`;
root `.gitignore`: `*.iso`, `*.elf`, `*.vpk`, `eboot.bin`, `upstream/`, ...). Check with
`git status` before every commit; do not `git add -f`.

| Path | What | Made by |
|---|---|---|
| anywhere, e.g. `~/isos/gt4.iso` | your disc image | you |
| `engine/games/gt4/disc.iso` | symlink to your image | `engine/scripts/port.sh` |
| `engine/games/gt4/core.elf` | the game executable decrypted from the disc's `CORE.GT4` | `engine/scripts/port.sh` |
| `engine/games/gt4/vu1/` | recordings of the VU1 programs the game uploads | `engine/scripts/port.sh` (exploring runs) |
| `engine/games/gt4/entries.txt` | extra code entry points found by the exploring runs | `engine/scripts/port.sh` |
| `engine/generated/gt4/` | translated C++ of the game | `tools/build.sh` |
| `engine/build/<target>-gt4/` | binaries, `GT4Vita.vpk` | `tools/build.sh` |
| `engine/games/gt4/vu1_natives.cpp` | the author's hand-written VU1 natives | **not published**, see below |
| `upstream/vitaGL` | vitaGL checkout | `tools/build_vitagl.sh` |

## Build steps

### 1. Prepare the game inputs on the PC (one time)

```
cd engine
scripts/port.sh gt4 /path/to/gt4.iso --native-only
```

This is the upstream-style pipeline (`engine/scripts/port.sh --help`): it reads `SYSTEM.CNF`,
extracts `CORE.GT4` and decrypts it to `core.elf`, translates it, runs the game headless to find
code the static pass missed, records the VU1 programs it sees, and builds a Linux runner. It
creates `engine/games/gt4/{core.elf,vu1/,entries.txt}`.

Caveats, taken from PORT_NOTES (Phase 1/2):
- With the default input the exploring run never leaves GT4's name-entry screen and records no
  VU1 programs. The author's run used `--press frame:button` options to walk through to a race
  (name, format, intro, Arcade, Single Race, Nordschleife, Ford Ka, race) and recorded 86 VU1
  programs. The exact schedule is only in the session notes: **not yet scripted** as a single
  command. `--press` and `--frames` are the knobs; check that `engine/games/gt4/vu1/` is not empty.
- `engine/scripts/setup.sh` (called by `port.sh`) fetches wgpu-native for the Linux window
  build. If you only want the Vita VPK this is extra weight; there is no switch to skip it other
  than `--native-only`, which only skips the browser/Emscripten part.
- Linux check build (optional): `tools/build.sh linux`, then run `engine/build/native-gt4/ps2run`
  with your disc. This is the correctness reference.

### 2. Build the patched vitaGL

```
bash tools/build_vitagl.sh
```

It clones vitaGL into `upstream/vitaGL`, checks out commit `e1473ff`, applies the six patches in
`tools/` in order (`vitagl-link-guard`, `-native-color`, `-finish`, `-depth-off`, `-scene-hook`,
`-fence`; the last is `tools/vitagl-fence.patch`) and builds with the hardfp SDK. All six are
required: the renderer calls `vglSceneFlush`, `vgl_scene_hook` and
`vglSetFramebufferDepthOff`, which exist only with them. vitaGL is LGPL-3.0: if you ever pass a
binary to someone, the LGPL relinking terms apply (and a VPK containing your game is for your
own use only).

### 3. Translate and build the Vita VPK

```
JOBS=6 bash tools/build.sh vita
```

`tools/build.sh vita`:
- builds the host tools `eerecomp` and `vurecomp`, translates `core.elf` and `vu1/` into
  `engine/generated/gt4` (hours the first time),
- configures CMake with `vitasdk-hardfp`, `-O2 -fno-schedule-insns -fno-gcse`, builds `ps2run`
  and packs the VPK,
- refuses to build if any `printf` format uses `%z`, `%j`, `%t`, `%hh` (they crash on the Vita's
  newlib),
- ends with `engine/build/vita-gt4/GT4Vita.vpk` (about 21 MB, title ID `GT4V00001`).

Memory use is high (single generated units took about 550 MB; lower `JOBS` if the machine
swaps).

Placeholder LiveArea art is already in the repo (`engine/host/vita/sce_sys`, produced by
`tools/make_livearea.sh`, plain text on a gradient). If you want bubble art from your own
screenshots, `tools/make_livearea_personal.sh <screenshot.png>` writes it to
`engine/games/gt4/livearea/` (gitignored). Wiring that folder into the VPK is **not yet
scripted** in `tools/build.sh`; do not put such art in the repo.

### 4. Optional pieces that are not in the repo

- `engine/games/gt4/vu1_natives.cpp` (hand-written bit-exact natives for 10 VU1 programs, enabled
  with `PS2_VU_NATIVE=1`) is gitignored and not published. `engine/CMakeLists.txt` only compiles it
  if the file exists, so the build works without it; `PS2_VU_NATIVE=1` then has no natives to use
  and the VU1 programs run translated. Plan to reproduce it from the repo: none yet.
- Hot-function natives (`PS2_HOT_NATIVES=ON`): `tools/retranslate_natives.sh [--go]`. Without
  `--go` it only edits `engine/runtime/src/natives.txt`; with `--go` it retranslates and
  rebuilds (hours). Experimental.

## Installing on the Vita

1. Copy `engine/build/vita-gt4/GT4Vita.vpk` to the Vita (USB or FTP in VitaShell, for example
   `ux0:Homebrew/`) and install it in VitaShell (X on the file). Unsafe homebrew must be on.
2. Create the data folder and copy your disc:
   - exFAT card: `ux0:data/gt4vita/gt4.iso` (5.3 GB, single file).
   - FAT32 card (no file may reach 4 GB): split it on the PC and copy the parts:
     `split -b 2G -d -a 1 gt4.iso gt4.iso.` gives `gt4.iso.0`, `.1`, `.2`. The runner reads the
     parts as one image and logs `[disc] ... is split into N parts`.
   - To use another path, set `GT4_ISO=<path>` in `options.txt`.
3. Start GT4Vita from LiveArea. The first launch writes `options.txt`, makes `core.elf` from your
   disc's `CORE.GT4` (about 2 s) and creates `card.ps2` (the virtual memory card). Leave it
   charging for the first run: shaders compile once (about half a second each) and are cached in
   `ux0:data/shader_cache/GT4V00001`.

Card layout, `ux0:data/gt4vita/`:

| File | Meaning |
|---|---|
| `gt4.iso` or `gt4.iso.0 ...` | your disc (you copy it) |
| `core.elf` | made on the first launch from the disc |
| `card.ps2` | the game's virtual memory card (saves) |
| `options.txt` | `PS2_*` switches, see below |
| `log.txt` | everything the runner prints, rewritten at every launch |
| `crash.txt` | appended crash reports (needs kubridge) |

## options.txt

One `KEY=VALUE` per line; `#` comments; lines starting with `-` are runner arguments. All
switches are the `PS2_*` environment variables, loaded at startup. The app writes a default file
on first launch; an untouched older default is replaced by a newer default, an edited file is kept.

A safe starting set is [options_test67.txt](options_test67.txt): hardware GS path, movie B-frame
skip, fast GIF/unpack/image paths, state and GL caches, adaptive vsync, and `PS2_GS_DEBUG=1`
(which makes the log say which cache is at fault if corruption shows up). Its first comment lines
explain what it dropped relative to earlier tests. Copy it to `ux0:data/gt4vita/options.txt`.
Note it lists `PS2_VU_NATIVE=1`, which does nothing without your own `vu1_natives.cpp`.

Other sets: [options_lod.txt](options_lod.txt), [options_all_on.txt](options_all_on.txt) (more
experimental; may corrupt colours or stripe). Known switches are listed in
`engine/host/known_options.inc`; the runner prints `[stability] unknown option X; did you mean Y`
for typos. `PS2_SAFE=1` removes the experimental switches and turns default-on speedups off, which
is the first thing to try when something looks wrong. Audio is off by default.

## Reading log.txt and crash.txt

`log.txt` is line-buffered and rewritten on each launch; copy it off the card before launching
again. What to look for:
- Start: `[vita] GT4Vita start` with free memory; `[disc] ... split into N parts, 146 files`
  (disc found); `[stability]` lines (options warnings, whether crash reporting is on).
- `[speed] frame N: ... fps, free X MB` every 5 s. Free memory trending to 0 is a leak; the last
  `[speed]` line before the log ends tells you roughly where it stopped.
- Log ends with no crash line: a hang or the system killed it, not a fault.
- vitaGL errors and failed allocations (first 300) and skipped draws after a shader that did not
  compile are logged once each.
- `[hw]` and `[native]` summary lines per 30 s with counters (CLUT loads, native hits).

`crash.txt` is written by an exception handler on data abort, prefetch abort or undefined
instruction: faulting `pc`, `lr`, `sp`, fault address, registers and the guest EE/IOP program
counters. It needs the **kubridge** plugin; without it `log.txt` says
`[stability] no kubridge: crash report off`. The system's own dump
(`ux0:data/psp2core-*.psp2dmp`) is still created and can be read with Vita crash tools. When
reporting a problem include `log.txt`, `crash.txt` and your `options.txt`, but never any part of
your disc.

## What is not reproducible yet

- Building the hardfp vitasdk (not scripted).
- A one-command exploring run that reaches a race and records all VU1 programs.
- LiveArea art from your own screenshots inside the VPK.
- `vu1_natives.cpp` (not published).
- A clean-machine run of the whole chain: it has only been done on the author's machine, so
  expect to fix paths (`tools/host-clang++` is machine-specific).
