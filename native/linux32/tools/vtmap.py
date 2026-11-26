#!/usr/bin/env python3
"""For each host vtable the build needs (_ZTV<class> symbols resolve.py assigns to PS2 tables), ask g++ for the
Itanium vtable layout of the class (-fdump-lang-class) and map every Itanium slot to the PS2 slot (ee-gcc 2.96 has
ONE slot per virtual destructor, Itanium two). Writes build/port/vtmap.json {symbol: [ps2_slot per itanium slot]}.
"""
import json, os, re, subprocess, sys, tempfile, shutil
from concurrent.futures import ThreadPoolExecutor
ROOT = os.environ["PORT_ROOT"]; OUT = os.path.join(ROOT, "build", "port")
syms = json.load(open(os.path.join(OUT, "vtsyms.json")))  # [[symbol, ps2addr], ...]
# reuse the last result when the same symbols are wanted and no mapped source changed since
_prev = os.path.join(OUT, "vtmap.json")
if os.path.exists(_prev):
    try:
        old = json.load(open(_prev))
        srcs = {v["src"] for v in old["map"].values() if v}
        if old.get("syms") == sorted(s for s, _ in syms) and not old["bad"] and \
           all(os.path.getmtime(x) <= os.path.getmtime(_prev) for x in srcs):
            print(len(srcs), "classes mapped (cached);", 0, "unmapped: []"); sys.exit(0)
    except Exception:
        pass
def cls(sym):
    r = subprocess.run(["c++filt", sym], capture_output=True, text=True).stdout.strip()
    return r.replace("vtable for ", "")
names = {s: cls(s) for s, _ in syms}
want = set(names.values())
pat = re.compile(r"(?:struct|class)\s+(%s)\b[^;{]*\{" % "|".join(re.escape(n) for n in sorted(want, key=len, reverse=True)))
found = {}
for d in ("src", "nonmatching", "include"):
    for dp, _, fs in os.walk(os.path.join(ROOT, d)):
        for f in fs:
            if not f.endswith((".cpp", ".h", ".hpp")): continue
            p = os.path.join(dp, f)
            try: t = open(p, errors="replace").read()
            except Exception: continue
            if "virtual" not in t: continue
            for m in pat.finditer(t):
                found.setdefault(m.group(1), p)
INC = [os.path.join(ROOT, "port", "include"), os.path.join(ROOT, "include"), os.path.join(ROOT, "include", "stl"), os.path.join(ROOT, "include", "shim")]
FL = ["-m32", "-w", "-O0", "-fno-builtin", "-fno-pic", "-Dasm=__asm__", "-DGT4_HOST", "-std=gnu++98", "-fpermissive", "-fno-exceptions", "-fno-rtti"] + [x for i in INC for x in ("-I", i)]
def run(c):
    p = found.get(c)
    if not p: return c, None, "no source"
    if p.endswith((".h", ".hpp")):  # compile a wrapper
        wd = tempfile.mkdtemp(); w = os.path.join(wd, "w.cpp"); open(w, "w").write('#include "%s"\n' % p); p2 = w
    else:
        wd = tempfile.mkdtemp(); p2 = p
    r = subprocess.run(["g++"] + FL + ["-S", "-o", os.path.join(wd, "o.s"), "-fdump-lang-class", p2], cwd=wd, capture_output=True, text=True, errors="replace", timeout=120)
    dumps = [x for x in os.listdir(wd) if x.endswith(".class")]
    txt = open(os.path.join(wd, dumps[0]), errors="replace").read() if dumps else ""
    shutil.rmtree(wd, ignore_errors=True)
    return c, txt, p
def parse(txt, c):
    m = re.search(r"^Vtable for %s\n(.*?)\n\n" % re.escape(c), txt, re.M | re.S)
    if not m: return None
    ents = []
    for l in m.group(1).splitlines()[1:]:
        mm = re.match(r"\s*(\d+)\s+(.*)$", l)
        if mm: ents.append(mm.group(2))
    return ents
res = {}; bad = {}
with ThreadPoolExecutor(8) as ex:
    out = list(ex.map(run, sorted(want)))
for c, txt, p in out:
    if txt is None: bad[c] = p; continue
    ents = parse(txt, c)
    if not ents: bad[c] = "no vtable dump in " + p; continue
    # entries 0,1 = offset-to-top, typeinfo
    fn = ents[2:]; slots = []; ps2 = 0; i = 0
    while i < len(fn):
        e = fn[i]
        if "~" in e and i + 1 < len(fn) and fn[i + 1] == e: slots += [ps2, ps2]; i += 2
        else: slots.append(ps2); i += 1
        ps2 += 1
    res[c] = {"slots": slots, "n_ps2": ps2, "src": p, "names": fn}
mp = {s: res.get(names[s]) for s, _ in syms}
json.dump({"map": mp, "bad": bad, "syms": sorted(s for s, _ in syms)}, open(os.path.join(OUT, "vtmap.json"), "w"), indent=1)
print(len(res), "classes mapped;", len(bad), "unmapped:", list(bad.items())[:5])
