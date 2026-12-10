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
void vu1_2E09B6FB7B2F8147(ps2::Vu0Regs &r, std::uint8_t *mem);
void vu1_FE9D9CC37BF0D9F7(ps2::Vu0Regs &r, std::uint8_t *mem);
void vu1_53C6FD6DA077A2C8(ps2::Vu0Regs &r, std::uint8_t *mem);
void vu1_93A63E537839C0A0(ps2::Vu0Regs &r, std::uint8_t *mem);
void vu1_9BD2076857599529(ps2::Vu0Regs &r, std::uint8_t *mem);
void vu1_EA8D51D75C3E157A(ps2::Vu0Regs &r, std::uint8_t *mem);
void vu1_7C1969F9A38C9E08(ps2::Vu0Regs &r, std::uint8_t *mem);
void vu1_8173AC7BCA9D4BE3(ps2::Vu0Regs &r, std::uint8_t *mem);
void vu1_89B84D28372F6172(ps2::Vu0Regs &r, std::uint8_t *mem);
void vu1_6CD954479A2A5D0E(ps2::Vu0Regs &r, std::uint8_t *mem);
}

using namespace ps2;

static std::uint8_t *g_mem;
static std::vector<std::uint32_t> g_kicks;       // address, then the packet bytes as words
static long long g_escape = -1;
static std::uint32_t g_top = 0;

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
std::uint32_t top(int) { return g_top; }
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

    std::uint32_t top = (rnd() % 2 == 0) ? 435 : ((rnd() % 16 == 0 && !getenv("NATURAL")) ? rnd() % 1024 : 0);
    g_top = top;
    std::uint32_t strips = 1 + rnd() % 4, len[8], n = 0;
    const int maxn = (rnd() % 4 == 0) ? 63 : 24;
    for (std::uint32_t s = 0; s < strips; ++s) { len[s] = 3 + rnd() % 12; if (n + len[s] > (std::uint32_t)maxn) { strips = s ? s : 1; if (!s) len[0] = 3; break; } n += len[s]; }
    n = 0; for (std::uint32_t s = 0; s < strips; ++s) n += len[s];
    if (!getenv("NATURAL") && rnd() % 6 == 0) { top = (870 - 241 - 3 * n - 6 + rnd() % 12) & 1023u; g_top = top; }  // output ends around qword 870
    if (!getenv("NATURAL") && rnd() % 12 == 0) { top = (top + 1024 - 150 - rnd() % 120) & 1023u; g_top = top; }   // output starts inside the input ranges

    // matrix: M0..M3 in vf28..31, scale vf25, offset vf26, clamp vf24, guard vf23
    float a = frnd(0.2f, 2.f), b = frnd(0.2f, 2.f);
    auto setv = [&](int reg, float x, float y, float z, float w) { c.r.vf[reg].w[0] = fb(x); c.r.vf[reg].w[1] = fb(y); c.r.vf[reg].w[2] = fb(z); c.r.vf[reg].w[3] = fb(w); };
    setv(28, a, 0, 0, 0); setv(29, 0, b, 0, 0); setv(30, 0, 0, frnd(0.1f, 1.f), 1.f); setv(31, 0, 0, 0.5f, frnd(1.5f, 3.f));
    setv(25, 1000, -800, 8.0e5f, 255); setv(26, 2048, 2048, 4.0e6f, 0); setv(24, 4095.f, 4095.f, 1.6e7f, 4095.f); setv(23, 4, 4, 4, 4);
    if (rnd() % 2) setv(23, 0.25f, 0.25f, 0.25f, 1.f);  // guard band: x,y,z scaled down against w (more triangles pass the test)
    if (rnd() % 16 == 0) setv(23, 1.f, 1.f, 0.5f, 0.5f);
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


// ---- entries
using Fn = void (*)(Vu0Regs &, std::uint8_t *);
struct Ent { const char *name; std::uint32_t pc; Fn gen, nat; };
static const Ent kEnts[] = {
    {"27A8", 0x27A8, gen::vu1_936075FFBE07F724, gt4native::vu1_27A8},
    {"1C78", 0x1C78, gen::vu1_53C6FD6DA077A2C8, gt4native::vu1_1C78},
    {"1C58", 0x1C58, gen::vu1_93A63E537839C0A0, gt4native::vu1_1C58},
    {"1C50", 0x1C50, gen::vu1_9BD2076857599529, gt4native::vu1_1C50},
    {"1C48", 0x1C48, gen::vu1_EA8D51D75C3E157A, gt4native::vu1_1C48},
    {"2978", 0x2978, gen::vu1_FE9D9CC37BF0D9F7, gt4native::vu1_2978},
    {"2908", 0x2908, gen::vu1_2E09B6FB7B2F8147, gt4native::vu1_2908},
    {"2058", 0x2058, gen::vu1_7C1969F9A38C9E08, gt4native::vu1_2058},
    {"1B88", 0x1B88, gen::vu1_8173AC7BCA9D4BE3, gt4native::vu1_1B88},
    {"1508", 0x1508, gen::vu1_89B84D28372F6172, gt4native::vu1_1508},
    {"10A8", 0x10A8, gen::vu1_6CD954479A2A5D0E, gt4native::vu1_10A8},
};
static const int kNE = 11;
static int ent_of(std::uint32_t pc) { for (int i = 0; i < kNE; ++i) if (kEnts[i].pc == pc) return i; return -1; }

// make the registers the host leaves for stub `e` (27A8 state is what make() builds)
static void prep_stub(Chunk &c, int e) {
    if (e == 0 || e == 7) return;
    if (e == 10) {  // 10A8 lighting loop: floats around vi2, a small loop count at 192(vi2), a random JR target
        const std::uint32_t i2 = rnd() % 1024;
        c.r.vi[2] = static_cast<std::uint16_t>(i2);
        for (std::uint32_t k = 0; k < 210; ++k) {
            const bool ext = rnd() % 10 == 0;
            put(c.mem, i2 + k, fb(ext ? extreme() : frnd(-2, 2)), fb(ext ? extreme() : frnd(-2, 2)), fb(ext ? extreme() : frnd(-2, 2)), fb(ext ? extreme() : frnd(0, 2)));
        }
        { std::uint32_t v = (rnd() & 0xFFFF0000u) | (1 + rnd() % 6); std::memcpy(c.mem + ((i2 + 192u) & 1023u) * 16u, &v, 4); }
        c.r.vi[15] = (rnd() % 3) ? 0x387 : static_cast<std::uint16_t>(rnd());
        return;
    }
    if (e == 9) { c.r.vi[2] = static_cast<std::uint16_t>(g_top); c.r.vi[15] = static_cast<std::uint16_t>(rnd()); if (rnd() % 3) c.r.vi[15] = 0x387; return; }
    for (auto &w : c.r.vf[2].w) w = rnd();  // loaded by the stub
    c.r.vi[2] = (e == 2) ? static_cast<std::uint16_t>(g_top) : static_cast<std::uint16_t>(rnd());
    c.r.vi[14] = static_cast<std::uint16_t>(rnd());
    if (e == 1 || e == 3 || e == 4) { /* XTOP */ }
}

// randomise the state a resume entry finds (states the real clipper test never leaves: the native code must refuse or reproduce them)
static int g_fz = -1;
static void fuzz(Chunk &c) {
    const std::uint32_t pat[] = {0x00000001u, 0x007FFFFFu, 0x7F800000u, 0x7FC00000u, 0xFF800001u, 0x80000000u, 0x00800000u};
    auto raw = [&](int reg) { for (auto &w : c.r.vf[reg].w) w = (rnd() & 1) ? pat[rnd() % 7] : rnd(); };
    const int fk = static_cast<int>(rnd() % 14); g_fz = fk;
    switch (fk) {
    case 0: raw(4); break;
    case 1: raw(5); break;
    case 2: c.r.vi[7] = static_cast<std::uint16_t>(rnd()); break;
    case 3: c.r.vi[9] = static_cast<std::uint16_t>(rnd() % 70); break;
    case 4: c.r.vi[8] = static_cast<std::uint16_t>(c.r.vi[6] + rnd() % 400); break;
    case 5: c.r.vf[9].w[2] = rnd(); c.r.vf[9].w[3] = rnd(); break;
    case 6: c.r.vi[13] = static_cast<std::uint16_t>(rnd()); c.r.vi[10] = static_cast<std::uint16_t>(rnd()); c.r.vi[11] = static_cast<std::uint16_t>(rnd()); c.r.vi[12] = static_cast<std::uint16_t>(rnd()); break;
    case 7: raw(27); break;
    case 8: raw(16); raw(17); break;
    case 9: raw(23); break;
    case 10: raw(3); break;
    case 11: for (auto &w : c.r.acc.w) w = (rnd() & 1) ? pat[rnd() % 7] : rnd(); c.r.clip = rnd() & 0xFFFFFF; c.r.q = rnd(); break;
    case 12: c.r.vi[6] = static_cast<std::uint16_t>(c.r.vi[6] + rnd() % 5); break;
    default: raw(2); raw(8); raw(10); raw(11); raw(18); break;
    }
}

// run a chain of entries from entry e on c until nothing is left to run; fills `hops`
static void run_chain(Chunk &c, int e, bool native) {
    std::uint32_t pc = kEnts[e].pc;
    for (int hop = 0; hop < 40; ++hop) {
        const int k = ent_of(pc);
        if (k < 0) return;
        g_escape = -1; g_mem = c.mem;
        (native ? kEnts[k].nat : kEnts[k].gen)(c.r, c.mem);
        if (g_escape < 0) return;
        pc = static_cast<std::uint32_t>(g_escape);
    }
}

int main(int argc, char **argv) {
    const long total = argc > 1 ? std::atol(argv[1]) : 100000;
    if (argc > 2) rs ^= std::strtoull(argv[2], nullptr, 0) * 0x9E3779B97F4A7C15ull;
    static Chunk base, ta, na;
    long bad = 0, cmp[kNE] = {}, hops_fuzz = 0;
    long per_mode[kModes] = {};
    long extent_bad = 0, extent_n = 0;
    for (long it = 0; it < total; ++it) {
        const int mode = static_cast<int>(rnd() % kModes);
        make(base, mode);
        int e = (rnd() % 3 == 0) ? 0 : static_cast<int>(rnd() % 5);
        if (getenv("PLAIN")) e = (rnd() & 1) ? 7 : 8;
        if (getenv("STAGE")) e = 9;
        if (getenv("LIGHT")) e = 10;
        prep_stub(base, e);
        ++per_mode[mode];
        const std::uint32_t top = g_top;
        std::uint32_t expect_out = 0;
        { std::uint32_t n = 0; (void)n; }
        ta = base;
        for (int hop = 0; hop < 12 && e >= 0; ++hop) {
            bool fuzzed = false;
            if (hop > 0 && e >= 5 && !getenv("NATURAL") && rnd() % 6 == 0) { fuzz(ta); ++hops_fuzz; fuzzed = true; }
            na = ta; const Vu0Regs pre0 = ta.r;
            const std::uint32_t pc0 = kEnts[e].pc;
            g_kicks.clear(); g_escape = -1; g_mem = ta.mem;
            const Vu0Regs pre = ta.r;
            if (getenv("DUMPL") && e >= 5 && !fuzzed) std::printf("L e%d %d\n", e, (int)(std::uint16_t)(ta.r.vi[8] - ta.r.vi[6]) % 3);
            kEnts[e].gen(ta.r, ta.mem);
            const auto kt = g_kicks; const long long et = g_escape;
            g_kicks.clear(); g_escape = -1; g_mem = na.mem;
            kEnts[e].nat(na.r, na.mem);
            const auto kn = g_kicks; const long long en = g_escape;
            ++cmp[e];
            std::string why;
            if (!same(ta, na, kt, kn, et, en, why)) {
                if (++bad <= 10) std::printf("MISMATCH iter %ld mode %d entry %s hop %d fuzz %d: %s pre: i2 %u i3 %u i4 %u i5 %u i6 %u i8 %u i9 %u i7 %u top %u\n", it, mode, kEnts[e].name, hop, fuzzed ? g_fz : -1, why.c_str(), pre0.vi[2], pre0.vi[3], pre0.vi[4], pre0.vi[5], pre0.vi[6], pre0.vi[8], pre0.vi[9], pre0.vi[7], g_top);
                if (getenv("DBG")) { auto P=[&](const char*n,const Reg128&v){std::printf("  %s %08X %08X %08X %08X\n",n,v.w[0],v.w[1],v.w[2],v.w[3]);}; for(int k:{3,4,5,8,9,10,16,17,2,23,24,25,27}){char nm[8];std::snprintf(nm,8,"vf%d",k);P(nm,pre0.vf[k]);} P("acc",pre0.acc); std::printf("  esc %lld %lld  fb? kicks %zu %zu\n",et,en,kt.size(),kn.size()); for(int k:{3,5,8,10,18}){char nm[16];std::snprintf(nm,16,"T vf%d",k);P(nm,ta.r.vf[k]);std::snprintf(nm,16,"N vf%d",k);P(nm,na.r.vf[k]);} for(int k:{2,6,8,9,10,11,15}) std::printf("  vi%d T %u N %u\n",k,ta.r.vi[k],na.r.vi[k]); for(int k:{3,5,8,9,10,18}){char nm[16];std::snprintf(nm,16,"T vf%d",k);P(nm,ta.r.vf[k]);std::snprintf(nm,16,"N vf%d",k);P(nm,na.r.vf[k]);} std::printf("  esc %lld %lld\n",et,en); std::printf("  q %08X clip %06X mac %04X\n",pre0.q,pre0.clip,pre0.mac); int qi=(std::uint16_t)(0); (void)qi; for(int k=0;k<16384;k+=4) if(std::memcmp(ta.mem+k,na.mem+k,4)){std::printf("  mem q%d w%d: %08X vs %08X\n",k/16,(k/4)%4,*(std::uint32_t*)(ta.mem+k),*(std::uint32_t*)(na.mem+k));} }
                break;
            }
            (void)pc0; (void)top; (void)expect_out; (void)extent_bad; (void)extent_n;
            if (et < 0 || getenv("STAGE") || getenv("LIGHT")) break;
            e = ent_of(static_cast<std::uint32_t>(et));
        }
    }
    std::printf("%ld chunks, %ld mismatches (%ld fuzzed resume states)\n", total, bad, hops_fuzz);
    for (int m = 0; m < kModes; ++m) std::printf("  mode %d: %ld chunks\n", m, per_mode[m]);
    const char *cn[] = {"calls", "native", "vertices", "strips", "culled", "trivial", "clipper fb", "shape fb", "strips#", "table", "overlap", "state", "guard pass"};
    for (int k = 0; k < kNE; ++k) {
        const int idx = k == 0 ? gt4native::kE27A8 : k == 1 ? gt4native::kE1C78 : k == 2 ? gt4native::kE1C58 : k == 3 ? gt4native::kE1C50 : k == 4 ? gt4native::kE1C48 : k == 5 ? gt4native::kE2978 : k == 6 ? gt4native::kE2908 : k == 7 ? gt4native::kE2058 : k == 8 ? gt4native::kE1B88 : k == 9 ? gt4native::kE1508 : gt4native::kE10A8;
        std::printf("%s: compared %ld:", kEnts[k].name, cmp[k]);
        for (int i = 0; i < gt4native::kCounters; ++i) std::printf(" %s %llu", cn[i], (unsigned long long)gt4native::g_counters[idx][i]);
        std::printf("\n");
    }

    // speed: whole chains (27A8 and what the clipper test hands over to), memory reused, registers reset
    if (argc > 3) {
        for (int kind = getenv("BENCH10A8") ? 4 : 0; kind < 5; ++kind) {
            const int N = 100000;
            static Chunk set[64], work;
            for (int i = 0; i < 64; ++i) { make(set[i], kind == 1 ? kNear : kInside); if (kind == 4) prep_stub(set[i], 10); }
            auto bench = [&](bool native) {
                double best = 1e30;
                for (int pass = 0; pass < 5; ++pass) {
                    auto t0 = std::chrono::steady_clock::now();
                    for (int rep = 0; rep < N / 64; ++rep)
                        for (int i = 0; i < 64; ++i) {
                            work.r = set[i].r; std::memcpy(work.mem, set[i].mem, 16384);  // chain programs write; keep the copy cheap and equal
                            g_top = 0; g_kicks.clear();
                            if (kind == 3) { work.r.vi[2] = 0; const std::uint16_t cnt = 40; std::memcpy(work.mem + 192 * 16, &cnt, 2); } run_chain(work, kind == 2 ? 7 : kind == 3 ? 9 : kind == 4 ? 10 : 0, native);
                        }
                    const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / ((N / 64) * 64);
                    if (us < best) best = us;
                }
                return best;
            };
            const double a = bench(false), b = bench(true);
            std::printf("speed (%s chunks, whole chain incl. the 16 KB memory copy, best of 5): translated %.3f us, native %.3f us, %.2fx\n", kind == 0 ? "inside" : kind == 1 ? "crossing" : kind == 2 ? "2058 inside" : kind == 3 ? "1508" : "10A8", a, b, a / b);
        }
    }
    return bad ? 1 : 0;
}
