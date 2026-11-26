#!/usr/bin/env python3
"""Constructors and destructors declared with an asm label, e.g.
       struct Manager { Manager() __asm__("func_00610A98"); };
ee-gcc 2.96 calls the label; modern g++ ignores asm labels on constructors/destructors and references the
mangled name (_ZN7ManagerC1Ev). Class names repeat across files (many different `Manager`s), so this cannot be
fixed globally: for each object, rename its UNDEFINED C1/C2/D0/D1/D2 references to the label its own source
gives. Idempotent; run after build_objects.py over all objects."""
import os, re, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
ROOT = os.environ.get("PORT_ROOT", os.getcwd())
OBJ = os.path.join(ROOT, "build", "port", "obj")
LAB = re.compile(r'(~?)\s*\b([A-Za-z_]\w*)\s*\(([^()]*)\)\s*(?:throw\s*\(\s*\)\s*)?__asm__\s*\(\s*"(func_[0-9A-Fa-f]{8})"\s*\)')
def norm_params(p):
    """'const Handle &h, void *p' -> ['constHandle&', 'void*'] (names dropped, spaces removed)"""
    p = p.strip()
    if p in ("", "void"): return []
    out = []
    for x in p.split(","):
        x = re.sub(r"=.*$", "", x).strip()
        x = re.sub(r"\b(?!const\b|volatile\b|unsigned\b|signed\b|int\b|char\b|short\b|long\b|float\b|double\b|void\b|bool\b)([A-Za-z_]\w*)\s*(\[[^\]]*\])?$",
                   lambda m: "" if re.search(r"[\w*&>]\s*$", x[:m.start()]) else m.group(0), x)
        out.append(canon(x))
    return out
def canon(x):
    x = re.sub(r"\s+", " ", x).strip()
    toks = re.findall(r"[A-Za-z_]\w*|[*&]", x)
    return " ".join(sorted(toks))
def demangled_params(sym):
    d = subprocess.run(["c++filt", sym], capture_output=True, text=True).stdout.strip()
    m = re.search(r"\((.*)\)$", d)
    if not m: return None
    q = m.group(1).strip()
    if q in ("", "void"): return []
    depth = 0; parts = []; cur = ""
    for ch in q:
        if ch == "<": depth += 1
        elif ch == ">": depth -= 1
        if ch == "," and depth == 0: parts.append(cur); cur = ""
        else: cur += ch
    parts.append(cur)
    return [canon(x) for x in parts]
def nparams(p):
    p = p.strip()
    return 0 if p in ("", "void") else p.count(",") + 1
def mangled_nparams(sym):
    rest = sym.split("E", 1)[1] if "E" in sym else ""
    if rest in ("", "v"): return 0
    # rough count of top-level parameter types
    n = 0; i = 0
    while i < len(rest):
        c = rest[i]
        if c in "PRKV": i += 1; continue
        if c.isdigit():
            m = re.match(r"\d+", rest[i:]); l = int(m.group(0)); i += len(m.group(0)) + l; n += 1; continue
        if c == "S":
            m = re.match(r"S[0-9A-Z]*_|S[a-z]", rest[i:]); i += len(m.group(0)) if m else 1; n += 1; continue
        if c == "N":
            d = 1; i += 1
            while i < len(rest) and rest[i] != "E":
                m = re.match(r"\d+", rest[i:])
                if m: i += len(m.group(0)) + int(m.group(0))
                else: i += 1
            i += 1; n += 1; continue
        i += 1; n += 1
    return n
def objname(rel):
    return os.path.join(OBJ, os.path.splitext(rel)[0].replace("/", "__") + ".o")
def one(rel):
    p = os.path.join(ROOT, rel)
    t = open(p, errors="replace").read()
    labels = {}
    for m in LAB.finditer(t):
        cls = m.group(2)
        # only constructors/destructors: the name must be a class declared in this file
        if not re.search(r"\b(?:struct|class)\s+" + re.escape(cls) + r"\b", t): continue
        labels.setdefault(cls, []).append((bool(m.group(1)), norm_params(m.group(3)), m.group(4)))
    if not labels: return rel, 0
    o = objname(rel)
    if not os.path.exists(o): return rel, 0
    und = subprocess.run(["nm", "-u", o], capture_output=True, text=True).stdout.split()
    ren = []
    for sy in und:
        m = re.match(r"_ZN(\d+)(\w+?)(C[12]|D[012])E", sy)
        if not m or len(m.group(2)) < int(m.group(1)): continue
        cls = m.group(2)[:int(m.group(1))]
        if cls not in labels: continue
        isd = m.group(3).startswith("D")
        c = [x for x in labels[cls] if x[0] == isd]
        if isd: c1 = c
        else:
            dp = demangled_params(sy)
            c1 = [x for x in c if x[1] == dp]
            if not c1 and dp is not None:
                c1 = [x for x in c if len(x[1]) == len(dp)]
                if len(c1) != 1: c1 = []
        targets = {x[2] for x in c1}
        if len(targets) == 1: ren.append((sy, targets.pop()))
    # one symbol per target (objcopy refuses two renames onto one name); the rest stay for resolve.py
    seen = set(); ren2 = []
    for sy, tg in ren:
        if tg in seen: continue
        seen.add(tg); ren2.append("--redefine-sym=%s=%s" % (sy, tg))
    ren = ren2
    if ren: subprocess.run(["objcopy"] + ren + [o], check=True)
    return rel, len(ren)
cands = []
for d in ("src", "nonmatching"):
    for dp, _, fs in os.walk(os.path.join(ROOT, d)):
        for f in fs:
            if f.endswith(".cpp"):
                p = os.path.join(dp, f)
                try:
                    if '__asm__("func_' in open(p, errors="replace").read(): cands.append(os.path.relpath(p, ROOT))
                except Exception: pass
with ThreadPoolExecutor(8) as ex:
    res = list(ex.map(one, cands))
print(sum(n for _, n in res), "constructor/destructor references renamed to their asm label in",
      sum(1 for _, n in res if n), "objects")
