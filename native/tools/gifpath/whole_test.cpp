// whole(): fmod form vs integer form, on random and edge doubles (synthetic; PC only).
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
static bool old_whole(double a, std::uint32_t &out) { if (a < 0 || std::fmod(a, 16.0) != 0) return false; out = static_cast<std::uint32_t>(a / 16); return true; }
static bool new_whole(double a, std::uint32_t &out) {
    if (a < 0) return false;
    if (a < 1073741824.0) { const std::uint32_t ia = static_cast<std::uint32_t>(a); if (static_cast<double>(ia) != a || (ia & 15u)) return false; out = ia >> 4; return true; }
    if (std::fmod(a, 16.0) != 0) return false;
    out = static_cast<std::uint32_t>(a / 16); return true;
}
int main() {
    std::mt19937_64 r(5); long bad = 0, n = 20000000;
    for (long i = 0; i < n; ++i) {
        double a;
        switch (i % 6) { case 0: a = (double)(int)(r() % 70000) - 3000; break; case 1: a = ((double)(r() % 4000)) * 16; break; case 2: a = ((double)(r() % 4000)) * 16 + 0.5; break;
            case 3: a = (double)(r() % 100000) / 16.0; break; case 4: a = -0.0; break; default: a = std::ldexp((double)(r() % 1000), (int)(r() % 40) - 8); }
        if (i == 7) a = NAN;
        std::uint32_t x = 0, y = 0; const bool p = old_whole(a, x), q = new_whole(a, y);
        if (p != q || (p && x != y)) ++bad;
    }
    std::printf("%s (%ld bad of %ld)\n", bad ? "FAIL" : "PASS", bad, n); return bad != 0;
}
