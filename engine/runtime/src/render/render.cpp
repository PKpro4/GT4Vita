#include "render.hpp"

#include "../gs/gif.hpp"
#include "../gs/gs.hpp"
#include "../gs/queue.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace ps2::render {

namespace {

constexpr std::uint32_t kMaxVertices = 700;  // the same limit gs::native_packet always had
constexpr std::uint32_t kMaxStateWrites = 64;

struct Counters {
    std::atomic<std::uint64_t> batches{0}, batch_vertices{0}, batch_fallbacks{0};   // geometry
    std::atomic<std::uint64_t> geom_forwarded{0};                                  // geometry packets that stayed GIF packets
    std::atomic<std::uint64_t> state_packets{0}, state_writes{0}, state_dropped{0};  // lazy leader
    std::atomic<std::uint64_t> state_whole{0}, state_empty{0};                      // forwarded whole / dropped entirely
    std::atomic<std::uint64_t> other_packets{0}, shadow_resets{0};
    std::atomic<std::uint64_t> adc_batches{0}, adc_runs{0}, adc_skipped_tris{0}, adc_dropped{0};  // chunks with ADC vertices converted by plan_runs
    // GS features of the state writes that really changed (what a native renderer must implement)
    std::atomic<std::uint64_t> tex_psm[6]{};  // CT32, CT24, CT16, T8, T4, other
    std::atomic<std::uint64_t> tfx[4]{};
    std::atomic<std::uint64_t> alpha_common{0}, alpha_other{0}, atest_on{0}, date_on{0}, ztest_off{0}, pabe_on{0}, fba_on{0};
    std::atomic<std::uint64_t> colclamp_off{0}, dither_on{0}, fbmsk_set{0}, fogcol_set{0};
    std::atomic<std::uint64_t> prim_tme{0}, prim_fge{0}, prim_abe{0}, prim_aa1{0}, prim_fst{0}, prim_ctxt{0}, prim_tris{0}, prim_strips{0};
};
Counters g_c;

// PS2_RENDER_DEBUG=1: why the native path was not taken, and a sampled compare against the oracle shape
enum Why { kWhyPath, kWhyShort, kWhyRegs, kWhyNoPre, kWhyNloop, kWhyType, kWhyAdc, kWhyBatchOff, kWhyBusy, kWhyCpuDraw, kWhyDrawRefused, kWhyBadSize, kWhySplit, kWhyCount };
const char *const kWhyName[kWhyCount] = {"not path 1", "packet too short", "register list is not ST/RGBAQ/XYZ(F)2", "no PRE in tag", "NLOOP out of range", "primitive is not triangles/strip",
                                       "ADC vertex", "batch switch off", "half-built primitive in the GS queue", "draw goes to the CPU rasteriser", "hw::draw_strips refused", "bad batch size", "(info, not a failure) multi-tag packet cut into pieces"};
std::atomic<std::uint64_t> g_why[kWhyCount];
std::atomic<std::uint64_t> g_cmp_done{0}, g_cmp_bad{0}, g_cmp_qwords_bad{0}, g_tried{0}, g_ok{0};
bool debug() {
    static const bool on = [] { const char *e = std::getenv("PS2_RENDER_DEBUG"); return e && *e && *e != '0'; }();
    return on;
}
void why(Why w) { if (debug()) g_why[w].fetch_add(1, std::memory_order_relaxed); }

// Debug: what the packets that did not match look like (VU thread only; the report reads it racily, which is fine for a log).
std::atomic<std::uint64_t> g_path_other[4];
struct Sig { std::uint32_t key; std::uint64_t n; };
Sig g_sig[24];
void note_sig(std::uint64_t d0, std::uint64_t d1, std::uint32_t qwc) {
    if (!debug()) return;
    const std::uint32_t key = (static_cast<std::uint32_t>(d0 >> 58) & 3u) << 28 | (static_cast<std::uint32_t>(d0 >> 60) & 0xFu) << 24 | (static_cast<std::uint32_t>(d0 >> 15) & 1u) << 20 |
                              (static_cast<std::uint32_t>(d0 >> 46) & 1u) << 21 | static_cast<std::uint32_t>(d1 & 0xFFFFu) | (qwc > 255 ? 0xFFu : qwc) << 16;
    Sig *free_slot = nullptr;
    for (Sig &g : g_sig) {
        if (g.n && g.key == key) { ++g.n; return; }
        if (!g.n && !free_slot) free_slot = &g;
    }
    if (free_slot) { free_slot->key = key; free_slot->n = 1; }
}

// ---- the state shadow (VU thread only): the last value of each A+D register the render thread has been given
struct Shadow {
    std::uint64_t value[128];
    bool has[128];
    void clear() { std::memset(has, 0, sizeof has); }
} g_shadow;

void invalidate() {
    g_shadow.clear();
    g_c.shadow_resets.fetch_add(1, std::memory_order_relaxed);
}

// Registers whose A+D write is a plain store into g_state (see gs::write): dropping a write of the value they
// already hold changes nothing but the bookkeeping counters. TEX0/TEX2 are not here: they start CLUT loads.
bool plain_register(std::uint32_t reg) {
    switch (reg) {
    case 0x08: case 0x09:              // CLAMP
    case 0x14: case 0x15:              // TEX1
    case 0x18: case 0x19:              // XYOFFSET
    case 0x1A:                         // PRMODECONT
    case 0x1C:                         // TEXCLUT
    case 0x22:                         // SCANMSK
    case 0x34: case 0x35: case 0x36: case 0x37:  // MIPTBP
    case 0x3B:                         // TEXA
    case 0x3D:                         // FOGCOL
    case 0x40: case 0x41:              // SCISSOR
    case 0x42: case 0x43:              // ALPHA
    case 0x44: case 0x45: case 0x46:   // DIMX, DTHE, COLCLAMP
    case 0x47: case 0x48:              // TEST
    case 0x49:                         // PABE
    case 0x4A: case 0x4B:              // FBA
    case 0x4C: case 0x4D:              // FRAME
    case 0x4E: case 0x4F:              // ZBUF
        return true;
    default: return false;
    }
}

bool tex0_without_clut_load(std::uint32_t reg, std::uint64_t value) { return (reg == 0x06 || reg == 0x07) && ((value >> 61) & 7u) == 0; }

void count_feature(std::uint32_t reg, std::uint64_t v) {
    auto bump = [](std::atomic<std::uint64_t> &c) { c.fetch_add(1, std::memory_order_relaxed); };
    switch (reg) {
    case 0x06: case 0x07: {
        const std::uint32_t psm = static_cast<std::uint32_t>(v >> 20) & 0x3Fu;
        const int k = psm == 0x00 ? 0 : psm == 0x01 ? 1 : psm == 0x02 || psm == 0x0A ? 2 : psm == 0x13 ? 3 : psm == 0x14 ? 4 : 5;
        bump(g_c.tex_psm[k]);
        bump(g_c.tfx[(v >> 35) & 3u]);
        break;
    }
    case 0x42: case 0x43: {
        const bool common = (v & 0xFFu) == 0x44u;  // A=Cs B=Cd C=As D=Cd: (Cs - Cd) * As + Cd
        bump(common ? g_c.alpha_common : g_c.alpha_other);
        break;
    }
    case 0x47: case 0x48:
        if (v & 1u) bump(g_c.atest_on);
        if ((v >> 14) & 1u) bump(g_c.date_on);
        if (!((v >> 16) & 1u)) bump(g_c.ztest_off);
        break;
    case 0x49: if (v & 1u) bump(g_c.pabe_on); break;
    case 0x4A: case 0x4B: if (v & 1u) bump(g_c.fba_on); break;
    case 0x46: if (!(v & 1u)) bump(g_c.colclamp_off); break;
    case 0x45: if (v & 1u) bump(g_c.dither_on); break;
    case 0x4C: case 0x4D: if (v >> 32) bump(g_c.fbmsk_set); break;
    case 0x3D: if (v) bump(g_c.fogcol_set); break;
    default: break;
    }
}

void count_prim(std::uint64_t prim) {
    auto bump = [](std::atomic<std::uint64_t> &c) { c.fetch_add(1, std::memory_order_relaxed); };
    if (prim & 0x10u) bump(g_c.prim_tme);
    if (prim & 0x20u) bump(g_c.prim_fge);
    if (prim & 0x40u) bump(g_c.prim_abe);
    if (prim & 0x80u) bump(g_c.prim_aa1);
    if (prim & 0x100u) bump(g_c.prim_fst);
    if (prim & 0x200u) bump(g_c.prim_ctxt);
    bump((prim & 7u) == 3 ? g_c.prim_tris : g_c.prim_strips);
}

// ---- state packets: one tag, PACKED, A+D, EOP, nothing else
bool state_packet(const std::uint8_t *data, std::uint64_t d0) {
    const std::uint32_t n = static_cast<std::uint32_t>(d0 & 0x7FFFu);
    g_c.state_packets.fetch_add(1, std::memory_order_relaxed);
    g_c.state_writes.fetch_add(n, std::memory_order_relaxed);
    bool plain = true;
    for (std::uint32_t i = 0; i < n && plain; ++i) {
        std::uint64_t q[2];
        std::memcpy(q, data + 16 + static_cast<std::size_t>(i) * 16, 16);
        const std::uint32_t reg = static_cast<std::uint32_t>(q[1]) & 0xFFu;
        plain = plain_register(reg) || tex0_without_clut_load(reg, q[0]);
    }
    if (!plain) {  // a side effect in there (CLUT load, TEXFLUSH, transfer set-up ...): all of it goes through
        invalidate();
        g_c.state_whole.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    static std::uint8_t buf[16 * (1 + kMaxStateWrites)];
    std::uint32_t kept = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        std::uint64_t q[2];
        std::memcpy(q, data + 16 + static_cast<std::size_t>(i) * 16, 16);
        const std::uint32_t reg = static_cast<std::uint32_t>(q[1]) & 0x7Fu;
        if (g_shadow.has[reg] && g_shadow.value[reg] == q[0]) continue;
        g_shadow.has[reg] = true;
        g_shadow.value[reg] = q[0];
        count_feature(reg, q[0]);
        std::memcpy(buf + 16 + static_cast<std::size_t>(kept) * 16, q, 16);
        ++kept;
    }
    g_c.state_dropped.fetch_add(n - kept, std::memory_order_relaxed);
    if (!kept) {
        g_c.state_empty.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (kept == n) return false;  // nothing to drop: the caller posts the original
    const std::uint64_t d1 = [&] { std::uint64_t v; std::memcpy(&v, data + 8, 8); return v; }();
    const std::uint64_t tag0 = (d0 & ~0x7FFFull) | kept, tag[2] = {tag0, d1};
    std::memcpy(buf, tag, 16);
    gs::queue::post(gs::queue::kGif, 1, 1 + kept, buf, (1 + kept) * 16);
    return true;
}

// ---- geometry packets: one tag, PACKED, PRE, ST/RGBAQ/XYZ(F)2, triangles / strip / fan, ADC vertices allowed
}  // namespace

const char *why_name(int w) { return w >= 0 && w < kWhyCount ? kWhyName[w] : "?"; }

int decode_tag(const std::uint8_t *data, std::uint32_t qwc, gs::Vertex *vout, std::uint8_t *adc, std::uint32_t *nloop_out, std::uint64_t *prim_out, bool *xyzf_out) {
    std::uint64_t d0, d1;
    std::memcpy(&d0, data, 8);
    std::memcpy(&d1, data + 8, 8);
    const std::uint32_t nloop = static_cast<std::uint32_t>(d0 & 0x7FFFu);
    const std::uint64_t prim = (d0 >> 47) & 0x7FFu;
    const std::uint32_t type = static_cast<std::uint32_t>(prim) & 7u;
    const bool xyzf = (d1 & 0xFFFull) == 0x412ull;
    if (((d0 >> 58) & 3u) != 0 || ((d0 >> 60) & 0xFu) != 3 || (!xyzf && (d1 & 0xFFFull) != 0x512ull)) return kWhyRegs;
    if (!((d0 >> 46) & 1u)) return kWhyNoPre;
    if (nloop < 3 || nloop > kMaxVertices || qwc != 1u + 3u * nloop) return kWhyNloop;
    if ((type != 3 && type != 4 && type != 5) || (type == 3 && nloop % 3 != 0)) return kWhyType;
    const std::uint8_t *at = data + 16;
    for (std::uint32_t i = 0; i < nloop; ++i, at += 48) {
        std::uint32_t st[4], c[4], xyz[4];
        std::memcpy(st, at, 16);
        std::memcpy(c, at + 16, 16);
        std::memcpy(xyz, at + 32, 16);
        adc[i] = static_cast<std::uint8_t>((xyz[3] >> 15) & 1u);
        gs::Vertex v{};
        v.x = xyz[0] & 0xFFFFu;
        v.y = xyz[1] & 0xFFFFu;
        v.z = xyzf ? (xyz[2] >> 4) & 0xFFFFFFu : xyz[2];
        v.f = xyzf ? static_cast<std::uint8_t>((xyz[3] >> 4) & 0xFFu) : 0;  // XYZ2 batches: patched from the GS fog register
        v.r = static_cast<std::uint8_t>(c[0]);
        v.g = static_cast<std::uint8_t>(c[1]);
        v.b = static_cast<std::uint8_t>(c[2]);
        v.a = static_cast<std::uint8_t>(c[3]);
        std::memcpy(&v.s, &st[0], 4);
        std::memcpy(&v.t, &st[1], 4);
        std::memcpy(&v.q, &st[2], 4);
        vout[i] = v;
    }
    *nloop_out = nloop, *prim_out = prim, *xyzf_out = xyzf;
    return 0;
}

std::uint32_t plan_runs(std::uint32_t type, const gs::Vertex *v, const std::uint8_t *adc, std::uint32_t n, gs::Vertex *out_v, Run *runs, std::uint32_t *out_nv) {
    // GS kick rules (gs.cpp kick/vertex): PRIM resets the queue; the kick of vertex i draws the triangle ending in it unless that vertex had ADC.
    // Strip: triangle i (i >= 2) = v[i-2], v[i-1], v[i]. Fan: v[0], v[i-1], v[i]. List: v[3t..3t+2] (the queue is emptied after every third vertex,
    // drawn or not). Consecutive drawn triangles of a strip form one strip run; single triangles that follow each other are merged into one list run
    // (same draw order, fewer draw calls). The last run of a strip keeps type 4, so the PRIM value the GS keeps afterwards stays the tag's.
    std::uint32_t nv = 0, nr = 0;
    auto add = [&](std::uint32_t t, std::uint32_t a, std::uint32_t b, std::uint32_t c) {  // a triangle of the list kind: extend or open a list run
        if (nr && runs[nr - 1].type == 3 && runs[nr - 1].first + runs[nr - 1].count == nv) {
            // extend the open list run
        } else {
            runs[nr++] = Run{nv, 0, 3};
        }
        out_v[nv++] = v[a], out_v[nv++] = v[b], out_v[nv++] = v[c];
        runs[nr - 1].count += 3;
        (void)t;
    };
    if (type == 3) {
        for (std::uint32_t t = 0; t + 3 <= n; t += 3)
            if (!adc[t + 2]) add(3, t, t + 1, t + 2);
    } else if (type == 5) {
        for (std::uint32_t i = 2; i < n; ++i)
            if (!adc[i]) add(3, 0, i - 1, i);
    } else {
        std::uint32_t i = 2;
        while (i < n) {
            if (adc[i]) { ++i; continue; }
            std::uint32_t e = i;
            while (e + 1 < n && !adc[e + 1]) ++e;  // triangles i..e are drawn
            const std::uint32_t tris = e - i + 1;
            if (tris == 1 && e + 1 < n) {
                add(3, i - 2, i - 1, i);  // a lone triangle that is not the last of the tag: list material
            } else {
                runs[nr++] = Run{nv, tris + 2, 4};
                for (std::uint32_t k = i - 2; k <= e; ++k) out_v[nv++] = v[k];
            }
            i = e + 1;
        }
    }
    *out_nv = nv;
    return nr;
}

namespace {

bool geometry_packet(const std::uint8_t *data, std::uint32_t qwc, std::uint64_t d0, bool xyzf) {
    static gs::Vertex verts[kMaxVertices];
    static std::uint8_t adc[kMaxVertices];
    std::uint32_t nloop = 0;
    std::uint64_t prim = 0;
    bool xyzf2 = false;
    if (const int w = decode_tag(data, qwc, verts, adc, &nloop, &prim, &xyzf2)) { why(static_cast<Why>(w)); return false; }
    (void)d0, (void)xyzf;
    const std::uint32_t type = static_cast<std::uint32_t>(prim) & 7u;
    bool any_adc = false;
    for (std::uint32_t i = 0; i < nloop; ++i) any_adc |= adc[i] != 0;
    static std::uint8_t buf[sizeof(BatchHeader) + 3 * kMaxVertices * sizeof(gs::Vertex) + kMaxVertices * sizeof(Run)];
    if (any_adc) {  // planned form: vertices of the draw runs, then the runs
        static gs::Vertex planned[3 * kMaxVertices];
        static Run runs[kMaxVertices];
        std::uint32_t nv = 0;
        const std::uint32_t nr = plan_runs(type, verts, adc, nloop, planned, runs, &nv);
        if (nr == 0) {  // every kick had ADC (a culled chunk): the GS draws nothing. Consumed; only PRIM/RGBAQ/ST are left unwritten, and every chunk starts with its own PRE
            g_c.adc_dropped.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        const BatchHeader h{nv, type, xyzf2 ? 1u : 0u, nr, prim};
        std::memcpy(buf, &h, sizeof h);
        std::memcpy(buf + sizeof h, planned, static_cast<std::size_t>(nv) * sizeof(gs::Vertex));
        std::memcpy(buf + sizeof h + static_cast<std::size_t>(nv) * sizeof(gs::Vertex), runs, static_cast<std::size_t>(nr) * sizeof(Run));
        std::uint32_t skipped = 0;
        for (std::uint32_t i = 2; i < nloop; ++i) skipped += adc[i] != 0 && (type != 3 || i % 3 == 2);
        count_prim(prim);
        g_c.adc_batches.fetch_add(1, std::memory_order_relaxed);
        g_c.adc_runs.fetch_add(nr, std::memory_order_relaxed);
        g_c.adc_skipped_tris.fetch_add(skipped, std::memory_order_relaxed);
        g_c.batches.fetch_add(1, std::memory_order_relaxed);
        g_c.batch_vertices.fetch_add(nv, std::memory_order_relaxed);
        gs::queue::post(gs::queue::kNativeBatch, 0, 0, buf, static_cast<std::uint32_t>(sizeof h + static_cast<std::size_t>(nv) * sizeof(gs::Vertex) + static_cast<std::size_t>(nr) * sizeof(Run)));
        return true;
    }
    if (type == 5) { why(kWhyType); return false; }  // fans without ADC: not seen, left to the GIF path
    const BatchHeader h{nloop, type, xyzf2 ? 1u : 0u, 0, prim};
    std::memcpy(buf, &h, sizeof h);
    std::memcpy(buf + sizeof h, verts, static_cast<std::size_t>(nloop) * sizeof(gs::Vertex));
    if (debug() && g_c.batches.load(std::memory_order_relaxed) % 16 == 0) {  // oracle compare: the batch rebuilt as a GIF packet must equal the packet it came from
        static VertexView view[kMaxVertices];
        static std::uint8_t packet[16 * (1 + 3 * kMaxVertices)];
        for (std::uint32_t i = 0; i < nloop; ++i) {
            const gs::Vertex &sv = verts[i];
            view[i] = VertexView{sv.x, sv.y, sv.z, sv.f, {sv.r, sv.g, sv.b, sv.a}, sv.s, sv.t, sv.q};
        }
        rebuild_packet(h, view, packet);
        std::uint64_t bad = 0;
        for (std::uint32_t q = 1; q < qwc; ++q)
            if (std::memcmp(packet + 16 * q, data + 16 * q, 16) != 0) ++bad;
        // the tag differs in bits the batch does not keep (EOP is always set, FLG/NREG fixed): only the vertices are compared
        g_cmp_done.fetch_add(1, std::memory_order_relaxed);
        if (bad) { g_cmp_bad.fetch_add(1, std::memory_order_relaxed); g_cmp_qwords_bad.fetch_add(bad, std::memory_order_relaxed); }
    }
    count_prim(prim);
    g_c.batches.fetch_add(1, std::memory_order_relaxed);
    g_c.batch_vertices.fetch_add(nloop, std::memory_order_relaxed);
    gs::queue::post(gs::queue::kNativeBatch, 0, 0, buf, static_cast<std::uint32_t>(sizeof h + static_cast<std::size_t>(nloop) * sizeof(gs::Vertex)));
    return true;
}

}  // namespace

bool native() {
    static const bool on = [] {
        const char *e = std::getenv("PS2_RENDERER");
        const bool b = e && std::strcmp(e, "native") == 0;
        std::fprintf(stderr, "[render] PS2_RENDERER %s (VU1 chunks as batches built on the VU thread, identical GS state writes dropped; needs PS2_GS=hw and the threaded VU)\n",
                     b ? "native" : "off");
        return b;
    }();
    return on;
}

// ---- multi-tag packets (what the VU1 programs really kick: state tags and geometry tags in one XGKICK, EOP only on the last).
// Each tag is a complete unit for the GS, so the packet is cut at tag borders and every piece goes the way a single-tag packet would:
// state pieces drop identical writes, geometry pieces become batches, anything else is forwarded as it was (the shadow is forgotten).
// EOP is set on every piece: PATH1 has no arbitration, so it only marks the end of a piece for the GIF walker.
static bool split_packet(const std::uint8_t *data, std::uint32_t qwc) {
    struct Seg { std::uint32_t at, len; };
    Seg seg[64];
    std::uint32_t n = 0;
    for (std::uint32_t q = 0; q < qwc;) {
        if (n == 64) return false;
        std::uint64_t d0;
        std::memcpy(&d0, data + 16 * static_cast<std::size_t>(q), 8);
        const std::uint32_t nloop = static_cast<std::uint32_t>(d0 & 0x7FFFu), flg = static_cast<std::uint32_t>(d0 >> 58) & 3u;
        std::uint32_t nreg = static_cast<std::uint32_t>(d0 >> 60) & 0xFu;
        if (!nreg) nreg = 16;
        const std::uint32_t body = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        if (flg == 3 || q + 1 + body > qwc) return false;  // reserved format or a tag that runs past the packet: the GIF walker decides
        seg[n++] = {q, 1 + body};
        q += 1 + body;
    }
    if (n < 2) return false;
    static std::uint8_t piece[16 * (1 + 3 * kMaxVertices) + 16];
    for (std::uint32_t i = 0; i < n; ++i) {
        if (seg[i].len > 1 + 3 * kMaxVertices) {  // too big for the piece buffer: forward from the original, tag untouched
            gs::queue::post(gs::queue::kGif, 1, seg[i].len, data + 16 * static_cast<std::size_t>(seg[i].at), seg[i].len * 16);
            invalidate();
            continue;
        }
        std::memcpy(piece, data + 16 * static_cast<std::size_t>(seg[i].at), 16 * static_cast<std::size_t>(seg[i].len));
        std::uint64_t d0, d1;
        std::memcpy(&d0, piece, 8);
        std::memcpy(&d1, piece + 8, 8);
        d0 |= 1ull << 15;
        std::memcpy(piece, &d0, 8);
        const std::uint32_t nloop = static_cast<std::uint32_t>(d0 & 0x7FFFu), flg = static_cast<std::uint32_t>(d0 >> 58) & 3u, nreg = static_cast<std::uint32_t>(d0 >> 60) & 0xFu;
        bool done = false;
        if (flg == 0 && nreg == 1 && (d1 & 0xFu) == 0xEu && nloop >= 1 && nloop <= kMaxStateWrites && !((d0 >> 46) & 1u))
            done = state_packet(piece, d0);
        else if (flg == 0 && nreg == 3 && ((d1 & 0xFFFull) == 0x512ull || (d1 & 0xFFFull) == 0x412ull)) {
            done = geometry_packet(piece, seg[i].len, d0, (d1 & 0xFFFull) == 0x412ull);
            if (!done) g_c.geom_forwarded.fetch_add(1, std::memory_order_relaxed);
        } else {
            note_sig(d0, d1, seg[i].len);
            why(kWhyRegs);
            g_c.other_packets.fetch_add(1, std::memory_order_relaxed);
            invalidate();
        }
        if (!done) gs::queue::post(gs::queue::kGif, 1, seg[i].len, piece, seg[i].len * 16);
    }
    if (debug()) g_why[kWhySplit].fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool vu_packet(int path, const std::uint8_t *data, std::uint32_t qwc) {
    if (!native() || gs::queue::role() != gs::queue::Role::Vu) return false;
    if (path != 1 || qwc < 2) {
        why(path != 1 ? kWhyPath : kWhyShort);
        if (debug() && path >= 0 && path < 4) g_path_other[path].fetch_add(1, std::memory_order_relaxed);
        g_c.other_packets.fetch_add(1, std::memory_order_relaxed);
        invalidate();
        return false;
    }
    std::uint64_t d0, d1;
    std::memcpy(&d0, data, 8);
    std::memcpy(&d1, data + 8, 8);
    const std::uint32_t nloop = static_cast<std::uint32_t>(d0 & 0x7FFFu), flg = static_cast<std::uint32_t>(d0 >> 58) & 3u, nreg = static_cast<std::uint32_t>(d0 >> 60) & 0xFu;
    const bool eop = (d0 >> 15) & 1u;
    if (flg == 0 && eop && nreg == 1 && (d1 & 0xFu) == 0xEu && nloop >= 1 && nloop <= kMaxStateWrites && qwc == 1u + nloop && !((d0 >> 46) & 1u))
        return state_packet(data, d0);
    if (flg == 0 && eop && nreg == 3 && ((d1 & 0xFFFull) == 0x512ull || (d1 & 0xFFFull) == 0x412ull)) {
        if (geometry_packet(data, qwc, d0, (d1 & 0xFFFull) == 0x412ull)) return true;
        g_c.geom_forwarded.fetch_add(1, std::memory_order_relaxed);
        return false;  // only ST/RGBAQ/XYZ2 writes: no context register changes, the shadow stays valid
    }
    if (split_packet(data, qwc)) return true;
    note_sig(d0, d1, qwc);
    why(kWhyRegs);
    g_c.other_packets.fetch_add(1, std::memory_order_relaxed);
    invalidate();
    return false;
}

void note_other(std::uint32_t type) {
    if (!native()) return;
    using namespace gs::queue;
    switch (type) {
    case kGif: case kVif1: case kVif1Write: case kPath3Idle: case kVuFence: case kVblank: case kPresent: case kDownload: case kDownloadAsync: return;
    default: invalidate(); return;
    }
}

void rebuild_packet(const BatchHeader &h, const VertexView *v, std::uint8_t *out) {
    const std::uint64_t d0 = (h.nloop & 0x7FFFull) | (1ull << 15) | (1ull << 46) | ((h.prim & 0x7FFull) << 47) | (3ull << 60), d1 = h.xyzf ? 0x412 : 0x512;
    std::memcpy(out, &d0, 8);
    std::memcpy(out + 8, &d1, 8);
    std::uint8_t *at = out + 16;
    for (std::uint32_t i = 0; i < h.nloop; ++i, at += 48) {
        std::uint32_t st[4] = {0, 0, 0, 0}, xyz[4] = {v[i].x, v[i].y, h.xyzf ? v[i].z << 4 : v[i].z, h.xyzf ? (v[i].f & 0xFFu) << 4 : 0};
        std::memcpy(&st[0], &v[i].s, 4);
        std::memcpy(&st[1], &v[i].t, 4);
        std::memcpy(&st[2], &v[i].q, 4);
        std::memcpy(at, st, 16);
        std::memcpy(at + 16, v[i].rgba, 16);
        std::memcpy(at + 32, xyz, 16);
    }
}

void apply_batch(const std::uint8_t *payload, std::uint32_t bytes) {
    BatchHeader h;
    if (bytes < sizeof h) return;
    std::memcpy(&h, payload, sizeof h);
    if (h.pad) {  // planned form (a chunk with ADC vertices): h.nloop vertices, then h.pad draw runs; every run is a batch of its own
        if (h.nloop < 3 || h.nloop > 3 * kMaxVertices || h.pad > kMaxVertices || bytes != sizeof h + static_cast<std::size_t>(h.nloop) * sizeof(gs::Vertex) + static_cast<std::size_t>(h.pad) * sizeof(Run)) { why(kWhyBadSize); return; }
        static gs::Vertex pv[3 * kMaxVertices];
        static Run runs[kMaxVertices];
        std::memcpy(pv, payload + sizeof h, static_cast<std::size_t>(h.nloop) * sizeof(gs::Vertex));
        std::memcpy(runs, payload + sizeof h + static_cast<std::size_t>(h.nloop) * sizeof(gs::Vertex), static_cast<std::size_t>(h.pad) * sizeof(Run));
        for (std::uint32_t r = 0; r < h.pad; ++r) {
            const Run &run = runs[r];
            if (run.first + run.count > h.nloop || run.count < 3 || (run.type != 3 && run.type != 4)) { why(kWhyBadSize); continue; }
            const std::uint64_t prim = (h.prim & ~7ull) | run.type;
            if (debug()) g_tried.fetch_add(1, std::memory_order_relaxed);
            if (gs::native_vertices(pv + run.first, run.count, prim, h.xyzf != 0)) {
                if (debug()) g_ok.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (debug()) {
                const int w = gs::native_why;
                why(w == 1 ? kWhyBatchOff : w == 2 ? kWhyBusy : w == 3 ? kWhyCpuDraw : w == 4 ? kWhyDrawRefused : kWhyType);
            }
            g_c.batch_fallbacks.fetch_add(1, std::memory_order_relaxed);
            static VertexView view[3 * kMaxVertices];
            static std::uint8_t packet[16 * (1 + 3 * 3 * kMaxVertices)];
            for (std::uint32_t i = 0; i < run.count; ++i) {
                const gs::Vertex &s = pv[run.first + i];
                view[i] = VertexView{s.x, s.y, s.z, s.f, {s.r, s.g, s.b, s.a}, s.s, s.t, s.q};
            }
            BatchHeader rh = h;
            rh.nloop = run.count, rh.pad = 0, rh.prim = prim;
            rebuild_packet(rh, view, packet);
            gif::render(1, packet, 1 + 3 * run.count);
        }
        return;
    }
    if (h.nloop < 3 || h.nloop > kMaxVertices || bytes != sizeof h + static_cast<std::size_t>(h.nloop) * sizeof(gs::Vertex)) { why(kWhyBadSize); return; }
    static gs::Vertex verts[kMaxVertices];
    std::memcpy(verts, payload + sizeof h, static_cast<std::size_t>(h.nloop) * sizeof(gs::Vertex));
    if (debug()) g_tried.fetch_add(1, std::memory_order_relaxed);
    if (gs::native_vertices(verts, h.nloop, h.prim, h.xyzf != 0)) {
        if (debug()) g_ok.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (debug()) {
        const int w = gs::native_why;
        why(w == 1 ? kWhyBatchOff : w == 2 ? kWhyBusy : w == 3 ? kWhyCpuDraw : w == 4 ? kWhyDrawRefused : kWhyType);
    }
    // Not drawable natively (CPU raster draw, vertex outside the GS range, a half-built primitive): the packet the
    // old path would have walked, rebuilt from the same vertices.
    g_c.batch_fallbacks.fetch_add(1, std::memory_order_relaxed);
    static VertexView view[kMaxVertices];
    static std::uint8_t packet[16 * (1 + 3 * kMaxVertices)];
    for (std::uint32_t i = 0; i < h.nloop; ++i) {
        const gs::Vertex &s = verts[i];
        view[i] = VertexView{s.x, s.y, s.z, s.f, {s.r, s.g, s.b, s.a}, s.s, s.t, s.q};
    }
    rebuild_packet(h, view, packet);
    gif::render(1, packet, 1 + 3 * h.nloop);
}

void report() {
    model_report();
    if (!native()) return;
    if (debug()) {
        auto t = [](std::atomic<std::uint64_t> &c) { return static_cast<unsigned long long>(c.exchange(0, std::memory_order_relaxed)); };
        std::string line;
        char part[120];
        for (int i = 0; i < kWhyCount; ++i)
            if (const unsigned long long n = t(g_why[i])) { std::snprintf(part, sizeof part, "%s%s %llu", line.empty() ? "" : "; ", kWhyName[i], n); line += part; }
        std::fprintf(stderr, "[render-debug] native draw: tried %llu, succeeded %llu; oracle compare (batch rebuilt vs original packet): %llu sampled, %llu differ (%llu qwords); fell back / not converted because: %s\n",
                     t(g_tried), t(g_ok), t(g_cmp_done), t(g_cmp_bad), t(g_cmp_qwords_bad), line.empty() ? "nothing" : line.c_str());
    }
    if (debug()) {
        std::string line;
        char part[96];
        for (int i = 0; i < 4; ++i)
            if (const unsigned long long n = g_path_other[i].exchange(0, std::memory_order_relaxed)) { std::snprintf(part, sizeof part, "%spath %d: %llu", line.empty() ? "" : ", ", i, n); line += part; }
        std::string sigs;
        for (int k = 0; k < 6; ++k) {  // the six most common first-tag signatures, then cleared
            Sig *best = nullptr;
            for (Sig &g : g_sig) if (g.n && (!best || g.n > best->n)) best = &g;
            if (!best) break;
            std::snprintf(part, sizeof part, "%s[flg %u nreg %u eop %u pre %u regs %04X qwc %u] x%llu", sigs.empty() ? "" : " ", (best->key >> 28) & 3u, (best->key >> 24) & 0xFu, (best->key >> 20) & 1u,
                          (best->key >> 21) & 1u, best->key & 0xFFFFu, (best->key >> 16) & 0xFFu, static_cast<unsigned long long>(best->n));
            sigs += part;
            best->n = 0;
        }
        for (Sig &g : g_sig) g.n = 0;
        std::fprintf(stderr, "[render-debug] packets that were not path 1: %s; first-tag signatures of path-1 packets that were not converted: %s\n", line.empty() ? "none" : line.c_str(), sigs.empty() ? "none" : sigs.c_str());
    }
    auto take = [](std::atomic<std::uint64_t> &c) { return static_cast<unsigned long long>(c.exchange(0, std::memory_order_relaxed)); };
    const unsigned long long batches = take(g_c.batches), verts = take(g_c.batch_vertices), fb = take(g_c.batch_fallbacks), fwd = take(g_c.geom_forwarded);
    const unsigned long long adcb = take(g_c.adc_batches), adcr = take(g_c.adc_runs), adcs = take(g_c.adc_skipped_tris), adcd = take(g_c.adc_dropped);
    const unsigned long long sp = take(g_c.state_packets), sw = take(g_c.state_writes), sd = take(g_c.state_dropped), whole = take(g_c.state_whole), empty = take(g_c.state_empty);
    const unsigned long long other = take(g_c.other_packets), resets = take(g_c.shadow_resets);
    std::fprintf(stderr,
                 "[render] native since last: %llu batches (%llu vertices; %llu came back as GIF packets, %llu geometry packets never converted; %llu had ADC vertices -> %llu draw runs, %llu kicks skipped; %llu all-ADC chunks dropped); state: %llu packets, %llu writes, %llu dropped (%.0f%%), "
                 "%llu packets dropped whole, %llu forwarded whole (side effects); %llu other packets, shadow forgotten %llu times\n",
                 batches, verts, fb, fwd, adcb, adcr, adcs, adcd, sp, sw, sd, sw ? 100.0 * static_cast<double>(sd) / static_cast<double>(sw) : 0.0, empty, whole, other, resets);
    std::fprintf(stderr,
                 "[render] GS features in changed state: TEX0 psm CT32 %llu CT24 %llu CT16 %llu T8 %llu T4 %llu other %llu; TFX modulate %llu decal %llu highlight %llu highlight2 %llu; "
                 "ALPHA common %llu other %llu; alpha test %llu, DATE %llu, no Z test %llu; PABE %llu FBA %llu; COLCLAMP off %llu dither %llu FBMSK %llu FOGCOL %llu; "
                 "prims: tris %llu strips %llu, TME %llu FGE %llu ABE %llu AA1 %llu FST %llu CTXT %llu\n",
                 take(g_c.tex_psm[0]), take(g_c.tex_psm[1]), take(g_c.tex_psm[2]), take(g_c.tex_psm[3]), take(g_c.tex_psm[4]), take(g_c.tex_psm[5]),
                 take(g_c.tfx[0]), take(g_c.tfx[1]), take(g_c.tfx[2]), take(g_c.tfx[3]), take(g_c.alpha_common), take(g_c.alpha_other), take(g_c.atest_on), take(g_c.date_on),
                 take(g_c.ztest_off), take(g_c.pabe_on), take(g_c.fba_on), take(g_c.colclamp_off), take(g_c.dither_on), take(g_c.fbmsk_set), take(g_c.fogcol_set), take(g_c.prim_tris),
                 take(g_c.prim_strips), take(g_c.prim_tme), take(g_c.prim_fge), take(g_c.prim_abe), take(g_c.prim_aa1), take(g_c.prim_fst), take(g_c.prim_ctxt));
}

}
