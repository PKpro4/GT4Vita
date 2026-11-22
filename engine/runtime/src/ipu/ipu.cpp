#include "ipu.hpp"

#include "tables.hpp"
#include "../dmac.hpp"
#include "../hw.hpp"

#include "ps2/platform.hpp"
#include "ps2/state.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace ps2::ipu {

namespace {

using namespace tables;

struct NeedData {};
struct BadCode {};

constexpr std::uint32_t kEcd = 0x4000u, kScd = 0x8000u, kReset = 0x40000000u;
constexpr std::size_t kFifoBytes = 128;

constexpr std::uint8_t kDefaultIntra[64] = {
    8,  16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37, 19, 22, 26, 27, 29, 34, 34, 38, 22, 22, 26, 27, 29, 34, 37, 40,
    22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58, 26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83,
};

constexpr std::uint8_t kNonLinearScale[32] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  10, 12, 14, 16, 18, 20, 22,
                                              24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 104, 112};

struct Entry {
    std::uint8_t length = 0;
    std::uint32_t value = 0;
    bool operator==(const Entry &) const = default;
};

struct DctEntry {
    std::uint8_t length = 0;
    std::uint8_t run = 0;
    std::int16_t level = 0;
    bool operator==(const DctEntry &) const = default;
};

// Codes are looked up by their first `bits` bits. A full 2^bits table (256 KB for each DCT
// table) missed the Vita's caches on almost every coefficient, so the first 8 bits pick an
// entry and only codes longer than that read on into a copied block of the full table. The
// results are the full table's.
template <typename E>
struct TwoLevel {
    unsigned bits = 0, low = 0;      // low: the bits after the first 8 (0 for short tables)
    std::vector<E> first;            // one per prefix
    std::vector<std::int32_t> block; // -1: first[] is the entry, else where its block starts in rest
    std::vector<E> rest;

    const E &at(std::uint32_t index) const {
        const std::uint32_t p = index >> low;
        const std::int32_t b = block[p];
        return b < 0 ? first[p] : rest[static_cast<std::uint32_t>(b) + (index & ((1u << low) - 1u))];
    }
};

template <typename E>
TwoLevel<E> split(unsigned bits, const std::vector<E> &full) {
    TwoLevel<E> t;
    t.bits = bits;
    t.low = bits > 8 ? bits - 8 : 0;
    const std::uint32_t prefixes = 1u << (bits - t.low), size = 1u << t.low;
    t.first.resize(prefixes);
    t.block.assign(prefixes, -1);
    for (std::uint32_t p = 0; p < prefixes; ++p) {
        const E *b = &full[p * size];
        if (std::all_of(b, b + size, [&](const E &e) { return e == b[0]; })) {
            t.first[p] = b[0];
            continue;
        }
        t.block[p] = static_cast<std::int32_t>(t.rest.size());
        t.rest.insert(t.rest.end(), b, b + size);
    }
    return t;
}

using Lookup = TwoLevel<Entry>;
using DctLookup = TwoLevel<DctEntry>;

template <std::size_t N>
Lookup build(const Vlc (&table)[N]) {
    unsigned bits = 0;
    for (const Vlc &e : table) bits = std::max<unsigned>(bits, e.length);
    std::vector<Entry> full(std::size_t{1} << bits);
    for (const Vlc &e : table) {
        const unsigned shift = bits - e.length;
        for (std::uint32_t i = 0; i < (1u << shift); ++i) full[(static_cast<std::uint32_t>(e.code) << shift) | i] = {e.length, e.value};
    }
    return split(bits, full);
}

template <std::size_t N>
DctLookup build(const Dct (&table)[N]) {
    unsigned bits = 0;
    for (const Dct &e : table) bits = std::max<unsigned>(bits, e.length);
    std::vector<DctEntry> full(std::size_t{1} << bits);
    for (const Dct &e : table) {
        const unsigned shift = bits - e.length;
        for (std::uint32_t i = 0; i < (1u << shift); ++i) full[(static_cast<std::uint32_t>(e.code) << shift) | i] = {e.length, e.run, e.level};
    }
    return split(bits, full);
}

struct Tables {
    Lookup mbai = build(kMbAddressIncrement), mb_i = build(kMbTypeI), mb_p = build(kMbTypeP), mb_b = build(kMbTypeB);
    Lookup motion = build(kMotionCode), dmv = build(kDmVector), dc_luma = build(kDcSizeLuma), dc_chroma = build(kDcSizeChroma);
    Lookup cbp = build(kCodedBlockPattern);
    DctLookup dct0 = build(kDctTable0), dct1 = build(kDctTable1);
};

const Tables &tables() {
    static const Tables t;
    return t;
}

enum Command { kBclr, kIdec, kBdec, kVdec, kFdec, kSetiq, kSetvq, kCsc, kPack, kSetth };

std::vector<std::uint8_t> g_in;
std::size_t g_bit = 0;
std::vector<std::uint8_t> g_out;
std::size_t g_out_pos = 0;

std::uint32_t g_ctrl = 0, g_result = 0, g_command = 0;
int g_last = -1;
bool g_busy = false, g_decoding = false, g_interrupt = true, g_starved = false;
int g_phase = 0;
std::uint32_t g_qsc = 0, g_count = 0;
bool g_first = true;
std::uint8_t g_intra_iq[64], g_nonintra_iq[64];
std::uint16_t g_vqclut[16];
std::uint16_t g_th0 = 0, g_th1 = 0;
std::int16_t g_dc[3];
std::uint64_t g_commands[16], g_stalls = 0, g_out_qwords = 0;

// For the log every 30 s (report()): what the IPU did and the host time it took.
struct Window {
    std::uint64_t commands[16], us[16], macroblocks[16], stalls, in_qwords, out_qwords;
};
Window g_win{};

bool pull() {
    const IpuDoing doing("input from RAM (IPU_TO DMA)");
    std::uint8_t q[16];
    if (!dmac::ipu_pull(q)) return false;
    g_in.insert(g_in.end(), q, q + 16);
    ++g_win.in_qwords;
    return true;
}

bool have(std::size_t bits) {
    while (g_in.size() * 8 < g_bit + bits)
        if (!pull()) return false;
    return true;
}

std::size_t available() { return g_in.size() * 8 > g_bit ? g_in.size() * 8 - g_bit : 0; }

std::uint32_t bits_at(std::size_t bit, unsigned n) {
    if (!n) return 0;
    std::uint64_t v = 0;
    const std::size_t byte = bit >> 3;
    if (byte + 8 <= g_in.size()) {
        std::memcpy(&v, g_in.data() + byte, 8);
        v = __builtin_bswap64(v);
    } else {
        for (std::size_t i = 0; i < 8; ++i) v = (v << 8) | (byte + i < g_in.size() ? g_in[byte + i] : 0u);
    }
    return static_cast<std::uint32_t>((v << (bit & 7u)) >> (64 - n));
}

std::uint32_t peek(unsigned n) {
    if (!have(n)) throw NeedData{};
    return bits_at(g_bit, n);
}

std::uint32_t get(unsigned n) {
    const std::uint32_t v = peek(n);
    g_bit += n;
    return v;
}

void skip(unsigned n) {
    if (!have(n)) throw NeedData{};
    g_bit += n;
}

std::uint32_t peek_soft(unsigned n, std::size_t &avail) {
    have(n);
    avail = available();
    return bits_at(g_bit, n);
}

std::uint32_t decode(const Lookup &l) {
    std::size_t avail;
    const Entry &e = l.at(peek_soft(l.bits, avail));
    if (!e.length) {
        if (avail < l.bits) throw NeedData{};
        throw BadCode{};
    }
    if (e.length > avail) throw NeedData{};
    g_bit += e.length;
    return e.value;
}

std::uint32_t peek_now() {
    const unsigned n = static_cast<unsigned>(std::min<std::size_t>(32, available()));
    return n ? bits_at(g_bit, n) << (32 - n) : 0u;
}

void commit() {
    const std::size_t drop = std::min(g_bit / 128 * 16, g_in.size() / 16 * 16);
    g_in.erase(g_in.begin(), g_in.begin() + static_cast<std::ptrdiff_t>(drop));
    g_bit -= drop * 8;
}

void top_up() {
    while (g_in.size() < kFifoBytes && pull()) {}
}

unsigned dc_precision() { return (g_ctrl >> 16) & 3u; }
bool alternate_scan() { return g_ctrl & 0x100000u; }
bool intra_vlc_one() { return g_ctrl & 0x200000u; }
bool nonlinear_q() { return g_ctrl & 0x400000u; }
bool mpeg1() { return g_ctrl & 0x800000u; }
unsigned picture_type() { return (g_ctrl >> 24) & 7u; }

int read_dc_diff(int channel) {
    const unsigned size = decode(channel ? tables().dc_chroma : tables().dc_luma) & 0xFFFFu;
    if (!size) return 0;
    const int v = static_cast<int>(get(size));
    return v < (1 << (size - 1)) ? v + 1 - (1 << size) : v;
}

bool read_coefficient(const DctLookup &l, int &run, int &level) {
    std::size_t avail;
    const DctEntry &e = l.at(peek_soft(l.bits, avail));
    if (!e.length) {
        if (avail < l.bits) throw NeedData{};
        throw BadCode{};
    }
    if (e.length > avail) throw NeedData{};
    g_bit += e.length;
    if (e.run == kEscape) {
        run = static_cast<int>(get(6));
        if (mpeg1()) {
            int v = static_cast<int>(get(8));
            if (v == 0) v = static_cast<int>(get(8));
            else if (v == 128) v = static_cast<int>(get(8)) - 256;
            else if (v > 128) v -= 256;
            level = v;
        } else {
            const int v = static_cast<int>(get(12));
            level = v & 0x800 ? v - 0x1000 : v;
        }
        return true;
    }
    run = e.run;
    level = get(1) ? -e.level : e.level;
    return true;
}

// The inverse DCT by the Chen-Wang algorithm (IEEE ASSP-32, 1984) in integers, laid out as
// in the MPEG Software Simulation Group's reference decoder (see NOTICE): 11 multiplies per
// row or column instead of 64, and rows or columns with only a DC term take a shortcut. It
// meets IEEE 1180 like the IPU; the earlier matrix version took most of the IPU's time on
// the Vita (menus play movies).
constexpr int kW1 = 2841, kW2 = 2676, kW3 = 2408, kW5 = 1609, kW6 = 1108, kW7 = 565;  // 2048 * sqrt(2) * cos(i * pi / 16)

// (181 * v + 128) >> 8, about v / sqrt(2), in 64 bits: large coefficients overflow 32.
int half_root2(int v) { return static_cast<int>((std::int64_t{181} * v + 128) >> 8); }

void idct_row(int *b) {
    int x1 = b[4] * 2048, x2 = b[6], x3 = b[2], x4 = b[1], x5 = b[7], x6 = b[5], x7 = b[3];
    if (!(x1 | x2 | x3 | x4 | x5 | x6 | x7)) {
        const int dc = b[0] * 8;
        for (int i = 0; i < 8; ++i) b[i] = dc;
        return;
    }
    int x0 = b[0] * 2048 + 128;
    int x8 = kW7 * (x4 + x5);
    x4 = x8 + (kW1 - kW7) * x4;
    x5 = x8 - (kW1 + kW7) * x5;
    x8 = kW3 * (x6 + x7);
    x6 = x8 - (kW3 - kW5) * x6;
    x7 = x8 - (kW3 + kW5) * x7;
    x8 = x0 + x1;
    x0 -= x1;
    x1 = kW6 * (x3 + x2);
    x2 = x1 - (kW2 + kW6) * x2;
    x3 = x1 + (kW2 - kW6) * x3;
    x1 = x4 + x6;
    x4 -= x6;
    x6 = x5 + x7;
    x5 -= x7;
    x7 = x8 + x3;
    x8 -= x3;
    x3 = x0 + x2;
    x0 -= x2;
    x2 = half_root2(x4 + x5);
    x4 = half_root2(x4 - x5);
    b[0] = (x7 + x1) >> 8;
    b[1] = (x3 + x2) >> 8;
    b[2] = (x0 + x4) >> 8;
    b[3] = (x8 + x6) >> 8;
    b[4] = (x8 - x6) >> 8;
    b[5] = (x0 - x4) >> 8;
    b[6] = (x3 - x2) >> 8;
    b[7] = (x7 - x1) >> 8;
}

std::int16_t clip(int v) { return static_cast<std::int16_t>(std::clamp(v, -256, 255)); }

void idct_column(const int *b, std::int16_t *out) {
    int x1 = b[8 * 4] * 256, x2 = b[8 * 6], x3 = b[8 * 2], x4 = b[8 * 1], x5 = b[8 * 7], x6 = b[8 * 5], x7 = b[8 * 3];
    if (!(x1 | x2 | x3 | x4 | x5 | x6 | x7)) {
        const std::int16_t v = clip((b[0] + 32) >> 6);
        for (int i = 0; i < 8; ++i) out[8 * i] = v;
        return;
    }
    int x0 = b[0] * 256 + 8192;
    int x8 = kW7 * (x4 + x5) + 4;
    x4 = (x8 + (kW1 - kW7) * x4) >> 3;
    x5 = (x8 - (kW1 + kW7) * x5) >> 3;
    x8 = kW3 * (x6 + x7) + 4;
    x6 = (x8 - (kW3 - kW5) * x6) >> 3;
    x7 = (x8 - (kW3 + kW5) * x7) >> 3;
    x8 = x0 + x1;
    x0 -= x1;
    x1 = kW6 * (x3 + x2) + 4;
    x2 = (x1 - (kW2 + kW6) * x2) >> 3;
    x3 = (x1 + (kW2 - kW6) * x3) >> 3;
    x1 = x4 + x6;
    x4 -= x6;
    x6 = x5 + x7;
    x5 -= x7;
    x7 = x8 + x3;
    x8 -= x3;
    x3 = x0 + x2;
    x0 -= x2;
    x2 = half_root2(x4 + x5);
    x4 = half_root2(x4 - x5);
    out[8 * 0] = clip((x7 + x1) >> 14);
    out[8 * 1] = clip((x3 + x2) >> 14);
    out[8 * 2] = clip((x0 + x4) >> 14);
    out[8 * 3] = clip((x8 + x6) >> 14);
    out[8 * 4] = clip((x8 - x6) >> 14);
    out[8 * 5] = clip((x0 - x4) >> 14);
    out[8 * 6] = clip((x3 - x2) >> 14);
    out[8 * 7] = clip((x7 - x1) >> 14);
}

// in: 64 dequantised coefficients in raster order (changed in place), out: 64 samples.
void idct(int *in, std::int16_t *out) {
    for (int r = 0; r < 8; ++r) idct_row(in + r * 8);
    for (int c = 0; c < 8; ++c) idct_column(in + c, out + c);
}

void decode_block(std::int16_t *out, int channel, bool intra, std::uint32_t qsc) {
    int coef[64] = {};
    int index = 0;
    const DctLookup &table = intra && intra_vlc_one() ? tables().dct1 : tables().dct0;
    const bool table_one = &table == &tables().dct1;
    if (intra) {
        g_dc[channel] = static_cast<std::int16_t>(g_dc[channel] + read_dc_diff(channel));
        coef[0] = g_dc[channel];
        index = 1;
    } else if (peek(1)) {
        coef[0] = get(2) & 1u ? -1 : 1;
        index = 1;
    }
    for (;;) {
        if (index) {
            if (table_one ? peek(4) == 6u : peek(2) == 2u) {
                skip(table_one ? 4 : 2);
                break;
            }
        }
        int run = 0, level = 0;
        read_coefficient(table, run, level);
        index += run;
        if (index >= 64) throw BadCode{};
        coef[index++] = level;
    }
    const std::uint8_t *scan = alternate_scan() ? kAlternate : kZigzag;
    const std::uint8_t *weights = intra ? g_intra_iq : g_nonintra_iq;
    const int scale = mpeg1() || !nonlinear_q() ? static_cast<int>(qsc) * 2 : kNonLinearScale[qsc & 31u];
    int f[64] = {};
    int sum = 0;
    for (int k = 0; k < index; ++k) {  // coefficients past the last one read are zero
        const int v = coef[k];
        const int r = scan[k];
        int x;
        if (intra && k == 0) {
            x = v * (8 >> dc_precision());
        } else {
            if (!v) continue;
            const int sign = v > 0 ? 1 : -1;
            x = intra ? (v * weights[r] * scale * 2) / 32 : ((2 * v + sign) * weights[r] * scale) / 32;
            if (mpeg1() && x && !(x & 1)) x -= sign;
        }
        x = std::clamp(x, -2048, 2047);
        f[r] = x;
        sum += x;
    }
    if (!mpeg1() && !(sum & 1)) f[63] += f[63] & 1 ? -1 : 1;
    const IpuDoing doing("inverse DCT (BDEC, IDEC)");
    idct(f, out);
}

void decode_macroblock(std::int16_t *raw, bool intra, bool field, bool dc_reset, std::uint32_t qsc) {
    const unsigned cbp = intra ? 0x3Fu : decode(tables().cbp) & 0xFFu;
    if (dc_reset) g_dc[0] = g_dc[1] = g_dc[2] = static_cast<std::int16_t>(128 << dc_precision());
    std::int16_t blocks[6][64] = {};
    for (int b = 0; b < 6; ++b)
        if (cbp & (32u >> b)) decode_block(blocks[b], b < 4 ? 0 : b - 3, intra, qsc);
    for (int i = 0; i < 8; ++i) {
        const int top = field ? 2 * i : i, bottom = field ? 2 * i + 1 : i + 8;
        std::memcpy(raw + top * 16, blocks[0] + i * 8, 16);
        std::memcpy(raw + top * 16 + 8, blocks[1] + i * 8, 16);
        std::memcpy(raw + bottom * 16, blocks[2] + i * 8, 16);
        std::memcpy(raw + bottom * 16 + 8, blocks[3] + i * 8, 16);
    }
    std::memcpy(raw + 256, blocks[4], 128);
    std::memcpy(raw + 320, blocks[5], 128);
}

// One macroblock (16 x 16 Y, then 8 x 8 Cb and Cr) to RGBA32 or RGBA16, as the IPU's CSC does.
// Eight pixels at a time in 16-bit vector lanes (NEON on the Vita, where GCC had left the
// pixel loop scalar, about 25 instructions a pixel, in test 31). With Y' = max(Y - 16, 0),
// red is clamp((149 Y' + 204 V + 64) >> 7) and so on; 149 Y' + k = 2 (74 Y' + k / 2) + Y'
// for even k, so the same value is ((74 Y' + k / 2) + (Y' >> 1)) >> 6, which fits 16 bits
// (blue with 16512 added, in unsigned lanes). The alpha thresholds apply to every pixel
// (both 0, as when nothing is keyed, can never match: alpha 0x80).
using V8s = std::int16_t __attribute__((vector_size(16)));
using V8u = std::uint16_t __attribute__((vector_size(16)));
using V8b = std::uint8_t __attribute__((vector_size(8)));
using V4b = std::uint8_t __attribute__((vector_size(4)));
inline V8s clamp8(V8s a) {
    const V8s zero = {}, top = V8s{} + 255;
    a &= ~(a < zero);
    const V8s over = a > top;
    return (a & ~over) | (top & over);
}
inline V8s pairs(const std::uint8_t *p) {  // 4 bytes, each for 2 pixels, less 128
    V4b c;
    std::memcpy(&c, p, 4);
    return __builtin_convertvector(__builtin_shufflevector(c, c, 0, 0, 1, 1, 2, 2, 3, 3), V8s) - 128;
}
void convert(const std::uint8_t *raw, bool rgb16) {
    const V8s th0 = V8s{} + static_cast<std::int16_t>(g_th0), th1 = V8s{} + static_cast<std::int16_t>(g_th1);
    std::uint32_t px[256];
    for (int y = 0; y < 16; ++y) {
        const std::uint8_t *row = raw + y * 16, *cb = raw + 256 + (y >> 1) * 8, *cr = raw + 320 + (y >> 1) * 8;
        for (int h = 0; h < 2; ++h) {
            V8b yb;
            std::memcpy(&yb, row + 8 * h, 8);
            V8s l = __builtin_convertvector(yb, V8s) - 16;
            l &= ~(l < V8s{});
            const V8s u = pairs(cb + 4 * h), v = pairs(cr + 4 * h), base = 74 * l + 32 + (l >> 1);
            const V8s r = clamp8((base + 102 * v) >> 6);
            const V8s g = clamp8((base - 25 * u - 52 * v) >> 6);
            const V8s b = clamp8(reinterpret_cast<V8s>((reinterpret_cast<V8u>(base) + 129 * reinterpret_cast<V8u>(u) + 16512) >> 6) - 258);
            const V8s m0 = (r < th0) & (g < th0) & (b < th0), m1 = (r < th1) & (g < th1) & (b < th1);
            const V8s a = ~m0 & ((m1 & 0x40) | (~m1 & 0x80));
            const V8u rg = reinterpret_cast<V8u>(r) | reinterpret_cast<V8u>(g) << 8, ba = reinterpret_cast<V8u>(b) | reinterpret_cast<V8u>(a) << 8;
            const V8u lo = __builtin_shufflevector(rg, ba, 0, 8, 1, 9, 2, 10, 3, 11), hi = __builtin_shufflevector(rg, ba, 4, 12, 5, 13, 6, 14, 7, 15);
            std::memcpy(px + y * 16 + 8 * h, &lo, 16);  // R, G, B, A bytes per pixel (little-endian hosts)
            std::memcpy(px + y * 16 + 8 * h + 4, &hi, 16);
        }
    }
    const std::size_t at = g_out.size();
    if (!rgb16) {
        const auto *bytes = reinterpret_cast<const std::uint8_t *>(px);
        g_out.insert(g_out.end(), bytes, bytes + 1024);
        return;
    }
    std::uint16_t half[256];
    for (int i = 0; i < 256; ++i) {
        const std::uint32_t p = px[i];
        half[i] = static_cast<std::uint16_t>(((p & 0xFFu) >> 3) | (((p >> 8) & 0xFFu) >> 3) << 5 | (((p >> 16) & 0xFFu) >> 3) << 10 | ((p >> 31) << 15));
    }
    g_out.resize(at + 512);
    std::memcpy(g_out.data() + at, half, 512);
}

void emit_raw16(const std::int16_t *raw) {
    const auto *bytes = reinterpret_cast<const std::uint8_t *>(raw);
    g_out.insert(g_out.end(), bytes, bytes + 768);
}

bool start_code_follows() {
    std::size_t avail;
    const std::uint32_t next = peek_soft(8, avail);
    return avail >= 8 && next == 0;
}

template <typename F>
bool atomic(F &&body) {
    const std::size_t bit = g_bit;
    std::int16_t dc[3];
    std::memcpy(dc, g_dc, sizeof dc);
    const std::size_t out = g_out.size();
    try {
        body();
        return true;
    } catch (const NeedData &) {
        ++g_stalls;
        ++g_win.stalls;
        g_bit = bit;
        std::memcpy(g_dc, dc, sizeof dc);
        g_out.resize(out);
        return false;
    }
}

bool run_idec() {
    const bool dtd = (g_command >> 24) & 1u, rgb16 = (g_command >> 27) & 1u;
    for (;;) {
        bool ok = true;
        switch (g_phase) {
        case 0:
            ok = atomic([&] { skip(g_command & 0x3Fu); });
            if (ok) g_phase = 1;
            break;
        case 1:
            ok = atomic([&] {
                const std::uint32_t type = decode(tables().mb_i) & 0xFFFFu;
                const bool field = dtd && get(1);
                std::uint32_t qsc = g_qsc;
                if (type & 0x10u) qsc = get(5);
                std::int16_t raw[384];
                decode_macroblock(raw, true, field, g_first, qsc);
                std::uint8_t raw8[384];
                for (int i = 0; i < 384; ++i) raw8[i] = static_cast<std::uint8_t>(std::clamp<int>(raw[i], 0, 255));
                convert(raw8, rgb16);
                g_qsc = qsc;
            });
            if (ok) {
                g_first = false;
                ++g_win.macroblocks[kIdec];
                g_phase = 2;
            }
            break;
        case 2:
            ok = atomic([&] {
                std::size_t avail;
                const std::uint32_t next = peek_soft(8, avail);
                if (avail < 8) throw NeedData{};
                if (next == 0) {
                    g_bit = (g_bit + 7) & ~std::size_t{7};
                    g_phase = 3;
                    return;
                }
                std::uint32_t v;
                do v = decode(tables().mbai) & 0xFFFFu;
                while (v == 0x22u || v == 0x23u);
                g_phase = 1;
            });
            break;
        case 3:
            ok = atomic([&] {
                for (;;) {
                    std::size_t avail;
                    const std::uint32_t code = peek_soft(24, avail);
                    if (avail < 24 || code == 1) {
                        g_phase = 4;
                        return;
                    }
                    if (code != 0) throw BadCode{};
                    g_bit += 8;
                }
            });
            break;
        default:
            g_ctrl |= kScd;
            return true;
        }
        if (!ok) return false;
        commit();
    }
}

bool run_command() {
    const std::uint32_t cmd = g_command;
    switch (cmd >> 28) {
    case kBclr:
        g_in.clear();
        g_bit = cmd & 0x7Fu;
        return true;
    case kIdec:
        return run_idec();
    case kBdec: {
        const bool ok = atomic([&] {
            skip(cmd & 0x3Fu);
            std::int16_t raw[384];
            decode_macroblock(raw, (cmd >> 27) & 1u, (cmd >> 25) & 1u, (cmd >> 26) & 1u, (cmd >> 16) & 0x1Fu);
            emit_raw16(raw);
            ++g_win.macroblocks[kBdec];
        });
        if (!ok) return false;
        commit();
        if (start_code_follows()) {
            g_ctrl |= kScd;
            g_interrupt = false;
        }
        return true;
    }
    case kVdec: {
        const bool ok = atomic([&] {
            skip(cmd & 0x3Fu);
            const Lookup *table = nullptr;
            switch ((cmd >> 26) & 3u) {
            case 0: table = &tables().mbai; break;
            case 1:
                switch (picture_type()) {
                case 1: table = &tables().mb_i; break;
                case 2: table = &tables().mb_p; break;
                case 3: table = &tables().mb_b; break;
                default: throw BadCode{};
                }
                break;
            case 2: table = &tables().motion; break;
            default: table = &tables().dmv; break;
            }
            g_result = decode(*table);
        });
        if (ok) commit();
        return ok;
    }
    case kFdec: {
        const bool ok = atomic([&] {
            skip(cmd & 0x3Fu);
            g_result = peek(32);
        });
        if (ok) commit();
        return ok;
    }
    case kSetiq: {
        std::uint8_t *matrix = (cmd >> 27) & 1u ? g_nonintra_iq : g_intra_iq;
        std::uint8_t values[64];
        const bool ok = atomic([&] {
            skip(cmd & 0x3Fu);
            for (std::uint8_t &v : values) v = static_cast<std::uint8_t>(get(8));
        });
        if (!ok) return false;
        for (int k = 0; k < 64; ++k) matrix[kZigzag[k]] = values[k];
        commit();
        return true;
    }
    case kSetvq: {
        std::uint16_t values[16];
        const bool ok = atomic([&] {
            skip(cmd & 0x3Fu);
            for (std::uint16_t &v : values) v = static_cast<std::uint16_t>(get(16));
        });
        if (!ok) return false;
        std::memcpy(g_vqclut, values, sizeof values);
        commit();
        return true;
    }
    case kCsc:
        while (g_count) {
            std::uint8_t raw[384];
            const bool ok = atomic([&] {
                if (!(g_bit & 7u) && have(sizeof raw * 8)) {  // whole bytes: copy them
                    std::memcpy(raw, g_in.data() + g_bit / 8, sizeof raw);
                    g_bit += sizeof raw * 8;
                } else {
                    for (std::uint8_t &v : raw) v = static_cast<std::uint8_t>(get(8));
                }
                const IpuDoing doing("colour conversion of the pixels (CSC)");
                convert(raw, (cmd >> 27) & 1u);
            });
            if (!ok) return false;
            commit();
            --g_count;
            ++g_win.macroblocks[kCsc];
        }
        return true;
    case kSetth:
        g_th0 = static_cast<std::uint16_t>(cmd & 0x1FFu);
        g_th1 = static_cast<std::uint16_t>((cmd >> 16) & 0x1FFu);
        return true;
    default:
        std::fprintf(stderr, "[ipu] command 0x%08X is not implemented\n", cmd);
        return true;
    }
}

void drain() {
    const IpuDoing doing("output to RAM (IPU_FROM DMA)");
    if (g_out_pos + 16 <= g_out.size()) {
        const std::size_t n = dmac::ipu_push_many(g_out.data() + g_out_pos, (g_out.size() - g_out_pos) / 16);
        g_out_pos += n * 16;
        g_out_qwords += n;
        g_win.out_qwords += n;
    }
    if (g_out_pos == g_out.size()) {
        g_out.clear();
        g_out_pos = 0;
    }
}

void step() {
    const ps2::PhaseScope phase(ps2::kPhaseIpu);
    if (g_busy && g_decoding) {
        // Only the commands that decode or convert macroblocks are timed: GT4's movie
        // library reads its bits with about a million FDEC commands per 30 s (test 21).
        const int type = static_cast<int>(g_command >> 28);
        const bool timed = type == kBdec || type == kIdec || type == kCsc;
        static const char *const kDoing[16] = {"BCLR", "IDEC", "BDEC (decoding the coefficients)", "VDEC (one code for the game's bit reader)",
                                               "FDEC (32 bits for the game's bit reader)", "SETIQ", "SETVQ", "CSC (reading its input)", "PACK",
                                               "SETTH", "command A", "command B", "command C", "command D", "command E", "command F"};
        const IpuDoing doing(kDoing[type]);
        const std::uint64_t start = timed ? platform::clock_us() : 0;
        try {
            g_starved = !run_command();
            if (!g_starved) g_decoding = false;
        } catch (const BadCode &) {
            std::fprintf(stderr, "[ipu] bad code in command 0x%08X\n", g_command);
            g_ctrl |= kEcd;
            g_decoding = false;
            g_busy = false;
        }
        if (timed) g_win.us[type] += platform::clock_us() - start;
    }
    drain();
    if (g_busy && !g_decoding && g_out.empty()) {
        g_busy = false;
        if (g_interrupt) hw::intc_raise(8);
    }
    top_up();
}

}

void reset() {
    g_in.clear();
    g_out.clear();
    g_bit = g_out_pos = 0;
    g_ctrl = g_result = g_command = 0;
    g_last = -1;
    g_busy = g_decoding = false;
    std::memcpy(g_intra_iq, kDefaultIntra, 64);
    std::fill(std::begin(g_nonintra_iq), std::end(g_nonintra_iq), 16);
    std::memset(g_vqclut, 0, sizeof g_vqclut);
    g_th0 = g_th1 = 0;
    std::memset(g_dc, 0, sizeof g_dc);
}

std::uint32_t read32(std::uint32_t a) {
    switch (a & 0xFFFFFFFCu) {
    case 0x10002000u:
        return g_last == kVdec || g_last == kFdec ? g_result : peek_now();
    case 0x10002004u:
        return g_busy ? 0x80000000u : 0u;
    case 0x10002010u: {
        const std::uint32_t ifc = g_starved ? 0u : static_cast<std::uint32_t>(std::min<std::size_t>(8, g_in.size() / 16));
        const std::uint32_t ofc = static_cast<std::uint32_t>(std::min<std::size_t>(8, (g_out.size() - g_out_pos) / 16));
        return (g_ctrl & ~0x800000FFu) | (g_busy ? 0x80000000u : 0u) | ifc | (ofc << 4);
    }
    case 0x10002020u: {
        if (g_starved) return 0;
        const std::uint32_t bp = static_cast<std::uint32_t>(g_bit & 127u);
        std::uint32_t ifc = static_cast<std::uint32_t>(g_in.size() / 16 - std::min(g_in.size() / 16, g_bit / 128));
        std::uint32_t fp = 0;
        if (bp && ifc) {
            fp = 1;
            --ifc;
        }
        return (fp << 16) | (std::min<std::uint32_t>(ifc, 8) << 8) | bp;
    }
    case 0x10002030u:
        return g_busy ? 0u : peek_now();
    case 0x10002034u:
        return g_busy || available() < 32 ? 0x80000000u : 0u;
    default:
        return 0;
    }
}

void write32(std::uint32_t a, std::uint32_t v) {
    switch (a) {
    case 0x10002000u: {
    }
        g_ctrl &= ~(kEcd | kScd);
        g_starved = false;
        ++g_commands[v >> 28];
        ++g_win.commands[v >> 28];
        g_command = v;
        g_last = static_cast<int>(v >> 28);
        g_busy = g_decoding = g_interrupt = true;
        g_phase = 0;
        g_qsc = (v >> 16) & 0x1Fu;
        g_first = true;
        g_count = v & 0x7FFu;
        step();
        {
            static const char *trace = std::getenv("PS2_TRACE_IPU");
            static std::uint64_t traced = 0, from = trace ? std::strtoull(trace, nullptr, 10) : 0;
            if (trace && ++traced >= from && traced < from + 200000)
                std::fprintf(stderr, "[ipu] cmd 0x%08X -> result %08X ctrl %08X bit %llu next %08X%08X\n", v, g_result, g_ctrl, static_cast<unsigned long long>(g_bit),
                             bits_at(g_bit, 32), bits_at(g_bit + 32, 32));
        }
        break;
    case 0x10002010u:
        if (v & kReset) {
            g_starved = false;
            g_in.clear();
            g_out.clear();
            g_bit = g_out_pos = 0;
            g_busy = g_decoding = false;
            g_th0 = g_th1 = 0;
        }
        g_ctrl = (g_ctrl & ~0x3FFF0000u) | (v & 0x3FFF0000u);
        break;
    default:
        if (a >= 0x10007010u && a < 0x10007020u) {
            const std::uint8_t *bytes = reinterpret_cast<const std::uint8_t *>(&v);
            g_in.insert(g_in.end(), bytes, bytes + 4);
            step();
        }
        break;
    }
}

void write_fifo(const std::uint8_t *qword) {
    g_in.insert(g_in.end(), qword, qword + 16);
    step();
}

void read_fifo(std::uint8_t *qword) {
    if (g_out_pos + 16 <= g_out.size()) {
        std::memcpy(qword, g_out.data() + g_out_pos, 16);
        g_out_pos += 16;
    } else {
        std::memset(qword, 0, 16);
    }
    step();
}

void dma_started(int) { step(); }

std::size_t buffered_bits() { return g_starved ? 0 : available(); }

bool input_ready(std::size_t bytes, int codes) {
    if (g_starved || g_busy) return false;
    const std::size_t from = (g_bit + 7) / 8, have = g_in.size() > from ? g_in.size() - from : 0;
    if (have >= bytes) return true;
    static std::vector<std::uint8_t> next;
    next.resize(bytes + 16);
    next.resize(dmac::ipu_peek(next.data(), bytes + 16));
    if (have + next.size() >= bytes) return true;
    // Too little for 'bytes': enough when the start codes (00 00 01 xx) are in reach.
    const auto at = [&](std::size_t i) { return i < have ? g_in[from + i] : next[i - have]; };
    const std::size_t n = have + next.size();
    for (std::size_t i = 0; i + 4 <= n; ++i)
        if (!at(i) && !at(i + 1) && at(i + 2) == 1 && --codes == 0) return true;
    return false;
}

void report() {
    static const char *const kName[16] = {"BCLR", "IDEC", "BDEC", "VDEC", "FDEC", "SETIQ", "SETVQ", "CSC", "PACK", "SETTH", "A", "B", "C", "D", "E", "F"};
    std::string line;
    char part[128];
    for (int i = 0; i < 16; ++i) {
        if (!g_win.commands[i] && !g_win.us[i]) continue;
        std::snprintf(part, sizeof part, "%s%s %llu", line.empty() ? "" : ", ", kName[i], static_cast<unsigned long long>(g_win.commands[i]));
        line += part;
        if (g_win.us[i]) {  // only BDEC, IDEC and CSC are timed
            std::snprintf(part, sizeof part, " x %.1f ms", static_cast<double>(g_win.us[i]) / 1000.0);
            line += part;
        }
        if (g_win.macroblocks[i]) {
            std::snprintf(part, sizeof part, " (%llu macroblocks, %.0f us each)", static_cast<unsigned long long>(g_win.macroblocks[i]),
                          static_cast<double>(g_win.us[i]) / static_cast<double>(g_win.macroblocks[i]));
            line += part;
        }
    }
    if (line.empty()) return;
    std::fprintf(stderr, "[ipu] last 30 s: %s; waited for input %llu times, in %.1f MB, out %.1f MB\n", line.c_str(),
                 static_cast<unsigned long long>(g_win.stalls), static_cast<double>(g_win.in_qwords) * 16.0 / 1048576.0,
                 static_cast<double>(g_win.out_qwords) * 16.0 / 1048576.0);
    g_win = {};
}

void stats() {
    std::fprintf(stderr, "[ipu] commands:");
    for (int i = 0; i < 16; ++i)
        if (g_commands[i]) std::fprintf(stderr, " %X:%llu", i, static_cast<unsigned long long>(g_commands[i]));
    std::fprintf(stderr, " stalls %llu out %llu qwords, busy %d decoding %d cmd 0x%08X in %llu bytes bit %llu out %llu\n",
                 static_cast<unsigned long long>(g_stalls), static_cast<unsigned long long>(g_out_qwords), g_busy, g_decoding, g_command,
                 static_cast<unsigned long long>(g_in.size()), static_cast<unsigned long long>(g_bit), static_cast<unsigned long long>(g_out.size() - g_out_pos));
}

}

namespace ps2::ipu {

void state(ps2::state::Stream &s) {
    s.tag("ipu");
    s.vec(g_in);
    s.size(g_bit);
    s.vec(g_out);
    s.size(g_out_pos);
    s.pod(g_ctrl);
    s.pod(g_result);
    s.pod(g_command);
    s.pod(g_last);
    s.pod(g_busy);
    s.pod(g_decoding);
    s.pod(g_interrupt);
    s.pod(g_starved);
    s.pod(g_phase);
    s.pod(g_qsc);
    s.pod(g_count);
    s.pod(g_first);
    s.pod(g_intra_iq);
    s.pod(g_nonintra_iq);
    s.pod(g_vqclut);
    s.pod(g_th0);
    s.pod(g_th1);
    s.pod(g_dc);
}

}
