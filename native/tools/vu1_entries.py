#!/usr/bin/env python3
"""Classifies the GT4 VU1 entry points (MSCAL operand = address / 8) of engine/games/gt4/vu1/*.bin.

For each entry it follows the first instructions (up to the first branch that is not 'BAL L0000')
and reports: whether the matrix/constant block at TOP+0xC1 is (re)loaded (BAL L0000), whether the
state packet at TOP+0xD9 is XGKICKed first (vi14 = TOP+0xD9), and the main loop it jumps to.
It also prints the entry chooser of func_004ABB00 (0x4ABB00) as a table.
Used by docs/NATIVE_RENDERER_DESIGN.md. Needs vu1dis.py next to it.  usage: vu1_entries.py [vu1 dir]
"""
import glob, os, re, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vu1dis

MAIN = {0x1EC8: 'draw: plain', 0x2058: 'draw: cull A', 0x2070: 'draw: cull B',
        0x2300: 'draw: clip', 0x27A8: 'draw: clip + cull A', 0x2AD8: 'draw: clip + cull B',
        0x0048: 'dispatch via ITOP (lit / converted data, then returns to vi15)'}

def classify(img, entry):
    pc = entry; bal = False; state = None; target = None; ret = None
    for _ in range(12):
        lo, hi = struct.unpack_from('<II', img, pc)
        t = set(); txt = vu1dis.lower(lo, pc, t)
        if txt.startswith('BAL vi15, L0000'): bal = True
        elif txt.startswith('IADDIU vi14,vi2,0xD8') or txt.startswith('IADDIU vi14,vi2,0xD9'): state = True
        elif txt.startswith('IOR vi14,vi0,vi0'): state = False
        elif txt.startswith('IADDIU vi15,vi0,'): ret = int(txt.split('0x')[1], 16) * 8
        elif txt.startswith('B L'):
            target = int(txt.split('L')[1], 16)
            # the instruction after a branch (delay slot) still runs: it holds the vi14 choice
            lo2, _ = struct.unpack_from('<II', img, pc + 8)
            t2 = vu1dis.lower(lo2, pc + 8, set())
            if t2.startswith('IADDIU vi14,vi2,0xD'): state = True
            elif t2.startswith('IOR vi14,vi0,vi0'): state = False
            elif t2.startswith('IADDIU vi15,vi0,'): ret = int(t2.split('0x')[1], 16) * 8
            break
        pc += 8
    return bal, state, target, ret

def chooser(wide, enabled, mode, alt):  # func_004ABB00
    v = 0x385 if wide else 0x367
    if enabled:
        if mode == 1: v += 0x14 if alt == 0 else 0xA
        elif mode == 2: v += 0xA if alt == 0 else 0x14
        elif mode == 3: v = 0
    return v

if __name__ == '__main__':
    d = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../engine/games/gt4/vu1')
    files = sorted(glob.glob(os.path.join(d, '*.bin')))
    img = open(files[0], 'rb').read()
    print('entry  operand  const-load  state-kick  jumps to')
    for f in files:
        m = re.search(r'_([0-9A-F]{4})\.bin$', f); e = int(m.group(1), 16)
        bal, st, tg, ret = classify(img, e)
        what = ('L%04X %s' % (tg, MAIN.get(tg, ''))) if tg is not None else '(no branch within 12 insns: direct code)'
        if ret: what += ' ; returns to %04X (%s)' % (ret, MAIN.get(ret, ''))
        print('%04X   0x%03X    %-5s       %-5s      %s' % (e, e // 8, bal, st, what))
    print('\nfunc_004ABB00 chooser (wide = pglEnable(0x11), enabled = pglEnable(0xF), mode = cull face, alt = front face):')
    for wide in (0, 1):
        for en, mode, alt in ((0, 0, 0), (1, 1, 0), (1, 1, 1), (1, 2, 0), (1, 2, 1), (1, 3, 0)):
            v = chooser(wide, en, mode, alt)
            print('  wide %d enabled %d mode %d alt %d -> operand 0x%03X (entry %04X)' % (wide, en, mode, alt, v, v * 8))
