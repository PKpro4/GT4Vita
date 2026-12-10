#include "render.hpp"

#include "ps2/fpu.hpp"
#include "ps2/vu_ops.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

// PS2_RENDER_SHADOW=1 (default off): a CPU model of the 27A8 draw stage (matrix transform, perspective divide, clamp, viewport, FTOI4,
// strip ADC flags) computed from the chunk's INPUT (VU1 memory as it was before the program ran, layout of NATIVE_RENDERER_DESIGN.md
// 1.4/1.5/2.3) and compared word by word with what the real program kicked. It is the check a GPU vertex shader / a fast NEON draw
// stage has to pass: the next Vita log shows `[render-shadow]` with how many vertex words match exactly, how many differ by how much,
// and whether the layout assumption holds at all. It changes nothing in the picture.
namespace ps2::render {

namespace {

struct Stats {
    unsigned long long chunks = 0, no_kick = 0, count_differs = 0, layout_bad = 0, verts = 0;
    unsigned long long word_exact[4] = {}, word_d1[4] = {}, word_d16[4] = {}, word_big[4] = {};  // x, y, z, f per word
    unsigned long long st_exact = 0, st_close = 0, st_bad = 0, rgba_bad = 0;
    unsigned long long adc_first_bad = 0, adc_cull_real = 0, adc_cull_model_a = 0, adc_cull_agree_a = 0, adc_cull_model_b = 0, adc_cull_agree_b = 0;
    long long max_diff[4] = {};
} g;

bool on() {
    static const bool v = [] {
        const char *e = std::getenv("PS2_RENDER_SHADOW");
        const bool b = e && *e && *e != '0';
        std::fprintf(stderr, "[render] PS2_RENDER_SHADOW %s (CPU model of the 27A8 draw stage compared with the real VU1 output; changes nothing)\n", b ? "on" : "off");
        return b;
    }();
    return v;
}

struct Q4 { float v[4]; };

Q4 qw(const std::uint8_t *mem, std::uint32_t q) {
    Q4 r;
    std::memcpy(r.v, mem + static_cast<std::size_t>(q & 1023u) * 16, 16);
    return r;
}
std::uint32_t qw_w(const std::uint8_t *mem, std::uint32_t q, int lane) {
    std::uint32_t r;
    std::memcpy(&r, mem + static_cast<std::size_t>(q & 1023u) * 16 + lane * 4, 4);
    return r;
}

std::int32_t ftoi4(float x) {  // FTOI4: truncate toward zero, saturate
    const float y = x * 16.0f;
    if (!(y == y)) return 0;
    if (y >= 2147483648.0f) return 0x7FFFFFFF;
    if (y <= -2147483648.0f) return static_cast<std::int32_t>(0x80000000u);
    return static_cast<std::int32_t>(y);
}

void bucket(int lane, long long d) {
    const long long a = d < 0 ? -d : d;
    if (a > g.max_diff[lane]) g.max_diff[lane] = a;
    if (a == 0) ++g.word_exact[lane];
    else if (a == 1) ++g.word_d1[lane];
    else if (a < 16) ++g.word_d16[lane];
    else ++g.word_big[lane];
}


// ---- PS2_RENDER_GPU_XFORM=1 (default off): cached static model buffers + per-draw matrix (ParaPPA2 style), CPU-side self-check only ----
// The static input of a 27A8 chunk (positions, ST+strip table, colours, GIF tag) is hashed (FNV-1a 64) and stored once as a packed
// vertex buffer (what a VBO would hold: xyz, st, rgba). The matrix block (M0..M3,S,O,C) is NOT part of the key: it is the per-draw
// uniform. For every sampled call the output is computed twice on the CPU: from the CACHED buffer + live matrix, and directly from live
// memory; both must be bit identical (a stale entry or hash collision shows here), and the cached result is compared with what the real
// program kicked. After PS2_RENDER_GPUXF_MAX (default 8) mismatches the feature switches itself off (logged). The VU1 program is NOT
// skipped and no GL shader exists yet: this only measures hit rate and proves the data path. Everything uncertain counts as `fallback`.
struct GxEntry {
    std::uint32_t nloop = 0, nstrips = 0;
    std::vector<std::uint8_t> raw;     // copy of the hashed input (collision check)
    std::vector<float> vbo;            // per vertex: x y z s t, then 4 colour words as floats bits (9 floats)
    std::vector<std::uint8_t> lens;    // strip lengths
};
struct GxStats {
    unsigned long long seen = 0, fallback = 0, hit = 0, miss = 0, evict = 0, mat_changed = 0, verts = 0;
    unsigned long long mis_cache = 0, mis_real = 0, off1 = 0, bytes_up = 0;
} gx;
std::unordered_map<std::uint64_t, GxEntry> g_gx;
std::uint64_t g_gx_bytes = 0, g_gx_last_mat_hash = 0;
bool g_gx_dead = false;
unsigned long long g_gx_total_mis = 0;

bool gx_on_raw() {
    static const bool v = [] {
        const char *e = std::getenv("PS2_RENDER_GPU_XFORM");
        const bool b = e && *e && *e != '0';
        std::fprintf(stderr, "[render-gpuxf] PS2_RENDER_GPU_XFORM %s (model buffer cache + matrix transform self-check on sampled 27A8 calls; no VU1 skip, no GL yet)\n", b ? "on" : "off");
        return b;
    }();
    return v;
}
std::uint64_t gx_budget() {
    static const std::uint64_t v = [] { const char *e = std::getenv("PS2_RENDER_GPUXF_MB"); const long m = e ? std::atol(e) : 4; return static_cast<std::uint64_t>(m > 0 ? m : 4) << 20; }();
    return v;
}
unsigned long long gx_max() {
    static const unsigned long long v = [] { const char *e = std::getenv("PS2_RENDER_GPUXF_MAX"); const long m = e ? std::atol(e) : 8; return static_cast<unsigned long long>(m > 0 ? m : 8); }();
    return v;
}
bool gx_on() { return gx_on_raw() && !g_gx_dead; }

std::uint64_t fnv(std::uint64_t h, const void *d, std::size_t n) {
    const std::uint8_t *p = static_cast<const std::uint8_t *>(d);
    for (std::size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

// The draw stage arithmetic of 27A8 with the operations in the order the program uses them (vu1_natives.cpp 27A8: MULAx/MADDAy/MADDAz/MADDw with the translation LAST,
// MINI against the clamp vector, DIV, MUL by Q, then viewport scale and offset on top of O) and the VU float semantics (denormals flushed, NaN/Inf clamped, fp::div
// truncated to 23 bits). A different order of the matrix rows or a plain 1.0f / w differs in the low bits, which z (S.z = -8388095.5 against O.z = 8388096.5) turns into
// hundreds of units. `adc_vertex`: the first two vertices of a strip add I (3072.0) to the fog lane, which sets the GS "no kick" bit.
std::uint32_t bits(float f) { std::uint32_t u; std::memcpy(&u, &f, 4); return u; }
float unbits(std::uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; }

struct XfOut {
    std::uint32_t nd[4];     // after the divide: min(clip, C) * Q
    std::int32_t xyzf[4];    // FTOI4 of the viewport result
    float st[3];             // s*Q, t*Q, Q
};
struct Mat;
void xf_core(const Mat &m, const float *pos, float s, float t, bool adc_vertex, XfOut &o);
struct Mat {
    Q4 M0, M1, M2, M3, S, O, C;
};
void xf_core(const Mat &mt, const float *pos, float s, float t, bool adc_vertex, XfOut &o) {
    using namespace ps2::vuops;
    constexpr std::uint32_t kOne = 0x3F800000u, kI = 0x45400000u;
    const Q4 *row[4] = {&mt.M0, &mt.M1, &mt.M2, &mt.M3};
    std::uint32_t c[4];
    for (int l = 0; l < 4; ++l) {
        std::uint32_t acc = mul(bits(row[0]->v[l]), bits(pos[0]));
        acc = madd(acc, bits(row[1]->v[l]), bits(pos[1]));
        acc = madd(acc, bits(row[2]->v[l]), bits(pos[2]));
        c[l] = madd(acc, bits(row[3]->v[l]), kOne);
    }
    const std::uint32_t q = ps2::fp::div(kOne, c[3]).value;
    for (int l = 0; l < 4; ++l) {
        o.nd[l] = mul(ps2::fp::min(c[l], bits(mt.C.v[l])), q);
        std::uint32_t base = bits(mt.O.v[l]);
        if (l == 3 && adc_vertex) base = add(base, kI);
        const std::uint32_t scr = madd(mul(base, kOne), o.nd[l], bits(mt.S.v[l]));
        o.xyzf[l] = ftoi4(unbits(scr));
    }
    o.st[0] = unbits(mul(bits(s), q));
    o.st[1] = unbits(mul(bits(t), q));
    o.st[2] = unbits(q);
}

Mat mat_from_vf(const std::uint8_t *vf) {  // VU1 register numbers of the matrix block (NATIVE_RENDERER_DESIGN.md 1.4): vf28-30 rows, vf31 translation, vf25 S, vf26 O, vf24 clamp
    auto r = [&](int i) { Q4 q; std::memcpy(q.v, vf + 16 * i, 16); return q; };
    return Mat{r(28), r(29), r(30), r(31), r(25), r(26), r(24)};
}

void gx_observe(const std::uint8_t *mem, std::uint32_t top, const std::vector<std::uint8_t> *geo, const std::uint8_t *vf) {
    ++gx.seen;
    if (!geo) { ++gx.fallback; return; }
    std::uint64_t d0;
    std::memcpy(&d0, geo->data(), 8);
    const std::uint32_t nloop = static_cast<std::uint32_t>(d0 & 0x7FFFu);
    const std::uint32_t nstrips = qw_w(mem, top + 0x40, 3);
    const std::uint32_t tagn = qw_w(mem, top + 0xC0, 0) & 0x7FFFu;
    if (nstrips == 0 || nstrips > 64 || tagn == 0 || tagn > 200) { ++gx.fallback; return; }
    std::uint32_t total = 0;
    for (std::uint32_t s = 0; s < nstrips; ++s) total += qw_w(mem, top + 0x41 + s, 3) / 3 + 2;
    if (total != nloop || nloop > 200 || (geo->size() / 16) != 1u + 3u * nloop) { ++gx.fallback; return; }  // clipped/other shape
    // static input: pos, ST(+strip table), colour, tag
    std::vector<std::uint8_t> raw;
    raw.reserve(16u * (3u * nloop + 1u));
    for (std::uint32_t r : {0x00u, 0x40u, 0x80u}) {
        const std::uint8_t *b = mem + static_cast<std::size_t>((top + r) & 1023u) * 16;
        if (((top + r) & 1023u) + nloop > 1024u) { ++gx.fallback; return; }
        raw.insert(raw.end(), b, b + 16u * nloop);
    }
    { const std::uint8_t *b = mem + static_cast<std::size_t>((top + 0xC0) & 1023u) * 16; raw.insert(raw.end(), b, b + 16); }
    const std::uint64_t key = fnv(0xCBF29CE484222325ull, raw.data(), raw.size());
    const Mat mt = mat_from_vf(vf);
    const std::uint64_t mh = fnv(0xCBF29CE484222325ull, &mt, sizeof mt);

    auto it = g_gx.find(key);
    if (it != g_gx.end() && it->second.raw != raw) { ++gx.fallback; ++gx.mis_cache; ++g_gx_total_mis; it = g_gx.end(); std::fprintf(stderr, "[render-gpuxf] HASH COLLISION key %016llx (kept old entry, fell back)\n", static_cast<unsigned long long>(key)); }
    else if (it != g_gx.end()) {
        ++gx.hit;
        if (mh != g_gx_last_mat_hash) ++gx.mat_changed;
    } else {
        ++gx.miss;
        const std::uint64_t cost = raw.size() + 36ull * nloop + 64;
        if (g_gx_bytes + cost > gx_budget()) { g_gx.clear(); g_gx_bytes = 0; ++gx.evict; }
        GxEntry e;
        e.nloop = nloop;
        e.nstrips = nstrips;
        e.raw = raw;
        e.vbo.resize(9u * nloop);
        for (std::uint32_t k = 0; k < nloop; ++k) {
            const Q4 p = qw(mem, top + k), st = qw(mem, top + 0x40 + k);
            float *o = &e.vbo[9u * k];
            o[0] = p.v[0]; o[1] = p.v[1]; o[2] = p.v[2]; o[3] = st.v[0]; o[4] = st.v[1];
            std::memcpy(o + 5, mem + static_cast<std::size_t>((top + 0x80 + k) & 1023u) * 16, 16);
        }
        for (std::uint32_t s = 0; s < nstrips; ++s) e.lens.push_back(static_cast<std::uint8_t>(qw_w(mem, top + 0x41 + s, 3) / 3 + 2));
        g_gx_bytes += cost;
        gx.bytes_up += 36ull * nloop;
        it = g_gx.emplace(key, std::move(e)).first;
    }
    g_gx_last_mat_hash = mh;
    if (it == g_gx.end()) return;
    const GxEntry &e = it->second;
    const std::uint8_t *out = geo->data() + 16;
    bool bad_cache = false, bad_real = false;
    for (std::uint32_t k = 0; k < e.nloop; ++k) {
        const float *o = &e.vbo[9u * k];
        XfOut xa, xb;
        xf_core(mt, o, o[3], o[4], false, xa);                                     // from the cached buffer
        const Q4 p = qw(mem, top + k), st = qw(mem, top + 0x40 + k);
        xf_core(mt, p.v, st.v[0], st.v[1], false, xb);                             // direct from live memory
        const std::int32_t *a = xa.xyzf;
        const float *sa = xa.st;
        if (std::memcmp(xa.xyzf, xb.xyzf, 16) || std::memcmp(xa.st, xb.st, 12)) bad_cache = true;
        if (std::memcmp(o + 5, mem + static_cast<std::size_t>((top + 0x80 + k) & 1023u) * 16, 16)) bad_cache = true;
        const std::uint8_t *vo = out + 48u * k;
        std::uint32_t w[4];
        std::memcpy(w, vo + 32, 16);
        for (int l = 0; l < 3; ++l) {
            const long long d = static_cast<long long>(static_cast<std::int32_t>(w[l])) - a[l];
            if (d == 1 || d == -1) ++gx.off1; else if (d != 0) bad_real = true;
        }
        float ost[3];
        std::memcpy(ost, vo, 12);
        for (int l = 0; l < 3; ++l)
            if (!(std::fabs(ost[l] - sa[l]) <= 1e-4f * (1.0f + std::fabs(sa[l])))) bad_real = true;
        if (std::memcmp(vo + 16, o + 5, 16) != 0) bad_real = true;
        ++gx.verts;
    }
    if (bad_cache) { ++gx.mis_cache; ++g_gx_total_mis; }
    if (bad_real) { ++gx.mis_real; ++g_gx_total_mis; }
    if (bad_cache || bad_real) {
        std::fprintf(stderr, "[render-gpuxf] MISMATCH key %016llx nloop %u: cached-vs-direct %s, cached-vs-real-kick %s (total %llu)\n", static_cast<unsigned long long>(key), e.nloop,
                     bad_cache ? "DIFFER" : "same", bad_real ? "DIFFER" : "close", g_gx_total_mis);
        if (g_gx_total_mis >= gx_max()) {
            g_gx_dead = true;
            g_gx.clear();
            g_gx_bytes = 0;
            std::fprintf(stderr, "[render-gpuxf] SWITCHED OFF after %llu mismatches (falls back to the plain path)\n", g_gx_total_mis);
        }
    }
}

void gx_report() {
    if (!gx_on_raw() || (!gx.seen && !g_gx_dead)) return;
    const GxStats s = gx;
    gx = GxStats{};
    std::fprintf(stderr,
                 "[render-gpuxf] sampled calls %llu: hit %llu (%.1f%%) miss %llu fallback %llu (clipped/odd layout), hits with a new matrix %llu, vertices checked %llu (xyz off by 1: %llu), "
                 "MISMATCH cache %llu real %llu, cache %llu entries %.2f MB (evictions %llu, uploaded %.2f MB)%s\n",
                 s.seen, s.hit, (s.hit + s.miss) ? 100.0 * static_cast<double>(s.hit) / static_cast<double>(s.hit + s.miss) : 0.0, s.miss, s.fallback, s.mat_changed, s.verts, s.off1, s.mis_cache,
                 s.mis_real, static_cast<unsigned long long>(g_gx.size()), static_cast<double>(g_gx_bytes) / 1048576.0, s.evict, static_cast<double>(s.bytes_up) / 1048576.0,
                 g_gx_dead ? " (SWITCHED OFF)" : "");
}

}  // namespace

bool shadow_on() { return on() || gx_on(); }

void model_shadow(const std::uint8_t *mem, std::uint32_t top, const std::vector<std::vector<std::uint8_t>> &kicks, const std::uint8_t *vf) {
    if (!on()) {  // only the GPU-xform self-check wants this call
        if (gx_on()) {
            const std::vector<std::uint8_t> *geo = nullptr;
            for (const auto &k : kicks)
                if (k.size() >= 16 && ((k.size() / 16) - 1) % 3 == 0) {
                    std::uint64_t d0;
                    std::memcpy(&d0, k.data(), 8);
                    if (((d0 >> 58) & 3u) == 0 && ((d0 >> 60) & 0xFu) == 3) geo = &k;
                }
            gx_observe(mem, top, geo, vf);
        }
        return;
    }
    ++g.chunks;
    // the geometry kick is the last one whose tag is PACKED with 3 registers and NLOOP vertices (the state packet, when kicked, comes first)
    const std::vector<std::uint8_t> *geo = nullptr;
    for (const auto &k : kicks)
        if (k.size() >= 16 && ((k.size() / 16) - 1) % 3 == 0 && (((qw_w(k.data(), 0, 1) >> 28) & 0xFu) == 0 || true)) {
            std::uint64_t d0;
            std::memcpy(&d0, k.data(), 8);
            if (((d0 >> 58) & 3u) == 0 && ((d0 >> 60) & 0xFu) == 3) geo = &k;
        }
    if (gx_on()) gx_observe(mem, top, geo, vf);
    if (!geo) { ++g.no_kick; return; }
    std::uint64_t d0;
    std::memcpy(&d0, geo->data(), 8);
    const std::uint32_t nloop = static_cast<std::uint32_t>(d0 & 0x7FFFu);
    // input layout (TOP relative qwords): positions 0x00.., ST .xy and strip table .w at 0x40.., colours 0x80.., GIF tag 0xC0, matrix block 0xC1..0xC8
    const std::uint32_t nstrips = qw_w(mem, top + 0x40, 3);
    const std::uint32_t tagn = qw_w(mem, top + 0xC0, 0) & 0x7FFFu;
    if (nstrips == 0 || nstrips > 64 || tagn == 0 || tagn > 200) { ++g.layout_bad; return; }
    std::uint32_t total = 0;
    for (std::uint32_t s = 0; s < nstrips; ++s) total += qw_w(mem, top + 0x41 + s, 3) / 3 + 2;
    if (total != nloop || nloop > 200 || (geo->size() / 16) != 1u + 3u * nloop) { ++g.count_differs; return; }  // clipped (extra vertices) or other shape
    const Mat mt = mat_from_vf(vf);
    std::uint32_t k = 0;
    const std::uint8_t *out = geo->data() + 16;
    std::vector<Q4> scr(nloop), nd(nloop);
    std::vector<std::uint8_t> adc(nloop);
    std::uint32_t at = 0;
    for (std::uint32_t s = 0; s < nstrips; ++s) {
        const std::uint32_t len = qw_w(mem, top + 0x41 + s, 3) / 3 + 2;
        for (std::uint32_t v = 0; v < len; ++v, ++k, ++at) {
            const Q4 p = qw(mem, top + k), st = qw(mem, top + 0x40 + k), col = qw(mem, top + 0x80 + k);
            XfOut xo;
            xf_core(mt, p.v, st.v[0], st.v[1], v < 2, xo);
            Q4 r;
            for (int l = 0; l < 4; ++l) r.v[l] = static_cast<float>(xo.xyzf[l]) / 16.0f;  // viewport coordinates (for the cull model)
            Q4 ndq;
            for (int l = 0; l < 4; ++l) ndq.v[l] = unbits(xo.nd[l]);
            nd[at] = ndq;
            scr[at] = r;
            adc[at] = v < 2;
            // compare with the kicked vertex `at`: ST (s*q, t*q, q), RGBAQ, XYZF
            const std::uint8_t *vo = out + 48u * at;
            float ost[3];
            std::memcpy(ost, vo, 12);
            const float mst[3] = {xo.st[0], xo.st[1], xo.st[2]};
            bool exact = true, close = true;
            for (int l = 0; l < 3; ++l) {
                if (std::memcmp(&ost[l], &mst[l], 4) != 0) exact = false;
                const float d = std::fabs(ost[l] - mst[l]);
                if (!(d <= 1e-4f * (1.0f + std::fabs(mst[l])))) close = false;
            }
            if (exact) ++g.st_exact; else if (close) ++g.st_close; else ++g.st_bad;
            if (std::memcmp(vo + 16, col.v, 16) != 0) ++g.rgba_bad;
            std::uint32_t w[4];
            std::memcpy(w, vo + 32, 16);
            for (int l = 0; l < 3; ++l) bucket(l, static_cast<long long>(static_cast<std::int32_t>(w[l])) - xo.xyzf[l]);
            bucket(3, static_cast<long long>(w[3] & 0xFFFu) - (xo.xyzf[3] & 0xFFF));  // the fog byte (bits 4..11); bit 15 is ADC, bits 12..14 and up are the I additions
            ++g.verts;
            if (v < 2 && !((w[3] >> 15) & 1u)) ++g.adc_first_bad;  // the first two vertices of a strip must carry ADC
        }
    }
    // cull: the real program sets ADC on a third vertex to drop a triangle; compare with the signed area of the model's screen positions
    at = 0;
    for (std::uint32_t s = 0; s < nstrips; ++s) {
        const std::uint32_t len = qw_w(mem, top + 0x41 + s, 3) / 3 + 2;
        for (std::uint32_t v = 2; v < len; ++v) {
            const std::uint32_t i = at + v;
            const Q4 &a = nd[i - 2], &b = nd[i - 1], &c = nd[i];
            const float cross = (b.v[0] - a.v[0]) * (c.v[1] - a.v[1]) - (b.v[1] - a.v[1]) * (c.v[0] - a.v[0]);
            const float area = (v & 1u) ? -cross : cross;  // strip winding alternates
            std::uint32_t w3;
            std::memcpy(&w3, out + 48u * i + 32 + 12, 4);
            const bool real_drop = (w3 >> 15) & 1u;
            const bool model_drop_a = !(area > 0.0f), model_drop_b = !(area < 0.0f);
            g.adc_cull_real += real_drop;
            g.adc_cull_model_a += model_drop_a;
            g.adc_cull_model_b += model_drop_b;
            g.adc_cull_agree_a += real_drop == model_drop_a;
            g.adc_cull_agree_b += real_drop == model_drop_b;
        }
        at += len;
    }
}

void model_report() {
    gx_report();
    if (!on() || !g.chunks) return;
    const Stats s = g;
    g = Stats{};
    std::fprintf(stderr,
                 "[render-shadow] 27A8 chunks %llu (no geometry kick %llu, layout looks wrong %llu, vertex count differs/clipped %llu), vertices compared %llu; "
                 "words exact/off-by-1/off<16/bigger (max diff): x %llu/%llu/%llu/%llu (%lld) y %llu/%llu/%llu/%llu (%lld) z %llu/%llu/%llu/%llu (%lld) fog %llu/%llu/%llu/%llu (%lld); "
                 "ST exact %llu close %llu bad %llu, colour words differing %llu, strip starts without ADC %llu; cull: real drops %llu, model(A: keep area>0) drops %llu agree %llu, model(B: keep area<0) drops %llu agree %llu\n",
                 s.chunks, s.no_kick, s.layout_bad, s.count_differs, s.verts, s.word_exact[0], s.word_d1[0], s.word_d16[0], s.word_big[0], s.max_diff[0], s.word_exact[1], s.word_d1[1],
                 s.word_d16[1], s.word_big[1], s.max_diff[1], s.word_exact[2], s.word_d1[2], s.word_d16[2], s.word_big[2], s.max_diff[2], s.word_exact[3], s.word_d1[3], s.word_d16[3],
                 s.word_big[3], s.max_diff[3], s.st_exact, s.st_close, s.st_bad, s.rgba_bad, s.adc_first_bad, s.adc_cull_real, s.adc_cull_model_a, s.adc_cull_agree_a, s.adc_cull_model_b,
                 s.adc_cull_agree_b);
}

}  // namespace ps2::render
