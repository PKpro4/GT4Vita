#include "render.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

}  // namespace

bool shadow_on() { return on(); }

void model_shadow(const std::uint8_t *mem, std::uint32_t top, const std::vector<std::vector<std::uint8_t>> &kicks) {
    ++g.chunks;
    // the geometry kick is the last one whose tag is PACKED with 3 registers and NLOOP vertices (the state packet, when kicked, comes first)
    const std::vector<std::uint8_t> *geo = nullptr;
    for (const auto &k : kicks)
        if (k.size() >= 16 && ((k.size() / 16) - 1) % 3 == 0 && (((qw_w(k.data(), 0, 1) >> 28) & 0xFu) == 0 || true)) {
            std::uint64_t d0;
            std::memcpy(&d0, k.data(), 8);
            if (((d0 >> 58) & 3u) == 0 && ((d0 >> 60) & 0xFu) == 3) geo = &k;
        }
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
    const Q4 M0 = qw(mem, top + 0xC1), M1 = qw(mem, top + 0xC2), M2 = qw(mem, top + 0xC3), M3 = qw(mem, top + 0xC4);
    const Q4 S = qw(mem, top + 0xC5), O = qw(mem, top + 0xC6), C = qw(mem, top + 0xC7);
    std::uint32_t k = 0;
    const std::uint8_t *out = geo->data() + 16;
    std::vector<Q4> scr(nloop);
    std::vector<std::uint8_t> adc(nloop);
    std::uint32_t at = 0;
    for (std::uint32_t s = 0; s < nstrips; ++s) {
        const std::uint32_t len = qw_w(mem, top + 0x41 + s, 3) / 3 + 2;
        for (std::uint32_t v = 0; v < len; ++v, ++k, ++at) {
            const Q4 p = qw(mem, top + k), st = qw(mem, top + 0x40 + k), col = qw(mem, top + 0x80 + k);
            Q4 c;
            for (int l = 0; l < 4; ++l) {
                float a = M3.v[l];
                a = a + p.v[0] * M0.v[l];
                a = a + p.v[1] * M1.v[l];
                a = a + p.v[2] * M2.v[l];
                c.v[l] = a;
            }
            const float q = 1.0f / c.v[3];
            Q4 r;
            for (int l = 0; l < 4; ++l) {
                const float cc = c.v[l] < C.v[l] ? c.v[l] : C.v[l];
                r.v[l] = (cc * q) * S.v[l] + O.v[l];
            }
            scr[at] = r;
            adc[at] = v < 2;
            // compare with the kicked vertex `at`: ST (s*q, t*q, q), RGBAQ, XYZF
            const std::uint8_t *vo = out + 48u * at;
            float ost[3];
            std::memcpy(ost, vo, 12);
            const float mst[3] = {st.v[0] * q, st.v[1] * q, q};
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
            const std::int32_t m[3] = {ftoi4(r.v[0]), ftoi4(r.v[1]), ftoi4(r.v[2])};
            for (int l = 0; l < 3; ++l) bucket(l, static_cast<long long>(static_cast<std::int32_t>(w[l])) - m[l]);
            const std::int32_t mf = ftoi4(r.v[3]);
            bucket(3, static_cast<long long>(w[3] & 0x7FFFu) - (mf & 0x7FFF));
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
            const Q4 &a = scr[i - 2], &b = scr[i - 1], &c = scr[i];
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
