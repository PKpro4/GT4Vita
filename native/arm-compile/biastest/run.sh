#!/usr/bin/env bash
# Equivalence test of biasptr.py output: ORIGINAL decomp (x86 -m32, guest addr == host addr) vs CONVERTED (ARM, qemu-arm,
# guest RAM at a different host address).  Synthetic buffers only.   WORK=dir  QEMU=path  MODE=extern|const|fixed
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); root=$(cd "$here/../../.." && pwd)
UP=$root/upstream/gt4-decomp-waimate/src; V=/usr/local/vitasdk-hardfp/bin/arm-vita-eabi
Q=${QEMU:-$HOME/tools/qemu/root/usr/bin/qemu-arm}; W=${WORK:-$(mktemp -d)}; MODE=${MODE:-extern}
mkdir -p "$W/conv" "$W/orig"
FILES="runtime/unit_005F08C0/func_005F1CA0 race/unit_004271E8/func_00449440 libstream/unit_005676B0/func_00576640 libstream/unit_005676B0/func_005758B0 libstream/unit_005676B0/func_00577AF0 libstream/unit_005676B0/func_00572A68 libstream/unit_005676B0/func_0056D698"
X86O=""; ARMO=""
for f in $FILES; do b=$(basename $f)
  python3 "$root/native/tools/biasptr.py" "$UP/$f.cpp" -o "$W/conv/$b.cpp" --report 2>>"$W/warn.txt"
  sed -E 's/(__asm__|asm) +volatile *\("ei"\)/;/' "$UP/$f.cpp" > "$W/orig/$b.cpp"
  gcc -m32 -O2 -w -fpermissive -fno-builtin -ffreestanding -fno-pic -fno-stack-protector -fno-exceptions -fno-rtti -I"$here" -c "$W/orig/$b.cpp" -o "$W/orig/$b.o"; X86O="$X86O $W/orig/$b.o"
  FL=""; case $MODE in const) FL=-DGT4_GUEST_BASE_CONST;; fixed) FL=-DGT4_GUEST_BASE_FIXED=0x40000000;; esac
  $V-g++ -std=gnu++11 -O2 -w -fpermissive -fno-builtin -ffreestanding -fno-exceptions -fno-rtti $FL -I"$here" -I"$root/native/arm-compile/shim" -c "$W/conv/$b.cpp" -o "$W/conv/$b.o"; ARMO="$ARMO $W/conv/$b.o"
done
gcc -m32 -O2 -w -fno-builtin -ffreestanding -fno-pic -fno-stack-protector -c "$here/start_x86.S" -o "$W/sx.o"
g++ -m32 -O2 -w -fno-builtin -ffreestanding -fno-pic -fno-stack-protector -fno-exceptions -fno-rtti -c "$here/driver.cpp" -o "$W/dx.o"
g++ -m32 -nostdlib -static -no-pie -Wl,--defsym=D_006CC598=0x203000 "$W/sx.o" "$W/dx.o" $X86O -o "$W/x86.elf"
$V-gcc -c "$here/start_arm.S" -o "$W/sa.o"
FL2=""; case $MODE in fixed) FL2=-DGT4_GUEST_BASE_FIXED=0x40000000;; esac
$V-g++ -O2 -w -fno-builtin -ffreestanding -fno-exceptions -fno-rtti $FL2 -c "$here/driver.cpp" -o "$W/da.o"
$V-ld -T "$root/native/gcc-ps2-layout/tests/link.ld" -static --defsym=D_006CC598=0x203000 "$W/sa.o" "$W/da.o" $ARMO "$($V-gcc -print-libgcc-file-name)" -o "$W/arm.elf" 2>&1 | grep -v RWX || true
set +e
"$W/x86.elf" > "$W/x86.out"; rx=$?
"$Q" "$W/arm.elf" > "$W/arm.out"; ra=$?
set -e
echo "exit x86=$rx arm=$ra; lines x86=$(wc -l <"$W/x86.out") arm=$(wc -l <"$W/arm.out")"
if cmp -s "$W/x86.out" "$W/arm.out" && [ $rx = 0 ] && [ $ra = 0 ]; then echo "EQUIVALENT ($MODE)"; else echo "MISMATCH"; diff "$W/x86.out" "$W/arm.out" | head -10; exit 1; fi
echo "work dir: $W"
