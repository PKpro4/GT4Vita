#!/usr/bin/env python3
"""build_vita2.py <decomp root> <out dir>   (env JOBS, ONLY=<file with relpaths>, FLAGS_EXTRA)
Compiles every src/ and nonmatching/ source with the Vita hardfp ARM GCC, like build_vita.py, plus:
  - rewrite.py: mechanical rewrite of a COPY (PS2 asm -> gt4_* portable calls, mode(TI) typedefs)
  - shim/gt4_ps2_shim.h force-included, shim/stdarg compat
  - a patched copy of include/stl/stl_alloc.h (adds 'typename') ahead on the include path
Upstream is never modified."""
import json, os, re, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE)
import rewrite as RW
ROOT, OUT = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
SDK = "/usr/local/vitasdk-hardfp/bin/arm-vita-eabi-"
OBJ = os.path.join(OUT, "obj"); SRC = os.path.join(OUT, "rewritten"); PATCH = os.path.join(OUT, "patched_stl")
for d in (OBJ, SRC, PATCH): os.makedirs(d, exist_ok=True)
# patched copies of the STL headers (gcc 2.96-era code vs modern two-phase lookup)
USING_RE = re.compile(r"#\s*ifdef\s+__STL_USE_NAMESPACES[ \t]*\n((?:[ \t]*using\s+_Base::[^\n]*\n)+)[ \t]*#\s*endif[^\n]*\n")
def patch_stl(name, t):
    t = USING_RE.sub(lambda m: m.group(1), t)          # unconditional 'using _Base::member;'
    if name == "stl_alloc.h":
        t = t.replace("template <bool __threads, int __inst>\n__default_alloc_template<__threads, __inst>::_Obj* __VOLATILE",
                      "template <bool __threads, int __inst>\ntypename __default_alloc_template<__threads, __inst>::_Obj* __VOLATILE")
    # friend operator== <> needs a prior template declaration in modern gcc: drop the friends, open _M_t
    t = re.sub(r"friend\s+bool\s+operator\s*(?:==|<)\s*__STL_NULL_TMPL_ARGS\s*\([^;]*;", "", t)
    if name in ("stl_map.h", "stl_set.h", "stl_multimap.h", "stl_multiset.h"):
        t = re.sub(r"(\n[ \t]*)(_Rep_type\s+_M_t;)", r"\1public: \2 private:", t)
    if name == "stl_vector.h":
        t = t.replace("  typedef typename _Base::allocator_type allocator_type;\n\n  _Vector_base(const allocator_type& __a)",
                      "  typedef typename _Base::allocator_type allocator_type;\n  using _Base::_M_start; using _Base::_M_finish; using _Base::_M_end_of_storage;\n  using _Base::_M_allocate; using _Base::_M_deallocate;\n\n  _Vector_base(const allocator_type& __a)")
    if name == "stl_tree.h":
        t = re.sub(r"(typedef typename _Base::allocator_type allocator_type;\s*\n)(\s*\n\s*_Rb_tree_base\()",
                   r"\1  using _Base::_M_header; using _Base::_M_get_node; using _Base::_M_put_node;\n\2", t)
    if name == "stl_list.h":
        t = re.sub(r"(?m)^(?!typename)(\w+<_Tp,\s*_Alloc>::\w+)(\s+\w+<)", r"typename \1\2", t)
        t = t.replace("  typedef typename _Base::allocator_type allocator_type;\n\n  _List_base(",
                      "  typedef typename _Base::allocator_type allocator_type;\n  using _Base::_M_node; using _Base::_M_get_node; using _Base::_M_put_node;\n\n  _List_base(")
    # OOM path used cerr/endl which are not always declared: trap instead (message is lost)
    t = t.replace('#   define __THROW_BAD_ALLOC cerr << "out of memory" << endl; exit(1)', '#   define __THROW_BAD_ALLOC __builtin_trap()')
    return t
for f in os.listdir(os.path.join(ROOT, "include/stl")):
    if f.endswith(".h"):
        t0 = open(os.path.join(ROOT, "include/stl", f), errors="replace").read()
        t1 = patch_stl(f, t0)
        if t1 != t0:
            os.makedirs(os.path.join(PATCH, "stl"), exist_ok=True)
            for dd in (PATCH, os.path.join(PATCH, "stl")): open(os.path.join(dd, f), "w").write(t1)
SHIM = os.path.join(HERE, "shim")
INC = ([os.path.join(os.environ["PRE"], "include")] if os.environ.get("PRE") else []) + [PATCH, os.path.join(HERE, "shim", "override"), os.path.join(ROOT, "port", "include"), os.path.join(ROOT, "include"),
       os.path.join(ROOT, "include", "stl"), os.path.join(ROOT, "include", "shim"), SHIM]
COMMON = ["-c", "-w", "-O0", "-g0", "-fno-builtin", "-fno-short-enums", "-Dasm=__asm__", "-DGT4_HOST",
          "-include", os.path.join(SHIM, "gt4_ps2_shim.h")] + [x for i in INC for x in ("-I", i)]
CF = ["-std=gnu89", "-fpermissive"]
CXF = ["-std=gnu++98", "-fpermissive", "-fno-exceptions", "-fno-rtti"]
EXTRA = os.environ.get("FLAGS_EXTRA", "").split()
def build(p):
    rel = os.path.relpath(p, ROOT)
    cp = os.path.join(SRC, rel); os.makedirs(os.path.dirname(cp), exist_ok=True)
    pre = os.path.join(os.environ["PRE"], rel) if os.environ.get("PRE") else None  # arity_fix.py output first
    open(cp, "w").write(RW.rewrite(open(pre if pre and os.path.exists(pre) else p, errors="replace").read()))
    o = os.path.join(OBJ, rel.replace(os.sep, "__").rsplit(".", 1)[0] + ".o")
    cpp = p.endswith(".cpp")
    cmd = [SDK + ("g++" if cpp else "gcc")] + COMMON + ["-I", os.path.dirname(p)] + (CXF if cpp else CF) + EXTRA + [cp, "-o", o]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, errors="replace", timeout=90)
    except subprocess.TimeoutExpired:
        return p, "timeout"
    if r.returncode != 0 and "exception handling disabled" in r.stderr:   # 3 sources use throw
        cmd = [c for c in cmd if c != "-fno-exceptions"] + ["-fexceptions"]
        r = subprocess.run(cmd, capture_output=True, text=True, errors="replace", timeout=90)
    ed = os.path.join(OUT, "err"); os.makedirs(ed, exist_ok=True)
    open(os.path.join(ed, os.path.basename(o)[:-2] + ".txt"), "w").write(r.stderr)
    if r.returncode == 0: return p, None
    first = next((l for l in r.stderr.splitlines() if "error" in l.lower()), "failed")
    return p, first.split("error:", 1)[-1].strip()[:200]
only = os.environ.get("ONLY")
if only: files = [os.path.join(ROOT, l.strip()) for l in open(only) if l.strip()]
else: files = [os.path.join(dp, f) for d in ("src", "nonmatching") for dp, _, fs in os.walk(os.path.join(ROOT, d)) for f in fs if f.endswith((".c", ".cpp"))]
with ThreadPoolExecutor(int(os.environ.get("JOBS", "10"))) as ex:
    res = list(ex.map(build, files))
failed = {os.path.relpath(p, ROOT): e for p, e in res if e}
json.dump(failed, open(os.path.join(OUT, "failed2.json"), "w"), indent=1)
subprocess.run([SDK + "gcc", "-c", "-O0", os.path.join(SHIM, "gt4_ps2_shim.c"), "-o", os.path.join(OBJ, "gt4_ps2_shim.o")])
print(f"{len(res) - len(failed)} of {len(res)} compiled; {len(failed)} failed")
