/* GT4Course::RunwayData::checkHit (guest 0x003E5FD8), clean C++ for the biased-pointer hybrid.
 * Own rewrite: structure from the MIT gt4-decomp attempt (src/race/unit_003E4DD0, not matching),
 * corrected where it disagrees with what the original code does (see CHECKS below).
 * Compile: arm-vita-eabi-g++ -std=gnu++11 -O2 -fno-exceptions -fno-rtti -Inative/arm-compile/shim -c
 *
 * Ray (start -> end) against the triangles of one runway section. Returns 1 and fills *out with the
 * closest hit, 0 when nothing is hit.
 *
 * CHECKS against the original machine code (read in Ghidra, not committed):
 *  - Hit.type and Hit.flags are FLOATS (int->float of the byte), the decomp attempt had ints.
 *  - the "no hit yet" distance starts at the constant at 0x006A39F4 = bits 0x7FFFFFFF. That is the PS2's
 *    largest float, but a NaN on ARM/x86: use FLT_MAX or every `t < closest` is false.
 *  - min.s/max.s are plain float min/max here (no NaN/inf exist on the PS2).
 *  - PS2 float rounds toward zero, ARM to nearest: results can differ in the last bit. A shadow check
 *    must compare with a tolerance (1-2 ulp) or against the runtime's own float helpers.
 */
#include "gt4_guest.h"

struct Vec3 { float x, y, z; };
struct Vertex { float x, y, z; unsigned short pad; unsigned char shade, grip; };       /* 0x10 */
struct Tri { unsigned short a, b, c; unsigned char type, flags; int pad; };              /* 0x0C */
struct Section { short count; char pad[6]; GP<unsigned short> indices; int tail; };      /* 0x10 */
struct Runway { char pad[0x74]; GP<Vertex> vertices; GP<Tri> triangles; GP<Section> sections; };
struct Hit {                                                                             /* 0x30 */
    float x, y, z;
    float type, flags;
    float shade, grip;
    float nx, ny, nz, d;
    short tri, section;
};

static inline float minf(float a, float b) { return a < b ? a : b; }
static inline float maxf(float a, float b) { return a > b ? a : b; }
static inline float dot(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static inline void cross(Vec3 &o, const Vec3 &a, const Vec3 &b) {
    o.x = a.y * b.z - a.z * b.y;
    o.y = a.z * b.x - a.x * b.z;
    o.z = a.x * b.y - a.y * b.x;
}
static inline Vec3 sub(const Vertex &a, const Vec3 &b) { Vec3 r = {a.x - b.x, a.y - b.y, a.z - b.z}; return r; }
static inline float clamp01(float v) { return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f; }

extern "C" int hot_checkHit_3E5FD8(GP<Runway> self, GP<Hit> outp, GP<Vec3> startp, GP<Vec3> endp, int section) {
    const Vec3 start = *startp, end = *endp;
    Hit &out = *outp;
    const Runway &rw = *self;
    const Vertex *verts = rw.vertices.host();
    const Tri *tris = rw.triangles.host();
    const Section &sec = (rw.sections + section)[0];
    const unsigned short *indices = sec.indices.host();

    const Vec3 delta = {end.x - start.x, end.y - start.y, end.z - start.z};
    float closest = 3.4028234663852886e38f;      /* the PS2's 0x7FFFFFFF */
    int best = -1;
    Vec3 hitn = {0, 0, 0};
    float u = 0, v = 0, w = 0;

    for (int i = 0; i < sec.count; ++i) {
        const unsigned index = indices[i];
        const Tri &tri = tris[index];
        const Vertex &a = verts[tri.a], &b = verts[tri.b], &c = verts[tri.c];
        Vec3 va = sub(a, start), vb = sub(b, start), n;
        cross(n, delta, va);
        const float sa = dot(&vb.x, &n.x);
        if (sa > 0.0f) continue;
        const Vec3 vc = sub(c, start);
        const float sb = dot(&vc.x, &n.x);
        if (sb < 0.0f) continue;
        cross(n, vb, vc);
        const float sc = dot(&delta.x, &n.x);
        if (sc > 0.0f) continue;
        const Vec3 ab = {b.x - a.x, b.y - a.y, b.z - a.z}, ac = {c.x - a.x, c.y - a.y, c.z - a.z};
        cross(n, ab, ac);
        const float denom = dot(&n.x, &delta.x);
        float t = 0.0f;
        if (denom != 0.0f) {
            t = dot(&n.x, &va.x);
            if (t > 0.0f || t < denom) continue;
            t = t / denom;
        }
        if (t < closest) {
            hitn = n;
            u = sa; v = -sb; w = sc;
            best = (int)index;
            closest = t;
        }
    }
    if (best < 0) return 0;

    out.x = (end.x - start.x) * closest + start.x;
    out.y = (end.y - start.y) * closest + start.y;
    out.z = (end.z - start.z) * closest + start.z;
    out.section = (short)section;
    out.tri = (short)best;

    const Tri &tri = tris[best];
    const Vertex &a = verts[tri.a], &b = verts[tri.b], &c = verts[tri.c];
    const float av[3] = {a.x, a.y, a.z}, bv[3] = {b.x, b.y, b.z}, cv[3] = {c.x, c.y, c.z};
    float *o = &out.x;
    for (int j = 0; j < 3; ++j) {
        float low, high;
        if (av[j] < bv[j]) { low = minf(av[j], cv[j]); high = maxf(bv[j], cv[j]); }
        else { high = maxf(av[j], cv[j]); low = minf(bv[j], cv[j]); }
        o[j] = maxf(low, minf(high, o[j]));      /* clamp the hit point into the triangle's box */
    }
    out.type = (float)(tri.type & 0x1F);
    out.flags = (float)tri.flags;

    const float scale = 1.0f / __builtin_sqrtf(hitn.x * hitn.x + hitn.y * hitn.y + hitn.z * hitn.z);
    const float total = u + w + v;
    const float sA = a.shade / 255.0f, sB = b.shade / 255.0f, sC = c.shade / 255.0f;
    out.shade = clamp01(sA + ((sB - sA) * v + (sC - sA) * u) / total);
    const float gA = (a.grip & 0x7F) / 127.0f, gB = (b.grip & 0x7F) / 127.0f, gC = (c.grip & 0x7F) / 127.0f;
    out.grip = clamp01(gA + ((gB - gA) * v + (gC - gA) * u) / total);
    out.nx = hitn.x * scale; out.ny = hitn.y * scale; out.nz = hitn.z * scale;
    out.d = -(out.nx * a.x + out.ny * a.y + out.nz * a.z);
    return 1;
}
