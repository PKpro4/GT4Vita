#!/usr/bin/env bash
# survey.sh <dir under upstream src> [N]: how many decomp sources survive biasptr.py + compile (syntax only, ARM g++ gnu++11)
root=$(cd "$(dirname "$0")/../../.." && pwd); UP=$root/upstream/gt4-decomp-waimate; D=${1:-libstream}; S=${WORK:-/tmp/biasptr_survey}; mkdir -p $S
V=/usr/local/vitasdk-hardfp/bin/arm-vita-eabi-g++
INC="-I$root/native/arm-compile/biastest -I$root/native/arm-compile/shim -I$UP/include -I$UP/include/shim -I$UP/include/stl"
ok0=0; ok1=0; tot=0
for f in $(find $UP/src/$D -name '*.cpp' | head -${2:-400}); do
  tot=$((tot+1)); b=$(echo ${f#$UP/src/} | tr / _)
  $V -std=gnu++11 -fsyntax-only -w -fpermissive -fno-exceptions -fno-rtti -DGT4_HOST -I$(dirname $f) $INC -Dasm=__asm__ -include $root/native/arm-compile/shim/gt4_ps2_shim.h $f 2>/dev/null && ok0=$((ok0+1)) || continue
  python3 $root/native/tools/biasptr.py $f -o $S/$b 2>/dev/null
  $V -std=gnu++11 -fsyntax-only -w -fpermissive -fno-exceptions -fno-rtti -DGT4_HOST -I$(dirname $f) $INC -Dasm=__asm__ -include $root/native/arm-compile/shim/gt4_ps2_shim.h $S/$b 2>$S/$b.err && ok1=$((ok1+1))
done
echo "$D: $tot files, $ok0 compile unconverted (gnu++11), $ok1 of those also compile after biasptr"
