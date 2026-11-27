#!/usr/bin/env python3
"""PS2 entry points for destructors (track B, with GCC_PS2_VTABLE=1).

The decomp declares destructors as `~Name() __asm__("func_ADDR")` and the game's vtables point at
func_ADDR, which ee-gcc 2.96 called as (this, flags): destroy, then operator delete if flags & 1.
GCC 15 ignores asm labels on destructors, so this appends to a source that defines such a
destructor (in the class body, or out of line as Name::~Name) a weak entry point under the label:

    void gt4vita_dtor_ADDR(Name *p, int flags) __asm__("func_ADDR") __attribute__((weak));
    void gt4vita_dtor_ADDR(Name *p, int flags) { p->Name::~Name(); if (flags & 1) ::operator delete(p); }

usage: dtor_entries.py SRC [OUT]   (OUT defaults to rewriting SRC; prints what it added)
Classes declared inside a namespace or another class are reported and skipped."""
import re, sys

DECL = re.compile(r'~\s*(\w+)\s*\(\s*(?:void)?\s*\)\s*(?:throw\s*\(\s*\)\s*)?(?:noexcept\s*)?__asm__\s*\(\s*"(func_[0-9A-Fa-f]{8})"\s*\)')

def enclosing(src, pos):
    """Names of the scopes (class/struct/namespace) open at pos, innermost last."""
    stack, i = [], 0
    head = re.compile(r'\b(class|struct|union|namespace)\s+(?:__attribute__\s*\(\(.*?\)\)\s*)?(\w+)[^;{]*\{')
    pending = {}
    for m in head.finditer(src, 0, pos):
        pending[m.end() - 1] = (m.group(1), m.group(2))
    depth_names = []
    for k in range(pos):
        c = src[k]
        if c == '{':
            depth_names.append(pending.get(k))
        elif c == '}' and depth_names:
            depth_names.pop()
    return [d for d in depth_names if d]

def entries(src):
    out, skipped = [], []
    for m in DECL.finditer(src):
        name, label = m.group(1), m.group(2)
        scopes = enclosing(src, m.start())
        if not scopes or scopes[-1][1] != name or len(scopes) > 1:
            skipped.append((name, label, '::'.join(s[1] for s in scopes)))
            continue
        after = src[m.end():m.end() + 200].lstrip()
        defined_inline = after.startswith('{')
        defined_out = re.search(r'\b' + name + r'\s*::\s*~\s*' + name + r'\s*\(', src) is not None
        if defined_inline or defined_out:
            out.append((name, label))
    return out, skipped

def main():
    path = sys.argv[1]
    dest = sys.argv[2] if len(sys.argv) > 2 else path
    src = open(path, encoding='utf-8', errors='replace').read()
    found, skipped = entries(src)
    seen, add = set(), []
    for name, label in found:
        if label in seen:
            continue
        seen.add(label)
        addr = label[5:]
        add.append(f'void gt4vita_dtor_{addr}({name} *p, int flags) __asm__("{label}") __attribute__((weak));\n'
                   f'void gt4vita_dtor_{addr}({name} *p, int flags) {{ p->{name}::~{name}(); if (flags & 1) ::operator delete(p); }}\n')
    if add:
        src += '\n/* GT4Vita (native/tools/dtor_entries.py): PS2 destructor entry points (this, flags). */\n' + ''.join(add)
    if add or dest != path:
        open(dest, 'w', encoding='utf-8').write(src)
    for name, label in found:
        print(f'entry {label} for ~{name}')
    for name, label, scope in skipped:
        print(f'skipped {label} for ~{name} (scope {scope or "none"})')

if __name__ == '__main__':
    main()
