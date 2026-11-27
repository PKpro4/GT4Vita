#!/usr/bin/env python3
"""Which words of GT4's .data are pointers, from the decomp's own link (track B, relocation).

Relinks the decomp's full build (~/.local/share/gt4/full, after tools/build.py) with
--emit-relocs, then classifies every aligned .data word:
  reloc    : the linker relocated it (a symbol in the C): the ARM link relocates it too
  raw-ptr  : no relocation, but its value points into the game image (text/data/bss): a pointer
             written as a number in the C, or bytes the decomp has not lifted yet; must be rewritten
  other    : neither
usage: pointer_map.py <out.json>   (PATH must hold mips-linux-gnu-*)"""
import json, os, re, struct, subprocess, sys
from collections import Counter
work = os.path.expanduser('~/.local/share/gt4/full')
ld = open(os.path.join(work, 'link.ld')).read()
entry = '0x100008'
subprocess.run(f'cd {work} && mips-linux-gnu-ld -EL -e {entry} -T link.ld -o relocs.elf --no-check-sections -q', shell=True, check=True)
def sh(c): return subprocess.run(c, shell=True, check=True, capture_output=True, text=True, cwd=work).stdout
secs = {}
for line in sh('mips-linux-gnu-objdump -h relocs.elf').splitlines():
    p = line.split()
    if len(p) >= 6 and p[0].isdigit(): secs[p[1]] = (int(p[3], 16), int(p[2], 16), int(p[5], 16))  # vma, size, file off
dvma, dsize, doff = secs['.data']
tvma, tsize, _ = secs['.text']
img = open(os.path.join(work, 'relocs.elf'), 'rb').read()
lo, hi = tvma, max(v + s for v, s, _ in secs.values() if v < 0x02000000)
reloc = set()
kinds = Counter()
for line in sh('mips-linux-gnu-objdump -r -j .data relocs.elf').splitlines():
    m = re.match(r'([0-9a-f]{8})\s+(R_MIPS_\w+)', line)
    if m:
        kinds[m.group(2)] += 1
        if m.group(2) == 'R_MIPS_32': reloc.add(dvma + int(m.group(1), 16))
raw = []
for o in range(0, dsize - 3, 4):
    a = dvma + o
    if a in reloc: continue
    v, = struct.unpack_from('<I', img, doff + o)
    if lo <= v < hi and v % 4 == 0: raw.append([a, v])
json.dump({'data': [dvma, dsize], 'reloc_words': sorted(reloc), 'raw_pointer_like': raw, 'reloc_kinds': kinds}, open(sys.argv[1], 'w'))
print(f'.data {dvma:#x}+{dsize:#x}: {dsize // 4} words; relocated (symbolic pointers) {len(reloc)}; '
      f'unrelocated words whose value lies in the image {len(raw)}; reloc kinds {dict(kinds)}')
