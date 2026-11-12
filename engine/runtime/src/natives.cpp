// Native implementations of hot guest functions of GT4 (SCUS-97328). eerecomp puts a call to
// native_call at each function entry listed in natives.txt (tools/build.sh passes it); when
// native_call declines, the translated function runs as before. Each one does exactly what
// its guest function does for the inputs it accepts (compared with the translated code on
// random inputs, docs/PORT_NOTES.md "Changes for test 24") and declines anything else.
// PS2_NO_NATIVES=1 turns them all off.

#include "ps2/cpu.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ps2 {

namespace {

// Host bytes for guest [a, a + n) when all of it is in RAM or all in the scratchpad.
std::uint8_t *host(std::uint32_t a, std::uint32_t n) {
    if (a < kRamSize && n <= kRamSize - a) return g_ram + a;
    if ((a >> 14) == (kScratchpadBase >> 14) && (a & (kScratchpadSize - 1u)) + n <= kScratchpadSize) return g_spr + (a & (kScratchpadSize - 1u));
    return nullptr;
}

bool overlap(const std::uint8_t *a, std::size_t an, const std::uint8_t *b, std::size_t bn) { return a < b + bn && b < a + an; }

std::uint8_t clamp255(int v) { return static_cast<std::uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v); }

enum Native { kResidual, kLuma, kChroma, kGather, kNativeCount };
const char *const kNativeName[kNativeCount] = {"residual add", "luma prediction", "chroma prediction", "reference gather"};
std::atomic<std::uint64_t> g_taken[kNativeCount], g_declined[kNativeCount];

// 0x00563E10 (libmpeg, after an IPU BDEC): the 384 bytes of a macroblock at a0 from the 384
// 16-bit values at a1, each clamped to 0..255; with a2 != 0 the values are added to the bytes
// a0 holds first (a 16-bit wrapping add, then the clamp).
bool residual(Cpu &c) {
    const std::uint32_t d = c.r[4].w[0], s = c.r[5].w[0];
    if ((d | s) & 15u) return false;  // its 128-bit loads and stores round addresses down
    std::uint8_t *dst = host(d, 384);
    const std::uint8_t *src = host(s, 768);
    if (!dst || !src || overlap(dst, 384, src, 768)) return false;
    const bool add = c.r[6].d[0] != 0;
    for (int i = 0; i < 384; ++i) {
        std::int16_t v;
        std::memcpy(&v, src + 2 * i, 2);
        if (add) v = static_cast<std::int16_t>(static_cast<std::uint16_t>(v) + dst[i]);
        dst[i] = clamp255(v);
    }
    c.budget -= add ? 12 * 34 + 12 : 12 * 25 + 12;
    return true;
}

// 0x00568B40 (luma, n 16, window rows of 32 bytes, offsets mod 16) and 0x005692C0 (chroma,
// n 8, rows of 16 bytes, offsets mod 8), libmpeg's motion compensation: an n x n prediction
// into the n-byte rows at a0, read from the window at a1 at row (a3 + (t1 >> 1)) mod n and
// column (a2 + (t0 >> 1)) mod n, half a pixel further right when t0 is odd and down when t1
// is odd (rounded MPEG averages), then averaged with what a0 holds when t2 is not 0.
bool predict(Cpu &c, std::uint32_t n, std::uint32_t stride) {
    const std::uint32_t d = c.r[4].w[0];
    if (d & 15u) return false;  // some paths round a0 down to 16 bytes, some do not
    const std::uint32_t mask = n - 1;
    const std::int32_t mvx = static_cast<std::int32_t>(c.r[8].w[0]), mvy = static_cast<std::int32_t>(c.r[9].w[0]);
    const std::uint32_t row = (c.r[7].w[0] + static_cast<std::uint32_t>(mvy >> 1)) & mask;
    const std::uint32_t col = (c.r[6].w[0] + static_cast<std::uint32_t>(mvx >> 1)) & mask;
    const std::uint32_t s = c.r[5].w[0] + row * stride + col;
    const bool hx = c.r[8].d[0] & 1u, hy = c.r[9].d[0] & 1u, avg = c.r[10].d[0] != 0;
    const std::uint32_t span = (n - 1 + (hy ? 1 : 0)) * stride + n + (hx ? 1 : 0);
    std::uint8_t *dst = host(d, n * n);
    const std::uint8_t *src = host(s, span);
    if (!dst || !src || overlap(dst, n * n, src, span)) return false;
    for (std::uint32_t y = 0; y < n; ++y) {
        const std::uint8_t *a = src + y * stride, *b = a + stride;
        std::uint8_t *o = dst + y * n;
        for (std::uint32_t x = 0; x < n; ++x) {
            unsigned p;
            if (hx && hy) p = (a[x] + a[x + 1] + b[x] + b[x + 1] + 2u) >> 2;
            else if (hx) p = (a[x] + a[x + 1] + 1u) >> 1;
            else if (hy) p = (a[x] + b[x] + 1u) >> 1;
            else p = a[x];
            o[x] = static_cast<std::uint8_t>(avg ? (o[x] + p + 1u) >> 1 : p);
        }
    }
    // About what the guest loops count (per row: copy ~13, average ~25, half-pel ~30-50).
    const int per_row = (hx && hy ? 37 : hx || hy ? 24 : 13) + (avg ? 13 : 0);
    c.budget -= 24 + static_cast<int>(n) * per_row;
    return true;
}

// 0x00569938 (libmpeg, before each prediction): copies what a prediction reads into the
// window at a0 (luma 32 x 32 bytes, Cb and Cr 16 x 16 at +1024 and +1280). a1 is the reference
// picture (384-byte macroblocks, one column of the picture after another, the column height
// in macroblocks at 0x00654D84), a2/a3 the pixel x/y and t0/t1 the motion vector in half
// pixels. The macroblock holding (a2 + (t0 >> 1), a3 + (t1 >> 1)) fills the top left of the
// window, the one below it the bottom left when t1 is not 0, the one right of it the top right
// when t0 is not 0, and the one diagonally below the bottom right when both are not 0. When t1
// is not 0 only the rows the prediction reads are copied: the top ones from the row offset
// (mod 16; chroma (a3 + (t1 >> 2)) mod 8) down, the bottom ones up to and including it.
bool gather(Cpu &c) {
    const std::uint32_t w = c.r[4].w[0], ref = c.r[5].w[0];
    if ((w | ref) & 15u) return false;  // its 128-bit loads and stores round addresses down
    std::uint8_t *win = host(w, 1536);
    if (!win) return false;
    const bool right = c.r[8].d[0] != 0, below = c.r[9].d[0] != 0;
    const std::int32_t mvx = static_cast<std::int32_t>(c.r[8].w[0]), mvy = static_cast<std::int32_t>(c.r[9].w[0]);
    const std::uint32_t x = c.r[6].w[0] + static_cast<std::uint32_t>(mvx >> 1), y = c.r[7].w[0] + static_cast<std::uint32_t>(mvy >> 1);
    const std::uint32_t col = static_cast<std::uint32_t>(static_cast<std::int32_t>(x) >> 4), row = static_cast<std::uint32_t>(static_cast<std::int32_t>(y) >> 4);
    const std::uint32_t oy = y & 15u, ocy = (c.r[7].w[0] + static_cast<std::uint32_t>(mvy >> 2)) & 7u;
    std::uint32_t h;
    std::memcpy(&h, g_ram + 0x00654D84u, 4);
    const std::uint8_t *mb[2][2] = {};  // [right][below]
    for (int i = 0; i < 2; ++i)
        for (int j = 0; j < 2; ++j) {
            if ((i && !right) || (j && !below)) continue;
            const std::uint8_t *p = host(ref + ((col + static_cast<std::uint32_t>(i)) * h + row + static_cast<std::uint32_t>(j)) * 384u, 384);
            if (!p || overlap(p, 384, win, 1536)) return false;
            mb[i][j] = p;
        }
    const std::uint32_t top = below ? oy : 0, ctop = below ? ocy : 0;
    int rows = 0;
    for (int i = 0; i < 2; ++i) {
        if (!mb[i][0]) continue;
        for (std::uint32_t r = top; r < 16; ++r, ++rows) std::memcpy(win + r * 32 + i * 16, mb[i][0] + r * 16, 16);
        for (std::uint32_t r = ctop; r < 8; ++r, ++rows) {
            std::memcpy(win + 1024 + r * 16 + i * 8, mb[i][0] + 256 + r * 8, 8);
            std::memcpy(win + 1280 + r * 16 + i * 8, mb[i][0] + 320 + r * 8, 8);
        }
        if (!mb[i][1]) continue;
        for (std::uint32_t r = 0; r <= oy; ++r, ++rows) std::memcpy(win + (16 + r) * 32 + i * 16, mb[i][1] + r * 16, 16);
        for (std::uint32_t r = 0; r <= ocy; ++r, ++rows) {
            std::memcpy(win + 1024 + (8 + r) * 16 + i * 8, mb[i][1] + 256 + r * 8, 8);
            std::memcpy(win + 1280 + (8 + r) * 16 + i * 8, mb[i][1] + 320 + r * 8, 8);
        }
    }
    c.budget -= 30 + rows * 8;  // about what the guest loops count
    return true;
}

// Read at the first call: on the Vita, options.txt sets the environment after static init.
bool off() {
    static const bool v = std::getenv("PS2_NO_NATIVES") != nullptr;
    return v;
}

bool run(Native which, bool taken) {
    (taken ? g_taken : g_declined)[which].fetch_add(1, std::memory_order_relaxed);
    return taken;
}

}  // namespace

bool native_call(Cpu &c, std::uint32_t pc) {
    if (off()) return false;
    switch (pc) {
    case 0x00563E10u: return run(kResidual, residual(c));
    case 0x00568B40u: return run(kLuma, predict(c, 16, 32));
    case 0x005692C0u: return run(kChroma, predict(c, 8, 16));
    case 0x00569938u: return run(kGather, gather(c));
    default: return false;
    }
}

void report_natives() {
    static std::uint64_t taken_shown[kNativeCount], declined_shown[kNativeCount];
    char line[384];
    int at = 0;
    for (int i = 0; i < kNativeCount; ++i) {
        const std::uint64_t t = g_taken[i].load(std::memory_order_relaxed), d = g_declined[i].load(std::memory_order_relaxed);
        if (t == taken_shown[i] && d == declined_shown[i]) continue;
        at += std::snprintf(line + at, sizeof line - static_cast<std::size_t>(at), "%s%s %llu (declined %llu)", at ? ", " : "", kNativeName[i],
                            static_cast<unsigned long long>(t - taken_shown[i]), static_cast<unsigned long long>(d - declined_shown[i]));
        taken_shown[i] = t, declined_shown[i] = d;
        if (at >= static_cast<int>(sizeof line) - 96) break;
    }
    if (at) std::fprintf(stderr, "[native] last 30 s: %s%s\n", line, off() ? " (off: PS2_NO_NATIVES)" : "");
    else if (off()) std::fprintf(stderr, "[native] off (PS2_NO_NATIVES)\n");
}

}  // namespace ps2
