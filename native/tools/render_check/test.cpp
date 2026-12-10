// PC check of render/render.cpp with stubbed GS queue: no game, no GL. Run: bash native/tools/render_check/build.sh
#include "../../../engine/runtime/src/render/render.hpp"
#include "../../../engine/runtime/src/gs/gs.hpp"
#include "../../../engine/runtime/src/gs/queue.hpp"
#include "../../../engine/runtime/src/gs/gif.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace ps2;

struct Posted { std::uint32_t type, arg0, arg1; std::vector<std::uint8_t> data; };
static std::vector<Posted> g_posts;
static gs::queue::Role g_role = gs::queue::Role::Vu;
int ps2_dummy_why = 0;
namespace ps2::gs { int native_why = 0; }
static bool g_native_ok = true;
static std::vector<gs::Vertex> g_seen;
static bool g_seen_xyzf = false;
static std::vector<std::uint8_t> g_walked;

namespace ps2::gs::queue {
Role &role() { return g_role; }
void post(Type type, std::uint32_t a0, std::uint32_t a1, const void *data, std::uint32_t bytes) {
    g_posts.push_back({type, a0, a1, std::vector<std::uint8_t>(static_cast<const std::uint8_t *>(data), static_cast<const std::uint8_t *>(data) + bytes)});
}
}
namespace ps2::gs { bool native_vertices(Vertex *v, std::uint32_t n, std::uint64_t, bool xyzf) { g_seen.assign(v, v + n); g_seen_xyzf = xyzf; return g_native_ok; } }
namespace ps2::gif { void render(int, const std::uint8_t *d, std::uint32_t q) { g_walked.assign(d, d + q * 16); } }

static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++fails; } } while (0)

static std::vector<std::uint8_t> state_packet(const std::vector<std::pair<std::uint64_t, std::uint64_t>> &w) {
    std::vector<std::uint8_t> p(16 * (1 + w.size()));
    const std::uint64_t d0 = w.size() | (1ull << 15) | (1ull << 60), d1 = 0xE;
    std::memcpy(p.data(), &d0, 8);
    std::memcpy(p.data() + 8, &d1, 8);
    for (std::size_t i = 0; i < w.size(); ++i) {
        std::memcpy(p.data() + 16 + i * 16, &w[i].first, 8);
        std::memcpy(p.data() + 24 + i * 16, &w[i].second, 8);
    }
    return p;
}

static std::vector<std::uint8_t> geometry(std::uint32_t n, std::uint64_t prim, bool adc, unsigned seed, bool xyzf = false) {
    std::srand(seed);
    render::BatchHeader h{n, static_cast<std::uint32_t>(prim & 7), xyzf ? 1u : 0u, 0, prim};
    std::vector<render::VertexView> v(n);
    for (auto &x : v) {
        x.x = std::rand() & 0xFFFF; x.y = std::rand() & 0xFFFF; x.z = static_cast<std::uint32_t>(std::rand()) * 2654435761u;
        if (xyzf) x.z &= 0xFFFFFF;
        x.f = std::rand() & 0xFF;
        for (auto &c : x.rgba) c = std::rand() & 0xFF;
        x.s = std::rand() / 1000.0f; x.t = std::rand() / 777.0f; x.q = 1.0f + std::rand() / 99999.0f;
    }
    std::vector<std::uint8_t> p(16 * (1 + 3 * n));
    render::rebuild_packet(h, v.data(), p.data());
    if (adc) { std::uint32_t w = 0x8000; std::memcpy(p.data() + 16 + 32 + 12, &w, 4); }
    return p;
}

int main() {
    setenv("PS2_RENDERER", "native", 1);
    // state: first packet goes through whole (nothing known), the same again is dropped, a changed one is reduced
    auto a = state_packet({{0x1111, 0x42}, {0x2222, 0x47}, {0x3333, 0x4C}});
    CHECK(!render::vu_packet(1, a.data(), 4) && g_posts.empty() == true);  // all three new: returns false = caller posts the original
    CHECK(render::vu_packet(1, a.data(), 4) && g_posts.empty());           // identical: dropped whole
    auto b = state_packet({{0x1111, 0x42}, {0x9999, 0x47}, {0x3333, 0x4C}});
    CHECK(render::vu_packet(1, b.data(), 4) && g_posts.size() == 1);       // one register changed: reduced packet posted
    if (g_posts.size() == 1) {
        CHECK(g_posts[0].type == gs::queue::kGif && g_posts[0].arg1 == 2 && g_posts[0].data.size() == 32);
        std::uint64_t d0, v, r; std::memcpy(&d0, g_posts[0].data.data(), 8); std::memcpy(&v, g_posts[0].data.data() + 16, 8); std::memcpy(&r, g_posts[0].data.data() + 24, 8);
        CHECK((d0 & 0x7FFF) == 1 && v == 0x9999 && r == 0x47 && (d0 & (1ull << 15)));
    }
    g_posts.clear();
    // a packet with a CLUT load (TEX0 with CLD=1) goes whole and forgets the shadow
    auto c = state_packet({{0x1111, 0x42}, {1ull << 61, 0x06}});
    CHECK(!render::vu_packet(1, c.data(), 3));
    CHECK(!render::vu_packet(1, a.data(), 4));  // shadow was forgotten: nothing may be dropped
    // TEX0 without a CLUT load is a plain store
    auto d = state_packet({{0x77, 0x06}});
    CHECK(!render::vu_packet(1, d.data(), 2));
    CHECK(render::vu_packet(1, d.data(), 2));
    // TEXFLUSH is never dropped
    auto e = state_packet({{0, 0x3F}});
    CHECK(!render::vu_packet(1, e.data(), 2) && !render::vu_packet(1, e.data(), 2));
    // another queue message forgets the shadow
    render::vu_packet(1, a.data(), 4);
    render::note_other(gs::queue::kReset);
    CHECK(!render::vu_packet(1, a.data(), 4));
    render::note_other(gs::queue::kVblank);
    CHECK(render::vu_packet(1, a.data(), 4));
    // geometry: a strip and triangles become batches; the rebuilt packet equals the original
    for (unsigned seed = 1; seed <= 200; ++seed) {
        const bool strip = seed & 1;
        const std::uint32_t n = strip ? 3 + seed % 40 : 3 * (1 + seed % 30);
        const std::uint64_t prim = (strip ? 4 : 3) | (1u << 4) | (1u << 6) | ((seed & 3) << 8);
        auto p = geometry(n, prim, false, seed);
        g_posts.clear();
        CHECK(render::vu_packet(1, p.data(), 1 + 3 * n) && g_posts.size() == 1 && g_posts[0].type == gs::queue::kNativeBatch);
        if (g_posts.size() != 1) continue;
        g_native_ok = (seed % 5) != 0;
        g_walked.clear();
        render::apply_batch(g_posts[0].data.data(), static_cast<std::uint32_t>(g_posts[0].data.size()));
        if (!g_native_ok) {
            CHECK(g_walked.size() == p.size());
            CHECK(g_walked == p);  // the GIF path gets exactly the packet it would have had
        } else {
            CHECK(g_walked.empty());
        }
    }
    // the real GT4 shape: ST, RGBAQ, XYZF2 (REGS 0x412): z is 24 bit, fog per vertex, rebuilt packet equal to the original
    for (unsigned seed = 1; seed <= 200; ++seed) {
        const bool strip = seed & 1;
        const std::uint32_t n = strip ? 3 + seed % 40 : 3 * (1 + seed % 30);
        const std::uint64_t prim = (strip ? 4 : 3) | (1u << 4) | (1u << 5) | ((seed & 3) << 8);
        auto p = geometry(n, prim, false, seed, true);
        CHECK(p[8] == 0x12 && p[9] == 0x04);  // REGS = 0x412
        g_posts.clear();
        CHECK(render::vu_packet(1, p.data(), 1 + 3 * n) && g_posts.size() == 1 && g_posts[0].type == gs::queue::kNativeBatch);
        if (g_posts.size() != 1) continue;
        g_native_ok = (seed % 5) != 0;
        g_walked.clear();
        render::apply_batch(g_posts[0].data.data(), static_cast<std::uint32_t>(g_posts[0].data.size()));
        CHECK(g_seen_xyzf && g_seen.size() == n);
        for (std::uint32_t i = 0; i < n && i < g_seen.size(); ++i) {
            std::uint32_t w2, w3; std::memcpy(&w2, p.data() + 16 + 48 * i + 32 + 8, 4); std::memcpy(&w3, p.data() + 16 + 48 * i + 32 + 12, 4);
            CHECK(g_seen[i].z == ((w2 >> 4) & 0xFFFFFF) && g_seen[i].f == ((w3 >> 4) & 0xFF));
        }
        if (!g_native_ok) CHECK(g_walked == p); else CHECK(g_walked.empty());
    }
    g_native_ok = true;
    // ADC vertex on the first vertex of a strip: converted (planned form, one run of all 6 vertices)
    g_native_ok = true;
    {
        auto p = geometry(6, 4 | 0x10, true, 9);
        g_posts.clear();
        CHECK(render::vu_packet(1, p.data(), 19) && g_posts.size() == 1 && g_posts[0].type == gs::queue::kNativeBatch);
        if (g_posts.size() == 1) { g_seen.clear(); render::apply_batch(g_posts[0].data.data(), static_cast<std::uint32_t>(g_posts[0].data.size())); CHECK(g_seen.size() == 6); }
    }
    // ADC on vertex 3 and 4 of a strip of 8: triangles 3 and 4 are not drawn -> runs: vertices 0..3?? no: drawn triangles 2, 5, 6 -> a lone triangle (list) then a strip of 4
    {
        auto p = geometry(8, 4 | 0x10, false, 11);
        for (int v : {3, 4}) { std::uint32_t w = 0x8000; std::memcpy(p.data() + 16 + 48 * v + 32 + 12, &w, 4); }
        std::vector<gs::Vertex> pv(8);
        std::vector<std::uint8_t> adc{0, 0, 0, 1, 1, 0, 0, 0};
        gs::Vertex vv[8] = {};
        for (int i = 0; i < 8; ++i) vv[i].x = static_cast<std::uint32_t>(i);
        gs::Vertex out[24];
        render::Run runs[8];
        std::uint32_t nv = 0;
        const std::uint32_t nr = render::plan_runs(4, vv, adc.data(), 8, out, runs, &nv);
        CHECK(nr == 2 && runs[0].type == 3 && runs[0].count == 3 && runs[1].type == 4 && runs[1].count == 5);  // triangles drawn: 2, 5, 6, 7
        CHECK(out[0].x == 0 && out[1].x == 1 && out[2].x == 2 && out[3].x == 3 && out[7].x == 7);
        g_posts.clear();
        CHECK(render::vu_packet(1, p.data(), 25) && g_posts.size() == 1 && g_posts[0].type == gs::queue::kNativeBatch);
    }
    // every kick has ADC: nothing is drawn, the chunk is consumed
    {
        auto p = geometry(6, 4 | 0x10, false, 12);
        for (int v = 0; v < 6; ++v) { std::uint32_t w = 0x8000; std::memcpy(p.data() + 16 + 48 * v + 32 + 12, &w, 4); }
        g_posts.clear();
        CHECK(render::vu_packet(1, p.data(), 19) && g_posts.empty());
    }
    // not converted: no PRE, wrong register list, wrong path: all stay GIF packets
    { auto p = geometry(6, 4 | 0x10, false, 9); CHECK(!render::vu_packet(3, p.data(), 19)); }
    { auto p = geometry(6, 4 | 0x10, false, 9); p[8] = 0x13; CHECK(!render::vu_packet(1, p.data(), 19)); }
    // multi-tag packets (state tag without EOP + geometry tag): cut at tag borders, every piece goes its own way
    {
        auto st = state_packet({{0x1111, 0x47}, {0x2222, 0x48}});
        std::uint64_t t0; std::memcpy(&t0, st.data(), 8); t0 &= ~(1ull << 15); std::memcpy(st.data(), &t0, 8);  // EOP off on the first tag
        auto g = geometry(6, 4 | 0x10, false, 21);
        std::vector<std::uint8_t> two(st);
        two.insert(two.end(), g.begin(), g.end());
        g_posts.clear();
        CHECK(render::vu_packet(1, two.data(), 3 + 19));
        CHECK(g_posts.size() == 2 && g_posts[0].type == gs::queue::kGif && g_posts[1].type == gs::queue::kNativeBatch);
        if (g_posts.size() == 2) {  // the state piece keeps both writes (shadow was forgotten above) and has EOP set
            std::uint64_t d0; std::memcpy(&d0, g_posts[0].data.data(), 8);
            CHECK(((d0 >> 15) & 1u) && (d0 & 0x7FFF) == 2 && g_posts[0].data.size() == 48);
        }
        // the same state again plus an ADC geometry piece: state dropped whole, geometry converted
        auto gadc = geometry(6, 4 | 0x10, true, 22);
        std::vector<std::uint8_t> three(st);
        three.insert(three.end(), gadc.begin(), gadc.end());
        g_posts.clear();
        CHECK(render::vu_packet(1, three.data(), 3 + 19));
        CHECK(g_posts.size() == 1 && g_posts[0].type == gs::queue::kNativeBatch);
        // a tag that runs past the end of the packet: left to the GIF walker
        g_posts.clear();
        CHECK(!render::vu_packet(1, two.data(), 3 + 18) && g_posts.empty());
    }
    g_role = gs::queue::Role::Emulation;
    { auto p = geometry(6, 4 | 0x10, false, 9); CHECK(!render::vu_packet(1, p.data(), 19)); }
    render::report();
    std::printf(fails ? "render_check: %d FAILED\n" : "render_check: all checks passed\n", fails);
    return fails != 0;
}
