"""Which PS2 functions have their return value ($v0) used by a caller. Output retuse.json: {addr: reason}."""
import re, json, bisect, sys
S = sys.argv[1]
A = json.load(open(S + '/arity/arity.json')); starts = sorted(int(k, 16) for k in A)
ins = []
for l in open(S + '/dis.txt'):
    m = re.match(r'\s+([0-9a-f]+):\s+(\S+)\s*(.*)$', l)
    if m: ins.append((int(m.group(1), 16), m.group(2), m.group(3)))
idx = {a: i for i, (a, _, _) in enumerate(ins)}
STORES = {'sb', 'sh', 'sw', 'sd', 'sq', 'swl', 'swr', 'sdl', 'sdr', 'swc1', 'sdc1', 'sqc2'}
BR = re.compile(r'^(b|j)')
def regs(ops): return re.findall(r'\$(\w+)', ops)
def reads_writes(op, ops):
    r = regs(ops)
    if op in STORES or BR.match(op) or op in ('mtc1', 'ctc1', 'mthi', 'mtlo', 'mult', 'multu', 'div', 'divu', 'mult1', 'div1', 'divu1', 'multu1', 'teq', 'tne', 'break', 'syscall', 'sync', 'cache', 'pref', 'nop'):
        if op in ('mtc1', 'ctc1'): return set(r[:1]), set()
        return set(r), set()
    if op in ('mfc1', 'cfc1'): return set(), set(r[:1])
    if not r: return set(), set()
    return set(r[1:]), {r[0]}
used = {}  # target -> reason
passthru = {}  # caller -> set of targets whose v0 it returns unchanged
def fn_of(a):
    i = bisect.bisect_right(starts, a) - 1
    return starts[i] if i >= 0 else None
for i, (a, op, ops) in enumerate(ins):
    if op != 'jal': continue
    m = re.match(r'0x([0-9a-f]+)', ops)
    if not m: continue
    t = int(m.group(1), 16)
    j = i + 2; res = None
    while j < len(ins) and j < i + 60:
        a2, op2, ops2 = ins[j]
        if op2 == 'jr' and '$ra' in ops2:
            res = 'pass'; break
        rd, wr = reads_writes(op2, ops2)
        if op2 == 'jalr' or op2 == 'jal':
            # the call's delay slot and argument set-up may read v0 (passing it on)
            if '2' in rd: res = 'used'
            break
        if '2' in rd or 'v0' in rd: res = 'used'; break
        if '2' in wr or 'v0' in wr: res = 'dead'; break
        if BR.match(op2): break
        j += 1
    if res == 'used': used.setdefault(t, 'read by %08x' % a)
    elif res == 'pass':
        c = fn_of(a)
        if c is not None: passthru.setdefault(c, set()).add(t)
# tail jumps (j T as the last instruction) also pass the value through
for i, (a, op, ops) in enumerate(ins):
    if op == 'j':
        m = re.match(r'0x([0-9a-f]+)', ops)
        if m:
            t = int(m.group(1), 16)
            if t in A or ('%08X' % t) in A:
                c = fn_of(a)
                if c is not None and fn_of(t) != c: passthru.setdefault(c, set()).add(t)
changed = True
while changed:
    changed = False
    for c, ts in passthru.items():
        if c in used:
            for t in ts:
                if t not in used: used[t] = 'returned by %08x' % c; changed = True
json.dump({'%08X' % k: v for k, v in used.items()}, open(S + '/retuse.json', 'w'), indent=0)
print(len(used), 'functions have a used return value;', len(passthru), 'functions pass a callee value through')
