#!/usr/bin/env bash
# Runs the PS2 vtable test as an ARM program under qemu-arm (user mode), no Vita needed:
# hand.c is the decomp's style (PS2 tables as data, VEntry dispatch by hand), host.cpp has real
# virtuals compiled with GCC_PS2_VPTR=1 GCC_PS2_VTABLE=1. Exit code 0 = all checks pass (else a
# bit per failed check, see host.cpp).
#   QEMU=path/to/qemu-arm  CC1PLUS_DIR=~/tools/gcc-vptr/build/gcc/  tests/run.sh
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
V=/usr/local/vitasdk-hardfp/bin  # the hardfp SDK, whatever the shell has set (as tools/build.sh)
B=${CC1PLUS_DIR:-$HOME/tools/gcc-vptr/build/gcc/}
Q=${QEMU:-$HOME/tools/qemu/root/usr/bin/qemu-arm}
out=$(mktemp -d)
"$V/arm-vita-eabi-gcc" -c "$here/start.S" -o "$out/start.o"
"$V/arm-vita-eabi-gcc" -O2 -ffreestanding -c "$here/hand.c" -o "$out/hand.o"
GCC_PS2_VPTR=1 GCC_PS2_VTABLE=1 "$V/arm-vita-eabi-g++" -B"$B" -O2 -ffreestanding -fno-exceptions -fno-rtti -c "$here/host.cpp" -o "$out/host.o"
# The host object only references _ZTV1B; point it at the PS2 table minus 8, as the real link will.
"$V/arm-vita-eabi-ld" -T "$here/link.ld" -static --defsym=_ZTV1B=D_vt_B-8 "$out/start.o" "$out/host.o" "$out/hand.o" -o "$out/vt.elf" 2>&1 | grep -v RWX || true
set +e
"$Q" "$out/vt.elf"; r=$?
echo "PS2 vtable test: $([ $r = 0 ] && echo pass || echo "FAIL (bits $r)")"
rm -rf "$out"
exit $r
