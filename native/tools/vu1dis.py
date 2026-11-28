#!/usr/bin/env python3
"""Small PS2 VU1 micro-memory disassembler (upper + lower pipeline), for docs/NATIVE_RENDERER_DESIGN.md.

usage: vu1dis.py IMAGE.bin [--from HEX] [--to HEX] [--entries]
  IMAGE.bin is a 16 KB VU1 micro memory image (engine/games/gt4/vu1/*.bin; all 72 are the same image,
  the suffix of the file name is the entry address (MSCAL operand * 8) that was recorded).
Prints one instruction pair per line: addr: upper | lower.  Branch targets get labels.
Opcode tables follow engine/runtime/src/vu_micro.cpp (lower) and engine/recomp/vurecomp.cpp (upper).
Not verified against a second disassembler; unknown opcodes print as '?'.
"""
import struct, sys, glob, os, re

BC = 'xyzw'
def dest(d):
    return ''.join(c for i, c in enumerate('xyzw') if d & (8 >> i)) or '-'

UP_LOW = {  # funct < 0x3C
    0x00: 'ADD', 0x04: 'SUB', 0x08: 'MADD', 0x0C: 'MSUB', 0x10: 'MAX', 0x14: 'MINI', 0x18: 'MUL',
}
UP_SIMPLE = {
    0x1C: 'MULq', 0x1D: 'MAXi', 0x1E: 'MULi', 0x1F: 'MINIi', 0x20: 'ADDq', 0x21: 'MADDq', 0x22: 'ADDi',
    0x23: 'MADDi', 0x24: 'SUBq', 0x25: 'MSUBq', 0x26: 'SUBi', 0x27: 'MSUBi', 0x28: 'ADD', 0x29: 'MADD',
    0x2A: 'MUL', 0x2B: 'MAX', 0x2C: 'SUB', 0x2D: 'MSUB', 0x2E: 'OPMSUB', 0x2F: 'MINI',
}
UP_SPEC = {
    0x00: 'ADDA', 0x04: 'SUBA', 0x08: 'MADDA', 0x0C: 'MSUBA', 0x18: 'MULA',
}
UP_SPEC2 = {
    0x10: 'ITOF0', 0x11: 'ITOF4', 0x12: 'ITOF12', 0x13: 'ITOF15', 0x14: 'FTOI0', 0x15: 'FTOI4', 0x16: 'FTOI12',
    0x17: 'FTOI15', 0x1C: 'MULAq', 0x1D: 'ABS', 0x1E: 'MULAi', 0x1F: 'CLIP', 0x20: 'ADDAq', 0x21: 'MADDAq',
    0x22: 'ADDAi', 0x23: 'MADDAi', 0x24: 'SUBAq', 0x25: 'MSUBAq', 0x26: 'SUBAi', 0x27: 'MSUBAi', 0x28: 'ADDA',
    0x29: 'MADDA', 0x2A: 'MULA', 0x2C: 'SUBA', 0x2D: 'MSUBA', 0x2E: 'OPMULA', 0x2F: 'NOP',
}

def upper(hi):
    d = (hi >> 21) & 15; ft = (hi >> 16) & 31; fs = (hi >> 11) & 31; fd = (hi >> 6) & 31; f = hi & 63
    vf = lambda n: 'vf%d' % n
    if f < 0x3C:
        if f < 0x1C:
            base = f & ~3
            if base in UP_LOW:
                return '%s.%s %s,%s,%s.%s' % (UP_LOW[base], dest(d), vf(fd), vf(fs), vf(ft), BC[f & 3])
        n = UP_SIMPLE.get(f)
        if n is None: return '?up%02X' % f
        if n in ('MULq', 'ADDq', 'MADDq', 'SUBq', 'MSUBq'): return '%s.%s %s,%s,Q' % (n[:-1], dest(d), vf(fd), vf(fs))
        if n.endswith('i') and n not in ('MINI',) : return '%s.%s %s,%s,I' % (n[:-1], dest(d), vf(fd), vf(fs))
        if n == 'OPMSUB': return 'OPMSUB.xyz %s,%s,%s' % (vf(fd), vf(fs), vf(ft))
        return '%s.%s %s,%s,%s' % (n, dest(d), vf(fd), vf(fs), vf(ft))
    idx = ((hi >> 6) & 31) * 4 + (f & 3)
    if idx < 0x10 or 0x18 <= idx <= 0x1B:
        base = idx & ~3
        n = {0: 'ADDA', 4: 'SUBA', 8: 'MADDA', 12: 'MSUBA', 0x18: 'MULA'}[base]
        return '%s.%s ACC,%s,%s.%s' % (n, dest(d), vf(fs), vf(ft), BC[idx & 3])
    n = UP_SPEC2.get(idx)
    if n is None: return '?upS%02X' % idx
    if n in ('ITOF0', 'ITOF4', 'ITOF12', 'ITOF15', 'FTOI0', 'FTOI4', 'FTOI12', 'FTOI15', 'ABS'):
        return '%s.%s %s,%s' % (n, dest(d), vf(ft), vf(fs))
    if n == 'CLIP': return 'CLIPw.xyz %s,%s.w' % (vf(fs), vf(ft))
    if n == 'NOP': return 'nop'
    if n.endswith('q'): return '%s.%s ACC,%s,Q' % (n[:-1], dest(d), vf(fs))
    if n.endswith('i') and n != 'MINI': return '%s.%s ACC,%s,I' % (n[:-1], dest(d), vf(fs))
    if n == 'OPMULA': return 'OPMULA.xyz ACC,%s,%s' % (vf(fs), vf(ft))
    return '%s.%s ACC,%s,%s' % (n, dest(d), vf(fs), vf(ft))

def s11(w): return ((w & 0x7FF) ^ 0x400) - 0x400
def lower(w, pc, targets):
    d = (w >> 21) & 15; it = (w >> 16) & 15; is_ = (w >> 11) & 15; id_ = (w >> 6) & 15
    ft = (w >> 16) & 31; fs = (w >> 11) & 31
    op = w >> 25
    imm11 = s11(w)
    tgt = pc + 8 + imm11 * 8
    if op == 0x40:
        f = w & 63
        if f < 0x3C:
            if f == 0x30: return 'IADD vi%d,vi%d,vi%d' % (id_, is_, it)
            if f == 0x31: return 'ISUB vi%d,vi%d,vi%d' % (id_, is_, it)
            if f == 0x32:
                v = (w >> 6) & 31; v = v - 32 if v & 16 else v
                return 'IADDI vi%d,vi%d,%d' % (it, is_, v)
            if f == 0x34: return 'IAND vi%d,vi%d,vi%d' % (id_, is_, it)
            if f == 0x35: return 'IOR vi%d,vi%d,vi%d' % (id_, is_, it)
            return '?lo40/%02X' % f
        idx = ((w >> 6) & 31) * 4 + (f & 3)
        fsf = (w >> 21) & 3; ftf = (w >> 23) & 3
        T = {0x30: 'MOVE', 0x31: 'MR32', 0x34: 'LQI', 0x35: 'SQI', 0x36: 'LQD', 0x37: 'SQD'}
        if idx in (0x30, 0x31): return '%s.%s vf%d,vf%d' % (T[idx], dest(d), ft, fs)
        if idx == 0x34: return 'LQI.%s vf%d,(vi%d++)' % (dest(d), ft, is_)
        if idx == 0x36: return 'LQD.%s vf%d,(--vi%d)' % (dest(d), ft, is_)
        if idx == 0x35: return 'SQI.%s vf%d,(vi%d++)' % (dest(d), fs, it)
        if idx == 0x37: return 'SQD.%s vf%d,(--vi%d)' % (dest(d), fs, it)
        if idx == 0x38: return 'DIV Q,vf%d.%s,vf%d.%s' % (fs, BC[fsf], ft, BC[ftf])
        if idx == 0x39: return 'SQRT Q,vf%d.%s' % (ft, BC[ftf])
        if idx == 0x3A: return 'RSQRT Q,vf%d.%s,vf%d.%s' % (fs, BC[fsf], ft, BC[ftf])
        if idx == 0x3B: return 'WAITQ'
        if idx == 0x3C: return 'MTIR vi%d,vf%d.%s' % (it, fs, BC[fsf])
        if idx == 0x3D: return 'MFIR.%s vf%d,vi%d' % (dest(d), ft, is_)
        if idx == 0x3E: return 'ILWR.%s vi%d,(vi%d)' % (dest(d), it, is_)
        if idx == 0x3F: return 'ISWR.%s vi%d,(vi%d)' % (dest(d), it, is_)
        if idx == 0x40: return 'RNEXT.%s vf%d,R' % (dest(d), ft)
        if idx == 0x41: return 'RGET.%s vf%d,R' % (dest(d), ft)
        if idx == 0x42: return 'RINIT R,vf%d.%s' % (fs, BC[fsf])
        if idx == 0x43: return 'RXOR R,vf%d.%s' % (fs, BC[fsf])
        if idx == 0x64: return 'MFP.%s vf%d,P' % (dest(d), ft)
        if idx == 0x68: return 'XTOP vi%d' % it
        if idx == 0x69: return 'XITOP vi%d' % it
        if idx == 0x6C: return 'XGKICK vi%d' % is_
        M = {0x70: 'ESADD', 0x71: 'ERSADD', 0x72: 'ELENG', 0x73: 'ERLENG', 0x74: 'EATANxy', 0x75: 'EATANxz', 0x76: 'ESUM',
             0x78: 'ESQRT', 0x79: 'ERSQRT', 0x7A: 'ERCPR', 0x7B: 'WAITP', 0x7C: 'ESIN', 0x7D: 'EATAN', 0x7E: 'EEXP'}
        if idx in M: return '%s P,vf%d%s' % (M[idx], fs, ('.' + BC[fsf]) if idx >= 0x78 else '')
        return '?lo40S%02X' % idx
    if op == 0x00: return 'LQ.%s vf%d,%d(vi%d)' % (dest(d), ft, imm11, is_)
    if op == 0x01: return 'SQ.%s vf%d,%d(vi%d)' % (dest(d), fs, imm11, it)
    if op == 0x04: return 'ILW.%s vi%d,%d(vi%d)' % (dest(d), it, imm11, is_)
    if op == 0x05: return 'ISW.%s vi%d,%d(vi%d)' % (dest(d), it, imm11, is_)
    if op == 0x08: return 'IADDIU vi%d,vi%d,0x%X' % (it, is_, ((w >> 10) & 0x7800) | (w & 0x7FF))
    if op == 0x09: return 'ISUBIU vi%d,vi%d,0x%X' % (it, is_, ((w >> 10) & 0x7800) | (w & 0x7FF))
    if op == 0x10: return 'FCEQ vi1,0x%06X' % (w & 0xFFFFFF)
    if op == 0x11: return 'FCSET 0x%06X' % (w & 0xFFFFFF)
    if op == 0x12: return 'FCAND vi1,0x%06X' % (w & 0xFFFFFF)
    if op == 0x13: return 'FCOR vi1,0x%06X' % (w & 0xFFFFFF)
    if op == 0x14: return 'FSEQ vi%d,0x%03X' % (it, ((w >> 10) & 0x800) | (w & 0x7FF))
    if op == 0x15: return 'FSSET 0x%03X' % (((w >> 10) & 0x800) | (w & 0x7FF))
    if op == 0x16: return 'FSAND vi%d,0x%03X' % (it, ((w >> 10) & 0x800) | (w & 0x7FF))
    if op == 0x17: return 'FSOR vi%d,0x%03X' % (it, ((w >> 10) & 0x800) | (w & 0x7FF))
    if op == 0x18: return 'FMEQ vi%d,vi%d' % (it, is_)
    if op == 0x1A: return 'FMAND vi%d,vi%d' % (it, is_)
    if op == 0x1B: return 'FMOR vi%d,vi%d' % (it, is_)
    if op == 0x1C: return 'FCGET vi%d' % it
    if op in (0x20, 0x21):
        targets.add(tgt & 0x3FFF); return '%s L%04X' % ('B' if op == 0x20 else 'BAL vi%d,' % it, tgt & 0x3FFF)
    if op == 0x24: return 'JR vi%d' % is_
    if op == 0x25: return 'JALR vi%d,vi%d' % (it, is_)
    N = {0x28: 'IBEQ', 0x29: 'IBNE', 0x2C: 'IBLTZ', 0x2D: 'IBGTZ', 0x2E: 'IBLEZ', 0x2F: 'IBGEZ'}
    if op in N:
        targets.add(tgt & 0x3FFF)
        if op in (0x28, 0x29): return '%s vi%d,vi%d,L%04X' % (N[op], it, is_, tgt & 0x3FFF)
        return '%s vi%d,L%04X' % (N[op], is_, tgt & 0x3FFF)
    return '?lo%02X' % op

def disasm(code, lo_a=0, hi_a=0x4000):
    targets = set(); lines = []
    for pc in range(lo_a, hi_a, 8):
        lo, hi = struct.unpack_from('<II', code, pc)
        flags = ''.join(c for c, b in (('E', 30), ('M', 29), ('D', 28), ('T', 27)) if hi >> b & 1)
        if hi >> 31 & 1:
            up = upper(hi)
            low = 'LOI %08X (%g)' % (lo, struct.unpack('<f', struct.pack('<I', lo))[0])
        else:
            up = upper(hi); low = lower(lo, pc, targets)
        lines.append((pc, '%-3s %-34s | %s' % (flags, up, low), lo, hi))
    return lines, targets

if __name__ == '__main__':
    a = sys.argv[1:]
    img = open(a[0], 'rb').read()
    lo_a = int(a[a.index('--from') + 1], 16) if '--from' in a else 0
    hi_a = int(a[a.index('--to') + 1], 16) if '--to' in a else 0x4000
    lines, targets = disasm(img, lo_a, hi_a)
    ents = set()
    for f in glob.glob(os.path.join(os.path.dirname(os.path.abspath(a[0])), '*.bin')):
        m = re.search(r'_([0-9A-F]{4})\.bin$', f)
        if m: ents.add(int(m.group(1), 16))
    for pc, txt, lo, hi in lines:
        if lo == 0 and hi == 0: continue
        tag = ('L%04X:' % pc if pc in targets else '') + ('ENTRY%04X:' % pc if pc in ents else '')
        if tag: print(tag)
        print('  %04X: %s' % (pc, txt))
