// Native implementations of hot guest functions of GT4 (SCUS-97328). eerecomp puts a call to
// native_call at each function entry listed in natives.txt (tools/build.sh passes it); when
// native_call declines, the translated function runs as before. Each one does exactly what
// its guest function does for the inputs it accepts (compared with the translated code on
// random inputs, docs/PORT_NOTES.md "Changes for test 24") and declines anything else.
// PS2_NO_NATIVES=1 turns them all off.

#include "ps2/cpu.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/mmi.hpp"
#include "ps2/system.hpp"
#include "ipu/ipu.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <utility>
#include <vector>

namespace ps2 {

// hot_natives.cpp (linked only into PS2_HOT_NATIVES builds); weak so that the runtime links without it
bool hot_native_call(Cpu &c, std::uint32_t pc) __attribute__((weak));

namespace {

// Host bytes for guest [a, a + n) when all of it is in RAM or all in the scratchpad.
std::uint8_t *host(std::uint32_t a, std::uint32_t n) {
    if (a < kRamSize && n <= kRamSize - a) return g_ram + a;
    if ((a >> 14) == (kScratchpadBase >> 14) && (a & (kScratchpadSize - 1u)) + n <= kScratchpadSize) return g_spr + (a & (kScratchpadSize - 1u));
    return nullptr;
}

bool overlap(const std::uint8_t *a, std::size_t an, const std::uint8_t *b, std::size_t bn) { return a < b + bn && b < a + an; }

enum Native { kResidual, kLuma, kChroma, kGather, kMbCopy, kBits, kStartCode, kMbAddress, kSlice, kSliceHanded, kInflate, kSymbolWalk, kNativeCount };
const char *const kNativeName[kNativeCount] = {"residual add", "luma prediction", "chroma prediction", "reference gather", "macroblock copy", "bit reads (IPU)", "start code searches", "macroblock addresses", "movie slices",
                                               "movie slices handed over mid-way", "inflate loops", "symbol name walks"};
std::atomic<std::uint64_t> g_taken[kNativeCount], g_declined[kNativeCount];

// The inner loops, without branches per byte so that GCC vectorises them (NEON on the Vita).
#if defined(__GNUC__) && !defined(__clang__)
#define NATIVE_VECTOR __attribute__((optimize("O3")))
#else
#define NATIVE_VECTOR
#endif

template <bool Add>
NATIVE_VECTOR void residual_rows(std::uint8_t *__restrict dst, const std::int16_t *__restrict v) {
    for (int i = 0; i < 384; ++i) {
        const int x = Add ? static_cast<std::int16_t>(static_cast<std::uint16_t>(v[i]) + dst[i]) : v[i];
        dst[i] = static_cast<std::uint8_t>(x < 0 ? 0 : x > 255 ? 255 : x);
    }
}

template <unsigned N>
struct Lanes {
    typedef std::uint8_t U8 __attribute__((vector_size(N)));
    typedef std::uint16_t U16 __attribute__((vector_size(2 * N)));
};

template <unsigned N, bool Hx, bool Hy, bool Avg>
NATIVE_VECTOR void predict_rows(std::uint8_t *__restrict dst, const std::uint8_t *__restrict src, std::uint32_t stride) {
    using U8 = typename Lanes<N>::U8;
    using U16 = typename Lanes<N>::U16;
    const auto load = [](const std::uint8_t *p) {
        U8 v;
        std::memcpy(&v, p, N);
        return __builtin_convertvector(v, U16);
    };
    for (unsigned y = 0; y < N; ++y) {
        const std::uint8_t *a = src + y * stride, *b = a + stride;
        std::uint8_t *o = dst + y * N;
        U16 p;
        if (Hx && Hy) p = (load(a) + load(a + 1) + load(b) + load(b + 1) + 2) >> 2;
        else if (Hx) p = (load(a) + load(a + 1) + 1) >> 1;
        else if (Hy) p = (load(a) + load(b) + 1) >> 1;
        else p = load(a);
        if (Avg) p = (load(o) + p + 1) >> 1;
        const U8 out = __builtin_convertvector(p, U8);
        std::memcpy(o, &out, N);
    }
}

template <unsigned N>
void predict_any(std::uint8_t *dst, const std::uint8_t *src, std::uint32_t stride, bool hx, bool hy, bool avg) {
    using F = void (*)(std::uint8_t *, const std::uint8_t *, std::uint32_t);
    static constexpr F kRows[8] = {predict_rows<N, false, false, false>, predict_rows<N, false, false, true>, predict_rows<N, false, true, false>,
                                   predict_rows<N, false, true, true>,   predict_rows<N, true, false, false>,  predict_rows<N, true, false, true>,
                                   predict_rows<N, true, true, false>,   predict_rows<N, true, true, true>};
    kRows[(hx ? 4 : 0) | (hy ? 2 : 0) | (avg ? 1 : 0)](dst, src, stride);
}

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
    std::int16_t v[384];
    std::memcpy(v, src, sizeof v);
    if (add) residual_rows<true>(dst, v);
    else residual_rows<false>(dst, v);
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
    if (n == 16) predict_any<16>(dst, src, stride, hx, hy, avg);
    else predict_any<8>(dst, src, stride, hx, hy, avg);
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

// 0x00569848 (to_frame false) and 0x00569EB8 (true), libmpeg around each prediction: copies
// the 384-byte macroblock of the picture at a1 (one column of macroblocks after another, the
// column height at 0x00654D84) holding pixel (a2, a3) to a0, or a0 back into it, as 24
// 128-bit loads and stores (addresses rounded down to 16 bytes). Exact, budget included: the
// guest's straight-line 59 instructions; it leaves v0, v1, a2, a3 holding the last four
// quadwords, a1 the macroblock address and HI/LO the product of the column and the height.
bool mb_copy(Cpu &c, bool to_frame) {
    std::uint32_t h;
    std::memcpy(&h, g_ram + 0x00654D84u, 4);
    const std::int32_t col = static_cast<std::int32_t>(c.r[6].w[0]) >> 4, row = static_cast<std::int32_t>(c.r[7].w[0]) >> 4;
    const std::uint64_t product = static_cast<std::uint64_t>(static_cast<std::int64_t>(col) * static_cast<std::int32_t>(h));
    const std::uint32_t index = static_cast<std::uint32_t>(product) + static_cast<std::uint32_t>(row);
    const std::uint32_t frame = c.r[5].w[0] + (((index << 1) + index) << 7);
    const std::uint32_t from = (to_frame ? c.r[4].w[0] : frame) & ~15u, to = (to_frame ? frame : c.r[4].w[0]) & ~15u;
    const std::uint8_t *src = host(from, 384);
    std::uint8_t *dst = host(to, 384);
    if (!src || !dst || overlap(src, 384, dst, 384)) return false;
    std::memcpy(dst, src, 384);
    mmi::mult(c, 0, static_cast<std::uint32_t>(col), h);
    c.r[5].sd[0] = static_cast<std::int32_t>(frame);
    std::memcpy(c.r[2].b, src + 320, 16);
    std::memcpy(c.r[3].b, src + 336, 16);
    std::memcpy(c.r[6].b, src + 352, 16);
    std::memcpy(c.r[7].b, src + 368, 16);
    c.budget -= 59;
    return true;
}

// libmpeg's bit reader (0x00563158-0x005632B4, 0x00562D20, 0x00563868, 0x005684E0-0x005686AC):
// each read is an IPU command (FDEC shows 32 bits and skips some, VDEC decodes one code)
// between two calls of 0x0054D5C8, which waits while IPU_CTRL says busy and refills the
// input when the IPU starves. The natives below are the translated code of those functions
// line for line (registers, stack stores, MMIO accesses and budget the same), except that
// the wait is its idle path: they run only while the IPU is idle with at least 128 input
// bits buffered, which is more than any of their commands reads, so no command can starve.
// The loops check again before each round and hand over to the translated code (at the
// round's return point) when not; they call preempt where the translated loops do.
void s32(Reg128 &r, std::uint32_t v) { r.sd[0] = static_cast<std::int32_t>(v); }

bool ipu_ready() { return !(ld32(0x10002010u) & 0x80000000u) && ipu::buffered_bits() >= 128; }

// 0x0054D5C8 when IPU_CTRL is not busy: 13 instructions.
void g_wait(Cpu &c) {
    const std::uint32_t s = c.r[29].w[0] - 32u;
    st64(s, c.r[16].d[0]);
    st64(s + 8u, c.r[17].d[0]);
    st64(s + 16u, c.r[31].d[0]);
    s32(c.r[2], 0x10002010u);
    s32(c.r[3], ld32(0x10002010u));
    c.budget -= 13;
}

// 0x00563198: the next a0 bits (FDEC 0).
void g_show(Cpu &c) {
    s32(c.r[29], c.r[29].w[0] - 32u);
    const std::uint32_t s = c.r[29].w[0];
    st64(s, c.r[16].d[0]);
    s32(c.r[16], 0x10000000u);
    st64(s + 8u, c.r[17].d[0]);
    st64(s + 16u, c.r[31].d[0]);
    c.budget -= 7;
    s32(c.r[31], 0x005631B4u);
    c.r[17].d[0] = c.r[4].d[0];
    g_wait(c);
    c.r[16].d[0] |= 8192u;
    s32(c.r[2], 0x40000000u);
    st32(c.r[16].w[0], c.r[2].w[0]);
    c.budget -= 6;
    s32(c.r[31], 0x005631CCu);
    g_wait(c);
    c.r[2].d[0] = ld64(c.r[16].w[0]);
    s32(c.r[3], 0xFFFF0000u);
    c.r[3].d[0] >>= 32;
    s32(c.r[17], 0u - c.r[17].w[0]);
    c.r[2].d[0] &= c.r[3].d[0];
    c.r[16].d[0] = ld64(s);
    c.r[2].d[0] <<= 32;
    c.r[2].d[0] = static_cast<std::uint64_t>(c.r[2].sd[0] >> 32);
    c.r[31].d[0] = ld64(s + 16u);
    s32(c.r[2], c.r[2].w[0] >> (c.r[17].w[0] & 31u));
    c.r[17].d[0] = ld64(s + 8u);
    c.budget -= 13;
    s32(c.r[29], s + 32u);
}

// 0x00563258: skips a0 bits (FDEC a0).
void g_flush(Cpu &c) {
    s32(c.r[29], c.r[29].w[0] - 16u);
    const std::uint32_t s = c.r[29].w[0];
    st64(s, c.r[16].d[0]);
    st64(s + 8u, c.r[31].d[0]);
    c.budget -= 5;
    s32(c.r[31], 0x0056326Cu);
    c.r[16].d[0] = c.r[4].d[0];
    g_wait(c);
    c.r[16].d[0] &= 127u;
    s32(c.r[3], 0x40000000u);
    s32(c.r[2], 0x10000000u);
    c.r[16].d[0] |= c.r[3].d[0];
    c.r[2].d[0] |= 8192u;
    st32(c.r[2].w[0], c.r[16].w[0]);
    c.r[16].d[0] = ld64(s);
    c.r[31].d[0] = ld64(s + 8u);
    c.budget -= 11;
    s32(c.r[29], s + 16u);
}

// 0x00563158: show a0 bits, then skip them.
void g_get(Cpu &c) {
    s32(c.r[29], c.r[29].w[0] - 32u);
    const std::uint32_t s = c.r[29].w[0];
    st64(s, c.r[16].d[0]);
    st64(s + 8u, c.r[17].d[0]);
    st64(s + 16u, c.r[31].d[0]);
    c.budget -= 6;
    s32(c.r[31], 0x00563170u);
    c.r[16].d[0] = c.r[4].d[0];
    g_show(c);
    c.r[4].d[0] = c.r[16].d[0];
    c.budget -= 3;
    s32(c.r[31], 0x0056317Cu);
    c.r[17].d[0] = c.r[2].d[0];
    g_flush(c);
    c.r[2].d[0] = c.r[17].d[0];
    c.r[16].d[0] = ld64(s);
    c.r[17].d[0] = ld64(s + 8u);
    c.r[31].d[0] = ld64(s + 16u);
    c.budget -= 6;
    s32(c.r[29], s + 32u);
}

// 0x00563200: the next 24 bits.
void g_show24(Cpu &c) {
    s32(c.r[29], c.r[29].w[0] - 16u);
    const std::uint32_t s = c.r[29].w[0];
    st64(s, c.r[16].d[0]);
    st64(s + 8u, c.r[31].d[0]);
    c.budget -= 5;
    s32(c.r[31], 0x00563214u);
    s32(c.r[16], 0x10000000u);
    g_wait(c);
    c.r[16].d[0] |= 8192u;
    s32(c.r[2], 0x40000000u);
    st32(c.r[16].w[0], c.r[2].w[0]);
    c.budget -= 6;
    s32(c.r[31], 0x0056322Cu);
    g_wait(c);
    c.r[2].d[0] = ld64(c.r[16].w[0]);
    s32(c.r[3], 0xFFFF0000u);
    c.r[3].d[0] >>= 32;
    c.r[31].d[0] = ld64(s + 8u);
    c.r[2].d[0] &= c.r[3].d[0];
    c.r[16].d[0] = ld64(s);
    c.r[2].d[0] <<= 32;
    c.r[2].d[0] = static_cast<std::uint64_t>(c.r[2].sd[0] >> 32);
    s32(c.r[2], c.r[2].w[0] >> 8);
    c.budget -= 11;
    s32(c.r[29], s + 16u);
}

// 0x00563298: skips 8 bits (no wait).
void g_flush8(Cpu &c) {
    s32(c.r[3], 0x10000000u);
    s32(c.r[2], 0x40000000u);
    c.r[3].d[0] |= 8192u;
    c.r[2].d[0] |= 8u;
    st32(c.r[3].w[0], c.r[2].w[0]);
    c.budget -= 8;
}

// 0x00562D20: skips to the next byte boundary (by IPU_BP), then 0x00563258.
void g_align(Cpu &c) {
    s32(c.r[29], c.r[29].w[0] - 16u);
    const std::uint32_t s = c.r[29].w[0];
    st64(s, c.r[31].d[0]);
    c.budget -= 4;
    s32(c.r[31], 0x00562D30u);
    g_wait(c);
    s32(c.r[2], 0x10000000u);
    c.r[31].d[0] = ld64(s);
    c.r[2].d[0] |= 8224u;
    s32(c.r[3], ld32(c.r[2].w[0]));
    c.r[3].d[0] &= 127u;
    s32(c.r[4], c.r[3].w[0] + 7u);
    c.r[4].d[0] &= 248u;
    s32(c.r[4], c.r[4].w[0] - c.r[3].w[0]);
    c.budget -= 10;
    s32(c.r[29], s + 16u);
    g_flush(c);
}

// A native that stops inside its loop: the translated code goes on at the guest address 'at'
// (an entry: a return point or a loop head). native_call's caller jumps to ra, so ra carries
// it (ra is dead there: the next instruction is a call), with kUnwind when preempt asked.
bool resume_at(Cpu &c, std::uint32_t at) {
    s32(c.r[31], at);
    return true;
}

// 0x00563868: byte-aligns, then skips bytes until the next 24 bits are 0x000001 (a start code).
bool next_start_code(Cpu &c) {
    if (!ipu_ready()) return false;
    s32(c.r[29], c.r[29].w[0] - 16u);
    const std::uint32_t s = c.r[29].w[0];
    st64(s, c.r[16].d[0]);
    st64(s + 8u, c.r[31].d[0]);
    c.budget -= 5;
    s32(c.r[31], 0x0056387Cu);
    s32(c.r[16], 1u);
    g_align(c);
    c.budget -= 2;
    for (;;) {  // 0x00563890
        if (!ipu_ready()) return resume_at(c, 0x00563890u);
        c.budget -= 2;
        s32(c.r[31], 0x00563898u);
        g_show24(c);
        c.budget -= 2;
        const bool more = c.r[2].d[0] != c.r[16].d[0];
        c.r[31].d[0] = ld64(s + 8u);
        if (!more) break;
        if (c.budget < 0 && preempt(c)) return resume_at(c, 0x00563888u | kUnwind);
        if (!ipu_ready()) return resume_at(c, 0x00563888u);
        c.budget -= 2;  // 0x00563888
        s32(c.r[31], 0x00563890u);
        g_flush8(c);
    }
    c.r[16].d[0] = ld64(s);
    c.budget -= 3;
    s32(c.r[29], s + 16u);
    return true;
}

// 0x005684E0: sets the picture type in IPU_CTRL to a0, then VDEC macroblock_type.
void g_mb_type(Cpu &c) {
    s32(c.r[29], c.r[29].w[0] - 16u);
    const std::uint32_t s = c.r[29].w[0];
    st64(s, c.r[16].d[0]);
    st64(s + 8u, c.r[31].d[0]);
    c.budget -= 5;
    s32(c.r[31], 0x005684F4u);
    c.r[16].d[0] = c.r[4].d[0];
    g_wait(c);
    s32(c.r[3], 0x10000000u);
    s32(c.r[2], 0xF8FF0000u);
    c.r[3].d[0] |= 8208u;
    s32(c.r[4], 0x07000000u);
    s32(c.r[5], ld32(c.r[3].w[0]));
    s32(c.r[16], c.r[16].w[0] << 24);
    c.r[2].d[0] |= 65535u;
    c.r[16].d[0] &= c.r[4].d[0];
    c.r[2].d[0] = c.r[5].d[0] & c.r[2].d[0];
    c.r[5].d[0] = c.r[2].d[0] | c.r[16].d[0];
    st32(c.r[3].w[0], c.r[5].w[0]);
    c.budget -= 14;
    s32(c.r[31], 0x0056852Cu);
    s32(c.r[16], 0x10000000u);
    g_wait(c);
    c.r[16].d[0] |= 8192u;
    s32(c.r[5], 0x34000000u);
    st32(c.r[16].w[0], c.r[5].w[0]);
    c.budget -= 6;
    s32(c.r[31], 0x00568544u);
    g_wait(c);
    c.r[2].d[0] = ld64(c.r[16].w[0]);
    c.r[31].d[0] = ld64(s + 8u);
    c.r[2].d[0] &= 65535u;
    c.r[16].d[0] = ld64(s);
    c.r[2].d[0] <<= 32;
    c.r[2].d[0] = static_cast<std::uint64_t>(c.r[2].sd[0] >> 32);
    c.budget -= 8;
    s32(c.r[29], s + 16u);
}

// 0x00568610 (VDEC motion_code, 0x38000000) and 0x00568660 (VDEC dmvector, 0x3C000000).
void g_vdec_signed(Cpu &c, std::uint32_t cmd, std::uint32_t ra1, std::uint32_t ra2) {
    s32(c.r[29], c.r[29].w[0] - 16u);
    const std::uint32_t s = c.r[29].w[0];
    st64(s, c.r[16].d[0]);
    st64(s + 8u, c.r[31].d[0]);
    c.budget -= 5;
    s32(c.r[31], ra1);
    s32(c.r[16], 0x10000000u);
    g_wait(c);
    c.r[16].d[0] |= 8192u;
    s32(c.r[2], cmd);
    st32(c.r[16].w[0], c.r[2].w[0]);
    c.budget -= 6;
    s32(c.r[31], ra2);
    g_wait(c);
    c.r[2].d[0] = ld64(c.r[16].w[0]);
    c.r[31].d[0] = ld64(s + 8u);
    c.r[2].d[0] &= 65535u;
    c.r[16].d[0] = ld64(s);
    c.r[2].d[0] &= 65535u;
    s32(c.r[2], c.r[2].w[0] << 16);
    s32(c.r[2], static_cast<std::uint32_t>(static_cast<std::int32_t>(c.r[2].w[0]) >> 16));
    c.budget -= 9;
    s32(c.r[29], s + 16u);
}

// 0x00568568: macroblock_address_increment (stuffing and escapes, then '1' or VDEC).
bool mb_address(Cpu &c) {
    if (!ipu_ready()) return false;
    s32(c.r[29], c.r[29].w[0] - 32u);
    const std::uint32_t s = c.r[29].w[0];
    st64(s + 8u, c.r[17].d[0]);
    c.r[17].d[0] = 0;
    st64(s, c.r[16].d[0]);
    c.budget -= 6;
    st64(s + 16u, c.r[31].d[0]);
    for (;;) {  // 0x00568588
        if (!ipu_ready()) return resume_at(c, 0x00568588u);
        c.budget -= 2;
        s32(c.r[31], 0x00568590u);
        s32(c.r[4], 11u);
        g_show(c);
        s32(c.r[6], c.r[17].w[0] + 33u);
        c.r[3].d[0] = c.r[2].d[0];
        s32(c.r[4], 11u);
        c.r[2].d[0] = c.r[3].sd[0] < 24 ? 1u : 0u;
        c.budget -= 6;
        const bool escape = c.r[2].d[0] != 0;
        c.r[5].d[0] = c.r[3].d[0] ^ 15u;
        if (!escape) break;
        if (c.budget < 0 && preempt(c)) return resume_at(c, 0x00568580u | kUnwind);
        if (!ipu_ready()) return resume_at(c, 0x00568580u);
        c.budget -= 2;  // 0x00568580
        s32(c.r[31], 0x00568588u);
        if (c.r[5].d[0] != 0) c.r[17].d[0] = c.r[6].d[0];
        g_flush(c);
    }
    c.r[2].d[0] = c.r[3].sd[0] < 1024 ? 1u : 0u;
    c.budget -= 3;
    if (c.r[2].d[0] == 0) {
        c.budget -= 2;
        s32(c.r[31], 0x005685BCu);
        s32(c.r[4], 1u);
        g_flush(c);
        c.budget -= 2;
        s32(c.r[2], c.r[17].w[0] + 1u);
    } else {
        c.budget -= 2;  // 0x005685C8
        s32(c.r[31], 0x005685D0u);
        s32(c.r[16], 0x10000000u);
        g_wait(c);
        c.r[16].d[0] |= 8192u;
        s32(c.r[2], 0x30000000u);
        st32(c.r[16].w[0], c.r[2].w[0]);
        c.budget -= 6;
        s32(c.r[31], 0x005685E8u);
        g_wait(c);
        c.r[2].d[0] = ld64(c.r[16].w[0]);
        c.r[2].d[0] &= 65535u;
        c.r[2].d[0] <<= 32;
        c.r[2].d[0] = static_cast<std::uint64_t>(c.r[2].sd[0] >> 32);
        s32(c.r[2], c.r[17].w[0] + c.r[2].w[0]);
        c.budget -= 5;
    }
    c.r[16].d[0] = ld64(s);  // 0x005685FC
    c.r[17].d[0] = ld64(s + 8u);
    c.r[31].d[0] = ld64(s + 16u);
    c.budget -= 5;
    s32(c.r[29], s + 32u);
    return true;
}

// 0x00563F98, libmpeg's slice decoder, whole: the loop of gt4-decomp's func_00563F98 (an
// mpeg2decode slice(): macroblock address, modes, quantiser, motion vectors, an IPU BDEC into
// the scratchpad at 0x70000780, prediction, residual add) and the functions it calls, in C++.
// The IPU and the DMA see the same register accesses in the same order as from the guest code
// (the IPU's registers are called directly; the waits are their idle paths, as the bit-reader
// natives' are) and the pixel work is the natives above. A macroblock is started only when the
// input it can read is in reach without the game's help (ipu::input_ready), so no command can
// starve; otherwise, and when preempt asks, the translated loop goes on between macroblocks
// (from 0x00564314, with the guest's frame and registers as they are there). Not exact in the
// budget (about what the guest counts) and in temporaries (dead at the return), so the shadow
// check compares it without those (shadow_slice). PS2_NO_SLICE=1 turns it off.
namespace slice {

constexpr std::uint32_t kCmd = 0x10002000u, kCtrl = 0x10002010u, kBp = 0x10002020u;
constexpr std::uint32_t kRequest = 0x00654DC8u, kBlocks = 0x70000780u, kResume = 0x00564314u;
// More than any macroblock's bits (4608 at most in MPEG-2 main profile) with its address and
// stuffing, and less than the input the game usually has queued.
constexpr std::size_t kMacroblockBytes = 2048;

std::int32_t g32(std::uint32_t a) {
    std::int32_t v;
    std::memcpy(&v, g_ram + a, 4);
    return v;
}
void w32(std::uint32_t a, std::int32_t v) { std::memcpy(g_ram + a, &v, 4); }

// The bit reader (0x00563158-0x00563298, 0x00562D20, 0x00563868, 0x005684E0-0x00568660).
std::uint32_t show(unsigned n) {
    ipu::write32(kCmd, 0x40000000u);
    return ipu::read32(kCmd) >> ((32u - n) & 31u);
}
void flush(unsigned n) { ipu::write32(kCmd, 0x40000000u | (n & 127u)); }
std::uint32_t get(unsigned n) {
    const std::uint32_t v = show(n);
    flush(n);
    return v;
}
std::int32_t vdec_signed(std::uint32_t cmd) {
    ipu::write32(kCmd, cmd);
    return static_cast<std::int16_t>(ipu::read32(kCmd) & 0xFFFFu);
}
void next_start_code() {
    const std::uint32_t bp = ipu::read32(kBp) & 127u;
    flush(((bp + 7u) & 248u) - bp);
    for (;;) {
        ipu::write32(kCmd, 0x40000000u);
        if ((ipu::read32(kCmd) >> 8) == 1u) break;
        ipu::write32(kCmd, 0x40000008u);
    }
}
std::int32_t mb_address() {
    std::int32_t inc = 0;
    std::uint32_t v;
    for (;;) {
        v = show(11);
        if (static_cast<std::int32_t>(v) >= 24) break;
        if (v != 15u) inc += 33;
        flush(11);
    }
    if (v >= 1024u) {
        flush(1);
        return inc + 1;
    }
    ipu::write32(kCmd, 0x30000000u);
    return inc + static_cast<std::int32_t>(ipu::read32(kCmd) & 0xFFFFu);
}
std::uint32_t mb_type(std::int32_t picture_type) {
    ipu::write32(kCtrl, (ipu::read32(kCtrl) & 0xF8FFFFFFu) | ((static_cast<std::uint32_t>(picture_type) << 24) & 0x07000000u));
    ipu::write32(kCmd, 0x34000000u);
    return ipu::read32(kCmd) & 0xFFFFu;
}

// The frame of 0x00563F98 (sp - 0xD0): MacroblockState at 0 (full 0x00, mv_format 0x04,
// mv_count 0x08, motion_type 0x0C, stwtype 0x10, dmv on/x/y 0x14-0x1C, PMV[2][2][2] 0x30,
// motion_vertical_field_select[2][2] 0x50), MBA 0x60, MBAinc 0x64, macroblock_type 0x68,
// dct_type 0x6C, the block pointer 0x70; the saved registers from 0x80.
struct Frame {
    std::int32_t full, mv_format, mv_count, motion_type, stwtype, dmv, dmv_x, dmv_y, unknown20[4];
    std::int32_t pmv[2][2][2], select[2][2];
    std::int32_t mba, mba_inc, type, dct_type, blocks, unknown74[3];
};
static_assert(sizeof(Frame) == 0x80);

struct Decoder {
    Cpu &c;
    Frame f;

    // A guest function by its native, or the translated code when that declines.
    void call(std::uint32_t pc, bool (*native)(Cpu &)) {
        if (native(c)) return;
        const std::uint64_t ra = c.r[31].d[0];
        c.r[31].sd[0] = static_cast<std::int32_t>(kHandlerReturn);
        c.pc = pc;
        while (c.pc != kHandlerReturn) {
            c.pc &= ~kUnwind;
            dispatch(c, 0, 0);
        }
        c.r[31].d[0] = ra;
    }
    void args(std::initializer_list<std::int32_t> v) {
        int r = 4;
        for (const std::int32_t x : v) c.r[r++].sd[0] = x;
    }

    // 0x005688C8
    static void reconstruct(std::int32_t &mv, std::int32_t f_code, std::int32_t code, std::int32_t residual) {
        const std::int32_t limit = 16 << f_code;
        if (code > 0) {
            mv += ((code - 1) << f_code) + residual + 1;
            if (mv >= limit) mv -= limit * 2;
        } else if (code < 0) {
            mv = mv - ((~code << f_code) + residual) - 1;
            if (mv < -limit) mv += limit * 2;
        }
    }
    // 0x005687A0
    void vector(std::int32_t *mv, std::int32_t fh, std::int32_t fv) {
        const bool full = f.full != 0;
        std::int32_t code = vdec_signed(0x38000000u);
        reconstruct(mv[0], fh, code, fh && code ? static_cast<std::int32_t>(get(static_cast<unsigned>(fh))) : 0);
        if (f.dmv) f.dmv_x = vdec_signed(0x3C000000u);
        code = vdec_signed(0x38000000u);
        const std::int32_t residual = fv && code ? static_cast<std::int32_t>(get(static_cast<unsigned>(fv))) : 0;
        if (full) mv[1] >>= 1;
        reconstruct(mv[1], fv, code, residual);
        if (full) mv[1] <<= 1;
        if (f.dmv) f.dmv_y = vdec_signed(0x3C000000u);
    }
    // 0x005686B0
    void vectors(int s, std::int32_t fh, std::int32_t fv) {
        if (f.mv_count == 1) {
            vector(f.pmv[0][s], fh, fv);
            f.pmv[1][s][0] = f.pmv[0][s][0];
            f.pmv[1][s][1] = f.pmv[0][s][1];
        } else {
            f.select[0][s] = static_cast<std::int32_t>(get(1));
            vector(f.pmv[0][s], fh, fv);
            f.select[1][s] = static_cast<std::int32_t>(get(1));
            vector(f.pmv[1][s], fh, fv);
        }
        c.budget -= 30;
    }
    // 0x00564368
    void modes() {
        const std::uint32_t type = mb_type(g32(0x00654DA0u));
        const std::int32_t structure = g32(0x00654DB8u), frame_pred = g32(0x00654DC0u);
        std::int32_t motion = -39;
        if (type & 12u) motion = structure == 3 && frame_pred ? 2 : static_cast<std::int32_t>(get(2));
        std::int32_t count, format = 0;
        if (structure == 3) {
            count = motion == 1 ? 2 : 1;
            format = motion == 2;
        } else {
            count = motion == 2 ? 2 : 1;
        }
        const std::int32_t dmv = motion == 3, full = !format && structure == 3;
        const std::int32_t dct = structure == 3 && !frame_pred && (type & 3u) ? static_cast<std::int32_t>(get(1)) : 0;
        f.type = static_cast<std::int32_t>(type);
        f.dct_type = dct;
        f.motion_type = motion;
        f.mv_count = count;
        f.mv_format = format;
        f.full = full;
        f.dmv = dmv;
        c.budget -= 110;
    }
    // 0x00568248: 1 when the IPU saw a start code after the macroblock, 3 on an error, 2 when
    // there was nothing to decode.
    int bdec() {
        const std::int32_t type = g32(kRequest + 4u);
        const bool intra = type & 1;
        if (!intra && !(type & 2)) return 2;
        std::uint32_t ctrl = (static_cast<std::uint32_t>(g32(kRequest + 8u)) << 24) & 0x07000000u;
        if (g32(kRequest + 0x14u)) ctrl |= 0x100000u;
        ctrl |= (static_cast<std::uint32_t>(g32(kRequest + 0x18u)) << 16) & 0x30000u;
        if (g32(kRequest + 0x1Cu)) ctrl |= 0x200000u;
        if (g32(kRequest + 0x20u)) ctrl |= 0x400000u;
        ipu::write32(kCtrl, ctrl);
        std::uint32_t cmd = intra ? 0x28000000u : 0x20000000u;
        if (g32(kRequest + 0x24u)) cmd |= 0x4000000u;
        cmd |= (static_cast<std::uint32_t>(g32(kRequest + 0x10u)) << 16) & 0x1F0000u;
        if (g32(kRequest + 0xCu)) cmd |= 0x2000000u;
        st32(0x1000B010u, (static_cast<std::uint32_t>(g32(kRequest)) & 0x0FFFFFFFu) | 0x80000000u);
        st32(0x1000B020u, 0x30u);
        const std::uint32_t enabled = ld32(0x1000F520u);  // between DI and EI (0x005B72A8, 0x005B72F8)
        st32(0x1000F590u, enabled | 0x10000u);
        st32(0x1000B000u, ld32(0x1000B000u) | 0x100u);
        st32(0x1000F590u, enabled & ~0x10000u);
        c.cop0[12] |= 0x10000u;
        ipu::write32(kCmd, cmd);
        const std::uint32_t after = ipu::read32(kCtrl);
        if (after & 0x80000000u) starved();
        c.budget -= 95;
        if (after & 0x8000u) return 1;
        return after & 0x4000u ? 3 : 0;
    }
    static void starved() {
        static bool told = false;
        if (!told) std::fprintf(stderr, "[native] movie slice: the IPU starved in a BDEC (input_ready said it could not)\n");
        told = true;
    }
    // 0x00568A38
    void predict_from(std::int32_t ref, std::int32_t x, std::int32_t y, std::int32_t mvx, std::int32_t mvy, std::int32_t avg) {
        const std::int32_t window = g32(0x00655348u), buffer = g32(0x0065534Cu);
        args({window, ref, x, y, mvx, mvy});
        call(0x00569938u, gather);
        args({buffer, window, x, y, mvx, mvy, avg});
        call(0x00568B40u, [](Cpu &x) { return predict(x, 16, 32); });
        args({buffer + 0x100, window + 0x400, x >> 1, y >> 1, mvx >> 1, mvy >> 1, avg});
        call(0x005692C0u, [](Cpu &x) { return predict(x, 8, 16); });
        args({buffer + 0x140, window + 0x500, x >> 1, y >> 1, mvx >> 1, mvy >> 1, avg});
        call(0x005692C0u, [](Cpu &x) { return predict(x, 8, 16); });
        c.budget -= 60;
    }
    // 0x00568940
    void prediction(std::int32_t type, std::int32_t bx, std::int32_t by) {
        const std::int32_t x = bx * 16, y = by * 16;
        args({g32(0x0065534Cu), g32(0x00654D7Cu), x, y});
        call(0x00569848u, [](Cpu &x) { return mb_copy(x, false); });
        std::int32_t avg = 0;
        if ((type & 8) || g32(0x00654DA0u) == 2) {
            avg = 1;
            predict_from(g32(0x00654D74u), x, y, f.pmv[0][0][0], f.pmv[0][0][1], 0);
        }
        if (type & 4) predict_from(g32(0x00654D70u), x, y, f.pmv[0][1][0], f.pmv[0][1][1], avg);
        args({g32(0x0065534Cu), g32(0x00654D7Cu), x, y});
        call(0x00569EB8u, [](Cpu &x) { return mb_copy(x, true); });
        c.budget -= 40;
    }
    void zero_forward() { f.pmv[1][0][1] = f.pmv[1][0][0] = f.pmv[0][0][1] = f.pmv[0][0][0] = 0; }

    // The translated loop goes on from 0x00564314 (after macroblock f.mba).
    bool hand_over(std::uint32_t sp, std::int32_t bx, std::int32_t by, std::int32_t add, bool unwind) {
        const std::uint64_t entry_sp = c.r[29].d[0];
        std::memcpy(g_ram + sp, &f, sizeof f);
        static constexpr int kSaved[10] = {16, 17, 18, 19, 20, 21, 22, 23, 30, 31};
        for (int i = 0; i < 10; ++i) std::memcpy(g_ram + sp + 0x80u + 8u * static_cast<unsigned>(i), &c.r[kSaved[i]].d[0], 8);
        c.r[29].d[0] = entry_sp - 0xD0u;
        c.r[16].sd[0] = bx;
        c.r[17].sd[0] = by;
        c.r[18].sd[0] = add;
        c.r[19].sd[0] = 0x00654DA8;
        c.r[20].sd[0] = 1;
        c.r[21].sd[0] = 3;
        c.r[22].d[0] = c.r[4].d[0];
        c.r[23].sd[0] = 0x00650000;
        c.r[30].sd[0] = static_cast<std::int32_t>(kRequest);
        return resume_at(c, kResume | (unwind ? kUnwind : 0u));
    }
    bool done(std::int32_t v) {
        c.r[2].sd[0] = v;
        return true;
    }
};

}  // namespace slice

bool decode_slice(Cpu &c, bool &handed) {
    static const bool off = std::getenv("PS2_NO_SLICE") != nullptr;
    if (off || !ipu::input_ready(slice::kMacroblockBytes, 2)) return false;
    using namespace slice;
    const std::uint32_t sp = c.r[29].w[0] - 0xD0u;
    if (sp >= kRamSize - 0xD0u || g32(0x00654D80u) <= 0) return false;
    const std::uint64_t a0 = c.r[4].d[0];
    const std::int32_t mba_max = static_cast<std::int32_t>(c.r[4].w[0]);
    Decoder d{c, {}};
    Frame &f = d.f;
    std::memcpy(&f, g_ram + sp, sizeof f);  // what the guest's locals start as
    // PS2_MOVIE_SKIP_B=1: B pictures (no other picture is predicted from them) of frame
    // pictures are not decoded. Each slice is skipped to the next start code (MPEG keeps
    // 00 00 01 out of slice data) and its row of macroblocks is copied from the forward
    // reference, the picture shown just before. Only when the whole slice is in reach.
    // Known broken (test 45: the intro movie stays one flat grey on the Vita and the PC): only with =force.
    static const bool skip_b = [] { const char *e = std::getenv("PS2_MOVIE_SKIP_B"); return e && std::strcmp(e, "force") == 0; }();
    const bool skip = skip_b && g32(0x00654DA0u) == 3 && g32(0x00654DB8u) == 3 && ipu::input_ready(64u * 1024u, 2);
    // 0x00564558
    next_start_code();
    const std::uint32_t code = show(32);
    if (code - 0x101u >= 0xAFu) {
        flush(32);
        c.budget -= 120;
        return d.done(-1);
    }
    flush(32);
    if (skip) {
        const std::int32_t row = static_cast<std::int32_t>(code & 0xFFu) - 1, width = g32(0x00654D80u), height = g32(0x00654D84u);
        const std::uint32_t to = static_cast<std::uint32_t>(g32(0x00654D7Cu)), from = static_cast<std::uint32_t>(g32(0x00654D74u));
        if (row < height && to != from)
            for (std::int32_t x = 0; x < width; ++x) {
                const std::uint32_t at = static_cast<std::uint32_t>(x * height + row) * 384u;
                const std::uint8_t *src = host(from + at, 384);
                std::uint8_t *dst = host(to + at, 384);
                if (src && dst) std::memcpy(dst, src, 384);
            }
        next_start_code();
        static std::uint64_t skipped = 0;
        if (!(++skipped & 1023u)) std::fprintf(stderr, "[mpeg] B-picture slices skipped: %llu\n", static_cast<unsigned long long>(skipped));
        c.budget -= 200 + 30 * width;
        return d.done(0);
    }
    w32(0x00654DD8u, static_cast<std::int32_t>(get(5)));
    get(1);
    f.mba_inc = mb_address();
    f.mba = static_cast<std::int32_t>((code & 0xFFu) - 1u) * g32(0x00654D80u) + f.mba_inc - 1;
    f.mba_inc = 1;
    f.blocks = static_cast<std::int32_t>(kBlocks);
    w32(kRequest + 0x24u, 1);
    std::memset(f.pmv, 0, sizeof f.pmv);
    c.budget -= 200;
    while (f.mba < mba_max) {
        if (!f.mba_inc) {
            if (!show(23)) return d.done(0);
            f.mba_inc = mb_address();
            c.budget -= 60;
        }
        std::uint8_t *blocks = g_spr + (kBlocks & (kScratchpadSize - 1u));
        if (f.mba_inc == 1) {
            d.modes();
            f.stwtype = 0;
            if (f.type & 0x10) w32(kRequest + 0x10u, static_cast<std::int32_t>(get(5)));
            if (f.type & 8) d.vectors(0, g32(0x00654DA8u) - 1, g32(0x00654DACu) - 1);
            if (f.type & 4) d.vectors(1, g32(0x00654DB0u) - 1, g32(0x00654DB4u) - 1);
            std::memset(blocks, 0, 0x300);
            const std::int32_t picture = g32(0x00654DA0u);
            w32(kRequest + 8u, picture);
            w32(kRequest + 4u, f.type);
            w32(kRequest + 0xCu, f.dct_type);
            w32(kRequest, f.blocks);
            if (d.bdec() == 3) return d.done(0);
            w32(kRequest + 0x24u, 0);
            if (picture == 4) flush(1);
            if (!(f.type & 1)) w32(kRequest + 0x24u, 1);
            else std::memset(f.pmv, 0, sizeof f.pmv);
            if (g32(0x00654DA0u) == 2 && !(f.type & 9)) {
                d.zero_forward();
                const std::int32_t structure = g32(0x00654DB8u);
                if (structure == 3) f.motion_type = 2;
                else {
                    f.motion_type = 1;
                    f.select[0][0] = structure == 2;
                }
            }
            c.budget -= 330;  // with the parts' charges, about the guest's count (shadow checks: 91% before)
        } else {  // a skipped macroblock
            std::memset(blocks, 0, 0x300);
            w32(kRequest + 0x24u, 1);
            const std::int32_t picture = g32(0x00654DA0u);
            if (picture == 2) d.zero_forward();
            const std::int32_t structure = g32(0x00654DB8u);
            if (structure == 3) f.motion_type = 2;
            else {
                f.motion_type = 1;
                f.select[0][0] = f.select[0][1] = structure == 2;
            }
            if (picture == 1) f.stwtype = 8;
            f.type &= ~1;
            c.budget -= 150;
        }
        const std::int32_t width = g32(0x00654D80u), height = g32(0x00654D84u);
        const std::int32_t bx = f.mba % width, by = f.mba / width, add = !(f.type & 1);
        if (add) d.prediction(f.type, bx, by);
        d.args({g32(0x00654D7Cu) + static_cast<std::int32_t>(static_cast<std::uint32_t>(height * bx + by) * 384u), static_cast<std::int32_t>(kBlocks), add});
        d.call(0x00563E10u, residual);
        if (f.mba + 1 < mba_max) {  // another round: the checks the translated loop has there
            const bool unwind = c.budget < 0 && preempt(c);
            if (unwind || !ipu::input_ready(kMacroblockBytes, 1)) {
                c.r[4].d[0] = a0;
                handed = true;
                return d.hand_over(sp, bx, by, add, unwind);
            }
        }
        ++f.mba;
        --f.mba_inc;
        c.budget -= 10;
    }
    return d.done(-1);
}

// Natives that start at a loop head instead of a function entry (eerecomp puts native_call at
// any entry listed in natives.txt; loop heads with a preempt check are entries). Each runs
// whole rounds of the guest loop with the same loads, stores, register values, budget and
// preempt calls as the translated code, and stops at the loop head before a round it leaves to
// the translated code (one that calls a function, leaves the loop, touches memory outside RAM
// and the scratchpad, or would call preempt in the middle). Stopping is declining: the
// translated code goes on from the loop head with the registers as it would have them there,
// runs that round, and comes back to the native at the next one. A round runs on copies until
// its first store or preempt call and is given up before them, so it leaves nothing behind.
// g_rounds: the rounds of the last call (shadow_loop stops the translated run there).
std::uint32_t g_rounds = 0;

namespace loop {

inline std::uint32_t lo(std::uint64_t v) { return static_cast<std::uint32_t>(v); }
inline std::uint64_t sx(std::uint32_t v) { return static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(v))); }

// The loads of a round (RAM and scratchpad only, so a round can be given up), zero-extended.
inline bool rd8(std::uint32_t a, std::uint64_t &v) {
    const std::uint8_t *p = host(a, 1);
    if (!p) return false;
    v = *p;
    return true;
}
inline bool rd16(std::uint32_t a, std::uint64_t &v) {
    const std::uint8_t *p = host(a, 2);
    if (!p) return false;
    std::uint16_t x;
    std::memcpy(&x, p, 2);
    v = x;
    return true;
}
inline bool rd32(std::uint32_t a, std::uint64_t &v) {
    const std::uint8_t *p = host(a, 4);
    if (!p) return false;
    std::uint32_t x;
    std::memcpy(&x, p, 4);
    v = x;
    return true;
}

}  // namespace loop

// 0x005733E8, the loop head of the game's inflate (0x00573360: the codes of one deflate block,
// inflate.c's inflate_codes with a 64-bit bit buffer; menus 3-5% and loading screens up to 17%
// of the emulation thread in test 39, in rounds of 50-90 guest instructions plus 6 or 15 per
// byte matched). Its registers: a3 the bit buffer, a2 the bits it holds beyond 32 (a word is
// read when it goes negative), t0/t2 the input words and their end, t1/t4 the output and its
// end, t5 a 32 KB window (0: none, matches copy from the output) at position t3, fp/s5 the
// literal/length table and its mask, 0(sp)/s7 the distance table and its mask, s0 the object
// (its vtable at 0x44: +0x10 refills the input, +0x18 takes the output). Table entries of 8
// bytes: subtable +0, base +4, bits +6, op +7 (16 a literal, 15 the end of the block, below 15
// extra bits, above 16 a subtable of op - 16 bits). A round is one literal, one match or the
// end code; the end code runs the function's return (the stores to the object, the saved
// registers, jr ra) as the translated code does. Left to the translated code: rounds that would
// refill (t0 == t2 when a word is needed) or flush (t1 reaching t4), match lengths 0 (the
// guest's copy loops would run 2^32 times) or above 258, and preempt in a code's subtables. The
// buffer-to-buffer use (0x00574B18: input and output ends at start - 1, no window) never calls
// either, so whole blocks run here. Exact: every register (temporaries included), store and
// budget charge is the translated code's, checked by shadow_loop.
bool inflate_codes(Cpu &c) {
    using namespace loop;
    // The guest registers in locals (named as in the disassembly); the loop leaves the others.
    std::uint64_t v0 = c.r[2].d[0], v1 = c.r[3].d[0], a0 = c.r[4].d[0], a1 = c.r[5].d[0], a2 = c.r[6].d[0], a3 = c.r[7].d[0], t0 = c.r[8].d[0], t1 = c.r[9].d[0],
                  t3 = c.r[11].d[0], s1 = c.r[17].d[0], s2 = c.r[18].d[0], s3 = c.r[19].d[0], s4 = c.r[20].d[0];
    const std::uint64_t t2 = c.r[10].d[0], t4 = c.r[12].d[0], t5 = c.r[13].d[0], s0 = c.r[16].d[0], s5 = c.r[21].d[0], s6 = c.r[22].d[0], s7 = c.r[23].d[0],
                        fp = c.r[30].d[0];
    const std::uint32_t sp = c.r[29].w[0];
    std::int32_t b = c.budget;
    g_rounds = 0;
    // What a round writes, kept to give it up.
    std::uint64_t k_v0 = v0, k_v1 = v1, k_a0 = a0, k_a1 = a1, k_a2 = a2, k_a3 = a3, k_t0 = t0, k_t1 = t1, k_t3 = t3, k_s1 = s1, k_s2 = s2, k_s3 = s3, k_s4 = s4;
    std::int32_t k_b = b;
    const auto store = [&]() __attribute__((always_inline)) {
        c.r[2].d[0] = v0, c.r[3].d[0] = v1, c.r[4].d[0] = a0, c.r[5].d[0] = a1, c.r[6].d[0] = a2, c.r[7].d[0] = a3, c.r[8].d[0] = t0, c.r[9].d[0] = t1;
        c.r[11].d[0] = t3, c.r[17].d[0] = s1, c.r[18].d[0] = s2, c.r[19].d[0] = s3, c.r[20].d[0] = s4;
        c.budget = b;
    };
    const auto give_up = [&]() __attribute__((noinline, cold)) {
        v0 = k_v0, v1 = k_v1, a0 = k_a0, a1 = k_a1, a2 = k_a2, a3 = k_a3, t0 = k_t0, t1 = k_t1, t3 = k_t3, s1 = k_s1, s2 = k_s2, s3 = k_s3, s4 = k_s4, b = k_b;
        store();
        return false;
    };
    // Bits run out (a2 < 0): the next input word, or false where the guest calls the refill.
    const auto need = [&]() __attribute__((always_inline)) {
        b -= 2;
        a2 = sx(lo(a2) + 32u);
        if (t0 == t2 || !rd32(lo(t0), v0)) return false;
        t0 = sx(lo(t0) + 4u);
        v0 <<= a2 & 63u;
        a3 |= v0;
        b -= 4;
        return true;
    };
    // A table entry at s1 + 8 * v1: v1 its bits, s2 its op; the bits leave the buffer.
    const auto entry = [&]() __attribute__((always_inline)) {
        v0 = sx(lo(v1) << 3);
        s1 = sx(lo(s1) + lo(v0));
        if (!rd8(lo(s1) + 6u, v1) || !rd8(lo(s1) + 7u, s2)) return false;
        a2 = sx(lo(a2) - lo(v1));
        b -= 7;
        a3 >>= v1 & 63u;
        return static_cast<std::int64_t>(a2) >= 0 || need();
    };
    std::uint64_t v;
    for (;;) {
        k_v0 = v0, k_v1 = v1, k_a0 = a0, k_a1 = a1, k_a2 = a2, k_a3 = a3, k_t0 = t0, k_t1 = t1, k_t3 = t3, k_s1 = s1, k_s2 = s2, k_s3 = s3, k_s4 = s4, k_b = b;
        // 0x005733E8: the literal/length code (0x00573418, subtables 0x00573400)
        v0 = sx(lo(a3));
        s1 = fp;
        b -= 5;
        v1 = s5 & v0;
        for (;;) {
            if (!entry()) return give_up();
            v0 = s2 < 17u;  // 0x005734A0
            b -= 3;
            v1 = sx(lo(s2) - 16u);
            if (v0 != 0) break;
            if (b < 0) return give_up();  // preempt
            v1 = sx(lo(s6) << (v1 & 31u));
            v0 = sx(lo(a3));
            v1 = sx(lo(v1) - 1u);
            if (!rd32(lo(s1), v)) return give_up();
            s1 = sx(lo(v));
            v1 &= v0;
            b -= 6;
        }
        v0 = sx(16u);
        if (!rd16(lo(s1) + 4u, s3)) return give_up();
        b -= 4;
        v1 = sx(lo(s6) << (s2 & 31u));
        if (s2 == v0) {
            // 0x005734BC: a literal, into the window too (0x005734C8); the flush (0x005734E0)
            // when t1 reaches t4
            if (sx(lo(t1) + 1u) == t4) return give_up();
            std::uint8_t *const out = host(lo(t1), 1);
            std::uint8_t *const win = t5 != 0 ? host(lo(t5) + lo(t3), 1) : nullptr;
            if (!out || (t5 != 0 && !win)) return give_up();
            *out = static_cast<std::uint8_t>(s3);
            b -= 3;
            t1 = sx(lo(t1) + 1u);
            if (t5 != 0) {
                v0 = sx(lo(t5) + lo(t3));
                v1 = sx(lo(t3) + 1u);
                *win = static_cast<std::uint8_t>(s3);
                t3 = v1 & 32767u;
                b -= 4;
            }
            b -= 2;
        } else {
            // 0x00573538
            v0 = sx(15u);
            b -= 3;
            v1 = sx(lo(v1) - 1u);
            if (s2 == v0) {
                // 0x00573848: the end of the block, and the function's return
                store();
                const std::uint32_t obj = lo(s0);
                st32(obj + 36u, lo(t4));
                st64(obj, a3);
                st32(obj + 8u, lo(a2));
                st32(obj + 12u, lo(t0));
                st32(obj + 16u, lo(t2));
                st32(obj + 24u, lo(t3));
                st32(obj + 32u, lo(t1));
                c.r[17].d[0] = ld64(sp + 24u);
                c.r[16].d[0] = ld64(sp + 16u);
                c.r[18].d[0] = ld64(sp + 32u);
                c.r[19].d[0] = ld64(sp + 40u);
                c.r[20].d[0] = ld64(sp + 48u);
                c.r[21].d[0] = ld64(sp + 56u);
                c.r[22].d[0] = ld64(sp + 64u);
                c.r[23].d[0] = ld64(sp + 72u);
                c.r[30].d[0] = ld64(sp + 80u);
                c.r[31].d[0] = ld64(sp + 88u);
                c.budget = b - 19;
                s32(c.r[29], sp + 96u);
                ++g_rounds;
                return true;
            }
            // the length's extra bits
            v0 = sx(lo(a3));
            a3 >>= s2 & 63u;
            v0 = v1 & v0;
            a2 = sx(lo(a2) - lo(s2));
            b -= 7;
            s3 = sx(lo(s3) + lo(v0));
            if (static_cast<std::int64_t>(a2) < 0 && !need()) return give_up();
            // 0x005735CC: the distance code (0x00573600, subtables 0x005735E8)
            v0 = sx(lo(a3));
            if (!rd32(lo(sp), v)) return give_up();
            s1 = sx(lo(v));
            v1 = s7 & v0;
            b -= 6;
            s4 = sx(1u);
            for (;;) {
                if (!entry()) return give_up();
                v0 = s2 < 17u;  // 0x00573688
                b -= 3;
                v1 = sx(lo(s2) - 16u);
                if (v0 != 0) break;
                if (b < 0) return give_up();  // preempt
                v1 = sx(lo(s4) << (v1 & 31u));
                v0 = sx(lo(a3));
                v1 = sx(lo(v1) - 1u);
                if (!rd32(lo(s1), v)) return give_up();
                s1 = sx(lo(v));
                v1 &= v0;
                b -= 6;
            }
            // its extra bits
            v0 = sx(lo(s6) << (s2 & 31u));
            v1 = sx(lo(a3));
            if (!rd16(lo(s1) + 4u, a0)) return give_up();
            v0 = sx(lo(v0) - 1u);
            v1 &= v0;
            a2 = sx(lo(a2) - lo(s2));
            s1 = sx(lo(a0) + lo(v1));
            b -= 10;
            a3 >>= s2 & 63u;
            if (static_cast<std::int64_t>(a2) < 0 && !need()) return give_up();
            // 0x00573728: s3 bytes from s1 back; the flush (0x005737E0, 0x00573760) when t1
            // reaches t4
            b -= 2;
            const std::uint32_t n = lo(s3);
            if (n == 0 || n > 258u || (t4 == sx(lo(t4)) && lo(t4) - lo(t1) - 1u < n)) return give_up();
            std::uint8_t *const out = host(lo(t1), n);
            if (!out) return give_up();
            if (t5 == 0) {
                // 0x005737C8: from the output, byte by byte (the copy may overlap)
                s1 = sx(lo(t1) - lo(s1));
                const std::uint8_t *const from = host(lo(s1), n);
                if (!from) return give_up();
                const std::uint32_t out0 = lo(t1), from0 = lo(s1);
                s2 = sx(from0 + n);
                v0 = from[0];
                b -= 2;
                for (std::uint32_t k = 1;; ++k) {
                    out[k - 1] = static_cast<std::uint8_t>(v0);  // 0x005737D0
                    b -= 6;
                    if (k == n) break;
                    v0 = from[k];
                    if (b < 0) {  // 0x00573834
                        t1 = sx(out0 + k);
                        s1 = sx(from0 + k);
                        store();
                        if (preempt(c)) return resume_at(c, 0x005737D0u | kUnwind);
                        b = c.budget;
                    }
                }
                t1 = sx(out0 + n);
                s1 = sx(from0 + n);
                b -= 2;
            } else {
                // 0x00573730: from the window, into it too
                v0 = sx(lo(t3) - lo(s1));
                b -= 2;
                std::uint8_t *const win = host(lo(t5), 0x8000u);
                if (!win || lo(t3) >= 0x8000u) return give_up();
                for (std::uint32_t k = 0;;) {
                    a1 = sx(lo(t5) + lo(t3));  // 0x00573738
                    v0 &= 32767u;
                    a0 = sx(lo(t3) + 1u);
                    v0 = sx(lo(t5) + lo(v0));
                    t3 = a0 & 32767u;
                    v1 = win[lo(v0) - lo(t5)];
                    out[k++] = static_cast<std::uint8_t>(v1);
                    t1 = sx(lo(t1) + 1u);
                    b -= 10;
                    win[lo(a1) - lo(t5)] = static_cast<std::uint8_t>(v1);
                    s3 = sx(lo(s3) - 1u);  // 0x005737B4
                    b -= 3;
                    v0 = sx(lo(t3) - lo(s1));
                    if (s3 == 0) break;
                    if (b < 0) {
                        store();
                        if (preempt(c)) return resume_at(c, 0x00573738u | kUnwind);
                        b = c.budget;
                    }
                }
                b -= 2;
            }
        }
        ++g_rounds;  // back to 0x005733E8
        if (b < 0) {
            store();
            if (preempt(c)) return resume_at(c, 0x005733E8u | kUnwind);
            b = c.budget;
        }
    }
}

// 0x003271D0, the loop head of MSymbolMap::getSymbolName (0x00327178, through HSymID::GetName
// 0x003166D8; 1.3-2.1% of the emulation thread in the menus of test 39): a linear search of the
// symbol map (map<String, int>, SGI STL) for the id in s0. 0(sp) is the iterator, 0(a3) its end
// (the header), 0(a2) the node before, 0(t0) a copy of that; nodes: parent +4, left +8, right
// +12, the id +20. A round is one ++iterator (_Rb_tree_increment) and the compare, about 25
// guest instructions. The round that leaves the loop (the end, or the id found) and rounds that
// would call preempt inside the increment are the translated code's. Exact like inflate_codes
// (v0, v1, a0, a1, the three stack words and the budget as the translated code leaves them).
bool symbol_walk(Cpu &c) {
    using namespace loop;
    g_rounds = 0;
    std::uint64_t r2 = c.r[2].d[0], r3 = c.r[3].d[0], r4 = c.r[4].d[0], r5 = c.r[5].d[0];
    const std::uint64_t a2 = c.r[6].d[0], a3 = c.r[7].d[0], t0 = c.r[8].d[0], id = c.r[16].d[0], sp = c.r[29].d[0];
    std::uint8_t *const at_sp = host(lo(sp), 4), *const at_a2 = host(lo(a2), 4), *const at_t0 = host(lo(t0), 4);
    if (!at_sp || !at_a2 || !at_t0) return false;
    const auto word = [](const std::uint8_t *p) {
        std::uint32_t x;
        std::memcpy(&x, p, 4);
        return x;
    };
    const auto put = [](std::uint8_t *p, std::uint32_t x) { std::memcpy(p, &x, 4); };
    std::int32_t b = c.budget;
    const auto store = [&] {
        c.r[2].d[0] = r2, c.r[3].d[0] = r3, c.r[4].d[0] = r4, c.r[5].d[0] = r5;
        c.budget = b;
    };
    std::uint64_t v;
    for (;;) {
        const std::uint64_t k2 = r2, k3 = r3, k4 = r4, k5 = r5;
        const std::int32_t kb = b;
        const std::uint32_t w_sp = word(at_sp), w_a2 = word(at_a2), w_t0 = word(at_t0);
        const auto give_up = [&] {
            put(at_t0, w_t0), put(at_a2, w_a2), put(at_sp, w_sp);
            r2 = k2, r3 = k3, r4 = k4, r5 = k5, b = kb;
            store();
            return false;
        };
        // 0x003271D0
        if (!rd32(word(at_sp) + 12u, v)) return give_up();
        r2 = sx(lo(v));
        b -= 4;
        r5 = sp;
        if (r2 != 0) {
            // the right child, then down its left links (0x003271F8)
            r3 = r2;
            put(at_sp, lo(r3));
            if (!rd32(lo(r3) + 8u, v)) return give_up();
            r2 = sx(lo(v));
            b -= 5;
            if (r2 != 0) {
                r2 = sx(word(at_sp));
                b -= 1;
                for (;;) {
                    if (!rd32(lo(r2) + 8u, v)) return give_up();
                    r3 = sx(lo(v));
                    put(at_sp, lo(r3));
                    if (!rd32(lo(r3) + 8u, v)) return give_up();
                    r2 = sx(lo(v));
                    b -= 7;
                    if (r2 == 0) break;
                    r2 = sx(word(at_sp));
                    if (b < 0) return give_up();  // preempt
                }
                b -= 2;
            }
            r2 = sx(word(at_a2));
        } else {
            // 0x00327220: up the parent links while coming from the right (0x00327238)
            r4 = sx(word(at_sp));
            if (!rd32(lo(r4) + 4u, v)) return give_up();
            r3 = sx(lo(v));
            if (!rd32(lo(r3) + 12u, v)) return give_up();
            r2 = sx(lo(v));
            b -= 5;
            if (r4 == r2) {
                put(at_sp, lo(r3));
                b -= 1;
                for (;;) {
                    r4 = r3;
                    if (!rd32(lo(r3) + 4u, v)) return give_up();
                    r3 = sx(lo(v));
                    if (!rd32(lo(r3) + 12u, v)) return give_up();
                    r2 = sx(lo(v));
                    b -= 7;
                    if (r4 != r2) break;
                    put(at_sp, lo(r3));
                    if (b < 0) return give_up();  // preempt
                }
                b -= 1;
            }
            if (!rd32(lo(r4) + 12u, v)) return give_up();
            r2 = sx(lo(v));
            b -= 2;  // 0x00327258
            if (r2 != r3) put(at_sp, lo(r3));
            r2 = sx(word(at_a2));
            b -= 1;
        }
        // 0x00327264
        put(at_t0, lo(r2));
        r3 = sx(word(at_sp));
        if (!rd32(lo(a3), v)) return give_up();
        r2 = sx(lo(v));
        b -= 5;
        if (r3 == r2) return give_up();  // the end: the loop is left
        if (!rd32(lo(r3) + 20u, v)) return give_up();
        r2 = sx(lo(v));
        b -= 3;
        if (r2 == id) return give_up();  // found: the loop is left
        put(at_a2, lo(r3));
        ++g_rounds;
        if (b < 0) {
            store();
            if (preempt(c)) return resume_at(c, 0x003271D0u | kUnwind);
            b = c.budget;
        }
    }
}

bool leaf(Cpu &c, void (*body)(Cpu &)) {
    if (!ipu_ready()) return false;
    body(c);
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

bool call_native(Cpu &c, std::uint32_t pc) {
    switch (pc) {
    case 0x00563E10u: return run(kResidual, residual(c));
    case 0x00568B40u: return run(kLuma, predict(c, 16, 32));
    case 0x005692C0u: return run(kChroma, predict(c, 8, 16));
    case 0x00569938u: return run(kGather, gather(c));
    case 0x00569848u: return run(kMbCopy, mb_copy(c, false));
    case 0x00569EB8u: return run(kMbCopy, mb_copy(c, true));
    case 0x00563158u: return run(kBits, leaf(c, g_get));
    case 0x00563198u: return run(kBits, leaf(c, g_show));
    case 0x00563200u: return run(kBits, leaf(c, g_show24));
    case 0x00563258u: return run(kBits, leaf(c, g_flush));
    case 0x00562D20u: return run(kBits, leaf(c, g_align));
    case 0x005684E0u: return run(kBits, leaf(c, g_mb_type));
    case 0x00568610u: return run(kBits, leaf(c, [](Cpu &x) { g_vdec_signed(x, 0x38000000u, 0x00568624u, 0x0056863Cu); }));
    case 0x00568660u: return run(kBits, leaf(c, [](Cpu &x) { g_vdec_signed(x, 0x3C000000u, 0x00568674u, 0x0056868Cu); }));
    case 0x00563868u: return run(kStartCode, next_start_code(c));
    case 0x00568568u: return run(kMbAddress, mb_address(c));
    case 0x00563F98u: {
        bool handed = false;
        const bool taken = decode_slice(c, handed);
        if (handed) g_taken[kSliceHanded].fetch_add(1, std::memory_order_relaxed);
        return run(kSlice, taken);
    }
    case 0x005733E8u: {
        const bool done = inflate_codes(c);
        run(kInflate, g_rounds != 0);
        return done;
    }
    case 0x003271D0u: {
        const bool done = symbol_walk(c);
        run(kSymbolWalk, g_rounds != 0);
        return done;
    }
    default: return hot_native_call ? hot_native_call(c, pc) : false;
    }
}

// PS2_NATIVE_SHADOW=n (PC checks): every n-th call of a native from the game, the whole
// machine is saved, the native runs, its result is saved, the machine goes back, the
// translated function runs from the same state (natives declining inside it), and the two
// results are compared byte for byte (registers, budget, all memory and devices). The run
// goes on from the translated result. A native that hands over mid-way is not compared.
// ra is a sentinel in both runs (so the stack below sp holds it, dead after the return).
std::uint32_t shadow_every() {
    static const std::uint32_t v = [] {
        const char *e = std::getenv("PS2_NATIVE_SHADOW");
        return e ? static_cast<std::uint32_t>(std::strtoul(e, nullptr, 10)) : 0u;
    }();
    return v;
}

bool g_in_shadow = false;
std::uint64_t g_shadow_same = 0, g_shadow_differ = 0, g_shadow_handed = 0;

// The slice decoder's check (0x00563F98): as below, but with the budget out of play (both
// runs get a large one, so neither calls preempt) and without the CPU's temporaries (r1-r15,
// r24, r25, HI, LO, SA), its budget and the 2 KB of stack below sp (the frames of the calls,
// dead after the return).
std::uint64_t g_slice_budget[2], g_slice_checks = 0;

void mask_slice(std::vector<std::uint8_t> &v, std::uint32_t sp, bool keep_v0 = false) {
    constexpr std::size_t kCpu = 8 + 4 + 8;  // magic, version, tag "ee"
    Cpu cpu;
    std::memcpy(static_cast<void *>(&cpu), v.data() + kCpu, sizeof cpu);
    for (int r = 1; r < 26; ++r)
        if ((r < 16 || r > 23) && !(keep_v0 && r == 2)) cpu.r[r] = Reg128{};
    cpu.hi = cpu.lo = Reg128{};
    cpu.sa = 0;
    cpu.budget = 0;
    std::memcpy(v.data() + kCpu, static_cast<const void *>(&cpu), sizeof cpu);
    const std::uint32_t low = sp >= 0x800u ? sp - 0x800u : 0u;
    if (sp <= kRamSize) std::memset(v.data() + kCpu + sizeof(Cpu) + low, 0, sp - low);
}

// Hot natives (hot_natives.cpp: checkHit 0x003E5FD8, getSymbolName 0x00327178) are checked by shadow_slice with v0 (the result) kept in the
// compare; per hot native: checks, differing checks, summed budget (native / translated; calibrates the rough c.budget charge of the native).
std::uint64_t g_hot_checks[2], g_hot_differ[2], g_hot_budget[2][2];
int hot_index(std::uint32_t pc) { return pc == 0x003E5FD8u ? 0 : pc == 0x00327178u ? 1 : -1; }

bool shadow_slice(Cpu &c, std::uint32_t pc) {
    constexpr std::int32_t kLarge = 1 << 30;
    const std::int32_t budget = c.budget;
    const std::uint64_t ra = c.r[31].d[0];
    const std::uint32_t sp = c.r[29].w[0];
    c.budget = kLarge;
    c.r[31].sd[0] = static_cast<std::int32_t>(kHandlerReturn);
    const std::vector<std::uint8_t> before = snapshot_state();
    const auto back = [&] {
        c.budget = budget;
        c.r[31].d[0] = ra;
    };
    if (!call_native(c, pc)) {
        back();
        return false;
    }
    if (c.r[31].w[0] != kHandlerReturn) {
        restore_state(before);
        back();
        ++g_shadow_handed;
        return call_native(c, pc);
    }
    const std::int32_t native_used = kLarge - c.budget;
    c.pc = kHandlerReturn;
    std::vector<std::uint8_t> native = snapshot_state();
    restore_state(before);
    g_in_shadow = true;
    c.pc = pc;
    while (c.pc != kHandlerReturn) {
        c.pc &= ~kUnwind;
        dispatch(c, 0, 0);
    }
    g_in_shadow = false;
    const std::int32_t translated_used = kLarge - c.budget;
    std::vector<std::uint8_t> translated = snapshot_state();
    const int hot = hot_index(pc);
    mask_slice(native, sp, hot >= 0);
    mask_slice(translated, sp, hot >= 0);
    if (hot >= 0) {
        ++g_hot_checks[hot];
        g_hot_budget[hot][0] += static_cast<std::uint64_t>(native_used);
        g_hot_budget[hot][1] += static_cast<std::uint64_t>(translated_used);
    } else {
        ++g_slice_checks;
        g_slice_budget[0] += static_cast<std::uint64_t>(native_used);
        g_slice_budget[1] += static_cast<std::uint64_t>(translated_used);
    }
    std::size_t at = 0;
    const std::size_t n = std::min(native.size(), translated.size());
    while (at < n && native[at] == translated[at]) ++at;
    if (at == n && native.size() == translated.size()) ++g_shadow_same;
    else if ((hot >= 0 ? ++g_hot_differ[hot] : 0, ++g_shadow_differ <= 20)) {
        using ull = unsigned long long;
        constexpr std::size_t kCpu = 8 + 4 + 8;
        if (at >= kCpu && at < kCpu + sizeof(Cpu))
            std::fprintf(stderr, "[native] shadow 0x%08X: differs in the CPU at byte %llu (r%llu if < 512): native %02X translated %02X\n", pc,
                         static_cast<ull>(at - kCpu), static_cast<ull>((at - kCpu) / 16), native[at], translated[at]);
        else if (at >= kCpu + sizeof(Cpu) && at < kCpu + sizeof(Cpu) + kRamSize)
            std::fprintf(stderr, "[native] shadow 0x%08X: differs in RAM at 0x%08llX (sp 0x%08X): native %02X translated %02X\n", pc,
                         static_cast<ull>(at - kCpu - sizeof(Cpu)), sp, native[at], translated[at]);
        else
            std::fprintf(stderr, "[native] shadow 0x%08X: differs at state byte %llu of %llu\n", pc, static_cast<ull>(at), static_cast<ull>(n));
    }
    c.budget = budget - translated_used;
    c.r[31].d[0] = ra;
    return true;
}

// The loop natives (0x005733E8, 0x003271D0): as shadow_slice, the budget out of play (so neither
// run calls preempt and the native gives no round up for it), but everything else compared:
// all registers, the budget used, all memory. The saved ra of the function (ra_slot above sp)
// is the sentinel in both runs. The native stops at the loop head after g_rounds rounds or runs
// to the function's return (inflate's end of block); the translated run is stopped at the same
// place: native_call counts its visits of the loop head while g_in_shadow and returns there to
// the sentinel. Then the run goes on from the translated state: at the loop head (declined) or
// after the return.
struct ShadowStop {
    std::uint32_t pc = 0, rounds = 0, visits = 0;
} g_shadow_stop;

bool shadow_stop(Cpu &c, std::uint32_t pc) {
    if (pc != g_shadow_stop.pc || g_shadow_stop.visits++ != g_shadow_stop.rounds) return false;
    c.r[31].sd[0] = static_cast<std::int32_t>(kHandlerReturn);
    return true;
}

std::uint64_t g_loop_budget[2], g_loop_checks = 0;

bool shadow_loop(Cpu &c, std::uint32_t pc, std::uint32_t ra_slot) {
    constexpr std::int32_t kLarge = 1 << 30;
    const std::int32_t budget = c.budget;
    const std::uint64_t ra = c.r[31].d[0];
    const std::uint32_t sp = c.r[29].w[0], pc_before = c.pc;
    std::uint8_t *const slot = host(sp + ra_slot, 8);
    if (!slot) return call_native(c, pc);
    std::uint64_t saved;
    std::memcpy(&saved, slot, 8);
    const std::uint64_t sentinel = static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(kHandlerReturn)));
    std::memcpy(slot, &sentinel, 8);
    c.budget = kLarge;
    const std::vector<std::uint8_t> before = snapshot_state();
    const bool done = call_native(c, pc);
    const std::uint32_t rounds = g_rounds;
    if ((done && c.r[31].w[0] != kHandlerReturn) || (!done && rounds == 0)) {  // handed over, or declined at once
        if (done) {
            restore_state(before);
            ++g_shadow_handed;
        }
        std::memcpy(slot, &saved, 8);
        c.budget = budget;
        c.r[31].d[0] = ra;
        return done ? call_native(c, pc) : false;
    }
    const std::int32_t native_used = kLarge - c.budget;
    c.r[31].sd[0] = static_cast<std::int32_t>(kHandlerReturn);
    c.pc = kHandlerReturn;
    const std::vector<std::uint8_t> native = snapshot_state();
    restore_state(before);
    g_shadow_stop = {pc, done ? ~0u : rounds, 0};
    g_in_shadow = true;
    c.pc = pc;
    while (c.pc != kHandlerReturn) {
        c.pc &= ~kUnwind;
        dispatch(c, 0, 0);
    }
    g_in_shadow = false;
    g_shadow_stop = {};
    const std::int32_t translated_used = kLarge - c.budget;
    const std::vector<std::uint8_t> translated = snapshot_state();
    ++g_loop_checks;
    g_loop_budget[0] += static_cast<std::uint64_t>(native_used);
    g_loop_budget[1] += static_cast<std::uint64_t>(translated_used);
    std::size_t at = 0;
    const std::size_t n = std::min(native.size(), translated.size());
    while (at < n && native[at] == translated[at]) ++at;
    if (at == n && native.size() == translated.size()) ++g_shadow_same;
    else if (++g_shadow_differ <= 20) {
        using ull = unsigned long long;
        constexpr std::size_t kCpu = 8 + 4 + 8;
        std::fprintf(stderr, "[native] shadow 0x%08X after %u rounds%s: budget used native %d translated %d\n", pc, rounds, done ? " and the return" : "", native_used,
                     translated_used);
        if (at >= kCpu && at < kCpu + sizeof(Cpu))
            std::fprintf(stderr, "[native] shadow 0x%08X: differs in the CPU at byte %llu (r%llu if < 512): native %02X translated %02X\n", pc,
                         static_cast<ull>(at - kCpu), static_cast<ull>((at - kCpu) / 16), native[at], translated[at]);
        else if (at >= kCpu + sizeof(Cpu) && at < kCpu + sizeof(Cpu) + kRamSize)
            std::fprintf(stderr, "[native] shadow 0x%08X: differs in RAM at 0x%08llX (sp 0x%08X): native %02X translated %02X\n", pc,
                         static_cast<ull>(at - kCpu - sizeof(Cpu)), sp, native[at], translated[at]);
        else
            std::fprintf(stderr, "[native] shadow 0x%08X: differs at state byte %llu of %llu\n", pc, static_cast<ull>(at), static_cast<ull>(n));
    }
    c.budget = budget - translated_used;
    if (done) c.r[31].d[0] = saved;  // what the return loaded
    else c.r[31].d[0] = ra;          // the loop does not change ra
    std::memcpy(host(sp + ra_slot, 8), &saved, 8);
    c.pc = pc_before;
    return done;
}

bool shadow(Cpu &c, std::uint32_t pc) {
    // Only the exact natives: the four of test 24 leave temporaries as they were and charge
    // about the guest's budget (their callers reload temporaries; checked by the harness).
    // 0x00569EB8 has no entry of its own (a tail jump reaches it).
    const bool exact = pc != 0x00563E10u && pc != 0x00568B40u && pc != 0x005692C0u && pc != 0x00569938u && pc != 0x00569EB8u;
    static std::vector<std::pair<std::uint32_t, std::uint64_t>> calls;  // per native, so rare ones are checked too
    auto it = std::find_if(calls.begin(), calls.end(), [pc](const auto &e) { return e.first == pc; });
    if (it == calls.end()) it = calls.insert(calls.end(), {pc, 0});
    // PS2_SHADOW_ONLY=<hex address>: check that native alone.
    static const std::uint32_t only = [] {
        const char *e = std::getenv("PS2_SHADOW_ONLY");
        return e ? static_cast<std::uint32_t>(std::strtoul(e, nullptr, 16)) : 0u;
    }();
    if (only && pc != only) return call_native(c, pc);
    if (!exact || it->second++ % shadow_every()) return call_native(c, pc);
    if (pc == 0x00563F98u || hot_index(pc) >= 0) return shadow_slice(c, pc);
    if (pc == 0x005733E8u) return shadow_loop(c, pc, 88u);   // 0x00573360 saves ra at 0x58(sp)
    if (pc == 0x003271D0u) return shadow_loop(c, pc, 104u);  // 0x00327178 at 0x68(sp)
    const std::uint64_t ra = c.r[31].d[0];
    c.r[31].sd[0] = static_cast<std::int32_t>(kHandlerReturn);
    const std::vector<std::uint8_t> before = snapshot_state();
    if (!call_native(c, pc)) {
        c.r[31].d[0] = ra;
        return false;
    }
    if (c.r[31].w[0] != kHandlerReturn) {  // handed over mid-way: run it again for real
        restore_state(before);
        c.r[31].d[0] = ra;
        ++g_shadow_handed;
        return call_native(c, pc);
    }
    c.pc = kHandlerReturn;
    const std::vector<std::uint8_t> native = snapshot_state();
    restore_state(before);
    g_in_shadow = true;
    c.pc = pc;
    while (c.pc != kHandlerReturn) {
        c.pc &= ~kUnwind;
        dispatch(c, 0, 0);
    }
    g_in_shadow = false;
    const std::vector<std::uint8_t> translated = snapshot_state();
    std::size_t at = 0;
    const std::size_t n = std::min(native.size(), translated.size());
    while (at < n && native[at] == translated[at]) ++at;
    if (at == n && native.size() == translated.size()) ++g_shadow_same;
    else if (++g_shadow_differ <= 20) {
        using ull = unsigned long long;
        constexpr std::size_t kCpu = 8 + 4 + 8;  // magic, version, tag "ee"
        if (at >= kCpu && at < kCpu + sizeof(Cpu))
            std::fprintf(stderr, "[native] shadow 0x%08X: differs in the CPU at byte %llu (r%llu if < 512): native %02X translated %02X\n", pc,
                         static_cast<ull>(at - kCpu), static_cast<ull>((at - kCpu) / 16), native[at], translated[at]);
        else if (at >= kCpu + sizeof(Cpu) && at < kCpu + sizeof(Cpu) + kRamSize)
            std::fprintf(stderr, "[native] shadow 0x%08X: differs in RAM at 0x%08llX (sp 0x%08X): native %02X translated %02X\n", pc,
                         static_cast<ull>(at - kCpu - sizeof(Cpu)), c.r[29].w[0], native[at], translated[at]);
        else
            std::fprintf(stderr, "[native] shadow 0x%08X: differs at state byte %llu of %llu\n", pc, static_cast<ull>(at), static_cast<ull>(n));
    }
    c.r[31].d[0] = ra;
    return true;
}

}  // namespace

bool native_call(Cpu &c, std::uint32_t pc) {
    if (off()) return false;
    if (g_in_shadow) return shadow_stop(c, pc);
    if (shadow_every()) return shadow(c, pc);
    return call_native(c, pc);
}

void report_natives() {
    static std::uint64_t taken_shown[kNativeCount], declined_shown[kNativeCount];
    char line[640];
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
    if (shadow_every()) {
        std::fprintf(stderr, "[native] shadow checks so far: %llu same, %llu different, %llu handed over (not compared)\n",
                     static_cast<unsigned long long>(g_shadow_same), static_cast<unsigned long long>(g_shadow_differ), static_cast<unsigned long long>(g_shadow_handed));
        for (int h = 0; h < 2; ++h)
            if (g_hot_checks[h])
                std::fprintf(stderr, "[native] hot shadow %s: %llu checks, %llu differing, budget per call native %llu, translated %llu\n", h ? "getSymbolName" : "checkHit",
                             static_cast<unsigned long long>(g_hot_checks[h]), static_cast<unsigned long long>(g_hot_differ[h]), static_cast<unsigned long long>(g_hot_budget[h][0] / g_hot_checks[h]),
                             static_cast<unsigned long long>(g_hot_budget[h][1] / g_hot_checks[h]));
        if (g_slice_checks)
            std::fprintf(stderr, "[native] slice shadow checks %llu: budget per slice native %llu, translated %llu\n", static_cast<unsigned long long>(g_slice_checks),
                         static_cast<unsigned long long>(g_slice_budget[0] / g_slice_checks), static_cast<unsigned long long>(g_slice_budget[1] / g_slice_checks));
        if (g_loop_checks)
            std::fprintf(stderr, "[native] loop shadow checks %llu: budget per check native %llu, translated %llu\n", static_cast<unsigned long long>(g_loop_checks),
                         static_cast<unsigned long long>(g_loop_budget[0] / g_loop_checks), static_cast<unsigned long long>(g_loop_budget[1] / g_loop_checks));
    } else if (off()) std::fprintf(stderr, "[native] off (PS2_NO_NATIVES)\n");
}

}  // namespace ps2
