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
#include <utility>
#include <vector>

namespace ps2 {

namespace {

// Host bytes for guest [a, a + n) when all of it is in RAM or all in the scratchpad.
std::uint8_t *host(std::uint32_t a, std::uint32_t n) {
    if (a < kRamSize && n <= kRamSize - a) return g_ram + a;
    if ((a >> 14) == (kScratchpadBase >> 14) && (a & (kScratchpadSize - 1u)) + n <= kScratchpadSize) return g_spr + (a & (kScratchpadSize - 1u));
    return nullptr;
}

bool overlap(const std::uint8_t *a, std::size_t an, const std::uint8_t *b, std::size_t bn) { return a < b + bn && b < a + an; }

enum Native { kResidual, kLuma, kChroma, kGather, kMbCopy, kBits, kStartCode, kMbAddress, kNativeCount };
const char *const kNativeName[kNativeCount] = {"residual add", "luma prediction", "chroma prediction", "reference gather", "macroblock copy", "bit reads (IPU)", "start code searches", "macroblock addresses"};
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
    default: return false;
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

bool shadow(Cpu &c, std::uint32_t pc) {
    // Only the exact natives: the four of test 24 leave temporaries as they were and charge
    // about the guest's budget (their callers reload temporaries; checked by the harness).
    // 0x00569EB8 has no entry of its own (a tail jump reaches it).
    const bool exact = pc != 0x00563E10u && pc != 0x00568B40u && pc != 0x005692C0u && pc != 0x00569938u && pc != 0x00569EB8u;
    static std::vector<std::pair<std::uint32_t, std::uint64_t>> calls;  // per native, so rare ones are checked too
    auto it = std::find_if(calls.begin(), calls.end(), [pc](const auto &e) { return e.first == pc; });
    if (it == calls.end()) it = calls.insert(calls.end(), {pc, 0});
    if (!exact || it->second++ % shadow_every()) return call_native(c, pc);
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
    if (off() || g_in_shadow) return false;
    if (shadow_every()) return shadow(c, pc);
    return call_native(c, pc);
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
    if (shadow_every())
        std::fprintf(stderr, "[native] shadow checks so far: %llu same, %llu different, %llu handed over (not compared)\n",
                     static_cast<unsigned long long>(g_shadow_same), static_cast<unsigned long long>(g_shadow_differ), static_cast<unsigned long long>(g_shadow_handed));
    else if (off()) std::fprintf(stderr, "[native] off (PS2_NO_NATIVES)\n");
}

}  // namespace ps2
