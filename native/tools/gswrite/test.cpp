// Differential test of write_row8_raw / write_row32_raw against write_row on random data (synthetic; no game data).
// Build: bash native/tools/gswrite/build.sh
#include "../../../engine/runtime/src/gs/gs.cpp"
#include <cstdio>
#include <random>
using namespace ps2::gs;
int main() {
    std::mt19937 rng(1234);
    init();
    int bad = 0;
    for (int iter = 0; iter < 4000; ++iter) {
        const bool is8 = iter & 1;
        const std::uint32_t psm = is8 ? PSMT8 : PSMCT32;
        const std::uint32_t bw = 1 + rng() % 16, bp = (rng() % 4000) & ~(is8 ? 31u : 31u);
        const std::uint32_t x = rng() % 300, y = rng() % 200, n = 1 + rng() % (is8 ? 600 : 300);
        std::vector<std::uint8_t> in(n * (is8 ? 1 : 4));
        for (auto &b : in) b = rng();
        std::vector<std::uint32_t> wide(n);
        for (std::uint32_t i = 0; i < n; ++i) wide[i] = is8 ? in[i] : (in[4*i] | in[4*i+1] << 8 | in[4*i+2] << 16 | (std::uint32_t)in[4*i+3] << 24);
        std::memset(g_memory, 0x5A, sizeof g_memory);
        write_row(psm, bp, bw, x, y, n, wide.data());
        static std::uint8_t ref[kMemorySize];
        std::memcpy(ref, g_memory, sizeof ref);
        std::memset(g_memory, 0x5A, sizeof g_memory);
        if (is8) write_row8_raw(bp, bw, x, y, n, in.data()); else write_row32_raw(bp, bw, x, y, n, in.data());
        if (std::memcmp(ref, g_memory, sizeof ref)) { if (++bad < 5) std::printf("mismatch iter %d psm %x\n", iter, psm); }
    }
    std::printf("%s (%d bad of 4000)\n", bad ? "FAIL" : "PASS", bad);
    return bad != 0;
}
