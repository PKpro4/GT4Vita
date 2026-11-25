#!/usr/bin/env python3
"""Regenerate build/port/{asm_funcs.json,ps2_functions.csv,ps2_link.ld} without the PS2 toolchain.
asm_funcs.json : address, syscall number (from `addiu v1,zero,N ; syscall` in the owner's core.elf), note
ps2_functions.csv: every func start of config/symbol_addrs.txt + asm_functions.txt
ps2_link.ld    : PROVIDE(name = addr) for every name tools/symbols.py knows (what build.py's link.ld has)
usage: PORT_ROOT=work GT4_ELF=~/GT4Vita/engine/games/gt4/core.elf gen_inputs.py"""
import os, re, sys, json, struct
ROOT = os.environ["PORT_ROOT"]
OUT = os.path.join(ROOT, "build", "port"); os.makedirs(OUT, exist_ok=True)
elf = open(os.path.expanduser(os.environ.get("GT4_ELF", "~/GT4Vita/engine/games/gt4/core.elf")), "rb").read()
phoff, phes, phn = struct.unpack_from("<I", elf, 28)[0], struct.unpack_from("<H", elf, 42)[0], struct.unpack_from("<H", elf, 44)[0]
segs = []
for i in range(phn):
    t, off, va, pa, fs, ms = struct.unpack_from("<6I", elf, phoff + i * phes)
    if t == 1: segs.append((va, off, fs))
def word(a):
    for va, off, fs in segs:
        if va <= a < va + fs: return struct.unpack_from("<I", elf, off + a - va)[0]
funcs = []
for line in open(os.path.join(ROOT, "config", "asm_functions.txt")):
    m = re.match(r"([0-9a-fA-F]{8})\s*(.*)", line)
    if not m: continue
    a = int(m.group(1), 16); sysno = None
    for k in range(0, 3):  # li v1,N (addiu $3,$0,imm) followed by syscall within 2 words
        w, w2 = word(a + 4 * k), word(a + 4 * k + 4)
        if w is not None and (w >> 16) == 0x2403 and w2 == 0x0000000C:
            sysno = struct.unpack("<h", struct.pack("<H", w & 0xFFFF))[0]; break
    funcs.append({"addr": m.group(1).lower(), "syscall": sysno, "name": m.group(2).strip()})
json.dump(funcs, open(os.path.join(OUT, "asm_funcs.json"), "w"), indent=0)
print(len(funcs), "asm functions,", sum(f["syscall"] is not None for f in funcs), "kernel-call stubs")
sys.path.insert(0, os.path.join(ROOT, "tools"))
import symbols
t = symbols._load()
starts = set(int(f["addr"], 16) for f in funcs)
for line in open(os.path.join(ROOT, "config", "symbol_addrs.txt"), errors="replace"):
    m = re.match(r"\s*\S+\s*=\s*0x([0-9A-Fa-f]+)\s*;.*type:func", line)
    if m: starts.add(int(m.group(1), 16))
with open(os.path.join(OUT, "ps2_functions.csv"), "w") as f:
    f.write("addr\n"); f.writelines(f"0x{a:08x},\n" for a in sorted(starts))
n = 0
with open(os.path.join(OUT, "ps2_link.ld"), "w") as f:
    for name, (addr, kind) in sorted(t.names.items()):
        q = f'"{name}"' if re.search(r"[^\w]", name) else name
        f.write(f"PROVIDE({q} = 0x{addr:08x});\n"); n += 1
print(len(starts), "function starts,", n, "provided names")
