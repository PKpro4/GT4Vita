# GT4 Linux32 port test (derived from upstream port/)

Everything here is a copy/adaptation; nothing under ~/GT4Vita was changed, no game data copied
(core.elf is read in place via GT4_ELF).

Layout: `work/` = copy of upstream src, nonmatching, include, config, port (+ tools/symbols.py);
build output goes to `work/build/port/`. `tools/` = Linux scripts, `runtime/` = Linux runtime
(pthread kernel, mmap RAM, signal crash handler).

Commands (from this directory):
    export PORT_ROOT=$PWD/work
    python3 tools/gen_inputs.py          # asm_funcs.json, ps2_functions.csv, ps2_link.ld from config + core.elf (no PS2 toolchain)
    cd work && python3 ../tools/build_objects.py --jobs 8 --timeout 120   # ~35 min on a loaded machine; failures -> work/build/port/failed.json (copy: failed_run1.json)
    cd ..; python3 tools/build_runtime.py
    python3 tools/collide.py             # rename game-defined malloc/read/write/... (ps2h_ prefix) so glibc wins
    python3 tools/resolve.py             # ~6 min
    python3 tools/link.py                # -> work/build/port/gt4 (32-bit static ELF)
    mkdir -p run && cd run && GT4_ELF=~/GT4Vita/engine/games/gt4/core.elf ../work/build/port/gt4   # log: run_log.txt
Toolchain: plain `gcc -m32` with 32-bit glibc (static) works here; no multilib problems.
