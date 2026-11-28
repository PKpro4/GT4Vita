// Differential test of the VIF1 unpack paths (engine/runtime/src/vif.cpp) against a copy of the original unpack_inner, on random commands (synthetic
// data only). Compares the whole VU1 data memory, the dry-run buffer, the row register and num after every command.
// Build: bash native/tools/vifunpack/build.sh [count]
#include "../../../engine/runtime/src/vif.cpp"
#include <cstdio>
#include <random>

namespace ps2::gs::queue {
static Role g_role = Role::Vu;
static bool g_active = false;
Role &role() { return g_role; }
bool vu_active() { return g_active; }
}
namespace ps2::platform { std::uint64_t clock_us() { return 0; } }
namespace ps2 { std::uint8_t g_vu1_mem[16384], g_vu0_mem[4096], g_vu1_code[16384], g_vu0_code[4096]; }

using namespace ps2::vif;

// ---- the original unpack_inner, verbatim apart from the name and the counters ----
static void ref_unpack_inner(int unit, std::uint32_t cmd, const std::uint32_t *data) {
    Unit &u = state(unit);
    const bool dry = shadow(unit);
    if (dry && u.mode != 2) {
        u.num = 0;
        return;
    }
    const std::uint32_t vn = (cmd >> 26) & 3u, vl = (cmd >> 24) & 3u;
    const bool masked = (cmd >> 28) & 1u;
    const bool usn = (cmd >> 14) & 1u;
    std::uint32_t num = (cmd >> 16) & 0xFFu;
    if (!num) num = 256;
    std::uint32_t addr = cmd & 0x3FFu;
    if (unit == 1 && ((cmd >> 15) & 1u)) addr += u.tops;
    const std::uint32_t cl = u.cycle & 0xFFu, wl = (u.cycle >> 8) & 0xFFu;
    const std::uint32_t components = vn + 1;
    const std::uint32_t bits = element_bits(vl);
    std::size_t bit_pos = 0;
    auto read_element = [&]() -> std::uint32_t {
        const std::size_t word = bit_pos / 32, shift = bit_pos % 32;
        std::uint32_t raw = data[word] >> shift;
        if (bits < 32) raw &= (1u << bits) - 1u;
        bit_pos += bits;
        if (bits == 16) return usn ? raw : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(raw)));
        if (bits == 8) return usn ? raw : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(raw)));
        return raw;
    };
    std::uint32_t cycle = 0;
    std::uint8_t *mem = dry ? g_dry_run : vu_data(unit);
    const std::uint32_t wrap = vu_qwords(unit);
    if (!masked && u.mode == 0 && !(wl > cl) && !(vn == 3 && vl == 3)) {
        kFastUnpack[vl][vn][usn ? 1 : 0](mem, wrap - 1, addr, wl, cl - wl, reinterpret_cast<const std::uint8_t *>(data), num);
        u.num = 0;
        return;
    }
    for (std::uint32_t n = 0; n < num; ++n) {
        const bool fill = wl > cl && cycle >= cl;
        std::uint32_t value[4] = {0, 0, 0, 0};
        if (!fill) {
            if (vn == 3 && vl == 3) {
                const std::uint32_t c = read_element() & 0xFFFFu;
                value[0] = (c & 0x1Fu) << 3;
                value[1] = ((c >> 5) & 0x1Fu) << 3;
                value[2] = ((c >> 10) & 0x1Fu) << 3;
                value[3] = ((c >> 15) & 1u) << 7;
            } else {
                for (std::uint32_t j = 0; j < components; ++j) value[j] = read_element();
                if (components == 1) value[1] = value[2] = value[3] = value[0];
                else if (components == 2) { value[2] = value[0]; value[3] = value[1]; }
            }
        }
        std::uint8_t *q = mem + (addr % wrap) * 16;
        const std::uint32_t mrow = std::min<std::uint32_t>(cycle, 3u);
        for (std::uint32_t j = 0; j < 4; ++j) {
            std::uint32_t m = masked ? (u.mask >> ((mrow * 4 + j) * 2)) & 3u : 0u;
            if (fill && m == 0) m = 1;
            std::uint32_t out;
            if (m == 3) continue;
            if (m == 1) out = u.row[j];
            else if (m == 2) out = u.col[mrow];
            else if (u.mode == 1) out = value[j] + u.row[j];
            else if (u.mode == 2) { out = value[j] + u.row[j]; u.row[j] = out; }
            else out = value[j];
            std::memcpy(q + j * 4, &out, 4);
        }
        ++addr;
        ++cycle;
        if (cl >= wl) {
            if (cycle >= wl) {
                addr += cl - wl;
                cycle = 0;
            }
        } else if (cycle >= wl) {
            cycle = 0;
        }
    }
    u.num = 0;
}

int main(int argc, char **argv) {
    const long count = argc > 1 ? std::atol(argv[1]) : 1000000;
    std::mt19937 rng(777);
    static const std::uint32_t shapes[][2] = {{4, 4}, {4, 4}, {203, 3}, {63, 7}, {1, 127}, {212, 33}, {208, 242}, {1, 1}, {4, 2}, {2, 4}, {3, 5}, {0, 4}, {4, 0}, {0, 0}, {255, 255}, {16, 16}, {255, 1}};
    alignas(16) static std::uint8_t data[4096 + 64];
    alignas(16) static std::uint8_t mem0[16384], dry0[16384], memA[16384], dryA[16384];
    for (auto &b : mem0) b = static_cast<std::uint8_t>(rng());
    for (auto &b : dry0) b = static_cast<std::uint8_t>(rng());
    long bad = 0, shown = 0;
    long by_path[8] = {};
    for (long it = 0; it < count; ++it) {
        const bool dry = rng() % 8 == 0;
        ps2::gs::queue::g_role = dry ? ps2::gs::queue::Role::Emulation : ps2::gs::queue::Role::Vu;
        ps2::gs::queue::g_active = dry;
        Unit &u = state(1);
        u = Unit{};
        if (rng() % 2) { const auto &sh = shapes[rng() % (sizeof shapes / sizeof shapes[0])]; u.cycle = sh[0] | (sh[1] << 8); }
        else u.cycle = (rng() % 4 ? rng() % 300 : rng() % 8) | ((rng() % 4 ? rng() % 300 : rng() % 8) << 8);
        if (rng() % 3 == 0) u.cycle |= (rng() & 0xFFFF0000u);
        u.mode = rng() % 4 == 0 ? rng() % 4 : (rng() % 2 ? 2 : 0);
        u.mask = rng() % 4 ? rng() : (rng() % 2 ? 0 : 0xFFFFFFFFu);
        u.tops = rng() % 1024;
        for (int j = 0; j < 4; ++j) { u.row[j] = rng(); u.col[j] = rng(); }
        std::uint32_t cmd = (0x60u | (rng() % 16)) << 24;  // op 0x60 | vn/vl
        cmd = (cmd & ~(1u << 28)) | ((rng() % 3 == 0 ? 1u : 0u) << 28) | ((rng() % 2) << 14) | ((rng() % 3 == 0) << 15);
        if (rng() % 3 == 0) cmd |= (rng() & 0x1u) << 28;
        cmd |= (rng() % 4 == 0 ? rng() % 256 : (rng() % 2 ? 1 + rng() % 40 : 1 + rng() % 8)) << 16;
        cmd |= (rng() % 8 == 0) ? (1000 + rng() % 24) : rng() % 1024;  // near the wrap
        for (auto &b : data) b = static_cast<std::uint8_t>(rng());
        const Unit saved = u;
        const auto words = reinterpret_cast<const std::uint32_t *>(data);
        std::memcpy(ps2::g_vu1_mem, mem0, sizeof mem0);
        std::memcpy(g_dry_run, dry0, sizeof dry0);
        g_fast_unpack = 1;
        unpack_inner(1, cmd, words);
        std::memcpy(memA, ps2::g_vu1_mem, sizeof memA);
        std::memcpy(dryA, g_dry_run, sizeof dryA);
        const Unit a = state(1);
        state(1) = saved;
        std::memcpy(ps2::g_vu1_mem, mem0, sizeof mem0);
        std::memcpy(g_dry_run, dry0, sizeof dry0);
        ref_unpack_inner(1, cmd, words);
        const Unit &b = state(1);
        const bool same = !std::memcmp(memA, ps2::g_vu1_mem, sizeof memA) && !std::memcmp(dryA, g_dry_run, sizeof dryA) && !std::memcmp(a.row, b.row, 16) && !std::memcmp(a.col, b.col, 16) && a.num == b.num;
        if (!same) {
            ++bad;
            if (++shown <= 6) std::printf("mismatch %ld: cmd %08X cycle %04X mode %u mask %08X tops %u dry %d\n", it, cmd, u.cycle, u.mode, u.mask, u.tops, dry);
        }
        // unit 0 (VU0 memory, 256 qw wrap): same command through the unit-0 state
        (void)by_path;
        if (it % 16 == 0) {
            std::uint8_t keep0[4096];
            ps2::gs::queue::g_role = ps2::gs::queue::Role::Emulation;
            ps2::gs::queue::g_active = false;
            Unit &z = state(0);
            z = saved;
            std::memcpy(ps2::g_vu0_mem, mem0, 4096);
            g_fast_unpack = 1;
            unpack_inner(0, cmd, words);
            std::memcpy(keep0, ps2::g_vu0_mem, 4096);
            const Unit za = state(0);
            state(0) = saved;
            std::memcpy(ps2::g_vu0_mem, mem0, 4096);
            ref_unpack_inner(0, cmd, words);
            if (std::memcmp(keep0, ps2::g_vu0_mem, 4096) || std::memcmp(za.row, state(0).row, 16)) {
                ++bad;
                if (++shown <= 6) std::printf("unit0 mismatch %ld: cmd %08X cycle %04X mode %u\n", it, cmd, saved.cycle, saved.mode);
            }
        }
    }
    std::printf("paths (calls/qw):");
    for (int i = 0; i < kUpPaths; ++i) std::printf(" %s %llu/%llu", kUpName[i], (unsigned long long)g_up_path_calls[i], (unsigned long long)g_up_path_qw[i]);
    std::printf("\n%s: %ld commands, %ld mismatches\n", bad ? "FAIL" : "PASS", count, bad);
    return bad != 0;
}
