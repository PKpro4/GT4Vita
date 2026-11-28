# Biased guest pointers for decomp-compiled ARM natives (source-level, no compiler change)

Status 2026-11-28: approach (A) works on 7 real decomp functions (equivalence proven on synthetic guest RAM, 2800 checks,
qemu-arm); approach (B) (GCC patch 0003) was evaluated, not built (section 7). Nothing here touches engine/ or
upstream/, no game data was used.

## 1. The scheme in one paragraph

Guest address `a` lives at host `gt4_guest_base + a` (`g_ram + a`, as in natives.cpp `host()`). A pointer in converted code
is `GP<T>`: a 4-byte struct holding the guest address. `*p`, `p->m`, `p[i]` add the base; `p + n`, `p - q`, `<`, `==`,
`(u32)p`, and stored pointers all stay in guest units, so the bytes the native leaves in guest memory are exactly
what the PS2 code would leave (pointer fields are guest addresses). `sizeof(GP<T>) == 4`, trivially copyable, passed and
returned in r0-r3 like a `u32`; struct layouts are unchanged. Raw literals such as `(void **)0x6187A8` become correct
for free (`GP<GP<void>>(0x6187A8)`), which is the whole point of biasing instead of relocating.

Files (all new, under native/):
- `arm-compile/shim/gt4_guest.h`  GP<T>, `gt4_addr(lvalue)`, `GT4_GDATA(T, addr)`, gt4_memcpy/memmove/memset/memcmp/strlen/strcmp, `gt4_ei()`.
- `tools/biasptr.py`              the mechanical converter (token-based, ~400 lines, no clang).
- `arm-compile/biastest/`         `run.sh` (equivalence test), `driver.cpp`, `survey.sh`, test-only `types.h`, start files.

## 2. Base modes (measured, code size of the 7 functions, -O2, bytes of .text)

| mode | how | total vs plain ARM | notes |
|---|---|---|---|
| EXTERN (default) | `extern char *gt4_guest_base` | 948 vs 792 plain (+20%) | reloaded after every call and every `char` store (aliasing) |
| CONST `-DGT4_GUEST_BASE_CONST` | `extern char *const`, defined non-const in the runtime under the same asm name | 924 (+17%) | GCC may keep the base in a register for the whole function |
| FIXED `-DGT4_GUEST_BASE_FIXED=0x40000000` | `g_ram` mmap'ed at a fixed address (MAP_FIXED) | 888 (+12%) | constant is hoisted into one register; best code; needs a free 32 MB window on the Vita (kubridge/`sceKernelAllocMemBlock` address from the probe, STUDY_DECOMP 1.6 step 1) |

Each deref costs one extra `add` (ARM has no reg+reg+imm addressing) which is hoisted out of loops when the pointer is not
advanced; the table above is static size, not speed (no timing was done, qemu is not a timing tool).

## 3. How to convert a function

```
python3 native/tools/biasptr.py upstream/gt4-decomp-waimate/src/<dir>/func_XXXXXXXX.cpp -o out/func_XXXXXXXX.cpp [--funcs name1,name2] [--types T1,T2]
arm-vita-eabi-g++ -std=gnu++11 -O2 -fno-exceptions -fno-rtti -fpermissive -Inative/arm-compile/shim -Iupstream/gt4-decomp-waimate/include -c out/func_XXXXXXXX.cpp
```
(C++11 is needed: `explicit operator bool`, template default arguments. The decomp's own gnu++98 pipeline in build_vita2.py stays
as is; biased files are a separate set.) The converter writes `WARN` lines on stderr for each pattern it cannot make safe.

What it rewrites: pointer types (`T *`, `T **`, `const T *`, casts, returns, members, prototypes, `#define` bodies) to `GP<..>`;
`T *a, *b;` declarator lists; unary `&lvalue` to `gt4_addr(lvalue)` (host - base: valid for guest memory AND native-stack locals
on 32-bit hosts); `(u32)p`/`(s32)p` on known pointer variables to `(p).addr()`; `extern T D_xxxxxxxx[]` guest data
symbols to an asm-labelled symbol plus a GP-valued macro (the symbol's VALUE is the guest address, as set by the ld script /
`--defsym` of STUDY_DECOMP 1.5); libc calls to `gt4_*`; `asm volatile("ei")` to `gt4_ei()`; function-pointer members to `gt4_u32`.
What it does not do: it has no real type information, so any type name it does not know (from headers it cannot see) is left alone
(`--types`), and headers (`include/*.h`) are not rewritten; `T *` in a header still means a host pointer.

Test (equivalence, no game): `native/arm-compile/biastest/run.sh` converts 7 functions, builds the ORIGINALS for x86 -m32
(guest address == host address, RAM mmap'ed at 0x100000) and the CONVERTED ones for ARM (RAM mmap'ed elsewhere, base != 0),
runs 400 random synthetic guest-RAM images per function through both with identical stub callees, and compares return
values, a FNV digest of the whole 512 KB arena afterwards and a trace hash of every callee call (args). Result:
EQUIVALENT in all three base modes (`MODE=extern|const|fixed`). Sanity: flipping one comparison in the converted source
gives 350 differing lines; running with base 0 segfaults (so the bias is really used).

Functions tested (all pure guest-memory + calls):
| address | function | pointer features |
|---|---|---|
| 0x5F1CA0 | map<Str>::find | struct pointers, `&x->value`, `&local`, helpers taking `const Iter *`, callee 0x5C2A50 |
| 0x449440 | SPEC row decode | `u8 *` walk, `*buf++`, callee 0x449510 |
| 0x576640 | libstream unlock | linked list in guest memory, `asm("ei")`, 3 callees |
| 0x5758B0 | heap free-list insert | pointer `<` compare, list splice |
| 0x577AF0 | path upper-casing | guest data symbol `D_006CC598`, `end[-2]`, string callees |
| 0x572A68 | heap block walk | `*(Node **)cursor`, `(u32)n` (gives the guest address, correct), `(Node *)(arg0 + 0x4C)` |
| 0x56D698 | s16 interpolation | `short *` arrays, signed division (libgcc `__aeabi_idiv`) |
Not tested but converted OK (compiles): 0x576418 lock (see 5, `&node`), 0x575688 table insert (memmove).
Not workable as is: 0x327178 `MSymbolMap::getSymbolName` is the STL `map<Str,int,..,GameAlloc>` iterator + `Str` refcount
destructors (template code over host pointers/references in `include/stl`, which is not rewritten); 0x573898/0x573360 inflate:
converts, but see 5 (function-pointer vtable calls, local arrays, `long`).

## 4. Hooking a converted function into natives.cpp

(All as natives.cpp does it today; no engine file was edited. This is the recipe for the engine owner.)
1. Add the address to `engine/runtime/src/natives.txt` (eerecomp inserts `native_call(c, pc)` at that entry).
2. Link the converted object into the runtime for ARM builds only (PC builds, i386 or x86-64, can use the same objects only
   on 32-bit; on the x86-64 PC engine build keep using the translated code, or compile GP with a 64-bit `host()` base and 32-bit
   `a`, which works unchanged with `GT4_BASE = g_ram`, the converted file just must not be built with `-m32` assumptions
   such as `unsigned long` == pointer size).
3. Set the base once at startup: `gt4_guest_base = (char *)ps2::g_ram;` (or define it as the const/fixed variant).
4. A wrapper in `call_native(Cpu &c, std::uint32_t pc)`, one `case`:
```cpp
case 0x00449440u: {                                   // SPEC row decode
    const std::uint32_t a0 = c.r[4].w[0], a1 = c.r[5].w[0], a2 = c.r[6].w[0];   // a0-a3 = r[4..7]; floats f[12..]
    if (!host(a1, 1) || !host(a2, 0x100)) return run(kSpec, false);              // decline on anything unusual
    g_cur = &c;                                        // thread_local, for callbacks into translated code
    const std::uint32_t v = func_00449440(a0, a1, a2); // converted ARM function, args are guest addresses
    c.r[2].sd[0] = static_cast<std::int32_t>(static_cast<std::uint8_t>(v));     // v0 sign-extended per the guest ABI
    c.budget -= kSpecBudgetBase + kSpecBudgetPerRow * rows;                      // see below
    return run(kSpec, true);                           // native_call's caller then returns to c.r[31] (ra) itself
}
```
   - Argument passing: a0-a3 are `c.r[4..7].w[0]`, further args on the guest stack at `sp+16...`, float args `c.f[12..]`; the converted
     function takes `u32`/`GP<T>` in the same order (the arity pass `native/tools/arity.py` gives the true count). The return value is
     in `r0` (GP and u32 alike); write it to `c.r[2]` (`f[0]` for float).
   - Callees: every non-converted callee is declared in the converted file as `extern "C"` taking `GP<..>`/`int` args. Provide
     them in the runtime as thunks `extern "C" int func_005C2A50(u32 a, u32 b, int c, int d)` that run the translated function:
     build the register args in `*g_cur`, call `ps2::call(*g_cur, 0x5C2A50, depth)` (STUDY_DECOMP 7.1(3), ~50-100 guest
     instructions each) and return `g_cur->r[2]`. Leafy functions are the right targets for exactly this reason. A callee that is itself
     converted is a direct ARM call (the GP ABI is the u32 ABI).
   - Budget: `c.budget` must drop by what the guest would have counted (loop-per-iteration constants as in the existing natives,
     taken from the guest disassembly; a converted loop needs a counter, e.g. `rounds` returned through a global or `int *`).
     When `c.budget < 0` natives call `preempt(c)`; a converted function that loops long must either be bounded or be
     split at loop heads like inflate/symbol_walk.
   - Register/stack side effects: the translated function stores ra/s-registers into its frame at `sp - N` and leaves
     temporaries (t0-t9, hi/lo) in registers; the shadow compares those too.
5. Shadow checking: `PS2_NATIVE_SHADOW=n` compares registers, budget and all memory against the translated function. A converted
   function does not reproduce the dead frame stores and temporaries, so use the masked variant that `shadow_slice` already
   implements (`mask_slice`: zero r1-r15/r24/r25/hi/lo/sa, budget, and 2 KB below sp), then budget separately.
   The compared outputs are: v0, the memory the function writes, and the callee trace (callee call count and args, which
   `biastest/run.sh` already proves on synthetic inputs); decline (return false) for inputs outside RAM.

## 5. Decomp patterns that break (each one measured or found in the real sources)

| pattern | where seen | what happens | fix |
|---|---|---|---|
| literal PS2 addresses `(void **)0x6187A8`, `*(int *)0x1F800000` (scratchpad), `0x1000xxxx` hardware regs | 75 + 164 + 110 files (STUDY 1.5) | RAM addresses just work (biased); SPR/MMIO addresses fall outside RAM | route through a `gt4_guest.h` accessor that maps SPR/MMIO to the emulator (not written), or decline when the address is not in RAM |
| `long`/`unsigned long` is 64-bit in ee-gcc | `typedef unsigned long U64` in 0x573898/0x573360 (bit buffer `value`) | 32-bit on ARM: wrong results AND struct layout (`Stream` members shift) | rewrite as `u64`/`long long` before conversion (the converter warns once per file) |
| short enums (`-fshort-enums` is not the ARM default; build_vita2 passes `-fno-short-enums`) | enums in structs | size 4 either way when the flag is kept; PS2 ee-gcc enums are 4 bytes | keep `-fno-short-enums` |
| 128-bit types / MMI (`s128`, `u128`, `mode(TI)`) | `include/types.h` typedefs, MMI asm | no ARM `__int128`; `types.h` does not even compile | use `gt4_ps2_shim.h` emulation or a `struct {u64 lo, hi;}`; the test dir carries a types.h without TI |
| function pointers / vtable entries `void (*fn)(void *)`, `e->fn(...)` | inflate `CALL(N)` macro, any C-style vtable | stored value is a PS2 function address; calling it as ARM code crashes | converter makes the member `gt4_u32` and warns; calls need `ps2::dispatch`-like helper (native table else translated) |
| address of a native-stack local passed to translated code or stored into guest memory | 0x576418 lock: `&node` queued into `self->tail` | `gt4_addr(node)` is a valid biased pointer for native code but guest code (translated) range-checks 0..32 MB and will fault | allocate the object in guest memory (guest stack frame: run natives with a guest `sp` as STUDY 1.5 step 4) or decline the contended path |
| local arrays handed to callees (`int lengths[316]`) | inflate | native-stack array: same as above | `gt4_addr(lengths[0])` for native callees; guest-stack frame for translated ones |
| string literals as `const char *` args | `func_00567F48("...")` style | literal is a HOST pointer | make the literal a guest data object (D_ symbol) or copy; the converter warns |
| C++ references and `this` in struct methods | `Str::operator<(const Str &)` | host references inside converted code | convert methods with `this`-free helpers or leave unconverted (STL code is the main victim) |
| derived-to-base pointer conversions with a non-zero offset (MI) | classes with several bases | `GP<D> -> GP<B>` does not add the offset | write the cast by hand |
| `(int)ptr` / `(u32)ptr` where the converter cannot see that the operand is a pointer (function results, struct fields of unknown type) | any | compile error (no implicit conversion), never silent | add `.addr()` by hand |
| macros in headers (`include/*.h`, e.g. `buf`/`D_` accessors) | survey errors | still host pointers; expansion fails to compile | rewrite the header copy too, or inline the macro |
| integer-to-pointer casts of values that are NOT guest addresses (host handles, `-1`) | `(T *)-1` | becomes `GP<T>(0xFFFFFFFF)`, deref faults | same as the PS2 behaviour; check before deref |
| `memcpy` etc. on `GP` | any | libc prototypes in the file clash with `gt4_memcpy` | converter drops the file's libc prototypes and renames calls |

## 6. Survey (how far the mechanical conversion goes without human work)

`biastest/survey.sh libstream 500` (syntax-only compile, ARM g++ gnu++11, all 500 first files of src/libstream compile unconverted):
340 of 500 (68%) also compile after `biasptr.py` with zero manual edits (319 before the `&D_`/libc-prototype fixes). The 160 failures are
dominated by: calls through function-pointer members (about 18), header macros and `include/` types that still hold host pointers
(`(char *)&D_x`, `(int *)&buf` into `GP<void>` parameters), C++ references/STL, and string literals. That is a compile-time
count, NOT a correctness count: only the 7 functions of section 3 were proven equivalent. Reproduce:
`WORK=/tmp/x native/arm-compile/biastest/survey.sh libstream 500` (about 4 min).

## 7. Approach (B): GCC patch 0003 (GCC_PS2_BIASED=1)  -  not built, recommendation: defer

What it would be: a GIMPLE pass in our patched cc1plus (`native/gcc-ps2-layout`, patches 0001/0002 already do layout + vtable calls
inside the front end). Rules: every MEM_REF / TARGET_MEM_REF whose base is a pointer SSA name gets `ptr + K` (K = `gt4_guest_base`);
every ADDR_EXPR of a native object (locals, statics, string literals, `this` of native objects) yields `(uintptr)&x - K`;
function addresses and vtables stay as they are (0002 handles vtable calls); builtins (memcpy, strlen, __builtin_*) get un-biased
arguments; array decay, ARRAY_REF on locals stay host; pointer difference/compare untouched; casts pointer<->int untouched
(which is what makes `(u32)p` and `(void *)0x6187A8` right without a rewrite).
Why not now:
- (A) already gives exactly the same machine code per dereference (one add) and proves the semantics on real functions, with
  explicit, reviewable diffs (`diff orig converted`), compile errors instead of silent misbehaviour at every pattern in section 5,
  and zero risk to the 996 sources/arity/ABI pipeline. The patch would hide those same problems (string literals, `&local`, function
  pointers, `long`) behind silent wrong code instead of compile errors, and each of them needs the same human decision either way.
- The patch only pays when conversion is wholesale (thousands of functions, a full native build, Track B); for 10-100 hybrid natives
  the converter + a stub header is cheaper than owning a GCC fork (3 patches against GCC 15.2 already; every extra pass is another
  rebuild of cc1plus, ~1 h on this PC).
- Risk: stack/SSA corner cases (address-taken locals promoted by SRA/IPA-SRA after the pass, `__builtin_object_size`, bitfield and unaligned
  accesses via TARGET_MEM_REF with index, inlined libstdc++ containers, vectorised loops where K must be hoisted), plus the data
  symbols (25 k `D_` objects) need the ld-script scheme of STUDY 1.5 in any case.
Effort if it is wanted later: 3-5 weeks for a person who knows GIMPLE (pass skeleton + MEM_REF/ADDR_EXPR/builtins 1 week,
qemu-arm test set like `tests/run.sh` with struct walks/array index/memcpy/vtable/address-taken local 1 week, the 996-file shake-out and
fixing the corner cases 1-3 weeks). Trigger to start: more than ~100 converted functions, or GP-converted code needed
for STL-heavy files (getSymbolName) where source conversion does not reach.

## 8. Next 10 functions to convert (priority order; pure guest memory first, all with measured/estimated menu or race share from STUDY_DECOMP 2, 7.3)

1. 0x573898 + 0x573360 libstream inflate: biggest menu share (10-14%). Needs: `long` -> `u64` fix, fn-pointer `CALL(N)` helper (refill/flush through the dispatcher), `lengths[316]` on a guest stack frame; callee 0x572D98 (huft_build) converted next.
2. 0x572D98 inflate `huft_build` (callee of 1): pure memory, no calls other than the arena.
3. 0x5C2A50 `String::compare` (callee of 0x5F1CA0 and getSymbolName): small, pure memory, hot in script lookups.
4. 0x5F1CA0 `map::find`: converted and proven here; just needs the glue and callee thunk (0x5C2A50 or its converted form).
5. 0x449440 + 0x449510 SPEC row decode (1.1% menus and race): converted and proven here (0x449510 next).
6. 0x576640 / 0x576418 lock+unlock: unlock proven; lock needs the guest-stack node (or decline-on-contention); 1-3% of menus.
7. 0x5758B0 + 0x575870 allocator free-list insert/merge: proven (0x5758B0), the merge callee is trivial; path to the tagged allocator 0x329050/0x578CF0.
8. 0x575688 / 0x575620 table insert and bsearch lookup (pure memory; converter output compiles).
9. 0x3E5FD8 `RunwayData::checkHit` plus 0x3E5FA8 (dot): top race function; first float case, needs EE `min/max/rsqrt` shims (already in gt4_ps2_shim.h) and an exactness test on random floats.
10. 0x577AF0 path normaliser and 0x56D698 s16 interpolation: trivial, proven; useful as smoke tests of the glue before the real ones.
(0x327178 getSymbolName is NOT on the list: STL iterators/`Str` destructors need either hand conversion of include/stl or approach (B); the existing exact native for its loop head 0x3271D0 already covers its hot part.)
