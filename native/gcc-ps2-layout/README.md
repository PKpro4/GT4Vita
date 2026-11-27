# PS2 class layout for GCC (native build, track B)

GT4 was built with ee-gcc 2.96, which puts a class's vtable pointer after its data members.
Modern compilers (Itanium C++ ABI) put it first, so objects built by host-compiled code and
read by the decomp's hand-written offset code disagree (docs/PORT_NOTES.md, "Native build
blocker"). `0001-ps2-vptr-layout.patch` changes GCC's C++ front end (gcc/cp/class.cc) so that,
with `GCC_PS2_VPTR=1` in the environment, classes outside system headers use the ee-gcc layout.

- `build.sh` builds the Vita cross cc1plus (GCC 15.2.0, the vitasdk's own version and patches).
- Use: `GCC_PS2_VPTR=1 arm-vita-eabi-g++ -B<workdir>/build/gcc/ ...`.
- Still different from ee-gcc (the compiler warns "PS2 layout: ..."): a polymorphic base that is
  not the first base (ee-gcc shares its vptr, this gives the class its own), and virtual bases.
- libsupc++'s dynamic_cast/typeid read the vptr at offset 0: game classes using them
  (5 sources) need care.

GCC is GPL-3.0-or-later with the GCC Runtime Library Exception; this directory holds only a
patch to it and a build script.

## Patch 0002: virtual calls through the game's own (PS2) vtables

`GCC_PS2_VTABLE=1` (together with `GCC_PS2_VPTR=1`) makes a virtual call on a game class do
what ee-gcc 2.96 does, so code compiled with real `virtual` and the decomp's hand-written
VEntry code share the same objects and the same tables:

- entry of virtual K = vptr + 8 * (K + 1), `{ short delta; short index; fn }`; the call passes
  `this + delta` and calls `fn` (call.cc build_over_call, class.cc ps2_vfn_ref);
- a virtual destructor has one slot, called as `(this, flags)`: 3 for `delete p`, 2 to destroy
  only (GCC's two destructor slots fold into one, class.cc ps2_vtable_slot);
- GCC never emits a vtable for such a class, it only references `_ZTV<class>` (decl2.cc
  maybe_emit_vtables). The link defines `_ZTV<class>` = the PS2 table - 8, because constructors
  store `_ZTV + 8`; the vptr is then the PS2 table's address, as in the game.

Still to do in the build tools: each destructor of a game class needs its PS2 entry point
`func_ADDR(this, flags)` (destroy, then `operator delete` if `flags & 1`), generated next to the
destructor's source. Not covered: pointers to virtual member functions, `dynamic_cast`/`typeid`
on game classes (the old runtime's 14 RTTI sources), virtual bases (istream/ostream).

Test (no Vita, no game): `tests/run.sh` builds `hand.c` (PS2 tables and VEntry dispatch, as the
decomp writes them) and `host.cpp` (real virtuals) and runs them as an ARM program under
qemu-arm user mode; it checks host objects through the PS2 tables, PS2-made objects through
host virtual calls, the vptr offset, the delta, and `delete` reaching the PS2 slot with flags 3.
qemu-arm without root: `apt-get download qemu-user` and `dpkg-deb -x` (static binary).

## Which PS2 table each `_ZTV` is (native/tools/vtable_links.py)

Compiled in this mode (native/arm-compile/build_vita2.py, 1,489 of the 1,495 waimate sources
with `virtual`), 142 objects reference 157 `_ZTV` symbols, all from GCC-made constructors and
destructors. The decomp's local classes reuse names (`Base` is 0x00687070 in one file and
0x006792C0 in another; `B0` likewise), so each object gets its own answer. vtable_links.py reads
it from the original executable the way the decomp's PS2 build does: the stores of
`lui/addiu/sw` constants in the retail function each source matches.

Result (2026-11-27): 131 confirmed by name and scan (`D_XXXXXXXX` classes are named after their
table; `<class>__vtable` symbols), 6 found by the scan alone, 4 by the name alone (bases whose
own store is overwritten), 1 dead store (any table works), 15 unresolved: all the old iostream
classes, which have virtual bases (not supported here; libstream needs its own handling).
The link then renames each object's `_ZTV<class>` to a per-object name and defines it as the
game-memory base + (PS2 table - 8).
