# native/: the native Vita build of the decompiled game (docs/PLAN.md, track B)

Our own tooling only. The decompilation itself stays in `upstream/` (MIT, credited in
THIRD_PARTY/docs). No game data lives here; the owner's own `core.elf` and disc are read at run time.

- `arm-compile/`: compiles every source of `upstream/gt4-decomp-waimate` (`src/`, `nonmatching/`)
  with the Vita's ARM compiler, working on copies and force-included shim headers (fixed STL
  `typename`s, the PS2's 128-bit type, portable stand-ins for single PS2 instructions such as
  min.s/max.s/sqrt.s). `python3 build_vita2.py <decomp root> <out dir>`; `ONLY=<list>` limits it.
  Status: see `arm-compile/REPORT.md` (954 of the 996 files that failed unchanged now compile; 42
  still fail: VU0/MMI asm, gcc 2.96 builtins, a few strictness cases).
  The stand-ins are not exact for NaN/Inf/denormals (the EE FPU has none): fine for building, to
  be checked where it matters.
