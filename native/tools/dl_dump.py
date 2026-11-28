#!/usr/bin/env python3
"""Walks a PS2 VIF1 DMA chain in a guest RAM dump and prints what the game built (READ ONLY on the dump).

usage: dl_dump.py race.ram [race.spr] --chain 0xADDR [--max N] [--mem]
  race.ram = 32 MB guest RAM (PS2_DUMP_RAM of the Vita run), race.spr = 16 KB scratchpad.
  --chain  = address of the first DMA tag (VIF1 chain head; func_004A11F8 takes it from a Pair at
             scratchpad 0x70002000+0x20C -> {a = ch1 head, b = ch2 head}; with race.spr, `--chain spr` reads it).
  --mem    = also replay the UNPACKs into a 1024-qword VU1 memory (TOPS double buffer) and print, per MSCAL,
             the GIF tag at TOP+0xC0, the strip table, vertex count and the first vertices.
STATUS: written from the formats derived in docs/NATIVE_RENDERER_DESIGN.md; NOT run on real data (no dump
existed when it was written); only tested on a synthetic chain. Never copy the dump into the repo.
"""
import struct, sys, collections

def rd32(m, a): return struct.unpack_from('<I', m, a)[0]

class Dump:
    def __init__(self, ram, spr=None): self.ram, self.spr = ram, spr
    def u32(self, a):
        if a & 0x80000000 or (a & 0x70000000) == 0x70000000:   # scratchpad
            return struct.unpack_from('<I', self.spr, a & 0x3FFF)[0]
        return rd32(self.ram, a & 0x1FFFFFF)
    def bytes(self, a, n):
        if a & 0x80000000 or (a & 0x70000000) == 0x70000000: return self.spr[a & 0x3FFF:(a & 0x3FFF) + n]
        a &= 0x1FFFFFF; return self.ram[a:a + n]

VIF = {0x00: 'NOP', 0x01: 'STCYCL', 0x02: 'OFFSET', 0x03: 'BASE', 0x04: 'ITOP', 0x05: 'STMOD', 0x06: 'MSKPATH3',
       0x07: 'MARK', 0x10: 'FLUSHE', 0x11: 'FLUSH', 0x13: 'FLUSHA', 0x14: 'MSCAL', 0x15: 'MSCALF', 0x17: 'MSCNT',
       0x20: 'STMASK', 0x30: 'STROW', 0x31: 'STCOL', 0x4A: 'MPG', 0x50: 'DIRECT', 0x51: 'DIRECTHL'}
VN = ['S', 'V2', 'V3', 'V4']; VL = ['32', '16', '8', '5']

class Vu1:
    def __init__(s): s.mem = bytearray(16384); s.base = s.ofst = 0; s.dbf = 0; s.tops = 0; s.itops = 0; s.cl = s.wl = 1; s.mask = 0; s.mode = 0
    def top(s): return s.tops

def unpack(v, cmd, data, vu):
    vn, vl = (cmd >> 26) & 3, (cmd >> 24) & 3; num = (cmd >> 16) & 255 or 256; imm = cmd & 0xFFFF
    usn = imm >> 14 & 1; flg = imm >> 15 & 1; addr = (imm & 0x3FF) + (vu.tops if flg else 0); masked = cmd >> 28 & 1
    bits = [32, 16, 8, 16][vl]; comp = vn + 1
    pos = 0
    for i in range(num):
        vals = []
        for j in range(comp):
            if vl == 3: raise ValueError('V4-5 not handled')
            n = bits // 8; raw = int.from_bytes(data[pos:pos + n], 'little'); pos += n
            if bits < 32 and not usn and raw >> (bits - 1): raw -= 1 << bits
            vals.append(raw & 0xFFFFFFFF)
        while len(vals) < 4: vals.append(vals[0] if comp == 1 else (vals[len(vals) - 2] if comp == 2 else 0))
        row = min(i, 3); q = (addr * 16) & 0x3FFF
        for j in range(4):
            m = (vu.mask >> ((row * 4 + j) * 2)) & 3 if masked else 0
            if m == 0: struct.pack_into('<I', vu.mem, q + j * 4, vals[j])
            # m 1 (row) / 2 (col) / 3 (write protect): row/col registers are 0 in this replay
        addr += 1
    return pos

def words_after(cmd, vu_cycle=None):
    op = (cmd >> 24) & 0x7F; num = (cmd >> 16) & 255
    if op == 0x20: return 4
    if op in (0x30, 0x31): return 16
    if op == 0x4A: return (num or 256) * 8
    if op in (0x50, 0x51): return ((cmd & 0xFFFF) or 0x10000) * 16
    if op & 0x60 == 0x60:
        vn, vl = (cmd >> 26) & 3, (cmd >> 24) & 3; bits = 16 if (vn == 3 and vl == 3) else (vn + 1) * [32, 16, 8, 16][vl]
        return ((num or 256) * bits + 31) // 32 * 4      # assumes CL >= WL (no fill writing), as the game's packets use
    return 0

def gif_summary(d, off, end):
    out = []
    while off + 16 <= end:
        lo, hi = struct.unpack_from('<QQ', d, off)
        nloop, eop, pre, prim, flg, nreg = lo & 0x7FFF, lo >> 15 & 1, lo >> 46 & 1, lo >> 47 & 0x7FF, lo >> 58 & 3, lo >> 60 & 15 or 16
        regs = [(hi >> (4 * k)) & 15 for k in range(nreg)]
        qw = nloop * nreg if flg == 0 else (nloop * nreg + 1) // 2 if flg == 1 else nloop
        out.append('GIF nloop %d eop %d pre %d prim %03X flg %d regs %s (%d qw)' % (nloop, eop, pre, prim, flg, ''.join('%X' % r for r in regs), qw))
        off += 16 + qw * 16
        if eop: break
    return out

def main():
    a = sys.argv[1:]; ram = open(a[0], 'rb').read(); spr = None
    if len(a) > 1 and not a[1].startswith('--'): spr = open(a[1], 'rb').read()
    D = Dump(ram, spr)
    ch = a[a.index('--chain') + 1]
    if ch == 'spr':
        pair = D.u32(0x70002000 + 0x20C); ch = D.u32(pair)
        print('current Pair at 0x%08X: ch1 head 0x%08X, ch2 head 0x%08X' % (pair, ch, D.u32(pair + 4)))
    tadr = int(ch, 0) if isinstance(ch, str) else ch
    mx = int(a[a.index('--max') + 1]) if '--max' in a else 100000
    vu = Vu1(); hist = collections.Counter(); n = 0; unp = collections.Counter()
    while n < mx:
        n += 1
        lo, ad = D.u32(tadr), D.u32(tadr + 4); c, d = D.u32(tadr + 8), D.u32(tadr + 12)
        qwc, idn = lo & 0xFFFF, lo >> 28 & 7
        if idn in (3, 4): data = ad & 0x0FFFFFF0 | (ad & 0x80000000); nxt = tadr + 16       # REF
        elif idn == 1: data = tadr + 16; nxt = data + qwc * 16                              # CNT
        elif idn == 2: data = tadr + 16; nxt = ad                                           # NEXT
        elif idn == 0: data = ad; nxt = None                                                # REFE
        elif idn == 7: data = tadr + 16; nxt = None                                         # END
        else: print('tag id %d not handled at 0x%X' % (idn, tadr)); break
        print('0x%08X tag %s qwc %d addr 0x%08X vif [%08X %08X]' % (tadr, ['REFE', 'CNT', 'NEXT', 'REF', 'REFS', 'CALL', 'RET', 'END'][idn], qwc, ad, c, d))
        blob = bytes(c.to_bytes(4, 'little') + d.to_bytes(4, 'little')) if True else b''
        stream = D.bytes(data, qwc * 16)
        for code, extra in ((c, b''), (d, b'')):
            pass
        # VIF codes in the tag then the payload; the first two codes may take data from the payload (STMASK).
        pend = [c, d]; pos = 0
        def run(code, payload, pos):
            op = (code >> 24) & 0x7F; hist[VIF.get(op, '%02X' % op if op & 0x60 != 0x60 else 'UNPACK')] += 1
            nw = words_after(code)
            if op == 0x20: vu.mask = struct.unpack_from('<I', payload, pos)[0]; print('   STMASK %08X' % vu.mask)
            elif op == 0x01: vu.cl, vu.wl = code & 255, code >> 8 & 255; print('   STCYCL cl %d wl %d' % (vu.cl, vu.wl))
            elif op == 0x02: vu.ofst = code & 0x3FF; vu.dbf = 0; vu.tops = vu.base; print('   OFFSET %d' % vu.ofst)
            elif op == 0x03: vu.base = code & 0x3FF; print('   BASE %d' % vu.base)
            elif op == 0x04: vu.itops = code & 0x3FF; print('   ITOPS %d' % vu.itops)
            elif op in (0x14, 0x15):
                vu.dbf ^= 1; top = vu.tops; vu.tops = vu.base + (vu.ofst if vu.dbf else 0)
                print('   MSCAL entry 0x%04X (operand 0x%X) ITOP 0x%X TOP(buffer) %d' % ((code & 0xFFFF) * 8, code & 0xFFFF, vu.itops, top))
                if '--mem' in a:
                    g = top + 0xC0; tag = struct.unpack_from('<QQ', vu.mem, g * 16)
                    print('     GIF tag@TOP+0xC0: nloop %d eop %d prim %03X regs %X | strips (ST[0].w) %d' % (tag[0] & 0x7FFF, tag[0] >> 15 & 1, tag[0] >> 47 & 0x7FF, tag[1] & 0xFFF, struct.unpack_from('<I', vu.mem, (top + 0x40) * 16 + 12)[0]))
            elif op & 0x60 == 0x60:
                unp[(VN[(code >> 26) & 3], VL[(code >> 24) & 3], code & 0x3FF, (code >> 15) & 1)] += 1
                if '--mem' in a: unpack(None, code, payload[pos:pos + nw], vu)
            elif op == 0x50 or op == 0x51:
                for line in gif_summary(payload, pos, pos + nw): print('   DIRECT ' + line)
            return nw
        for code in pend:
            if code:
                try: pos += run(code, stream, pos)
                except Exception as e: print('   (stopped: %s)' % e); pos = len(stream)
        while pos + 4 <= len(stream):
            code = struct.unpack_from('<I', stream, pos)[0]; pos += 4
            if code: 
                try: pos += run(code, stream, pos)
                except Exception as e: print('   (stopped: %s)' % e); break
        if nxt is None: break
        tadr = nxt
    print('VIF command histogram:', dict(hist)); print('UNPACK (vn, vl, addr, flg) histogram:'); [print('  ', k, v) for k, v in unp.most_common(30)]

if __name__ == '__main__': main()
