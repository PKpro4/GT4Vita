#!/usr/bin/env python3
"""Link build/port/gt4 (32-bit static Linux ELF). PS2 RAM is mmap'd at run time (runtime/main.c),
so no linker-script trick is needed; resolve.ld (symbol assignments) is given as an implicit script."""
import glob, os, subprocess, sys
ROOT = os.environ["PORT_ROOT"]
RT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "runtime")
OUT = os.path.join(ROOT, "build", "port"); GEN = os.path.join(OUT, "gen")

def cc(src, obj):
    r = subprocess.run(["gcc", "-m32", "-c", "-O0", "-g", "-fno-omit-frame-pointer", "-fno-pic", "-w", src, "-o", obj], capture_output=True, text=True)
    if r.returncode: sys.exit(f"{src}:\n{r.stderr}")
    return obj

rt = os.path.join(OUT, "rt"); os.makedirs(rt, exist_ok=True)
objs = [cc(os.path.join(RT, "main.c"), rt + "/main.o"), cc(os.path.join(GEN, "stubs.c"), rt + "/stubs.o"),
        cc(os.path.join(GEN, "thunks.c"), rt + "/thunks.o"), cc(os.path.join(GEN, "vtables.c"), rt + "/vtables.o"), cc(os.path.join(GEN, "missing.c"), rt + "/missing_table.o"),
        cc(os.path.join(RT, "missing.s"), rt + "/missing.o")]
objs += sorted(glob.glob(os.path.join(OUT, "obj", "*.o")))
rsp = os.path.join(OUT, "link.rsp")
open(rsp, "w").writelines('"' + o + '"\n' for o in objs)
exe = os.path.join(OUT, "gt4")
cmd = ["g++", "-m32", "-static", "-no-pie", "@" + rsp, os.path.join(GEN, "resolve.ld"), "-o", exe,
       "-Wl,--allow-multiple-definition", "-Wl,--no-gc-sections", "-lpthread", "-lm"]
r = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
text = r.stdout + r.stderr
open(os.path.join(OUT, "link.log"), "w").write(text)
errs = [l for l in text.splitlines() if "multiple definition" not in l and "first defined here" not in l]
print("\n".join(errs[:30]))
print("LINKED" if r.returncode == 0 and os.path.exists(exe) else f"link failed (exit {r.returncode})")
