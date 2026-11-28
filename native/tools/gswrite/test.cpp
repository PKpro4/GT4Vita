// Differential test of the GS image transfer paths on random transfers of every format (synthetic data only; no game data).
//   reference: the original widen-to-u32 + write_row / transfer_pixel path (copied below, no raw writers, no bands)
//   under test: feed_image() with PS2_FAST_IMAGE on, and with it off (the code that existed before the fast paths)
// Compares the whole of g_memory plus the transfer state after every transfer.
// Build: bash native/tools/gswrite/build.sh [iterations]
#include "../../../engine/runtime/src/gs/gs.cpp"
#include <cstdio>
#include <random>
namespace ps2::platform { std::uint64_t clock_us() { return 0; } }  // the real one lives in the host layer
namespace ps2 { std::atomic<const char *> g_render_doing; }
using namespace ps2::gs;

// The pre-fast-path feed_image body (cpu raster only): values[] widening and write_row, byte-at-a-time 24-bit.
static void ref_feed(const std::uint8_t *data, std::size_t bytes) {
    if (!g_transfer.active || (g_state.trxdir & 3u) != 0) return;
    const std::uint32_t psm = static_cast<std::uint32_t>(g_state.bitbltbuf >> 56) & 0x3Fu;
    const std::uint32_t bits = bits_per_pixel(psm);
    if (bits == 24) {
        for (std::size_t i = 0; i < bytes && g_transfer.active; ++i) {
            g_carry[g_carried++] = data[i];
            if (g_carried == 3) {
                transfer_pixel(g_carry[0] | (g_carry[1] << 8) | (g_carry[2] << 16));
                g_carried = 0;
            }
        }
        return;
    }
    const std::uint64_t buf = g_state.bitbltbuf, pos = g_state.trxpos, reg = g_state.trxreg;
    const std::uint32_t dbp = static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, dbw = static_cast<std::uint32_t>(buf >> 48) & 0x3Fu;
    const std::uint32_t dsax = static_cast<std::uint32_t>(pos >> 32) & 0x7FFu, dsay = static_cast<std::uint32_t>(pos >> 48) & 0x7FFu;
    const std::uint32_t rrw = static_cast<std::uint32_t>(reg) & 0xFFFu, rrh = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    if (!rrw) return;
    std::uint32_t values[256];
    for (std::size_t bit = 0; bit + bits <= bytes * 8 && g_transfer.active;) {
        const std::uint32_t x = (dsax + g_transfer.x) & 0x7FFu;
        const std::size_t left = (bytes * 8 - bit) / bits;
        const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>({left, rrw - g_transfer.x, 2048 - x, 256}));
        const std::uint8_t *from = data + bit / 8;
        switch (bits) {
        case 32: std::memcpy(values, from, n * 4u); break;
        case 16: for (std::uint32_t i = 0; i < n; ++i) values[i] = static_cast<std::uint32_t>(from[2 * i] | (from[2 * i + 1] << 8)); break;
        case 8: for (std::uint32_t i = 0; i < n; ++i) values[i] = from[i]; break;
        default: for (std::uint32_t i = 0, b = static_cast<std::uint32_t>(bit); i < n; ++i, b += 4) values[i] = (data[b / 8] >> (b & 4)) & 15u; break;
        }
        bit += static_cast<std::size_t>(n) * bits;
        write_row(psm, dbp, dbw, x, (dsay + g_transfer.y) & 0x7FFu, n, values);
        if ((g_transfer.x += n) >= rrw) {
            g_transfer.x = 0;
            if (++g_transfer.y >= rrh) g_transfer.active = false;
        }
    }
}

static std::uint8_t S[kMemorySize], F[kMemorySize], O[kMemorySize];

int main(int argc, char **argv) {
    const int iterations = argc > 1 ? std::atoi(argv[1]) : 6000;
    std::mt19937 rng(1234);
    init();
    for (std::uint32_t i = 0; i < kMemorySize; ++i) g_memory[i] = static_cast<std::uint8_t>(rng());
    static const std::uint32_t formats[] = {PSMCT32, PSMCT24, PSMCT16, PSMCT16S, PSMZ32, PSMZ24, PSMZ16, PSMZ16S, PSMT8, PSMT4, PSMT8H, PSMT4HL, PSMT4HH};
    int bad = 0, fastbad = 0, offbad = 0;
    std::uint64_t paths_before[kPaths] = {};
    for (int iter = 0; iter < iterations; ++iter) {
        // The formats the fast paths cover come up more often.
        const std::uint32_t psm = (rng() % 3) ? formats[(rng() % 4 == 0) ? rng() % 13 : (std::array<int, 8>{0, 1, 2, 8, 9, 10, 11, 12})[rng() % 8]] : formats[rng() % 13];
        const std::uint32_t bits = bits_per_pixel(psm);
        const bool aligned = rng() % 8 != 0;
        std::uint32_t dbp = rng() % 16384;
        if (aligned) dbp &= ~31u; else dbp %= 12000;
        const std::uint32_t dbw = (rng() % 3) ? 1 + rng() % 16 : 1 + rng() % 63;
        const bool grid = rng() % 2;  // block-aligned origin and width: the band paths
        std::uint32_t dsax = rng() % 700, dsay = rng() % 500, rrw = 1 + rng() % ((rng() % 4) ? 200 : 700), rrh = 1 + rng() % ((rng() % 4) ? 40 : 100);
        if (grid) {
            dsax &= ~31u, dsay &= ~31u, rrw = (rrw + 31) & ~31u, rrh = (rrh + 15) & ~15u;
            if (rng() % 4 == 0) dsax += 8 * (rng() % 3), rrw -= 8 * (rng() % 2 ? 1 : 0) * (rrw > 8);
            if (rng() % 8 == 0) dsay += 8, rrh += rng() % 5;
        }
        if (rng() % 40 == 0) dsax = 2048 - rrw + rng() % 40;  // x wraps
        if (rng() % 40 == 0) dsay = 2040 + rng() % 8;          // y wraps
        const std::uint64_t total_bits = static_cast<std::uint64_t>(rrw) * rrh * bits;
        std::size_t total_bytes = (total_bits + 7) / 8;
        const int mode = rng() % 10;
        if (mode == 0) total_bytes = total_bytes * (rng() % 100) / 100;      // short transfer
        else if (mode == 1) total_bytes += rng() % 200;                      // data after the end
        std::vector<std::uint8_t> in(total_bytes + 8);
        for (auto &b : in) b = static_cast<std::uint8_t>(rng());
        g_state.bitbltbuf = (static_cast<std::uint64_t>(psm) << 56) | (static_cast<std::uint64_t>(dbw) << 48) | (static_cast<std::uint64_t>(dbp) << 32);
        g_state.trxpos = (static_cast<std::uint64_t>(dsay) << 48) | (static_cast<std::uint64_t>(dsax) << 32);
        g_state.trxreg = (static_cast<std::uint64_t>(rrh) << 32) | rrw;
        g_state.trxdir = 0;
        std::vector<std::size_t> cuts;  // piece sizes: whole, quadwords, or anything
        for (std::size_t at = 0; at < total_bytes;) {
            std::size_t step;
            switch (rng() % 4) {
            case 0: step = total_bytes; break;
            case 1: step = 16 * (1 + rng() % 400); break;
            case 2: step = 1 + rng() % 90; break;
            default: step = 16 * (1 + rng() % 8); break;
            }
            step = std::min(step, total_bytes - at);
            cuts.push_back(step);
            at += step;
        }
        const auto run = [&](int which) {  // 0 reference, 1 fast, 2 fast off
            g_transfer = Transfer{};
            g_transfer.active = true;
            g_carried = 0;
            std::memset(g_carry, 0, sizeof g_carry);
            g_fast_image = which == 1 ? 1 : 0;
            std::size_t at = 0;
            for (std::size_t c : cuts) {
                if (which == 0) ref_feed(in.data() + at, c); else feed_image(in.data() + at, c);
                at += c;
            }
        };
        std::memcpy(S, g_memory, kMemorySize);
        run(1);
        std::memcpy(F, g_memory, kMemorySize);
        const Transfer t1 = g_transfer;
        const std::size_t c1 = g_carried;
        std::uint8_t k1[4];
        std::memcpy(k1, g_carry, 4);
        std::memcpy(g_memory, S, kMemorySize);
        run(2);
        std::memcpy(O, g_memory, kMemorySize);
        const Transfer t2 = g_transfer;
        const std::size_t c2 = g_carried;
        std::memcpy(g_memory, S, kMemorySize);
        run(0);
        const bool same_fast = !std::memcmp(F, g_memory, kMemorySize) && t1.x == g_transfer.x && t1.y == g_transfer.y && t1.active == g_transfer.active && c1 == g_carried &&
                               !std::memcmp(k1, g_carry, g_carried);
        const bool same_off = !std::memcmp(O, g_memory, kMemorySize) && t2.x == g_transfer.x && t2.y == g_transfer.y && t2.active == g_transfer.active && c2 == g_carried;
        if (!same_fast) { ++fastbad; if (fastbad < 6) std::printf("FAST mismatch iter %d psm %02X dbp %u(%s) dbw %u pos %u,%u size %ux%u bytes %zu\n", iter, psm, dbp, aligned ? "aligned" : "unaligned", dbw, dsax, dsay, rrw, rrh, total_bytes); }
        if (!same_off) { ++offbad; if (offbad < 6) std::printf("OFF mismatch iter %d psm %02X dbp %u(%s) dbw %u pos %u,%u size %ux%u bytes %zu\n", iter, psm, dbp, aligned ? "aligned" : "unaligned", dbw, dsax, dsay, rrw, rrh, total_bytes); }
        bad += !same_fast || !same_off;
    }
    std::printf("paths:");
    for (int i = 0; i < kPaths; ++i) std::printf(" %s=%.1fMB", kPathName[i], g_img_path_bytes[i] / 1e6);
    std::printf("\n%s: %d transfers, fast-on mismatches %d, fast-off mismatches %d\n", bad ? "FAIL" : "PASS", iterations, fastbad, offbad);
    (void)paths_before;
    return bad != 0;
}
