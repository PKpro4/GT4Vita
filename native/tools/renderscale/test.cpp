// Tests of hw.cpp's rscale block (render scale arithmetic): k == 8 is the identity, mapping and rounding rules.
#include "block.hpp"
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>
using namespace rscale;
static int fails = 0;
#define CHECK(c) do { if (!(c)) { ++fails; if (fails < 20) std::printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
static std::mt19937 rng(12345);
static std::uint32_t rnd() { return rng(); }

int main() {
    // snap
    CHECK(snap(1.0) == 8 && snap(0.5) == 4 && snap(0.75) == 6 && snap(0.7) == 6 && snap(0.3) == 4 && snap(2.0) == 8 && snap(0.0) == 8 && snap(-1) == 8);
    CHECK(snap(0.56) == 4 && snap(0.57) == 5 && snap(0.99) == 8);
    // sizes of the frame target for every k: whole pixels, multiples of 8
    for (int k = 4; k <= 8; ++k) {
        CHECK(fits(640, 512, k));
        CHECK(gl_size(640, k) * 8 == 640u * k && gl_size(512, k) * 8 == 512u * k && gl_size(640, k) % 8 == 0);
    }
    CHECK(!fits(100, 512, 5));
    // k == 8 identity
    for (int i = 0; i < 100000; ++i) {
        const int x0 = rnd() % 640, y0 = rnd() % 448, x1 = x0 + rnd() % (640 - x0), y1 = y0 + rnd() % (448 - y0);
        int o[4];
        scissor(x0, y0, x1, y1, 8, 640, 512, o);
        CHECK(o[0] == x0 && o[1] == y0 && o[2] == x1 - x0 + 1 && o[3] == y1 - y0 + 1);
        CHECK(gl_floor(x0, 8) == x0 && gl_ceil(x0, 8) == x0 && logical_floor(x0, 8) == x0 && logical_ceil(x0, 8) == x0);
    }
    {
        const int w = 77, h = 45;
        std::vector<std::uint32_t> a(w * h), b(w * h), c(w * h);
        for (auto &v : a) v = rnd();
        box_down(a.data(), 5, 9, w, h, 8, b.data(), w, 5, 9, 5 + w, 9 + h);
        CHECK(a == b);
        // bilinear_up at k 8: every pixel from itself
        bilinear_up(a.data(), w, 0, 0, w, h, 8, 0, 0, w, h, c.data());
        CHECK(a == c);
        // up_pos(x, 8) is exactly 16 x: weights 0
        for (int x = 0; x < 640; ++x) CHECK(up_pos(x, 8) == 16 * x);
    }
    // constant colour survives down and up at every k, any rect
    for (int k = 4; k < 8; ++k)
        for (int t = 0; t < 300; ++t) {
            const std::uint32_t col = rnd();
            const int rw = 1 + rnd() % 130, rh = 1 + rnd() % 70, rx = rnd() % 640, ry = rnd() % 440;
            std::vector<std::uint32_t> src(rw * rh, col);
            const int dx0 = (rx * k + 4) / 8, dy0 = (ry * k + 4) / 8, dx1 = ((rx + rw) * k + 4) / 8, dy1 = ((ry + rh) * k + 4) / 8;
            if (dx1 <= dx0 || dy1 <= dy0) continue;
            std::vector<std::uint32_t> dst((dx1 - dx0) * (dy1 - dy0));
            box_down(src.data(), rx, ry, rw, rh, k, dst.data(), dx1 - dx0, dx0, dy0, dx1, dy1);
            for (auto v : dst) CHECK(v == col);
            // up: a GL buffer of that colour
            const int gw = 640 * k / 8, gh = 512 * k / 8;
            std::vector<std::uint32_t> g(static_cast<std::size_t>(gw) * gh, col), out(rw * rh);
            bilinear_up(g.data(), gw, 0, 0, gw, gh, k, rx, ry, rx + rw, ry + rh, out.data());
            for (auto v : out) CHECK(v == col);
        }
    // 2 x 2 box at k = 4 on 8-aligned rects is the exact mean
    {
        const int w = 64, h = 32;
        std::vector<std::uint32_t> a(w * h), d(w / 2 * h / 2);
        for (auto &v : a) v = rnd();
        box_down(a.data(), 64, 32, w, h, 4, d.data(), w / 2, 32, 16, 32 + w / 2, 16 + h / 2);
        for (int y = 0; y < h / 2; ++y)
            for (int x = 0; x < w / 2; ++x) {
                std::uint32_t exp = 0;
                for (int ch = 0; ch < 4; ++ch) {
                    std::uint32_t sum = 0;
                    for (int j = 0; j < 4; ++j) sum += (a[(2 * y + j / 2) * w + 2 * x + j % 2] >> (8 * ch)) & 255u;
                    exp |= ((sum + 2) / 4) << (8 * ch);
                }
                CHECK(d[y * (w / 2) + x] == exp);
            }
    }
    // scissor against the pixel-centre rule: GL pixel j is in when its centre (j + 0.5) * 8 / k is inside [x0, x1 + 1)
    for (int k = 4; k < 8; ++k)
        for (int i = 0; i < 20000; ++i) {
            const int x0 = rnd() % 600, x1 = x0 + rnd() % (640 - x0), gw = 640 * k / 8;
            int o[4];
            scissor(x0, 0, x1, 10, k, gw, 512 * k / 8, o);
            CHECK(o[0] >= 0 && o[0] + o[2] <= gw && o[2] >= 1 && o[3] >= 1);
            int lo = gw, hi = -1;
            for (int j = 0; j < gw; ++j) {
                const double c = (j + 0.5) * 8.0 / k;
                if (c >= x0 && c < x1 + 1) lo = std::min(lo, j), hi = std::max(hi, j);
            }
            if (hi >= lo) CHECK(std::abs(o[0] - lo) <= 1 && std::abs(o[0] + o[2] - 1 - hi) <= 1);
            // k = 4 and 8-aligned boxes are exact
            if (k == 4 && x0 % 8 == 0 && (x1 + 1) % 8 == 0) CHECK(o[0] == x0 / 2 && o[2] == (x1 + 1 - x0) / 2);
        }
    // the GL rect covering a logical rect (outward) contains every GL pixel whose centre is inside it
    for (int k = 4; k < 8; ++k)
        for (int i = 0; i < 20000; ++i) {
            const int x0 = rnd() % 600, x1 = x0 + 1 + rnd() % (640 - x0);
            const int a = gl_floor(x0, k), b = gl_ceil(x1, k);
            for (int j = 0; j < 640 * k / 8; ++j) {
                const double c = (j + 0.5) * 8.0 / k;
                if (c >= x0 && c < x1) CHECK(j >= a && j < b);
            }
            CHECK(logical_floor(a, k) <= x0 && logical_ceil(b, k) >= x1);
        }
    // up_range is enough: build the buffer from that range only (rest poisoned) and compare with the full one
    for (int k = 4; k < 8; ++k)
        for (int t = 0; t < 300; ++t) {
            const int gw = 640 * k / 8, gh = 512 * k / 8;
            std::vector<std::uint32_t> g(static_cast<std::size_t>(gw) * gh);
            for (auto &v : g) v = rnd();
            const int x0 = rnd() % 600, y0 = rnd() % 400, x1 = x0 + 1 + rnd() % (640 - x0), y1 = y0 + 1 + rnd() % (448 - y0);
            std::vector<std::uint32_t> full((x1 - x0) * (y1 - y0)), part(full.size());
            bilinear_up(g.data(), gw, 0, 0, gw, gh, k, x0, y0, x1, y1, full.data());
            int sx0, sx1, sy0, sy1;
            up_range(x0, x1, k, gw, sx0, sx1);
            up_range(y0, y1, k, gh, sy0, sy1);
            std::vector<std::uint32_t> b(static_cast<std::size_t>(sx1 - sx0) * (sy1 - sy0));
            for (int y = sy0; y < sy1; ++y)
                for (int x = sx0; x < sx1; ++x) b[(y - sy0) * (sx1 - sx0) + (x - sx0)] = g[y * gw + x];
            bilinear_up(b.data(), sx1 - sx0, sx0, sy0, gw, gh, k, x0, y0, x1, y1, part.data());
            CHECK(full == part);
        }
    // a horizontal ramp: down then up stays within 2 levels away from the borders (k = 4, 6)
    for (int k = 4; k < 8; k += 2) {
        const int W = 640, H = 64, gw = W * k / 8, gh = H * k / 8;
        std::vector<std::uint32_t> a(W * H), g(gw * gh), u(W * H);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) a[y * W + x] = static_cast<std::uint32_t>(x * 255 / (W - 1)) * 0x01010101u;
        box_down(a.data(), 0, 0, W, H, k, g.data(), gw, 0, 0, gw, gh);
        bilinear_up(g.data(), gw, 0, 0, gw, gh, k, 0, 0, W, H, u.data());
        int worst = 0;
        for (int y = 0; y < H; ++y)
            for (int x = 8; x < W - 8; ++x) worst = std::max(worst, std::abs(static_cast<int>(u[y * W + x] & 255u) - static_cast<int>(a[y * W + x] & 255u)));
        std::printf("ramp k=%d: worst error %d levels\n", k, worst);
        CHECK(worst <= 2);
    }
    std::printf(fails ? "renderscale: %d FAILURES\n" : "renderscale: all checks passed\n", fails);
    return fails != 0;
}
