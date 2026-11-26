#!/usr/bin/env python3
"""Rewrite COPIES of the decomp's sources so every function takes, and every call passes, the
integer arguments the retail machine code really uses (see arity.py for why).

usage: arity_fix.py <decomp root> <arity.json> <out dir>

Writes <out dir>/rewritten/<path relative to the decomp root> for each changed file, and
<out dir>/report.json. The decomp itself is not touched.

What it does, per function G whose code reads integer argument registers $4-$7 (positions 0-3)
that its C does not declare (floats and $8-$11 are only reported: floats are rare, and $8-$11 are
also scratch registers, which makes them unreliable):
  * its definition gets the missing parameters (s32 a<j>);
  * every declaration of G in any file with fewer parameters gets the full list;
  * every call of G with fewer arguments gets the missing ones appended: the caller's own
    parameter at that position if the caller's machine code passes that register through
    unchanged at EVERY call of G (must-pass), else 0 and the site is reported ("leak": the
    register held some other value there; the C left the argument out).
A pure text rewrite (no parser): comments, strings and braces are skipped, calls are bare
identifiers inside function bodies. Anything it cannot place is counted in the report.
"""
import json, os, re, sys, collections

ROOT, ARITY, OUT = sys.argv[1], sys.argv[2], sys.argv[3]
arity = json.load(open(ARITY))
IDENT = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")


def scan(text):
    """-> list of (name, name_start, open_paren, close_paren, depth) for identifiers followed by '(',
    skipping comments/strings; extern "C" { is not a nesting level."""
    out = []
    i, n, depth = 0, len(text), 0
    prev = []  # last tokens, to spot extern "C" {
    stack = []
    while i < n:
        c = text[i]
        if c == "/" and text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
        elif c == "/" and text.startswith("/*", i):
            j = text.find("*/", i + 2)
            i = n if j < 0 else j + 2
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            prev.append("S")
            i = j + 1
        elif c == "{":
            if len(prev) >= 2 and prev[-1] == "S" and prev[-2] == "extern":
                stack.append(False)
            else:
                stack.append(True)
                depth += 1
            prev.append("{")
            i += 1
        elif c == "}":
            if stack and stack.pop():
                depth -= 1
            prev.append("}")
            i += 1
        elif c == "#" and (i == 0 or text[i - 1] == "\n"):  # preprocessor line (with continuations)
            j = i
            while True:
                j = text.find("\n", j)
                if j < 0:
                    j = n
                    break
                if text[j - 1] == "\\":
                    j += 1
                    continue
                break
            i = j
        elif c.isalpha() or c == "_":
            m = IDENT.match(text, i)
            name = m.group(0)
            j = m.end()
            k = j
            while k < n and text[k] in " \t\r\n":
                k += 1
            prev.append(name)
            if k < n and text[k] == "(":
                # matching close paren
                d, p = 0, k
                while p < n:
                    ch = text[p]
                    if ch == "(":
                        d += 1
                    elif ch == ")":
                        d -= 1
                        if d == 0:
                            break
                    elif ch in "\"'":
                        q = p + 1
                        while q < n and text[q] != ch:
                            q += 2 if text[q] == "\\" else 1
                        p = q
                    p += 1
                out.append((name, i, k, p, depth))
            i = j
        else:
            i += 1
        if len(prev) > 8:
            del prev[:4]
    return out


def split_args(s):
    depth, cur, out = 0, "", []
    for ch in s:
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        if ch == "," and depth == 0:
            out.append(cur)
            cur = ""
        else:
            cur += ch
    if cur.strip():
        out.append(cur)
    return [a.strip() for a in out]


def param_name(p):
    p = re.sub(r"\[[^\]]*\]", "", p)
    m = re.findall(r"[A-Za-z_][A-Za-z0-9_]*", p)
    if not m:
        return None
    # a lone type word ('s32', 'void') is unnamed
    if len(m) == 1:
        return None
    return m[-1] if m[-1] not in ("int", "char", "short", "long", "float", "double", "unsigned", "signed", "void", "const") else None


def is_fp(p):
    return bool(re.search(r"\b(float|double)\b", p)) and "*" not in p


# ---- name -> address
name2addr = {}
for line in open(os.path.join(ROOT, "config/symbol_addrs.txt"), errors="replace"):
    m = re.match(r"\s*(\S+)\s*=\s*0x([0-9A-Fa-f]+)\s*;.*type:func", line)
    if m:
        name2addr[m.group(1)] = m.group(2).upper().rjust(8, "0")


def addr_of(name):
    m = re.fullmatch(r"func_([0-9A-Fa-f]{8})", name)
    return m.group(1).upper() if m else name2addr.get(name)


HDR_DECLARED = set()  # functions whose prototype lives in a shared header: left alone


def need(a):
    """integer positions needed (0-3 only) and whether floats are involved."""
    if a in HDR_DECLARED:
        return 0, False
    v = arity.get(a)
    if not v:
        return 0, False
    ints = [r for r in v["int"] if r < 8]
    return (max(ints) - 3 if ints else 0), bool(v["fp"])


# ---- pass 1: sources, definitions
files = []
for sub in ("src", "nonmatching"):
    for dp, _, fs in os.walk(os.path.join(ROOT, sub)):
        for f in fs:
            if f.endswith((".c", ".cpp")):
                files.append(os.path.join(dp, f))
hdrs = []
for dp, _, fs in os.walk(os.path.join(ROOT, "include")):
    for f in fs:
        if f.endswith(".h") and "stl" not in dp:
            hdrs.append(os.path.join(dp, f))
files.sort()
texts, scans = {}, {}
defs = {}  # addr -> (declared params list)
for p in files:
    t = open(p, errors="replace").read()
    texts[p] = t
    sc = scan(t)
    scans[p] = sc
    for name, s, o, c, dep in sc:
        if dep == 0:
            a = addr_of(name)
            if a and re.match(r"\s*(const\s*)?\{", t[c + 1:c + 20]):
                ps = split_args(t[o + 1:c])
                if ps == ["void"]:
                    ps = []
                defs.setdefault(a, ps)
for p in sorted(hdrs):
    texts[p] = open(p, errors="replace").read()
    scans[p] = scan(texts[p])
files += sorted(hdrs)
for p in hdrs:
    for m_ in re.finditer(r"\bfunc_([0-9A-Fa-f]{8})\b", texts[p]):
        HDR_DECLARED.add(m_.group(1).upper())
    for name, s_, o_, c_, dep_ in scans[p]:
        a_ = addr_of(name)
        if a_ and dep_ == 0:
            HDR_DECLARED.add(a_)
changed = {}  # addr -> full param type list (strings)
rep = collections.Counter()
for a, ps in defs.items():
    ni, fp = need(a)
    if any("..." in x for x in ps):
        continue
    ints = [x for x in ps if not is_fp(x)]
    if len(ints) < ni:
        if fp:
            rep["skipped: function also takes float arguments"] += 1
            continue
        changed[a] = ps + ["int a%d" % j for j in range(len(ints), ni)]
# signature for any function with a known arity need, even when its definition is elsewhere:
sig_types = {}


PLAIN = set("s8 s16 s32 s64 u8 u16 u32 u64 u128 s128 int char short long unsigned signed float double void const".split())


def plain(p):
    """a parameter as a type that needs no other declaration: pointers become void *, known
    scalar types stay, anything else (a struct or typedef name) becomes s32."""
    if is_fp(p):
        return "double" if "double" in p else "float"
    if "*" in p or "[" in p:
        return "void *"
    words = re.findall(r"[A-Za-z_][A-Za-z0-9_]*", p)
    if len(words) > 1:
        words = words[:-1]  # drop the name
    if not (all(w in PLAIN for w in words) and words):
        return "int"
    m = {"s8": "signed char", "u8": "unsigned char", "s16": "short", "u16": "unsigned short", "s32": "int", "u32": "unsigned int", "s64": "long long", "u64": "unsigned long long"}
    return " ".join(m.get(w, w) for w in words)


def full_sig(a, in_file=None):
    """parameter list for a declaration of a: this file's own definition if it has one (types that
    file knows), else plain types from the extended definition."""
    if in_file and a in in_file:
        return in_file[a]
    base = changed.get(a) or defs.get(a)
    if base is None:
        ni, fp = need(a)
        return ["int"] * ni
    return [plain(x) for x in base]


def must_pass(F, G):
    v = arity.get(F)
    if not v:
        return None
    sets = [set(c[2]) for c in v["calls"] if c[1] == G]
    if not sets:
        return None
    m = sets[0]
    for s in sets[1:]:
        m &= s
    return m


# ---- pass 2: rewrite
outdir = os.path.join(OUT, "rewritten")
changed_files = 0
done_defs = set()
leaks = []
for p in files:
    t, sc = texts[p], scans[p]
    edits = []
    in_file = {}
    for name, s_, o_, c_, dep_ in sc:
        a_ = addr_of(name)
        if a_ and dep_ == 0 and re.match(r"\s*(const\s*)?\{", t[c_ + 1:c_ + 20]):
            ps_ = split_args(t[o_ + 1:c_])
            ps_ = [] if ps_ == ["void"] else ps_
            in_file[a_] = changed[a_] if a_ in changed else ps_
    # enclosing definitions: (addr, body_start, body_end, params)
    encl = []
    for name, s, o, c, dep in sc:
        if dep == 0 and re.match(r"\s*(const\s*)?\{", t[c + 1:c + 20]):
            a = addr_of(name)
            b0 = t.index("{", c)
            d_, q_ = 0, b0
            while q_ < len(t):  # end of the body (comments/strings containing braces are rare in decomp output)
                if t[q_] == "{": d_ += 1
                elif t[q_] == "}":
                    d_ -= 1
                    if d_ == 0: break
                q_ += 1
            encl.append((a, b0, o, c, name, q_))
    # body end of each definition: next definition's start or EOF (calls only appear in bodies)
    for name, s, o, c, dep in sc:
        a = addr_of(name)
        if not a:
            continue
        ni, fp = need(a)
        prevch = t[max(0, s - 2):s].replace(" ", "")
        if prevch.endswith((".", "->", "::")):
            continue
        args_txt = t[o + 1:c]
        given = split_args(args_txt)
        if given == ["void"]:
            given = []
        if dep == 0:
            after = t[c + 1:c + 40].lstrip()
            after = re.sub(r"^(throw\s*\(\s*\)\s*)", "", after)  # g++ writes `f(...) throw();`
            is_def = bool(re.match(r"(const\s*)?\{", after))
            if is_def and a in changed:
                if (p, a) not in done_defs:
                    done_defs.add((p, a))
                    edits.append((o + 1, c, ", ".join(changed[a])))
                    rep["definitions extended"] += 1
            elif not is_def and after.startswith(";") and any(True for _ in [0]):
                if "..." in args_txt or ni == 0:
                    continue
                ints = [x for x in given if not is_fp(x)]
                if len(ints) < ni and not fp:
                    edits.append((o + 1, c, ", ".join(full_sig(a, in_file)[:max(ni, len(given))])))
                    rep["declarations extended"] += 1
            continue
        # a call
        if fp or len(given) >= ni or ni == 0:
            continue
        F = None
        for fa, b0, fo, fc, fname, be in encl:
            if b0 < s < be:
                F = (fa, fname, fo, fc)
        if F is None:
            continue  # not inside a function body: a member declaration, not a call
        extra = []
        for j in range(len(given), ni):
            arg = "0"
            if F and F[0]:
                mp = must_pass(F[0], a)
                if mp is None:
                    rep["call sites with no matching call in the machine code"] += 1
                elif (4 + j) in mp:
                    own = F[0]
                    fps = split_args(t[F[2] + 1:F[3]])
                    if fps == ["void"]:
                        fps = []
                    fints = [x for x in fps if not is_fp(x)]
                    if j < len(fints):
                        nm = param_name(fints[j])
                        if nm:
                            arg = nm
                    elif own in changed and j < need(own)[0]:
                        arg = "a%d" % j
                    if arg == "0":
                        rep["pass-through not nameable"] += 1
                    else:
                        rep["pass-through arguments added"] += 1
                else:
                    rep["leaks (register set by other code, C left it out): 0 passed"] += 1
                    rep["  of which in src/ (matching code)" if os.path.relpath(p, ROOT).startswith("src") else "  of which in nonmatching/"] += 1
                    if len(leaks) < 60:
                        leaks.append([os.path.relpath(p, ROOT), F[1], name, 4 + j, t[s:c + 1][:100]])
            extra.append(arg)
        edits.append((c, c, (", " if given else "") + ", ".join(extra)))
        rep["calls extended"] += 1
    if edits:
        # drop duplicates / overlaps, apply from the end
        edits = sorted(set(edits), key=lambda e: (e[0], e[1]))
        outt, last = [], len(t)
        for s0, e0, new in reversed(edits):
            if e0 > last:
                continue
            t = t[:s0] + new + t[e0:]
            last = s0
        dest = os.path.join(outdir, os.path.relpath(p, ROOT))
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        open(dest, "w").write(t)
        changed_files += 1
rep["files changed"] = changed_files
rep["functions with extended definitions"] = len(changed)
json.dump(dict(rep), open(os.path.join(OUT, "report.json"), "w"), indent=1)
json.dump(leaks, open(os.path.join(OUT, "leaks.json"), "w"), indent=1)
for k, v in sorted(rep.items()):
    print("%8d  %s" % (v, k))
