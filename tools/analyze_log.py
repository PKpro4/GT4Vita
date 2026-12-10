#!/usr/bin/env python3
"""Digest a GT4 Vita log (ux0:data/gt4vita/log.txt) into <80 lines. Usage: analyze_log.py log.txt [crash.txt]"""
import re, sys
from collections import Counter, defaultdict

VU_KEYS = {"10A8": "6CD954479A2A5D0E"}  # PS2_VU_NATIVE_OFF keys known from vu_micro.cpp
N = r"(\d+(?:\.\d+)?)"

def read(p):
    try:
        with open(p, errors="replace") as f:
            return f.read().splitlines()
    except OSError as e:
        return None

def ints(s):
    return [int(x) for x in re.findall(r"\d+", s)]

def stat(vals):
    if not vals: return "-"
    v = sorted(vals)
    return "n=%d min %.1f med %.1f avg %.1f max %.1f" % (len(v), v[0], v[len(v)//2], sum(v)/len(v), v[-1])

def main():
    if len(sys.argv) < 2:
        print(__doc__); return 1
    lines = read(sys.argv[1])
    if lines is None:
        print("cannot read", sys.argv[1]); return 1
    out = []
    P = out.append
    P("== %s: %d lines" % (sys.argv[1], len(lines)))
    # ---- fps over time ([speed] frame N: ps2-web-recomp  X fps  CPU ..% GPU ..% idle emu .. vu .. gs ..  RAM .. audio ..)
    sp = []
    for l in lines:
        m = re.search(r"\[speed\] frame (\d+): .*?" + N + r" fps\s+CPU " + N + r"%\s+GPU " + N + r"%.*?RAM " + N + r" MB.*?free " + N + r" MB", l)
        if m: sp.append(tuple(float(x) for x in m.groups()))
    if sp:
        fp = [s[1] for s in sp]
        P("[fps] %d samples (5 s each), frames %d..%d; fps %s" % (len(sp), sp[0][0], sp[-1][0], stat(fp)))
        # scene guess: split into segments where fps level jumps >2x vs running median of previous
        segs, cur = [], [sp[0]]
        for s in sp[1:]:
            base = sum(x[1] for x in cur[-3:]) / len(cur[-3:])
            if base > 0 and (s[1] > base * 2 or s[1] < base / 2) and len(cur) >= 2:
                segs.append(cur); cur = [s]
            else: cur.append(s)
        segs.append(cur)
        for i, sg in enumerate(segs[:10]):
            P("  seg%d frames %d-%d (%d smp): fps avg %.1f min %.1f max %.1f, CPU %.0f%% GPU %.0f%% free %.0f MB" % (
                i, sg[0][0], sg[-1][0], len(sg), sum(x[1] for x in sg)/len(sg), min(x[1] for x in sg), max(x[1] for x in sg),
                sum(x[2] for x in sg)/len(sg), sum(x[3] for x in sg)/len(sg), sg[-1][5]))
        if len(segs) > 10: P("  (+%d more segments)" % (len(segs) - 10))
    else:
        P("[fps] no [speed] lines")
    # ---- render-debug
    tried = ok = cmp_ = bad = 0; why = Counter(); nrd = 0
    for l in lines:
        m = re.search(r"\[render-debug\] native draw: tried (\d+), succeeded (\d+); oracle compare.*?: (\d+) sampled, (\d+) differ.*?because: (.*)$", l)
        if m:
            nrd += 1; t, o, c, b = map(int, m.groups()[:4]); tried += t; ok += o; cmp_ += c; bad += b
            if m.group(5) != "nothing":
                for part in m.group(5).split("; "):
                    mm = re.match(r"(.*) (\d+)$", part)
                    if mm: why[mm.group(1)] += int(mm.group(2))
    if nrd:
        P("[render-debug] tried %d ok %d (%.1f%%); oracle %d sampled %d differ; fallbacks: %s" % (tried, ok, 100.0*ok/tried if tried else 0, cmp_, bad,
          ", ".join("%s %d" % kv for kv in why.most_common(5)) or "none"))
    # ---- render-shadow
    sh = defaultdict(int); nsh = 0
    for l in lines:
        m = re.search(r"\[render-shadow\] 27A8 chunks (\d+) \(no geometry kick (\d+), layout looks wrong (\d+), vertex count differs/clipped (\d+)\), vertices compared (\d+);(.*)$", l)
        if m:
            nsh += 1
            for k, v in zip(("chunks", "nokick", "layout", "countdiff", "verts"), m.groups()[:5]): sh[k] += int(v)
            for ax in "xyz":
                mm = re.search(r" %s (\d+)/(\d+)/(\d+)/(\d+) \((-?\d+)\)" % ax, m.group(6))
                if mm:
                    e, d1, d16, big, mx = map(int, mm.groups()); sh[ax+"e"] += e; sh[ax+"1"] += d1; sh[ax+"16"] += d16; sh[ax+"big"] += big; sh[ax+"max"] = max(sh[ax+"max"], mx)
            mm = re.search(r"ST exact (\d+) close (\d+) bad (\d+), colour words differing (\d+)", m.group(6))
            if mm: sh["stbad"] += int(mm.group(3)); sh["rgba"] += int(mm.group(4))
    if nsh:
        P("[render-shadow] chunks %d verts %d; nokick %d layout_bad %d countdiff %d; ST bad %d, colour differ %d" % (sh["chunks"], sh["verts"], sh["nokick"], sh["layout"], sh["countdiff"], sh["stbad"], sh["rgba"]))
        P("  x/y/z exact|off1|off<16|big(max): " + " ".join("%s %d|%d|%d|%d(%d)" % (a, sh[a+"e"], sh[a+"1"], sh[a+"16"], sh[a+"big"], sh[a+"max"]) for a in "xyz"))
    # ---- gpuxf
    gx = defaultdict(float); ngx = 0; gxoff = False; gxmis = 0
    for l in lines:
        m = re.search(r"\[render-gpuxf\] sampled calls (\d+): hit (\d+) \(.*?\) miss (\d+) fallback (\d+).*?MISMATCH cache (\d+) real (\d+), cache (\d+) entries ([\d.]+) MB", l)
        if m:
            ngx += 1
            for k, v in zip(("seen", "hit", "miss", "fb", "mc", "mr"), m.groups()[:6]): gx[k] += int(v)
            gx["ent"] = int(m.group(7)); gx["mb"] = float(m.group(8))
            if "SWITCHED OFF)" in l: gxoff = True
        if re.search(r"\[render-gpuxf\] (MISMATCH|HASH COLLISION)", l): gxmis += 1
        if "[render-gpuxf] SWITCHED OFF" in l: gxoff = True
    if ngx or gxmis:
        hm = gx["hit"] + gx["miss"]
        P("[gpuxf] sampled %d hit %d miss %d fallback %d -> hit%% %.1f; MISMATCH cache %d real %d (+%d detail lines); cache %d entries %.1f MB%s" % (
            gx["seen"], gx["hit"], gx["miss"], gx["fb"], 100*gx["hit"]/hm if hm else 0, gx["mc"], gx["mr"], gxmis, gx["ent"], gx["mb"], "; SWITCHED OFF" if gxoff else ""))
    # ---- gsdbg
    c = Counter(); lastd = {}
    for l in lines:
        if "[gsdbg]" not in l: continue
        for k in ("DIFFERED", "STALE", "MISMATCH"):
            if k in l: c[k] += 1
        m = re.search(r"IMG_MERGE: (\d+) pieces staged into (\d+) feeds \(([\d.]+) per feed\), ([\d.]+) MB", l)
        if m: lastd["img"] = m.groups()
        m = re.search(r"GPU_FENCE: (\d+) download waits ended at one scene \(([\d.]+) ms waiting\), (\d+) already done, (\d+) fell back", l)
        if m:
            for i, k in enumerate(("fscene", "fms", "fdone", "ffb")): c[k] += float(m.group(i+1))
        m = re.search(r"GPU_EPOCH_WAIT: (\d+) download waits avoided, (\d+) sampled checks.*?(\d+) STALE", l)
        if m:
            for i, k in enumerate(("eskip", "echk", "estale")): c[k] += int(m.group(i+1))
        # lines with nonzero DIFFERED counts
        for m in re.finditer(r"(\d+) DIFFERED", l):
            if int(m.group(1)): c["DIFFERED_nonzero_lines"] += 1; lastd.setdefault("difflines", l[:140])
        for m in re.finditer(r"(\d+) STALE", l):
            if int(m.group(1)): c["STALE_nonzero_lines"] += 1
    if c or lastd:
        P("[gsdbg] lines w/ DIFFERED>0: %d, STALE>0: %d; raw keyword lines DIFFERED %d STALE %d MISMATCH %d" % (
            c["DIFFERED_nonzero_lines"], c["STALE_nonzero_lines"], c["DIFFERED"], c["STALE"], c["MISMATCH"]))
        if "difflines" in lastd: P("  first DIFFERED: " + lastd["difflines"])
        if "img" in lastd: P("  IMG_MERGE (last): %s pieces -> %s feeds (%s/feed), %s MB" % lastd["img"])
        if c["fscene"] or c["fdone"] or c["ffb"]:
            P("  GPU_FENCE: %d waits ended at a scene (%.0f ms waiting), %d already done, %d fell back to glFinish" % (c["fscene"], c["fms"], c["fdone"], c["ffb"]))
        if c["eskip"] or c["echk"]:
            P("  GPU_EPOCH_WAIT: %d waits avoided, %d checks, %d STALE" % (c["eskip"], c["echk"], c["estale"]))
    # ---- speed2 / speed3
    s2 = [l for l in lines if "[speed2]" in l or "[speed3]" in l]
    if s2:
        keep = {}
        for l in s2:
            keep[re.sub(r"\d+", "#", l)[:40]] = l  # last line of each kind
        P("[speed2/3] last of each kind (%d lines total):" % len(s2))
        for l in list(keep.values())[:6]: P("  " + l[:170])
    # ---- VU timing
    vt = defaultdict(lambda: [0.0, 0]); vthread = defaultdict(float)
    for l in lines:
        if l.startswith("[vu] VU1 programs since last"):
            for m in re.finditer(r"entry ([0-9A-F]{4})( interpreted)? ([\d.]+) ms in (\d+) calls", l):
                k = m.group(1) + (" interp" if m.group(2) else ""); vt[k][0] += float(m.group(3)); vt[k][1] += int(m.group(4))
        elif l.startswith("[vu] VU1 thread ms since last"):
            for part in (l.split("): ", 1)[1] if "): " in l else "").split(", "):
                m = re.match(r"(.+) (\d+)$", part.strip())
                if m: vthread[m.group(1)] += int(m.group(2))
    if vt:
        top = sorted(vt.items(), key=lambda kv: -kv[1][0])[:8]
        P("[vu] top entries by own time (summed over report windows):")
        for k, (ms, n) in top:
            e = k.split()[0]
            P("  %-12s %7.0f ms %8d calls %6.0f us each%s" % (k, ms, n, ms*1e3/n if n else 0, ("  PS2_VU_NATIVE_OFF=" + VU_KEYS[e]) if e in VU_KEYS else ""))
    if vthread:
        P("[vu] VU1 thread ms: " + ", ".join("%s %d" % kv for kv in sorted(vthread.items(), key=lambda kv: -kv[1])[:6]))
    nat = [l for l in lines if l.startswith("[vu] hand-written VU1 programs so far")]
    if nat: P("  " + nat[-1][5:150])
    for tag in ("[vu-native] mismatch", "[vu-memo] MISMATCH", "[vu-check] key", "[jit] differs"):
        n = sum(1 for l in lines if l.startswith(tag))
        if n: P("  !! %s x%d" % (tag, n))
    # ---- draw stats
    ds = [l for l in lines if l.startswith("[hw] pixels shaded") or l.startswith("[hw] GPU time since") or l.startswith("[hw] draws on the CPU") or l.startswith("[hw] GL cache")]
    seen = set()
    for l in reversed(ds):
        k = l[:20]
        if k not in seen:
            seen.add(k); P("[draw] " + l[5:230])
    # ---- shader
    warm = {}
    builds = 0; ms_all = 0.0; failed = 0
    for l in lines:
        m = re.search(r"PS2_SHADER_WARM=([0-9A-Fa-f]{8}) \(took (\d+) ms", l)
        if m: warm[m.group(1).upper()] = int(m.group(2))
        m = re.match(r"\[hw\] shader \d+ built in (\d+) ms( FAILED)?", l)
        if m:
            builds += 1; ms_all += int(m.group(1)); failed += bool(m.group(2))
    if builds or warm:
        P("[shader] %d built, %.1f s compiling, %d FAILED; warm candidates (>1 s): %d" % (builds, ms_all/1e3, failed, len(warm)))
        if warm: P("  PS2_SHADER_WARM=" + ",".join(k for k, _ in sorted(warm.items(), key=lambda kv: -kv[1])[:12]))
    for l in lines:
        if l.startswith("[hw] PS2_SHADER_WARM:"): P("  " + l[5:150]); break
    # ---- warnings
    unk = [l for l in lines if "unknown option" in l]
    for l in unk[:5]: P("[WARN] " + l[:160])
    for tag in ("[hw] shader compile failed", "[hw] shader link failed", "[hw] out of GXM render targets", "[hw] no GLES2", "[hw] shaders did not build", "incomplete (", "[hw] texture cache capped"):
        n = [l for l in lines if tag in l]
        if n: P("[WARN] %s x%d, first: %s" % (tag, len(n), n[0][:120]))
    wd = [l for l in lines if l.startswith("[watchdog]")]
    if wd:
        P("[WATCHDOG] %d stalls; last: %s" % (len(wd), wd[-1][:230]))
        P("  first: " + wd[0][:230])
    # ---- crash
    crash = read(sys.argv[2]) if len(sys.argv) > 2 else None
    inlog = [i for i, l in enumerate(lines) if l.startswith("CRASH ")]
    src = crash if crash else (lines[inlog[0]:inlog[0]+5] if inlog else None)
    if src:
        txt = "\n".join(src)
        m = re.search(r"CRASH (.*?): pc ([0-9A-Fa-f]+) lr ([0-9A-Fa-f]+) sp ([0-9A-Fa-f]+) fault address ([0-9A-Fa-f]+) FSR ([0-9A-Fa-f]+)", txt)
        if m:
            P("[CRASH] %s pc %s lr %s sp %s fault addr %s FSR %s" % m.groups())
        m = re.search(r"guest EE pc ([0-9A-Fa-f]+), IOP pc ([0-9A-Fa-f]+)", txt)
        if m: P("  guest EE pc %s IOP pc %s" % m.groups())
        m = re.search(r"r0 \S+.*", txt)
        if m: P("  " + m.group(0)[:100])
        P("  (symbolize: arm-vita-eabi-addr2line -e <eboot.elf> pc lr; fault addr near 0 = null deref)")
        idx = inlog[0] if inlog else len(lines)  # no CRASH line in log: use the tail
        P("  last log lines before crash:")
        for l in lines[max(0, idx-6):idx][-6:]: P("    " + l[:150])
    elif crash is None and len(sys.argv) > 2:
        P("[crash] file not readable")
    else:
        tail = lines[-3:]
        P("[end] no crash; last lines:")
        for l in tail: P("    " + l[:150])
    print("\n".join(out[:79]))

if __name__ == "__main__":
    sys.exit(main())
