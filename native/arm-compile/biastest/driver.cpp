/* Synthetic-memory equivalence driver. Built twice from the same source:
 *   x86 -m32 + ORIGINAL decomp functions : guest address == host address (RAM mmap'ed at 0x100000, base 0)
 *   ARM (qemu-arm) + biased (GP<T>) functions : guest RAM mmap'ed at a different host address, base != 0
 * Both print one text line per check; the two outputs must be identical.  No libc: raw syscalls. */
typedef unsigned u32; typedef unsigned char u8;
#ifdef GT4_GUEST_BASE_FIXED
#define ARM_MAPFLAGS (0x22 | 0x10)   /* MAP_FIXED at the constant base */
#else
#define ARM_MAPFLAGS 0x22            /* the kernel picks: host != guest */
#endif
extern "C" {
char *gt4_guest_base;
#ifdef __arm__
static inline int sc6(int n, int a, int b, int c, int d, int e, int f) {
    register int r7 __asm__("r7") = n; register int r0 __asm__("r0") = a, r1 __asm__("r1") = b, r2 __asm__("r2") = c,
        r3 __asm__("r3") = d, r4 __asm__("r4") = e, r5 __asm__("r5") = f;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r7), "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5) : "memory"); return r0; }
#else
static inline int sc6(int n, int a, int b, int c, int d, int e, int f) {
    int r; __asm__ volatile("push %%ebp; movl %7, %%ebp; int $0x80; pop %%ebp" : "=a"(r) : "0"(n), "b"(a), "c"(b), "d"(c), "S"(d), "D"(e), "m"(f) : "memory"); return r; }
#endif
void *memcpy(void *d, const void *s, unsigned long n) { u8 *a = (u8 *)d; const u8 *b = (const u8 *)s; while (n--) *a++ = *b++; return d; }
void *memmove(void *d, const void *s, unsigned long n) { u8 *a = (u8 *)d; const u8 *b = (const u8 *)s;
    if (a < b) while (n--) *a++ = *b++; else { a += n; b += n; while (n--) *--a = *--b; } return d; }
void *memset(void *d, int c, unsigned long n) { u8 *a = (u8 *)d; while (n--) *a++ = (u8)c; return d; }
int memcmp(const void *x, const void *y, unsigned long n) { const u8 *a = (const u8 *)x, *b = (const u8 *)y; while (n--) { if (*a != *b) return *a < *b ? -1 : 1; a++; b++; } return 0; }
unsigned long strlen(const char *s) { unsigned long n = 0; while (s[n]) n++; return n; }
int strcmp(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return (u8)*a - (u8)*b; }
}
static void out(const char *s) { unsigned long n = strlen(s); sc6(4, 1, (int)(long)s, (int)n, 0, 0, 0); }
static void hex(u32 v) { char b[11]; b[0] = ' '; for (int i = 0; i < 8; i++) b[1 + i] = "0123456789abcdef"[(v >> (28 - 4 * i)) & 15]; b[9] = 0; out(b); }
static void nl() { out("\n"); }

#define RAM(a) ((u8 *)(gt4_guest_base + (a)))
static inline u32 R32(u32 a) { return *(u32 *)RAM(a); }
static inline void W32(u32 a, u32 v) { *(u32 *)RAM(a) = v; }
static inline void W8(u32 a, u32 v) { *RAM(a) = (u8)v; }
static const u32 G0 = 0x200000, GSZ = 0x80000;     /* test arena [G0, G0+GSZ) */
static const u32 DSYM = 0x203000;                  /* D_006CC598 (guest data symbol, set by --defsym) */
static u32 rs;
static u32 rnd() { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }
static u32 digest(u32 a, u32 n) { u32 h = 2166136261u; for (u32 i = 0; i < n; i++) h = (h ^ *RAM(a + i)) * 16777619u; return h; }
static u32 trace;
static void T(u32 v) { trace = (trace ^ v) * 16777619u + 0x9e37; }
static void fill() { for (u32 i = 0; i < GSZ; i += 4) W32(G0 + i, 0xDEAD0000u ^ rnd()); }

/* ---- callees: pure functions of guest memory, same source for both builds (args are guest addresses) ---- */
static u32 g_irq, g_id;
extern "C" {
int func_005C2A50(u32 a, u32 b, int pos, int n) { const char *x = (const char *)RAM(R32(a)), *y = (const char *)RAM(R32(b)); T(a); T(b); int c = strcmp(x, y); return c < 0 ? -1 : c > 0; }
int func_00449510(u32 self, u32 v, u32 o) { T(self); T(v); T(o); W8(o, v ^ 0x5a); return (int)((v >> 5) & 7) + 1; }
int func_005ADB90() { return (int)g_id; }
int func_005B72A8() { return (int)g_irq; }
int func_005ADB30(int id, int p) { T(id); T(p); return p * 3 + 1; }
int func_005ADBD0(int t) { T(t); return 0; }
u32 func_00575870(u32 h, u32 a, u32 b) { T(h); T(a); T(b); return (a >> 4) & 1 ? a : 0; }
int func_0057F260(u32 s) { return (int)strlen((const char *)RAM(s)); }
int func_00594470(u32 a, u32 b, int n) { return memcmp(RAM(a), RAM(b), n); }
void func_005769F0(u32 h) { T(h); }
void func_00576A28(u32 h) { T(h); }
/* functions under test */
u32 func_005F1CA0(u32 ret, u32 t, u32 k);
u32 func_00449440(u32 self, u32 buf, u32 out);   /* returns u8 (r0 low byte) */
int func_00576640(u32 o, int change);
void func_005758B0(u32 h, u32 b);
void func_00577AF0(u32 s);
int func_00572A68(u32 arg0);
void func_0056D698(u32 a, u32 b, u32 out, int n, int step, int length);
}

static void line(const char *name, int i, u32 r) { out(name); hex(i); hex(r); hex(trace); hex(digest(G0, GSZ)); nl(); }
#define N 400

static void t_find() {        /* map::find: random BST of strings */
    for (int it = 0; it < N; it++) {
        rs = 1000 + it; fill(); trace = 0;
        u32 tree = G0, hdr = G0 + 16, nn = 1 + rnd() % 24, nodes = G0 + 0x100, strs = G0 + 0x4000, root = 0, st = strs;
        u32 keys[40];
        for (u32 i = 0; i < nn; i++) {
            u32 nd = nodes + 32 * i; u32 len = 1 + rnd() % 6;
            for (u32 c = 0; c < len; c++) W8(st + c, 'a' + rnd() % 5);
            W8(st + len, 0);
            W32(nd, 0); W32(nd + 4, 0); W32(nd + 8, 0); W32(nd + 12, 0); W32(nd + 16, st); keys[i] = st; st += 16;
            if (!root) { root = nd; W32(nd + 4, hdr); }
            else { u32 c = root; for (;;) {
                    int cmp = strcmp((const char *)RAM(R32(c + 16)), (const char *)RAM(keys[i]));
                    u32 slot = c + (cmp < 0 ? 12 : 8);
                    if (R32(slot)) { c = R32(slot); continue; }
                    W32(slot, nd); W32(nd + 4, c); break; } }
        }
        W32(hdr, 0); W32(hdr + 4, root); W32(hdr + 8, 0); W32(hdr + 12, 0); W32(hdr + 16, 0);   /* header: parent = root */
        W32(tree, 0); W32(tree + 4, hdr);
        u32 ks = G0 + 0x6000; W32(ks, G0 + 0x6010); u32 len = 1 + rnd() % 6;
        for (u32 c = 0; c < len; c++) W8(G0 + 0x6010 + c, 'a' + rnd() % 5);
        W8(G0 + 0x6010 + len, 0);
        u32 ret = G0 + 0x7000;
        u32 r = func_005F1CA0(ret, tree, ks);
        line("find", it, r ^ R32(ret) ^ (r == ret ? 0 : 0xFFFF));
    }
}
static void t_spec() {
    for (int it = 0; it < N; it++) {
        rs = 2000 + it; fill(); trace = 0;
        u32 buf = G0 + 0x100, out = G0 + 0x1000, n = rnd() % 40;
        W8(buf, n); u32 r = func_00449440(0x1234 + it, buf, out);
        line("spec", it, r & 255);
    }
}
static void t_unlock() {
    for (int it = 0; it < N; it++) {
        rs = 3000 + it; fill(); trace = 0;
        u32 o = G0 + 0x40; g_id = 5 + rnd() % 3; g_irq = rnd() & 1;
        u32 nodes = G0 + 0x200, nn = rnd() % 5;
        for (u32 i = 0; i < nn; i++) { W32(nodes + 8 * i, i + 1 < nn ? nodes + 8 * (i + 1) : 0); W32(nodes + 8 * i + 4, 5 + rnd() % 3); }
        W32(o, nn ? nodes : 0); W32(o + 0x10, (nn && (rnd() & 1)) ? nodes + 8 * (rnd() % nn) : 0);
        W32(o + 0x18, 5 + rnd() % 3); W32(o + 0x1c, rnd() % 5); W32(o + 0x20, rnd() % 4); W32(o + 0x24, rnd() % 3);
        int r = func_00576640(o, rnd() & 1);
        line("unlock", it, (u32)r);
    }
}
static void t_heap() {
    for (int it = 0; it < N; it++) {
        rs = 4000 + it; fill(); trace = 0;
        u32 h = G0, nn = rnd() % 8, base = G0 + 0x1000;
        u32 addr[8]; for (u32 i = 0; i < nn; i++) addr[i] = base + 0x20 * (i * 2 + (rnd() & 1));
        for (u32 i = 0; i < nn; i++) { W32(addr[i], 16); W32(addr[i] + 4, i + 1 < nn ? addr[i + 1] : 0); }
        W32(h + 0x40, nn ? addr[0] : 0);
        u32 b = base + 0x20 * (rnd() % 20) + 0x10; W32(b, 16);
        func_005758B0(h, b); line("heap", it, b);
    }
}
static void t_path() {
    for (int it = 0; it < N; it++) {
        rs = 5000 + it; fill(); trace = 0;
        const char *pre = "cdrom"; for (int i = 0; i < 6; i++) W8(DSYM + i, pre[i]);
        u32 s = G0 + 0x100, len = rnd() % 20, q = s;
        const char *head = (rnd() % 4) ? "cdrom" : "cdrox"; for (int i = 0; i < 5; i++) W8(q++, head[i]);
        if (rnd() & 1) { W8(q++, 'x'); W8(q++, ':'); } else W8(q++, ':');
        for (u32 i = 0; i < len; i++) { u32 c = rnd() % 5; W8(q++, c == 0 ? '/' : c == 1 ? 'A' : 'a' + rnd() % 26); }
        if (rnd() % 4) { W8(q++, ';'); W8(q++, '1'); }
        W8(q, 0);
        func_00577AF0(s); line("path", it, (u32)strlen((const char *)RAM(s)));
    }
}
static void t_walk() {
    for (int it = 0; it < N; it++) {
        rs = 6000 + it; fill(); trace = 0;
        u32 a0 = G0 + 0x100, nodes = G0 + 0x1000, nn = 0;
        for (int slot = 0; slot < 16; slot++) {
            u32 cnt = (rnd() % 3 == 0) ? rnd() % 4 : 0, first = 0, prev = 0;
            for (u32 i = 0; i < cnt; i++) { u32 nd = nodes + 16 * nn++; W32(nd + 4, nd + (rnd() % 0x30)); W32(nd + 12, 0);
                if (prev) W32(prev + 12, nd); else first = nd; prev = nd; }
            W32(a0 + 0x48 - 4 * slot, first);
        }
        int r = func_00572A68(a0); line("walk", it, (u32)r);
    }
}
static void t_lerp() {
    for (int it = 0; it < N; it++) {
        rs = 7000 + it; fill(); trace = 0;
        u32 a = G0 + 0x100, b = G0 + 0x400, o = G0 + 0x800; int n = rnd() % 60, len = 1 + rnd() % 200, step = rnd() % len;
        func_0056D698(a, b, o, n, step, len); line("lerp", it, (u32)n);
    }
}
extern "C" int test_main() {
#ifdef __arm__
    char *m = (char *)(long)sc6(192, 0x40000000, 0x900000, 3, ARM_MAPFLAGS, -1, 0);       /* PROT_RW, MAP_PRIVATE|ANON; host != guest */
    gt4_guest_base = m;                                                              /* guest a -> m + a */
    if ((unsigned long)m < 0x1000) return 90;
#ifdef GT4_GUEST_BASE_FIXED
    if (m != (char *)(unsigned long)(GT4_GUEST_BASE_FIXED)) return 92;   /* fixed-base mode needs the arena exactly there */
#endif
#else
    char *m = (char *)(long)sc6(192, 0x100000, 0x900000, 3, 0x22 | 0x10, -1, 0);    /* MAP_FIXED at guest address */
    gt4_guest_base = 0; if (m != (char *)0x100000) return 91;
#endif
    t_find(); t_spec(); t_unlock(); t_heap(); t_path(); t_walk(); t_lerp();
    return 0;
}
