# GT4 Linux32 port test: report

Dir: /tmp/claude-1000/-home-paul/a3579e3b-bc54-4cef-9391-b61602d1136a/scratchpad/agent_linux32/ (commands in README.md)

**Result: it reproduces the Windows port's state. It compiles, links, boots and runs into static init, then crashes at the same documented blocker (argument pass-through).**

- Toolchain: `gcc -m32` and 32-bit static glibc/libstdc++ work. No clang, qemu or sudo needed.
- Inputs: the PS2-build files were regenerated without the PS2 toolchain (tools/gen_inputs.py): asm_funcs.json (289 asm funcs, 162 kernel-call stubs, syscall numbers read from core.elf, same 162 as the README), ps2_functions.csv (5,896 starts from symbol_addrs and asm list; the original csv is probably larger), ps2_link.ld (12,167 PROVIDE names from tools/symbols.py).
- Compile: 29,501 of 30,497 sources compile (996 fail; list in failed_run1.json). Main causes: 259 old STL `typename` errors, 227 inline-asm constraint errors, 197 128-bit (TI) types, about 250 MIPS-only asm instructions (li, ei, sync, plzcw, mfc0...), 16 `__builtin_stdarg_start`, 3 timeouts under machine load.
- Runtime ported: kernel.c to pthreads (one big lock, condvar semaphores, 60 Hz vblank thread), main.c to mmap at 0x00100000 (MAP_FIXED_NOREPLACE works, so low addresses are reservable here), SIGSEGV handler with the game call chain, missing.s in AT&T syntax without underscore. The PE linker script is not needed; resolve.ld is passed as an implicit script.
- New Linux-only problem found and fixed: 82 game objects define libc names (malloc, read, write, _IO_*, __muldi3...). In a static link they overrode glibc, so glibc's own start-up called the game malloc before PS2 RAM existed (crash before main). tools/collide.py renames those definitions to ps2h_<name>; resolve.py maps them back by address.
- Link: OK, 29,220 PS2 functions with host code (README says 25,556 on Windows; counting differs), 1,330 logging stubs, 348 logging thunks. Binary 12.7 MB.

Log (run_log.txt):
```
PS2 RAM 00100000: mapped
loaded 00100000-00617a14 ... loaded 00617a80-006d5dfc
wrote 348 logging thunks / wrote 29220 jmp thunks
main reached (setup ok) / running static constructors
[stub] 005763b8 func_005763B8
[crash] signal 11 at eip 082088f6 (in PS2 function 00574d78), fault address 0x85d8fbe
  frame 0: in 00572048, 1: 005720f0, 2: 00575c78, 3: 0048efb0, 4: 0048ef90 (static ctor)
```
This is exactly the README's blocker: func_00572048(void) calls func_00574D78() without the pointer it was given.

**Blocks:** the missing-argument bug (sources declare fewer parameters than the MIPS code takes). Not Linux-specific.

**Next steps:**
1. Write the arity tool (derive each function's real arguments from core.elf, rewrite the C) or force the pass-through another way. This is the main work and can be tested in minutes here (rebuild only changed objects, relink about 1 min; resolve is the slow part, about 6 min, and could be cached).
2. Fix the ~1,000 failed sources (STL typename, TI types, MIPS asm) as ARM will hit them too.
3. For the Vita: low addresses can't be reserved, so use a base-offset scheme (relocate pointers or a 32 MB arena plus address translation); this Linux build proves everything else.
