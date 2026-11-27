#!/usr/bin/env python3
"""Compares GCC_PS2_VPTR_REPORT lines (err/*.txt of a build_vita2.py run) with retail_vptr.py.
usage: compare_vptr.py <build out dir> <retail_vptr.txt>"""
import glob, os, re, sys
from collections import Counter, defaultdict
out, retail_file = sys.argv[1], sys.argv[2]
retail = {}
for line in open(retail_file):
    p = line.split()
    retail[p[0]] = int(p[1])
host = defaultdict(Counter)
for f in glob.glob(os.path.join(out, 'err', '*.txt')):
    for m in re.finditer(r'PS2 vptr: (.+?) at (\d+)', open(f, errors='replace').read()):
        name = re.sub(r'<.*', '', m.group(1)).replace('::', '__').replace('(anonymous namespace)', 'anonymous_namespace')
        host[name][int(m.group(2))] += 1
same = differ = 0
bad = []
for cls, k in sorted(retail.items()):
    if cls not in host: continue
    offs = host[cls]
    if k in offs and len(offs) == 1: same += 1
    else:
        differ += 1
        bad.append((cls, k, dict(offs)))
print(f'classes in retail: {len(retail)}, seen by the compiler: {same + differ}; same vptr offset: {same}; different: {differ}')
for b in bad[:60]: print('  ', b[0], 'retail', b[1], 'compiler', b[2])
