// PC unit harness for the hand-written VU1 entry 27A8 (engine/games/gt4/vu1_natives.cpp):
// random chunks, translated program vs native program, compare everything.
// Synthetic data only; no game data, no emulator.
#include "ps2/vu_ops.hpp"
#include "vu1_natives.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace gen {
void vu1_936075FFBE07F724(ps2::Vu0Regs &r, std::uint8_t *mem);
}

using namespace ps2;

static std::uint8_t *g_mem;
static std::vector<std::uint32_t> g_kicks;       // address, then the packet bytes as words
static long long g_escape = -1;

namespace ps2::vu {
void kick(int, std::uint32_t address) {
    g_kicks.push_back(address);
    const std::uint8_t *q = g_mem + (address & 1023u) * 16u;
    std::uint32_t w[4];
    std::memcpy(w, q, 16);
    const std::uint32_t nloop = w[0] & 0x7FFFu, nreg = (w[1] >> 28) ? (w[1] >> 28) : 16u;
    std::uint32_t qw = 1 + nloop * nreg;
    if (qw > 400) qw = 400;
    for (std::uint32_t i = 0; i < qw; ++i)
        for (int k = 0; k < 4; ++k) {
            std::uint32_t v;
            std::memcpy(&v, g_mem + ((address + i) & 1023u) * 16u + k * 4, 4);
            g_kicks.push_back(v);
        }
}
std::uint32_t top(int) { return 0; }
std::uint32_t itop(int) { return 0; }
void interpret(int, std::uint32_t pc) { g_escape = pc; }
}

static std::uint64_t rs = 0x9E3779B97F4A7C15ull;
static std::uint32_t rnd() {
    rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
    return static_cast<std::uint32_t>(rs >> 16);
}
static float frnd(float lo, float hi) { return lo + (hi - lo) * (static_cast<float>(rnd() & 0xFFFFFF) / 16777216.0f); }
static std::uint32_t fb(float f) { std::uint32_t u; std::memcpy(&u, &f, 4); return u; }

enum Mode { kInside, kRandom, kMirror, kCollapsed, kExtreme, kOnPlane, kZeroW, kNear, kOutside, kModes };

static float extreme() {
    switch (rnd() % 8) {
    case 0: return 0.0f;
    case 1: return -0.0f;
    case 2: return 3.0e38f;
    case 3: return -3.0e38f;
    case 4: return 1e-30f;
    case 5: { std::uint32_t d = rnd() & 0x7FFFFFu; float f; std::memcpy(&f, &d, 4); return f; }  // denormal
    case 6: return frnd(-1e6f, 1e6f);
    default: return frnd(-100.f, 100.f);
    }
}

struct Chunk {
    std::uint8_t mem[16384];
    Vu0Regs r;
};

static void put(std::uint8_t *mem, std::uint32_t qi, std::uint32_t x, std::uint32_t y, std::uint32_t z, std::uint32_t w) {
    std::uint32_t v[4] = {x, y, z, w};
    std::memcpy(mem + (qi & 1023u) * 16u, v, 16);
}

static void make(Chunk &c, int mode) {
    for (int i = 0; i < 16384; i += 4) { std::uint32_t v = rnd() * 2654435761u; std::memcpy(c.mem + i, &v, 4); }
    std::memset(&c.r, 0, sizeof c.r);
    for (auto &q : c.r.vf) for (auto &w : q.w) w = rnd();
    for (auto &v : c.r.vi) v = static_cast<std::uint16_t>(rnd());
    c.r.q = rnd(); c.r.p = rnd(); c.r.i = rnd(); c.r.r = rnd(); c.r.mac = rnd() & 0xFFFF; c.r.status = rnd() & 0xFFF;
    c.r.clip = rnd() & 0xFFFFFF; c.r.cmsar0 = rnd(); c.r.tpc = rnd();
    c.r.vf[0] = Reg128{}; c.r.vf[0].w[3] = 0x3F800000u;

    std::uint32_t top = (rnd() % 16 == 0) ? 435 : (rnd() % 8 == 0 ? rnd() % 1024 : rnd() % 200);
    std::uint32_t strips = 1 + rnd() % 4, len[8], n = 0;
    const int maxn = (rnd() % 4 == 0) ? 62 : 24;
    for (std::uint32_t s = 0; s < strips; ++s) { len[s] = 3 + rnd() % 12; if (n + len[s] > (std::uint32_t)maxn) { strips = s ? s : 1; if (!s) len[0] = 3; break; } n += len[s]; }
    n = 0; for (std::uint32_t s = 0; s < strips; ++s) n += len[s];

    // matrix: M0..M3 in vf28..31, scale vf25, offset vf26, clamp vf24, guard vf23
    float a = frnd(0.2f, 2.f), b = frnd(0.2f, 2.f);
    auto setv = [&](int reg, float x, float y, float z, float w) { c.r.vf[reg].w[0] = fb(x); c.r.vf[reg].w[1] = fb(y); c.r.vf[reg].w[2] = fb(z); c.r.vf[reg].w[3] = fb(w); };
    setv(28, a, 0, 0, 0); setv(29, 0, b, 0, 0); setv(30, 0, 0, frnd(0.1f, 1.f), 1.f); setv(31, 0, 0, 0.5f, frnd(1.5f, 3.f));
    setv(25, 1000, -800, 8.0e5f, 255); setv(26, 2048, 2048, 4.0e6f, 0); setv(24, 4095.f, 4095.f, 1.6e7f, 4095.f); setv(23, 4, 4, 4, 4);
    if (mode == kMirror) c.r.vf[28].w[0] = fb(-a);
    if (mode == kRandom || mode == kExtreme) for (int rg : {28, 29, 30, 31}) for (int k = 0; k < 4; ++k) c.r.vf[rg].w[k] = fb(mode == kExtreme ? extreme() : frnd(-3, 3));
    if (mode == kZeroW) { setv(30, 0, 0, 0, 0); setv(31, 0, 0, 0, (rnd() & 1) ? 0.f : 1.f); }
    if (mode == kOnPlane) { setv(28, 1, 0, 0, 0); setv(29, 0, 1, 0, 0); setv(30, 0, 0, 0, 0); setv(31, 0, 0, 0, 1); }
    if (rnd() % 3 == 0) { for (int k = 0; k < 4; ++k) { c.r.vf[25].w[k] = fb(frnd(-2000, 2000)); c.r.vf[26].w[k] = fb(frnd(-5000, 5000)); } }
    if (rnd() % 6 == 0) for (int k = 0; k < 4; ++k) c.r.vf[24].w[k] = fb(extreme());
    if (rnd() % 8 == 0) for (int k = 0; k < 4; ++k) c.r.vf[25].w[k] = fb(extreme());

    float cx = frnd(-.5f, .5f), cy = frnd(-.5f, .5f);
    for (std::uint32_t k = 0; k < n + 6; ++k) {
        float x, y, z;
        switch (mode) {
        case kMirror: case kInside: x = cx + frnd(-.4f, .4f); y = cy + frnd(-.4f, .4f); z = frnd(0.f, 3.f); break;
        case kOutside: x = frnd(5, 9); y = frnd(-.3f, .3f); z = frnd(0.f, 3.f); if (rnd() % 5 == 0) x = frnd(-.3f, .3f); break;
        case kNear: x = frnd(-3, 3); y = frnd(-3, 3); z = frnd(-2, 5); break;
        case kCollapsed: x = cx; y = cy; z = 1.f; break;
        case kOnPlane: { const float e[5] = {1.f, -1.f, 0.f, 0.5f, 1.0000001f}; x = e[rnd() % 5]; y = e[rnd() % 5]; z = e[rnd() % 5]; break; }
        case kExtreme: x = extreme(); y = extreme(); z = extreme(); break;
        default: x = frnd(-2, 2); y = frnd(-2, 2); z = frnd(-2, 2);
        }
        put(c.mem, top + k, fb(x), fb(y), fb(z), rnd());
    }
    std::uint32_t k = 0;
    for (std::uint32_t k2 = 0; k2 < n + 4; ++k2) {
        std::uint32_t sx = (rnd() % 20 == 0) ? fb(extreme()) : fb(frnd(0, 1)), sy = (rnd() % 20 == 0) ? fb(extreme()) : fb(frnd(0, 1));
        put(c.mem, top + 64 + k2, sx, sy, rnd(), rnd());
        put(c.mem, top + 128 + k2, rnd() & 255, rnd() & 255, rnd() & 255, rnd() % 256);
        (void)k;
    }
    // strip count / table in the w words
    auto setw = [&](std::uint32_t qi, std::uint32_t w16) { std::uint32_t v = (rnd() & 0xFFFF0000u) | w16; std::memcpy(c.mem + (qi & 1023u) * 16u + 12, &v, 4); };
    setw(top + 64, strips);
    for (std::uint32_t s = 0; s < strips; ++s) setw(top + 65 + s, 3 * (len[s] - 2));
    // GIF tag
    put(c.mem, top + 192, n | 0x8000u | (rnd() & 0x7FFF0000u), 0x00412000u | (3u << 28) | 0x0C000000u * (rnd() & 1) | (rnd() & 0x3FF), 0x412, rnd());
    // state packet at TOP+0xD9 (A+D)
    put(c.mem, top + 0xD9, 4u | 0x8000u, 0x1000u << 16 | 0xE0000000u >> 0, 0xE, 0);
    std::uint32_t g1[4] = {1u | 0x8000u, 0x10000000u | 0x0u, 0xE, 0}; (void)g1;
    put(c.mem, top + 0xD9, 3u | 0x8000u, 0x10000000u, 0xE, 0);
    // registers as the stub leaves them
    c.r.vi[2] = static_cast<std::uint16_t>(top + 1);
    c.r.vi[14] = (rnd() & 1) ? static_cast<std::uint16_t>(top + 0xD9) : 0;
    std::memcpy(&c.r.vf[2], c.mem + (top & 1023u) * 16u, 16);
}

static bool same(const Chunk &a, const Chunk &b, const std::vector<std::uint32_t> &ka, const std::vector<std::uint32_t> &kb, long long ea, long long eb, std::string &why) {
    char t[160];
    if (std::memcmp(a.mem, b.mem, 16384)) {
        int i = 0; while (a.mem[i] == b.mem[i]) ++i;
        std::snprintf(t, sizeof t, "memory byte %d (qword %d): %02X vs %02X", i, i / 16, a.mem[i], b.mem[i]); why = t; return false;
    }
    for (int i = 0; i < 32; ++i) if (std::memcmp(&a.r.vf[i], &b.r.vf[i], 16)) { std::snprintf(t, sizeof t, "vf%d", i); why = t; return false; }
    if (std::memcmp(&a.r.acc, &b.r.acc, 16)) { why = "acc"; return false; }
    for (int i = 0; i < 16; ++i) if (a.r.vi[i] != b.r.vi[i]) { std::snprintf(t, sizeof t, "vi%d %04X vs %04X", i, a.r.vi[i], b.r.vi[i]); why = t; return false; }
    if (a.r.q != b.r.q) { why = "q"; return false; }
    if (a.r.p != b.r.p) { why = "p"; return false; }
    if (a.r.i != b.r.i) { why = "i"; return false; }
    if (a.r.r != b.r.r) { why = "r"; return false; }
    if (a.r.mac != b.r.mac) { why = "mac"; return false; }
    if (a.r.clip != b.r.clip) { why = "clip"; return false; }
    if (a.r.tpc != b.r.tpc) { why = "tpc"; return false; }
    if (a.r.cmsar0 != b.r.cmsar0) { why = "cmsar0"; return false; }
    // status is the one register not reproduced (see REPORT.md)
    if (ka != kb) { why = "kicks"; return false; }
    if (ea != eb) { why = "escape"; return false; }
    return true;
}

int main(int argc, char **argv) {
    const long total = argc > 1 ? std::atol(argv[1]) : 100000;
    if (argc > 2) rs ^= std::strtoull(argv[2], nullptr, 0) * 0x9E3779B97F4A7C15ull;
    static Chunk base, ta, na;
    long bad = 0, per_mode[kModes] = {}, fast[kModes] = {};
    for (long it = 0; it < total; ++it) {
        const int mode = static_cast<int>(rnd() % kModes);
        make(base, mode);
        ta = base; na = base;
        g_kicks.clear(); g_escape = -1; g_mem = ta.mem;
        gen::vu1_936075FFBE07F724(ta.r, ta.mem);
        const auto kt = g_kicks; const long long et = g_escape;
        g_kicks.clear(); g_escape = -1; g_mem = na.mem;
        const std::uint64_t before = gt4native::g_counters27A8[gt4native::kChunks];
        gt4native::vu1_27A8(na.r, na.mem);
        const auto kn = g_kicks; const long long en = g_escape;
        ++per_mode[mode];
        if (gt4native::g_counters27A8[gt4native::kChunks] != before) ++fast[mode];
        std::string why;
        if (!same(ta, na, kt, kn, et, en, why)) {
            if (++bad <= 10) std::printf("MISMATCH iter %ld mode %d: %s\n", it, mode, why.c_str());
        }
    }
    const char *names[] = {"inside", "random", "mirror", "collapsed", "extreme", "onplane", "zerow", "near", "outside"};
    std::printf("%ld chunks, %ld mismatches\n", total, bad);
    for (int m = 0; m < kModes; ++m) std::printf("  %-10s %7ld chunks, %7ld ran the native path\n", names[m], per_mode[m], fast[m]);
    const auto *c = gt4native::g_counters27A8;
    std::printf("counters: native chunks %llu, vertices %llu, strips %llu, culled triangles %llu, trivial rejects %llu, clipper fallbacks %llu, shape fallbacks %llu\n",
                (unsigned long long)c[0], (unsigned long long)c[1], (unsigned long long)c[2], (unsigned long long)c[3], (unsigned long long)c[4], (unsigned long long)c[5], (unsigned long long)c[6]);

    // speed: typical chunks (mode inside), memory reused (the programs do not change their inputs), registers reset
    if (argc > 3) {
        const int N = 200000;
        static Chunk set[64];
        for (int i = 0; i < 64; ++i) make(set[i], kInside);
        auto bench = [&](bool native) {
            double best = 1e30;
            for (int pass = 0; pass < 5; ++pass) {
                auto t0 = std::chrono::steady_clock::now();
                for (int rep = 0; rep < N / 64; ++rep)
                    for (int i = 0; i < 64; ++i) {
                        Vu0Regs r = set[i].r; g_mem = set[i].mem; g_kicks.clear();
                        if (native) gt4native::vu1_27A8(r, set[i].mem); else gen::vu1_936075FFBE07F724(r, set[i].mem);
                    }
                const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / ((N / 64) * 64);
                if (us < best) best = us;
            }
            return best;
        };
        const double a = bench(false), b = bench(true);
        std::printf("speed (inside-the-frustum chunks, best of 5): translated %.3f us, native %.3f us, %.2fx\n", a, b, a / b);
    }
    return bad ? 1 : 0;
}
