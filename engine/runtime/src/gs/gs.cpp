#include <array>
#include "gs.hpp"

#include "gif.hpp"
#include "queue.hpp"
#include "../render/render.hpp"
#include "../framecap.hpp"
#include "raster.hpp"
#include "hw/hw.hpp"
#include "../hw.hpp"
#ifdef PS2_GPU
#include "gpu/gpu.hpp"
#endif

#include "ps2/platform.hpp"
#include "ps2/state.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <chrono>
#include <iterator>
#include <stdexcept>
#include <utility>
#include <string>
#include <functional>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace ps2::gs {

State g_state;
std::uint32_t g_setup_generation = 0;
std::uint32_t g_clut_stamp = 1;
std::uint64_t g_clut_same_loads = 0, g_clut_same_same = 0;  // PS2_CLUT_SAME counters (PS2_GS_DEBUG line)

void serve_state(const void *payload);

namespace capture { void clut(std::uint64_t tex0); }  // PS2_CAPTURE_VERTS
namespace {

alignas(64) std::uint8_t g_memory[kMemorySize];

std::uint64_t g_pmode, g_smode1, g_smode2, g_srfsh, g_synch1, g_synch2, g_syncv;
std::uint64_t g_dispfb[2], g_display[2], g_extbuf, g_extdata, g_extwrite, g_bgcolor;
std::uint64_t g_csr = 0x551B4000ull, g_imr = 0x7F00ull, g_busdir, g_siglblid;
std::uint32_t g_finish_pending = 0;
std::uint64_t g_primitives = 0;

#ifdef PS2_GPU
bool gpu_on() { return gpu::mode() != gpu::Mode::off; }
bool cpu_raster() { return gpu::mode() != gpu::Mode::primary; }
#else
constexpr bool gpu_on() { return false; }
constexpr bool cpu_raster() { return true; }
#endif

// PS2_GS=none draws nothing and keeps the rest (registers, transfers, CLUT loads,
// local copies): fast headless regression runs, and a stub renderer for bring-up.
// PS2_DRAW_EVERY=n rasterizes only the two frames before every nth vblank, so the frame
// shown then is complete: a snapshot view for a host too slow to rasterize every frame
// (single-threaded runs only; effects that reuse older frames come out wrong).
bool draws() {
    static const bool on = [] {
        const char *backend = std::getenv("PS2_GS");
        return !backend || std::strcmp(backend, "none") != 0;
    }();
    static const std::uint64_t every = [] {
        const char *e = std::getenv("PS2_DRAW_EVERY");
        return e ? std::strtoull(e, nullptr, 10) : 0ull;
    }();
    if (!on || every <= 1) return on;
    const std::uint64_t shown_at = frame_count() + 1;
    return shown_at % every == 0 || shown_at % every == every - 1;
}

// PS2_FRAMESKIP=n (GPU renderer): of every n + 1 frames the game shows, n are not drawn and
// not presented (the screen keeps the last one drawn); transfers, CLUT loads and the rest
// still happen. Render thread only. Effects that read older frames or the EE reading back
// a skipped frame see what was drawn before.
unsigned frameskip() {
    static const unsigned n = [] {
        const char *e = std::getenv("PS2_FRAMESKIP");
        return e ? static_cast<unsigned>(std::strtoul(e, nullptr, 10)) : 0u;
    }();
    return n;
}
bool g_skip_frame = false;  // the frame being drawn now is not shown
// Per frame buffer (FBP, 2048-word units): its last draw was skipped. The game may show a
// buffer one frame after drawing it, so what is presented is decided by the buffer shown.
bool g_fb_stale[512];
std::uint64_t g_frames_seen = 0, g_frames_skipped = 0;

bool trace_display() {
    static const bool enabled = std::getenv("PS2_TRACE_DISPLAY") != nullptr;
    return enabled;
}
std::uint64_t g_writes[128];
std::vector<std::uint32_t> g_gpu_frame;
bool g_odd_field = false;

struct Transfer {
    bool active = false;
    std::uint32_t x = 0, y = 0;
    std::uint32_t pending_bits = 0, pending = 0;
} g_transfer;

std::uint32_t g_off32[32][64], g_offz32[32][64];
std::uint32_t g_off16[64][64], g_off16s[64][64], g_offz16[64][64], g_offz16s[64][64];
std::uint32_t g_off8[64][128], g_off4[128][128];
// 16-bit copies of the tables read_row walks (every offset is < 16384): a quarter of the cache for T4, half for the rest (filled by build_tables).
std::uint16_t g_o32_16[32][64], g_o16_16[64][64], g_o8_16[64][128], g_o4_16[128][128];

const int kBlock32[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23}, {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
const int kBlockZ32[4][8] = {{24, 25, 28, 29, 8, 9, 12, 13}, {26, 27, 30, 31, 10, 11, 14, 15}, {16, 17, 20, 21, 0, 1, 4, 5}, {18, 19, 22, 23, 2, 3, 6, 7}};
const int kColumn32[2][8] = {{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}};
const int kBlock16[8][4] = {{0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15}, {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
const int kBlock16S[8][4] = {{0, 2, 16, 18}, {1, 3, 17, 19}, {8, 10, 24, 26}, {9, 11, 25, 27}, {4, 6, 20, 22}, {5, 7, 21, 23}, {12, 14, 28, 30}, {13, 15, 29, 31}};
const int kBlockZ16[8][4] = {{24, 26, 16, 18}, {25, 27, 17, 19}, {28, 30, 20, 22}, {29, 31, 21, 23}, {8, 10, 0, 2}, {9, 11, 1, 3}, {12, 14, 4, 6}, {13, 15, 5, 7}};
const int kBlockZ16S[8][4] = {{24, 26, 8, 10}, {25, 27, 9, 11}, {16, 18, 0, 2}, {17, 19, 1, 3}, {28, 30, 12, 14}, {29, 31, 13, 15}, {20, 22, 4, 6}, {21, 23, 5, 7}};
const int kColumn16[2][16] = {{0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27}, {4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31}};
const int kColumnWord[2][2][8] = {{{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}}, {{8, 9, 12, 13, 0, 1, 4, 5}, {10, 11, 14, 15, 2, 3, 6, 7}}};

void build_tables() {
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 64; ++x) {
            const int column = (y & 7) / 2, cy = y & 1, cx = x & 7;
            g_off32[y][x] = static_cast<std::uint32_t>(kBlock32[y / 8][x / 8] * 256 + column * 64 + kColumn32[cy][cx] * 4);
            g_offz32[y][x] = static_cast<std::uint32_t>(kBlockZ32[y / 8][x / 8] * 256 + column * 64 + kColumn32[cy][cx] * 4);
        }
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) {
            const int column = (y & 7) / 2, cy = y & 1, cx = x & 15;
            const int inner = column * 64 + kColumn16[cy][cx] * 2;
            g_off16[y][x] = static_cast<std::uint32_t>(kBlock16[y / 8][x / 16] * 256 + inner);
            g_off16s[y][x] = static_cast<std::uint32_t>(kBlock16S[y / 8][x / 16] * 256 + inner);
            g_offz16[y][x] = static_cast<std::uint32_t>(kBlockZ16[y / 8][x / 16] * 256 + inner);
            g_offz16s[y][x] = static_cast<std::uint32_t>(kBlockZ16S[y / 8][x / 16] * 256 + inner);
        }
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 128; ++x) {
            const int block = kBlock32[(y / 16) & 3][(x / 16) & 7];
            int wx = x % 16, wy = y % 16;
            const int column = wy / 4;
            wy %= 4;
            std::uint32_t table = static_cast<std::uint32_t>((wy & 2) >> 1);
            const std::uint32_t byte = static_cast<std::uint32_t>(((wx & 8) >> 2) + ((wy & 2) >> 1));
            table ^= static_cast<std::uint32_t>((y / 4) & 1);
            g_off8[y][x] = static_cast<std::uint32_t>(block * 256 + column * 64 + kColumnWord[table][wy & 1][wx & 7] * 4) + byte;
        }
    for (int y = 0; y < 128; ++y)
        for (int x = 0; x < 128; ++x) {
            const int block = kBlock16[(y / 16) & 7][(x / 32) & 3];
            int wx = x % 32, wy = y % 16;
            const int column = wy / 4;
            wy %= 4;
            const std::uint32_t shift = static_cast<std::uint32_t>((wx & 0x18) + ((wy & 2) << 1));
            const std::uint32_t nibble = shift / 4;
            std::uint32_t table = static_cast<std::uint32_t>((wy & 2) >> 1);
            table ^= static_cast<std::uint32_t>(column & 1);
            g_off4[y][x] = static_cast<std::uint32_t>((column * 64 + block * 256 + kColumnWord[table][wy & 1][wx & 7] * 4) * 2) + nibble;
        }
    for (int y = 0; y < 32; ++y) for (int x = 0; x < 64; ++x) g_o32_16[y][x] = static_cast<std::uint16_t>(g_off32[y][x]);
    for (int y = 0; y < 64; ++y) for (int x = 0; x < 64; ++x) g_o16_16[y][x] = static_cast<std::uint16_t>(g_off16[y][x]);
    for (int y = 0; y < 64; ++y) for (int x = 0; x < 128; ++x) g_o8_16[y][x] = static_cast<std::uint16_t>(g_off8[y][x]);
    for (int y = 0; y < 128; ++y) for (int x = 0; x < 128; ++x) g_o4_16[y][x] = static_cast<std::uint16_t>(g_off4[y][x]);
}

std::uint32_t wrap(std::uint32_t a) { return a & (kMemorySize - 1); }

template <typename T>
T get(std::uint32_t a) {
    T v;
    std::memcpy(&v, g_memory + wrap(a), sizeof v);
    return v;
}

template <typename T>
void put(std::uint32_t a, T v) { std::memcpy(g_memory + wrap(a), &v, sizeof v); }

std::uint32_t page_address(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t pw, std::uint32_t ph) {
    const std::uint32_t per_row = std::max<std::uint32_t>(1, bw * 64 / pw);
    return bp * 256 + ((x / pw) + (y / ph) * per_row) * 8192;
}

void raise(std::uint32_t bit) {
    g_csr |= bit;
    if (!(g_imr & (bit << 8))) ps2::hw::intc_raise(0);
}

std::uint32_t bits_per_pixel(std::uint32_t psm) {
    switch (psm) {
    case PSMCT24: case PSMZ24: return 24;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
    case PSMT8: return 8;
    case PSMT4: return 4;
    case PSMT8H: return 8;
    case PSMT4HL: case PSMT4HH: return 4;
    default: return 32;
    }
}

struct DownloadKey {
    std::uint64_t buf, pos, reg;
    std::uint32_t offset, qwords;
    bool operator==(const DownloadKey &) const = default;
};

struct CachedDownload {
    DownloadKey key;
    std::vector<std::uint8_t> data;
    std::uint64_t used;
};

std::mutex g_cache_mutex;
std::vector<CachedDownload> g_download_cache;
std::uint64_t g_cache_clock = 0;
DownloadKey g_shadow{};

void remember(const DownloadKey &key, const std::uint8_t *data, std::size_t bytes) {
    std::lock_guard lock(g_cache_mutex);
    auto it = std::find_if(g_download_cache.begin(), g_download_cache.end(), [&](const CachedDownload &c) { return c.key == key; });
    if (it == g_download_cache.end()) {
        if (g_download_cache.size() >= 16)
            g_download_cache.erase(std::min_element(g_download_cache.begin(), g_download_cache.end(),
                                                    [](const CachedDownload &a, const CachedDownload &b) { return a.used < b.used; }));
        it = g_download_cache.insert(g_download_cache.end(), CachedDownload{key, {}, 0});
    }
    it->data.assign(data, data + bytes);
    it->used = ++g_cache_clock;
}

void forget(const DownloadKey &key) {
    std::lock_guard lock(g_cache_mutex);
    std::erase_if(g_download_cache, [&](const CachedDownload &c) { return c.key == key; });
}

#ifdef PS2_GPU
std::vector<std::pair<std::uint32_t, std::uint32_t>> g_seen_ranges;
std::uint32_t g_transfer_serial = 0, g_stale_first = 0, g_stale_bytes = 0;
bool g_transfer_stale = false;

void download_source(const State &s) {
    const std::uint32_t sbp = static_cast<std::uint32_t>(s.bitbltbuf) & 0x3FFFu, sbw = static_cast<std::uint32_t>(s.bitbltbuf >> 16) & 0x3Fu;
    const std::uint32_t spsm = static_cast<std::uint32_t>(s.bitbltbuf >> 24) & 0x3Fu;
    const std::uint32_t x = static_cast<std::uint32_t>(s.trxpos) & 0x7FFu, y = static_cast<std::uint32_t>(s.trxpos >> 16) & 0x7FFu;
    const std::uint32_t w = static_cast<std::uint32_t>(s.trxreg) & 0xFFFu, h = static_cast<std::uint32_t>(s.trxreg >> 32) & 0xFFFu;
    const bool half = bits_per_pixel(spsm) == 16;
    const std::uint32_t pw = spsm == PSMT8 || spsm == PSMT4 ? 128 : 64, ph = spsm == PSMT4 ? 128 : spsm == PSMT8 || half ? 64 : 32;
    const std::uint32_t first = page_address(sbp, sbw, x, y, pw, ph);
    const std::uint32_t end = page_address(sbp, sbw, x + w - 1, y + h - 1, pw, ph) + 8192;
    ++g_transfer_serial;
    g_transfer_stale = false;
    if (!w || !h || x + w > 2048 || y + h > 2048 || end > kMemorySize) {
        gpu::download(g_memory);
        return;
    }
    const std::pair<std::uint32_t, std::uint32_t> range{first, end - first};
    if (queue::active() && std::find(g_seen_ranges.begin(), g_seen_ranges.end(), range) != g_seen_ranges.end()) {
        gpu::download_async(g_memory, first, end - first, g_transfer_serial);
        g_transfer_stale = true;
        g_stale_first = first;
        g_stale_bytes = end - first;
        return;
    }
    gpu::download(g_memory, first, end - first);
    g_seen_ranges.push_back(range);
    if (g_seen_ranges.size() > 8) g_seen_ranges.erase(g_seen_ranges.begin());
}
#endif

void exact_download() {
#ifdef PS2_GPU
    if (!g_transfer_stale) return;
    g_transfer_stale = false;
    if (!gpu::finish_download(g_transfer_serial)) gpu::download(g_memory, g_stale_first, g_stale_bytes);
#endif
}

void transfer_pixel(std::uint32_t value) {
    const std::uint64_t buf = g_state.bitbltbuf, pos = g_state.trxpos, reg = g_state.trxreg;
    const std::uint32_t dbp = static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu;
    const std::uint32_t dbw = static_cast<std::uint32_t>(buf >> 48) & 0x3Fu;
    const std::uint32_t dpsm = static_cast<std::uint32_t>(buf >> 56) & 0x3Fu;
    const std::uint32_t dsax = static_cast<std::uint32_t>(pos >> 32) & 0x7FFu;
    const std::uint32_t dsay = static_cast<std::uint32_t>(pos >> 48) & 0x7FFu;
    const std::uint32_t rrw = static_cast<std::uint32_t>(reg) & 0xFFFu;
    const std::uint32_t rrh = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    if (!g_transfer.active || !rrw) return;
    write_pixel(dpsm, dbp, dbw, (dsax + g_transfer.x) & 0x7FFu, (dsay + g_transfer.y) & 0x7FFu, value);
    if (++g_transfer.x >= rrw) {
        g_transfer.x = 0;
        if (++g_transfer.y >= rrh) g_transfer.active = false;
    }
}

// Microseconds of GIF packet time in image transfers, local copies and CLUT loads.
std::uint64_t g_part_us[3], g_part_us_shown[3];
// Inside CLUT loads (test 55 log: 10 s of 30 s in a race, the 256-entry copy itself should be ~1 us):
// loads seen, loads kept on the GPU / skipped (returned early), the time in before_clut_load +
// before_read, and the time in the copy loop.
std::uint64_t g_clut_n[3], g_clut_n_shown[3], g_clut_us[3], g_clut_us_shown[3];
struct PartTimer {  // platform::clock_us: steady_clock is a slow system call on the Vita
    std::uint64_t &into;
    std::uint64_t start = platform::clock_us();
    RenderDoing doing;  // for the sampler
    PartTimer(std::uint64_t &counter, const char *what) : into(counter), doing(what) {}
    ~PartTimer() { into += platform::clock_us() - start; }
};

// PS2_FAST_IMAGE=0 switches the fast image paths off (the code that was here before them runs instead). Default on: native/tools/gswrite
// compares both against a write_row reference on random transfers of every format.
int g_fast_image = -1;
bool fast_image() {
    if (g_fast_image < 0) {
        const char *e = std::getenv("PS2_FAST_IMAGE");
        g_fast_image = (e && e[0] == '0') ? 0 : 1;
        std::fprintf(stderr, "[gs] PS2_FAST_IMAGE %s\n", g_fast_image ? "on" : "off");
    }
    return g_fast_image != 0;
}

// Image transfer bytes by path and time by format class, for the stats line.
enum ImagePath { kPT8Block, kPT8Row, kPC32Block, kPC32Row, kPT4, kPC16, kPHi, kPC24, kPOld, kPaths };
const char *const kPathName[kPaths] = {"T8 blocks", "T8 rows", "C32 blocks", "C32 rows", "T4", "C16", "T8H/T4H", "C24", "other/off"};
const char *const kClassName[7] = {"T8", "C32", "T4", "C16", "T8H/T4H", "C24", "other"};
std::uint64_t g_img_path_bytes[kPaths], g_img_path_shown[kPaths], g_img_class_us[7], g_img_class_shown[7];

std::uint32_t image_class(std::uint32_t psm) {
    switch (psm) {
    case PSMT8: return 0;
    case PSMCT32: return 1;
    case PSMT4: return 2;
    case PSMCT16: return 3;
    case PSMT8H: case PSMT4HL: case PSMT4HH: return 4;
    case PSMCT24: return 5;
    default: return 6;
    }
}

struct ImageClassTimer {  // one extra clock read per call: the start comes from the PartTimer
    std::uint64_t start;
    std::uint32_t cls;
    ~ImageClassTimer() { g_img_class_us[cls] += platform::clock_us() - start; }
};

std::uint8_t g_carry[4];
std::size_t g_carried = 0;
// Image transfer bytes and calls by format, for the stats line (no clock reads: they cost).
std::uint64_t g_image_bytes[64], g_image_calls[64];

// Straight-from-the-bytes row writers for the two formats that carry almost all image traffic (8-bit indexed, 32-bit colour): no widening
// to u32, no lambda, and the page base worked out once per page run (the pages are 8 KB aligned, so the wrap is done once). Same results as
// write_row (checked against it on random data, see native/tools/gswrite).
void write_row8_raw(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, const std::uint8_t *in);
void write_row32_raw(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, const std::uint8_t *in);
// The same for the other formats (nib: the first source pixel is the high nibble of its byte; PSMT4 / PSMT4HL / PSMT4HH).
void write_row16_raw(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, const std::uint8_t *in);
void write_row_hi_raw(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, const std::uint8_t *in, bool nib);
void write_row4_raw(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, const std::uint8_t *in, bool nib);
void write_row24_raw(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, const std::uint8_t *in);
// Whole bands of 16 rows (PSMT8) / 8 rows (PSMCT32) written block by block; src points at the first pixel of the band, stride in bytes.
void write_band8(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t width, const std::uint8_t *src);
void write_band32(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t width, const std::uint8_t *src);

void advance_transfer(std::uint32_t n, std::uint32_t rrw, std::uint32_t rrh) {
    if ((g_transfer.x += n) >= rrw) {
        g_transfer.x = 0;
        if (++g_transfer.y >= rrh) g_transfer.active = false;
    }
}

bool fast_format(std::uint32_t psm) {
    switch (psm) {
    case PSMT8: case PSMCT32: case PSMCT16: case PSMT8H: case PSMT4HL: case PSMT4HH: case PSMT4: return true;
    default: return false;
    }
}

// The fast paths for the formats fast_format accepts (destination base page aligned). Same order and wrapping as the general loop in feed_image.
void image_fast(std::uint32_t psm, const std::uint8_t *data, std::size_t bytes, std::uint32_t dbp, std::uint32_t dbw, std::uint32_t dsax, std::uint32_t dsay,
                std::uint32_t rrw, std::uint32_t rrh) {
    const std::uint32_t bits = bits_per_pixel(psm);
    const std::size_t total = bytes * 8;
    for (std::size_t bit = 0; bit + bits <= total && g_transfer.active;) {
        const std::uint32_t tx = g_transfer.x;
        const std::uint32_t x = (dsax + tx) & 0x7FFu, y = (dsay + g_transfer.y) & 0x7FFu;
        const std::size_t left = (total - bit) / bits;
        const std::uint8_t *from = data + bit / 8;
        if (tx == 0 && x + rrw <= 2048 && g_transfer.y < rrh) {
            const std::size_t rows_left = rrh - g_transfer.y;
            if (psm == PSMT8 && !(x & 15u) && !(rrw & 15u) && !(y & 15u) && rows_left >= 16 && left >= static_cast<std::size_t>(rrw) * 16) {
                write_band8(dbp, dbw, x, y, rrw, from);
                g_img_path_bytes[kPT8Block] += static_cast<std::uint64_t>(rrw) * 16;
                bit += static_cast<std::size_t>(rrw) * 16 * 8;
                if ((g_transfer.y += 16) >= rrh) g_transfer.active = false;
                continue;
            }
            if (psm == PSMCT32 && !(x & 7u) && !(rrw & 7u) && !(y & 7u) && rows_left >= 8 && left >= static_cast<std::size_t>(rrw) * 8) {
                write_band32(dbp, dbw, x, y, rrw, from);
                g_img_path_bytes[kPC32Block] += static_cast<std::uint64_t>(rrw) * 32;
                bit += static_cast<std::size_t>(rrw) * 8 * 32;
                if ((g_transfer.y += 8) >= rrh) g_transfer.active = false;
                continue;
            }
        }
        const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>({left, rrw - tx, 2048 - x}));
        const bool nib = (bit & 4u) != 0;
        switch (psm) {
        case PSMT8: write_row8_raw(dbp, dbw, x, y, n, from); g_img_path_bytes[kPT8Row] += n; break;
        case PSMCT32: write_row32_raw(dbp, dbw, x, y, n, from); g_img_path_bytes[kPC32Row] += n * 4ull; break;
        case PSMCT16: write_row16_raw(dbp, dbw, x, y, n, from); g_img_path_bytes[kPC16] += n * 2ull; break;
        case PSMT4: write_row4_raw(dbp, dbw, x, y, n, from, nib); g_img_path_bytes[kPT4] += (n + 1) / 2; break;
        default: write_row_hi_raw(psm, dbp, dbw, x, y, n, from, nib); g_img_path_bytes[kPHi] += bits == 8 ? n : (n + 1) / 2; break;
        }
        bit += static_cast<std::size_t>(n) * bits;
        advance_transfer(n, rrw, rrh);
    }
}

// PSMCT24 from the bytes: whole pixels straight into the buffer, the odd bytes at either end through g_carry as before.
void image24_fast(const std::uint8_t *data, std::size_t bytes, std::uint32_t dbp, std::uint32_t dbw, std::uint32_t dsax, std::uint32_t dsay, std::uint32_t rrw,
                  std::uint32_t rrh) {
    std::size_t i = 0;
    for (; i < bytes && g_transfer.active && g_carried; ++i) {
        g_carry[g_carried++] = data[i];
        if (g_carried == 3) {
            transfer_pixel(g_carry[0] | (g_carry[1] << 8) | (g_carry[2] << 16));
            g_carried = 0;
        }
    }
    while (g_transfer.active && bytes - i >= 3) {
        const std::uint32_t x = (dsax + g_transfer.x) & 0x7FFu, y = (dsay + g_transfer.y) & 0x7FFu;
        const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>({(bytes - i) / 3, rrw - g_transfer.x, 2048 - x}));
        write_row24_raw(dbp, dbw, x, y, n, data + i);
        g_img_path_bytes[kPC24] += n * 3ull;
        i += static_cast<std::size_t>(n) * 3;
        advance_transfer(n, rrw, rrh);
    }
    for (; i < bytes && g_transfer.active; ++i) g_carry[g_carried++] = data[i];
}

void feed_image_raw(const std::uint8_t *data, std::size_t bytes) {
    const PartTimer timed(g_part_us[0], "image transfers");
    const std::uint32_t image_psm = static_cast<std::uint32_t>(g_state.bitbltbuf >> 56) & 0x3Fu;
    g_image_bytes[image_psm] += bytes;
    ++g_image_calls[image_psm];
    const ImageClassTimer class_timer{timed.start, image_class(image_psm)};
#ifdef PS2_GPU
    if (gpu_on() && (g_state.trxdir & 3u) == 0) gpu::image_data(data, bytes);
#endif
    if (!cpu_raster()) return;
    if (!g_transfer.active || (g_state.trxdir & 3u) != 0) return;
    const std::uint32_t psm = static_cast<std::uint32_t>(g_state.bitbltbuf >> 56) & 0x3Fu;
    const std::uint32_t bits = bits_per_pixel(psm);
    // A row (or what the data holds of it) at a time; transfer_pixel's order and wrapping.
    const std::uint64_t buf = g_state.bitbltbuf, pos = g_state.trxpos, reg = g_state.trxreg;
    const std::uint32_t dbp = static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, dbw = static_cast<std::uint32_t>(buf >> 48) & 0x3Fu;
    const std::uint32_t dsax = static_cast<std::uint32_t>(pos >> 32) & 0x7FFu, dsay = static_cast<std::uint32_t>(pos >> 48) & 0x7FFu;
    const std::uint32_t rrw = static_cast<std::uint32_t>(reg) & 0xFFFu, rrh = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    // The fast paths take the raw page pointer, which is only the wrapped address when the buffer starts on a page.
    const bool fast = fast_image() && !(dbp & 31u) && rrw;
    if (bits == 24) {
        if (fast && psm == PSMCT24) {
            image24_fast(data, bytes, dbp, dbw, dsax, dsay, rrw, rrh);
            return;
        }
        g_img_path_bytes[kPOld] += bytes;
        for (std::size_t i = 0; i < bytes && g_transfer.active; ++i) {
            g_carry[g_carried++] = data[i];
            if (g_carried == 3) {
                transfer_pixel(g_carry[0] | (g_carry[1] << 8) | (g_carry[2] << 16));
                g_carried = 0;
            }
        }
        return;
    }
    if (!rrw) return;
    if (fast && fast_format(psm)) {
        image_fast(psm, data, bytes, dbp, dbw, dsax, dsay, rrw, rrh);
        return;
    }
    g_img_path_bytes[kPOld] += bytes;
    std::uint32_t values[256];
    for (std::size_t bit = 0; bit + bits <= bytes * 8 && g_transfer.active;) {
        const std::uint32_t x = (dsax + g_transfer.x) & 0x7FFu;
        const std::size_t left = (bytes * 8 - bit) / bits;
        const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>({left, rrw - g_transfer.x, 2048 - x, 256}));
        // One loop per size: a memcpy of bits / 8 bytes was a library call per pixel (test
        // 20: the movie's 640x448 frames took a third of the render thread).
        const std::uint8_t *from = data + bit / 8;
        if (bits == 8 && psm == PSMT8) {
            write_row8_raw(dbp, dbw, x, (dsay + g_transfer.y) & 0x7FFu, n, from);
            bit += static_cast<std::size_t>(n) * 8;
            if ((g_transfer.x += n) >= rrw) {
                g_transfer.x = 0;
                if (++g_transfer.y >= rrh) g_transfer.active = false;
            }
            continue;
        }
        if (bits == 32 && psm == PSMCT32) {
            write_row32_raw(dbp, dbw, x, (dsay + g_transfer.y) & 0x7FFu, n, from);
            bit += static_cast<std::size_t>(n) * 32;
            if ((g_transfer.x += n) >= rrw) {
                g_transfer.x = 0;
                if (++g_transfer.y >= rrh) g_transfer.active = false;
            }
            continue;
        }
        switch (bits) {
        case 32: std::memcpy(values, from, n * 4u); break;
        case 16:
            for (std::uint32_t i = 0; i < n; ++i) values[i] = static_cast<std::uint32_t>(from[2 * i] | (from[2 * i + 1] << 8));
            break;
        case 8:
            for (std::uint32_t i = 0; i < n; ++i) values[i] = from[i];
            break;
        default:
            for (std::uint32_t i = 0, b = static_cast<std::uint32_t>(bit); i < n; ++i, b += 4) values[i] = (data[b / 8] >> (b & 4)) & 15u;
            break;
        }
        bit += static_cast<std::size_t>(n) * bits;
        write_row(psm, dbp, dbw, x, (dsay + g_transfer.y) & 0x7FFu, n, values);
        if ((g_transfer.x += n) >= rrw) {
            g_transfer.x = 0;
            if (++g_transfer.y >= rrh) g_transfer.active = false;
        }
    }
}

// PS2_GS=hw: the pages a transfer is about to read (dir 1, 2) or write (dir 0, 2).
void hw_transfer(std::uint64_t dir) {
    if (!hw::on()) return;
    const std::uint64_t buf = g_state.bitbltbuf, pos = g_state.trxpos, reg = g_state.trxreg;
    const std::uint32_t w = static_cast<std::uint32_t>(reg) & 0xFFFu, h = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    std::uint32_t first, end;
    if (dir == 1 || dir == 2) {
        hw::range(static_cast<std::uint32_t>(buf) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 16) & 0x3Fu, static_cast<std::uint32_t>(buf >> 24) & 0x3Fu,
                  static_cast<std::uint32_t>(pos) & 0x7FFu, static_cast<std::uint32_t>(pos >> 16) & 0x7FFu, w, h, first, end);
        hw::before_read(first, end, hw::kReadTransfer);
    }
    if (dir == 0 || dir == 2) {
        hw::before_write(static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu,
                         static_cast<std::uint32_t>(pos >> 32) & 0x7FFu, static_cast<std::uint32_t>(pos >> 48) & 0x7FFu, w, h);
    }
}

// PS2_UPLOAD_SAME_SKIP=1 (default off): an image upload (TRXDIR 0) whose bytes equal what GS memory already holds at its destination
// (compared in the swizzled layout through read_row, so per PSM) is dropped: no VRAM write and no hw::before_write (the texture / render-target
// invalidation and the flush it costs). The before_write is deferred from TRXDIR to the first piece that differs, and the pieces before it were
// identical, so memory ends up as with the old path. Only when no live render target overlaps the destination (RAM is then the master; hw::upload_ram_current).
// PS2_UPLOAD_SAME_CHECK=1: every 8th eligible transfer is written the old way and its probe verdict compared with whether memory really changed
// (log: [gsdbg] UPLOAD_SAME MISMATCH). Formats: PSMCT32, CT16, CT16S, T8, T4; the others take the old path.
struct UpSame {
    int mode = -1;  // bit0 skip, bit1 check
    bool active = false, deferred = false, check = false, same = true;
    std::uint32_t first = 0, end = 0;
    std::vector<std::uint8_t> snap;
    std::uint64_t eligible = 0, skipped = 0, skipped_bytes = 0, partial = 0, partial_bytes = 0, declined_target = 0, declined_psm = 0, unfinished = 0, written = 0, written_bytes = 0;
    std::uint64_t checks = 0, check_bad = 0, check_missed = 0, check_same = 0;
    std::uint64_t shown[10] = {};
    std::uint64_t xfer_bytes = 0;
} g_up;

bool up_psm_ok(std::uint32_t psm) { return psm == PSMCT32 || psm == PSMCT16 || psm == PSMCT16S || psm == PSMT8 || psm == PSMT4; }

void up_read_mode() {
    if (g_up.mode >= 0) return;
    g_up.mode = 0;
    const char *e = std::getenv("PS2_UPLOAD_SAME_SKIP");
    if (e && e[0] == '1') g_up.mode |= 1;
    e = std::getenv("PS2_UPLOAD_SAME_CHECK");
    if (e && e[0] == '1') g_up.mode |= 2;
    if (g_up.mode) std::fprintf(stderr, "[gs] PS2_UPLOAD_SAME_SKIP %s, PS2_UPLOAD_SAME_CHECK %s (hw only: identical uploads skip the VRAM write and the invalidation)\n", g_up.mode & 1 ? "on" : "off", g_up.mode & 2 ? "on" : "off");
}

// TRXDIR 0 with the registers set. True: the hw::before_write is deferred (the caller must not call hw_transfer).
bool up_begin() {
    up_read_mode();
    g_up.active = g_up.deferred = g_up.check = false;
    g_up.same = true;
    g_up.xfer_bytes = 0;
    if (!g_up.mode || !hw::on() || !cpu_raster() || gpu_on()) return false;
    const std::uint64_t buf = g_state.bitbltbuf, pos = g_state.trxpos, reg = g_state.trxreg;
    const std::uint32_t psm = static_cast<std::uint32_t>(buf >> 56) & 0x3Fu;
    const std::uint32_t w = static_cast<std::uint32_t>(reg) & 0xFFFu, h = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    if (!w || !h) return false;
    if (!up_psm_ok(psm)) {
        ++g_up.declined_psm;
        return false;
    }
    ++g_up.eligible;
    hw::range(static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, psm, static_cast<std::uint32_t>(pos >> 32) & 0x7FFu,
              static_cast<std::uint32_t>(pos >> 48) & 0x7FFu, w, h, g_up.first, g_up.end);
    if (g_up.end > kMemorySize) g_up.end = kMemorySize;
    if (g_up.first >= g_up.end) return false;
    if ((g_up.mode & 2) && g_up.eligible % 8 == 0) {
        g_up.check = g_up.active = true;
        g_up.snap.assign(g_memory + g_up.first, g_memory + g_up.end);
        return false;
    }
    if (!(g_up.mode & 1)) return false;
    if (!hw::upload_ram_current(g_up.first, g_up.end)) {
        ++g_up.declined_target;
        return false;
    }
    g_up.active = g_up.deferred = true;
    return true;
}

// Compares the piece with GS memory from the transfer position. All equal: true (and with `commit` the position is moved past it).
bool up_compare(std::uint32_t psm, const std::uint8_t *data, std::size_t bytes, std::uint32_t dbp, std::uint32_t dbw, std::uint32_t dsax, std::uint32_t dsay,
                std::uint32_t rrw, std::uint32_t rrh, bool commit) {
    const std::uint32_t bits = bits_per_pixel(psm);
    const std::uint32_t mask = bits == 32 ? 0xFFFFFFFFu : (1u << bits) - 1u;
    std::uint32_t tx = g_transfer.x, ty = g_transfer.y;
    bool active = true;
    std::uint32_t values[256], cur[256];
    for (std::size_t bit = 0; bit + bits <= bytes * 8 && active;) {
        const std::uint32_t x = (dsax + tx) & 0x7FFu, y = (dsay + ty) & 0x7FFu;
        const std::size_t left = (bytes * 8 - bit) / bits;
        const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>({left, rrw - tx, 2048 - x, 256}));
        const std::uint8_t *from = data + bit / 8;
        switch (bits) {
        case 32: std::memcpy(values, from, n * 4u); break;
        case 16:
            for (std::uint32_t i = 0; i < n; ++i) values[i] = static_cast<std::uint32_t>(from[2 * i] | (from[2 * i + 1] << 8));
            break;
        case 8:
            for (std::uint32_t i = 0; i < n; ++i) values[i] = from[i];
            break;
        default:
            for (std::uint32_t i = 0, b = static_cast<std::uint32_t>(bit); i < n; ++i, b += 4) values[i] = (data[b / 8] >> (b & 4)) & 15u;
            break;
        }
        read_row(psm, dbp, dbw, x, y, n, cur);
        for (std::uint32_t i = 0; i < n; ++i)
            if ((cur[i] & mask) != values[i]) return false;
        bit += static_cast<std::size_t>(n) * bits;
        if ((tx += n) >= rrw) {
            tx = 0;
            if (++ty >= rrh) active = false;
        }
    }
    if (commit) {
        g_transfer.x = tx, g_transfer.y = ty, g_transfer.active = active;
    }
    return true;
}

// feed_image's entry. True: the piece was identical and dropped.
bool up_piece(const std::uint8_t *data, std::size_t bytes) {
    if (!g_transfer.active || (g_state.trxdir & 3u) != 0) return false;
    const std::uint32_t psm = static_cast<std::uint32_t>(g_state.bitbltbuf >> 56) & 0x3Fu;
    const std::uint64_t buf = g_state.bitbltbuf, pos = g_state.trxpos, reg = g_state.trxreg;
    const std::uint32_t dbp = static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, dbw = static_cast<std::uint32_t>(buf >> 48) & 0x3Fu;
    const std::uint32_t dsax = static_cast<std::uint32_t>(pos >> 32) & 0x7FFu, dsay = static_cast<std::uint32_t>(pos >> 48) & 0x7FFu;
    const std::uint32_t rrw = static_cast<std::uint32_t>(reg) & 0xFFFu, rrh = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    if (!rrw || !up_psm_ok(psm)) return false;
    g_up.xfer_bytes += bytes;
    const bool same = g_up.same && up_compare(psm, data, bytes, dbp, dbw, dsax, dsay, rrw, rrh, g_up.deferred);
    if (!same) g_up.same = false;
    if (g_up.deferred) {
        if (same) {
            if (!g_transfer.active) {  // the whole transfer was identical
                ++g_up.skipped;
                g_up.skipped_bytes += g_up.xfer_bytes;
                g_up.active = g_up.deferred = false;
            }
            return true;
        }
        // first difference: the invalidation the transfer would have made at TRXDIR, then everything as before
        g_up.deferred = false;
        g_up.active = false;
        ++g_up.partial;
        g_up.partial_bytes += g_up.xfer_bytes - bytes;
        hw_transfer(0);
    }
    return false;
}

// Sampled check, after the old path wrote the whole transfer.
void up_check_done() {
    g_up.active = false;
    if (g_up.snap.size() != g_up.end - g_up.first) return;
    const bool changed = std::memcmp(g_up.snap.data(), g_memory + g_up.first, g_up.snap.size()) != 0;
    ++g_up.checks;
    if (!changed) ++g_up.check_same;
    if (!changed && !g_up.same) ++g_up.check_missed;
    if (changed && g_up.same) {
        ++g_up.check_bad;
        if (g_up.check_bad <= 8) std::fprintf(stderr, "[gsdbg] UPLOAD_SAME MISMATCH: probe said identical but GS memory changed (bytes %X-%X, %llu transfer bytes)\n", g_up.first, g_up.end, static_cast<unsigned long long>(g_up.xfer_bytes));
    }
}

void feed_image(const std::uint8_t *data, std::size_t bytes) {
    if (g_up.active && up_piece(data, bytes)) return;
    feed_image_raw(data, bytes);
    if (g_up.active && g_up.check && !g_transfer.active) up_check_done();
}

void up_report() {
    if (!g_up.mode) return;
    std::uint64_t cur[10] = {g_up.eligible, g_up.skipped, g_up.skipped_bytes, g_up.partial, g_up.partial_bytes, g_up.declined_target, g_up.declined_psm, g_up.checks, g_up.check_bad, g_up.check_missed};
    std::uint64_t d[10];
    for (int i = 0; i < 10; ++i) {
        d[i] = cur[i] - g_up.shown[i];
        g_up.shown[i] = cur[i];
    }
    std::fprintf(stderr,
                 "[gsdbg] UPLOAD_SAME since last: eligible transfers %llu, skipped whole %llu (%.2f MB, %llu invalidations avoided), differed after an identical start %llu (%.2f MB identical prefix), "
                 "declined: target overlap %llu, format %llu; self-check %llu transfers, MISMATCH %llu (false positive), probe missed identical %llu\n",
                 static_cast<unsigned long long>(d[0]), static_cast<unsigned long long>(d[1]), d[2] / 1e6, static_cast<unsigned long long>(d[1]), static_cast<unsigned long long>(d[3]), d[4] / 1e6,
                 static_cast<unsigned long long>(d[5]), static_cast<unsigned long long>(d[6]), static_cast<unsigned long long>(d[7]), static_cast<unsigned long long>(d[8]), static_cast<unsigned long long>(d[9]));
}

void local_copy() {
    const PartTimer timed(g_part_us[1], "local copies");
    const std::uint64_t buf = g_state.bitbltbuf, pos = g_state.trxpos, reg = g_state.trxreg;
    const std::uint32_t sbp = static_cast<std::uint32_t>(buf) & 0x3FFFu, sbw = static_cast<std::uint32_t>(buf >> 16) & 0x3Fu, spsm = static_cast<std::uint32_t>(buf >> 24) & 0x3Fu;
    const std::uint32_t dbp = static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, dbw = static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, dpsm = static_cast<std::uint32_t>(buf >> 56) & 0x3Fu;
    const std::uint32_t ssax = static_cast<std::uint32_t>(pos) & 0x7FFu, ssay = static_cast<std::uint32_t>(pos >> 16) & 0x7FFu;
    const std::uint32_t dsax = static_cast<std::uint32_t>(pos >> 32) & 0x7FFu, dsay = static_cast<std::uint32_t>(pos >> 48) & 0x7FFu;
    const std::uint32_t dir = static_cast<std::uint32_t>(pos >> 59) & 3u;
    const std::uint32_t rrw = static_cast<std::uint32_t>(reg) & 0xFFFu, rrh = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    std::vector<std::uint32_t> pixels(static_cast<std::size_t>(rrw) * rrh);
    for (std::uint32_t y = 0; y < rrh; ++y)
        for (std::uint32_t x = 0; x < rrw; ++x)
            pixels[y * rrw + x] = read_pixel(spsm, sbp, sbw, (ssax + x) & 0x7FFu, (ssay + y) & 0x7FFu);
    for (std::uint32_t y = 0; y < rrh; ++y) {
        const std::uint32_t sy = (dir & 2u) ? rrh - 1 - y : y;
        for (std::uint32_t x = 0; x < rrw; ++x) {
            const std::uint32_t sx = (dir & 1u) ? rrw - 1 - x : x;
            write_pixel(dpsm, dbp, dbw, (dsax + x) & 0x7FFu, (dsay + y) & 0x7FFu, pixels[sy * rrw + sx]);
        }
    }
}

void load_clut(std::uint64_t tex0) {
    const PartTimer timed(g_part_us[2], "CLUT loads");
    const std::uint32_t cld = static_cast<std::uint32_t>(tex0 >> 61) & 7u;
    static std::uint32_t cbp0 = ~0u, cbp1 = ~0u;
    const std::uint32_t cbp = static_cast<std::uint32_t>(tex0 >> 37) & 0x3FFFu;
    switch (cld) {
    case 0: return;
    case 1: break;
    case 2: cbp0 = cbp; break;
    case 3: cbp1 = cbp; break;
    case 4: if (cbp0 == cbp) return; cbp0 = cbp; break;
    case 5: if (cbp1 == cbp) return; cbp1 = cbp; break;
    default: return;
    }
    const std::uint32_t psm = static_cast<std::uint32_t>(tex0 >> 20) & 0x3Fu;
    const std::uint32_t cpsm = static_cast<std::uint32_t>(tex0 >> 51) & 0xFu;
    const std::uint32_t csm = static_cast<std::uint32_t>(tex0 >> 55) & 1u;
    const std::uint32_t csa = static_cast<std::uint32_t>(tex0 >> 56) & 0x1Fu;
#ifdef PS2_GPU
    if (gpu_on()) gpu::load_clut(tex0, g_state.texclut);
#endif
    if (!cpu_raster()) return;
    const bool eight = psm == PSMT8 || psm == PSMT8H;
    const std::uint32_t entries = eight ? 256u : 16u;
    const std::uint32_t texclut = static_cast<std::uint32_t>(g_state.texclut);
    if (hw::on()) {
        // GT4 races load most CLUTs right after drawing them on the GPU: those stay there,
        // and the CPU does not wait for the GPU to finish (docs/PORT_NOTES.md, test 25).
        ++g_clut_n[0];
        const std::uint64_t t_gpu = platform::clock_us();
        const bool kept = eight && !csm && cpsm == PSMCT32 && (hw::filter_skips_clut(cbp) || hw::clut_on_gpu(cbp));
        g_clut_us[2] += platform::clock_us() - t_gpu;  // the filter / keep-on-GPU decision, including the batch flush it may force
        if (kept) {
            ++g_clut_n[1];
            return;
        }
        const std::uint64_t t_before = platform::clock_us();
        hw::before_clut_load(eight && !csm);
        std::uint32_t first, end;
        const std::uint32_t cformat = cpsm == 0 ? PSMCT32 : cpsm;
        if (csm) hw::range(cbp, texclut & 0x3Fu, cformat, ((texclut >> 6) & 0x3Fu) * 16, (texclut >> 12) & 0x3FFu, entries, 1, first, end);
        else {
            // Exactly the CLUT's blocks (16x16 32-bit: blocks 0-3; 16-bit: 0-1; 4-bit: block
            // 0), not whole pages: a CLUT just before a target's page is not that page.
            const std::uint32_t blocks = !eight ? 1u : (cformat == PSMCT32 || cformat == PSMCT24) ? 4u : 2u;
            first = std::min(cbp * 256u, kMemorySize);
            end = std::min((cbp + blocks) * 256u, kMemorySize);
        }
        hw::before_read(first, end, hw::kReadClut);
        g_clut_us[0] += platform::clock_us() - t_before;
        ++g_clut_n[2];
    }
    ++g_clut_stamp;  // g_state.clut changes below (Track A step 3: hw clut_hash memo)
    if (eight && !csm && (cpsm == PSMCT32 || cpsm == PSMCT24)) {
        // The common case (most of a race's CLUT loads): 256 32-bit entries in CSM1 order, at
        // fixed byte offsets from cbp (addresses add up: page_address is bp * 256 + ...).
        static const std::array<std::uint32_t, 256> kAt = [] {
            std::array<std::uint32_t, 256> at{};
            for (std::uint32_t i = 0; i < 256; ++i) {
                const std::uint32_t j = (i & ~0x18u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1);
                at[i] = g_off32[j >> 4][j & 15u];
            }
            return at;
        }();
        const std::uint32_t base = cbp * 256u, mask = cpsm == PSMCT24 ? 0xFFFFFFu : ~0u;
        // Track A step 6 (PS2_CLUT_SAME=1, default off): a load that brings the very same 256 colours the CLUT already holds leaves
        // g_clut_stamp alone, so everything keyed on the stamp (the CLUT hash memo, the Setup cache) stays valid. The state after
        // is identical either way; only the stamp differs.
        static const bool same_on = [] {
            const char *e = std::getenv("PS2_CLUT_SAME");
            const bool b = e && *e && *e != '0';
            std::fprintf(stderr, "[gs] PS2_CLUT_SAME %s (a CLUT load with unchanged colours keeps the CLUT stamp)\n", b ? "on" : "off");
            return b;
        }();
        if (same_on) {
            std::uint64_t &loads = g_clut_same_loads, &same = g_clut_same_same;
            std::uint32_t fresh[256];
            for (std::uint32_t i = 0; i < 256; ++i) fresh[i] = get<std::uint32_t>(base + kAt[i]) & mask;
            ++loads;
            // PS2_CLUT_SAME_CHECK=1 (default off, only with PS2_CLUT_SAME=1): every 64th load, the 256 colours are also read the slow way
            // (read_pixel, CSM1 order) and compared with the fast table read; a difference is logged as [gsdbg] CLUT_SAME MISMATCH.
            static const bool check_on = [] {
                const char *e = std::getenv("PS2_CLUT_SAME_CHECK");
                return e && *e && *e != '0';
            }();
            if (check_on && !(loads & 63u)) {
                static std::uint64_t checked = 0, bad = 0;
                ++checked;
                bool ok = true;
                for (std::uint32_t i = 0; i < 256 && ok; ++i) {
                    const std::uint32_t j = (i & ~0x18u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1);
                    ok = (read_pixel(cpsm == 0 ? PSMCT32 : cpsm, cbp, 1, j & 15u, j >> 4) & mask) == fresh[i];
                }
                if (!ok) {
                    ++bad;
                    std::fprintf(stderr, "[gsdbg] CLUT_SAME MISMATCH cbp %u cpsm %u (fast read differs from read_pixel), %llu of %llu checks\n", cbp, cpsm,
                                 static_cast<unsigned long long>(bad), static_cast<unsigned long long>(checked));
                }
                if (!(checked & 255u))
                    std::fprintf(stderr, "[gsdbg] CLUT_SAME check: %llu loads checked, %llu mismatches\n", static_cast<unsigned long long>(checked), static_cast<unsigned long long>(bad));
            }
            if (std::memcmp(fresh, g_state.clut, sizeof fresh) == 0) {
                --g_clut_stamp;  // undo the bump above: nothing read the stamp since
                ++same;
            } else {
                std::memcpy(g_state.clut, fresh, sizeof fresh);
            }
            if (!(loads & 0x3FFFu))
                std::fprintf(stderr, "[gs] PS2_CLUT_SAME: %llu CPU CLUT loads, %llu with unchanged colours (%.1f%%)\n", static_cast<unsigned long long>(loads), static_cast<unsigned long long>(same),
                             100.0 * static_cast<double>(same) / static_cast<double>(loads));
            capture::clut(tex0);
            return;
        }
        for (std::uint32_t i = 0; i < 256; ++i) g_state.clut[i] = get<std::uint32_t>(base + kAt[i]) & mask;
        capture::clut(tex0);
        return;
    }
    for (std::uint32_t i = 0; i < entries; ++i) {
        std::uint32_t x, y;
        if (csm) {
            const std::uint32_t cbw = texclut & 0x3Fu, cou = (texclut >> 6) & 0x3Fu, cov = (texclut >> 12) & 0x3FFu;
            x = cou * 16 + i;
            y = cov;
            const std::uint32_t c = read_pixel(cpsm == 0 ? PSMCT32 : cpsm, cbp, cbw, x, y);
            const std::uint32_t slot = (csa * 16 + i) & 511u;
            g_state.clut[slot] = c;
            continue;
        }
        if (eight) {
            const std::uint32_t j = (i & ~0x18u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1);
            x = j & 15u;
            y = j >> 4;
        } else {
            x = i & 7u;
            y = i >> 3;
        }
        const std::uint32_t c = read_pixel(cpsm == 0 ? PSMCT32 : cpsm, cbp, 1, x, y);
        const std::uint32_t slot = eight ? i : ((csa & 15u) * 16u + i) & 255u;
        g_state.clut[slot] = c;
    }
    capture::clut(tex0);
}

}

std::uint8_t *memory() { return g_memory; }

void swizzle_tables(std::vector<std::uint32_t> &out) {
    out.clear();
    for (auto &row : g_off32) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_offz32) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_off16) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_off16s) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_offz16) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_offz16s) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_off8) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_off4) out.insert(out.end(), std::begin(row), std::end(row));
}

std::uint32_t address32(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y) {
    return wrap(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]);
}

// The byte of GS memory holding pixel x, y of a buffer in format psm (for 4-bit formats,
// the byte holding its nibble).
std::uint32_t pixel_address(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y) {
    switch (psm) {
    case PSMZ32: case PSMZ24: return wrap(page_address(bp, bw, x, y, 64, 32) + g_offz32[y & 31][x & 63]);
    case PSMCT16: return wrap(page_address(bp, bw, x, y, 64, 64) + g_off16[y & 63][x & 63]);
    case PSMCT16S: return wrap(page_address(bp, bw, x, y, 64, 64) + g_off16s[y & 63][x & 63]);
    case PSMZ16: return wrap(page_address(bp, bw, x, y, 64, 64) + g_offz16[y & 63][x & 63]);
    case PSMZ16S: return wrap(page_address(bp, bw, x, y, 64, 64) + g_offz16s[y & 63][x & 63]);
    case PSMT8: return wrap(page_address(bp, bw, x, y, 128, 64) + g_off8[y & 63][x & 127]);
    case PSMT4: return wrap(page_address(bp, bw, x, y, 128, 128) + g_off4[y & 127][x & 127] / 2);
    default: return wrap(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]);  // 32-bit, and 8H/4HL/4HH in them
    }
}

std::uint32_t address8(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y) {
    return wrap(page_address(bp, bw, x, y, 128, 64) + g_off8[y & 63][x & 127]);
}

// The nibble (byte address * 2, plus 1 for the high nibble) of a PSMT4 texel.
std::uint32_t address4(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y) {
    const std::uint32_t n = g_off4[y & 127][x & 127];
    return wrap(page_address(bp, bw, x, y, 128, 128) + n / 2) * 2 + (n & 1u);
}

std::uint32_t read_pixel(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y) {
    switch (psm) {
    case PSMCT32: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]);
    case PSMCT24: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]) & 0xFFFFFFu;
    case PSMZ32: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_offz32[y & 31][x & 63]);
    case PSMZ24: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_offz32[y & 31][x & 63]) & 0xFFFFFFu;
    case PSMCT16: return get<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_off16[y & 63][x & 63]);
    case PSMCT16S: return get<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_off16s[y & 63][x & 63]);
    case PSMZ16: return get<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_offz16[y & 63][x & 63]);
    case PSMZ16S: return get<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_offz16s[y & 63][x & 63]);
    case PSMT8: return get<std::uint8_t>(page_address(bp, bw, x, y, 128, 64) + g_off8[y & 63][x & 127]);
    case PSMT4: {
        const std::uint32_t n = g_off4[y & 127][x & 127];
        const std::uint8_t b = get<std::uint8_t>(page_address(bp, bw, x, y, 128, 128) + n / 2);
        return (n & 1u) ? b >> 4 : b & 15u;
    }
    case PSMT8H: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]) >> 24;
    case PSMT4HL: return (get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]) >> 24) & 15u;
    case PSMT4HH: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]) >> 28;
    default: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]);
    }
}

void write_pixel(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t value) {
    switch (psm) {
    case PSMCT32: put<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63], value); break;
    case PSMZ32: put<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_offz32[y & 31][x & 63], value); break;
    case PSMCT24: {
        const std::uint32_t a = page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63];
        put<std::uint32_t>(a, (get<std::uint32_t>(a) & 0xFF000000u) | (value & 0xFFFFFFu));
        break;
    }
    case PSMZ24: {
        const std::uint32_t a = page_address(bp, bw, x, y, 64, 32) + g_offz32[y & 31][x & 63];
        put<std::uint32_t>(a, (get<std::uint32_t>(a) & 0xFF000000u) | (value & 0xFFFFFFu));
        break;
    }
    case PSMCT16: put<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_off16[y & 63][x & 63], static_cast<std::uint16_t>(value)); break;
    case PSMCT16S: put<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_off16s[y & 63][x & 63], static_cast<std::uint16_t>(value)); break;
    case PSMZ16: put<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_offz16[y & 63][x & 63], static_cast<std::uint16_t>(value)); break;
    case PSMZ16S: put<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_offz16s[y & 63][x & 63], static_cast<std::uint16_t>(value)); break;
    case PSMT8: put<std::uint8_t>(page_address(bp, bw, x, y, 128, 64) + g_off8[y & 63][x & 127], static_cast<std::uint8_t>(value)); break;
    case PSMT4: {
        const std::uint32_t n = g_off4[y & 127][x & 127];
        const std::uint32_t a = page_address(bp, bw, x, y, 128, 128) + n / 2;
        std::uint8_t b = get<std::uint8_t>(a);
        b = (n & 1u) ? static_cast<std::uint8_t>((b & 0x0Fu) | ((value & 15u) << 4)) : static_cast<std::uint8_t>((b & 0xF0u) | (value & 15u));
        put<std::uint8_t>(a, b);
        break;
    }
    case PSMT8H: {
        const std::uint32_t a = page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63];
        put<std::uint32_t>(a, (get<std::uint32_t>(a) & 0x00FFFFFFu) | (value << 24));
        break;
    }
    case PSMT4HL: {
        const std::uint32_t a = page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63];
        put<std::uint32_t>(a, (get<std::uint32_t>(a) & 0xF0FFFFFFu) | ((value & 15u) << 24));
        break;
    }
    case PSMT4HH: {
        const std::uint32_t a = page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63];
        put<std::uint32_t>(a, (get<std::uint32_t>(a) & 0x0FFFFFFFu) | ((value & 15u) << 28));
        break;
    }
    default: put<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63], value); break;
    }
}

namespace {

// Calls f(page, offset) for pixels x..x+n-1 of row y of a buffer whose pages are PW x PH
// pixels: the page address once per page instead of once per pixel.
template <std::uint32_t PW, std::uint32_t PH, typename F>
void for_run(const std::uint32_t (&off)[PH][PW], std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, F f) {
    const std::uint32_t *line = off[y & (PH - 1)];
    for (const std::uint32_t end = x + n; x < end;) {
        const std::uint32_t page = page_address(bp, bw, x, y, PW, PH);
        for (const std::uint32_t stop = std::min(end, (x | (PW - 1)) + 1); x < stop; ++x) f(page, line[x & (PW - 1)]);
    }
}

} // namespace

// for_run over the 16-bit offset tables, for the formats read_row meets most. f(page, o): page points at the page's 8192 bytes in GS memory (no wrap
// check per pixel; a page that wraps past the end of GS memory is copied through a wrapped temp first), o is the table offset: the same bytes get<>() reads.
template <std::uint32_t PW, std::uint32_t PH, typename F>
inline void for_run16(const std::uint16_t (&off)[PH][PW], std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, F f) {
    const std::uint16_t *line = off[y & (PH - 1)];
    for (const std::uint32_t end = x + n; x < end;) {
        const std::uint32_t base = page_address(bp, bw, x, y, PW, PH) & (kMemorySize - 1);
        const std::uint32_t stop = std::min(end, (x | (PW - 1)) + 1);
        const std::uint8_t *pg = g_memory + base;
        std::uint8_t tmp[8192];
        if (base + 8192u > kMemorySize) {
            for (std::uint32_t i = 0; i < 8192; ++i) tmp[i] = g_memory[(base + i) & (kMemorySize - 1)];
            pg = tmp;
        }
        for (; x < stop; ++x) f(pg, static_cast<std::uint32_t>(line[x & (PW - 1)]));
    }
}

void read_row(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, std::uint32_t *out) {
    switch (psm) {
    case PSMCT32: for_run16(g_o32_16, bp, bw, x, y, n, [&](const std::uint8_t *pg, std::uint32_t o) { std::uint32_t v; std::memcpy(&v, pg + o, 4); *out++ = v; }); break;
    case PSMCT24: for_run16(g_o32_16, bp, bw, x, y, n, [&](const std::uint8_t *pg, std::uint32_t o) { std::uint32_t v; std::memcpy(&v, pg + o, 4); *out++ = v & 0xFFFFFFu; }); break;
    case PSMZ32: for_run(g_offz32, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { *out++ = get<std::uint32_t>(p + o); }); break;
    case PSMZ24: for_run(g_offz32, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { *out++ = get<std::uint32_t>(p + o) & 0xFFFFFFu; }); break;
    case PSMCT16: for_run16(g_o16_16, bp, bw, x, y, n, [&](const std::uint8_t *pg, std::uint32_t o) { std::uint16_t v; std::memcpy(&v, pg + o, 2); *out++ = v; }); break;
    case PSMCT16S: for_run(g_off16s, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { *out++ = get<std::uint16_t>(p + o); }); break;
    case PSMZ16: for_run(g_offz16, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { *out++ = get<std::uint16_t>(p + o); }); break;
    case PSMZ16S: for_run(g_offz16s, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { *out++ = get<std::uint16_t>(p + o); }); break;
    case PSMT8: for_run16(g_o8_16, bp, bw, x, y, n, [&](const std::uint8_t *pg, std::uint32_t o) { *out++ = pg[o]; }); break;
    case PSMT4:
        for_run16(g_o4_16, bp, bw, x, y, n, [&](const std::uint8_t *pg, std::uint32_t o) {
            *out++ = (pg[o >> 1] >> ((o & 1u) << 2)) & 15u;
        });
        break;
    case PSMT8H: for_run(g_off32, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { *out++ = get<std::uint32_t>(p + o) >> 24; }); break;
    case PSMT4HL: for_run(g_off32, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { *out++ = (get<std::uint32_t>(p + o) >> 24) & 15u; }); break;
    case PSMT4HH: for_run(g_off32, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { *out++ = get<std::uint32_t>(p + o) >> 28; }); break;
    default: for_run(g_off32, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { *out++ = get<std::uint32_t>(p + o); }); break;
    }
}

void write_row(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, const std::uint32_t *in) {
    const auto keep = [&](const std::uint32_t (&off)[32][64], std::uint32_t mask, unsigned shift) {
        for_run(off, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { put<std::uint32_t>(p + o, (get<std::uint32_t>(p + o) & ~mask) | ((*in++ << shift) & mask)); });
    };
    switch (psm) {
    case PSMCT32: for_run(g_off32, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { put<std::uint32_t>(p + o, *in++); }); break;
    case PSMZ32: for_run(g_offz32, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { put<std::uint32_t>(p + o, *in++); }); break;
    case PSMCT24: keep(g_off32, 0xFFFFFFu, 0); break;
    case PSMZ24: keep(g_offz32, 0xFFFFFFu, 0); break;
    case PSMCT16: for_run(g_off16, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { put<std::uint16_t>(p + o, static_cast<std::uint16_t>(*in++)); }); break;
    case PSMCT16S: for_run(g_off16s, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { put<std::uint16_t>(p + o, static_cast<std::uint16_t>(*in++)); }); break;
    case PSMZ16: for_run(g_offz16, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { put<std::uint16_t>(p + o, static_cast<std::uint16_t>(*in++)); }); break;
    case PSMZ16S: for_run(g_offz16s, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { put<std::uint16_t>(p + o, static_cast<std::uint16_t>(*in++)); }); break;
    case PSMT8: for_run(g_off8, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { put<std::uint8_t>(p + o, static_cast<std::uint8_t>(*in++)); }); break;
    case PSMT4:
        for_run(g_off4, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) {
            const std::uint32_t a = p + o / 2;
            const std::uint8_t b = get<std::uint8_t>(a), v = static_cast<std::uint8_t>(*in++ & 15u);
            put<std::uint8_t>(a, (o & 1u) ? static_cast<std::uint8_t>((b & 0x0Fu) | (v << 4)) : static_cast<std::uint8_t>((b & 0xF0u) | v));
        });
        break;
    case PSMT8H: keep(g_off32, 0xFF000000u, 24); break;
    case PSMT4HL: keep(g_off32, 0x0F000000u, 24); break;
    case PSMT4HH: keep(g_off32, 0xF0000000u, 28); break;
    default: for_run(g_off32, bp, bw, x, y, n, [&](std::uint32_t p, std::uint32_t o) { put<std::uint32_t>(p + o, *in++); }); break;
    }
}

namespace {
void write_row8_raw(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, const std::uint8_t *in) {
    static std::uint16_t off[64][128];
    static bool ready = false;
    if (!ready) {
        for (int j = 0; j < 64; ++j)
            for (int i = 0; i < 128; ++i) off[j][i] = static_cast<std::uint16_t>(g_off8[j][i]);
        ready = true;
    }
    const std::uint16_t *line = off[y & 63];
    for (const std::uint32_t end = x + n; x < end;) {
        std::uint8_t *page = g_memory + wrap(page_address(bp, bw, x, y, 128, 64));
        const std::uint32_t stop = std::min(end, (x | 127u) + 1);
        for (; x < stop; ++x) page[line[x & 127]] = *in++;
    }
}

void write_row32_raw(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, const std::uint8_t *in) {
    const std::uint32_t *line = g_off32[y & 31];
    for (const std::uint32_t end = x + n; x < end;) {
        std::uint8_t *page = g_memory + wrap(page_address(bp, bw, x, y, 64, 32));
        const std::uint32_t stop = std::min(end, (x | 63u) + 1);
        for (; x < stop; ++x, in += 4) std::memcpy(page + line[x & 63], in, 4);
    }
}

// ---- fast image writers (destination base page aligned, so g_memory + wrap(page) + offset never leaves the 4 MB) ----
inline std::uint8_t *page_ptr(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t pw, std::uint32_t ph) {
    return g_memory + wrap(page_address(bp, bw, x, y, pw, ph));
}

void write_row16_raw(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, const std::uint8_t *in) {
    const std::uint32_t *line = g_off16[y & 63];
    for (const std::uint32_t end = x + n; x < end;) {
        std::uint8_t *page = page_ptr(bp, bw, x, y, 64, 64);
        const std::uint32_t stop = std::min(end, (x | 63u) + 1);
        for (; x < stop; ++x, in += 2) std::memcpy(page + line[x & 63], in, 2);
    }
}

// PSMT8H / PSMT4HL / PSMT4HH only change the top byte of the 32-bit pixel (the little-endian byte 3).
void write_row_hi_raw(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, const std::uint8_t *in, bool nib) {
    const std::uint32_t *line = g_off32[y & 31];
    for (const std::uint32_t end = x + n; x < end;) {
        std::uint8_t *page = page_ptr(bp, bw, x, y, 64, 32);
        const std::uint32_t stop = std::min(end, (x | 63u) + 1);
        if (psm == PSMT8H) {
            for (; x < stop; ++x) page[line[x & 63] + 3] = *in++;
        } else {
            for (; x < stop; ++x) {
                const std::uint8_t v = nib ? static_cast<std::uint8_t>(*in++ >> 4) : static_cast<std::uint8_t>(*in & 15u);
                nib = !nib;
                std::uint8_t &b = page[line[x & 63] + 3];
                b = psm == PSMT4HL ? static_cast<std::uint8_t>((b & 0xF0u) | v) : static_cast<std::uint8_t>((b & 0x0Fu) | (v << 4));
            }
        }
    }
}

void write_row4_raw(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, const std::uint8_t *in, bool nib) {
    const std::uint32_t *line = g_off4[y & 127];
    for (const std::uint32_t end = x + n; x < end;) {
        std::uint8_t *page = page_ptr(bp, bw, x, y, 128, 128);
        const std::uint32_t stop = std::min(end, (x | 127u) + 1);
        for (; x < stop; ++x) {
            const std::uint8_t v = nib ? static_cast<std::uint8_t>(*in++ >> 4) : static_cast<std::uint8_t>(*in & 15u);
            nib = !nib;
            const std::uint32_t o = line[x & 127];
            std::uint8_t &b = page[o >> 1];
            b = (o & 1u) ? static_cast<std::uint8_t>((b & 0x0Fu) | (v << 4)) : static_cast<std::uint8_t>((b & 0xF0u) | v);
        }
    }
}

void write_row24_raw(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, const std::uint8_t *in) {
    const std::uint32_t *line = g_off32[y & 31];
    for (const std::uint32_t end = x + n; x < end;) {
        std::uint8_t *page = page_ptr(bp, bw, x, y, 64, 32);
        const std::uint32_t stop = std::min(end, (x | 63u) + 1);
        for (; x < stop; ++x, in += 3) std::memcpy(page + line[x & 63], in, 3);  // the alpha byte stays
    }
}

// PSMT8 16x16 block: destination byte -> source (row * 16 + column), the same layout as g_off8 inside a block.
struct T8Map {
    std::uint8_t src[256];
};
constexpr T8Map make_t8_map() {
    constexpr int words[2][2][8] = {{{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}}, {{8, 9, 12, 13, 0, 1, 4, 5}, {10, 11, 14, 15, 2, 3, 6, 7}}};
    T8Map m{};
    for (int wy = 0; wy < 16; ++wy)
        for (int wx = 0; wx < 16; ++wx) {
            const int column = wy / 4, r = wy % 4;
            const int table = ((r & 2) >> 1) ^ (column & 1);
            const int byte = ((wx & 8) >> 2) + ((r & 2) >> 1);
            m.src[column * 64 + words[table][r & 1][wx & 7] * 4 + byte] = static_cast<std::uint8_t>(wy * 16 + wx);
        }
    return m;
}
constexpr T8Map kT8Map = make_t8_map();

template <std::size_t... J>
inline void t8_block_impl(std::uint8_t *dst, const std::uint8_t *const *r, std::index_sequence<J...>) {
#define PS2_T8_BYTE(k) (static_cast<std::uint32_t>(r[kT8Map.src[(k)] >> 4][kT8Map.src[(k)] & 15u]))
    ((void)[&] {
        const std::uint32_t v = PS2_T8_BYTE(4 * J) | (PS2_T8_BYTE(4 * J + 1) << 8) | (PS2_T8_BYTE(4 * J + 2) << 16) | (PS2_T8_BYTE(4 * J + 3) << 24);
        std::memcpy(dst + 4 * J, &v, 4);
    }(), ...);
#undef PS2_T8_BYTE
}

inline void t8_block(std::uint8_t *dst, const std::uint8_t *src, std::size_t stride) {
    const std::uint8_t *r[16];
    for (std::size_t k = 0; k < 16; ++k) r[k] = src + k * stride;
    t8_block_impl(dst, r, std::make_index_sequence<64>{});
}

void write_band8(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t width, const std::uint8_t *src) {
    std::uint8_t *page = nullptr;
    for (std::uint32_t i = 0; i < width; i += 16, x += 16) {
        if (!page || !(x & 127u)) page = page_ptr(bp, bw, x, y, 128, 64);
        t8_block(page + (g_off8[y & 63][x & 127] & ~255u), src + i, width);
    }
}

// PSMCT32 8x8 block: row wy, pixel pair p (8 bytes) goes to column (wy/2) * 64 + (wy & 1) * 8 + p * 16.
inline void c32_block(std::uint8_t *dst, const std::uint8_t *src, std::size_t stride) {
    for (std::uint32_t wy = 0; wy < 8; ++wy, src += stride) {
        std::uint8_t *d = dst + (wy >> 1) * 64 + (wy & 1) * 8;
        std::memcpy(d, src, 8);
        std::memcpy(d + 16, src + 8, 8);
        std::memcpy(d + 32, src + 16, 8);
        std::memcpy(d + 48, src + 24, 8);
    }
}

void write_band32(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t width, const std::uint8_t *src) {
    std::uint8_t *page = nullptr;
    for (std::uint32_t i = 0; i < width; i += 8, x += 8) {
        if (!page || !(x & 63u)) page = page_ptr(bp, bw, x, y, 64, 32);
        c32_block(page + (g_off32[y & 31][x & 63] & ~255u), src + static_cast<std::size_t>(i) * 4, static_cast<std::size_t>(width) * 4);
    }
}

void image_report() {
    std::string paths, classes;
    for (int i = 0; i < kPaths; ++i) {
        const std::uint64_t d = g_img_path_bytes[i] - g_img_path_shown[i];
        g_img_path_shown[i] = g_img_path_bytes[i];
        if (!d) continue;
        char part[64];
        std::snprintf(part, sizeof part, "%s%s %.2f MB", paths.empty() ? "" : ", ", kPathName[i], static_cast<double>(d) / 1e6);
        paths += part;
    }
    for (int i = 0; i < 7; ++i) {
        const std::uint64_t d = g_img_class_us[i] - g_img_class_shown[i];
        g_img_class_shown[i] = g_img_class_us[i];
        if (!d) continue;
        char part[48];
        std::snprintf(part, sizeof part, "%s%s %.0f ms", classes.empty() ? "" : ", ", kClassName[i], static_cast<double>(d) / 1e3);
        classes += part;
    }
    if (!paths.empty()) std::fprintf(stderr, "[gs] image paths (PS2_FAST_IMAGE %s) since last: %s; time by format: %s\n", fast_image() ? "on" : "off", paths.c_str(), classes.c_str());
}
} // namespace

void init() {
    static bool built = false;
    if (built) return;
    build_tables();
    built = true;
    hw::init();
#ifdef PS2_GPU
    const char *backend = std::getenv("PS2_GS");
    const gpu::Mode wanted = !backend || std::strcmp(backend, "gpu") == 0 ? gpu::Mode::primary : std::strcmp(backend, "both") == 0 ? gpu::Mode::mirror : gpu::Mode::off;
    if (wanted != gpu::Mode::off && !gpu::init(wanted)) std::fprintf(stderr, "[gs] WebGPU unavailable, using the software renderer\n");
#endif
}

void render_reset() {
#ifdef PS2_GPU
    g_seen_ranges.clear();
    g_transfer_stale = false;
#endif
    init();
    std::memset(&g_state, 0, sizeof g_state);
    std::memset(g_memory, 0, sizeof g_memory);
    ++g_setup_generation;
    g_transfer = Transfer{};
    g_primitives = 0;
    raster::reset();
    hw::reset();
}

// A reset through CSR clears the drawing environment, not just the vertex queue,
// as PCSX2 does: Downhill Domination's movie player leaves SCANMSK set for it.
void soft_reset() {
    std::uint32_t clut[512];
    std::memcpy(clut, g_state.clut, sizeof clut);
    std::memset(&g_state, 0, sizeof g_state);
    std::memcpy(g_state.clut, clut, sizeof clut);
    ++g_setup_generation;
}

void reset() {
    g_shadow = DownloadKey{};
    {
        std::lock_guard lock(g_cache_mutex);
        g_download_cache.clear();
    }
    g_csr = 0x551B4000ull;
    g_imr = 0x7F00ull;
    g_finish_pending = 0;
    if (queue::active()) queue::post(queue::kReset, 0, 0, nullptr, 0);
    else render_reset();
}

namespace capture {

struct Batch {
    bool open = false;
    std::uint64_t prim = 0, frame = 0, zbuf = 0, tex0 = 0, tex1 = 0, clamp = 0, alpha = 0, test = 0;
    int ctx = 0;
    std::uint64_t first = 0, count = 0;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0, u0 = 0, v0 = 0, u1 = 0, v1 = 0;
};

std::FILE *g_log = nullptr;
std::string g_dir;
std::uint64_t g_from = 0, g_frames = 1, g_draws = 0, g_images = 0;
bool g_every = false, g_done = false;
Batch g_batch;
std::uint64_t g_target = ~0ull;
int g_target_rows = 0;

bool active() {
    static bool parsed = false;
    if (!parsed) {
        parsed = true;
        const char *spec = std::getenv("PS2_CAPTURE");
        if (!spec) {
            g_done = true;
            return false;
        }
        const std::string text = spec;
        const auto first = text.find(','), second = text.find(',', first + 1);
        if (first == std::string::npos) {
            g_done = true;
            return false;
        }
        g_from = std::strtoull(text.c_str(), nullptr, 10);
        g_dir = text.substr(first + 1, second == std::string::npos ? std::string::npos : second - first - 1);
        if (second != std::string::npos) g_frames = std::max<std::uint64_t>(1, std::strtoull(text.c_str() + second + 1, nullptr, 10));
        g_every = std::getenv("PS2_CAPTURE_EVERY") != nullptr;
    }
    if (g_done) return false;
    const std::uint64_t frame = frame_count();
    if (frame < g_from || frame >= g_from + g_frames) return false;
    if (!g_log) {
        g_log = std::fopen((g_dir + "/draws.tsv").c_str(), "w");
        if (!g_log) {
            g_done = true;
            return false;
        }
        std::fprintf(g_log, "draw\tprims\tfirst\tctx\tprim\tframe\tzbuf\ttex0\ttex1\tclamp\talpha\ttest\tbox\ttexels\n");
        if (std::getenv("PS2_CAPTURE_VERTS")) {  // GS memory as the captured frames start
            hw::before_read(0, kMemorySize);
            if (std::FILE *m = std::fopen((g_dir + "/gsmem_start.bin").c_str(), "wb")) {
                std::fwrite(g_memory, 1, kMemorySize, m);
                std::fclose(m);
            }
        }
    }
    return true;
}

void dump_target(std::uint64_t frame, int rows, const char *why) {
    const std::uint32_t fbp = static_cast<std::uint32_t>(frame) & 0x1FFu, fbw = static_cast<std::uint32_t>(frame >> 16) & 0x3Fu, psm = static_cast<std::uint32_t>(frame >> 24) & 0x3Fu;
    if (!fbw || rows <= 0) return;
    hw::before_read(0, kMemorySize);
#ifdef PS2_GPU
    if (gpu_on() && !cpu_raster()) gpu::download(g_memory);
#endif
    const std::uint32_t w = std::min<std::uint32_t>(fbw * 64u, 2048u), h = static_cast<std::uint32_t>(std::min(rows, 2048));
    char name[96];
    std::snprintf(name, sizeof name, "%06llu_fbp%03X_psm%02X.ppm", static_cast<unsigned long long>(g_images++), fbp, psm);
    if (std::FILE *f = std::fopen((g_dir + "/" + name).c_str(), "wb")) {
        std::fprintf(f, "P6\n%u %u\n255\n", w, h);
        std::vector<std::uint8_t> row(w * 3);
        for (std::uint32_t y = 0; y < h; ++y) {
            for (std::uint32_t x = 0; x < w; ++x) {
                const std::uint32_t c = read_pixel(psm, fbp * 32u, fbw, x, y);
                row[x * 3] = static_cast<std::uint8_t>(c);
                row[x * 3 + 1] = static_cast<std::uint8_t>(c >> 8);
                row[x * 3 + 2] = static_cast<std::uint8_t>(c >> 16);
            }
            std::fwrite(row.data(), 1, row.size(), f);
        }
        std::fclose(f);
    }
    std::fprintf(g_log, "image\t%s\t%s\n", name, why);
}

std::uint64_t target_of(std::uint64_t frame) { return frame & 0x3F3F01FFull; }

void flush() {
    Batch &b = g_batch;
    if (!b.open) return;
    b.open = false;
    std::fprintf(g_log, "%llu\t%llu\t%llu\t%d\t%03llX\t%016llX\t%016llX\t%016llX\t%016llX\t%016llX\t%016llX\t%016llX\t%.1f,%.1f-%.1f,%.1f\t%.1f,%.1f-%.1f,%.1f\n",
                 static_cast<unsigned long long>(g_draws++), static_cast<unsigned long long>(b.count), static_cast<unsigned long long>(b.first), b.ctx,
                 static_cast<unsigned long long>(b.prim & 0x7FFu), static_cast<unsigned long long>(b.frame), static_cast<unsigned long long>(b.zbuf),
                 static_cast<unsigned long long>(b.tex0), static_cast<unsigned long long>(b.tex1), static_cast<unsigned long long>(b.clamp),
                 static_cast<unsigned long long>(b.alpha), static_cast<unsigned long long>(b.test), b.x0, b.y0, b.x1, b.y1, b.u0, b.v0, b.u1, b.v1);
    if (g_every) dump_target(b.frame, g_target_rows, "after draw");
}

// PS2_CAPTURE_VERTS=1: every vertex (after its draw's row is open) and every CLUT load.
bool verts() {
    static const bool v = std::getenv("PS2_CAPTURE_VERTS") != nullptr;
    return v;
}

void switch_target(std::uint64_t frame) {
    if (target_of(frame) == g_target) return;
    flush();
    if (g_target != ~0ull) dump_target(g_target, g_target_rows, "before another target");
    g_target = target_of(frame);
    g_target_rows = 0;
}

void prim(const State &s, int needed) {
    if (!active()) return;
    const std::uint64_t prim = (s.prmodecont & 1u) ? s.prim : ((s.prim & 7u) | (s.prmode & ~7ull));
    const int c = static_cast<int>(prim >> 9) & 1;
    const Context &x = s.ctx[c];
    Batch &b = g_batch;
    switch_target(x.frame);
    if (!b.open || b.prim != (prim & 0x7FFu) || b.ctx != c || b.frame != x.frame || b.zbuf != x.zbuf || b.tex0 != x.tex0 || b.tex1 != x.tex1 ||
        b.clamp != x.clamp || b.alpha != x.alpha || b.test != x.test) {
        flush();
        b = Batch{};
        b.open = true;
        b.prim = prim & 0x7FFu;
        b.ctx = c;
        b.frame = x.frame;
        b.zbuf = x.zbuf;
        b.tex0 = x.tex0;
        b.tex1 = x.tex1;
        b.clamp = x.clamp;
        b.alpha = x.alpha;
        b.test = x.test;
        b.first = g_primitives;
        b.x0 = b.y0 = b.u0 = b.v0 = 1e30f;
        b.x1 = b.y1 = b.u1 = b.v1 = -1e30f;
    }
    ++b.count;
    const float ox = static_cast<float>(x.xyoffset & 0xFFFFu) / 16.0f, oy = static_cast<float>((x.xyoffset >> 32) & 0xFFFFu) / 16.0f;
    const float tw = static_cast<float>(1u << ((x.tex0 >> 26) & 15u)), th = static_cast<float>(1u << ((x.tex0 >> 30) & 15u));
    for (int i = 0; i < needed; ++i) {
        const Vertex &v = s.queue[i];
        const float px = static_cast<float>(v.x) / 16.0f - ox, py = static_cast<float>(v.y) / 16.0f - oy;
        b.x0 = std::min(b.x0, px);
        b.y0 = std::min(b.y0, py);
        b.x1 = std::max(b.x1, px);
        b.y1 = std::max(b.y1, py);
        float u = static_cast<float>(v.u) / 16.0f, w = static_cast<float>(v.v) / 16.0f;
        if (!(prim & 0x100u)) {
            const float q = v.q == 0.0f ? 1.0f : v.q;
            u = v.s / q * tw;
            w = v.t / q * th;
        }
        if (verts()) std::fprintf(g_log, "v\t%.2f\t%.2f\t%.3f\t%.3f\t%02X%02X%02X%02X\n", px, py, u, w, v.r, v.g, v.b, v.a);
        b.u0 = std::min(b.u0, u);
        b.v0 = std::min(b.v0, w);
        b.u1 = std::max(b.u1, u);
        b.v1 = std::max(b.v1, w);
        g_target_rows = std::max(g_target_rows, static_cast<int>(py) + 1);
    }
}

void clut(std::uint64_t tex0) {
    if (!verts() || !active()) return;
    flush();
    std::fprintf(g_log, "clut\t%016llX", static_cast<unsigned long long>(tex0));
    for (int i = 0; i < 256; ++i) std::fprintf(g_log, "%s%08X", i ? " " : "\t", g_state.clut[i]);
    std::fprintf(g_log, "\n");
}

void transfer(const State &s, std::uint64_t dir) {
    if (!active()) return;
    flush();
    std::fprintf(g_log, "transfer\tdir %llu\tbitbltbuf %016llX\ttrxpos %016llX\ttrxreg %016llX\n", static_cast<unsigned long long>(dir & 3u),
                 static_cast<unsigned long long>(s.bitbltbuf), static_cast<unsigned long long>(s.trxpos), static_cast<unsigned long long>(s.trxreg));
    if ((dir & 3u) == 2u && g_target != ~0ull) {
        dump_target(g_target, g_target_rows, "before a local copy");
        g_target = ~0ull;
    }
}

void vblank() {
    if (g_done) return;
    const bool was = g_log != nullptr;
    if (active()) {
        flush();
        std::fprintf(g_log, "vblank\t%llu\n", static_cast<unsigned long long>(frame_count()));
    } else if (was) {
        flush();
        if (g_target != ~0ull) dump_target(g_target, g_target_rows, "end of capture");
        if (std::getenv("PS2_CAPTURE_VERTS"))
            if (std::FILE *m = std::fopen((g_dir + "/gsmem_end.bin").c_str(), "wb")) {
                std::fwrite(g_memory, 1, kMemorySize, m);
                std::fclose(m);
            }
        std::fclose(g_log);
        g_log = nullptr;
        g_done = true;
        std::fprintf(stderr, "[gs] captured %llu draws and %llu images in %s\n", static_cast<unsigned long long>(g_draws), static_cast<unsigned long long>(g_images), g_dir.c_str());
    }
}

}

void kick(bool draw) {
    State &s = g_state;
    const std::uint32_t prim = static_cast<std::uint32_t>(s.prim) & 7u;
    const int needed = prim == 0 ? 1 : (prim == 1 || prim == 2 || prim == 6) ? 2 : prim == 7 ? 1 : 3;
    if (s.count < needed) return;
    if (draw) {
        if (hw::on()) {
            if (frameskip()) {
                const std::uint64_t p = (s.prmodecont & 1u) ? s.prim : ((s.prim & 7u) | (s.prmode & ~7ull));
                g_fb_stale[s.ctx[(p >> 9) & 1u].frame & 0x1FFu] = g_skip_frame;
            }
            if (draws() && !g_skip_frame) {
                if (hw::draw_on_cpu(s, s.queue, needed)) {
                    const RenderDoing doing("CPU raster draws");
                    raster::draw(s, s.queue, needed);
                }
                else {
                    const RenderDoing doing("primitives into batches (hw::draw)");  // for the sampler: separates this from the GIF decode around it
                    hw::draw(s, s.queue, needed);
                }
            }
        } else if (cpu_raster() && draws()) {
            raster::draw(s, s.queue, needed);
        }
#ifdef PS2_GPU
        if (gpu_on()) gpu::draw(s, s.queue, needed);
#endif
        capture::prim(s, needed);
        ++g_primitives;
    }
    switch (prim) {
    case 2:
        s.queue[0] = s.queue[1];
        s.count = 1;
        break;
    case 4:
        s.queue[0] = s.queue[1];
        s.queue[1] = s.queue[2];
        s.count = 2;
        break;
    case 5:
        s.queue[1] = s.queue[2];
        s.count = 2;
        break;
    default:
        s.count = 0;
        break;
    }
}

void vertex(std::uint32_t x, std::uint32_t y, std::uint32_t z, std::uint8_t f, bool draw) {
    State &s = g_state;
    if (s.count >= 3) s.count = 2;
    Vertex &v = s.queue[s.count++];
    v.x = x;
    v.y = y;
    v.z = z;
    v.f = f;
    v.r = static_cast<std::uint8_t>(s.rgbaq);
    v.g = static_cast<std::uint8_t>(s.rgbaq >> 8);
    v.b = static_cast<std::uint8_t>(s.rgbaq >> 16);
    v.a = static_cast<std::uint8_t>(s.rgbaq >> 24);
    std::uint32_t qbits = static_cast<std::uint32_t>(s.rgbaq >> 32), sbits = static_cast<std::uint32_t>(s.st), tbits = static_cast<std::uint32_t>(s.st >> 32);
    std::memcpy(&v.q, &qbits, 4);
    std::memcpy(&v.s, &sbits, 4);
    std::memcpy(&v.t, &tbits, 4);
    v.u = static_cast<std::uint32_t>(s.uv) & 0x3FFFu;
    v.v = static_cast<std::uint32_t>(s.uv >> 16) & 0x3FFFu;
    kick(draw);
}

// Track A step 2: native code (the hand-written VU1 programs) hands over strips it built itself. Off unless
// PS2_NATIVE_BATCH=1 (default off: unproven); returns false when the caller must send the chunk down the GIF path.
bool native_batch_on() {
    static const bool on = [] {
        const char *e = std::getenv("PS2_NATIVE_BATCH");
        const bool b = (e && *e && *e != '0') || render::native();
        std::fprintf(stderr, "[gs] PS2_NATIVE_BATCH %s (VU1 chunks as triangle strips without GIF decode; needs PS2_GS=hw)\n", b ? "on" : "off");
        return b;
    }();
    return on;
}

int native_why = 0;  // render thread: why the last native draw was refused (1 off, 2 busy, 3 CPU draw, 4 draw_strips) for PS2_RENDER_DEBUG

bool native_strips(const Vertex *v, const int *lens, int n) {
    if (!native_batch_on() || !hw::on()) return native_why = 1, false;
    if (g_state.count != 0) return native_why = 2, false;  // a half-built primitive in the queue: GIF path
    State &s = g_state;
    if (frameskip()) {
        const std::uint64_t p = (s.prmodecont & 1u) ? s.prim : ((s.prim & 7u) | (s.prmode & ~7ull));
        g_fb_stale[s.ctx[(p >> 9) & 1u].frame & 0x1FFu] = g_skip_frame;
    }
    if (!draws() || g_skip_frame) return true;  // the GIF path would draw nothing either
    const Vertex first[3] = {v[0], v[1], v[2]};
    if (hw::draw_on_cpu(s, first, 3)) return native_why = 3, false;
    const RenderDoing doing("native strips (hw::draw_strips)");
    if (!hw::draw_strips(s, v, lens, n)) return native_why = 4, false;
    for (int k = 0; k < n; ++k) g_primitives += static_cast<std::uint64_t>(lens[k] - 2);
    return true;
}

// The part of native_packet that comes after the decode, shared with render::apply_batch (PS2_RENDERER=native, where the
// decode happened on the VU thread, so f/u/v are patched here from the GS registers: `patch`).
bool native_draw(Vertex *verts, std::uint32_t nloop, std::uint64_t prim, bool pre, bool patch, bool keep_fog) {
    State &s = g_state;
    const std::uint32_t type = static_cast<std::uint32_t>(prim) & 7u;
    static int lens[234];
    if (patch) {
        const std::uint8_t fog = static_cast<std::uint8_t>(s.fog >> 56);
        const std::uint32_t u = static_cast<std::uint32_t>(s.uv) & 0x3FFFu, w = static_cast<std::uint32_t>(s.uv >> 16) & 0x3FFFu;
        for (std::uint32_t i = 0; i < nloop; ++i) {
            if (!keep_fog) verts[i].f = fog;  // XYZF2 chunks carry their own fog value
            verts[i].u = u, verts[i].v = w;
        }
    }
    int n = 1;
    lens[0] = static_cast<int>(nloop);
    if (type == 3) {
        n = static_cast<int>(nloop / 3);
        for (int k = 0; k < n; ++k) lens[k] = 3;
    }
    static std::uint64_t tried = 0, taken = 0;
    if (pre) write(0x00, prim);  // idempotent: the GIF path would do the same on a fallback
    ++tried;
    const bool ok = native_strips(verts, lens, n);
    if (ok) {
        ++taken;
        const Vertex &last = verts[nloop - 1];
        const std::uint32_t pair[2] = {static_cast<std::uint32_t>(last.r) | (static_cast<std::uint32_t>(last.g) << 8) | (static_cast<std::uint32_t>(last.b) << 16) | (static_cast<std::uint32_t>(last.a) << 24), 0};
        std::uint32_t qbits;
        std::memcpy(&qbits, &last.q, 4);
        const std::uint32_t both[2] = {pair[0], qbits};
        std::memcpy(&s.rgbaq, both, 8);
        std::uint32_t stp[2];
        std::memcpy(&stp[0], &last.s, 4);
        std::memcpy(&stp[1], &last.t, 4);
        std::memcpy(&s.st, stp, 8);
        s.q = last.q;
        if (type == 4) {
            s.queue[0] = verts[nloop - 2];
            s.queue[1] = verts[nloop - 1];
            s.count = 2;
        } else {
            s.count = 0;
        }
    }
    if (!(tried & 0xFFFFu)) std::fprintf(stderr, "[gs] PS2_NATIVE_BATCH: %llu chunks tried, %llu drawn natively, %llu sent down the GIF path\n", static_cast<unsigned long long>(tried),
                                         static_cast<unsigned long long>(taken), static_cast<unsigned long long>(tried - taken));
    return ok;
}

bool native_vertices(Vertex *verts, std::uint32_t nloop, std::uint64_t prim, bool xyzf) {
    if (!native_batch_on() || nloop < 3 || nloop > 700) return false;
    const std::uint32_t type = static_cast<std::uint32_t>(prim) & 7u;
    if ((type != 3 && type != 4) || (type == 3 && nloop % 3 != 0)) return false;
    return native_draw(verts, nloop, prim, true, true, xyzf);
}

// PS2_NATIVE_BATCH, the caller: a whole VU1 chunk packet (one tag, PACKED, 3 registers ST/RGBAQ/XYZ2, triangles or one strip,
// no ADC vertex) is turned into Vertex strips here, without the per-qword GIF walk, and drawn through native_strips. The 27A8
// hand-written program (and every other VU1 program that kicks this shape) takes this path unchanged. Anything else, or a vertex
// outside the guard band, or a CPU-raster draw: false, and gif::render walks the packet as before.
bool native_packet(const std::uint8_t *data, std::uint32_t qwc) {
    if (!native_batch_on() || qwc < 10 || qwc > 1u + 3u * 700u) return false;
    std::uint64_t d0, d1;
    std::memcpy(&d0, data, 8);
    std::memcpy(&d1, data + 8, 8);
    const std::uint32_t nloop = static_cast<std::uint32_t>(d0 & 0x7FFFu);
    if (((d0 >> 58) & 3u) != 0 || ((d0 >> 60) & 0xFu) != 3 || ((d1 & 0xFFFull) != 0x512ull && (d1 & 0xFFFull) != 0x412ull) || qwc != 1u + 3u * nloop || nloop < 3) return false;
    State &s = g_state;
    const bool pre = (d0 >> 46) & 1u;
    const std::uint64_t prim = pre ? ((d0 >> 47) & 0x7FFu) : s.prim;
    const std::uint32_t type = static_cast<std::uint32_t>(prim) & 7u;
    if ((type != 3 && type != 4) || (type == 3 && nloop % 3 != 0)) return false;
    const bool xyzf = (d1 & 0xFFFull) == 0x412ull;  // ST, RGBAQ, XYZF2: what the GT4 VU1 programs really kick (NATIVE_RENDERER_DESIGN.md 0xF1)
    static Vertex verts[700];
    const std::uint32_t fog = static_cast<std::uint32_t>(s.fog >> 56);
    std::uint32_t uvw[2];
    std::memcpy(uvw, &s.uv, 8);
    const std::uint8_t *at = data + 16;
    for (std::uint32_t i = 0; i < nloop; ++i, at += 48) {
        std::uint32_t st[4], c[4], xyz[4];
        std::memcpy(st, at, 16);
        std::memcpy(c, at + 16, 16);
        std::memcpy(xyz, at + 32, 16);
        if ((xyz[3] >> 15) & 1u) return false;  // ADC: a strip restart or skipped kick
        Vertex &v = verts[i];
        v.x = xyz[0] & 0xFFFFu;
        v.y = xyz[1] & 0xFFFFu;
        v.z = xyzf ? (xyz[2] >> 4) & 0xFFFFFFu : xyz[2];
        v.f = xyzf ? static_cast<std::uint8_t>((xyz[3] >> 4) & 0xFFu) : static_cast<std::uint8_t>(fog);
        v.r = static_cast<std::uint8_t>(c[0]);
        v.g = static_cast<std::uint8_t>(c[1]);
        v.b = static_cast<std::uint8_t>(c[2]);
        v.a = static_cast<std::uint8_t>(c[3]);
        std::memcpy(&v.s, &st[0], 4);
        std::memcpy(&v.t, &st[1], 4);
        std::memcpy(&v.q, &st[2], 4);
        v.u = uvw[0] & 0x3FFFu;
        v.v = (uvw[0] >> 16) & 0x3FFFu;
    }
    return native_draw(verts, nloop, prim, pre, false, xyzf);
}

void write(std::uint32_t reg, std::uint64_t value) {
    State &s = g_state;
    ++g_writes[reg & 127u];
    constexpr std::uint64_t kVertexRegs = (1ull << 0x01) | (1ull << 0x02) | (1ull << 0x03) | (1ull << 0x04) | (1ull << 0x05) | (1ull << 0x0A) | (1ull << 0x0C) | (1ull << 0x0D);
    if (reg >= 64 || !((kVertexRegs >> reg) & 1u)) ++g_setup_generation;
    static const char *seq = std::getenv("PS2_TRACE_GSSEQ");
    if (seq) {
        static std::uint64_t n = 0, start = std::strtoull(seq, nullptr, 10);
        if (++n >= start && n < start + 100000) std::fprintf(stderr, "[gs] w %02X %016llX\n", reg, static_cast<unsigned long long>(value));
    }
    switch (reg) {
    case 0x00:
        s.prim = value;
        s.count = 0;
        break;
    case 0x01: s.rgbaq = value; break;
    case 0x02: s.st = value; break;
    case 0x03: s.uv = value; break;
    case 0x04: vertex(static_cast<std::uint32_t>(value) & 0xFFFFu, static_cast<std::uint32_t>(value >> 16) & 0xFFFFu,
                      static_cast<std::uint32_t>(value >> 32) & 0xFFFFFFu, static_cast<std::uint8_t>(value >> 56), true); break;
    case 0x05: vertex(static_cast<std::uint32_t>(value) & 0xFFFFu, static_cast<std::uint32_t>(value >> 16) & 0xFFFFu,
                      static_cast<std::uint32_t>(value >> 32), static_cast<std::uint8_t>(s.fog >> 56), true); break;
    case 0x06: case 0x07:
        s.ctx[reg - 6].tex0 = value;
        load_clut(value);
        break;
    case 0x08: case 0x09: s.ctx[reg - 8].clamp = value; break;
    case 0x0A: s.fog = value; break;
    case 0x0C: vertex(static_cast<std::uint32_t>(value) & 0xFFFFu, static_cast<std::uint32_t>(value >> 16) & 0xFFFFu,
                      static_cast<std::uint32_t>(value >> 32) & 0xFFFFFFu, static_cast<std::uint8_t>(value >> 56), false); break;
    case 0x0D: vertex(static_cast<std::uint32_t>(value) & 0xFFFFu, static_cast<std::uint32_t>(value >> 16) & 0xFFFFu,
                      static_cast<std::uint32_t>(value >> 32), static_cast<std::uint8_t>(s.fog >> 56), false); break;
    case 0x14: case 0x15: s.ctx[reg - 0x14].tex1 = value; break;
    case 0x16: case 0x17: {
        Context &c = s.ctx[reg - 0x16];
        const std::uint64_t mask = 0xFFFFFFE0'03F00000ull;
        c.tex0 = (c.tex0 & ~mask) | (value & mask);
        load_clut(c.tex0);
        break;
    }
    case 0x18: case 0x19: s.ctx[reg - 0x18].xyoffset = value; break;
    case 0x1A: s.prmodecont = value; break;
    case 0x1B: s.prmode = value; break;
    case 0x1C: s.texclut = value; break;
    case 0x22: s.scanmsk = value; break;
    case 0x34: case 0x35: s.ctx[reg - 0x34].miptbp1 = value; break;
    case 0x36: case 0x37: s.ctx[reg - 0x36].miptbp2 = value; break;
    case 0x3B: s.texa = value; break;
    case 0x3D: s.fogcol = value; break;
    case 0x3F:
#ifdef PS2_GPU
        if (gpu_on()) gpu::texflush();
#endif
        break;
    case 0x40: case 0x41: s.ctx[reg - 0x40].scissor = value; break;
    case 0x42: case 0x43: s.ctx[reg - 0x42].alpha = value; break;
    case 0x44: s.dimx = value; break;
    case 0x45: s.dthe = value; break;
    case 0x46: s.colclamp = value; break;
    case 0x47: case 0x48: s.ctx[reg - 0x47].test = value; break;
    case 0x49: s.pabe = value; break;
    case 0x4A: case 0x4B: s.ctx[reg - 0x4A].fba = value; break;
    case 0x4C: case 0x4D: s.ctx[reg - 0x4C].frame = value; break;
    case 0x4E: case 0x4F: s.ctx[reg - 0x4E].zbuf = value; break;
    case 0x50: s.bitbltbuf = value; break;
    case 0x51: s.trxpos = value; break;
    case 0x52: s.trxreg = value; break;
    case 0x53:
        if (trace_display()) {
            std::fprintf(stderr, "[gs] trx dir %llu buf 0x%016llX pos 0x%016llX reg 0x%016llX\n", static_cast<unsigned long long>(value & 3u),
                         static_cast<unsigned long long>(s.bitbltbuf), static_cast<unsigned long long>(s.trxpos), static_cast<unsigned long long>(s.trxreg));
        }
        capture::transfer(s, value);
        if ((value & 3u) != 0) g_up.active = g_up.deferred = false;
        if (!((value & 3u) == 0 && up_begin())) hw_transfer(value & 3u);
        s.trxdir = value;
        g_transfer = Transfer{};
        g_carried = 0;
#ifdef PS2_GPU
        if (gpu_on()) {
            if ((value & 3u) == 0) gpu::image_begin(s);
            else if ((value & 3u) == 2) gpu::local_copy(s);
            else if ((value & 3u) == 1 && !cpu_raster()) download_source(s);
        }
#endif
        if ((value & 3u) == 0) g_transfer.active = true;
        else if ((value & 3u) == 2) { if (cpu_raster()) local_copy(); }
        else if ((value & 3u) == 1) g_transfer.active = true;
        break;
    case 0x54:
        feed_image(reinterpret_cast<const std::uint8_t *>(&value), 8);
        break;
    case 0x60: case 0x61: case 0x62:
        if (!queue::active()) signal(reg, value);
        break;
    default:
        break;
    }
}

void signal(std::uint32_t reg, std::uint64_t value) {
    const std::uint32_t mask = static_cast<std::uint32_t>(value >> 32), id = static_cast<std::uint32_t>(value);
    switch (reg) {
    case 0x60:
        g_siglblid = (g_siglblid & ~static_cast<std::uint64_t>(mask)) | (id & mask);
        raise(1);
        break;
    case 0x61:
        // The GS here finishes a whole chain at once, where the real one
        // spaces its FINISH events out over the drawing. A game that counts
        // them would lose those landing before its handler cleared the last,
        // so they wait and are raised one by one as CSR.FINISH is cleared.
        if (g_csr & 2u) ++g_finish_pending;
        else raise(2);
        break;
    case 0x62: {
        const std::uint64_t label = (g_siglblid >> 32 & ~static_cast<std::uint64_t>(mask)) | (id & mask);
        g_siglblid = (g_siglblid & 0xFFFFFFFFull) | (label << 32);
        break;
    }
    default: break;
    }
}

void write_packed(std::uint32_t reg, const Reg128 &q) {
    State &s = g_state;
    static const char *const seq = std::getenv("PS2_TRACE_GSSEQ");
    if (seq) [[unlikely]] {
        static std::uint64_t n = 0, start = std::strtoull(seq, nullptr, 10);
        if (++n >= start && n < start + 100000) std::fprintf(stderr, "[gs] w %02X %016llX\n", reg, static_cast<unsigned long long>(q.d[0]));
    }
    switch (reg) {
    case 0x0: write(0x00, q.d[0] & 0x7FFu); break;
    case 0x1: {
        std::uint32_t qbits;
        std::memcpy(&qbits, &s.q, 4);
        s.rgbaq = (q.w[0] & 0xFFu) | ((q.w[1] & 0xFFu) << 8) | ((q.w[2] & 0xFFu) << 16) | ((q.w[3] & 0xFFu) << 24) |
                  (static_cast<std::uint64_t>(qbits) << 32);
        break;
    }
    case 0x2:
        s.st = q.d[0];
        std::memcpy(&s.q, &q.w[2], 4);
        break;
    case 0x3: s.uv = (q.w[0] & 0x3FFFu) | ((q.w[1] & 0x3FFFu) << 16); break;
    case 0x4: {
        const std::uint64_t v = (q.w[0] & 0xFFFFu) | (static_cast<std::uint64_t>(q.w[1] & 0xFFFFu) << 16) |
                                (static_cast<std::uint64_t>((q.w[2] >> 4) & 0xFFFFFFu) << 32) |
                                (static_cast<std::uint64_t>((q.w[3] >> 4) & 0xFFu) << 56);
        write(((q.d[1] >> 47) & 1u) ? 0x0C : 0x04, v);
        break;
    }
    case 0x5: {
        const std::uint64_t v = (q.w[0] & 0xFFFFu) | (static_cast<std::uint64_t>(q.w[1] & 0xFFFFu) << 16) | (static_cast<std::uint64_t>(q.w[2]) << 32);
        write(((q.d[1] >> 47) & 1u) ? 0x0D : 0x05, v);
        break;
    }
    case 0xA: s.fog = static_cast<std::uint64_t>((q.w[3] >> 4) & 0xFFu) << 56; break;
    case 0xC: write(0x0C, (q.w[0] & 0xFFFFu) | (static_cast<std::uint64_t>(q.w[1] & 0xFFFFu) << 16) |
                              (static_cast<std::uint64_t>((q.w[2] >> 4) & 0xFFFFFFu) << 32) |
                              (static_cast<std::uint64_t>((q.w[3] >> 4) & 0xFFu) << 56)); break;
    case 0xD: write(0x0D, (q.w[0] & 0xFFFFu) | (static_cast<std::uint64_t>(q.w[1] & 0xFFFFu) << 16) | (static_cast<std::uint64_t>(q.w[2]) << 32)); break;
    case 0xE: write(static_cast<std::uint32_t>(q.d[1] & 0xFFu), q.d[0]); break;
    case 0xF: break;
    default: write(reg, q.d[0]); break;
    }
}

// ---------------------------------------------------------------------------------------------
// PS2_FAST_GIF (default on; PS2_FAST_GIF=0 or PS2_TRACE_GSSEQ switches it off): PACKED qwords of a
// GIF tag go to write_packed_run, which decodes the hot registers (RGBAQ, ST, UV, XYZF2, XYZ2)
// with 32-bit operations straight into State / Vertex, then kicks through kick_fast. Every
// effect on State, on g_writes and on what hw::draw sees is the one of write_packed -> write ->
// vertex -> kick (those stay as they are, and are the reference for native/tools/gifpath).
int g_fast_gif = -1;  // -1 not read yet; the test harness sets it

bool fast_gif() {
    if (g_fast_gif < 0) {
        const char *e = std::getenv("PS2_FAST_GIF");
        g_fast_gif = (e && std::strcmp(e, "0") == 0) || std::getenv("PS2_TRACE_GSSEQ") ? 0 : 1;
        std::fprintf(stderr, "[gs] PS2_FAST_GIF %s (PACKED run decode, Setup serial, cached race clock)\n", g_fast_gif ? "on" : "off");
    }
    return g_fast_gif != 0;
}

namespace {

static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "the fast GIF path reads State's 64-bit registers as two 32-bit words");
static_assert(offsetof(Vertex, g) == offsetof(Vertex, r) + 1 && offsetof(Vertex, b) == offsetof(Vertex, r) + 2 && offsetof(Vertex, a) == offsetof(Vertex, r) + 3, "RGBA are one word");

// How many vertices a primitive type needs (kick).
constexpr std::uint8_t kNeeded[8] = {1, 2, 2, 3, 3, 3, 2, 1};

inline void kick_fast(bool draw) {
    State &s = g_state;
    const std::uint32_t prim = static_cast<std::uint32_t>(s.prim) & 7u;
    const int needed = kNeeded[prim];
    if (s.count < needed) return;
    if (draw) {
        if (hw::on()) {
            if (frameskip()) {
                const std::uint64_t p = (s.prmodecont & 1u) ? s.prim : ((s.prim & 7u) | (s.prmode & ~7ull));
                g_fb_stale[s.ctx[(p >> 9) & 1u].frame & 0x1FFu] = g_skip_frame;
            }
            if (draws() && !g_skip_frame) {
                if (hw::draw_on_cpu(s, s.queue, needed)) {
                    const RenderDoing doing("CPU raster draws");
                    raster::draw(s, s.queue, needed);
                }
                else {
                    const RenderDoing doing("primitives into batches (hw::draw)");
                    hw::draw(s, s.queue, needed);
                }
            }
        } else if (cpu_raster() && draws()) {
            raster::draw(s, s.queue, needed);
        }
#ifdef PS2_GPU
        if (gpu_on()) gpu::draw(s, s.queue, needed);
#endif
        capture::prim(s, needed);
        ++g_primitives;
    }
    switch (prim) {
    case 2:
        s.queue[0] = s.queue[1];
        s.count = 1;
        break;
    case 4:
        s.queue[0] = s.queue[1];
        s.queue[1] = s.queue[2];
        s.count = 2;
        break;
    case 5:
        s.queue[1] = s.queue[2];
        s.count = 2;
        break;
    default:
        s.count = 0;
        break;
    }
}

// vertex() with the colour as one word and S, T, Q copied as the words they are.
inline void vertex_fast(std::uint32_t x, std::uint32_t y, std::uint32_t z, std::uint8_t f, bool draw) {
    State &s = g_state;
    if (s.count >= 3) s.count = 2;
    Vertex &v = s.queue[s.count++];
    v.x = x;
    v.y = y;
    v.z = z;
    v.f = f;
    std::uint32_t w[2];
    std::memcpy(w, &s.rgbaq, 8);  // colour, Q
    std::memcpy(&v.r, &w[0], 4);
    std::memcpy(&v.q, &w[1], 4);
    std::memcpy(w, &s.st, 8);
    std::memcpy(&v.s, &w[0], 4);
    std::memcpy(&v.t, &w[1], 4);
    std::memcpy(w, &s.uv, 8);
    v.u = w[0] & 0x3FFFu;
    v.v = (w[0] >> 16) & 0x3FFFu;
    kick_fast(draw);
}

}  // namespace

std::uint32_t write_packed_run(const std::uint8_t *data, std::uint32_t count, std::uint32_t regs_lo, std::uint32_t regs_hi, std::uint32_t nreg,
                               std::uint32_t nloop, std::uint32_t &reg_io, std::uint32_t &loop_io) {
    State &s = g_state;
    std::uint32_t reg = reg_io, loop = loop_io, n = 0;
    while (n < count) {
        std::uint32_t w[4];
        std::memcpy(w, data + static_cast<std::size_t>(n) * 16, 16);
        ++n;
        const std::uint32_t id = ((reg < 8 ? regs_lo : regs_hi) >> ((reg & 7u) * 4u)) & 0xFu;
        switch (id) {
        case 0x1: {
            const std::uint32_t pair[2] = {(w[0] & 0xFFu) | ((w[1] & 0xFFu) << 8) | ((w[2] & 0xFFu) << 16) | (w[3] << 24), [&] { std::uint32_t b; std::memcpy(&b, &s.q, 4); return b; }()};
            std::memcpy(&s.rgbaq, pair, 8);
            break;
        }
        case 0x2: {
            const std::uint32_t pair[2] = {w[0], w[1]};
            std::memcpy(&s.st, pair, 8);
            std::memcpy(&s.q, &w[2], 4);
            break;
        }
        case 0x3: {
            const std::uint32_t pair[2] = {(w[0] & 0x3FFFu) | ((w[1] & 0x3FFFu) << 16), 0};
            std::memcpy(&s.uv, pair, 8);
            break;
        }
        case 0x4: {
            const bool adc = (w[3] >> 15) & 1u;
            ++g_writes[adc ? 0x0C : 0x04];
            vertex_fast(w[0] & 0xFFFFu, w[1] & 0xFFFFu, (w[2] >> 4) & 0xFFFFFFu, static_cast<std::uint8_t>((w[3] >> 4) & 0xFFu), !adc);
            break;
        }
        case 0x5: {
            const bool adc = (w[3] >> 15) & 1u;
            ++g_writes[adc ? 0x0D : 0x05];
            vertex_fast(w[0] & 0xFFFFu, w[1] & 0xFFFFu, w[2], static_cast<std::uint8_t>(s.fog >> 56), !adc);
            break;
        }
        default: {
            Reg128 q;
            std::memcpy(&q, w, 16);
            write_packed(id, q);
            break;
        }
        }
        if (++reg >= nreg) {
            reg = 0;
            if (++loop >= nloop) break;
        }
    }
    reg_io = reg;
    loop_io = loop;
    return n;
}

void write_image(const std::uint8_t *data, std::uint32_t qwords) { feed_image(data, static_cast<std::size_t>(qwords) * 16); }

// PS2_IMG_MERGE=1 (default off): consecutive pieces of one GIF image tag that arrive as separate posts (DMA chain pieces, avg 1.3 KB)
// are collected on the render thread and fed to feed_image in one go. feed_image is an incremental state machine (g_transfer, g_carry), so
// one big feed gives the same VRAM as many small ones; the only change is WHEN the writes land, hence the stage is flushed before anything
// else runs (any GIF tag/register write, any non-GIF queue item, any other path's packet, the end of render_pending).
namespace {
std::vector<std::uint8_t> g_stage;
std::uint64_t g_stage_pieces = 0, g_stage_feeds = 0, g_stage_bytes = 0, g_stage_fed_pieces = 0;
std::uint32_t g_stage_n = 0;  // pieces in the stage now
constexpr std::size_t kStageMax = 256u << 10;
bool img_merge_on() {
    static const bool b = [] {
        const char *e = std::getenv("PS2_IMG_MERGE");
        const bool on = e && *e && *e != '0';
        std::fprintf(stderr, "[gs] PS2_IMG_MERGE %s (image pieces of one tag are fed together, stage <= %u KB)\n", on ? "on" : "off", static_cast<unsigned>(kStageMax >> 10));
        return on;
    }();
    return b;
}
}  // namespace

void flush_image_stage() {
    if (g_stage.empty()) return;
    ++g_stage_feeds;
    g_stage_fed_pieces += g_stage_n;
    g_stage_bytes += g_stage.size();
    if (!(g_stage_feeds & 0x3FFFu))
        std::fprintf(stderr, "[gsdbg] IMG_MERGE: %llu pieces staged into %llu feeds (%.1f per feed), %.1f MB\n", static_cast<unsigned long long>(g_stage_fed_pieces),
                     static_cast<unsigned long long>(g_stage_feeds), static_cast<double>(g_stage_fed_pieces) / static_cast<double>(g_stage_feeds), static_cast<double>(g_stage_bytes) / 1e6);
    feed_image(g_stage.data(), g_stage.size());
    g_stage.clear();
    g_stage_n = 0;
}

// For the render thread's GIF walker only (the stage is not thread safe).
void stage_image(const std::uint8_t *data, std::uint32_t qwords) {
    if (!img_merge_on() || queue::role() != queue::Role::Render) {
        write_image(data, qwords);
        return;
    }
    const std::size_t bytes = static_cast<std::size_t>(qwords) * 16;
    if (g_stage.size() + bytes > kStageMax) flush_image_stage();
    if (bytes >= kStageMax) {  // too big to stage: straight through
        feed_image(data, bytes);
        return;
    }
    g_stage.insert(g_stage.end(), data, data + bytes);
    ++g_stage_n;
    ++g_stage_pieces;
}

std::atomic<std::uint32_t> g_downloads{0};

void read_image(std::uint8_t *data, std::uint32_t qwords) {
    if (!queue::active()) {
        render_read_image(data, qwords);
        return;
    }
    DownloadKey key = g_shadow;
    key.qwords = qwords;
    g_shadow.offset += qwords * 16;
    const std::size_t bytes = static_cast<std::size_t>(qwords) * 16;
    {
        std::lock_guard lock(g_cache_mutex);
        const auto it = std::find_if(g_download_cache.begin(), g_download_cache.end(), [&](const CachedDownload &c) { return c.key == key; });
        if (it != g_download_cache.end() && it->data.size() == bytes) {
            std::memcpy(data, it->data.data(), bytes);
            it->used = ++g_cache_clock;
            queue::post(queue::kDownloadAsync, qwords, 0, &key, sizeof key);
            return;
        }
    }
    const std::uint32_t seen = g_downloads.load();
    const std::uintptr_t target = reinterpret_cast<std::uintptr_t>(data);
    queue::post(queue::kDownload, qwords, 0, &target, sizeof target);
    while (g_downloads.load() == seen) queue::wait(g_downloads, seen, "a GS download");
    remember(key, data, bytes);
}

void note_transfer(std::uint32_t reg, std::uint64_t value) {
    switch (reg) {
    case 0x50: g_shadow.buf = value; break;
    case 0x51: g_shadow.pos = value; break;
    case 0x52: g_shadow.reg = value; break;
    default: g_shadow.offset = 0; break;
    }
}

void render_read_image(std::uint8_t *data, std::uint32_t qwords) {
    const std::size_t bytes = static_cast<std::size_t>(qwords) * 16;
    std::memset(data, 0, bytes);
    if (!g_transfer.active || (g_state.trxdir & 3u) != 1) return;
    const std::uint64_t buf = g_state.bitbltbuf, pos = g_state.trxpos, reg = g_state.trxreg;
    const std::uint32_t sbp = static_cast<std::uint32_t>(buf) & 0x3FFFu, sbw = static_cast<std::uint32_t>(buf >> 16) & 0x3Fu;
    const std::uint32_t spsm = static_cast<std::uint32_t>(buf >> 24) & 0x3Fu;
    const std::uint32_t ssax = static_cast<std::uint32_t>(pos) & 0x7FFu, ssay = static_cast<std::uint32_t>(pos >> 16) & 0x7FFu;
    const std::uint32_t rrw = static_cast<std::uint32_t>(reg) & 0xFFFu, rrh = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    const std::uint32_t bits = bits_per_pixel(spsm);
    auto next = [&]() {
        const std::uint32_t v = read_pixel(spsm, sbp, sbw, (ssax + g_transfer.x) & 0x7FFu, (ssay + g_transfer.y) & 0x7FFu);
        if (++g_transfer.x >= rrw) {
            g_transfer.x = 0;
            if (++g_transfer.y >= rrh) g_transfer.active = false;
        }
        return v;
    };
    if (bits == 24) {
        for (std::size_t i = 0; i < bytes && (g_transfer.active || g_carried); ++i) {
            if (!g_carried) {
                const std::uint32_t v = next();
                g_carry[0] = static_cast<std::uint8_t>(v);
                g_carry[1] = static_cast<std::uint8_t>(v >> 8);
                g_carry[2] = static_cast<std::uint8_t>(v >> 16);
                g_carried = 3;
            }
            data[i] = g_carry[3 - g_carried--];
        }
        return;
    }
    for (std::size_t bit = 0; bit + bits <= bytes * 8 && g_transfer.active; bit += bits) {
        const std::uint32_t v = next();
        if (bits == 4) data[bit / 8] |= static_cast<std::uint8_t>((v & 15u) << (bit & 4));
        else std::memcpy(data + bit / 8, &v, bits / 8);
    }
}

std::uint64_t read_privileged(std::uint32_t address) {
    switch (address & 0x1FFFu) {
    case 0x1000: return g_csr | (g_odd_field ? 0x2000u : 0u);
    case 0x1010: return g_imr;
    case 0x1040: return g_busdir;
    case 0x1080: return g_siglblid;
    default: return 0;
    }
}

void dump_privileged(std::uint64_t *out) {
    const std::uint64_t v[19] = {g_pmode, g_smode1, g_smode2, g_srfsh, g_synch1, g_synch2, g_syncv, g_dispfb[0], g_display[0], g_dispfb[1], g_display[1],
                                 g_extbuf, g_extdata, g_extwrite, g_bgcolor, g_csr, g_imr, g_busdir, g_siglblid};
    std::memcpy(out, v, sizeof v);
}

void write_privileged(std::uint32_t address, std::uint64_t value) {
    if (framecap::on()) framecap::gs_priv(address, value);
    switch (address & 0x1FF0u) {
    case 0x0000:
        if (trace_display() && value != g_pmode) std::fprintf(stderr, "[gs] pmode 0x%llX\n", static_cast<unsigned long long>(value));
        g_pmode = value;
        break;
    case 0x0010: g_smode1 = value; break;
    case 0x0020:
        if (trace_display() && value != g_smode2) std::fprintf(stderr, "[gs] smode2 0x%llX\n", static_cast<unsigned long long>(value));
        g_smode2 = value;
        break;
    case 0x0030: g_srfsh = value; break;
    case 0x0040: g_synch1 = value; break;
    case 0x0050: g_synch2 = value; break;
    case 0x0060: g_syncv = value; break;
    case 0x0070:
        if (trace_display() && value != g_dispfb[0]) std::fprintf(stderr, "[gs] dispfb1 0x%llX\n", static_cast<unsigned long long>(value));
        g_dispfb[0] = value;
        break;
    case 0x0080:
        if (trace_display() && value != g_display[0]) std::fprintf(stderr, "[gs] display1 0x%llX\n", static_cast<unsigned long long>(value));
        g_display[0] = value;
        break;
    case 0x0090:
        if (trace_display() && value != g_dispfb[1]) std::fprintf(stderr, "[gs] dispfb2 0x%llX\n", static_cast<unsigned long long>(value));
        g_dispfb[1] = value;
        break;
    case 0x00A0:
        if (trace_display() && value != g_display[1]) std::fprintf(stderr, "[gs] display2 0x%llX\n", static_cast<unsigned long long>(value));
        g_display[1] = value;
        break;
    case 0x00B0: g_extbuf = value; break;
    case 0x00C0: g_extdata = value; break;
    case 0x00D0: g_extwrite = value; break;
    case 0x00E0: g_bgcolor = value; break;
    case 0x1000:
        g_csr &= ~(value & 0x1Fu);
        if ((value & 2u) && g_finish_pending) {
            --g_finish_pending;
            raise(2);
        }
        if (value & 0x200u) {
            g_finish_pending = 0;
            g_csr = 0x551B4000ull;
            if (queue::active()) queue::post(queue::kSoftReset, 0, 0, nullptr, 0);
            else soft_reset();
        }
        break;
    case 0x1010:
        g_imr = value;
        if (g_csr & ~(g_imr >> 8) & 0x1Fu) ps2::hw::intc_raise(0);
        break;
    case 0x1040: g_busdir = value; break;
    case 0x1080: g_siglblid = value; break;
    default: break;
    }
}

void vblank(bool start) {
    if (start) {
        capture::vblank();
        if (!queue::vu_active()) framecap::frame_mark();  // with a VU1 thread the mark is taken there, in order with its data
        g_odd_field = !g_odd_field;
        raise(8);
        if (queue::active()) queue::post(queue::kVblank, 0, 0, nullptr, 0);
        else hw::frame_shown();
#ifdef PS2_GPU
        if (!queue::active() && gpu_on()) gpu::flush();
#endif
    }
}

bool interlaced_odd_field() { return g_odd_field; }

bool attach_window(int kind, void *display, std::uint64_t window, void *surface, const char *selector, std::uint32_t width, std::uint32_t height) {
#ifdef PS2_GPU
    if (gpu::mode() != gpu::Mode::primary) return false;
    const gpu::SurfaceTarget target{static_cast<gpu::SurfaceTarget::Kind>(kind), display, window, surface, selector, width, height};
    return gpu::attach_surface(target);
#else
    (void)kind, (void)display, (void)window, (void)surface, (void)selector, (void)width, (void)height;
    return false;
#endif
}

// Size of the default framebuffer hw::present draws into (the Vita screen unless a host says otherwise).
std::uint32_t g_hw_width = 960, g_hw_height = 544;

void resize_window(std::uint32_t width, std::uint32_t height) {
    g_hw_width = width;
    g_hw_height = height;
#ifdef PS2_GPU
    gpu::resize_surface(width, height);
#else
    (void)width, (void)height;
#endif
}

double gpu_busy_ms() {
#ifdef PS2_GPU
    return gpu::busy_ms();
#else
    return 0.0;
#endif
}

std::uint32_t shown_lines(std::uint32_t dh, std::uint32_t dy, std::uint64_t smode2) {
    const std::uint32_t scale = (smode2 & 1u) ? 2u : 1u;
    const std::uint32_t lines = (ps2::g_options.pal ? 288u : 240u) * scale;
    const std::uint32_t top = (ps2::g_options.pal ? 36u : 25u) * scale, span = (ps2::g_options.pal ? 256u : 224u) * scale;
    const std::uint32_t below = dy > top ? std::min(dy - top, span) : 0u;
    return std::min({dh, lines, below ? span - below : lines});
}

DisplayRegs display_regs() { return DisplayRegs{g_pmode, g_smode2, {g_dispfb[0], g_dispfb[1]}, {g_display[0], g_display[1]}}; }

bool present() { return present(display_regs()); }

bool present(const DisplayRegs &r) {
    if (hw::on()) return hw::present(r, g_hw_width, g_hw_height);
#ifdef PS2_GPU
    if (!gpu::has_surface()) return false;
    const int circuit = (r.pmode & 2u) ? 1 : (r.pmode & 1u) ? 0 : -1;
    if (circuit < 0) return true;
    const std::uint64_t fb = r.dispfb[circuit], disp = r.display[circuit];
    const std::uint32_t magh = (static_cast<std::uint32_t>(disp >> 23) & 0xFu) + 1, magv = (static_cast<std::uint32_t>(disp >> 27) & 3u) + 1;
    const std::uint32_t width = ((static_cast<std::uint32_t>(disp >> 32) & 0xFFFu) + 1) / magh, height = shown_lines((static_cast<std::uint32_t>(disp >> 44) & 0x7FFu) + 1, static_cast<std::uint32_t>(disp >> 12) & 0x7FFu, r.smode2) / magv;
    if (!width || !height || width > 2048 || height > 2048) return true;
    const gpu::DisplaySource src{(static_cast<std::uint32_t>(fb) & 0x1FFu) * 32, static_cast<std::uint32_t>(fb >> 9) & 0x3Fu, static_cast<std::uint32_t>(fb >> 15) & 0x1Fu,
                                 static_cast<std::uint32_t>(fb >> 32) & 0x7FFu, static_cast<std::uint32_t>(fb >> 43) & 0x7FFu, width, height, (r.smode2 & 3u) == 3u};
    return gpu::present(src);
#else
    return false;
#endif
}

bool display(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) { return display(display_regs(), rgba, width, height); }

bool display(const DisplayRegs &r, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
    const int circuit = (r.pmode & 2u) ? 1 : (r.pmode & 1u) ? 0 : -1;
    if (circuit < 0) return false;
    const std::uint64_t fb = r.dispfb[circuit], disp = r.display[circuit];
    const std::uint32_t fbp = static_cast<std::uint32_t>(fb) & 0x1FFu, fbw = static_cast<std::uint32_t>(fb >> 9) & 0x3Fu;
    const std::uint32_t psm = static_cast<std::uint32_t>(fb >> 15) & 0x1Fu;
    const std::uint32_t dbx = static_cast<std::uint32_t>(fb >> 32) & 0x7FFu, dby = static_cast<std::uint32_t>(fb >> 43) & 0x7FFu;
    const std::uint32_t magh = (static_cast<std::uint32_t>(disp >> 23) & 0xFu) + 1, magv = (static_cast<std::uint32_t>(disp >> 27) & 3u) + 1;
    const std::uint32_t dw = (static_cast<std::uint32_t>(disp >> 32) & 0xFFFu) + 1, dh = shown_lines((static_cast<std::uint32_t>(disp >> 44) & 0x7FFu) + 1, static_cast<std::uint32_t>(disp >> 12) & 0x7FFu, r.smode2);
    width = dw / magh;
    height = dh / magv;
    if (!width || !height || width > 2048 || height > 2048) return false;
    const bool halved = (r.smode2 & 3u) == 3u;
#ifdef PS2_GPU
    if (gpu_on()) {
        const gpu::DisplaySource src{fbp * 32, fbw, psm, dbx, dby, width, height, halved};
        if (!cpu_raster()) return gpu::display(src, rgba, width, height);
        static const bool compare = std::getenv("PS2_GS_COMPARE") != nullptr;
        std::uint32_t gw = 0, gh = 0;
        if (compare) g_gpu_frame.clear(), gpu::display(src, g_gpu_frame, gw, gh);
    }
#endif
    if (hw::on()) {
        std::uint32_t first, end;
        hw::range(fbp * 32, fbw, psm, dbx, dby, width, halved ? (height + 1) / 2 : height, first, end);
        hw::before_read(first, end, hw::kReadDisplay);
    }
    rgba.resize(static_cast<std::size_t>(width) * height);
    for (std::uint32_t y = 0; y < height; ++y)
        for (std::uint32_t x = 0; x < width; ++x) {
            std::uint32_t c = read_pixel(psm, fbp * 32, fbw, dbx + x, dby + (halved ? y / 2 : y));
            if (psm == PSMCT16 || psm == PSMCT16S)
                c = ((c & 0x1Fu) << 3) | ((c & 0x3E0u) << 6) | ((c & 0x7C00u) << 9) | 0xFF000000u;
            rgba[static_cast<std::size_t>(y) * width + x] = c | 0xFF000000u;
        }
#ifdef PS2_GPU
    if (!g_gpu_frame.empty() && g_gpu_frame.size() == rgba.size()) {
        std::size_t differ = 0;
        int worst = 0;
        for (std::size_t i = 0; i < rgba.size(); ++i) {
            int delta = 0;
            for (int ch = 0; ch < 24; ch += 8)
                delta = std::max(delta, std::abs(static_cast<int>((rgba[i] >> ch) & 0xFFu) - static_cast<int>((g_gpu_frame[i] >> ch) & 0xFFu)));
            if (delta > 2) ++differ;
            worst = std::max(worst, delta);
        }
        std::fprintf(stderr, "[gs] gpu differs in %llu of %llu pixels (max %d)\n", static_cast<unsigned long long>(differ), static_cast<unsigned long long>(rgba.size()), worst);
        if (std::strcmp(std::getenv("PS2_GS_COMPARE"), "show") == 0) rgba.swap(g_gpu_frame);
    }
#endif
    return true;
}

bool copy_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) { return copy_frame(display_regs(), rgba, width, height); }

bool copy_frame(const DisplayRegs &r, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
    static std::vector<std::uint32_t> previous;
    bool got = false;
#ifdef PS2_GPU
    if (gpu_on() && !cpu_raster()) {
        const int circuit = (r.pmode & 2u) ? 1 : (r.pmode & 1u) ? 0 : -1;
        if (circuit < 0) return false;
        const std::uint64_t fb = r.dispfb[circuit], disp = r.display[circuit];
        const std::uint32_t magh = (static_cast<std::uint32_t>(disp >> 23) & 0xFu) + 1, magv = (static_cast<std::uint32_t>(disp >> 27) & 3u) + 1;
        const std::uint32_t w = ((static_cast<std::uint32_t>(disp >> 32) & 0xFFFu) + 1) / magh, h = ((static_cast<std::uint32_t>(disp >> 44) & 0x7FFu) + 1) / magv;
        if (!w || !h || w > 2048 || h > 2048) return false;
        const gpu::DisplaySource src{(static_cast<std::uint32_t>(fb) & 0x1FFu) * 32, static_cast<std::uint32_t>(fb >> 9) & 0x3Fu, static_cast<std::uint32_t>(fb >> 15) & 0x1Fu,
                                     static_cast<std::uint32_t>(fb >> 32) & 0x7FFu, static_cast<std::uint32_t>(fb >> 43) & 0x7FFu, w, h, (r.smode2 & 3u) == 3u};
        got = gpu::display_async(src, rgba, width, height);
    } else
#endif
        got = display(r, rgba, width, height);
    if (!got) return false;
    if (previous.size() != rgba.size()) {
        previous = rgba;
        return true;
    }
    static const bool weave_off = std::getenv("PS2_NO_DEINTERLACE") != nullptr;
    const bool blend = (r.smode2 & 3u) == 3u && !weave_off;
    for (std::size_t i = 0; i < rgba.size(); ++i) {
        const std::uint32_t c = rgba[i];
        if (blend) rgba[i] = (c & previous[i]) + (((c ^ previous[i]) & 0xFEFEFEFEu) >> 1);
        previous[i] = c;
    }
    return true;
}

std::atomic<std::uint32_t> g_presented{0};
std::uint32_t g_posted_presents = 0;

void flush_and_wait() {
#ifdef PS2_GPU
    if (gpu_on()) gpu::wait_idle();
#endif
}

void start_thread() { queue::render().start(queue::kRingBytes); }

void post_present() {
    const DisplayRegs regs = display_regs();
    queue::post(queue::kPresent, 0, 0, &regs, sizeof regs);
    ++g_posted_presents;
    for (std::uint32_t done = g_presented.load(); g_posted_presents - done > 2; done = g_presented.load()) queue::wait(g_presented, done, "the render thread to present");
}

// Microseconds the render thread spent on each kind of message (render_times prints them).
std::uint64_t g_render_us[4], g_render_us_shown[4];  // GIF, present, download, other

void render_times() {
    std::fprintf(stderr,
                 "[gs] render thread ms since last: GIF packets %.0f (image transfers %.0f, local copies %.0f, CLUT loads %.0f), present %.0f, downloads %.0f, "
                 "other %.0f\n",
                 (g_render_us[0] - g_render_us_shown[0]) / 1e3, (g_part_us[0] - g_part_us_shown[0]) / 1e3, (g_part_us[1] - g_part_us_shown[1]) / 1e3,
                 (g_part_us[2] - g_part_us_shown[2]) / 1e3, (g_render_us[1] - g_render_us_shown[1]) / 1e3,
                 (g_render_us[2] - g_render_us_shown[2]) / 1e3, (g_render_us[3] - g_render_us_shown[3]) / 1e3);
    std::fprintf(stderr, "[gs] CLUT loads since last: %llu seen, %llu left on the GPU or skipped, %llu done on the CPU, %.0f ms of those in before_clut_load/before_read; %.0f ms deciding keep-on-GPU (flushes included)\n",
                 static_cast<unsigned long long>(g_clut_n[0] - g_clut_n_shown[0]), static_cast<unsigned long long>(g_clut_n[1] - g_clut_n_shown[1]),
                 static_cast<unsigned long long>(g_clut_n[2] - g_clut_n_shown[2]), (g_clut_us[0] - g_clut_us_shown[0]) / 1e3, (g_clut_us[2] - g_clut_us_shown[2]) / 1e3);
    std::copy(std::begin(g_clut_n), std::end(g_clut_n), std::begin(g_clut_n_shown));
    std::copy(std::begin(g_clut_us), std::end(g_clut_us), std::begin(g_clut_us_shown));
    std::copy(std::begin(g_render_us), std::end(g_render_us), std::begin(g_render_us_shown));
    std::copy(std::begin(g_part_us), std::end(g_part_us), std::begin(g_part_us_shown));
    if (frameskip())
        std::fprintf(stderr, "[gs] frame skipping (PS2_FRAMESKIP=%u): %llu presents held, %llu frames so far\n", frameskip(),
                     static_cast<unsigned long long>(g_frames_skipped), static_cast<unsigned long long>(g_frames_seen));
    std::string line;
    for (int f = 0; f < 64; ++f) {
        if (!g_image_bytes[f]) continue;
        char part[80];
        std::snprintf(part, sizeof part, "%spsm %02X %.2f MB in %llu pieces", line.empty() ? "" : ", ", f, g_image_bytes[f] / 1e6,
                      static_cast<unsigned long long>(g_image_calls[f]));
        line += part;
        g_image_bytes[f] = g_image_calls[f] = 0;
    }
    if (!line.empty()) std::fprintf(stderr, "[gs] image transfers since last by format: %s\n", line.c_str());
    image_report();
    up_report();
}

Rendered render_pending(const std::function<void(const DisplayRegs &)> &on_present, double budget_ms) {
    queue::role() = queue::Role::Render;
    queue::Header h;
    const std::uint8_t *payload = nullptr;
    const std::uint64_t start = platform::clock_us();
    struct StageGuard { ~StageGuard() { flush_image_stage(); } } stage_guard;  // PS2_IMG_MERGE: nothing stays staged past this call
    for (std::uint32_t n = 1; queue::render().peek(h, payload); ++n) {
        if (!(n & 7u) && static_cast<double>(platform::clock_us() - start) / 1000.0 > budget_ms) {
            hw::gl_commit();
            return Rendered::busy;
        }
        if (h.type != queue::kGif) flush_image_stage();
        bool presented = false, skipped = false;
        const std::uint64_t began = platform::clock_us();
        const RenderDoing doing(h.type == queue::kGif ? "GIF packets" : h.type == queue::kPresent ? "present" :
                                h.type == queue::kDownload || h.type == queue::kDownloadAsync ? "downloads for the EE" : "other jobs");
        switch (h.type) {
        case queue::kGif: gif::render(static_cast<int>(h.arg0), payload, h.arg1); break;
        case queue::kGifReset: gif::render_reset(); break;
        case queue::kNativeBatch: render::apply_batch(payload, h.bytes); break;
        case queue::kReset: render_reset(); break;
        case queue::kSoftReset: soft_reset(); break;
        case queue::kVblank:
            hw::frame_shown();
#ifdef PS2_GPU
            if (gpu_on()) gpu::flush();
#endif
            break;
        case queue::kPresent: {
            DisplayRegs regs;
            std::memcpy(&regs, payload, sizeof regs);
            // A frame ends when the game flips to another display buffer (DISPFB changes);
            // every (n + 1)th frame is drawn. A present is shown only when the buffer it shows
            // was drawn; otherwise the screen keeps the last picture shown.
            static std::uint64_t shown_fb[2] = {~0ull, ~0ull};
            static unsigned since_flip = 0, held = 0;
            bool shown = true;
            if (hw::on() && frameskip()) {
                if (regs.dispfb[0] != shown_fb[0] || regs.dispfb[1] != shown_fb[1]) {
                    shown_fb[0] = regs.dispfb[0];
                    shown_fb[1] = regs.dispfb[1];
                    ++g_frames_seen;
                    g_skip_frame = g_frames_seen % (frameskip() + 1u) != 0;
                    since_flip = 0;
                } else if (++since_flip >= 3) {
                    g_skip_frame = false;  // no flip for a while (a single buffer, a still screen)
                }
                const int circuit = (regs.pmode & 2u) ? 1 : 0;
                shown = !g_fb_stale[regs.dispfb[circuit] & 0x1FFu] || held >= 6;  // never hold longer than 6 vblanks
                if (shown) held = 0;
                else {
                    ++held;
                    ++g_frames_skipped;
                }
            }
            if (shown) on_present(regs);
            presented = true;
            skipped = !shown;
            break;
        }
        case queue::kState: serve_state(payload); break;
        case queue::kDownload: {
            std::uintptr_t target;
            std::memcpy(&target, payload, sizeof target);
            exact_download();
            render_read_image(reinterpret_cast<std::uint8_t *>(target), h.arg0);
            g_downloads.fetch_add(1);
            queue::notify(g_downloads);
            break;
        }
        case queue::kDownloadAsync: {
            DownloadKey key;
            std::memcpy(&key, payload, sizeof key);
            std::vector<std::uint8_t> fresh(static_cast<std::size_t>(h.arg0) * 16);
            render_read_image(fresh.data(), h.arg0);
            if (key.buf == g_state.bitbltbuf && key.pos == g_state.trxpos && key.reg == g_state.trxreg) remember(key, fresh.data(), fresh.size());
            else forget(key);
            break;
        }
        default: break;
        }
        const int kind = h.type == queue::kGif ? 0 : h.type == queue::kPresent ? 1 : h.type == queue::kDownload || h.type == queue::kDownloadAsync ? 2 : 3;
        g_render_us[kind] += platform::clock_us() - began;
        queue::render().pop(h);
        if (presented) {
            g_presented.fetch_add(1);
            queue::notify(g_presented);
            if (!skipped) {
                hw::gl_commit();
                return Rendered::presented;
            }
        }
    }
    hw::gl_commit();
    return Rendered::idle;
}

std::uint64_t primitives_drawn() { return g_primitives; }

void dump_region(const char *spec) {
    hw::before_read(0, kMemorySize);
#ifdef PS2_GPU
    if (gpu_on() && !cpu_raster()) gpu::download(g_memory);
#endif
    unsigned bp = 0, bw = 0, psm = 0, w = 0, h = 0;
    char path[256] = {};
    if (std::sscanf(spec, "%x,%u,%u,%u,%u,%255s", &bp, &bw, &psm, &w, &h, path) != 6) return;
    std::FILE *f = std::fopen(path, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
            const std::uint32_t c = read_pixel(psm, bp, bw, x, y);
            const std::uint8_t px[3] = {static_cast<std::uint8_t>(c), static_cast<std::uint8_t>(c >> 8), static_cast<std::uint8_t>(c >> 16)};
            std::fwrite(px, 1, 3, f);
        }
    std::fclose(f);
}

void stats() {
    if (const char *spec = std::getenv("PS2_DUMP_VRAM")) dump_region(spec);
    hw::stats();
    up_report();
#ifdef PS2_GPU
    gpu::stats();
#endif
    std::fprintf(stderr, "[gs] %llu primitives drawn, register writes:", static_cast<unsigned long long>(g_primitives));
    for (int r = 0; r < 128; ++r)
        if (g_writes[r]) std::fprintf(stderr, " %02X:%llu", r, static_cast<unsigned long long>(g_writes[r]));
    std::fprintf(stderr, "\n");
}

}

namespace ps2::gs {

namespace {

std::atomic<std::uint32_t> g_state_done{0};
std::string g_state_error;

void render_state(ps2::state::Stream &s) {
    flush_and_wait();
    if (s.saving()) hw::clut_to_ram();
    s.pod(g_state);
    ++g_setup_generation;
    s.pod(g_pmode);
    s.pod(g_smode1);
    s.pod(g_smode2);
    s.pod(g_srfsh);
    s.pod(g_synch1);
    s.pod(g_synch2);
    s.pod(g_syncv);
    s.pod(g_dispfb);
    s.pod(g_display);
    s.pod(g_extbuf);
    s.pod(g_extdata);
    s.pod(g_extwrite);
    s.pod(g_bgcolor);
    s.pod(g_csr);
    s.pod(g_imr);
    s.pod(g_busdir);
    s.pod(g_siglblid);
    if (s.version() >= 6) s.pod(g_finish_pending);
    else g_finish_pending = 0;
    s.pod(g_primitives);
    s.pod(g_odd_field);
    s.pod(g_transfer);
    s.pod(g_carry);
    s.size(g_carried);
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    if (s.saving()) hw::before_read(0, kMemorySize);
    else hw::reset();
#ifdef PS2_GPU
    if (s.saving() && gpu_on()) {
        gpu::download(g_memory);
        gpu::read_state(vram, scale, clut);
    }
#endif
    s.bytes(g_memory, kMemorySize);
    s.pod(scale);
    s.vec(vram);
    s.vec(clut);
#ifdef PS2_GPU
    if (s.loading() && gpu_on()) {
        if (vram.empty()) {
            vram.resize(kMemorySize / 4);
            std::memcpy(vram.data(), g_memory, kMemorySize);
            clut.assign(g_state.clut, g_state.clut + 512);
            scale = 1;
        }
        gpu::write_state(vram, scale, clut);
    }
#endif
}

}

void serve_state(const void *payload) {
    std::uintptr_t target;
    std::memcpy(&target, payload, sizeof target);
    try {
        render_state(*reinterpret_cast<ps2::state::Stream *>(target));
    } catch (const std::exception &e) {
        g_state_error = e.what();
    }
    g_state_done.fetch_add(1);
    queue::notify(g_state_done);
}

void state(ps2::state::Stream &s) {
    ++g_clut_stamp;  // a restored state replaces g_state.clut
    s.tag("gs");
    if (!queue::active()) {
        render_state(s);
        return;
    }
    g_state_error.clear();
    const std::uint32_t seen = g_state_done.load();
    const std::uintptr_t target = reinterpret_cast<std::uintptr_t>(&s);
    queue::post(queue::kState, 0, 0, &target, sizeof target);
    while (g_state_done.load() == seen) queue::wait(g_state_done, seen, "GS state");
    if (!g_state_error.empty()) throw std::runtime_error(g_state_error);
}

}
