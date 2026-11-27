#!/usr/bin/env python3
"""Link-time vtable addresses for track B (GCC_PS2_VTABLE=1, native/gcc-ps2-layout patch 0002).

With that mode a game class's constructor stores `_ZTV<class> + 8` as the vptr and GCC never
emits the table, so the link has to define `_ZTV<class>` = (the game's own PS2 table) - 8.
The decomp's local classes reuse names (Base, B0, ...) for different classes in different files,
so the answer is per object. This reads, as the decomp's own PS2 build does, the vtable address
from the original constructor's %hi/%lo stores: for each object that references a _ZTV symbol,
the retail function the object's source matches (build/full/sources_*.txt) is scanned for
`lui r,%hi(X)` / `addiu r,r,%lo(X)` / `sw r,K(base)`.

Names that already say the address are checked against the scan: `D_XXXXXXXX` (named after the
vtable) and decomp symbols `<class>__vtable`. Printed per reference: object, symbol, address, how
it was found (name+scan, name only, scan only, dead store) and the stored candidates when unclear.
UNRESOLVED left: the old iostream classes (virtual bases, which patch 0001 does not lay out).

usage: vtable_links.py OBJDIR DECOMP_ROOT SOURCES_DIR CORE.ELF SYMBOL_ADDRS [OUT.tsv]
  OBJDIR       objects from native/arm-compile/build_vita2.py (GCC_PS2_VTABLE=1)
  DECOMP_ROOT  the tree those objects were compiled from (upstream/gt4-decomp-waimate)
  SOURCES_DIR  upstream/gt4-decomp/build/full (source -> function address lists)
  CORE.ELF     the owner's own executable, read in place (never copied)"""
import collections, glob, os, re, struct, subprocess, sys

NM = '/usr/local/vitasdk-hardfp/bin/arm-vita-eabi-nm'

def load_elf(path):
    data = open(path, 'rb').read()
    phoff, = struct.unpack_from('<I', data, 0x1C)
    phentsize, phnum = struct.unpack_from('<HH', data, 0x2A)
    segs = []
    for i in range(phnum):
        t, off, vaddr, _, filesz, _, flags, _ = struct.unpack_from('<8I', data, phoff + i * phentsize)
        if t == 1: segs.append((vaddr, data[off:off + filesz], flags))
    return segs

def word(segs, a):
    for base, img, _ in segs:
        if base <= a < base + len(img) - 3: return struct.unpack_from('<I', img, a - base)[0]
    return None

def stores(segs, start, limit=4000):
    """(value, offset) of each lui/addiu-built constant stored with sw, in code order, until jr ra."""
    val, out, a, end, clobber = {}, [], start, None, False
    for _ in range(limit):
        w = word(segs, a)
        if w is None: break
        if clobber:  # the instruction after a call (its delay slot) ran first; the call happens now
            clobber = False
            pending = True
        else:
            pending = False
        op, rs, rt, imm = w >> 26, (w >> 21) & 31, (w >> 16) & 31, w & 0xFFFF
        simm = imm - 0x10000 if imm & 0x8000 else imm
        if op == 0x0F: val[rt] = (imm << 16) & 0xFFFFFFFF
        elif op == 0x09:
            if rs in val: val[rt] = (val[rs] + simm) & 0xFFFFFFFF
            else: val.pop(rt, None)
        elif op == 0x0D and rs in val: val[rt] = val[rs] | imm  # ori
        elif op == 0x2B:
            if rt in val: out.append((val[rt], simm))
        elif op == 0 and (w & 63) == 8 and rs == 31: end = a + 4  # jr ra: stop after the delay slot
        elif op in (0x03,) or (op == 0 and (w & 63) == 9):        # calls clobber the temporaries,
            clobber = True                                         # after the delay slot
        elif op == 0 and (w & 63) in (0x21, 0x25, 0x2D) and ((w >> 11) & 31) != 0:  # addu/or/daddu rd
            rd = (w >> 11) & 31
            if rt == 0 and rs in val: val[rd] = val[rs]
            elif rs == 0 and rt in val: val[rd] = val[rt]
            else: val.pop(rd, None)
        elif op in (0x23, 0x20, 0x24, 0x21, 0x25, 0x37, 0x0A, 0x0B, 0x0C, 0x0E, 0x08):
            val.pop(rt, None)
        elif op == 0 and ((w >> 11) & 31): val.pop((w >> 11) & 31, None)
        if pending:
            for r in list(val):
                if r not in (16, 17, 18, 19, 20, 21, 22, 23, 30): del val[r]
        if end is not None and a >= end: break
        a += 4
    return out

def main():
    objdir, root, srcdir, elf, symfile = sys.argv[1:6]
    out_path = sys.argv[6] if len(sys.argv) > 6 else None
    segs = load_elf(elf)
    data_lo = min(b for b, _, f in segs if not f & 1) if any(not f & 1 for _, _, f in segs) else 0
    sym = {}
    for l in open(symfile):
        m = re.match(r'\s*(\S+?)\s*=\s*0x([0-9A-Fa-f]+)', l)
        if m: sym[m.group(1)] = int(m.group(2), 16)
    addr_of = {}
    for f in glob.glob(os.path.join(srcdir, 'sources_*.txt')):
        for l in open(f):
            p = l.split()
            if len(p) >= 2 and re.fullmatch(r'func_[0-9A-Fa-f]{8}', p[1]): addr_of['src/' + p[0]] = int(p[1][5:], 16)
    rows, stats = [], collections.Counter()
    for o in sorted(os.listdir(objdir)):
        if not o.endswith('.o'): continue
        und = [l.split()[1] for l in subprocess.run([NM, os.path.join(objdir, o)], capture_output=True, text=True).stdout.splitlines()
               if l.split()[:1] == ['U'] and l.split()[1].startswith('_ZTV')]
        und = [z for z in und if not z.startswith(('_ZTVN10__cxxabiv', '_ZTVSt'))]
        if not und: continue
        stem = o[:-2]
        rel = next((r for r in addr_of if r.replace('/', '__').rsplit('.', 1)[0] == stem), None)
        fa = addr_of.get(rel)
        cand = [v for v, _ in stores(segs, fa)] if fa else []
        cand = [v for v in dict.fromkeys(cand) if v >= data_lo]
        here = []
        for z in und:
            m = re.match(r'_ZTV(\d+)(\w+)', z)
            cls = m.group(2)[:int(m.group(1))] if m else z
            named = None
            if re.fullmatch(r'D_[0-9A-F]{8}', cls): named = int(cls[2:], 16)
            elif cls + '__vtable' in sym: named = sym[cls + '__vtable']
            elif cls.endswith('__vtable') and cls in sym: named = sym[cls]
            if named is not None and named in cand: how, a = 'name+scan', named
            elif named is not None: how, a = 'name only', named
            elif len(cand) == 1: how, a = 'scan only', cand[0]
            else: how, a = 'UNRESOLVED', None
            here.append([o, z, a, how, fa, cand])
        # A base whose vptr store the derived class overwrites at once has no store in the original
        # (func_005FFC10's Root): when every stored table is another reference's here, any of them works.
        claimed = {r[2] for r in here if r[2] is not None}
        for r in here:
            if r[3] == 'UNRESOLVED' and r[5] and all(c in claimed for c in r[5]):
                r[2], r[3] = r[5][-1], 'dead store'
        for r in here:
            stats[r[3]] += 1
            rows.append(tuple(r))
    for o, z, a, how, fa, cand in rows:
        extra = '' if how == 'name+scan' else '  (function %s, stores %s)' % (
            '0x%08X' % fa if fa else '?', ' '.join('%08X' % c for c in cand) or 'none')
        print('%s %s %s %s%s' % (o, z, '0x%08X' % a if a is not None else '-', how, extra))
    print('#', dict(stats), file=sys.stderr)
    if out_path:
        with open(out_path, 'w') as f:
            for o, z, a, how, _, _ in rows:
                if a is not None: f.write('%s\t%s\t0x%08X\t%s\n' % (o, z, a - 8, how))

if __name__ == '__main__':
    main()
