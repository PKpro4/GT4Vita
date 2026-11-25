# GT4Vita ARM build, round 2

Result: 954 of the 996 failing sources now compile (up from 0). 42 still fail. A random sample of 400 previously-good sources still compiles (0 regressions). I did not rerun all 30,497 (about an hour); only the 996 plus that sample.

## What fixed what
- **STL "typename" / "erroneous template" (259 plus ~130 hidden behind it):** patched COPIES of include/stl headers go first on the include path: `typename` in stl_alloc, unconditional `using _Base::member` (modern two-phase lookup), `typename` on list return types, friend `operator==<>` dropped (map/set `_M_t` opened), and the OOM macro (cerr/endl) replaced by a trap. The message on out-of-memory is lost.
- **128-bit (197):** the sources carry their own `typedef ... mode(TI)` for s128/u128, which the host port/include/types.h already covers as a 16-byte struct. The rewriter drops those typedefs (or defines the struct if types.h is not included). In the preprocessed libgcc text, `mode(TI)` becomes `mode(DI)`. Real 128-bit arithmetic still fails (2 files).
- **Inline asm (230):** `rewrite.py` turns single-instruction asm into calls to `shim/gt4_ps2_shim.h`. spr.h and ee_kernel.h are replaced via `shim/override/`; scratchpad is a 16 KB buffer, $gp a variable.
- Misc: `__builtin_stdarg_start` macro, `memcpy(s32,s32,s32)` redeclarations (asm-label alias), `-fexceptions` retry (3 files).

## Asm instruction counts (failing set)
min.s 93, max.s 92, sqrt.s 90, sync* 70, ei 62, abs.s 31, rsqrt.s 25, plzcw 24, mfc0 11, mtc1 10, daddu/move $gp 11, pref 7, cvt.* 4, mfc1 2, break 2, di 1. Not portable (left failing): VU0 (vcallms, lqc2, qmfc2/qmtc2, cfc2/ctc2, vrinit, vnop), pcpyud/pcpyld/pcpyh, dsra32.

## Exactness (decomp is matching, so be careful)
- Exact for finite, normal values: min/max/abs, cvt.w.s (truncation), mtc1/mfc1, plzcw (low word only; checked 0, -1, 1, 0x40000000, 0x80000000).
- NOT exact: EE FPU has no NaN/Inf, flushes denormals, rounds toward zero. `sqrt.s` is sqrt(|x|) here, as on the EE. `rsqrt.s` by zero gives inf, the EE gives FLT_MAX. 
- Stubs: mfc0 Status returns 0; ei/di/pref/vnop are no-ops; sync is a full barrier; the scratchpad cast `(T*)0x70002000` written directly in sources will fault.

## Still failing (42), see failed2.json
21 VU0/MMI asm; 7 one-offs (dtoa Sign_bit/Exp_mask scope, 2 ARM-oddities); 6 old-gcc builtins (`__builtin_args_info`, `__builtin_eh_return` 3 args, `__exception_info`); 6 g++ strictness (looser throw() spec x2, type defined in cast, volatile u128 copy x2, va_list cast); 2 real TI arithmetic.

## Next
Write portable VU0 vector helpers (vf regs as float[4], vcallms needs microcode so skip), `throw()` fixer for the destructor cases, MIPS-varargs shim. For a link-ready build, define gt4_gp_reg and gt4_spr_mem (shim/gt4_ps2_shim.c).

## Reproduce
`cd /tmp/claude-1000/-home-paul/a3579e3b-bc54-4cef-9391-b61602d1136a/scratchpad/agent_arm && ONLY=failed_list.txt JOBS=12 python3 build_vita2.py /home/paul/GT4Vita/upstream/gt4-decomp-waimate OUT`
(drop `ONLY=` to build every source). Writes OUT/failed2.json, OUT/err/*.txt, rewritten copies in OUT/rewritten.
