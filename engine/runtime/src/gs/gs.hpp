#pragma once

#include "ps2/cpu.hpp"
#include "ps2/system.hpp"

#include <cstdint>
#include <functional>
#include <vector>

namespace ps2::state {
class Stream;
}

namespace ps2::gs {

inline constexpr std::uint32_t kMemorySize = 4u << 20;

enum Psm : std::uint32_t {
    PSMCT32 = 0x00, PSMCT24 = 0x01, PSMCT16 = 0x02, PSMCT16S = 0x0A,
    PSMT8 = 0x13, PSMT4 = 0x14, PSMT8H = 0x1B, PSMT4HL = 0x24, PSMT4HH = 0x2C,
    PSMZ32 = 0x30, PSMZ24 = 0x31, PSMZ16 = 0x32, PSMZ16S = 0x3A,
};

struct Vertex {
    std::uint32_t x, y, z;
    std::uint8_t r, g, b, a;
    float q, s, t;
    std::uint32_t u, v;
    std::uint8_t f;
};

struct Context {
    std::uint64_t tex0, clamp, tex1, tex2, xyoffset, miptbp1, miptbp2, scissor, alpha, test, fba, frame, zbuf;
};

struct State {
    std::uint64_t prim, prmode, prmodecont, rgbaq, st, uv, fog, texclut, scanmsk, texa, fogcol, dimx, dthe, colclamp, pabe;
    std::uint64_t bitbltbuf, trxpos, trxreg, trxdir;
    Context ctx[2];
    float q;
    Vertex queue[3];
    int count;
    std::uint32_t clut[512];
};

extern State g_state;
extern std::uint32_t g_setup_generation;
// Bumped before every change of g_state.clut by the CPU path (load_clut, state restore, hw materialize).
extern std::uint32_t g_clut_stamp;
extern std::uint64_t g_clut_same_loads, g_clut_same_same;
std::uint8_t *memory();

void init();
void state(ps2::state::Stream &s);
// Frame capture: 19 privileged registers (PMODE SMODE1 SMODE2 SRFSH SYNCH1 SYNCH2 SYNCV DISPFB1 DISPLAY1 DISPFB2 DISPLAY2 EXTBUF EXTDATA EXTWRITE BGCOLOR CSR IMR BUSDIR SIGLBLID)
void dump_privileged(std::uint64_t *out);
void reset();
void write(std::uint32_t reg, std::uint64_t value);
// Track A step 2 (PS2_NATIVE_BATCH=1, default off): native code hands over `n` triangle strips (lens[k] vertices each,
// state as set by the last GIF writes). False: nothing was drawn, send the chunk down the GIF path.
bool native_strips(const Vertex *v, const int *lens, int n);
// The caller: a whole VU1 chunk packet (see gs.cpp). False: nothing drawn, walk it as a GIF packet.
bool native_packet(const std::uint8_t *data, std::uint32_t qwc);
// PS2_RENDERER=native, render thread: the vertices of one VU1 chunk packet (PRE tag, prim = its PRIM bits, f/u/v still 0)
// are drawn as strips. False: nothing drawn, the caller walks the same packet down the GIF path.
extern int native_why;  // see native_strips
bool native_vertices(Vertex *verts, std::uint32_t nloop, std::uint64_t prim, bool xyzf = false);
void signal(std::uint32_t reg, std::uint64_t value);
void note_transfer(std::uint32_t reg, std::uint64_t value);
void write_packed(std::uint32_t reg, const Reg128 &q);
void write_image(const std::uint8_t *data, std::uint32_t qwords);
// PS2_IMG_MERGE: render-thread GIF walker only. stage_image collects pieces, flush_image_stage feeds them (call before anything else touches the GS).
void stage_image(const std::uint8_t *data, std::uint32_t qwords);
void flush_image_stage();
void read_image(std::uint8_t *data, std::uint32_t qwords);
void render_read_image(std::uint8_t *data, std::uint32_t qwords);
void render_reset();

std::uint64_t read_privileged(std::uint32_t address);
void write_privileged(std::uint32_t address, std::uint64_t value);
void vblank(bool start);
bool interlaced_odd_field();

std::uint32_t address32(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y);
std::uint32_t address8(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y);
std::uint32_t address4(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y);
std::uint32_t pixel_address(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y);  // of a PSMT8 texel
std::uint32_t read_pixel(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y);
void write_pixel(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t value);
// Pixels x..x+n-1 of row y, as read_pixel / write_pixel would do them one at a time.
void read_row(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, std::uint32_t *out);
void write_row(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t n, const std::uint32_t *in);

struct DisplayRegs {
    std::uint64_t pmode, smode2, dispfb[2], display[2];
};
DisplayRegs display_regs();

bool display(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
bool display(const DisplayRegs &regs, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
// Frame for hosts that draw it themselves, with interlaced fields blended like present(); may lag a frame.
bool copy_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
bool copy_frame(const DisplayRegs &regs, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
bool attach_window(int kind, void *display, std::uint64_t window, void *surface, const char *selector, std::uint32_t width, std::uint32_t height);
void resize_window(std::uint32_t width, std::uint32_t height);
bool present();
bool present(const DisplayRegs &regs);
void start_thread();
void flush_and_wait();
void post_present();
Rendered render_pending(const std::function<void(const DisplayRegs &)> &on_present, double budget_ms);
// Prints how the render thread's time split since the last call (threaded mode).
void render_times();
double gpu_busy_ms();
std::uint64_t primitives_drawn();
void stats();

}
