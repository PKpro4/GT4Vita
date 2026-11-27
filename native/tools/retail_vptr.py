#!/usr/bin/env python3
"""Per class, the offset at which GT4's retail constructors store the vtable pointer.

Scans the code of CORE.GT4 (the owner's own file, read in place) for `lui r, %hi(vt)` +
`addiu r, r, %lo(vt)` + `sw r, K(base)` with vt one of the decomp's `<Class>__vtable` symbols,
and prints `Class K count` (the most common K). Compare with GCC_PS2_VPTR_REPORT=1 output.
usage: retail_vptr.py core.elf symbol_addrs.txt > retail_vptr.txt
"""
import re, struct, sys
from collections import Counter, defaultdict

elf, syms = sys.argv[1], sys.argv[2]
data = open(elf, 'rb').read()
vt = {}
for line in open(syms):
    m = re.match(r'\s*(\w+)__vtable\s*=\s*0x([0-9A-Fa-f]+)', line)
    if m: vt[int(m.group(2), 16)] = m.group(1)
# program headers: executable segments
e_phoff, = struct.unpack_from('<I', data, 0x1C)
e_phentsize, e_phnum = struct.unpack_from('<HH', data, 0x2A)
found = defaultdict(Counter)
for i in range(e_phnum):
    p_type, p_off, p_vaddr, _, p_filesz, _, p_flags, _ = struct.unpack_from('<8I', data, e_phoff + i * e_phentsize)
    if p_type != 1 or not (p_flags & 1): continue
    val, clear_next = {}, False
    for k in range(0, p_filesz - 3, 4):
        w, = struct.unpack_from('<I', data, p_off + k)
        if clear_next:  # this is the delay slot of a jump/call: it runs before the jump
            clear_next = False
            after = True
        else:
            after = False
        op, rs, rt, imm = w >> 26, (w >> 21) & 31, (w >> 16) & 31, w & 0xFFFF
        simm = imm - 0x10000 if imm & 0x8000 else imm
        if op == 0x0F:  # lui
            val[rt] = (imm << 16) & 0xFFFFFFFF
        elif op == 0x09:  # addiu
            if rs in val: val[rt] = (val[rs] + simm) & 0xFFFFFFFF
            else: val.pop(rt, None)
        elif op == 0x2B:  # sw
            v = val.get(rt)
            if v in vt: found[vt[v]][simm] += 1
        elif op in (0x02, 0x03) or (op == 0 and (w & 63) in (8, 9)):  # j, jal, jr, jalr: forget all
            clear_next = True                                          # after the delay slot
            continue
        elif op == 0 or op in (0x08, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x20, 0x21, 0x23, 0x24, 0x25, 0x27, 0x37, 0x19, 0x18):
            # register writes we do not follow: forget the destination
            dst = ((w >> 11) & 31) if op == 0 else rt
            val.pop(dst, None)
        if after:
            val.clear()
for cls in sorted(found):
    k, n = found[cls].most_common(1)[0]
    print(cls, k, n, ' '.join(f'{o}:{c}' for o, c in found[cls].items() if o != k))
