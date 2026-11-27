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
