#!/usr/bin/env python3
"""biasptr.py -- mechanical source rewrite of a decomp C/C++ file to biased guest pointers (GP<T>).

usage: biasptr.py IN.cpp [-o OUT.cpp] [--funcs name1,name2] [--types extra1,extra2] [--report]

Rewrites (token based, no real C++ parse; clang is not available):
  * pointer types  `T *x`, `T **x`, `const T *x`, casts `(T *)e`, returns, struct members  ->  GP<T>, GP<GP<T>>, GP<const T>
    ('T' must be a known type name: C builtins, types.h names, names typedef'd / struct'd in the file, --types)
  * several declarators `unsigned *a, *b;`  -> split by type
  * unary &lvalue  -> gt4_addr(lvalue)       (host - base: works for guest memory AND native-stack locals)
  * (u32)ptr / (s32)ptr / (int)ptr on a variable known to be a pointer -> (u32)(ptr).addr()
  * extern T D_xxxxxxxx[] / T D_x;  (guest data symbols) -> asm-labelled symbol + GP macro
  * memcpy/memmove/memset/strlen/strcmp/memcmp -> gt4_* ; asm volatile("ei") -> gt4_ei()
  * function-pointer members `R (*f)(...)` -> `gt4_u32 f` (call sites are reported, not rewritten)
Expression-level rewrites (& and int casts) are limited to the functions in --funcs (default: all
function definitions); type rewriting is applied to the whole file (struct layouts, prototypes) because
callers and callees must agree.  Everything the tool cannot make safe is printed as `WARN` lines (and
with --report also written to OUT.warn): function-pointer calls, string literals passed on, local arrays
passed on, reference params, `long` (64-bit in ee-gcc), 128-bit types, integer->pointer arithmetic.
Output starts with  #include "gt4_guest.h".  Compile with g++ -std=gnu++11 (see native/arm-compile/BIASED_POINTERS.md)."""
import re, sys, argparse

TOK = re.compile(r'''
  (?P<ws>\s+)|(?P<lc>//[^\n]*)|(?P<bc>/\*.*?\*/)|(?P<pp>^[ \t]*\#(?:[^\n\\]|\\\n|\\.)*)
 |(?P<str>"(?:\\.|[^"\\\n])*")|(?P<chr>'(?:\\.|[^'\\\n])+')
 |(?P<num>0[xX][0-9a-fA-F]+[uUlL]*|\d+\.?\d*(?:[eE][-+]?\d+)?[fFuUlL]*)
 |(?P<id>[A-Za-z_]\w*)
 |(?P<op>->\*|\.\.\.|<<=|>>=|->|\+\+|--|<<|>>|<=|>=|==|!=|&&|\|\||::|[-+*/%&|^]=|.)''', re.S | re.M | re.X)
BUILTIN = {'void','char','short','int','long','float','double','unsigned','signed','bool','size_t','ptrdiff_t',
           's8','u8','s16','u16','s32','u32','s64','u64','s128','u128','f32','f64','wchar_t'}
QUAL = {'const','volatile','struct','class','union','enum','register','static','inline','extern'}
DECL_ONLY = {'static','inline','extern','register'}      # kept outside the GP<> (storage class)
INTCAST = {'u32','s32','int','unsigned','u64','s64','long','uptr','size_t'}
LIBC = {'memcpy','memmove','memset','strlen','strcmp','memcmp'}

class T:
    __slots__ = ('k', 's')
    def __init__(s, k, t): s.k, s.s = k, t
    def __repr__(s): return s.s

DEF = re.compile(r'(\s*#\s*define\s+\w+(?:\([^)]*\))?)(.*)\Z', re.S)
def lex(src, top=True):
    out = []
    for m in TOK.finditer(src):
        if m.lastgroup == 'pp' and top:
            d = DEF.match(m.group())
            if d:       # #define bodies are code: tokenize them too (macros like CALL(N) declare pointers)
                out.append(T('pp', d.group(1) + ' ')); 
                for q in re.split(r'(\\\n)', d.group(2)):
                    out.extend([T('bs', q)] if q == '\\\n' else lex(q, False))
                continue
        out.append(T(m.lastgroup, m.group()))
    return out

def sig(toks, i, step):          # next significant token index
    i += step
    while 0 <= i < len(toks) and toks[i].k in ('ws', 'lc', 'bc', 'bs'): i += step
    return i

class Conv:
    def __init__(s, src, funcs, extra_types):
        s.t = lex(src); s.funcs = funcs; s.warn = []; s.types = set(BUILTIN) | set(extra_types)
        s.ptrnames = set(); s.fnptr_members = set(); s.dsyms = {}
    def W(s, m): s.warn.append(m)

    # ---- pass 0: collect type names -------------------------------------------------
    def collect(s):
        t = s.t; n = len(t)
        for i, x in enumerate(t):
            if x.k == 'id' and x.s in ('struct', 'class', 'union', 'enum'):
                j = sig(t, i, 1)
                if j < n and t[j].k == 'id': s.types.add(t[j].s)
            if x.k == 'id' and x.s == 'typedef':     # typedef ... name;   (last id before ; at depth 0)
                d = 0; j = i; last = None
                while j < n:
                    c = t[j]
                    if c.s in '{(': d += 1
                    elif c.s in '})': d -= 1
                    elif c.s == ';' and d <= 0: break
                    elif c.k == 'id' and d <= 0: last = c.s
                    j += 1
                if last: s.types.add(last)

    # ---- type phrase parsing ----------------------------------------------------------
    def phrase(s, i):
        """at token i: parse [qualifiers] base-type [stars]. returns (storage, quals_const, base_text, nstars, end_index) or None"""
        t = s.t; j = i; storage = []; words = []; isconst = False; vol = False
        n = len(t)
        while j < n:
            x = t[j]
            if x.k in ('ws', 'lc', 'bc', 'bs'): j += 1; continue
            if x.k == 'id' and x.s in DECL_ONLY: storage.append(x.s); j += 1; continue
            if x.k == 'id' and x.s == 'const': isconst = True; j += 1; continue
            if x.k == 'id' and x.s == 'volatile': vol = True; j += 1; continue
            if x.k == 'id' and x.s in ('struct', 'class', 'union', 'enum'):
                k = sig(t, j, 1)
                if k < n and t[k].k == 'id': words.append(x.s + ' ' + t[k].s); j = k + 1; continue
                return None
            if x.k == 'id' and x.s in s.types:
                if words and not all(w in ('unsigned', 'signed', 'long', 'short', 'int', 'char') for w in words): break
                words.append(x.s); j += 1; continue
            break
        if not words: return None
        stars = 0; last = j
        k = j
        while k < n:
            x = t[k]
            if x.k in ('ws', 'lc', 'bc', 'bs'): k += 1; continue
            if x.s == '*': stars += 1; k += 1; last = k; continue
            if x.k == 'id' and x.s == 'const' and stars: k += 1; last = k; continue
            if x.s == '&' and stars == 0 and False: pass
            break
        return storage, isconst, vol, ' '.join(words), stars, last

    def wrap(s, isconst, vol, base, stars):
        inner = ('const ' if isconst else '') + ('volatile ' if vol else '') + base
        r = inner
        for _ in range(stars): r = 'GP<%s>' % r
        return r

    # ---- pass 1: types ------------------------------------------------------------------
    def types_pass(s):
        t = s.t; i = 0; n = len(t); out = []
        depth_paren = 0
        while i < n:
            x = t[i]
            prev = sig(t, i, -1)
            prevs = t[prev].s if prev >= 0 else ''
            if x.k == 'id' and (x.s in s.types or x.s in QUAL or x.s in DECL_ONLY) and prevs not in ('.', '->', '::') and not (prevs in ('struct','class','union','enum')):
                ph = s.phrase(i)
                if ph and (ph[4] > 0):
                    storage, isconst, vol, base, stars, end = ph
                    nx = sig(t, end - 1, 1)
                    nxs = t[nx].s if nx < n else ''
                    # multiplication guard: a known type name directly before '*' is a type
                    # function pointer: T (*name)(...)  -> only handled in struct members below
                    out.append(T('id', ' '.join(storage) + (' ' if storage else '') + s.wrap(isconst, vol, base, stars) + ' '))
                    # remember pointer-typed declarator name
                    if t[nx].k == 'id': s.ptrnames.add(t[nx].s)
                    # split further declarators in plain statements: T *a, *b;
                    i = end
                    j = nx
                    if t[j].k == 'id':
                        # copy declarator, then handle ", [*]* name" up to ';' at depth 0 (statements only)
                        d = 0; k = j; seg = []
                        while k < n:
                            c = t[k]
                            if c.s in '([{': d += 1
                            elif c.s in ')]}':
                                if d == 0: break
                                d -= 1
                            elif c.s == ';' and d == 0: break
                            elif c.s == ',' and d == 0:
                                break
                            k += 1
                        stmt_end = k
                        # is this a statement-level declaration (ends with ';') ?
                        if k < n and t[k].s == ',' and s.is_stmt_decl(i):
                            out.extend(t[i:k]); i = k
                            while i < n and t[i].s == ',':
                                m = sig(t, i, 1); st = 0
                                while t[m].s == '*' or t[m].s == 'const' or t[m].k in ('ws',):
                                    if t[m].s == '*': st += 1
                                    m += 1
                                nm = t[m]
                                if nm.k == 'id' and st: s.ptrnames.add(nm.s)
                                out.append(T('op', ';')); out.append(T('ws', ' '))
                                out.append(T('id', ' '.join(storage) + (' ' if storage else '') + s.wrap(isconst, vol, base, st) + ' '))
                                i = m
                                d = 0; k = i
                                while k < n:
                                    c = t[k]
                                    if c.s in '([{': d += 1
                                    elif c.s in ')]}':
                                        if d == 0: break
                                        d -= 1
                                    elif c.s in ',;' and d == 0: break
                                    k += 1
                                out.extend(t[i:k]); i = k
                            continue
                    continue
                # no stars: plain type, keep, but note storage 'extern' guest data handled elsewhere
            out.append(x); i += 1
        s.t = out

    def is_stmt_decl(s, i):
        t = s.t; j = i; d = 0
        while j < len(t):
            c = t[j]
            if c.s in '([{': d += 1
            elif c.s in ')]}':
                if d == 0: return False
                d -= 1
            elif c.s == ';' and d == 0: return True
            j += 1
        return False

    # ---- pass 2: function pointer members --------------------------------------------------
    def fnptr_pass(s):
        t = s.t; n = len(t); out = []; i = 0
        pat = re.compile(r'\(\s*\*\s*(\w+)\s*\)\s*\(')
        text = ''.join(x.s for x in t)
        i = 0
        while i < n:
            x = t[i]
            # `<type> ( * name ) ( ... )` : find ( * id ) (
            if x.s == '(':
                a = sig(t, i, 1)
                if t[a].s == '*':
                    b = sig(t, a, 1)
                    if t[b].k == 'id':
                        c = sig(t, b, 1)
                        if t[c].s == ')':
                            d = sig(t, c, 1)
                            if d < n and t[d].s == '(':
                                # find end of the param list
                                depth = 0; e = d
                                while e < n:
                                    if t[e].s == '(': depth += 1
                                    elif t[e].s == ')':
                                        depth -= 1
                                        if depth == 0: break
                                    e += 1
                                # remove the return type already emitted: pop trailing type tokens
                                j = len(out) - 1
                                while j >= 0 and (out[j].k in ('ws','lc','bc') or out[j].s.strip() and (out[j].k == 'id' or out[j].s.startswith('GP<') or out[j].s.strip().startswith('GP<') or out[j].s == '*')):
                                    if out[j].k == 'id' and out[j].s.strip() in ('struct',): pass
                                    j -= 1
                                    if j >= 0 and out[j].k not in ('ws','lc','bc','id') : break
                                del out[j + 1:]
                                s.fnptr_members.add(t[b].s)
                                out.append(T('id', ' gt4_u32 ' + t[b].s))
                                s.W('function-pointer declarator `%s` turned into gt4_u32 (PS2 function address); calls through it must use the dispatcher' % t[b].s)
                                i = e + 1
                                continue
            out.append(x); i += 1
        s.t = out

    # ---- pass 3: extern guest data symbols --------------------------------------------------
    def data_pass(s):
        t = s.t; n = len(t); out = []; i = 0; pre = []
        while i < n:
            x = t[i]
            if x.k == 'id' and x.s == 'extern' and not (sig(t, i, 1) < n and t[sig(t, i, 1)].k == 'str'):
                # extern <type words> D_xxxxxxxx [ [] ] ;
                j = i + 1; words = []
                while j < n and t[j].s != ';' and t[j].s != '(':
                    words.append(t[j]); j += 1
                if j < n and t[j].s == ';':
                    sig_w = [w for w in words if w.k not in ('ws','lc','bc')]
                    nm = [w for w in sig_w if w.k == 'id' and re.fullmatch(r'D_[0-9A-Fa-f]{8}', w.s)]
                    if nm:
                        name = nm[0].s
                        isarr = any(w.s == '[' for w in sig_w)
                        ty = ''.join(w.s if w.k != 'ws' else ' ' for w in words[:words.index(nm[0])]).strip()
                        ty = re.sub(r'\bextern\b', '', ty).strip()
                        if ty.endswith('*') or 'GP<' in ty:
                            m = re.match(r'(.*?)\s*$', ty); ty = ty
                        s.dsyms[name] = (ty, isarr)
                        out.append(T('ws', ''))
                        i = j + 1
                        continue
            out.append(x); i += 1
        s.t = out
        s.dsyms_done = True

    # ---- pass 4: expressions inside selected function bodies ---------------------------------
    def funcs_in(s):
        """yield (name, body_start_index, body_end_index) for top-level function definitions"""
        t = s.t; n = len(t); i = 0; d = 0; res = []
        while i < n:
            x = t[i]
            if x.s == '{': d += 1
            elif x.s == '}': d -= 1
            elif d == 0 and x.k == 'id' and sig(t, i, 1) < n and t[sig(t, i, 1)].s == '(':
                # candidate: name ( ... ) [throw()] {
                j = sig(t, i, 1); pd = 0
                while j < n:
                    if t[j].s == '(': pd += 1
                    elif t[j].s == ')':
                        pd -= 1
                        if pd == 0: break
                    j += 1
                k = sig(t, j, 1)
                while k < n and t[k].k == 'id' and t[k].s in ('throw', 'const'):
                    k = sig(t, k, 1)
                    if k < n and t[k].s == '(':
                        pd = 0
                        while k < n:
                            if t[k].s == '(': pd += 1
                            elif t[k].s == ')':
                                pd -= 1
                                if pd == 0: break
                            k += 1
                        k = sig(t, k, 1)
                if k < n and t[k].s == '{' and x.s not in ('if', 'while', 'for', 'switch', 'sizeof'):
                    e = k; bd = 0
                    while e < n:
                        if t[e].s == '{': bd += 1
                        elif t[e].s == '}':
                            bd -= 1
                            if bd == 0: break
                        e += 1
                    res.append((x.s, i, k, e))
                    i = e + 1; continue
            i += 1
        return res

    def operand_end(s, i):
        """index just past the postfix expression starting at token i (primary + .x ->x [..] (..))"""
        t = s.t; n = len(t)
        def skip_group(j):
            o, c = t[j].s, {'(': ')', '[': ']'}[t[j].s]; d = 0
            while j < n:
                if t[j].s == o: d += 1
                elif t[j].s == c:
                    d -= 1
                    if d == 0: return j + 1
                j += 1
            return j
        j = i
        while j < n and t[j].k in ('ws', 'lc', 'bc', 'bs'): j += 1
        # prefix * (deref) allowed
        while j < n and t[j].s == '*': j = sig(t, j, 1)
        if t[j].s == '(': j = skip_group(j)
        else: j += 1
        while True:
            k = sig(t, j - 1, 1)
            if k >= n: break
            if t[k].s in ('.', '->'):
                m = sig(t, k, 1); j = m + 1; continue
            if t[k].s == '[': j = skip_group(k); continue
            if t[k].s == '(' and t[j - 1].k == 'id' : j = skip_group(k); continue
            break
        return j

    def expr_pass(s):
        funcs = s.funcs_in(); t = s.t
        if s.funcs: sel = [f for f in funcs if f[0] in s.funcs or f[0].startswith('~') is False and f[0] in s.funcs]
        else: sel = funcs
        # helper functions (static/inline, file local) are always converted
        sel_names = {f[0] for f in sel}
        helpers = [f for f in funcs if f[0] not in sel_names and s.is_helper(f)]
        for name, a, b, e in sel + helpers:
            s.expr_range(name, b, e)
        s.selected = sorted(sel_names)

    def is_helper(s, f):
        t = s.t; i = f[1] - 1
        while i >= 0 and t[i].s not in (';', '}', '{') and t[i].k != 'pp':
            if t[i].s in ('static', 'inline'): return True
            i -= 1
        return False

    def expr_range(s, name, b, e):
        t = s.t; i = b + 1
        localarrays = set(); locals_ = set()
        while i < e:
            x = t[i]
            # string literal
            if x.k == 'str': s.W('%s: string literal "%s" in converted body: if it reaches a GP<char> parameter it is a HOST pointer (needs a guest copy)' % (name, x.s[1:20]))
            # asm volatile("ei")
            if x.k == 'id' and x.s in ('asm', '__asm__', '__asm') :
                j = sig(t, i, 1)
                if t[j].k == 'id' and t[j].s == 'volatile': j = sig(t, j, 1)
                if t[j].s == '(' and t[sig(t, j, 1)].k == 'str' and t[sig(t, j, 1)].s.strip('"') == 'ei':
                    k = sig(t, j, 1); k = sig(t, k, 1)
                    for q in range(i, k + 1): t[q] = T('ws', '')
                    t[i] = T('id', 'gt4_ei()')
                    i = k + 1; continue
                else:
                    s.W('%s: inline asm other than ei kept as is' % name)
            if x.k == 'id' and x.s in LIBC and t[sig(t, i, 1)].s == '(' and t[sig(t, i, -1)].s not in ('.', '->'):
                x.s = 'gt4_' + x.s
            if x.k == 'id' and x.s == 'long' : s.W('%s: `long` is 64-bit in ee-gcc and 32-bit on ARM: check semantics' % name)
            if x.k == 'id' and x.s in ('s128', 'u128', '__int128'): s.W('%s: 128-bit type not supported on ARM' % name)
            # call through a function pointer member
            if x.k == 'id' and x.s in s.fnptr_members and t[sig(t, i, 1)].s == '(':
                s.W('%s: call through function-pointer member `%s`: needs dispatcher (not rewritten)' % (name, x.s))
            # unary &
            if x.s == '&' and t[sig(t, i, 1)].s != '&':
                p = sig(t, i, -1)
                if t[p].s in ('(', ',', '=', 'return', '?', ':', '!', '{', ';', '+', '-', '*', '==', '!=', '<', '>', '<=', '>=', '&&', '||', '[') or t[p].s in ('return',):
                    q = sig(t, i, 1)
                    # &function / &D_ symbol (data macros) : leave address-of-function alone
                    if t[q].k == 'id' and t[q].s.startswith('func_'):
                        pass
                    elif t[q].k == 'id' and re.fullmatch(r'D_[0-9A-Fa-f]{8}', t[q].s) and t[q].s in s.dsyms and s.dsyms[t[q].s][1]:
                        t[i] = T('ws', '')            # &array of a guest data symbol: the macro already is its guest address
                    else:
                        end = s.operand_end(q)
                        inner = ''.join(y.s for y in t[q:end])
                        for k in range(i, end): t[k] = T('ws', '')
                        t[i] = T('id', 'gt4_addr(%s)' % inner)
                        i = end; continue
            # pointer -> int casts:  ( u32 ) ident
            if x.s == '(':
                a = sig(t, i, 1)
                if t[a].k == 'id' and t[a].s in INTCAST:
                    b2 = sig(t, a, 1)
                    # allow "unsigned int"
                    if t[b2].k == 'id' and t[b2].s == 'int': b2 = sig(t, b2, 1)
                    if t[b2].s == ')':
                        c = sig(t, b2, 1)
                        if t[c].k == 'id':
                            end = s.operand_end(c)
                            last = [y for y in t[c:end] if y.k == 'id'][-1].s if any(y.k == 'id' for y in t[c:end]) else ''
                            if last in s.ptrnames and t[c].s not in ('sizeof',) and not (end < len(t) and t[sig(t, end - 1, 1)].s == '['):
                                chunk = ''.join(y.s for y in t[c:end])
                                if not chunk.endswith(']'):
                                    for k in range(c, end): t[k] = T('ws', '')
                                    t[c] = T('id', '(%s).addr()' % chunk)
                                    i = end; continue
            # local arrays
            if x.s == '[' :
                p = sig(t, i, -1)
                q = sig(t, i, 1)
                if t[p].k == 'id' and t[q].k == 'num' and t[sig(t, q, 1)].s == ']' and t[sig(t, p, -1)].k == 'id' and t[sig(t, p, -1)].s in s.types | {'unsigned', 'int'}:
                    s.W('%s: local array `%s[]` lives on the native stack: pass it on as gt4_addr(%s[0]) and note translated code cannot see it' % (name, t[p].s, t[p].s))
            if x.s == '&' and t[sig(t, i, -1)].k == 'id' and t[sig(t, i, -1)].s in s.types:
                s.W('%s: reference parameter/variable (`&`): holds a HOST address, not guest' % name)
            i += 1

    # ---- output -----------------------------------------------------------------------------
    def drop_libc_decls(s):
        """delete top-level prototypes of memcpy & co (gt4_guest.h provides GP versions)"""
        t = s.t; n = len(t); out = []; i = 0; stmt = []; d = 0
        for x in t:
            stmt.append(x)
            if x.s in '{(': d += 1 if x.s in '{(' else 0
            if x.s in '})': d -= 1
            if x.s == ';' and d == 0 or (x.k == 'pp'):
                txt = [y for y in stmt if y.k == 'id']
                if x.s == ';' and any(y.s in LIBC for y in txt) and '{' not in ''.join(y.s for y in stmt) and 'extern' in [y.s for y in txt]:
                    out.extend(y for y in stmt if y.k in ('ws', 'pp') and False)
                else: out.extend(stmt)
                stmt = []
        out.extend(stmt); s.t = out

    def run(s):
        s.drop_libc_decls()
        for i, x in enumerate(s.t):
            if x.k == 'id' and x.s == 'long' and s.t[sig(s.t, i, 1)].s != 'long' and s.t[sig(s.t, i, -1)].s != 'long':
                s.W('file uses `long`: 64-bit in ee-gcc (mips64 long) but 32-bit on ARM; typedefs like `unsigned long U64` change size and struct layout'); break
        s.collect(); s.types_pass(); s.collect(); s.fnptr_pass(); s.data_pass(); s.expr_pass()
        body = ''.join(x.s for x in s.t)
        hdr = ['#include "gt4_guest.h"']
        # guest data symbols: asm-labelled, GP-valued macro
        for name, (ty, isarr) in sorted(s.dsyms.items()):
            ty = ty or 'char'
            hdr.append('extern "C" char gt4_sym_%s[] __asm__("%s");' % (name, name))
            if isarr: hdr.append('#define %s (GP<%s>::from((gt4_u32)(unsigned long)gt4_sym_%s))' % (name, ty, name))
            else:     hdr.append('#define %s (*GP<%s>::from((gt4_u32)(unsigned long)gt4_sym_%s))' % (name, ty, name))
        # the includes of the original must follow gt4_guest.h; keep body as is
        return '\n'.join(hdr) + '\n' + body

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('inp'); ap.add_argument('-o'); ap.add_argument('--funcs', default='')
    ap.add_argument('--types', default=''); ap.add_argument('--report', action='store_true')
    a = ap.parse_args()
    src = open(a.inp, errors='replace').read()
    c = Conv(src, set(x for x in a.funcs.split(',') if x), [x for x in a.types.split(',') if x])
    out = c.run()
    if a.o: open(a.o, 'w').write(out)
    else: sys.stdout.write(out)
    seen = []
    for w in c.warn:
        if w not in seen: seen.append(w)
    for w in seen: sys.stderr.write('WARN ' + w + '\n')
    if a.report and a.o: open(a.o + '.warn', 'w').write('\n'.join(seen) + '\n')
main()
