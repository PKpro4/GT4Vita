#!/usr/bin/env python3
"""Host rewrites of PS2-only inline assembly in a source text (used by build_objects.py on a copy).
Each rule turns one known PS2 idiom into plain C with the same meaning on a single-core host."""
import re
ASM = r'(?:__asm__|asm)\s*(?:__volatile__|volatile)?\s*'
NOOPS = r'(?:ei|di|sync|sync\.l|sync\.p|nop|pref[^"]*)'
ASM_HEAD = re.compile(r'(?:__asm__|\basm)\s*(?:volatile|__volatile__)?\s*\(\s*"((?:[^"\\]|\\.)*)"')

def _operands(part):
    """'"=f"(r), "f"(x)' -> [('=f','r'), ('f','x')]"""
    out = []; i = 0
    while True:
        m = re.compile(r'\s*"([^"]*)"\s*\(').match(part, i)
        if not m: break
        j = m.end(); d = 1
        while j < len(part) and d:
            d += {'(': 1, ')': -1}.get(part[j], 0); j += 1
        out.append((m.group(1), part[m.end():j - 1].strip()))
        i = j
        k = re.compile(r'\s*,').match(part, i)
        if k: i = k.end()
    return out

def generic(t):
    """Any remaining single-instruction PS2 asm statement that has a plain host meaning."""
    def rep(m):
        ins = re.sub(r'\s+', ' ', m.group(1).replace('\\n', ' ').replace('\\t', ' ')).strip().rstrip(';')
        rest = m.group(2)
        parts = (rest[1:] if rest.startswith(':') else rest).split(':') if rest else []
        outs = _operands(parts[0]) if len(parts) > 0 else []
        ins_ = _operands(parts[1]) if len(parts) > 1 else []
        ops = outs + ins_
        def op(n):
            n = int(n)
            if n >= len(ops): return None
            c, e = ops[n]
            if c.isdigit(): return op(c)
            return '(' + e + ')'
        mm = re.match(r'([\w.]+)\s*(.*)$', ins)
        if not mm: return m.group(0)
        name, args = mm.group(1), [x.strip() for x in mm.group(2).split(',')] if mm.group(2) else []
        if name in ('sync', 'sync.l', 'sync.p', 'nop', 'ei', 'di', 'vnop', 'pref', 'cache', 'ssnop', 'vcallms', 'vcallmsr', 'vrinit'):
            return '((void)0)'
        if name == 'break': return '__builtin_trap()'
        def A(k):
            x = args[k]
            if x.startswith('%'):
                r = op(x[1:])
                if r is not None: return r
            raise TypeError(x)
        out0 = outs[0][1] if outs else None
        if outs and not re.search(r'[=+][&]?[frd]', outs[0][0]):
            if name in ('sw', 'sd') and args and args[0] in ('$28', '$gp'): return f'{out0} = 0'
            return m.group(0)
        if out0 is None:
            return '((void)0)' if name in ('move', 'sw', 'sd', 'daddu', 'mfc1', 'mtc1', 'mtc0', 'ctc2.ni', 'ctc2.i', 'qmtc2.ni', 'qmtc2.i') else m.group(0)
        try:
            if name in ('mtc1',) and args[0] in ('$0', '$zero'): return f'{out0} = 0'
            if name == 'mtc1': return f'{{ int __i = (int)({A(0)}); __builtin_memcpy(&{out0}, &__i, 4); }}'
            if name == 'mfc1': return f'{{ float __f = {A(1)}; __builtin_memcpy(&{out0}, &__f, 4); }}'
            if name in ('daddu', 'move', 'addu', 'or') and '$28' in args or '$gp' in args: return f'{out0} = 0'
            if name in ('sw', 'sd') and args[0] in ('$28', '$gp'): return f'{out0} = 0'
            if name in ('mfc0', 'cfc2.ni', 'cfc2.i', 'cfc2', 'qmfc2.ni', 'qmfc2.i', 'pcpyud'): return f'{out0} = 0'
            if name == 'sqrt.s': return f'{out0} = __builtin_sqrtf({A(1)})'
            if name == 'abs.s': return f'{out0} = __builtin_fabsf({A(1)})'
            if name == 'neg.s': return f'{out0} = -{A(1)}'
            if name == 'mov.s': return f'{out0} = {A(1)}'
            if name == 'rsqrt.s': return f'{out0} = {A(1)} / __builtin_sqrtf({A(2)})'
            if name == 'max.s': return f'{out0} = ({A(1)} > {A(2)} ? {A(1)} : {A(2)})'
            if name == 'min.s': return f'{out0} = ({A(1)} < {A(2)} ? {A(1)} : {A(2)})'
            if name in ('add.s', 'sub.s', 'mul.s', 'div.s'):
                o = {'add.s': '+', 'sub.s': '-', 'mul.s': '*', 'div.s': '/'}[name]
                return f'{out0} = {A(1)} {o} {A(2)}'
            if name == 'cvt.w.s':  # float -> int bits held in an FPU register
                return f'{{ int __i = (int){A(1)}; __builtin_memcpy(&{out0}, &__i, 4); }}'
            if name == 'cvt.s.w':
                return f'{{ int __i; __builtin_memcpy(&__i, &{A(1)}, 4); {out0} = (float)__i; }}'
            if name == 'plzcw': return f'{out0} = __builtin_clrsb({A(1)})'
            if name == 'li': return f'{out0} = {args[1]}'
        except (IndexError, TypeError):
            return m.group(0)
        return m.group(0)
    out = []; i = 0
    while True:
        m = ASM_HEAD.search(t, i)
        if not m: out.append(t[i:]); break
        # find the matching ')' of the asm statement
        j = m.end(); d = 1; q = False
        while j < len(t) and d:
            ch = t[j]
            if q:
                if ch == '\\': j += 1
                elif ch == '"': q = False
            elif ch == '"': q = True
            elif ch == '(': d += 1
            elif ch == ')': d -= 1
            j += 1
        if d:
            out.append(t[i:]); break
        rest = t[m.end():j - 1].strip()
        class M:  # what rep() expects
            def __init__(s2): s2.g = (t[m.start():j], m.group(1), rest)
            def group(s2, k): return s2.g[k]
        out.append(t[i:m.start()]); out.append(rep(M())); i = j
    return ''.join(out)

def fix(t):
    n0 = t
    # statements that only order memory or switch interrupts: drop
    t = re.sub(ASM + r'\(\s*"\s*' + NOOPS + r'\s*(?:\\n|;)?\s*"(?:\s*:[^;]*?)?\)\s*;', ';', t)
    # max.s / min.s
    t = re.sub(ASM + r'\(\s*"max\.s %0, ?%1, ?%2"\s*:\s*"=f"\((\w+)\)\s*:\s*"f"\(([^)]+)\)\s*,\s*"f"\(([^)]+)\)\s*\)\s*;',
               r'\1 = ((\2) > (\3) ? (\2) : (\3));', t)
    t = re.sub(ASM + r'\(\s*"min\.s %0, ?%1, ?%2"\s*:\s*"=f"\((\w+)\)\s*:\s*"f"\(([^)]+)\)\s*,\s*"f"\(([^)]+)\)\s*\)\s*;',
               r'\1 = ((\2) < (\3) ? (\2) : (\3));', t)
    # one-operand / two-operand single-precision FPU instructions
    E = r'((?:[^(),]|\([^()]*\))+)'
    def fp1(op, expr):
        nonlocal_t[0] = re.sub(ASM + r'\(\s*"' + op + r' %0, ?%1"\s*:\s*"=f"\((\w+)\)\s*:\s*"f"\(' + E + r'\)\s*\)\s*;', expr, nonlocal_t[0])
    nonlocal_t = [t]
    fp1(r'sqrt\.s', r'\1 = __builtin_sqrtf(\2);')
    fp1(r'abs\.s', r'\1 = __builtin_fabsf(\2);')
    fp1(r'neg\.s', r'\1 = -(\2);')
    fp1(r'mov\.s', r'\1 = (\2);')
    nonlocal_t[0] = re.sub(ASM + r'\(\s*"rsqrt\.s %0, ?%1, ?%2"\s*:\s*"=f"\((\w+)\)\s*:\s*"f"\(' + E + r'\)\s*,\s*"f"\(' + E + r'\)\s*\)\s*;',
                           r'\1 = (\2) / __builtin_sqrtf(\3);', nonlocal_t[0])
    for op, c in (('max', '>'), ('min', '<')):
        nonlocal_t[0] = re.sub(ASM + r'\(\s*"' + op + r'\.s %0, ?%1, ?%2"\s*:\s*"=f"\((\w+)\)\s*:\s*"f"\(' + E + r'\)\s*,\s*"f"\(' + E + r'\)\s*\)\s*;',
                               r'\1 = ((\2) ' + c + r' (\3) ? (\2) : (\3));', nonlocal_t[0])
    t = nonlocal_t[0]
    # plzcw: leading bits equal to the sign bit, minus one
    t = re.sub(ASM + r'\(\s*"plzcw %0, ?%1"\s*:\s*"=r"\((\w+)\)\s*:\s*"r"\(([^)]+)\)\s*\)\s*;', r'\1 = __builtin_clrsb(\2);', t)
    # li %0, IMM
    t = re.sub(ASM + r'\(\s*"li %0, ?(0x[0-9A-Fa-f]+|\d+)"\s*:\s*"=r"\((\w+)\)\s*\)\s*;', r'\2 = \1;', t)
    # mfc0 Status/Count: no interrupts to report on the host
    t = re.sub(ASM + r'\(\s*"mfc0 %0, ?\$\d+"\s*:\s*"=r"\((\w+)\)\s*\)\s*;', r'\1 = 0;', t)
    t = generic(t)
    # throw() on a virtual destructor: modern g++ rejects derived destructors without it ("looser exception
    # specification"); exceptions are off in the host build anyway
    t = re.sub(r'(virtual\s+~\s*\w+\s*\(\s*(?:void)?\s*\))\s*throw\s*\(\s*\)', r'\1', t)
    # s128/u128 come from port/include/types.h on the host (a 16-byte struct): drop the file's own copies
    if re.search(r'#\s*include\s*[<"]types\.h[>"]', t):
        t = re.sub(r'typedef\s+(?:unsigned\s+|signed\s+)?int\s+([su]128)\s+__attribute__\s*\(\(\s*mode\s*\(\s*TI\s*\)\s*\)\)\s*;', r'/* host: \1 from types.h */', t)
    # 128-bit integer types: i386 has none; a 16-byte vector keeps size, alignment and copies
    t = re.sub(r'__attribute__\s*\(\(\s*(?:__)?mode(?:__)?\s*\(\s*(?:__)?TI(?:__)?\s*\)\s*\)\)', '__attribute__((vector_size(16)))', t)
    t = t.replace("__builtin_stdarg_start(", "__builtin_va_start(")  # gcc 2.96 name
    # C files that declare a libc function twice with different types (old gcc accepted it): keep the first
    for fn in ("memcpy", "memset", "memmove", "strcpy", "strlen", "strcmp", "strncpy", "sprintf", "printf"):
        decl = re.compile(r"^[ \t]*(?:extern[ \t]+)?[A-Za-z_][\w \t\*]*\b" + fn + r"[ \t]*\([^)]*\)[ \t]*;[^\n]*$", re.M)
        ms = list(decl.finditer(t))
        for m in reversed(ms[1:]):
            t = t[:m.start()] + "/* host: duplicate declaration dropped */" + t[m.end():]
    return t, t != n0
if __name__ == "__main__":
    import sys
    for p in sys.argv[1:]:
        t, ch = fix(open(p, errors="replace").read()); print(p, ch)
