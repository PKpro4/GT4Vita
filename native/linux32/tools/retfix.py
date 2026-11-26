#!/usr/bin/env python3
"""Functions the decomp declares `void` although a caller reads their return value ($v0) on the PS2: on the PS2
the value of the last call simply stays in $v0; on the host it is lost. Rewrite each such definition to return
int and its final call statement to `return call(...)`; the callee's declaration in that file becomes int too.
Usage: retfix.py <retuse.json> <source dirs...>   (edits in place; writes retfix_report.json next to retuse.json)"""
import json, os, re, sys
used = set(json.load(open(sys.argv[1])))
dirs = sys.argv[2:]
DEF = re.compile(r'^((?:extern\s+"C"\s+)?(?:static\s+)?)void(\s+)(func_([0-9A-Fa-f]{8}))\s*\(([^)]*)\)\s*\{', re.M)
done, skipped = [], []
for d in dirs:
    for dp, _, fs in os.walk(d):
        for f in fs:
            if not f.endswith(('.c', '.cpp')): continue
            p = os.path.join(dp, f)
            t = open(p, errors='replace').read()
            if 'void' not in t: continue
            out = t; changed = False
            for m in list(DEF.finditer(t)):
                if m.group(4).upper() not in used: continue
                # find the body
                start = m.end(); depth = 1; i = start
                while i < len(t) and depth:
                    if t[i] == '{': depth += 1
                    elif t[i] == '}': depth -= 1
                    i += 1
                body = t[start:i - 1]
                lm = re.search(r'(\n\s*)((\w+)\s*\(([^;]*)\))\s*;\s*$', body)
                if not lm or lm.group(3) in ('return', 'if', 'while', 'for', 'switch'):
                    skipped.append((p, m.group(3), 'body does not end in a call')); continue
                callee = lm.group(3)
                newbody = body[:lm.start()] + lm.group(1) + 'return ' + lm.group(2) + ';' + body[lm.end():]
                newbody = re.sub(r'\s*$', '\n', newbody)
                head = m.group(1) + 'int' + m.group(2) + t[m.start(3):m.end()]
                out = out.replace(t[m.start():i], head + newbody + '}', 1)
                # callee declared void in this file -> int
                out = re.sub(r'((?:extern\s+"C"\s+|extern\s+)?)void(\s+' + re.escape(callee) + r'\s*\()', r'\1int\2', out)
                # this function's own forward declarations in the file
                out = re.sub(r'((?:extern\s+"C"\s+|extern\s+)?)void(\s+' + re.escape(m.group(3)) + r'\s*\([^)]*\)\s*;)', r'\1int\2', out)
                changed = True; done.append((p, m.group(3), callee))
            if changed: open(p, 'w').write(out)
json.dump({'rewritten': done, 'skipped': skipped}, open(os.path.join(os.path.dirname(sys.argv[1]), 'retfix_report.json'), 'w'), indent=0)
print(len(done), 'definitions now return their last call;', len(skipped), 'skipped')
