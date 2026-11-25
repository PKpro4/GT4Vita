#!/usr/bin/env python3
"""Mechanical, semantics-preserving-as-far-as-possible source rewriter for the ARM build.
rewrite(text) -> text.  Used by build_vita2.py; never touches the upstream tree (works on a copy)."""
import re

SIMPLE = {  # opcode -> replacement statement (no outputs)
    "sync": "gt4_sync()", "sync.l": "gt4_sync()", "sync.p": "gt4_sync()",
    "ei": "gt4_nop()", "di": "gt4_nop()", "pref": "gt4_nop()", "vnop": "gt4_nop()",
    "break": "gt4_trap()", "mtc0": "gt4_nop()",
}
FUNC = {  # opcode -> (c function, n source operands)
    "min.s": "gt4_min_s", "max.s": "gt4_max_s", "abs.s": "gt4_abs_s", "sqrt.s": "gt4_sqrt_s",
    "rsqrt.s": "gt4_rsqrt_s", "cvt.w.s": "gt4_cvt_w_s", "cvt.s.w": "gt4_cvt_s_w",
    "plzcw": "gt4_plzcw", "mfc1": "gt4_mfc1",
}

def _find_close(t, i):
    """t[i]=='(' -> index of matching ')', string/char aware."""
    d = 0; n = len(t)
    while i < n:
        c = t[i]
        if c in "\"'":
            q = c; i += 1
            while i < n and t[i] != q:
                i += 2 if t[i] == "\\" else 1
        elif c == "(": d += 1
        elif c == ")":
            d -= 1
            if d == 0: return i
        i += 1
    return -1

def _split_top(s, ch):
    out = []; d = 0; i = 0; cur = ""
    while i < len(s):
        c = s[i]
        if c in "\"'":
            q = c; j = i + 1
            while j < len(s) and s[j] != q: j += 2 if s[j] == "\\" else 1
            cur += s[i:j+1]; i = j + 1; continue
        if c in "([": d += 1
        if c in ")]": d -= 1
        if c == ch and d == 0: out.append(cur); cur = ""
        else: cur += c
        i += 1
    out.append(cur); return out

def _operands(sec):
    r = []
    for o in _split_top(sec, ","):
        o = o.strip()
        if not o: continue
        m = re.match(r'("(?:[^"\\]|\\.)*")\s*\((.*)\)\s*$', o, re.S)
        if not m: return None
        r.append((m.group(1).strip('"'), m.group(2).strip()))
    return r

ASM_RE = re.compile(r'\b(?:__asm__|asm)\b\s*(?:__volatile__\b|volatile\b)?\s*\(')

def rewrite_asm(t, stats=None):
    out = []; pos = 0
    for m in ASM_RE.finditer(t):
        if m.start() < pos: continue
        op = m.end() - 1
        cl = _find_close(t, op)
        if cl < 0: continue
        j = cl + 1
        while j < len(t) and t[j] in " \t\r\n": j += 1
        ls = t.rfind("\n", 0, m.start()) + 1
        in_define = t[ls:m.start()].lstrip().startswith("#define")
        if not in_define and (j >= len(t) or t[j] != ";"): continue   # asm label / not a statement
        body = t[op+1:cl]
        secs = _split_top(body, ":")
        tm = re.match(r'\s*((?:"(?:[^"\\]|\\.)*"\s*)+)', secs[0])
        if not tm: continue
        tmpl = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', tm.group(1)))
        if "\\n" in tmpl or ";" in tmpl: continue         # multi-instruction: leave
        tmpl = tmpl.replace("\\t", " ").strip()
        mnem = tmpl.split()[0] if tmpl.split() else ""
        outs = _operands(secs[1]) if len(secs) > 1 else []
        ins = _operands(secs[2]) if len(secs) > 2 else []
        if outs is None or ins is None: continue
        ops = outs + ins                                  # %0.. numbering
        def ex(k):
            return ops[k][1] if k < len(ops) else None
        rep = None
        if mnem in SIMPLE and not outs:
            rep = SIMPLE[mnem]
        elif mnem == "mfc0" and tmpl.endswith("$12") and len(outs) == 1:
            rep = f"{ex(0)} = gt4_mfc0_status()"
        elif mnem == "daddu" and re.fullmatch(r"daddu\s+%0\s*,\s*\$(?:28|gp)\s*,\s*\$0", tmpl) and len(outs) == 1:
            rep = f"{ex(0)} = gt4_read_gp()"
        elif mnem in ("move", "daddu") and re.fullmatch(r"(?:move|daddu)\s+\$(?:28|gp)\s*,\s*%(\d)(?:\s*,\s*\$0)?", tmpl) and not outs:
            rep = f"gt4_gp_reg = (unsigned)({ex(0)})"
        elif mnem == "move" and re.fullmatch(r"move\s+%0\s*,\s*\$(?:28|gp)", tmpl) and len(outs) == 1:
            rep = f"{ex(0)} = (__typeof__({ex(0)}))gt4_read_gp()"
        elif mnem == "sw" and re.fullmatch(r"sw\s+\$(?:28|gp)\s*,\s*%0", tmpl) and len(outs) == 1:
            rep = f"{ex(0)} = gt4_read_gp()"
        elif mnem == "mtc1" and len(outs) == 1:
            args = tmpl[len(mnem):].split(",")
            src = args[0].strip(); 
            if src in ("$0", "$zero"): rep = f"{ex(0)} = 0.0f"
            else:
                mm = re.fullmatch(r"%(\d)", src)
                a = args[0].strip(); b = args[1].strip()
                # mtc1 %1, %0  (gpr, fpr)
                ma = re.fullmatch(r"%(\d)", a); mb = re.fullmatch(r"%(\d)", b)
                if ma and mb and int(mb.group(1)) == 0:
                    rep = f"{ex(0)} = gt4_mtc1({ex(int(ma.group(1)))})"
        elif mnem in FUNC and outs:
            args = [a.strip() for a in tmpl[len(mnem):].split(",")]
            idx = []
            for a in args:
                ma = re.fullmatch(r"%(\d)", a)
                if not ma: idx = None; break
                idx.append(int(ma.group(1)))
            if idx and idx[0] == 0 and all(k < len(ops) for k in idx):
                rep = f"{ex(0)} = {FUNC[mnem]}({', '.join(ex(k) for k in idx[1:])})"
        if rep is None: continue
        out.append(t[pos:m.start()]); out.append(rep); pos = cl + 1
        if stats is not None: stats[mnem] = stats.get(mnem, 0) + 1
    out.append(t[pos:])
    return "".join(out)

def rewrite(t, stats=None):
    # 128-bit typedefs: the host types.h (port/include) already provides u128/s128 as 16-byte structs
    has_types = re.search(r'#\s*include\s*"types.h"', t) is not None
    t = re.sub(r'typedef\s+(?:unsigned\s+)?int\s+([su]128)\s+__attribute__\s*\(\(\s*mode\s*\(\s*TI\s*\)\s*\)\)\s*;',
               (lambda m: "/* %s: see port types.h */" % m.group(1)) if has_types else
               (lambda m: "typedef struct { unsigned long long lo, hi; } __attribute__((aligned(16))) %s_host;\n#define %s %s_host" % ((m.group(1),)*3)), t)
    # libgcc2 type names from preprocessed text: TImode has no ARM meaning, narrow to DI
    t = re.sub(r'(mode\s*\(\s*)(TI|UTI)(\s*\))', lambda m: m.group(1) + "DI" + m.group(3), t)
    t = rewrite_asm(t, stats)
    # C files that redeclare memcpy with integer parameters (conflicts with the pointer prototype)
    mm = re.search(r'(?m)^[ \t]*((?:s|u)\d+)[ \t]+memcpy[ \t]*\(([^)]*)\)[ \t]*;[^\n]*$', t)
    if mm:
        t = t.replace(mm.group(0), '%s gt4_memcpy_i(%s) __asm__("memcpy");' % (mm.group(1), mm.group(2)))
        t = re.sub(r'(?<![\w])memcpy(?=\s*\()', lambda m2: m2.group(0), t)
        lines = t.split("\n")
        for i, l in enumerate(lines):
            if "gt4_memcpy_i(" in l and "__asm__" in l: continue
            if re.match(r'\s*void\s*\*\s*memcpy', l): continue
            lines[i] = re.sub(r'(?<![\w.>])memcpy(?=\s*\()', 'gt4_memcpy_i', l)
        t = "\n".join(lines)
    return t

if __name__ == "__main__":
    import sys
    print(rewrite(open(sys.argv[1], errors="replace").read()))
