#!/usr/bin/env python3
"""Game objects that define a symbol the host libc also defines (malloc, free, printf...) would
override glibc (then glibc's own start-up calls the game's malloc before PS2 RAM exists). Rename
those definitions to ps2h_<name> in the defining objects (objcopy --redefine-sym) so glibc wins
for every caller. Run before resolve.py (which strips the ps2h_ prefix when mapping to addresses)."""
import glob, os, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
ROOT = os.environ["PORT_ROOT"]; OUT = os.path.join(ROOT, "build", "port")
import resolve
crt = resolve.host_runtime_symbols()
def one(o):
    _, d, _ = resolve.nm(o)
    hit = sorted(s for s in d if s in crt)
    if hit:
        subprocess.run(["objcopy"] + [f"--redefine-sym={s}=ps2h_{s}" for s in hit] + [o], check=True)
    return o, hit
with ThreadPoolExecutor(12) as ex:
    res = [r for r in ex.map(one, glob.glob(os.path.join(OUT, "obj", "*.o"))) if r[1]]
for o, h in res: print(os.path.basename(o), h)
print(len(res), "objects renamed")
resolve.nmc_save()
