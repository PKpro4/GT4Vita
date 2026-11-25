#!/usr/bin/env python3
"""True argument registers of every function in the retail GT4 executable (PS2 EE, MIPS).

Why: the matching decompilation declares some functions with fewer parameters than the code
really reads, because on the PS2 an argument still sitting in $a0 reaches the callee anyway
(func_00572048(void) calls func_00574D78() without the pointer it was given). Compiled for any
other CPU that argument is lost. This finds, per function, which argument registers are READ
before they are WRITTEN on some path (live-in), counting calls: a register still holding its
entry value at a call is read if the callee reads it (an interprocedural fixpoint).

EE ABI (ee-gcc 2.96, eabi): integer args in $4-$11, float args in $f12-$f19.
Over-approximation is the safe direction: an extra parameter costs nothing on ARM/x86, a missing
one loses a value. Indirect calls (jalr) count as reading $a0 only (the `this` pass-through);
jump tables (jr) are followed by seeding the code blocks no direct path reaches with the state at
the jr.

usage: arity.py <core.elf> <out.json>      (reads the owner's own executable; writes only
                                            addresses and register numbers, no game bytes)
"""
import collections, json, struct, sys

ARG_INT = sum(1 << r for r in range(4, 12))
ARG_FP = sum(1 << r for r in range(12, 20))
ALL = 0xFFFFFFFF
# caller-saved: v0,v1,a0-a3,t0-t7(8-15),t8,t9 ; fp f0-f19
CLOB_INT = sum(1 << r for r in list(range(2, 16)) + [24, 25])
CLOB_FP = (1 << 20) - 1


def load_elf(path):
    d = open(path, "rb").read()
    phoff, phentsize, phnum = struct.unpack_from("<I", d, 28)[0], struct.unpack_from("<H", d, 42)[0], struct.unpack_from("<H", d, 44)[0]
    segs = []
    for i in range(phnum):
        t, off, va, pa, fsz, msz, fl, al = struct.unpack_from("<IIIIIIII", d, phoff + i * phentsize)
        if t == 1:
            segs.append((va, d[off:off + fsz], fl))
    return segs


def sx16(v):
    return v - 0x10000 if v & 0x8000 else v


def fx(op, w):
    """-> (reads_int, writes_int, reads_fp, writes_fp, kind, extra) for one instruction word.
    kind: None, 'br' (conditional branch, extra=(offset, likely)), 'j', 'jal', 'jr', 'jalr'."""
    rs, rt, rd, sa, fn = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31, w & 63
    imm = w & 0xFFFF
    B = lambda *rr: sum(1 << r for r in rr if r)  # noqa: E731  ($0 never counts)
    F = lambda *rr: sum(1 << r for r in rr)  # noqa: E731
    if op == 0:
        if fn in (0, 2, 3, 56, 58, 59, 60, 62, 63):
            return B(rt), B(rd), 0, 0, None, None
        if fn in (4, 6, 7, 20, 22, 23, 32, 33, 34, 35, 36, 37, 38, 39, 42, 43, 44, 45, 46, 47):
            return B(rs, rt), B(rd), 0, 0, None, None
        if fn in (10, 11):  # movz/movn: conditional write, rd is also read
            return B(rs, rt, rd), 0, 0, 0, None, None
        if fn == 8:
            return B(rs), 0, 0, 0, "jr", rs
        if fn == 9:
            return B(rs), B(rd), 0, 0, "jalr", rs
        if fn in (16, 18, 40):
            return 0, B(rd), 0, 0, None, None
        if fn in (17, 19, 41):
            return B(rs), 0, 0, 0, None, None
        if fn in (24, 25, 26, 27, 28, 29, 30, 31):
            return B(rs, rt), B(rd), 0, 0, None, None
        if fn in (48, 49, 50, 51, 52, 54):
            return B(rs, rt), 0, 0, 0, None, None
        return 0, 0, 0, 0, None, None  # syscall, break, sync, ...
    if op == 1:
        if rt in (24, 25):
            return B(rs), 0, 0, 0, None, None
        return B(rs), 0, 0, 0, "br", (sx16(imm), rt in (2, 3, 18, 19))
    if op == 2:
        return 0, 0, 0, 0, "j", w & 0x3FFFFFF
    if op == 3:
        return 0, 0, 0, 0, "jal", w & 0x3FFFFFF
    if op in (4, 5, 20, 21):
        return B(rs, rt), 0, 0, 0, "br", (sx16(imm), op >= 20)
    if op in (6, 7, 22, 23):
        return B(rs), 0, 0, 0, "br", (sx16(imm), op >= 22)
    if op in (8, 9, 10, 11, 12, 13, 14, 24, 25):
        return B(rs), B(rt), 0, 0, None, None
    if op == 15:
        return 0, B(rt), 0, 0, None, None
    if op in (16, 17, 18) and rs == 8:  # bc0/bc1/bc2
        return 0, 0, 0, 0, "br", (sx16(imm), bool(rt & 2))
    if op == 16:
        if rs == 0:
            return 0, B(rt), 0, 0, None, None
        if rs == 4:
            return B(rt), 0, 0, 0, None, None
        return 0, 0, 0, 0, None, None
    if op == 17:
        if rs == 0:
            return 0, B(rt), F(rd), 0, None, None  # mfc1: rd is the fp reg
        if rs == 4:
            return B(rt), 0, 0, F(rd), None, None
        if rs == 2:
            return 0, B(rt), 0, 0, None, None
        if rs == 6:
            return B(rt), 0, 0, 0, None, None
        if rs == 16 or rs == 20:  # S / W formats: ft=rt fs=rd fd=sa
            if fn in (5, 6, 7, 36, 32, 33, 34, 35, 37, 38, 39):  # abs mov neg cvt: fs only
                return 0, 0, F(rd), F(sa), None, None
            if fn == 4:  # sqrt.s: ft
                return 0, 0, F(rt), F(sa), None, None
            if fn >= 48:  # compares
                return 0, 0, F(rd, rt), 0, None, None
            if 24 <= fn <= 31:  # adda/suba/mula/madd...: acc ops (fd written for madd/msub only)
                return 0, 0, F(rd, rt), F(sa) if fn in (28, 29) else 0, None, None
            return 0, 0, F(rd, rt), F(sa), None, None
        return 0, 0, 0, 0, None, None
    if op == 18:  # COP2 / VU0 macro
        if rs == 1 or rs == 2:
            return 0, B(rt), 0, 0, None, None  # qmfc2, cfc2
        if rs == 5 or rs == 6:
            return B(rt), 0, 0, 0, None, None  # qmtc2, ctc2
        return 0, 0, 0, 0, None, None
    if op == 28:  # MMI
        if fn in (16, 18, 48):
            return 0, B(rd), 0, 0, None, None
        if fn in (17, 19, 49):
            return B(rs), 0, 0, 0, None, None
        if fn in (52, 54, 55, 60, 62, 63):
            return B(rt), B(rd), 0, 0, None, None
        if fn == 4:
            return B(rs), B(rd), 0, 0, None, None
        return B(rs, rt), B(rd), 0, 0, None, None
    if op in (26, 27):  # ldl, ldr merge into rt
        return B(rs, rt), B(rt), 0, 0, None, None
    if op in (30, 32, 33, 35, 36, 37, 39, 55):  # lq lb lh lw lbu lhu lwu ld
        return B(rs), B(rt), 0, 0, None, None
    if op in (34, 38):  # lwl lwr merge
        return B(rs, rt), B(rt), 0, 0, None, None
    if op in (31, 40, 41, 42, 43, 44, 45, 46, 63):  # sq sb sh swl sw sdl sdr swr sd
        return B(rs, rt), 0, 0, 0, None, None
    if op == 49:
        return B(rs), 0, 0, F(rt), None, None  # lwc1
    if op == 57:
        return B(rs), 0, F(rt), 0, None, None  # swc1
    if op in (47, 51, 54, 62):  # cache pref lqc2 sqc2
        return B(rs), 0, 0, 0, None, None
    return 0, 0, 0, 0, None, None


def analyse(words, start, livein, calls_out):
    """one function: -> (livein_int, livein_fp, indirect_calls, tail_targets). calls_out gets
    (call addr, target, pass_int, pass_fp) for direct calls."""
    n = len(words)
    end = start + 4 * n
    dec = [fx(w >> 26, w) for w in words]
    states = {}
    li_i = li_f = 0
    indirect = 0
    jr_state = [0, 0]
    jr_seen = False
    work = collections.deque()

    def push(i, mi, mf):
        if i < 0 or i >= n:
            return
        s = states.get(i)
        if s is None:
            states[i] = (mi, mf)
            work.append(i)
        else:
            ni, nf = s[0] | mi, s[1] | mf
            if (ni, nf) != s:
                states[i] = (ni, nf)
                work.append(i)

    def step(i, mi, mf):
        """apply instruction i; returns new (mi, mf) and records live-in reads."""
        nonlocal li_i, li_f
        ri, wi, rf, wf, _, _ = dec[i]
        li_i |= ri & mi & ARG_INT
        li_f |= rf & mf & ARG_FP
        return mi & ~wi, mf & ~wf

    push(0, ALL, ALL)
    tail = []
    seeded = set()
    while True:
        while work:
            i = work.popleft()
            mi, mf = states[i]
            ri, wi, rf, wf, kind, extra = dec[i]
            if kind is None:
                mi, mf = step(i, mi, mf)
                push(i + 1, mi, mf)
                continue
            li_i |= ri & mi & ARG_INT
            li_f |= rf & mf & ARG_FP
            pre = (mi, mf)
            if i + 1 < n:
                mi, mf = step(i + 1, mi, mf)  # the delay slot runs before the transfer
            addr = start + 4 * i
            if kind == "br":
                off, likely = extra
                push(i + 1 + off, mi, mf)
                push(i + 2, *(pre if likely else (mi, mf)))
            elif kind == "j":
                tgt = ((addr + 4) & 0xF0000000) | (extra << 2)
                if start <= tgt < end:
                    push((tgt - start) // 4, mi, mf)
                else:
                    pi, pf = livein.get(tgt, (0, 0))
                    li_i |= pi & mi
                    li_f |= pf & mf
                    calls_out.append((addr, tgt, pi & mi, pf & mf, True))
                    tail.append(tgt)
            elif kind == "jal":
                tgt = ((addr + 4) & 0xF0000000) | (extra << 2)
                pi, pf = livein.get(tgt, (0, 0))
                li_i |= pi & mi
                li_f |= pf & mf
                calls_out.append((addr, tgt, pi & mi, pf & mf, False))
                push(i + 2, mi & ~CLOB_INT, mf & ~CLOB_FP)
            elif kind == "jalr":
                indirect += 1
                li_i |= (1 << 4) & mi
                push(i + 2, mi & ~CLOB_INT, mf & ~CLOB_FP)
            elif kind == "jr":
                if extra != 31:
                    jr_seen = True
                    jr_state[0] |= mi
                    jr_state[1] |= mf
        if not jr_seen:
            break
        # code no direct path reached, right after an unconditional transfer: jump-table cases
        grew = False
        for i in range(2, n):
            if i in states or i in seeded:
                continue
            k = dec[i - 2][4]
            if k in ("j", "jr") or (k == "br" and words[i - 2] >> 26 in (4,) and ((words[i - 2] >> 21) & 31) == 0 and ((words[i - 2] >> 16) & 31) == 0):
                seeded.add(i)
                push(i, jr_state[0], jr_state[1])
                grew = True
        if not grew:
            break
    return li_i, li_f, indirect, tail


def main():
    segs = load_elf(sys.argv[1])
    # the segment that holds the entry point (the program's data segment is marked executable too)
    text = next((va, data) for va, data, fl in segs if va <= 0x100008 < va + len(data))
    tva, tdata = text
    nwords = len(tdata) // 4
    allw = struct.unpack_from("<%dI" % nwords, tdata)
    # function starts: every jal target inside the text, plus the entry
    starts = {0x100008}
    for i, w in enumerate(allw):
        if w >> 26 == 3:
            t = ((tva + 4 * i + 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2)
            if tva <= t < tva + len(tdata):
                starts.add(t)
    if len(sys.argv) > 3:  # optional extra starts: one hex address per line (e.g. the decomp's func_ names)
        for line in open(sys.argv[3]):
            line = line.strip()
            if line:
                starts.add(int(line, 16))
    order = sorted(starts)
    funcs = {}
    for k, s in enumerate(order):
        e = order[k + 1] if k + 1 < len(order) else tva + len(tdata)
        funcs[s] = allw[(s - tva) // 4:(e - tva) // 4]
    livein = {}
    callsof = {}
    calls_to = collections.defaultdict(set)
    dirty = set(funcs)
    rounds = 0
    result = {}
    while dirty:
        rounds += 1
        nxt = set()
        for s in sorted(dirty):
            co = []
            li_i, li_f, ind, tail = analyse(funcs[s], s, livein, co)
            result[s] = (li_i, li_f, ind, co)
            for _, t, _, _, _ in co:
                calls_to[t].add(s)
            if livein.get(s) != (li_i, li_f):
                livein[s] = (li_i, li_f)
                nxt |= calls_to[s]
        dirty = nxt & set(funcs)
        print("round %d: %d functions re-analysed" % (rounds, len(nxt)), file=sys.stderr)
    out = {}
    for s, (li_i, li_f, ind, co) in result.items():
        out["%08X" % s] = {
            "size": 4 * len(funcs[s]),
            "int": [r for r in range(4, 12) if li_i >> r & 1],
            "fp": [r for r in range(12, 20) if li_f >> r & 1],
            "indirect_calls": ind,
            "calls": [["%08X" % a, "%08X" % t, [r for r in range(4, 12) if pi >> r & 1], [r for r in range(12, 20) if pf >> r & 1], tl] for a, t, pi, pf, tl in co],
        }
    json.dump(out, open(sys.argv[2], "w"))
    n_args = sum(1 for v in out.values() if v["int"] or v["fp"])
    print("%d functions, %d read argument registers" % (len(out), n_args), file=sys.stderr)


if __name__ == "__main__":
    main()
