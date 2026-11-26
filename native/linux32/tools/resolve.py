#!/usr/bin/env python3
"""Resolve the Windows link by PS2 address, as tools/build.py's link.ld does for the PS2 build.

Every symbol is mapped to a PS2 address: func_ADDR / D_ADDR by name, the rest through the PS2
linker script's PROVIDE table (build/port/ps2_link.ld, copied from WSL's build/full/link.ld), after
demangling (the host's C++ mangling differs from ee-gcc 2.96's, and one function is often declared
as C in one file and C++ in another). Then, for each symbol used but not defined:
  - an address some object defines a function for  -> alias to that function
  - a data address (>= DATA_START)                  -> absolute symbol at the PS2 address (the
    runtime loads the original data image there, so pointers in data stay valid)
  - anything else                                    -> a stub that logs its address once
Writes build/port/gen/resolve.ld (symbol assignments), stubs.c, thunks.c (PS2 address -> host
function, for the jmp thunks the runtime writes at every PS2 function address).

    python port/tools/resolve.py
"""
import collections, glob, json, os, re, subprocess
from concurrent.futures import ThreadPoolExecutor

ROOT = os.environ["PORT_ROOT"]
OUT = os.path.join(ROOT, "build", "port")
GEN = os.path.join(OUT, "gen")
TEXT_START, DATA_START = 0x00100000, 0x00617A80  # CORE.GT4: code below DATA_START, data/bss above
ADDR_RE = re.compile(r"\b(?:func|D)_([0-9A-Fa-f]{8})\b")


def provide_table():
    out = {}
    for line in open(os.path.join(OUT, "ps2_link.ld"), errors="replace"):
        m = re.match(r"PROVIDE\((\S+) = 0x([0-9a-fA-F]+)\);", line)
        if m:
            out[m.group(1)] = int(m.group(2), 16)
    return out


_NMC = {}
_NMC_PATH = None
def _nmc_load():
    global _NMC, _NMC_PATH
    if _NMC_PATH is None:
        _NMC_PATH = os.path.join(os.environ.get("PORT_ROOT", "."), "build", "port", "nmcache.json")
        try: _NMC = json.load(open(_NMC_PATH))
        except Exception: _NMC = {}
def nmc_save():
    if _NMC_PATH:
        json.dump(_NMC, open(_NMC_PATH, "w"))
def nm(o):
    """nm of one object, cached by (mtime, size): only changed objects are rescanned."""
    _nmc_load()
    st = os.stat(o); key = "%d:%d" % (st.st_mtime_ns, st.st_size)
    c = _NMC.get(o)
    if c and c[0] == key: return o, c[1], set(c[2])
    _, d, u = _nm_raw(o)
    _NMC[o] = [key, d, sorted(u)]
    return o, d, u
def _nm_raw(o):
    r = subprocess.run(["nm", "-P", o], capture_output=True, text=True, errors="replace")
    d, u = {}, set()
    for line in r.stdout.splitlines():
        p = line.split()
        if len(p) >= 2:
            if p[1] == "U":
                u.add(p[0])
            elif p[1] in "TW":  # functions (global or weak/COMDAT)
                d[p[0]] = p[1]
            elif p[1] in "DBRCG":
                d[p[0]] = "D"
    return o, d, u


def host_runtime_symbols():
    """Symbols defined by the 32-bit static glibc, libm, libstdc++, libgcc."""
    gccdir = subprocess.run(["gcc", "-m32", "-print-file-name=libgcc.a"], capture_output=True, text=True).stdout.strip()
    libs = ["/usr/lib32/libc.a", "/usr/lib32/libm.a", "/usr/lib32/libpthread.a", gccdir,
            gccdir.replace("libgcc.a", "libstdc++.a"), gccdir.replace("libgcc.a", "libgcc_eh.a")]
    out = set()
    for l in libs:
        if os.path.exists(l):
            r = subprocess.run(["nm", "-P", "--defined-only", l], capture_output=True, text=True, errors="replace")
            out |= {p.split()[0] for p in r.stdout.splitlines() if len(p.split()) >= 2 and p.split()[1] in "TDBRWVIi"}
    return out


def demangle(names):
    names = list(names)
    r = subprocess.run(["c++filt"], input="\n".join(names), capture_output=True,
                       text=True, errors="replace")
    return dict(zip(names, r.stdout.splitlines()))


def base(dm):
    """'GT4MC__X__load(int, void*)' -> 'GT4MC__X__load'; 'A::b(int)' -> 'A__b'."""
    s = dm.split("(", 1)[0].strip()
    s = re.sub(r"<.*>", "", s)
    return s.replace("::", "__").split(" ")[-1]


FUNC_RE = re.compile(r"\bfunc_([0-9A-Fa-f]{8})\b")


def address(raw, dm, provide):
    fm = FUNC_RE.findall(dm)
    if fm:  # a method named func_ADDR (in a class named after a data address): the method's address wins
        return int(fm[-1], 16)
    m = ADDR_RE.search(dm) or ADDR_RE.search(raw)
    if m:
        return int(m.group(1), 16)
    b = base(dm)
    if b in provide:
        return provide[b]
    b2 = b[1:] if b.startswith("_") else b
    return provide.get(b2)


def main():
    os.makedirs(GEN, exist_ok=True)
    provide = provide_table()
    objs = glob.glob(os.path.join(OUT, "obj", "*.o"))
    with ThreadPoolExecutor(12) as ex:
        res = list(ex.map(nm, objs))
    nmc_save()
    defined = {}
    for o, d, _ in res:
        for s, k in d.items():
            defined.setdefault(s, k)
    used = set().union(*(u for _, _, u in res))
    undefined = used - set(defined)
    dm = demangle(set(defined) | undefined | {x[5:] for x in defined if x.startswith("ps2h_")})
    def dmn(x): return dm.get(x[5:], x[5:]) if x.startswith("ps2h_") else dm.get(x, x)

    host_fn = {}  # PS2 address -> host function symbol (strong definitions first)
    for s, k in sorted(defined.items(), key=lambda kv: kv[1] != "T"):
        if k in "TW":
            a = address(s[5:] if s.startswith("ps2h_") else s, dmn(s), provide)
            if a is not None and TEXT_START <= a < DATA_START:
                host_fn.setdefault(a, s)

    # C++ methods/constructors defined in a func_ADDR.cpp: the object's own name carries the address
    file_fn = 0
    for o, d, _ in res:
        m = re.search(r"func_([0-9A-Fa-f]{8})\.o$", o)
        if not m:
            continue
        a = int(m.group(1), 16)
        if a in host_fn or not (TEXT_START <= a < DATA_START):
            continue
        cand = sorted((x for x, k in d.items() if k in "TW" and x.startswith("_Z")
                       and (address(x, dmn(x), provide) is None or address(x, dmn(x), provide) >= DATA_START)), key=lambda x: ("C1" not in x and "D1" not in x, x))
        if cand:
            host_fn[a] = cand[0]
            file_fn += 1
    # the same for objects named after a symbol_addrs.txt name (DirectivityMicrophone__structor_0.cpp defines a real
    # C++ constructor, which has no address in its own name): src__race__DirectivityMicrophone__<stem>.o
    stem_fn = 0
    for o, d, _ in res:
        parts = re.sub(r"\.o$", "", os.path.basename(o)).split("__")
        a = None
        for k in (2, 3, 1):
            if len(parts) >= k:
                a = provide.get("__".join(parts[-k:]))
                if a is not None: break
        if a is None or a in host_fn or not (TEXT_START <= a < DATA_START):
            continue
        cand = sorted((x for x, k in d.items() if k in "TW" and x.startswith("_Z")
                       and (address(x, dmn(x), provide) is None or address(x, dmn(x), provide) >= DATA_START)), key=lambda x: ("C1" not in x and "D1" not in x, x))
        if cand:
            host_fn[a] = cand[0]
            stem_fn += 1
    print("methods located by their symbol_addrs object name:", stem_fn)
    print("methods located by their file name:", file_fn)
    # constructors/destructors of classes named after a data address (D_00689D90) carry an asm label
    # (func_00575AE0) in the class declaration; callers in other files reference the C2/D2 variant by
    # its mangled name, which address() would wrongly take for the class's data address. Map them to the label.
    ctor_rx = re.compile(r"^_ZN\d+(\w+?)(C[12]|D[012])E")
    want = {}
    for sy in undefined:
        m = ctor_rx.match(sy)
        if m and re.fullmatch(r"D_[0-9A-Fa-f]{8}", m.group(1)[-10:]) and sy not in defined:
            want.setdefault(m.group(1)[-10:], set()).add(sy)
    labels = collections.defaultdict(list)  # class -> [(is_dtor, nparams, addr)]
    if want:
        lab_rx = re.compile(r"(~?)\s*(D_[0-9A-Fa-f]{8})\s*\(([^)]*)\)\s*__asm__\(\"func_([0-9A-Fa-f]{8})\"\)")
        for d in ("src", "nonmatching", "include"):
            for dp, _, fs in os.walk(os.path.join(ROOT, d)):
                for f in fs:
                    if not f.endswith((".cpp", ".h", ".hpp")):
                        continue
                    try:
                        t = open(os.path.join(dp, f), errors="replace").read()
                    except Exception:
                        continue
                    if "__asm__" not in t:
                        continue
                    for m in lab_rx.finditer(t):
                        if m.group(2) in want:
                            prm = m.group(3).strip()
                            n = 0 if prm in ("", "void") else prm.count(",") + 1
                            labels[m.group(2)].append((bool(m.group(1)), n, int(m.group(4), 16)))
    ctor_map = {}
    for cl, syms_ in want.items():
        for sy in syms_:
            isd = ctor_rx.match(sy).group(2).startswith("D")
            nparams = len(re.findall(r"[a-zA-Z]", sy.split("E", 1)[-1][1:])) if not isd else 0
            c = [x for x in labels.get(cl, []) if x[0] == isd]
            c1 = [x for x in c if x[1] == nparams] or c
            if c1 and c1[0][2] in host_fn:
                ctor_map[sy] = host_fn[c1[0][2]]
    print("constructor/destructor symbols mapped to their asm label:", len(ctor_map), "of", sum(len(v) for v in want.values()))
    crt = host_runtime_symbols()
    lines, stubs, kinds = [], {}, collections.Counter()
    vtabs = []
    for s in sorted(undefined):
        if s.startswith(("port_", "ps2_")):
            continue  # the runtime's own symbols (port/runtime/main.c, linked by link.py)
        if s in crt:
            kinds["provided by the host C library"] += 1
            continue  # memcpy, malloc, sprintf...: the host's own C library wins
        if s in ctor_map:
            lines.append(f"{s} = {ctor_map[s]};")
            kinds["ctor/dtor mapped to its asm label"] += 1
            continue
        a = address(s, dm.get(s, s), provide)
        if a is None:
            stubs[s] = None
            kinds["stub (no PS2 address known)"] += 1
        elif s.startswith('_ZTV') and a >= DATA_START:
            vtabs.append((s, a))  # host (Itanium) vtable filled from the PS2 one at start-up
            kinds["host vtable built from the PS2 table"] += 1
        elif a >= DATA_START or (s.startswith('D_') and a not in host_fn):  # D_ = data, even in the code segment's tail (.ctors etc.)
            lines.append(f"{s} = 0x{a:08x};")
            kinds["data at its PS2 address"] += 1
        elif a in host_fn:
            lines.append(f"{s} = {host_fn[a]};")
            kinds["alias to the host function at that address"] += 1
        else:
            stubs[s] = a
            kinds["stub (function with no host C)"] += 1

    json.dump([[s_, a_] for s_, a_ in vtabs], open(os.path.join(OUT, "vtsyms.json"), "w"))
    with open(os.path.join(GEN, "vtables.c"), "w", newline="\n") as f:
        f.write("/* generated by resolve.py: host (Itanium) vtables, filled at start-up from the PS2 tables */\n")
        for i, (s, a) in enumerate(vtabs):
            f.write(f'void *port_vt_{i}[2 + 160] __asm__("{s}");\n')
        f.write("const struct { void **host; unsigned ps2; const char *name; } port_vtabs[] = {\n")
        for i, (s, a) in enumerate(vtabs):
            f.write(f'  {{port_vt_{i}, 0x{a:08x}u, "{s}"}},\n')
        f.write("};\nconst unsigned port_vtab_count = sizeof port_vtabs / sizeof port_vtabs[0];\n")
    with open(os.path.join(GEN, "stubs.c"), "w", newline="\n") as f:
        f.write('/* generated by port/tools/resolve.py: functions with no host C yet */\n'
                'extern void port_stub_hit(unsigned addr, const char *name);\n')
        for i, (s, a) in enumerate(sorted(stubs.items())):
            f.write(f'int port_stub_{i}(void) {{ port_stub_hit(0x{a or 0:08x}u, "{s}"); return 0; }}\n')
            lines.append(f"{s} = port_stub_{i};")
    with open(os.path.join(GEN, "resolve.ld"), "w", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    with open(os.path.join(GEN, "thunks.c"), "w", newline="\n") as f:
        f.write("/* generated by port/tools/resolve.py: PS2 function address -> host function */\n")
        items = sorted(host_fn.items())
        for i, (a, s) in enumerate(items):
            f.write(f'extern char port_fn_{i}[] __asm__("{s}");\n')
        f.write("const struct { unsigned addr; void *fn; } port_thunks[] = {\n")
        for i, (a, s) in enumerate(items):
            f.write(f"  {{0x{a:08x}u, port_fn_{i}}},\n")
        f.write("};\nconst unsigned port_thunk_count = sizeof port_thunks / sizeof port_thunks[0];\n")
    # Every other known PS2 function start gets a logging thunk (port/runtime/missing.s), so a call
    # through a pointer to a function without host code is reported instead of running MIPS bytes.
    starts = set()
    fcsv = os.path.join(OUT, "ps2_functions.csv")
    if os.path.exists(fcsv):
        for line in open(fcsv):
            if line.startswith("0x"):
                starts.add(int(line.split(",")[0], 16))
    for line in open(os.path.join(ROOT, "config", "symbol_addrs.txt"), errors="replace"):
        m = re.match(r"\s*\S+\s*=\s*0x([0-9A-Fa-f]+)\s*;.*type:func", line)
        if m:
            starts.add(int(m.group(1), 16))
    missing = sorted(a for a in starts if TEXT_START <= a < DATA_START and a not in host_fn)
    with open(os.path.join(GEN, "missing.c"), "w", newline="\n") as f:
        f.write("/* generated by port/tools/resolve.py: PS2 functions with no host code */\n"
                "const unsigned port_missing[] = {\n")
        f.writelines(f"  0x{a:08x}u,\n" for a in missing)
        f.write("};\nconst unsigned port_missing_count = sizeof port_missing / sizeof port_missing[0];\n")
    kinds["PS2 function starts with no host code (logging thunk)"] = len(missing)
    json.dump({"kinds": kinds, "stubs": {s: (f"{a:08x}" if a else None) for s, a in stubs.items()}},
              open(os.path.join(OUT, "resolve.json"), "w"), indent=1)
    print(f"{len(objs)} objects, {len(host_fn)} PS2 functions with host C; undefined {len(undefined)}:")
    for k, n in kinds.most_common():
        print(f"  {n:6}  {k}")


if __name__ == "__main__":
    main()
