#pragma once

// Hardware GS renderer on GLES2 (vitaGL on the Vita, Mesa EGL on Linux). GS memory stays
// in RAM and stays the master for transfers, CLUT loads and readback; render targets are
// GL textures, downloaded into GS memory when the CPU needs those bytes and re-uploaded
// when RAM writes land on them. Selected with PS2_GS=hw (docs/PORT_NOTES.md, D8).

#include "../gs.hpp"

#include <cstdint>

namespace ps2::gs::hw {

#ifdef PS2_HW

// True when PS2_GS=hw asked for this renderer and GL has not failed.
bool on();
// Reads PS2_GS. GL itself comes up on first use (on Linux: a headless EGL context).
void init();

void draw(const State &s, const Vertex *v, int count);
// Track A step 2 (PS2_NATIVE_BATCH): `n` triangle strips of vertices already built by native code (no GIF
// packet decode), strip k has lens[k] vertices (>= 3). Same pictures as the GIF path would give: each
// triangle goes through draw() with st's attributes. Clip pre-pass: false and nothing drawn when any vertex
// is outside the GS's 12.4 fixed point range (the caller then sends the chunk through the translated path).
bool draw_strips(const State &st, const Vertex *v, const int *lens, int n);
// True when this primitive is for the CPU rasterizer (small draws into pages whose CLUTs
// the game loads right after drawing them); RAM is made ready for it.
bool draw_on_cpu(const State &s, const Vertex *v, int count);

// The CPU is about to read GS memory bytes [first, end): targets drawn there since their
// last download are downloaded first.
// `why` (a ReadWhy) only sorts the downloads in the stats line.
enum ReadWhy { kReadTransfer, kReadClut, kReadDisplay, kReadAll };
void before_read(std::uint32_t first, std::uint32_t end, int why = kReadAll);
// The CPU is about to write rectangle x, y, w x h of buffer bp/bw/psm (an image transfer):
// as before_read over its pages, except pages it replaces whole, and the bytes are marked
// changed, so targets and cached textures there are refreshed before the GPU uses them again.
void before_write(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h);
// PS2_UPLOAD_SAME_SKIP: true when RAM bytes [first, end) are current (no live render target or open batch draws there).
bool upload_ram_current(std::uint32_t first, std::uint32_t end);
// A CLUT load of 256 32-bit entries (CSM1) from cbp, where GL drew and RAM is behind: true
// when it stays on the GPU (palette draws read it from the target GL drew it in, and
// g_state.clut gets it only when something on the CPU needs it); false: load it as usual.
bool clut_on_gpu(std::uint32_t cbp);
// True for a CLUT load (256 32-bit entries, CSM1, from cbp) that only feeds a race colour
// filter strip the port leaves out (filter_draw): it is not done.
bool filter_skips_clut(std::uint32_t cbp);
// A CLUT load on the CPU comes next; `whole` when it replaces entries 0-255.
void before_clut_load(bool whole);
// g_state.clut is made complete (for a save state).
void clut_to_ram();
// Byte range of GS memory a rectangle of a buffer covers (whole 8 KB pages).
void range(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h,
           std::uint32_t &first, std::uint32_t &end);

// Draws the displayed buffer into the default framebuffer, sized width x height.
bool present(const DisplayRegs &regs, std::uint32_t width, std::uint32_t height);
// A vblank passed (the Vita presents once per vblank).
void frame_shown();
void flush();
// PS2_GL_THREAD: publishes the GL commands recorded so far (the producer goes idle).
void gl_commit();
// PS2_GL_THREAD: runs fn on the GL thread after everything recorded so far; false (nothing done) when the GL thread is off.
bool gl_post(void (*fn)());
// PS2_GL_THREAD: CPU ms of the GL thread so far (0 when off), for the benchmark.
double gl_thread_cpu_ms();
// Forgets every target and texture (GS memory was cleared or replaced).
void reset();
void stats();

#else

inline bool on() { return false; }
inline void init() {}
inline void draw(const State &, const Vertex *, int) {}
inline bool draw_strips(const State &, const Vertex *, const int *, int) { return false; }
inline bool draw_on_cpu(const State &, const Vertex *, int) { return false; }
enum ReadWhy { kReadTransfer, kReadClut, kReadDisplay, kReadAll };
inline void before_read(std::uint32_t, std::uint32_t, int = kReadAll) {}
inline void before_write(std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {}
inline bool upload_ram_current(std::uint32_t, std::uint32_t) { return false; }
inline bool clut_on_gpu(std::uint32_t) { return false; }
inline bool filter_skips_clut(std::uint32_t) { return false; }
inline void before_clut_load(bool) {}
inline void clut_to_ram() {}
inline void range(std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t &first,
                  std::uint32_t &end) { first = end = 0; }
inline bool present(const DisplayRegs &, std::uint32_t, std::uint32_t) { return false; }
inline void frame_shown() {}
inline void flush() {}
inline void gl_commit() {}
inline bool gl_post(void (*)()) { return false; }
inline double gl_thread_cpu_ms() { return 0; }
inline void reset() {}
inline void stats() {}

#endif

}
