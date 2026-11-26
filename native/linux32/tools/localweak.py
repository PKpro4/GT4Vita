#!/usr/bin/env python3
"""ODR repair. Hundreds of decomp sources declare their own struct/class with a common name (Base, Elem, Obj, Str,
Container, Handle...). Modern g++ emits their inline members as WEAK symbols and the linker keeps ONE definition
for all objects, so a file can end up running another file's constructor (found: func_00327A80's Container
never set its vtable pointer). ee-gcc 2.96 compiled every file on its own.

Rule: a weak C++ function an object defines stays shared (weak, global) only if SOME object references it without
defining it (a class declared in one file and defined in another); every other one is made local to its object,
so each file keeps its own copy. State-based and idempotent: symbols localized by an earlier run that are now
referenced from elsewhere are made weak-global again. Weak data (vtables, typeinfo, guards) is left alone."""
import os, re, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
ROOT = os.environ["PORT_ROOT"]; OBJ = os.path.join(ROOT, "build", "port", "obj")
SKIP = ("_ZTV", "_ZTI", "_ZTS", "_ZGV", "_ZL", "_ZZ")
FILE_ADDR = re.compile(r"func_([0-9A-Fa-f]{8})\.o$")
def scan(o):
    out = subprocess.run(["nm", o], capture_output=True, text=True).stdout
    und, cand, strong = set(), {}, set()
    for l in out.splitlines():
        p = l.split()
        if len(p) == 3 and p[1] == "T": strong.add(p[2])
        if len(p) == 2 and p[0] == "U": und.add(p[1])
        elif len(p) == 3 and p[2].startswith("_Z") and not p[2].startswith(SKIP) and "_GLOBAL__N" not in p[2]:
            if p[1] in ("W", "t"): cand[p[2]] = p[1]
    # resolve.py finds a C++ method (typically an STL instantiation) in a func_ADDR.cpp by the OBJECT's name when
    # the object defines no function of that name: such an object must keep its weak methods visible
    m = FILE_ADDR.search(o)
    exempt = bool(re.search(r"__(structor|virtual|global)_\d+\.o$", o)) or bool(m) and not any(x.lower() in ("func_" + m.group(1).lower(), "ps2h_func_" + m.group(1).lower()) for x in strong)
    return o, und, cand, exempt
objs = [os.path.join(OBJ, f) for f in os.listdir(OBJ) if f.endswith(".o") and not f.startswith(("port__", "zz_"))]
with ThreadPoolExecutor(12) as ex:
    res = list(ex.map(scan, objs))
U = set()
for _, und, _, _ in res: U |= und
def apply(r):
    o, und, cand, exempt = r
    loc = [] if exempt else [s for s, t in cand.items() if t == "W" and s not in U]
    glob = [s for s, t in cand.items() if t == "t" and (exempt or s in U)]
    args = ["--localize-symbol=" + s for s in loc] + ["--globalize-symbol=" + s for s in glob] + ["--weaken-symbol=" + s for s in glob]
    if cand:
        # inline functions live in COMDAT groups; the linker keeps one group per name and drops the rest, which
        # would drop the section of a now-local symbol: dissolve the groups (weak symbols still merge by name)
        args.append("--remove-section=.group")
    if args: subprocess.run(["objcopy"] + args + [o], check=True)
    return len(loc), len(glob)
with ThreadPoolExecutor(12) as ex:
    n = list(ex.map(apply, res))
print(sum(a for a, _ in n), "weak functions made local;", sum(b for _, b in n), "restored to shared (weak) because other objects reference them")
