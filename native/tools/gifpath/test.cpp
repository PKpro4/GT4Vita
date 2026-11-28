// PS2_FAST_GIF equivalence harness; see build.sh. Synthetic GIF packets only.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <vector>
#include <random>
#include <chrono>

void gifpath_capture(const void *v, std::size_t n, const void *setup, std::size_t setup_size, float minx, float miny, float maxx, float maxy);

namespace ps2 {
std::atomic<const char *> g_render_doing{nullptr};
std::atomic<std::uint64_t> g_race_seen_us{0};
namespace platform {
std::uint64_t g_clock = 1000000;
std::uint64_t clock_us() { return g_clock; }
}
}

#include "../../../engine/runtime/src/gs/gs.cpp"
#include hw_cpp_path
#include "../../../engine/runtime/src/gs/gif.cpp"

using namespace ps2;

static std::vector<std::uint64_t> g_log;  // flush records, then per-chunk digests
static std::uint64_t g_chunk = 0;
static std::uint64_t g_flushes = 0, g_flushed_vertices = 0;

static std::uint64_t fnv(const void *p, std::size_t n, std::uint64_t h = 1469598103934665603ull) {
    const unsigned char *b = static_cast<const unsigned char *>(p);
    for (std::size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}
static std::uint64_t fnv_words(const void *p, std::size_t n, std::uint64_t h) {  // n multiple of 8
    const std::uint64_t *w = static_cast<const std::uint64_t *>(p);
    for (std::size_t i = 0; i < n / 8; ++i) h = (h ^ w[i]) * 1099511628211ull;
    return h;
}

void gifpath_capture(const void *v, std::size_t n, const void *setup, std::size_t setup_size, float minx, float miny, float maxx, float maxy) {
    ++g_flushes;
    g_flushed_vertices += n;
    std::uint64_t h = fnv(v, n * sizeof(gs::hw::GLVertex));
    h = fnv(setup, setup_size, h);
    const float box[4] = {minx, miny, maxx, maxy};
    h = fnv(box, sizeof box, h);
    g_log.push_back(0xF1ull << 56 | g_chunk);
    g_log.push_back(n);
    g_log.push_back(h);
}

// ------------------------------------------------------------------ stream generator
static std::mt19937_64 rng;
static std::uint32_t rnd(std::uint32_t n) { return static_cast<std::uint32_t>(rng() % n); }
static bool chance(std::uint32_t percent) { return rnd(100) < percent; }

struct Qw { std::uint64_t lo, hi; };
static std::vector<Qw> g_pkt;

static void tag(std::uint32_t nloop, bool eop, bool pre, std::uint64_t prim, std::uint32_t flg, std::uint32_t nreg, std::uint64_t regs) {
    g_pkt.push_back({(nloop & 0x7FFFu) | (std::uint64_t(eop) << 15) | (std::uint64_t(pre) << 46) | ((prim & 0x7FFu) << 47) | (std::uint64_t(flg) << 58) |
                     (std::uint64_t(nreg & 15u) << 60), regs});
}

static std::uint64_t rbits(int bits) { return rng() & ((bits >= 64) ? ~0ull : ((1ull << bits) - 1)); }

static std::uint64_t make_prim() {
    std::uint64_t p = rnd(8);                // PRIM type (7 is the invalid one)
    if (chance(60)) p |= 1u << 3;            // IIP
    if (chance(50)) p |= 1u << 4;            // TME
    if (chance(20)) p |= 1u << 5;            // FGE
    if (chance(40)) p |= 1u << 6;            // ABE
    if (chance(10)) p |= 1u << 7;            // AA1
    if (chance(30)) p |= 1u << 8;            // FST
    if (chance(30)) p |= 1u << 9;            // CTXT
    if (chance(10)) p |= 1u << 10;           // FIX
    return p;
}

static std::uint64_t frame_value() {
    static const std::uint32_t fbp[] = {0, 140, 280, 382, 393, 373, 100, 50, 420, 12};
    static const std::uint32_t psm[] = {0, 0, 0, 1, 2, 0xA, 0x30, 0x31, 0x32, 0x3A, 0x13};
    const std::uint32_t fbw = chance(10) ? 10 : chance(5) ? 0 : 1 + rnd(16);
    return fbp[rnd(10)] | (std::uint64_t(fbw) << 16) | (std::uint64_t(psm[rnd(11)]) << 24) | (chance(30) ? (rbits(32) << 32) : (chance(50) ? 0xFF000000ull << 32 : 0));
}

// One A+D register write (reg, value); `vertex_ok` also lets the register be a vertex register.
static void ad_pair(std::uint32_t &reg, std::uint64_t &value, bool vertex_ok) {
    for (;;) {
        static const std::uint32_t regs[] = {0x00, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x3B, 0x3D, 0x3F, 0x40, 0x41, 0x42, 0x43,
                                              0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F, 0x01, 0x02, 0x03, 0x04, 0x05, 0x0C, 0x0D, 0x34, 0x35, 0x36, 0x37, 0x22};
        reg = regs[rnd(sizeof regs / sizeof regs[0])];
        if (!vertex_ok && ((reg >= 1 && reg <= 5) || reg == 0x0C || reg == 0x0D)) continue;
        break;
    }
    switch (reg) {
    case 0x00: value = make_prim(); break;
    case 0x06: case 0x07: {
        const std::uint32_t psm[] = {0, 1, 2, 0xA, 0x13, 0x14, 0x1B, 0x24, 0x2C, 0x30, 0x31, 0x32, 0x3A};
        value = rbits(14) | (std::uint64_t(1 + rnd(8)) << 14) | (std::uint64_t(psm[rnd(13)]) << 20) | (std::uint64_t(rnd(11)) << 26) | (std::uint64_t(rnd(11)) << 30) |
                (std::uint64_t(rnd(2)) << 34) | (std::uint64_t(rnd(4)) << 35) | (rbits(14) << 37) | (std::uint64_t(rnd(2) ? 0 : 2) << 51) | (std::uint64_t(rnd(32)) << 56) |
                (std::uint64_t(chance(10) ? 1 + rnd(5) : 0) << 61);
        break;
    }
    case 0x4C: case 0x4D: value = frame_value(); break;
    case 0x47: case 0x48: value = chance(50) ? rbits(19) : (rbits(19) & ~0x10001ull); break;
    case 0x42: case 0x43: value = rbits(8) | (rbits(8) << 32); break;
    case 0x4E: case 0x4F: value = rbits(9) | (std::uint64_t(rnd(4)) << 24) | (std::uint64_t(rnd(2)) << 32); break;
    case 0x40: case 0x41: value = rbits(11) | (rbits(11) << 16) | (rbits(11) << 32) | (rbits(11) << 48); break;
    case 0x18: case 0x19: value = (rbits(16) & 0xFFF0) | (rbits(16) << 32); break;
    case 0x1A: value = rnd(2); break;
    case 0x01: value = rbits(32) | (std::uint64_t(rng() & 0x7FFFFFFF) << 32); break;
    case 0x04: case 0x05: case 0x0C: case 0x0D: value = rbits(16) | (rbits(16) << 16) | (rbits(32) << 32); break;
    default: value = rng(); break;
    }
}

static void vertex_register_pair(std::uint32_t reg, std::uint32_t *w) {
    switch (reg) {
    case 0x1: w[0] = rnd(256); w[1] = rnd(256); w[2] = rnd(256); w[3] = chance(50) ? 0x80 : rnd(256); if (chance(10)) { w[0] |= rng() & ~0xFFu; w[3] |= rng() & ~0xFFu; } break;
    case 0x2: {
        const float s = (rnd(2000) - 500) / 1000.0f, t = (rnd(2000) - 500) / 1000.0f, q = chance(5) ? 0.0f : 0.1f + rnd(1000) / 100.0f;
        std::memcpy(&w[0], &s, 4); std::memcpy(&w[1], &t, 4); std::memcpy(&w[2], &q, 4); w[3] = 0;
        if (chance(5)) { w[0] = rng(); w[1] = rng(); }
        break;
    }
    case 0x3: w[0] = rnd(1 << 14) | (rng() & 0xFFFFC000u); w[1] = rnd(1 << 14) | (rng() & 0xFFFFC000u); w[2] = w[3] = 0; break;
    case 0x4: {
        const bool adc = chance(5);
        w[0] = 0x6000 + rnd(0x4000) + (chance(5) ? rng() & 0xFFFF0000u : 0); w[1] = 0x6000 + rnd(0x4000);
        w[2] = (rng() & 0xFFFFFFFu) << 4 | (rng() & 0xF);
        w[3] = ((rnd(256)) << 4) | (adc ? 0x8000u : 0) | (rng() & 0xFFFF0000u & 0);
        break;
    }
    case 0x5: {
        const bool adc = chance(5);
        w[0] = 0x6000 + rnd(0x4000); w[1] = 0x6000 + rnd(0x4000); w[2] = rng() >> (rnd(3) * 8);
        w[3] = (adc ? 0x8000u : 0) | (chance(20) ? rng() & 0x7FFF : 0);
        break;
    }
    case 0xA: w[0] = w[1] = w[2] = 0; w[3] = rnd(256) << 4 | (chance(30) ? rng() & 0xF : 0); break;
    default: w[0] = rng(); w[1] = rng(); w[2] = rng(); w[3] = rng(); break;
    }
}

static void gen_state_packet() {  // A+D packet
    const std::uint32_t n = 1 + rnd(6);
    tag(n, chance(50), false, 0, 0, 1, 0xE);
    for (std::uint32_t i = 0; i < n; ++i) {
        std::uint32_t reg;
        std::uint64_t value;
        ad_pair(reg, value, chance(10));
        g_pkt.push_back({value, reg});
    }
}

static void gen_vertex_packet() {
    static const std::uint32_t shapes[][4] = {
        {3, 2, 1, 4},  // ST RGBAQ XYZF2 (STQ, colour, position, fog): the mesh form
        {3, 2, 1, 5},  // ST RGBAQ XYZ2
        {2, 1, 5, 0},  // RGBAQ XYZ2
        {2, 3, 1, 5},  // UV...
    };
    const std::uint32_t shape = rnd(100);
    std::vector<std::uint32_t> regs;
    if (shape < 45) regs = {2, 1, 4};
    else if (shape < 65) regs = {2, 1, 5};
    else if (shape < 75) regs = {1, 5};
    else if (shape < 80) regs = {3, 1, 5};
    else if (shape < 85) regs = {2, 1, 0xA, 5};
    else if (shape < 88) regs = {2, 3, 1, 4, 5};
    else if (shape < 92) regs = {1, 0xE, 4};
    else { const std::uint32_t n = 1 + rnd(16); for (std::uint32_t i = 0; i < n; ++i) { static const std::uint32_t pool[] = {1, 2, 3, 4, 5, 0xA, 0xC, 0xD, 0xE, 0xF, 0, 6}; regs.push_back(pool[rnd(12)]); } }
    (void)shapes;
    std::uint64_t reg_word = 0;
    for (std::size_t i = 0; i < regs.size(); ++i) reg_word |= std::uint64_t(regs[i]) << (4 * i);
    const std::uint32_t nloop = chance(10) ? 1 + rnd(2) : 1 + rnd(48);
    const bool pre = chance(70);
    tag(nloop, chance(80), pre, make_prim(), 0, static_cast<std::uint32_t>(regs.size()), reg_word);
    for (std::uint32_t l = 0; l < nloop; ++l)
        for (std::uint32_t r : regs) {
            std::uint32_t w[4];
            if (r == 0xE) {
                std::uint32_t reg; std::uint64_t value; ad_pair(reg, value, false);
                g_pkt.push_back({value, reg});
                continue;
            }
            if (r == 0x0) { w[0] = rnd(8) | (chance(50) ? 0x10 : 0) | (chance(30) ? 0x40 : 0); w[1] = w[2] = w[3] = 0; }
            else vertex_register_pair(r, w);
            if (r == 6 || r == 0xC || r == 0xD) { /* odd regs in PACKED: handled by the default path */ }
            g_pkt.push_back({std::uint64_t(w[0]) | std::uint64_t(w[1]) << 32, std::uint64_t(w[2]) | std::uint64_t(w[3]) << 32});
        }
}

static void gen_reglist_packet() {
    const std::uint32_t n = 1 + rnd(40);
    std::vector<std::uint32_t> regs;
    const std::uint32_t k = 1 + rnd(4);
    static const std::uint32_t pool[] = {1, 1, 2, 3, 4, 5, 5, 0xA, 0xC, 0xD, 0xE, 0x0, 6};
    for (std::uint32_t i = 0; i < k; ++i) regs.push_back(pool[rnd(13)]);
    std::uint64_t reg_word = 0;
    for (std::size_t i = 0; i < regs.size(); ++i) reg_word |= std::uint64_t(regs[i]) << (4 * i);
    tag(n, chance(80), chance(50), make_prim(), 1, static_cast<std::uint32_t>(regs.size()), reg_word);
    std::vector<std::uint64_t> values;
    for (std::uint32_t l = 0; l < n; ++l)
        for (std::uint32_t r : regs) {
            std::uint32_t w[4] = {};
            std::uint64_t v;
            if (r == 4 || r == 5 || r == 0xC || r == 0xD) { v = rbits(16) | (rbits(16) << 16) | (rbits(32) << 32); }
            else if (r == 0xE || r == 6) { v = rng(); }  // 0xE: not a defined register for REGLIST; handled by gs::write's default
            else if (r == 0) { v = make_prim(); }
            else { vertex_register_pair(r, w); v = std::uint64_t(w[0]) | std::uint64_t(w[1]) << 32; }
            values.push_back(v);
        }
    for (std::size_t i = 0; i < values.size(); i += 2) g_pkt.push_back({values[i], i + 1 < values.size() ? values[i + 1] : 0});
}

// ------------------------------------------------------------------ run
static std::uint64_t state_digest() {
    std::uint64_t h = 1469598103934665603ull;
    h = fnv(&gs::g_state, sizeof gs::g_state, h);  // State has no padding that is ever written, see Vertex
    for (std::size_t i = 0; i < 128; ++i) h = (h ^ gs::g_writes[i]) * 1099511628211ull;
    h = (h ^ gs::g_primitives) * 1099511628211ull;
    return h;
}

static void setup_world() {
    setenv("PS2_GS", "hw", 1);
    gs::init();
    gs::hw::g_ready = true;
    std::uint64_t x = 88172645463325252ull;
    for (std::uint32_t i = 0; i < gs::kMemorySize; ++i) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; gs::g_memory[i] = static_cast<std::uint8_t>(x); }
}

static int race_test() {
    // race_window_open against the plain test: it never closes early, a new `seen` is read at once,
    // and it is late only by calls made since the last clock read (at most 63).
    std::mt19937_64 r(7);
    std::uint64_t seen = 5000000, mismatches = 0, late_max = 0, since_refresh = 0, bad = 0;
    std::uint64_t now = seen;
    bool was_late = false;
    std::uint64_t late_calls = 0;
    for (int i = 0; i < 20000000; ++i) {
        now += r() % 20;                 // clock moves on
        if (r() % 200000 == 0) seen = now - (r() % 1000);   // a new sighting
        ps2::platform::g_clock = now;
        const bool plain = now - seen < 2000000u;
        const bool fast = gs::hw::race_window_open(seen);
        if (plain != fast) {
            ++mismatches;
            if (plain) ++bad;            // closed when the plain test says open: must never happen
            late_calls = was_late ? late_calls + 1 : 1;
            was_late = true;
            late_max = std::max(late_max, late_calls);
        } else was_late = false;
        (void)since_refresh;
    }
    std::printf("race window: %llu calls differ from a clock read per call, %llu of them closed early, longest run late %llu calls (limit 63)\n",
                (unsigned long long)mismatches, (unsigned long long)bad, (unsigned long long)late_max);
    return bad || late_max > 63;
}

int main(int argc, char **argv) {
    if (argc >= 2 && !std::strcmp(argv[1], "race")) return race_test();
    if (argc < 4) { std::fprintf(stderr, "usage: gifpath 0|1 packets log\n"); return 2; }
    const int fast = std::atoi(argv[1]);
    const std::uint64_t packets = std::strtoull(argv[2], nullptr, 10);
    gs::g_fast_gif = fast;
    const auto t0 = std::chrono::steady_clock::now();
    setup_world();
    rng.seed(0xC0FFEEu);
    std::uint64_t tags = 0, qwords = 0;
    std::vector<std::uint64_t> digests;
    while (tags < packets) {
        g_pkt.clear();
        const std::uint32_t k = rnd(100);
        if (k < 55) gen_vertex_packet();
        else if (k < 80) gen_state_packet();
        else gen_reglist_packet();
        const std::uint32_t r2 = rnd(100);
        if (r2 < 6) {
            // The race colour filter's sighting (hw.cpp filter_draw), played by the harness: the clock moves on only together with a new
            // `seen`, so the fast path's cached time is refreshed exactly when the reference's would have changed the answer.
            ps2::platform::g_clock += 1 + rnd(2500000);
            static std::uint64_t unique = 0;
            ++unique;
            if (r2 < 3) g_race_seen_us.store(ps2::platform::g_clock, std::memory_order_relaxed);                    // window open
            else if (r2 < 5) g_race_seen_us.store(ps2::platform::g_clock - 3000000 - unique, std::memory_order_relaxed);  // long past
            else g_race_seen_us.store(0, std::memory_order_relaxed);                                                  // none
        }
        // Delivered in chunks of random size on a random path (the Path state carries a tag over chunks).
        const int path = 1 + rnd(3);
        std::size_t at = 0;
        const std::size_t total = g_pkt.size();
        while (at < total) {
            const std::size_t n = chance(40) ? total - at : std::min<std::size_t>(total - at, 1 + rnd(7));
            ++g_chunk;
            gif::render(path, reinterpret_cast<const std::uint8_t *>(g_pkt.data() + at), static_cast<std::uint32_t>(n));
            at += n;
            digests.push_back(state_digest());
            // The open batch: its size and last vertex stand for its contents (all of it is compared when it is flushed).
            const gs::hw::Batch &b = gs::hw::g_batch;
            digests.push_back(b.open ? b.v.size() : ~0ull);
            if (b.open && !b.v.empty()) digests.push_back(fnv(&b.v.back(), sizeof(gs::hw::GLVertex)));
            qwords += n;
        }
        ++tags;
    }
    // Flush what is open, so the last batch is compared too.
    gs::hw::flush();
    for (std::uint64_t d : digests) g_log.push_back(d);
    g_log.push_back(state_digest());
    if (std::FILE *f = std::fopen(argv[3], "wb")) { std::fwrite(g_log.data(), 8, g_log.size(), f); std::fclose(f); }
    const long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    std::printf("[%ld ms] mode %s: %llu packets, %llu qwords, %llu chunks, %llu primitives, %llu batches flushed (%llu vertices), hw::draw counted %llu primitives, end digest %016llx\n", ms, fast ? "fast" : "reference",
                (unsigned long long)tags, (unsigned long long)qwords, (unsigned long long)g_chunk, (unsigned long long)gs::g_primitives,
                (unsigned long long)g_flushes, (unsigned long long)g_flushed_vertices, (unsigned long long)gs::hw::g_count.prims, (unsigned long long)state_digest());
    return 0;
}
