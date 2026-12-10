# Frame capture format (PS2_CAPTURE=1)

Code: `engine/runtime/src/framecap.{hpp,cpp}` (recording), `native/tools/capreplay/` (PC tool). Captures are game-derived data:
`capture/`, `cap_*.bin`, `*.tga` are in .gitignore, never commit them.

## Switches (options.txt / environment)
| switch | meaning |
|---|---|
| `PS2_CAPTURE=1` | enable (exactly `1`; the older `PS2_CAPTURE=<frame>,<dir>[,n]` GS vertex dump in gs.cpp is a different feature and ignores `1`). Experimental: removed by PS2_SAFE=1 |
| `PS2_CAPTURE_FRAMES=n` | frames (vblanks) per capture, default 4 |
| `PS2_CAPTURE_AFTER_S=s` | start one capture s seconds after boot |
| `PS2_CAPTURE_MB=n` | RAM buffer, default 96, allocated once at the trigger; when full the capture stops and the file is flagged truncated |
| `PS2_CAPTURE_DIR=path` | default `ux0:data/gt4vita/capture` (Vita), `capture` (PC) |
| `PS2_SHOT_EVERY_S=s` | a screenshot of the displayed frame every s seconds: `shot_NNNN.tga`, at most 200 files |

Trigger on the Vita: hold L + R + SELECT for 1 s (checked in the host's pad poll, port 0). At most 3 captures per run
(`cap_000.bin` ... `cap_002.bin`). The capture starts at the next vblank; the file (and the screenshots) are written after it ends
(the game stalls during the write). Log lines: `[capture] start`, `[capture] end file <path> <bytes> bytes`, `[capture] shot <path>`.

## Screenshots
For each captured frame the render thread reads the vitaGL back buffer (960x544, `glReadPixels`) right before the swap and writes
`cap_NNN_fK.tga` (uncompressed 24-bit TGA) next to the capture. Only during the capture (and for periodic shots). The render thread
lags the emulation by up to 2 presents, so shot K is the Kth frame presented after the capture started, not exactly the Kth recorded
vblank. `capreplay render cap.bin out.tga|out.ppm` writes the replayed GS display picture for comparison.

## File layout (little endian)
```
FileHeader { char magic[8] = "GT4CAP1\0"; u32 version = 1; u32 flags; }   flags: 1 truncated, 2 VU1 thread was on
Record     { u32 type; u32 length; u64 seq; payload[length]; pad to a multiple of 8 }
payload    = Prefix { u32 frame; u32 role; } + body      (length counts the prefix)
```
`seq` counts records from 0 in the order they were appended (one lock orders all threads). `frame` is the capture frame index (0 until the
first vblank mark). `role`: 0 emulation thread, 1 VU1 thread, 2 render thread.

| type | name | body |
|---|---|---|
| 1 | Meta | u32 state_version, u32 vu_thread, u32 frames, u32 capture index, u64 EE frame, u32 pal, u32 sizeof(Vu0Regs) |
| 2 | SnapVu1 | u8 code[16384] (micro memory), u8 mem[16384] (data memory), Vu0Regs (VF0-31, ACC, VI0-15, Q, P, I, R, MAC, STATUS, CLIP, CMSAR0, TPC; `ps2/cpu.hpp`), u32 TOP, u32 ITOP |
| 3 | SnapVif1 | 24 words: STAT ERR MARK CYCLE MODE NUM MASK CODE ITOPS BASE OFST TOPS ITOP TOP DBF STALLED, ROW[4], COL[4] (the unit that really runs, the VU1 thread's one when it is on) |
| 4 | SnapState | the runtime save-state sections `vif`, `vu`, `gs`, `gif` back to back (`ps2/state.hpp`, version in Meta): everything above plus all GS registers, privileged registers and the 4 MB GS local memory. `capreplay` loads this |
| 5 | SnapGsPriv | u64[19]: PMODE SMODE1 SMODE2 SRFSH SYNCH1 SYNCH2 SYNCV DISPFB1 DISPLAY1 DISPFB2 DISPLAY2 EXTBUF EXTDATA EXTWRITE BGCOLOR CSR IMR BUSDIR SIGLBLID |
| 0x10 | Frame | empty; a vblank (taken on the VU1 thread when there is one, so it is in order with the data) |
| 0x11 | Vif1Data | raw qwords handed to VIF1 (DMA channel 1), one record per transfer |
| 0x12 | Vif1Write | u32 reg, u32 value (VIF1 register write, e.g. FBRST) |
| 0x13 | Gif | u32 path (1 XGKICK, 2 VIF1 DIRECT, 3 PATH3 after the mask logic), u32 qwc, qwc*16 bytes: every packet on its way to the GS |
| 0x14 | GsPriv | u32 address, u32 pad, u64 value (privileged GS register write, from the EE thread: its place among VU1-thread records is only approximately in order) |
| 0x15 | VuStart | u32 pc, u32 mode (0 compiled/translated, 1 hand-written native, 2 interpreted), u32 TOP, u32 ITOP, u64 program key, u16 VI[16] |
| 0x16 | VuEnd | u32 pc, u32 TPC after |
| 0x17 | Truncated | empty; the buffer filled up here |
| 0x18 | End | empty |

Records between a VuStart and its VuEnd with type Gif/path 1 are that program's XGKICK output.

## capreplay
Build: `native/tools/capreplay/build.sh` (needs `ninja` done in `engine/build/i386-gt4`; links the real runtime, so the VIF, VU1
translated programs, hand-written natives, GIF and GS code are the ones the game uses).
- `capreplay info cap.bin` record summary, per frame counts, VU1 programs (calls, modes, bytes in/out), GIF tag/PRIM counts.
- `capreplay replay cap.bin` loads SnapState, feeds Vif1Data/Vif1Write/GsPriv and PATH3 packets, regenerates PATH1/PATH2 and compares the PATH1 bytes of every VU1 call
  with the recording (first mismatch per program: byte offset and the qwords). Hand-written programs are off. Exit code 1 on a mismatch. The two program sequences are aligned first (VU thread backlog), calls that differ only by float rounding are counted separately; use `PS2_GS=none`.
- `capreplay native cap.bin` the same with the hand-written programs on.
- `capreplay dump cap.bin --program <hex pc> --out dir [--native]` per call: `_in.vumem` (VU1 data memory at the program start), `_in.regs`
  (Vu0Regs), `_out.gif` (replayed PATH1), `_recorded.gif` (device), `.txt`.
- `capreplay render cap.bin out.ppm|out.tga` replays all, then writes the GS display picture (CPU rasteriser, `PS2_GS=cpu`).
- `capreplay nativecheck cap.bin` native chunk conversion (render::decode_tag/plan_runs, ADC runs) against the GS vertex kick, per path-1 tag (needs the `--wrap` link in build.sh).
- `capreplay modelcheck cap.bin` the 27A8 CPU model (render-shadow / gpuxf) on every 27A8 call of a replay.
- `capreplay synth dir` writes a small synthetic capture through the real capture code (no game data); used to test the tool.
Limits: the replay is single threaded, so a capture taken with the VU1 thread is replayed as if it had none (VIF1 state is adopted from the VU1 thread's side). The render replay is the CPU rasteriser, not the GL path the Vita uses.
