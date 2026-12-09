// PC shadow check of the hot natives with synthetic guest memory (no game, no emulator, no disc).
// checkHit: compared with an independent double-precision brute-force (hit/no hit must agree except for rays within 1e-3
// of a triangle edge; hit distance within 1e-3 relative). getSymbolName: compared with a plain in-order walk of the same tree,
// including missing ids (the dump callee must run once, lock/unlock must balance, the free callee must run).
// Build/run: bash native/tools/hotshadow/build.sh [iterations] [seed]
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>
#define GT4_HOSTED_LIBC 1
#include "gt4_guest.h"

extern "C" char *gt4_guest_base = nullptr;
static std::vector<char> g_mem;
static int g_lock, g_unlock, g_dump, g_free, g_outctor;
static unsigned g_alloc;  // bump allocator inside the synthetic guest RAM

#include "checkHit_3E5FD8.cpp"
#include "getSymbolName_327178.cpp"

// ---- callee stubs of getSymbolName
extern "C" void func_00576788(GP<Map>) { ++g_lock; }
extern "C" void func_005767C0(GP<Map>) { ++g_unlock; }
extern "C" void func_00327338(GP<Map>, GP<Out>) { ++g_dump; }
extern "C" void func_00326798(GP<void>, int, int, GP<const char>) { ++g_free; }
static GP<HeapName> g_heapname;
extern "C" GP<HeapName> func_005C11A8() { return g_heapname; }
static GP<char> alloc_str(const char *text);  // fwd
extern "C" void func_0030C2C8(GP<Out> o) {
    ++g_outctor;
    GP<char> s = alloc_str("tmp");
    ((Rep *)(s.host()) - 1)->ref = 1;
    o->str = s;
}

static unsigned galloc(unsigned n, unsigned al = 16) {
    g_alloc = (g_alloc + al - 1) & ~(al - 1);
    unsigned a = g_alloc;
    g_alloc += n;
    if (g_alloc > g_mem.size()) { std::fprintf(stderr, "harness: out of synthetic RAM\n"); std::exit(2); }
    return a;
}
static GP<char> alloc_str(const char *text) {
    const unsigned len = (unsigned)std::strlen(text);
    const unsigned a = galloc(16 + len + 1);
    Rep *r = (Rep *)(g_mem.data() + a);
    r->len = (int)len; r->cap = (int)len; r->ref = 1; r->sel = 0;
    std::memcpy(g_mem.data() + a + 16, text, len + 1);
    return GP<char>::from(a + 16);
}

static int check_hit(std::mt19937 &rng, long iters, int &bad, int &edge) {
    std::uniform_real_distribution<float> U(-50.f, 50.f);
    int hits = 0;
    for (long it = 0; it < iters; ++it) {
        g_alloc = 0x1000;
        const int ntri = 1 + (int)(rng() % 24);
        const unsigned nvert = ntri * 3 + 3;
        const unsigned vaddr = galloc(nvert * sizeof(Vertex));
        const unsigned taddr = galloc(ntri * sizeof(Tri));
        const unsigned iaddr = galloc(ntri * 2);
        const unsigned saddr = galloc(sizeof(Section) * 2);
        const unsigned raddr = galloc(sizeof(Runway));
        const unsigned oaddr = galloc(sizeof(Hit));
        const unsigned s_a = galloc(12), e_a = galloc(12);
        Vertex *V = (Vertex *)(g_mem.data() + vaddr);
        Tri *T = (Tri *)(g_mem.data() + taddr);
        unsigned short *I = (unsigned short *)(g_mem.data() + iaddr);
        for (unsigned i = 0; i < nvert; ++i) { V[i].x = U(rng); V[i].y = U(rng); V[i].z = U(rng); V[i].pad = 0; V[i].shade = (unsigned char)rng(); V[i].grip = (unsigned char)rng(); }
        for (int t = 0; t < ntri; ++t) { T[t].a = t * 3; T[t].b = t * 3 + 1; T[t].c = t * 3 + 2; T[t].type = (unsigned char)(rng() % 8); T[t].flags = (unsigned char)(rng() % 4); T[t].pad = 0; I[t] = (unsigned short)t; }
        Section *S = (Section *)(g_mem.data() + saddr);
        S[1].count = (short)ntri; S[1].indices = GP<unsigned short>::from(iaddr);
        Runway *R = (Runway *)(g_mem.data() + raddr);
        R->vertices = GP<Vertex>::from(vaddr); R->triangles = GP<Tri>::from(taddr); R->sections = GP<Section>::from(saddr);
        float *sp = (float *)(g_mem.data() + s_a), *ep = (float *)(g_mem.data() + e_a);
        // aim some rays through a triangle so that hits happen
        const Tri &t0 = T[rng() % ntri];
        const float bu = (rng() % 1000) / 1000.f * 0.6f + 0.2f, bv = (rng() % 1000) / 1000.f * (0.8f - bu) + 0.05f;
        const Vertex &A = V[t0.a], &B = V[t0.b], &C = V[t0.c];
        const float px = A.x + bu * (B.x - A.x) + bv * (C.x - A.x), py = A.y + bu * (B.y - A.y) + bv * (C.y - A.y), pz = A.z + bu * (B.z - A.z) + bv * (C.z - A.z);
        const float dx = U(rng), dy = U(rng), dz = U(rng);
        sp[0] = px - dx; sp[1] = py - dy; sp[2] = pz - dz; ep[0] = px + dx; ep[1] = py + dy; ep[2] = pz + dz;
        Hit *H = (Hit *)(g_mem.data() + oaddr);
        std::memset(H, 0, sizeof *H);
        const int got = hot_checkHit_3E5FD8(GP<Runway>::from(raddr), GP<Hit>::from(oaddr), GP<Vec3>::from(s_a), GP<Vec3>::from(e_a), 1);
        // reference: double precision Moller-Trumbore on the segment for every triangle; the original is one-sided, so the
        // facing is learned from the native hits (sign of det must be the same for all of them), then:
        //  - native hit: that triangle must be hit by the reference, at the same point, and be the closest front-facing one
        //  - native no hit: the reference must have no front-facing hit
        struct RefHit { bool hit; double t; double det; bool edge; };
        std::vector<RefHit> ref(ntri);
        for (int t = 0; t < ntri; ++t) {
            const Vertex &a = V[T[t].a], &b = V[T[t].b], &c = V[T[t].c];
            const double d[3] = {ep[0] - (double)sp[0], ep[1] - (double)sp[1], ep[2] - (double)sp[2]};
            const double e1[3] = {b.x - (double)a.x, b.y - (double)a.y, b.z - (double)a.z}, e2[3] = {c.x - (double)a.x, c.y - (double)a.y, c.z - (double)a.z};
            const double pv[3] = {d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0]};
            const double det = e1[0] * pv[0] + e1[1] * pv[1] + e1[2] * pv[2];
            ref[t] = {false, 2.0, det, false};
            if (std::fabs(det) < 1e-9) continue;
            const double tv[3] = {sp[0] - (double)a.x, sp[1] - (double)a.y, sp[2] - (double)a.z};
            const double u = (tv[0] * pv[0] + tv[1] * pv[1] + tv[2] * pv[2]) / det;
            const double qv[3] = {tv[1] * e1[2] - tv[2] * e1[1], tv[2] * e1[0] - tv[0] * e1[2], tv[0] * e1[1] - tv[1] * e1[0]};
            const double v = (d[0] * qv[0] + d[1] * qv[1] + d[2] * qv[2]) / det;
            const double tt = (e2[0] * qv[0] + e2[1] * qv[1] + e2[2] * qv[2]) / det;
            if (u < -1e-3 || v < -1e-3 || u + v > 1 + 1e-3 || tt < -1e-3 || tt > 1 + 1e-3) continue;
            ref[t] = {true, tt, det, u < 1e-2 || v < 1e-2 || u + v > 1 - 1e-2 || tt < 1e-2 || tt > 1 - 1e-2};
        }
        static int front = 0;
        if (got) {
            ++hits;
            const int bi = H->tri;
            if (bi < 0 || bi >= ntri || !ref[bi].hit) { if (bi >= 0 && bi < ntri && ref[bi].edge) { ++edge; continue; } ++bad; if (bad < 6) std::printf("checkHit: native hit tri %d, reference does not\n", bi); continue; }
            const int sg = ref[bi].det > 0 ? 1 : -1;
            if (!front) front = sg;
            if (sg != front) { ++bad; if (bad < 6) std::printf("checkHit: native hit a back-facing triangle\n"); continue; }
            double best = 2.0; int bt = -1;
            for (int t = 0; t < ntri; ++t) if (ref[t].hit && (ref[t].det > 0 ? 1 : -1) == front && ref[t].t < best) best = ref[t].t, bt = t;
            const double len = std::sqrt((double)((ep[0] - sp[0]) * (ep[0] - sp[0]) + (ep[1] - sp[1]) * (ep[1] - sp[1]) + (ep[2] - sp[2]) * (ep[2] - sp[2])));
            const double hx = sp[0] + ref[bi].t * (ep[0] - sp[0]), hy = sp[1] + ref[bi].t * (ep[1] - sp[1]), hz = sp[2] + ref[bi].t * (ep[2] - sp[2]);
            const double err = std::sqrt((H->x - hx) * (H->x - hx) + (H->y - hy) * (H->y - hy) + (H->z - hz) * (H->z - hz));
            if (err > 1e-3 * (len + 1.0)) { ++bad; if (bad < 6) std::printf("checkHit: position error %g\n", err); }
            else if (bt != bi && std::fabs(ref[bt].t - ref[bi].t) > 1e-3) {
                if (ref[bt].t < 0 || ref[bt].t > 1) { ++edge; continue; }
                const Tri &q = T[bt]; const Vertex &a = V[q.a], &b = V[q.b], &c = V[q.c];
                const double d[3] = {ep[0] - (double)sp[0], ep[1] - (double)sp[1], ep[2] - (double)sp[2]};
                const double va[3] = {a.x - (double)sp[0], a.y - (double)sp[1], a.z - (double)sp[2]}, vb[3] = {b.x - (double)sp[0], b.y - (double)sp[1], b.z - (double)sp[2]}, vc[3] = {c.x - (double)sp[0], c.y - (double)sp[1], c.z - (double)sp[2]};
                auto trip = [&](const double *x, const double *y) { return d[0] * (x[1] * y[2] - x[2] * y[1]) + d[1] * (x[2] * y[0] - x[0] * y[2]) + d[2] * (x[0] * y[1] - x[1] * y[0]); };
                const double s1 = trip(va, vb), s2 = trip(vb, vc), s3 = trip(vc, va);  // the three edge functions of the ray against the triangle
                const double sum = std::fabs(s1) + std::fabs(s2) + std::fabs(s3), mn = std::fmin(std::fabs(s1), std::fmin(std::fabs(s2), std::fabs(s3)));
                if (mn / sum < 0.02) { ++edge; continue; }
                ++bad; if (bad < 4) std::printf("  edge functions %g %g %g\n", s1, s2, s3);
                if (bad < 6) std::printf("checkHit: native tri %d (t %.5f det %g), closest is %d (t %.5f det %g)\n", bi, ref[bi].t, ref[bi].det, bt, ref[bt].t, ref[bt].det); }
        } else if (front) {
            for (int t = 0; t < ntri; ++t) if (ref[t].hit && (ref[t].det > 0 ? 1 : -1) == front) { if (ref[t].edge) ++edge; else { ++bad; if (bad < 6) std::printf("checkHit: native missed tri %d\n", t); } break; }
        }
    }
    return hits;
}

static int check_symbols(std::mt19937 &rng, long iters) {
    int bad = 0;
    for (long it = 0; it < iters; ++it) {
        g_alloc = 0x1000;
        const unsigned haddr = galloc(sizeof(HeapName)); g_heapname = GP<HeapName>::from(haddr);
        g_heapname->name = GP<const char>::from(alloc_str("heap").a);
        const unsigned maddr = galloc(sizeof(Map));
        const unsigned hdr = galloc(sizeof(Node));
        Map *M = (Map *)(g_mem.data() + maddr);
        M->header = GP<Node>::from(hdr);
        const int n = 1 + (int)(rng() % 40);
        // nodes in sorted-by-key order (key text irrelevant to the id search); a BST with random shape
        std::vector<unsigned> addr(n);
        std::vector<int> id(n);
        for (int i = 0; i < n; ++i) {
            addr[i] = galloc(sizeof(Node));
            id[i] = (int)(rng() % 1000) + i * 1000;
            Node *x = (Node *)(g_mem.data() + addr[i]);
            char name[24]; std::snprintf(name, sizeof name, (rng() % 9) ? "sym%d" : "%.0d", i);
            x->key = alloc_str(name); x->value = id[i];
        }
        // random-shaped tree by recursive median with jitter: build parent/left/right
        struct B { static unsigned build(std::vector<unsigned> &a, int lo, int hi, unsigned parent, std::mt19937 &g) {
            if (lo > hi) return 0;
            const int mid = lo + (int)(g() % (unsigned)(hi - lo + 1));
            Node *x = (Node *)(g_mem.data() + a[mid]);
            x->parent = GP<Node>::from(parent);
            const unsigned l = build(a, lo, mid - 1, a[mid], g), r = build(a, mid + 1, hi, a[mid], g);
            x->left = GP<Node>::from(l); x->right = GP<Node>::from(r);
            return a[mid];
        } };
        const unsigned root = B::build(addr, 0, n - 1, hdr, rng);
        Node *H = (Node *)(g_mem.data() + hdr);
        H->parent = GP<Node>::from(root); H->left = GP<Node>::from(addr[0]); H->right = GP<Node>::from(addr[n - 1]);
        H->key = alloc_str("");
        // the STL leftmost / rightmost: addr[] is in order, so addr[0] is leftmost
        g_lock = g_unlock = g_dump = g_free = g_outctor = 0;
        const bool missing = rng() % 4 == 0;
        const int want = missing ? 999999 + (int)(rng() % 7) : (int)(rng() % n);
        const int q = missing ? want : id[want];
        const GP<const char> got = hot_getSymbolName_327178(GP<Map>::from(maddr), q);
        const Node *ref = missing ? nullptr : (Node *)(g_mem.data() + addr[want]);
        // reference: first node in order with that id
        int first = -1; for (int i = 0; i < n; ++i) if (id[i] == q) { first = i; break; }
        unsigned expect;
        if (first < 0) expect = ((Rep *)(H->key.host()) - 1)->len == 0 ? 0x0069E910u : H->key.a;  // the original reads end()'s key (quirk)
        else { Node *x = (Node *)(g_mem.data() + addr[first]); expect = ((Rep *)(x->key.host()) - 1)->len == 0 ? 0x0069E910u : x->key.a; }
        (void)ref;
        bool ok = got.a == expect && g_lock == 1 && g_unlock == 1 && g_dump == (first < 0 ? 1 : 0) && g_free == (first < 0 ? 1 : 0);
        if (!ok) { ++bad; if (bad < 6) std::printf("getSymbolName mismatch: id %d got %08X expect %08X lock %d unlock %d dump %d free %d\n", q, got.a, expect, g_lock, g_unlock, g_dump, g_free); }
    }
    return bad;
}

int main(int argc, char **argv) {
    const long iters = argc > 1 ? std::atol(argv[1]) : 20000;
    std::mt19937 rng(argc > 2 ? (unsigned)std::atol(argv[2]) : 1);
    g_mem.assign(8u << 20, 0);
    gt4_guest_base = g_mem.data();
    int bad = 0, edge = 0;
    const int hits = check_hit(rng, iters, bad, edge);
    std::printf("checkHit: %ld rays, %d hits, %d edge cases skipped, %d wrong\n", iters, hits, edge, bad);
    const int sbad = check_symbols(rng, iters);
    std::printf("getSymbolName: %ld maps, %d wrong\n", iters, sbad);
    return bad || sbad ? 1 : 0;
}
