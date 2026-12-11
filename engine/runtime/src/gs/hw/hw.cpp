// Hardware GS renderer (hw.hpp, docs/PORT_NOTES.md D8). The software rasterizer in
// ../raster.cpp is the reference: this file reproduces its rules with GLES2 state, a
// generated fragment shader per feature set, and copies of the target where the GS reads
// the destination in ways fixed-function blending cannot (DATE, partial FBMSK).

#include "hw.hpp"
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif
#include "gl.hpp"
#include "gl_thread.hpp"

#include "ps2/platform.hpp"
#include "ps2/system.hpp"

#ifndef __vita__
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif
#include <EGL/egl.h>
#include <EGL/eglext.h>
#endif
#ifdef __vita__
#include <psp2/gxm.h>
#include <psp2/kernel/threadmgr.h>
extern "C" SceGxmNotification query_fence;                       // vitaGL (buffers.c)
extern "C" void (*vgl_scene_hook)(int kind, uint32_t value, uint32_t fb);  // tools/vitagl-scene-hook.patch
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "gl_names.inc"  // PS2_GL_THREAD: from here GL calls are glt:: calls

namespace ps2::gs { extern int g_fast_gif; }  // gs.cpp: PS2_FAST_GIF, 1 once read and on

// ---- GL shadow-state cache (PaRappa 2 lessons, section 3). vitaGL's cost is per call, not per pixel,
// and this file is the only one that talks to GL, so what it sets last is what the context holds. Calls that
// would set a value the context already has are dropped. PS2_GL_CACHE=0 turns the whole thing off (default
// on: the picture cannot change when only repeated values are skipped). Groups: binds/program/texture
// parameters, and the draw state (enable bits, masks, depth, blend), which is forgotten whenever the
// framebuffer changes, in case the driver resets some of it there.
namespace gsdbg {
// PS2_GS_DEBUG=1: every 30 s one log line per cache switch (hits / misses / forced invalidations / self-check mismatches), so a log pinpoints which one
// causes a wrong picture. The checks are sampled (rare), and only run with the switch on.
inline bool on() {
    static const bool v = [] {
        const char *e = std::getenv("PS2_GS_DEBUG");
        const bool b = e && *e && *e != '0';
        std::fprintf(stderr, "[gsdbg] PS2_GS_DEBUG %s (per-cache-switch counters and sampled self-checks every 30 s)\n", b ? "on" : "off");
        return b;
    }();
    return v;
}
struct Cnt {
    std::uint64_t gl_forced = 0, gl_checks = 0, gl_bad = 0;      // GL_CACHE: shadow forgotten, sampled compares with the real GL state, differences
    std::uint64_t cc_declined = 0, cc_snap_flushes = 0, cc_checks = 0, cc_bad = 0;  // CLUT_CACHE
    std::uint64_t sc_hits = 0, sc_misses = 0, sc_bad = 0;        // STATE_CACHE (CLUT hash memo)
    std::uint64_t su_hits = 0, su_misses = 0, su_bad = 0;        // STATE_CACHE (Setup per register combination)
    std::uint64_t tx_checks = 0, tx_bad = 0;                     // texture "unchanged" verdicts re-decoded and compared
    std::uint64_t ew_skipped = 0, ew_checks = 0, ew_bad = 0;     // GPU_EPOCH_WAIT: waits avoided before downloads, sampled (glFinish + re-read), texels that differed
    std::uint64_t fn_scene = 0, fn_done = 0, fn_fallback = 0, fn_us = 0;  // GPU_FENCE: waited for one scene, scene already done (no wait), fell back to glFinish, microseconds spent waiting for scenes
} c;
}  // namespace gsdbg

namespace glcache {
bool on() {
    static const bool v = [] {
        const char *e = std::getenv("PS2_GL_CACHE");
        const bool b = !e || std::strcmp(e, "0") != 0;
        std::fprintf(stderr, "[hw] PS2_GL_CACHE %s (skips GL calls that set the value already held)\n", b ? "on" : "off");
        return b;
    }();
    return v;
}
struct Shadow {
    GLenum unit = 0xFFFFFFFFu;
    GLuint tex[8] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
    GLuint prog = ~0u;
    GLuint fbo = ~0u;
    std::vector<std::uint64_t> tp;  // per texture id: filter | wrap_s << 16 | wrap_t << 32 | 1 << 63 once set
    // draw state, -1 = unknown
    int scissor = -1, depth_test = -1, blend = -1, depth_mask = -1;
    int mask = -1;  // 4 bits
    GLenum depth_func = 0, eq = 0, src = 0, dst = 0;
    std::uint64_t skipped = 0, passed = 0;
} g;
inline void forget_draw_state() { ++gsdbg::c.gl_forced; g.scissor = g.depth_test = g.blend = g.depth_mask = g.mask = -1, g.depth_func = g.eq = g.src = g.dst = 0; }
inline void report() {
    static std::uint64_t n = 0;
    if (++n % 4096 == 0)
        std::fprintf(stderr, "[hw] GL cache: %llu calls skipped, %llu passed to GL\n", static_cast<unsigned long long>(g.skipped), static_cast<unsigned long long>(g.passed));
}
inline bool skip(bool same) {
    if (same) ++g.skipped;
    else ++g.passed;
    return same;
}
inline void active_texture(GLenum u) {
    if (on() && skip(g.unit == u)) return;
    g.unit = u;
    glActiveTexture(u);
}
inline void bind_texture(GLenum target, GLuint t) {
    const GLuint idx = g.unit == 0xFFFFFFFFu ? 0u : g.unit - GL_TEXTURE0;
    if (on() && target == GL_TEXTURE_2D && idx < 8) {
        if (skip(g.tex[idx] == t && g.unit != 0xFFFFFFFFu)) {
            static std::uint64_t n = 0;
            if (gsdbg::on() && ++n % 512 == 0) {  // sampled: does GL really hold what the shadow says?
                GLint real = 0;
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &real);
                ++gsdbg::c.gl_checks;
                if (static_cast<GLuint>(real) != t) {
                    ++gsdbg::c.gl_bad;
                    g.tex[idx] = static_cast<GLuint>(real);
                }
            }
            return;
        }
        g.tex[idx] = t;
    }
    glBindTexture(target, t);
}
inline void delete_textures(GLsizei n, const GLuint *ids) {
    gsdbg::c.gl_forced += static_cast<std::uint64_t>(n);
    for (GLsizei i = 0; i < n; ++i) {
        for (GLuint &b : g.tex)
            if (b == ids[i]) b = ~0u;
        if (ids[i] < g.tp.size()) g.tp[ids[i]] = 0;
    }
    glDeleteTextures(n, ids);
}
inline void forget_texture_params() {
    // glTexImage2D may rebuild the texture object: forget what was set on the bound texture.
    ++gsdbg::c.gl_forced;
    const GLuint idx = g.unit == 0xFFFFFFFFu ? 0u : g.unit - GL_TEXTURE0;
    if (idx < 8 && g.tex[idx] != ~0u && g.tex[idx] < g.tp.size()) g.tp[g.tex[idx]] = 0;
}
inline void use_program(GLuint p) {
    if (on() && skip(g.prog == p)) {
        static std::uint64_t n = 0;
        if (gsdbg::on() && ++n % 512 == 0) {
            GLint real = 0;
            glGetIntegerv(GL_CURRENT_PROGRAM, &real);
            ++gsdbg::c.gl_checks;
            if (static_cast<GLuint>(real) != p) {
                ++gsdbg::c.gl_bad;
                g.prog = static_cast<GLuint>(real);
            }
        }
        return;
    }
    g.prog = p;
    glUseProgram(p);
}
// ---- Worker P4 (default off, except LEAN_DRAW): PS2_P4_VIEWPORT skips glViewport/glScissor that set the value held; PS2_P4_UNIFORMS skips glUniform
// calls of the draw pass whose value the program already holds; PS2_P4_PROGRAM_MEMO remembers the last program lookup; PS2_P4_LEAN_DRAW
// stores the "last drawn" text of a target lazily (no snprintf per batch). Counters print in the [gsdbg] P4 line.
inline bool p4_env(const char *name, bool def = false) {
    const char *e = std::getenv(name);
    const bool b = e && *e ? *e != '0' : def;
    std::fprintf(stderr, "[hw] %s %s\n", name, b ? "on" : "off");
    return b;
}
inline bool p4_viewport() { static const bool v = p4_env("PS2_P4_VIEWPORT"); return v; }
inline bool p4_uniforms() { static const bool v = p4_env("PS2_P4_UNIFORMS"); return v; }
inline bool p4_memo() { static const bool v = p4_env("PS2_P4_PROGRAM_MEMO"); return v; }
// PS2_P4_LEAN_DRAW is default on (0 = off): it only changes when a stats text is formatted.
inline bool p4_lean() { static const bool v = p4_env("PS2_P4_LEAN_DRAW", true); return v; }
struct P4Cnt {
    std::uint64_t vp_in = 0, vp_skipped = 0, uni_in = 0, uni_skipped = 0, memo_hits = 0, memo_lookups = 0, lean_skipped = 0, draws_in_prims = 0;
} p4c;
int vp_box[4] = {-1, -1, -1, -1}, sc_box[4] = {-1, -1, -1, -1};
inline void viewport(GLint x, GLint y, GLsizei w, GLsizei h) {
    if (p4_viewport()) {
        ++p4c.vp_in;
        if (vp_box[0] == x && vp_box[1] == y && vp_box[2] == w && vp_box[3] == h) {
            ++p4c.vp_skipped;
            return;
        }
        vp_box[0] = x, vp_box[1] = y, vp_box[2] = w, vp_box[3] = h;
    }
    glViewport(x, y, w, h);
}
inline void scissor(GLint x, GLint y, GLsizei w, GLsizei h) {
    if (p4_viewport()) {
        ++p4c.vp_in;
        if (sc_box[0] == x && sc_box[1] == y && sc_box[2] == w && sc_box[3] == h) {
            ++p4c.vp_skipped;
            return;
        }
        sc_box[0] = x, sc_box[1] = y, sc_box[2] = w, sc_box[3] = h;
    }
    glScissor(x, y, w, h);
}
inline void bind_framebuffer(GLenum target, GLuint f) {
    if (on()) report();
    if (g.fbo != f) forget_draw_state(), vp_box[0] = vp_box[1] = vp_box[2] = vp_box[3] = sc_box[0] = sc_box[1] = sc_box[2] = sc_box[3] = -1;
    g.fbo = f;
    glBindFramebuffer(target, f);
}
inline void enable_cap(GLenum cap, bool en) {
    int *slot = cap == GL_SCISSOR_TEST ? &g.scissor : cap == GL_DEPTH_TEST ? &g.depth_test : cap == GL_BLEND ? &g.blend : nullptr;
    if (on() && slot) {
        if (skip(*slot == (en ? 1 : 0))) {
            static std::uint64_t n = 0;
            if (gsdbg::on() && ++n % 512 == 0) {
                const bool real = glIsEnabled(cap) == GL_TRUE;
                ++gsdbg::c.gl_checks;
                if (real != en) {
                    ++gsdbg::c.gl_bad;
                    *slot = real ? 1 : 0;
                }
            }
            return;
        }
        *slot = en ? 1 : 0;
    }
    if (en) glEnable(cap);
    else glDisable(cap);
}
inline void color_mask(GLboolean r, GLboolean g_, GLboolean b, GLboolean a) {
    const int m = (r ? 1 : 0) | (g_ ? 2 : 0) | (b ? 4 : 0) | (a ? 8 : 0);
    if (on() && skip(g.mask == m)) return;
    g.mask = m;
    glColorMask(r, g_, b, a);
}
inline void depth_mask(GLboolean m) {
    if (on() && skip(g.depth_mask == (m ? 1 : 0))) return;
    g.depth_mask = m ? 1 : 0;
    glDepthMask(m);
}
inline void depth_func(GLenum f) {
    if (on() && skip(g.depth_func == f)) return;
    g.depth_func = f;
    glDepthFunc(f);
}
inline void blend_equation(GLenum e, GLenum a) {
    // Only the (eq, GL_FUNC_ADD) form is used; remember eq and let any other alpha equation through.
    if (on() && a == GL_FUNC_ADD && skip(g.eq == e)) return;
    g.eq = a == GL_FUNC_ADD ? e : 0;
    glBlendEquationSeparate(e, a);
}
inline void blend_func(GLenum s, GLenum d, GLenum sa, GLenum da) {
    if (on() && sa == GL_ONE && da == GL_ZERO && skip(g.src == s && g.dst == d)) return;
    g.src = sa == GL_ONE && da == GL_ZERO ? s : 0;
    g.dst = sa == GL_ONE && da == GL_ZERO ? d : 0;
    glBlendFuncSeparate(s, d, sa, da);
}
inline void blend_func2(GLenum s, GLenum d) {
    g.src = g.dst = 0;  // glBlendFunc sets alpha factors too: not the (x, y, ONE, ZERO) form
    glBlendFunc(s, d);
}
inline void blend_equation1(GLenum e) {
    g.eq = 0;
    glBlendEquation(e);
}
inline void tex_param(GLenum filter, GLenum ws, GLenum wt) {
    const GLuint idx = g.unit == 0xFFFFFFFFu ? 0u : g.unit - GL_TEXTURE0;
    const GLuint id = idx < 8 ? g.tex[idx] : ~0u;
    if (on() && id != ~0u && id < 65536) {
        if (g.tp.size() <= id) g.tp.resize(std::max<std::size_t>(id + 1, g.tp.size() * 2), 0);
        const std::uint64_t key = (1ull << 63) | (static_cast<std::uint64_t>(filter) & 0xFFFF) | ((static_cast<std::uint64_t>(ws) & 0xFFFF) << 16) | ((static_cast<std::uint64_t>(wt) & 0xFFFF) << 32);
        if (skip(g.tp[id] == key)) return;
        g.tp[id] = key;
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, ws);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wt);
}
}  // namespace glcache

// From here on every GL call of this file goes through the shadow state above.
#undef glActiveTexture
#define glActiveTexture(u) glcache::active_texture(u)
#undef glBindTexture
#define glBindTexture(t, x) glcache::bind_texture(t, x)
#undef glDeleteTextures
#define glDeleteTextures(n, p) glcache::delete_textures(n, p)
#undef glUseProgram
#define glUseProgram(p) glcache::use_program(p)
#undef glBindFramebuffer
#define glBindFramebuffer(t, f) glcache::bind_framebuffer(t, f)
#undef glViewport
#define glViewport(x, y, w, h) glcache::viewport(x, y, w, h)
#undef glScissor
#define glScissor(x, y, w, h) glcache::scissor(x, y, w, h)
#undef glEnable
#define glEnable(c) glcache::enable_cap(c, true)
#undef glDisable
#define glDisable(c) glcache::enable_cap(c, false)
#undef glColorMask
#define glColorMask(r, g, b, a) glcache::color_mask(r, g, b, a)
#undef glDepthMask
#define glDepthMask(m) glcache::depth_mask(m)
#undef glDepthFunc
#define glDepthFunc(f) glcache::depth_func(f)
#undef glBlendEquationSeparate
#define glBlendEquationSeparate(e, a) glcache::blend_equation(e, a)
#undef glBlendFuncSeparate
#define glBlendFuncSeparate(s, d, sa, da) glcache::blend_func(s, d, sa, da)
#undef glBlendFunc
#define glBlendFunc(s, d) glcache::blend_func2(s, d)
#undef glBlendEquation
#define glBlendEquation(e) glcache::blend_equation1(e)
#undef glTexImage2D
#define glTexImage2D(...) (glcache::forget_texture_params(), glt::glTexImage2D(__VA_ARGS__))

// PS2_TEX_SUBIMAGE=1 (default off): a texture that already has this size is refilled with glTexSubImage2D instead of glTexImage2D
// (vitaGL's glTexImage2D frees and reallocates the CDRAM block and copies; glTexSubImage2D keeps the block, but copies the whole
// texture to a new block first when it was sampled in the last frames, so it only wins for textures idle for a while).
// cw/ch: the size the bound texture was last given by this function (0 = none yet).
static std::uint64_t g_subimage_saved = 0;
static void tex_image_rgba(GLsizei w, GLsizei h, const void *px, std::uint16_t &cw, std::uint16_t &ch) {
    static const bool on = std::getenv("PS2_TEX_SUBIMAGE") != nullptr && std::getenv("PS2_TEX_SUBIMAGE")[0] == '1';
    if (on && cw == w && ch == h) {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
        ++g_subimage_saved;
        return;
    }
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    cw = w <= 65535 ? static_cast<std::uint16_t>(w) : 0;
    ch = h <= 65535 ? static_cast<std::uint16_t>(h) : 0;
}


namespace ps2::gs::hw {

namespace {

constexpr std::uint32_t kPage = 8192, kPages = kMemorySize / kPage;

bool g_wanted = false, g_ready = false, g_broken = false;

// vitaGL runs draws asynchronously and only waits for the GPU when reading back the
// framebuffer it is drawing into right now, so the CPU waits here before it reads or
// writes any target's memory (GL drivers order this themselves).
// Microseconds the render thread spent in each part, for the stats line.
struct Times {
    std::uint64_t draw, decode, upload, download, wait, present, copy, gl, fbo, teximage;
} g_us{}, g_us_shown{};

// PS2_TIMER_EVERY (default 8; 1 = time every section, as before): the stats timers read the clock only on every
// Nth section and count that section N times, so the totals stay estimates of the same thing for a fraction
// of the clock reads (PaRappa 2: clock_gettime from per-draw timers was 36% of a host profile).
inline unsigned timer_every() {
    static const unsigned v = [] {
        const char *e = std::getenv("PS2_TIMER_EVERY");
        const long n = e ? std::strtol(e, nullptr, 10) : 8;
        const unsigned u = n < 1 ? 1u : n > 64 ? 64u : static_cast<unsigned>(n);
        std::fprintf(stderr, "[hw] PS2_TIMER_EVERY %u (stats timers sample every Nth section)\n", u);
        return u;
    }();
    return v;
}
struct Timed {  // platform::clock_us: steady_clock is a slow system call on the Vita
    std::uint64_t &into;
    unsigned weight;
    std::uint64_t start;
    RenderDoing doing;  // for the sampler
    Timed(std::uint64_t &counter, const char *what, bool always = false) : into(counter), weight(0), start(0), doing(what) {
        static thread_local unsigned n = 0;
        const unsigned every = timer_every();
        if (always || every <= 1 || ++n >= every) {
            n = 0;
            weight = always ? 1 : every;
            start = platform::clock_us();
        }
    }
    ~Timed() {
        if (weight) into += (platform::clock_us() - start) * weight;
    }
};

void trace(const char *fmt, ...);
bool g_gpu_busy = false;
std::uint64_t g_gpu_epoch = 1;  // bumped by each real glFinish: GL work issued in an earlier epoch is done
void gpu_wait(bool cpu_writes = false) {
    if (!g_gpu_busy) return;
    trace("  GPU wait");
    const Timed timed(g_us.wait, "GPU wait", true);
    g_gpu_busy = false;
    ++g_gpu_epoch;
#ifdef __vita__
    // PS2_GL_THREAD: when the CPU only writes next (cpu_writes) the wait is a record on the GL thread, in order; a CPU read needs the fence.
    if (cpu_writes) glt::finish_async();
    else glFinish();
#else
    (void)cpu_writes;
#endif
}

// Why targets went to RAM, for the stats line: count, pixels, microseconds.
enum DownloadWhy { kWhyTransfer, kWhyClut, kWhyDisplay, kWhyAll, kWhyWrite, kWhyTexture, kWhyOverlap, kWhyGrow, kWhyEvict, kWhyCpuDraw, kWhyCount };
static_assert(static_cast<int>(kWhyTransfer) == static_cast<int>(kReadTransfer) && static_cast<int>(kWhyAll) == static_cast<int>(kReadAll), "ReadWhy values index DownloadWhy");
const char *const kWhyName[kWhyCount] = {"transfer read", "CLUT", "display", "all memory", "CPU write", "texture", "overlap", "grow", "evict", "CPU draw"};
struct WhyCount {
    std::uint64_t n, px, us;
} g_why[kWhyCount]{}, g_why_shown[kWhyCount]{};

// Why RAM went to targets, for the stats line.
enum UploadWhy { kUpNew, kUpGrow, kUpChanged, kUpCount };
const char *const kUpName[kUpCount] = {"new target", "grown", "RAM changed"};
WhyCount g_up_why[kUpCount]{}, g_up_shown[kUpCount]{};
std::unordered_map<std::string, WhyCount> g_up_by;  // uploads of RAM changes, by target

struct Counters {
    std::uint64_t batches, passes, prims, downloads, download_px, uploads, upload_px, decodes, decode_px, decode_new, decode_same, decode_small, palettes, palette_draws, remapped, copies, copies_shared, targets, fetch, direct, dropped, page_moved, page_own, page_skipped, texdown_skipped, fresh_blocks, fresh_sent, fresh_reads, fresh_writes;
    std::uint64_t write_skipped, moved_pages, moved_batches;  // pages a CPU write replaced whole (not downloaded); overlap pages copied on the GPU
    std::uint64_t gpu_cluts, gpu_clut_draws;  // CLUTs kept on the GPU, palette draws reading one
    std::uint64_t gpu_clut_batches, gpu_clut_lost;  // GL draws those went out as; batches whose CLUT target was gone
    std::uint64_t filter_blocks, filter_dropped, filter_abandoned, filter_batches;  // race colour filter: blocks drawn as one lookup, GS sprites left out, blocks given up, GL draws
    std::uint64_t filter_cluts;  // race colour filter: strip CLUT loads not done (filter_skips_clut)
    std::uint64_t zswap, alpha_index;  // draws sampling a target in place: Z/colour swapped, PSMT8H alpha indices
    std::uint64_t gpu_uploads;  // uploads drawn from a staging texture (upload)
    std::uint64_t partial_writes, partial_sent, upload_target_writes, upload_target_rects;  // CPU writes sent to GL by their pixels (PartialWrite)
    std::uint64_t regrows, regrows_in_place;  // targets made again for more rows (depth lost unless PS2_KEEP_DEPTH), grown inside their texture
    std::uint64_t depth_on, fb_switches, fb_switch_px;  // lends that turned depth on; draws into another framebuffer than the last, and its pixels
} g_count{};

void warn(const char *what) {
    static std::vector<std::string> said;
    if (std::find(said.begin(), said.end(), what) != said.end()) return;
    said.emplace_back(what);
    std::fprintf(stderr, "[hw] not exact yet: %s\n", what);
}

// One look, in order, at the GS work around the CLUTs GT4 draws on the GPU (test 24): from
// the kTraceAfter-th CLUT download on (well into a race), the next kTraceEvents draws,
// reads, downloads and uploads go to the log as "[trace]" lines.
constexpr std::uint64_t kTraceAfter = 4000;
constexpr int kTraceEvents = 500;
int g_trace_left = 0;
bool g_traced = false;
__attribute__((format(printf, 1, 2))) void trace(const char *fmt, ...) {
    if (g_trace_left <= 0) return;
    --g_trace_left;
    char line[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(line, sizeof line, fmt, args);
    va_end(args);
    std::fprintf(stderr, "[trace] %s\n", line);
    if (!g_trace_left) std::fprintf(stderr, "[trace] end\n");
}
void start_trace(const char *from, std::uint64_t n) {
    if (g_traced) return;
    g_traced = true;
    g_trace_left = kTraceEvents;
    std::fprintf(stderr, "[trace] the next %d GS events in order, from %s %llu on\n", kTraceEvents, from, static_cast<unsigned long long>(n));
}

// ---------------------------------------------------------------- GS memory bookkeeping

struct Span {
    std::uint32_t first = 0, end = 0;
    bool hits(std::uint32_t f, std::uint32_t e) const { return first < e && f < end; }
};

// A page's generation moves on whenever its bytes in RAM change; a cached texture is good
// while none of its pages moved past the generation it was decoded at.
std::uint32_t g_gen[kPages];
std::uint32_t g_clock = 1;
std::vector<Span> g_written;  // CPU writes not yet applied to targets and textures
std::vector<Span> g_depth;    // Z buffers the GPU wrote: depth stays on the GPU, RAM never sees it

// GS memory pages whose small sprites run on the CPU (raster.cpp) instead of GL. GT4 draws
// CLUTs with the GS and loads them right away (about 70 a race frame, test 18); from GL
// each load waits for the GPU. Drawn on the CPU, the bytes are in RAM at once. A page is
// marked only when a CLUT load had to wait for GL there, and cleared when a draw the CPU
// does not take lands on it. Targets get these pages from RAM only when GL draws or reads
// there.
std::uint8_t g_cpu_page[kPages];
std::uint32_t g_cpu_pages = 0;  // pages marked
// Off since test 23: in a real race (test 22) the CPU draws cost far more than the CLUT
// downloads they replace (6,230 downloads and 9,418 uploads in 30 s as GL and the CPU
// took turns on the same pages; 0.7 fps against 0.9-1.0 in test 18 without them).
constexpr bool kCpuDraws = false;
struct CpuCount {
    std::uint64_t draws, px, refused;
} g_cpu{}, g_cpu_shown{};

bool cpu_hit(std::uint32_t first, std::uint32_t end) {
    if (!g_cpu_pages || first >= end) return false;
    for (std::uint32_t p = first / kPage; p <= (end - 1) / kPage && p < kPages; ++p)
        if (g_cpu_page[p]) return true;
    return false;
}

void cpu_mark(std::uint32_t first, std::uint32_t end, bool on) {
    if (first >= end || (!on && !g_cpu_pages)) return;
    for (std::uint32_t p = first / kPage; p <= (end - 1) / kPage && p < kPages; ++p)
        if (g_cpu_page[p] != (on ? 1 : 0)) {
            g_cpu_page[p] = on ? 1 : 0;
            if (on) ++g_cpu_pages;
            else --g_cpu_pages;
        }
}

void check_depth(Span s, const char *what) {
    for (const Span &d : g_depth)
        if (d.hits(s.first, s.end)) warn(what);
}

void bump(Span s) {
    ++g_clock;
    for (std::uint32_t p = s.first / kPage; p < (s.end + kPage - 1) / kPage && p < kPages; ++p) g_gen[p] = g_clock;
}

bool unchanged(Span s, std::uint32_t stamp) {
    for (std::uint32_t p = s.first / kPage; p < (s.end + kPage - 1) / kPage && p < kPages; ++p)
        if (g_gen[p] > stamp) return false;
    return true;
}

void page_dims(std::uint32_t psm, std::uint32_t &pw, std::uint32_t &ph) {
    switch (psm) {
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: pw = 64; ph = 64; break;
    case PSMT8: pw = 128; ph = 64; break;
    case PSMT4: pw = 128; ph = 128; break;
    default: pw = 64; ph = 32; break;
    }
}

Span span_of(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) {
    Span s;
    range(bp, bw, psm, x, y, w, h, s.first, s.end);
    return s;
}

bool is16(std::uint32_t psm) { return psm == PSMCT16 || psm == PSMCT16S || psm == PSMZ16 || psm == PSMZ16S; }

// Render targets are kept per memory layout: CT24 draws land in CT32 storage, Z24 in Z32.
std::uint32_t storage(std::uint32_t psm) {
    switch (psm) {
    case PSMCT32: case PSMCT24: return PSMCT32;
    case PSMZ32: case PSMZ24: return PSMZ32;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return psm;
    default: return ~0u;
    }
}

std::uint32_t expand16(std::uint32_t c, std::uint32_t ta0, std::uint32_t ta1, bool aem) {
    const std::uint32_t r = (c & 0x1Fu) << 3, g = ((c >> 5) & 0x1Fu) << 3, b = ((c >> 10) & 0x1Fu) << 3;
    const std::uint32_t a = (c & 0x8000u) ? ta1 : (aem && !(c & 0x7FFFu)) ? 0u : ta0;
    return r | (g << 8) | (b << 16) | (a << 24);
}

// Target pixels in GL are the GS bytes as RGBA8; 16-bit targets hold the colour widened
// and the alpha bit as 0x80, as the rasterizer reads a 16-bit frame.
std::uint32_t g_row[64 * 64];  // one row of a target in GS form (bw is at most 63)

std::uint32_t to_gl(std::uint32_t psm, std::uint32_t raw) {
    if (!is16(psm)) return raw;
    return ((raw & 0x1Fu) << 3) | (((raw >> 5) & 0x1Fu) << 11) | (((raw >> 10) & 0x1Fu) << 19) | ((raw & 0x8000u) ? 0x80000000u : 0u);
}

std::uint32_t from_gl(std::uint32_t psm, std::uint32_t c) {
    if (!is16(psm)) return c;
    return ((c >> 3) & 0x1Fu) | (((c >> 11) & 0x1Fu) << 5) | (((c >> 19) & 0x1Fu) << 10) | ((c & 0x80000000u) ? 0x8000u : 0u);
}

// ---------------------------------------------------------------- GL objects

// ---------------------------------------------------------------- render scale: pure arithmetic
// PS2_RENDER_SCALE (docs/RENDER_SCALE_NOTES.md). A scaled target's GL texture is k/8 of its logical size
// (k 4..8, so scales are multiples of 1/8 and the 8 x 8 blocks and 64 x 32 pages land on whole pixels).
// Logical coordinates are GS pixels. k == 8 is the identity in every function here (native/tools/renderscale
// compiles this block alone and checks that). RS-PURE-BEGIN
namespace rscale {
constexpr int kFull = 8;
// The k for a requested scale: nearest eighth, 4 (0.5) to 8 (1.0). 8 means off.
inline int snap(double s) {
    if (!(s > 0.0)) return kFull;
    const int k = static_cast<int>(s * 8.0 + 0.5);
    return k < 4 ? 4 : k > 8 ? 8 : k;
}
// A scaled GL size must be whole pixels, and on a multiple of 8 (the texture row stride on the Vita).
inline bool fits(std::uint32_t w, std::uint32_t ah, int k) { return (w * static_cast<std::uint32_t>(k)) % 64u == 0 && (ah * static_cast<std::uint32_t>(k)) % 8u == 0; }
inline std::uint32_t gl_size(std::uint32_t v, int k) { return v * static_cast<std::uint32_t>(k) / 8u; }
// The scissor box, in GL pixels, of the inclusive logical box x0..x1, y0..y1: edges rounded to the nearest GL pixel,
// at least 1 wide, kept inside gw x gh.
inline void scissor(int x0, int y0, int x1, int y1, int k, int gw, int gh, int out[4]) {
    int a = (x0 * k + 4) / 8, b = ((x1 + 1) * k + 4) / 8, c = (y0 * k + 4) / 8, d = ((y1 + 1) * k + 4) / 8;
    if (a >= gw) a = gw - 1;
    if (c >= gh) c = gh - 1;
    if (b > gw) b = gw;
    if (d > gh) d = gh;
    if (b <= a) b = a + 1;
    if (d <= c) d = c + 1;
    out[0] = a, out[1] = c, out[2] = b - a, out[3] = d - c;
}
// The logical box a GL pixel box x0..x1 (exclusive ends) covers, rounded outward.
inline int logical_floor(int v, int k) { return v * 8 / k; }
inline int logical_ceil(int v, int k) { return (v * 8 + k - 1) / k; }
// The GL pixels (exclusive ends) covering the logical box, rounded outward.
inline int gl_floor(int v, int k) { return v * k / 8; }
inline int gl_ceil(int v, int k) { return (v * k + 7) / 8; }
// Logical rect (rx0, ry0, rw x rh, rows rw apart in src) averaged into GL pixels dx0..dx1, dy0..dy1 (exclusive ends) of dst:
// GL pixel d takes the logical pixels [floor(d * 8 / k), ceil((d + 1) * 8 / k)) inside the rect (rounded average).
inline void box_down(const std::uint32_t *src, int rx0, int ry0, int rw, int rh, int k, std::uint32_t *dst, int dstride, int dx0, int dy0, int dx1, int dy1) {
    for (int dy = dy0; dy < dy1; ++dy) {
        int ly0 = dy * 8 / k, ly1 = ((dy + 1) * 8 + k - 1) / k;
        ly0 = ly0 < ry0 ? ry0 : ly0, ly1 = ly1 > ry0 + rh ? ry0 + rh : ly1;
        if (ly1 <= ly0) ly0 = ly1 = (ly0 < ry0 ? ry0 : ry0 + rh - 1), ++ly1;
        for (int dx = dx0; dx < dx1; ++dx) {
            int lx0 = dx * 8 / k, lx1 = ((dx + 1) * 8 + k - 1) / k;
            lx0 = lx0 < rx0 ? rx0 : lx0, lx1 = lx1 > rx0 + rw ? rx0 + rw : lx1;
            if (lx1 <= lx0) lx0 = lx1 = (lx0 < rx0 ? rx0 : rx0 + rw - 1), ++lx1;
            std::uint32_t r = 0, g = 0, b = 0, a = 0;
            for (int y = ly0; y < ly1; ++y) {
                const std::uint32_t *row = src + static_cast<std::size_t>(y - ry0) * rw - rx0;
                for (int x = lx0; x < lx1; ++x) {
                    const std::uint32_t c = row[x];
                    r += c & 255u, g += (c >> 8) & 255u, b += (c >> 16) & 255u, a += c >> 24;
                }
            }
            const std::uint32_t n = static_cast<std::uint32_t>((lx1 - lx0) * (ly1 - ly0)), h = n / 2;
            dst[static_cast<std::size_t>(dy - dy0) * dstride + (dx - dx0)] = (r + h) / n | ((g + h) / n) << 8 | ((b + h) / n) << 16 | ((a + h) / n) << 24;
        }
    }
}
// Per channel (a * (16 - f) + b * f + 8) / 16, f 0..15; equal inputs come back unchanged.
inline std::uint32_t lerp16(std::uint32_t a, std::uint32_t b, std::uint32_t f) {
    const std::uint32_t rb = ((a & 0x00FF00FFu) * (16u - f) + (b & 0x00FF00FFu) * f + 0x00080008u) >> 4 & 0x00FF00FFu;
    const std::uint32_t ag = (((a >> 8) & 0x00FF00FFu) * (16u - f) + ((b >> 8) & 0x00FF00FFu) * f + 0x00080008u) >> 4 & 0x00FF00FFu;
    return rb | ag << 8;
}
// Position of logical pixel x's centre among the GL pixels, in 1/16 GL pixel from the first GL pixel's centre.
inline int up_pos(int x, int k) { return (2 * x + 1) * k - 8; }
// The GL columns (or rows) [lo, hi) needed to build logical x0..x1 (exclusive end) in a GL size of g.
inline void up_range(int x0, int x1, int k, int g, int &lo, int &hi) {
    lo = up_pos(x0, k) >> 4, hi = (up_pos(x1 - 1, k) >> 4) + 2;
    lo = lo < 0 ? 0 : lo, hi = hi > g ? g : hi;
    if (hi <= lo) hi = lo + 1;
}
// Logical pixels x0..x1, y0..y1 (exclusive ends) from the GL pixels, bilinear. sbuf holds GL columns from sx0 and rows from sy0
// (stride sstride), at least what up_range says; gw x gh is the GL size, for clamping. out is (x1 - x0) wide.
inline void bilinear_up(const std::uint32_t *sbuf, int sstride, int sx0, int sy0, int gw, int gh, int k, int x0, int y0, int x1, int y1, std::uint32_t *out) {
    for (int y = y0; y < y1; ++y) {
        const int uy = up_pos(y, k);
        int j0 = uy >> 4, j1 = j0 + 1;
        const std::uint32_t fy = static_cast<std::uint32_t>(uy & 15);
        j0 = j0 < 0 ? 0 : j0 > gh - 1 ? gh - 1 : j0, j1 = j1 < 0 ? 0 : j1 > gh - 1 ? gh - 1 : j1;
        const std::uint32_t *r0 = sbuf + static_cast<std::size_t>(j0 - sy0) * sstride - sx0, *r1 = sbuf + static_cast<std::size_t>(j1 - sy0) * sstride - sx0;
        for (int x = x0; x < x1; ++x) {
            const int ux = up_pos(x, k);
            int i0 = ux >> 4, i1 = i0 + 1;
            const std::uint32_t fx = static_cast<std::uint32_t>(ux & 15);
            i0 = i0 < 0 ? 0 : i0 > gw - 1 ? gw - 1 : i0, i1 = i1 < 0 ? 0 : i1 > gw - 1 ? gw - 1 : i1;
            *out++ = lerp16(lerp16(r0[i0], r0[i1], fx), lerp16(r1[i0], r1[i1], fx), fy);
        }
    }
}
}  // namespace rscale
// RS-PURE-END

struct Target {
    std::uint32_t bp, bw, psm, w, h;
    std::uint32_t ah = 0;    // rows of its texture (h or more: see Slot)
    GLuint tex = 0;
    int slot = -1;           // g_slots entry it draws through, while that slot is still its own
    Span span;
    std::uint64_t dirty = 0; // rows of pages (bit i: page row i) holding a page where GL has pixels RAM lacks
    std::uint64_t cols[64] = {};  // per row of pages: those pages (bit j: page column j)
    std::uint64_t need = 0;  // rows of pages holding a page RAM changed since GL had it (sent before GL uses the target)
    std::uint64_t need_cols[64] = {};
    bool stale = false;      // new: filled from RAM by find_target
    char drew[96] = {};      // the last draw into it, for the CLUT stats line (PS2_P4_LEAN_DRAW: drew_raw until a log line asks)
    int drew_raw[8] = {};
    bool drew_lazy = false;
    std::uint32_t zbp = ~0u; // Z buffer last drawn with (depth lives with the target, as in vitaGL)
    std::uint64_t used = 0;
    std::uint64_t gpu_read_epoch = 0, gpu_write_epoch = 0;  // g_gpu_epoch when GL work last sampled / drew into tex (PS2_GPU_EPOCH_WAIT)
    std::uint32_t uid = 0;   // never reused: Setup::gpu_clut names the target holding kept CLUTs by it
    // PS2_RENDER_SCALE: the GL texture is gw x gh = (w x ah) * sk / 8; sk 8 (scaled false) is a normal target, gw == w, gh == ah.
    bool scaled = false;
    int sk = 8;
    std::uint32_t gw = 0, gh = 0;
};
// PS2_P4_LEAN_DRAW: the "last drawn" text is only formatted when a log line asks for it.
inline const char *drew_text(Target &t) {
    if (t.drew_lazy) {
        t.drew_lazy = false;
        std::snprintf(t.drew, sizeof t.drew, "%dx%d at %d,%d tme %d tbp %d psm %02X abe %d", t.drew_raw[0], t.drew_raw[1], t.drew_raw[2], t.drew_raw[3], t.drew_raw[4], t.drew_raw[5],
                      static_cast<unsigned>(t.drew_raw[6]), t.drew_raw[7]);
    }
    return t.drew;
}
std::uint32_t g_target_uids = 0;

// PS2_GPU_EPOCH_WAIT=1 (default off, timing-related): a CPU read or write of a target's texture memory
// waits for the GPU (glFinish) only if GL work that samples or draws into that texture was issued since
// the last glFinish. Every GL call that samples a target's texture or draws into it must call
// gpu_sampled / gpu_drew; a missed call is a race, so the list is: target_fbo, upload (staging draw),
// move_pages (both), copy_target, bind_texture (direct, remap, kept CLUT), present.
struct GpuNotes {
    std::uint64_t waits[2], wait_us[2], skipped[2];  // [0] upload, [1] download
    std::uint64_t fresh_in, fresh_out;               // fresh 8 x 8 blocks, and the uploads they went out as
} g_gpu_notes{}, g_gpu_notes_shown{};
bool gpu_epoch_wait() {
    static const bool on = [] {
        // Default ON since test 67: the stripes of tests 65/66 also showed with it OFF (test 66), so it is not their cause.
        // PS2_GPU_EPOCH_WAIT=0 turns it off; PS2_GS_DEBUG=1 samples every 32nd avoided download wait and checks it.
        const char *e = std::getenv("PS2_GPU_EPOCH_WAIT");
        return !(e && *e == '0');
    }();
    return on;
}
void gpu_sampled(Target &t) { t.gpu_read_epoch = g_gpu_epoch; }
void gpu_drew(Target &t) { t.gpu_write_epoch = g_gpu_epoch; }
// PS2_GPU_FENCE=1 (default off, needs tools/vitagl-fence.patch in libvitaGL and PS2_GPU_EPOCH_WAIT on): a CPU READ of a target
// waits for the one GXM scene that last drew into it (vitaGL's query_fence, written by the GPU when a scene's pixels are done)
// instead of for the whole queue (glFinish). The scene hook (vitaGL, kind 0) tells which framebuffer each scene draws into;
// the slot owner of that framebuffer gets the scene's fence value. A target with no known scene, or a wait over 2 s, falls
// back to glFinish. PS2_GS_DEBUG=1 re-checks every 32nd avoided wait (the caller of gpu_wait_for) with a real glFinish + re-hash.
namespace gpufence {
#ifdef __vita__
extern "C" uint32_t vglSceneFlush(void) __attribute__((weak));
std::unordered_map<std::uint32_t, std::uint32_t> g_scene;  // target uid -> fence value of the last scene that drew into it
bool on() {
    static const bool v = [] {
        const char *e = std::getenv("PS2_GPU_FENCE");
        return e && *e == '1' && vglSceneFlush;
    }();
    return v;
}
// true: the GPU is done with every scene that drew into t, without a glFinish
bool wait_scene(const Target &t) {
    const auto it = g_scene.find(t.uid);
    if (it == g_scene.end()) return false;
    const std::uint32_t v = it->second;
    volatile std::uint32_t *done = query_fence.address;
    if (static_cast<std::int32_t>(*done - v) >= 0) {
        ++gsdbg::c.fn_done;
        return true;
    }
    std::uint32_t cur = 0;
    glt::fence_kind(4);
    glt::sync([&] { cur = vglSceneFlush(); });  // ends the open scene (does not wait)
    if (static_cast<std::int32_t>(v - cur) > 0) return false;
    const std::uint64_t t0 = platform::clock_us();
    while (static_cast<std::int32_t>(*done - v) < 0) {
        if (platform::clock_us() - t0 > 2000000) return false;
        sceKernelDelayThread(20);
    }
    ++gsdbg::c.fn_scene;
    gsdbg::c.fn_us += platform::clock_us() - t0;
    return true;
}
#else
bool on() { return false; }
bool wait_scene(const Target &) { return false; }
#endif
}  // namespace gpufence
// The wait before the CPU reads (for_write false: GL writes must be done) or writes (GL reads and writes must be done) t.
bool g_wait_skipped = false;  // the last gpu_wait_for returned without waiting although the GPU was busy
void gpu_wait_for(const Target &t, bool cpu_writes, int who) {
    g_wait_skipped = false;
    if (gpu_epoch_wait() && t.gpu_write_epoch != g_gpu_epoch && (!cpu_writes || t.gpu_read_epoch != g_gpu_epoch)) {
        if (g_gpu_busy) ++g_gpu_notes.skipped[who], g_wait_skipped = true;
        return;
    }
    if (!cpu_writes && g_gpu_busy && gpufence::on()) {
        if (gpufence::wait_scene(t)) {
            g_wait_skipped = true;  // the check in the caller then does a real glFinish and compares
            return;
        }
        ++gsdbg::c.fn_fallback;
    }
    const std::uint64_t before = g_us.wait;
    const bool busy = g_gpu_busy;
    gpu_wait(cpu_writes);
    if (busy) {
        ++g_gpu_notes.waits[who];
        g_gpu_notes.wait_us[who] += g_us.wait - before;
    }
}

std::vector<std::unique_ptr<Target>> g_targets;

// PS2_RENDER_SCALE=<0.5..1.0> (default off; 1.0 is exactly the old behaviour): the full-frame 640-wide PSMCT32 colour
// targets at the bases of PS2_RENDER_SCALE_BP (default 6720) are drawn at k/8 of their size. Which targets qualify, what reads
// them and why, and every GL site: docs/RENDER_SCALE_NOTES.md. A target that something needs exact pixels from (index or
// 16-bit reads, CLUTs) goes back to full size for the rest of the run (demote_scale).
struct RenderScaleStats {
    std::uint64_t made, demoted, refused_made;                  // scaled targets created; given back; creations kept at 1.0
    std::uint64_t down_n, down_px, down_gpu;                    // RAM into a scaled target (resampled down): uploads, logical pixels, drawn from a staging texture
    std::uint64_t up_n, up_px;                                  // a scaled target into RAM (resampled up): downloads, logical pixels
    std::uint64_t moves_refused;                                // overlap page copies between a scaled and a full-size target (go through RAM)
    std::uint64_t batches, logical_px, shaded_px;               // GL draws into scaled targets; pixels they cover on the PS2 and as GL shades them
    std::uint64_t sampled_direct, sampled_copy, shown;          // draws sampling a scaled target's texture; copies of one; presents of one
} g_rs_stats{}, g_rs_shown{};
struct RenderScale {
    bool read = false;
    int k = 8;
    std::vector<std::uint32_t> bps;
    std::vector<std::uint64_t> refused;  // bp | bw << 16 | psm << 24: kept at 1.0 for the rest of the run
};
RenderScale g_rs;
void render_scale_read() {
    if (g_rs.read) return;
    g_rs.read = true;
    const char *e = std::getenv("PS2_RENDER_SCALE");
    if (!e || !*e) return;
    char *end = nullptr;
    const double v = std::strtod(e, &end);
    if (end == e || *end) {
        std::fprintf(stderr, "[hw] render scale: PS2_RENDER_SCALE=%s is not a number: off\n", e);
        return;
    }
    g_rs.k = rscale::snap(v);
    const char *b = std::getenv("PS2_RENDER_SCALE_BP");
    for (const char *q = (b && *b) ? b : "6720"; *q;) {
        char *z = nullptr;
        const unsigned long n = std::strtoul(q, &z, 10);
        if (z == q) { ++q; continue; }
        g_rs.bps.push_back(static_cast<std::uint32_t>(n));
        q = z;
    }
    std::fprintf(stderr, "[hw] render scale: PS2_RENDER_SCALE=%s -> %d/8 = %.3f (%s) for 640-wide PSMCT32 targets at bp", e, g_rs.k, g_rs.k / 8.0,
                 g_rs.k == 8 ? "off, as before" : "on");
    for (std::uint32_t n : g_rs.bps) std::fprintf(stderr, " %u", n);
    std::fprintf(stderr, "\n");
}
std::uint64_t rs_key(const Target &t) { return t.bp | static_cast<std::uint64_t>(t.bw) << 16 | static_cast<std::uint64_t>(t.psm) << 24; }
// The k a new target of this layout gets: 8 (full size) unless it is in the one class understood. Conservative: anything else is 8.
int scale_for(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t w, std::uint32_t ah) {
    render_scale_read();
    if (g_rs.k >= 8 || psm != PSMCT32 || bw != 10 || w != 640) return 8;
    if (std::find(g_rs.bps.begin(), g_rs.bps.end(), bp) == g_rs.bps.end()) {
        static std::vector<std::uint32_t> said;  // why "targets made 0": which 640-wide PSMCT32 bases were looked at and passed over
        if (said.size() < 12 && std::find(said.begin(), said.end(), bp) == said.end()) {
            said.push_back(bp);
            std::fprintf(stderr, "[hw] render scale: target bp %u bw %u h %u is 640 wide PSMCT32 but its base is not in PS2_RENDER_SCALE_BP: stays 1.0\n", bp, bw, ah);
        }
        return 8;
    }
    if (std::find(g_rs.refused.begin(), g_rs.refused.end(), bp | static_cast<std::uint64_t>(bw) << 16 | static_cast<std::uint64_t>(psm) << 24) != g_rs.refused.end()) {
        ++g_rs_stats.refused_made;
        return 8;
    }
    if (!rscale::fits(w, ah, g_rs.k)) return 8;
    return g_rs.k;
}
// The pixels of a draw / upload into target t, padded for GL pixels that straddle the edge of a logical box.
void read_copy_drawn(const void *t, int x0, int y0, int x1, int y1);
void rc_drawn(const Target &t, int x0, int y0, int x1, int y1) {
    if (t.scaled) {
        const int pad = (8 + t.sk - 1) / t.sk;
        x0 = std::max(0, x0 - pad), y0 = std::max(0, y0 - pad), x1 += pad, y1 += pad;
    }
    read_copy_drawn(&t, x0, y0, x1, y1);
}
void demote_scale(Target &t, const char *why);

// A CLUT left on the GPU (clut_on_gpu, test 25): GT4 draws a race's CLUTs with the GS and
// loads each right away; loading them on the CPU waited for the GPU every time (2,610 CLUT
// downloads in 30 s of a race, test 24). Kept, it is the 16 x 16 pixels at ox, oy of target
// t as GL drew them, and palette draws read it there. Anything that would change those
// pixels in GL (a draw, an upload, dropping t) first brings it to g_state.clut
// (materialize_clut), as does anything on the CPU that needs it.
struct GpuClut {
    bool on = false;
    Target *t = nullptr;
    std::uint32_t cbp = 0, ox = 0, oy = 0, id = 0;  // id: Setup::gpu_clut of draws reading it
} g_gpu_clut;
std::uint32_t g_gpu_clut_ids = 0;
enum ClutWhy { kClutReplaced, kClutPartial, kClutFormat, kClutSameTarget, kClutDrawnOver, kClutUploaded, kClutDropped, kClutSaved, kClutCount };
const char *const kClutName[kClutCount] = {"replaced by a CPU load", "a partial CPU load over it", "a draw in another format or filter",
                                           "a draw into its own target", "drawn over", "RAM sent over it", "its target dropped", "a save state"};
std::uint64_t g_clut_ram[kClutCount], g_clut_ram_shown[kClutCount];
enum ClutRefused { kRefusedTwo, kRefusedPlace, kRefusedNeed, kRefusedCount };
const char *const kRefusedName[kRefusedCount] = {"two targets drew there", "not 16 x 16 pixels of one 32-bit target", "RAM changed there"};
std::uint64_t g_clut_refused[kRefusedCount], g_clut_refused_shown[kRefusedCount];
void materialize_clut(int why);
// Whether pixels x0..x1, y0..y1 (exclusive ends) of the kept CLUT's target hold some of it.
bool clut_hits(int x0, int y0, int x1, int y1) {
    const int ox = static_cast<int>(g_gpu_clut.ox), oy = static_cast<int>(g_gpu_clut.oy);
    return x0 < ox + 16 && ox < x1 && y0 < oy + 16 && oy < y1;
}
// PS2_NO_GPU_CLUT=1 loads every CLUT on the CPU, as before test 25. Read at the first call:
// on the Vita, options.txt sets the environment after static init.
// PS2_NO_IN_PLACE=1: Z-format and PSMT8H textures are downloaded and decoded again (before test 30).
bool no_in_place() {
    static const bool v = std::getenv("PS2_NO_IN_PLACE") != nullptr;
    return v;
}

bool gpu_cluts_off() {
    static const bool v = std::getenv("PS2_NO_GPU_CLUT") != nullptr;
    return v;
}
// PS2_UPLOAD_TO_TARGET=1 (see upload_to_target): CPU writes over drawn pages go into the target's GL texture instead of reading it back.
bool upload_to_target_on() {
    static const bool on = [] {
        const char *e = std::getenv("PS2_UPLOAD_TO_TARGET");
        const bool b = e && *e && *e != '0';
        std::fprintf(stderr, "[hw] PS2_UPLOAD_TO_TARGET %s (CPU writes over drawn pages go into the target's texture, no read-back)\n", b ? "on" : "off");
        return b;
    }();
    return on;
}
// PS2_MOVE_NEED=1 (default off, needs PS2_UPLOAD_TO_TARGET): a GPU page move is allowed over pages of the old target that have a CPU write pending
// (fresh blocks) instead of reading the old target back (overlap downloads). Changes the GS memory hash (pages 217-223 of the capture), not the picture.
bool move_need_on() {
    static const bool on = [] {
        const char *e = std::getenv("PS2_MOVE_NEED");
        return upload_to_target_on() && e && *e && *e != '0';
    }();
    return on;
}
// PS2_NO_WRITE_SKIP=1: CPU writes download every page they touch, as before test 26.
bool no_write_skip() {
    static const bool v = std::getenv("PS2_NO_WRITE_SKIP") != nullptr;
    return v;
}
// PS2_NO_PAGE_MOVES=1: a target taking pages of another gets them through RAM, as before test 26.
bool no_page_moves() {
    static const bool v = std::getenv("PS2_NO_PAGE_MOVES") != nullptr;
    return v;
}

// Pages of a target by index (row of pages * pages per row + column), lo..hi inclusive.
struct Pages {
    std::uint32_t lo = 0, hi = ~0u;
};
constexpr Pages kAllPages{};

std::uint32_t pages_per_row(const Target &t) {
    std::uint32_t pw, ph;
    page_dims(t.psm, pw, ph);
    return std::max<std::uint32_t>(1, t.bw * 64 / pw);
}

// The pages of target t that hold any of GS memory bytes [first, end): page k of a target
// is bytes [bp * 256 + k * 8192, + 8192), whether or not bp starts a page of memory.
Pages pages_in(const Target &t, std::uint32_t first, std::uint32_t end) {
    const std::uint32_t base = t.bp * 256;
    first = std::max({first, t.span.first, base});
    end = std::min(end, t.span.end);
    if (first >= end) return {1, 0};
    return {(first - base) / kPage, (end - 1 - base) / kPage};
}

// The columns of row `row` that pages p cover.
std::uint64_t columns(Pages p, std::uint32_t row, std::uint32_t per_row) {
    if (p.lo > p.hi || row < p.lo / per_row || row > p.hi / per_row) return 0;
    const std::uint32_t c0 = row == p.lo / per_row ? p.lo % per_row : 0;
    const std::uint32_t c1 = std::min<std::uint32_t>(row == p.hi / per_row ? p.hi % per_row : per_row - 1, 63);
    if (c0 > c1) return 0;
    return (c1 == 63 ? ~0ull : (1ull << (c1 + 1)) - 1) & ~((1ull << c0) - 1);
}

bool dirty_in(const Target &t, Pages p) {
    if (!t.dirty || p.lo > p.hi) return false;
    const std::uint32_t per_row = pages_per_row(t);
    for (std::uint32_t r = p.lo / per_row; r <= std::min<std::uint32_t>(p.hi / per_row, 63); ++r)
        if ((t.dirty >> r & 1) && (t.cols[r] & columns(p, r, per_row))) return true;
    return false;
}

// Blocks (256 bytes) a CPU write replaced whole on pages a target holds drawing on (test 40):
// RAM has them and GL does not; the page's other blocks stay GL's. Saves reading the page
// back before the write: in the showroom GT4 sends 6 KB of texture each frame into a page of
// a 640 x 224 effect buffer (test 39: about 940 downloads in 30 s, 8 s of the render thread),
// and then reads them as a texture, which RAM now answers. Only 32-bit colour targets that
// start on a page. g_fresh[page of memory] bit b: block b. PS2_NO_FRESH=1: download as before.
std::vector<std::uint32_t> g_fresh(kPages);
std::uint32_t g_fresh_pages = 0;  // pages with any fresh block
bool no_fresh() {
    static const bool off = std::getenv("PS2_NO_FRESH") != nullptr;
    return off;
}
// Targets whose pages are 64 x 32 pixels of 4 bytes (the formats fresh blocks are sent to).
bool fresh_kind(std::uint32_t psm) { return psm == PSMCT32 || psm == PSMCT24 || psm == PSMZ32 || psm == PSMZ24; }
void clear_fresh(std::uint32_t p) {
    if (p < kPages && g_fresh[p]) {
        g_fresh[p] = 0;
        --g_fresh_pages;
    }
}

// Memory page p as a page of t holding GL drawing: its row and column.
bool page_dirty(const Target &t, std::uint32_t p, std::uint32_t &row, std::uint32_t &col) {
    if (t.bp % 32 || p < t.bp / 32) return false;
    const std::uint32_t k = p - t.bp / 32, per_row = pages_per_row(t);
    row = k / per_row;
    col = k % per_row;
    return row < 64 && col < 64 && (t.dirty >> row & 1) && (t.cols[row] >> col & 1);
}

// The blocks of memory page p among bytes [first, end).
std::uint32_t block_mask(std::uint32_t p, std::uint32_t first, std::uint32_t end) {
    const std::uint32_t a = std::max(first, p * kPage), z = std::min(end, (p + 1) * kPage);
    if (a >= z) return 0;
    const std::uint32_t b0 = (a - p * kPage) / 256, b1 = (z - 1 - p * kPage) / 256;
    return (b1 >= 31 ? ~0u : (1u << (b1 + 1)) - 1) & ~((1u << b0) - 1);
}

// Every byte of [first, end) on t's drawn pages is in fresh blocks: RAM has it, no download.
bool fresh_covers(const Target &t, std::uint32_t first, std::uint32_t end) {
    if (!g_fresh_pages || first >= end) return false;
    bool any = false;
    for (std::uint32_t p = first / kPage; p <= (end - 1) / kPage && p < kPages; ++p) {
        std::uint32_t r, c;
        if (!page_dirty(t, p, r, c)) continue;
        if (block_mask(p, first, end) & ~g_fresh[p]) return false;
        any = true;
    }
    return any;
}

// The same for the pixels x0..x0 + w, y0..y0 + h of a buffer (a texture's region), block by
// block: spans are whole pages, and a small texture GT4 just sent lies in a few blocks.
bool fresh_covers(const Target &t, std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t x0, std::uint32_t y0, std::uint32_t w,
                  std::uint32_t h) {
    if (!g_fresh_pages || !w || !h) return false;
    std::uint32_t bx = 8, by = 8;  // block size in pixels
    switch (psm) {
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: bx = 16; break;
    case PSMT8: bx = by = 16; break;
    case PSMT4: bx = 32, by = 16; break;
    default: break;
    }
    if (((w + bx - 1) / bx + 1) * ((h + by - 1) / by + 1) > 256) return false;
    bool any = false;
    for (std::uint32_t y = y0 - y0 % by; y < y0 + h; y += by)
        for (std::uint32_t x = x0 - x0 % bx; x < x0 + w; x += bx) {
            const std::uint32_t a = pixel_address(psm, bp, bw, x, y), p = a / kPage;
            std::uint32_t r, c;
            if (p >= kPages || !page_dirty(t, p, r, c)) continue;
            if (!(g_fresh[p] >> ((a % kPage) / 256) & 1)) return false;
            any = true;
        }
    return any;
}

// Any fresh block among [first, end) on t's drawn pages (GL's copy of those bytes is old).
bool fresh_in(const Target &t, std::uint32_t first, std::uint32_t end) {
    if (!g_fresh_pages || first >= end) return false;
    for (std::uint32_t p = first / kPage; p <= (end - 1) / kPage && p < kPages; ++p) {
        std::uint32_t r, c;
        if (page_dirty(t, p, r, c) && (block_mask(p, first, end) & g_fresh[p])) return true;
    }
    return false;
}

// A draw changed pixels x0..x1, y0..y1 (inclusive) of t in GL.
void mark_dirty(Target &t, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
    std::uint32_t pw, ph;
    page_dims(t.psm, pw, ph);
    const std::uint32_t per_row = pages_per_row(t);
    const std::uint32_t c0 = std::min<std::uint32_t>(x0 / pw, 63), c1 = std::min<std::uint32_t>({x1 / pw, per_row - 1, 63});
    if (c0 > c1) return;
    const std::uint64_t mask = (c1 == 63 ? ~0ull : (1ull << (c1 + 1)) - 1) & ~((1ull << c0) - 1);
    for (std::uint32_t r = y0 / ph; r <= y1 / ph && r < 64; ++r) {
        t.cols[r] |= mask;
        t.dirty |= 1ull << r;
    }
}
std::vector<std::uint32_t> g_pixels;
std::uint64_t g_texture_why[13][64];  // texture downloads: why not sampled in place, by texture format
// Targets that took over pages of another (which went to RAM and stale), for the stats line.
struct Overlap {
    std::uint32_t bp, bw, psm, h, obp, obw, opsm, oh;
    std::uint64_t n;
};
std::vector<Overlap> g_overlaps;
// Batches that read their own frame, for the stats line: by blend equation (a b c d, 3 = not
// blended), with why (partial FBMSK, blend, PABE, DATE only) in the top bits.
std::atomic<std::uint64_t> g_draw_stats_skipped{0};  // PS2_DRAW_STATS_EVERY
std::unordered_map<std::uint32_t, std::uint64_t> g_fetch_why;
// Partial FBMSK values (psm in the top bits) and CLUT reads that had to wait for a target,
// by what was last drawn into that target, for the stats lines.
std::unordered_map<std::uint64_t, std::uint64_t> g_partial_masks;
std::unordered_map<std::string, std::uint64_t> g_partial_draws;  // what the partial-mask batches draw
std::unordered_map<std::string, std::uint64_t> g_clut_from;
// Measuring switches (PS2_GL_FLAT, PS2_SKIP_FBP, PS2_SKIP_ALL, and the PS2_BENCH timetable below): the picture is wrong on purpose.
bool g_flat = false, g_skip_all = false, g_no_remap4 = false;
std::vector<std::uint32_t> g_skip;  // frame-buffer bases whose draws are dropped
// Experiments (options file / PS2_BENCH steps): palette textures without bilinear (PS2_NEAREST_PAL, step nearest=1), draws
// into a base with a given width dropped (PS2_SKIP_FB=6720:2+..., step skipfb=...), race effect buffers dropped (PS2_FAST_RACE=0 / step fast=0).
bool g_nearest_pal = false, g_fast_race = true, g_pal_cpu = false, g_no_effect_up = false;  // g_no_effect_up: PS2_NO_EFFECT_UPLOAD / step noup  // g_pal_cpu: PS2_PAL_CPU / step palcpu=1, see bind_texture
std::vector<std::pair<std::uint32_t, std::uint32_t>> g_skip_fb;
void set_skip_fb(const char *e) {
    g_skip_fb.clear();
    for (const char *q = e; *q;) {
        char *end;
        const unsigned long a = std::strtoul(q, &end, 10);
        if (*end != ':') break;
        const unsigned long w = std::strtoul(end + 1, &end, 10);
        g_skip_fb.emplace_back(static_cast<std::uint32_t>(a), static_cast<std::uint32_t>(w));
        if (*end != '+') break;
        q = end + 1;
    }
}
std::unordered_map<std::string, std::uint64_t> g_write_from, g_move_from, g_texdown_from, g_texcombo;  // ... and why textures download
const char *const kWhyNotShort[13] = {"format", "16-bit", "width", "below", "mid-row", "past end", "?", "T8 region repeat", "zswap filtered", "T8 below",
                                      "T8 mid-page", "T8 past target", "T8 second target"};  // why CPU writes download; which targets hand pages over
char g_write_desc[96];  // the image transfer before_write is handling
struct DecodeCount {
    std::uint64_t n, us;
};
std::unordered_map<std::uint64_t, DecodeCount> g_decoded;  // texture decodes by tbp, psm, size, first time

struct TexKey {
    std::uint32_t tbp, tbw, psm, tw, th, cpsm, csa, clut, ta0, ta1, aem;
    std::uint32_t x0, y0, x1, y1;  // the texels kept (all but a region clamp's are never read)
    std::uint32_t indices;         // 1: the texture holds CLUT indices (red), looked up on the GPU
    bool operator==(const TexKey &o) const { return std::memcmp(this, &o, sizeof o) == 0; }
};
struct TexHash {
    std::size_t operator()(const TexKey &k) const {
        std::uint64_t h = 1469598103934665603ull;
        const auto *p = reinterpret_cast<const std::uint8_t *>(&k);
        for (std::size_t i = 0; i < sizeof k; ++i) h = (h ^ p[i]) * 1099511628211ull;
        return static_cast<std::size_t>(h);
    }
};
struct Texture {
    GLuint tex = 0;
    Span span;
    std::uint32_t stamp = 0, texels = 0;
    std::uint16_t iw = 0, ih = 0;  // size given to the GL texture (PS2_TEX_SUBIMAGE)
    bool fingerprinted = false;
    std::uint64_t fingerprint = 0;  // of the span's bytes when decoded
    std::uint64_t dbg_hash = 0;     // PS2_GS_DEBUG: hash of the pixels uploaded
    std::uint64_t used = 0;
};
std::unordered_map<TexKey, Texture, TexHash> g_textures;
std::uint64_t g_use_clock = 0, g_texture_texels = 0;

// vitaGL frees GPU memory a few frames after a delete, so the renderer keeps targets and
// textures for reuse up to these sizes rather than making and dropping them as needed.
constexpr std::uint64_t kTargetPixels = 8u << 20, kTextureTexels = 8u << 20;
#ifndef PS2_TEXTURE_ENTRIES
#define PS2_TEXTURE_ENTRIES 768
#endif
constexpr std::size_t kTextureEntries = PS2_TEXTURE_ENTRIES;

// vitaGL gives each framebuffer its own GXM render target the first time it is drawn into,
// and the Vita has only a few dozen (SCE_GXM_ERROR_OUT_OF_RENDER_TARGETS, then a crash in
// sceGxmBeginScene); a deleted or resized one comes back only when vitaGL's garbage collector
// runs, 4 presented frames later. GT4 uses more targets than that. So a target is only a
// texture (rows rounded up to a power of two, so that targets of one width share sizes), and
// framebuffers are slots lent to the targets being drawn into: up to kSlots of them, a target
// keeping its slot until a target of the same size needs one and none is free. Each slot has
// its own depth buffer (vitaGL keeps depth with the framebuffer, not the renderbuffer), so a
// target that lost its slot starts with cleared depth when it gets one again; its pixels stay.
// Every GXM render target that may exist, deleted ones included, is counted against
// kRenderTargets (vitaGL itself plans on 47 for framebuffers); past that a draw is skipped.
// depth_on: this lend has a depth buffer. Each GXM scene on the Vita (one per switch of
// framebuffer) loads and stores a framebuffer's depth and stencil whole, 5 bytes a pixel
// against 4 for the colour, and most of GT4's targets (effect buffers, the menus) never test
// or write depth. A lend starts without one (vitaGL patch: no depth surface in the scene)
// and gets it, cleared, at its first pass that needs it (depth_on()). PS2_DEPTH_ALWAYS=1: as
// before, every lend with depth from the start.
struct Slot {
    GLuint fbo = 0, depth = 0;
    GLuint attached = 0;  // PS2_DEPTH_PER_ZBP: the renderbuffer in the fbo's depth attachment (depth, or a g_zdepth one)
    std::uint32_t w = 0, h = 0;
    const Target *owner = nullptr;
    std::uint64_t used = 0;
    bool depth_on = true;
};
bool depth_always() {
    static const bool on = [] {
        const char *e = std::getenv("PS2_DEPTH_ALWAYS");
        return e && *e && *e != '0';
    }();
    return on;
}
GLuint g_last_fbo = 0;  // the framebuffer the last draw or page move went to (fb_switches)

// GPU time per scene (Vita; tools/vitagl-scene-hook.patch). vitaGL tells us when each GXM scene
// begins (with its framebuffer) and is submitted; the GPU writes query_fence when the scene's
// pixels are done, and a low-priority thread notes the time of each new value. A scene's GPU time
// is its completion minus the later of the previous completion and its own submission, so idle
// gaps are not counted. It answers what tests 41-48 could not: which targets the GPU spends its
// time on. Only logging; PS2_NO_GPU_TIMES=1 turns it off.
#ifdef __vita__
void fence_scene_began(std::uint32_t fb, std::uint32_t value);  // PS2_GPU_FENCE, defined after g_slots
#endif
namespace gpu_time {
#ifdef __vita__
constexpr std::uint32_t kRing = 8192;
struct Scene {
    std::uint32_t value = 0;
    std::uint64_t key = 0, sent = 0;
};
Scene g_scene[kRing];                      // render thread only
std::atomic<std::uint64_t> g_done[kRing];  // poll thread: microseconds when the GPU wrote value v (v % kRing)
std::atomic<std::uint32_t> g_seen{0};      // poll thread: the last value seen
std::unordered_map<GLuint, std::uint64_t> g_fb_key;  // framebuffer -> its target (bp, bw, psm, h)
std::uint32_t g_accounted = 0;
std::uint64_t g_prev_done = 0;
bool g_on = false;
constexpr std::uint64_t kDisplay = ~0ull, kOther = ~1ull;
struct Sum {
    std::uint64_t n = 0, us = 0;
};
std::unordered_map<std::uint64_t, Sum> g_sum;
std::uint64_t g_lost = 0;

void hook(int kind, std::uint32_t value, std::uint32_t fb) {
    Scene &s = g_scene[value % kRing];
    if (kind == 0) {
        const auto it = fb ? g_fb_key.find(fb) : g_fb_key.end();
        s.value = value, s.sent = 0;
        s.key = !fb ? kDisplay : it == g_fb_key.end() ? kOther : it->second;
        if (fb && gpufence::on()) fence_scene_began(fb, value);
    } else if (s.value == value) {
        s.sent = platform::clock_us();
    }
}
int poll(SceSize, void *) {
    std::uint32_t last = *query_fence.address;
    g_seen.store(last, std::memory_order_release);
    for (;;) {
        const std::uint32_t v = *static_cast<volatile std::uint32_t *>(query_fence.address);
        if (v != last) {
            const std::uint64_t t = platform::clock_us();
            const std::uint32_t n = std::min<std::uint32_t>(v - last, kRing);
            for (std::uint32_t i = 0; i < n; ++i) g_done[(v - i) % kRing].store(t, std::memory_order_relaxed);
            last = v;
            g_seen.store(v, std::memory_order_release);
        }
        sceKernelDelayThread(100);
    }
    return 0;
}
void start() {
    if (std::getenv("PS2_NO_GPU_TIMES")) {
        if (gpufence::on()) vgl_scene_hook = hook;  // the fence only needs the scene-begin notices
        return;
    }
    const SceUID th = sceKernelCreateThread("gt4_gpu_times", poll, 191, 0x2000, 0, 0, nullptr);
    if (th < 0 || sceKernelStartThread(th, 0, nullptr) < 0) {
        std::fprintf(stderr, "[hw] GPU times: no poll thread (0x%08X)\n", static_cast<unsigned>(th));
        return;
    }
    g_accounted = *query_fence.address;
    vgl_scene_hook = hook;
    g_on = true;
}
#endif
// The target a framebuffer draws, for the GPU time line (called where hw.cpp binds one).
void label(GLuint fbo, std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t h, int k = 8) {
#ifdef __vita__
    if (g_on) g_fb_key[fbo] = std::uint64_t{bp} | std::uint64_t{bw} << 16 | std::uint64_t{psm} << 24 | std::uint64_t{h} << 32 | (k != 8 ? std::uint64_t(k) << 56 : 0);
#else
    (void)fbo, (void)bp, (void)bw, (void)psm, (void)h, (void)k;
#endif
}
void report() {
#ifdef __vita__
    if (!g_on) return;
    static std::mutex one_at_a_time;  // stats() is called from more than one place
    const std::lock_guard<std::mutex> lock(one_at_a_time);
    const std::uint32_t seen = g_seen.load(std::memory_order_acquire);
    std::uint64_t busy = 0;
    for (std::uint32_t v = g_accounted + 1; static_cast<std::int32_t>(seen - v) >= 0; ++v) {
        const Scene &s = g_scene[v % kRing];
        const std::uint64_t done = g_done[v % kRing].load(std::memory_order_relaxed);
        if (s.value != v || !s.sent) {
            ++g_lost;
            g_prev_done = std::max(g_prev_done, done);
            continue;
        }
        const std::uint64_t from = std::max(g_prev_done, s.sent);
        const std::uint64_t us = done > from ? done - from : 0;
        Sum &sum = g_sum[s.key];
        ++sum.n, sum.us += us, busy += us;
        g_prev_done = std::max(g_prev_done, done);
    }
    g_accounted = seen;
    std::vector<std::pair<std::uint64_t, Sum>> all(g_sum.begin(), g_sum.end());
    std::sort(all.begin(), all.end(), [](const auto &a, const auto &b) { return a.second.us > b.second.us; });
    std::string line;
    char one[160];
    std::uint64_t scenes = 0;
    for (const auto &e : all) scenes += e.second.n;
    for (std::size_t i = 0; i < all.size() && i < 10; ++i) {
        const std::uint64_t k = all[i].first;
        const Sum &m = all[i].second;
        if (k == kDisplay) std::snprintf(one, sizeof one, "; display: %llu scenes %.0f ms", static_cast<unsigned long long>(m.n), m.us / 1e3);
        else if (k == kOther) std::snprintf(one, sizeof one, "; other framebuffers: %llu scenes %.0f ms", static_cast<unsigned long long>(m.n), m.us / 1e3);
        else
            std::snprintf(one, sizeof one, "; bp %u bw %u psm %02X h %u%s: %llu scenes %.0f ms", static_cast<unsigned>(k & 0xFFFF), static_cast<unsigned>(k >> 16 & 0xFF),
                          static_cast<unsigned>(k >> 24 & 0xFF), static_cast<unsigned>(k >> 32 & 0xFFFF), k >> 56 ? " (scaled)" : "", static_cast<unsigned long long>(m.n), m.us / 1e3);
        line += one;
    }
    std::fprintf(stderr, "[hw] GPU time since last (from the GPU's own scene-done writes): busy %.0f ms in %llu scenes, %llu not timed%s\n", busy / 1e3,
                 static_cast<unsigned long long>(scenes), static_cast<unsigned long long>(g_lost), line.c_str());
    {
        // Render scale: the scenes of scaled targets, and of the same targets' base at full size (a demoted or refused one), apart.
        std::uint64_t sn = 0, sus = 0;
        for (const auto &e : all)
            if (e.first != kDisplay && e.first != kOther && (e.first >> 56)) sn += e.second.n, sus += e.second.us;
        if (sn) std::fprintf(stderr, "[hw] render scale GPU time since last: scaled targets %llu scenes %.0f ms (%.1f ms a scene)\n", static_cast<unsigned long long>(sn), sus / 1e3, sus / 1e3 / static_cast<double>(sn));
    }
    g_sum.clear();
    g_lost = 0;
#endif
}
}  // namespace gpu_time
std::vector<Slot> g_slots;
#ifdef __vita__
// A scene begins on framebuffer fb and ends with fence value `value`: the slot's owner target is drawn into by it.
void fence_scene_began(std::uint32_t fb, std::uint32_t value) {
    for (const Slot &l : g_slots)
        if (l.fbo == fb) {
            if (l.owner) gpufence::g_scene[l.owner->uid] = value;
            return;
        }
}
#endif
constexpr std::size_t kRenderTargets = 40, kSlots = 32;
// Framebuffers deleted or resized during each of the last presented frames.
constexpr int kDeletedFrames = 6;
std::uint32_t g_deleted[kDeletedFrames] = {};
int g_deleted_at = 0;
std::uint64_t g_lent = 0, g_starved = 0, g_resized = 0;
#ifndef __vita__
GLuint g_read_fbo = 0;  // for glReadPixels of a target (Linux only: the Vita reads the texture)
#endif

// Copies of a target, drawn on the GPU: 0 for destination reads, 1 for sampling the target
// drawn into. They only grow, and keep the target's layout (pixel x, y at x, y).
GLuint g_scratch[2], g_scratch_fbo[2];

// What g_scratch[0] holds for draws that read the frame they draw into: target `of`,
// pixels x0..x1, y0..y1 (exclusive ends) as they were, and the areas drawn since. A later
// draw reading only pixels nothing touched since uses it again: each copy makes vitaGL
// switch render targets, which waits for the GPU.
struct ReadCopy {
    const void *of = nullptr;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    int n = 0;
    int drawn[32][4];
} g_read_copy;
void read_copy_drawn(const void *t, int x0, int y0, int x1, int y1) {
    ReadCopy &c = g_read_copy;
    if (c.of != t) return;
    if (c.n == 32) {
        c.of = nullptr;
        return;
    }
    int *d = c.drawn[c.n++];
    d[0] = x0, d[1] = y0, d[2] = x1, d[3] = y1;
}
std::uint32_t g_scratch_w[2], g_scratch_h[2];

// ---------------------------------------------------------------- draw state

struct Setup {
    std::uint32_t kind;  // 0 points, 1 lines, 2 triangles
    std::uint32_t tme, fge, abe, fst;
    std::uint32_t fbp, fbw, fpsm, fbmsk;
    std::uint32_t zbp, zpsm, zmsk;
    std::uint32_t ate, atst, aref, afail, date, datm, zte, ztst;
    std::uint32_t a, b, c, d, fix;
    std::uint32_t pabe, colclamp, fba;
    std::uint32_t scax0, scax1, scay0, scay1;
    std::uint32_t tbp, tbw, tpsm, tw, th, tcc, tfx, cpsm, csa, bilinear;
    std::uint32_t wms, wmt, minu, maxu, minv, maxv;
    std::uint32_t ta0, ta1, aem, fogcol, clut;
    // The uid of the target holding its kept CLUTs, or 0. Each vertex carries where its CLUT
    // lies there (GLVertex::f, see pal_colour), so draws reading different CLUTs of one target share a batch
    // (test 27: GT4 draws a race's 8-pixel strips each with its own CLUT, 8 to a 64 x 32 block).
    std::uint32_t gpu_clut;
    // PS2_PAL_VTX: 1 = this draw's palette is a row of g_palettes that every vertex names in its fog slot (GLVertex::f), so draws with
    // different CLUTs share a batch and a CLUT load no longer ends it. clut is then 0 (and csa 0 for 8-bit indices).
    std::uint32_t palv;
    // Not 0 (a fingerprint of Batch::lut, low bit set): the race colour filter's lookup, see filter_draw.
    std::uint32_t lut;
    // PS2_TEX_ATLAS: not 0 = the texture is a slot of atlas page (atlas - 1); tbp/tbw/tw/th/wms/wmt/min/max are zeroed so that draws of different textures share a batch
    // (every vertex carries its texel position in the page). See atlas_try.
    std::uint32_t atlas;
};

struct GLVertex {
    float x, y, z;
    std::uint8_t r, g, b, a;
    float s, t, q, f;
    float atl_a = 0, atl_b = 0, atl_c = 0, atl_d = 0;  // PS2_TEX_ATLAS (attribute 3): slot origin ax + 1024 * ay; region size kw + 512 * kh + 262144 * (wms + 2 * wmt); region origin x0 + 1024 * y0; s, t scale tw + 2048 * th
};

struct Batch {
    bool open = false;
    Setup s{};
    std::vector<GLVertex> v;
    float minx = 0, miny = 0, maxx = 0, maxy = 0;
    std::uint32_t palbase = 0;    // with Setup::palv: the first row of the group of kPalvGroup rows the vertices name (fog slot = fog + 256 * (row - palbase))
    std::uint32_t lut[256] = {};  // with Setup::lut: the CLUT each channel is looked up in
} g_batch;

// Batch break statistics (PS2_BATCH_STATS, default on while stats are on: only counters): why each batch ended.
enum BrkWhy { kBrkOther, kBrkSetup, kBrkFilter, kBrkReadTransfer, kBrkReadClut, kBrkReadDisplay, kBrkReadAll, kBrkReadWrite, kBrkReadTexture, kBrkReadOverlap,
              kBrkReadGrow, kBrkReadEvict, kBrkReadCpuDraw, kBrkClutGpu, kBrkClutHit, kBrkPalGroup, kBrkUpload, kBrkPresent, kBrkCount };
const char *const kBrkName[kBrkCount] = {"other", "state change", "colour filter", "CPU read: transfer", "CPU read: CLUT load", "CPU read: display", "CPU read: all memory",
                                         "CPU read: before write", "CPU read: texture", "CPU read: overlap", "CPU read: grow", "CPU read: evict", "CPU read: CPU draw",
                                         "CLUT from target (batch reads CPU CLUT)", "CLUT load over the batch's own target", "palette row group full", "image upload", "present"};
struct BrkStats {
    std::uint64_t n[kBrkCount] = {};
    std::uint64_t verts[kBrkCount] = {};
    std::map<std::uint32_t, std::uint64_t> diff;  // for kBrkSetup: set of differing groups
    std::uint64_t mp_atst = 0, mp_twice = 0, mp_alpha = 0, mp_depth = 0, mp_fetch = 0;
    std::uint64_t seq_same = 0, seq_aba = 0, seq_recent8 = 0, seq_new = 0;  // texture key of the draw that broke the batch vs the batches before
    std::uint64_t atl_pair[4] = {};  // state-change breaks by (old batch atlas, new draw atlas)
    std::map<std::uint32_t, std::uint64_t> plain_kind;  // breaks to a draw that is not an atlas draw, by its texture kind
    std::uint64_t atlas_only = 0;  // breaks whose only differences are tex addr/size and CLUT (an atlas alone would remove them)
} g_brk;
int g_brk_next = kBrkOther;
std::uint32_t g_brk_diff = 0;
enum { kDfTexAddr = 1, kDfClut = 2, kDfTexParam = 4, kDfBlend = 8, kDfAlphaTest = 16, kDfDepth = 32, kDfFrame = 64, kDfScissor = 128, kDfPrim = 256, kDfFilter = 512,
       kDfTfx = 1024, kDfBilinear = 2048, kDfWrap = 4096, kDfTexA = 8192 };
const char *const kDfName[14] = {"tex addr/size", "CLUT", "tex params(fog col)", "blend", "alpha test/DATE", "depth", "frame", "scissor", "prim attrs", "filter lut",
                                 "tfx/tcc", "bilinear", "wrap/clamp", "TEXA/AEM"};
std::uint32_t setup_diff(const Setup &a, const Setup &b) {
    std::uint32_t m = 0;
#define NE(f) (a.f != b.f)
    if (NE(tbp) || NE(tbw) || NE(tpsm) || NE(tw) || NE(th) || NE(atlas)) m |= kDfTexAddr;
    if (NE(csa) || NE(clut) || NE(cpsm) || NE(gpu_clut)) m |= kDfClut;
    if (NE(lut)) m |= kDfFilter;
    if (NE(tcc) || NE(tfx)) m |= kDfTfx;
    if (NE(bilinear)) m |= kDfBilinear;
    if (NE(wms) || NE(wmt) || NE(minu) || NE(maxu) || NE(minv) || NE(maxv)) m |= kDfWrap;
    if (NE(ta0) || NE(ta1) || NE(aem)) m |= kDfTexA;
    if (NE(fogcol)) m |= kDfTexParam;
    if (NE(abe) || NE(a) || NE(b) || NE(c) || NE(d) || NE(fix) || NE(pabe) || NE(colclamp) || NE(fba)) m |= kDfBlend;
    if (NE(ate) || NE(atst) || NE(aref) || NE(afail) || NE(date) || NE(datm)) m |= kDfAlphaTest;
    if (NE(zbp) || NE(zpsm) || NE(zmsk) || NE(zte) || NE(ztst)) m |= kDfDepth;
    if (NE(fbp) || NE(fbw) || NE(fpsm) || NE(fbmsk)) m |= kDfFrame;
    if (NE(scax0) || NE(scax1) || NE(scay0) || NE(scay1)) m |= kDfScissor;
    if (NE(kind) || NE(tme) || NE(fge) || NE(fst)) m |= kDfPrim;
#undef NE
    return m;
}
inline std::uint64_t tex_key(const Setup &s) { return s.tme ? (std::uint64_t{s.tbp} << 32 | s.tpsm << 16 | s.tw << 8 | s.th) + 1 : 0; }
inline void brk_setup(const Setup &a, const Setup &b) {
    g_brk_next = kBrkSetup;
    g_brk_diff = setup_diff(a, b);
    static std::uint64_t ring[8] = {};
    static unsigned rn = 0;
    const std::uint64_t ka = tex_key(a), kb = tex_key(b);
    if (!rn || ring[(rn - 1) & 7] != ka) ring[rn++ & 7] = ka;
    if (kb == ka) ++g_brk.seq_same;
    else if (rn >= 2 && ring[(rn - 2) & 7] == kb) ++g_brk.seq_aba;
    else {
        bool r = false;
        for (unsigned i = 0; i < 8 && i < rn; ++i) r = r || ring[(rn - 1 - i) & 7] == kb;
        ++(r ? g_brk.seq_recent8 : g_brk.seq_new);
    }
    if (g_brk_diff && !(g_brk_diff & ~(kDfTexAddr | kDfClut))) ++g_brk.atlas_only;
    ++g_brk.atl_pair[(a.atlas ? 2 : 0) + (b.atlas ? 1 : 0)];
    if (!b.atlas) ++g_brk.plain_kind[b.tme | b.tpsm << 1 | (b.tw > 8 || b.th > 8 ? 1u : 0u) << 9 | b.palv << 10 | b.bilinear << 11 | std::min(b.wms, 3u) << 12 | std::min(b.wmt, 3u) << 14 | (b.gpu_clut ? 1u : 0u) << 16 | (b.lut ? 1u : 0u) << 17 | b.fst << 18];
}
void note_program_pixels(std::uint32_t bits, const Batch &b, GLenum mode);

std::uint32_t g_generation = ~0u;
Setup g_setup{};
// PS2_FAST_GIF (gs.cpp): g_setup_serial counts the values g_setup took (update_setup); a batch opened
// by draw() remembers the one it copied (0: unknown), so draw() can tell "same Setup" without memcmp.
std::uint32_t g_setup_serial = 1, g_batch_serial = 0;
std::uint64_t g_native_strips_calls = 0;  // draw_strips calls that drew (Track A step 2)
float g_ofx = 0, g_ofy = 0;
bool g_iip = true, g_valid = false;
double g_zscale = 1.0;
std::uint32_t g_zmax = 0xFFFFFFFFu;

std::uint32_t z_max(std::uint32_t zpsm) {
    switch (zpsm) {
    case PSMZ24: return 0xFFFFFFu;
    case PSMZ16: case PSMZ16S: return 0xFFFFu;
    default: return 0xFFFFFFFFu;
    }
}

// PS2_TEX_ATLAS=1 (default off): small indexed textures live in shared atlas pages, see atlas_try.
bool atlas_on() {
    static const bool on = [] {
        const char *e = std::getenv("PS2_TEX_ATLAS");
        const bool b = e && *e && *e != '0';
        std::fprintf(stderr, "[hw] PS2_TEX_ATLAS %s (small indexed textures share atlas pages: texture changes do not end batches; needs PS2_PAL_VTX)\n", b ? "on" : "off");
        return b;
    }();
    return on;
}

// PS2_PAL_VTX=1 (default off): see Setup::palv.
bool pal_vtx_on() {
    static const bool on = [] {
        const char *e = std::getenv("PS2_PAL_VTX");
        const bool b = e && *e && *e != '0';
        std::fprintf(stderr, "[hw] PS2_PAL_VTX %s (palette row per vertex: CLUT changes do not end batches)\n", b ? "on" : "off");
        return b;
    }();
    return on;
}

std::uint32_t clut_hash_compute(std::uint32_t psm, std::uint32_t csa) {
    const bool eight = psm == PSMT8 || psm == PSMT8H;
    const std::uint32_t first = eight ? 0u : (csa & 15u) * 16u, count = eight ? 256u : 16u;
    std::uint32_t h = 2166136261u;
    for (std::uint32_t i = 0; i < count; ++i) h = (h ^ g_state.clut[(first + i) & 511u]) * 16777619u;
    return h;
}

// Track A step 3 (PS2_STATE_CACHE=1, default off): the hash of the CLUT a Setup reads, remembered per
// (8-bit or 4-bit, csa) until g_state.clut changes (g_clut_stamp), so a new Setup for the same palette does not
// rescan 16 or 256 entries. Every 256th hit is recomputed and compared; a difference is logged and counted.
std::uint32_t clut_hash(std::uint32_t psm, std::uint32_t csa) {
    static const bool on = [] {
        const char *e = std::getenv("PS2_STATE_CACHE");
        const bool b = e && *e && *e != '0';
        std::fprintf(stderr, "[hw] PS2_STATE_CACHE %s (CLUT hash memo per stamp)\n", b ? "on" : "off");
        return b;
    }();
    if (!on) return clut_hash_compute(psm, csa);
    struct Memo {
        std::uint32_t stamp = 0, hash = 0;
    };
    static Memo memo[2][16];
    static std::uint64_t hits = 0, misses = 0, bad = 0;
    const bool eight = psm == PSMT8 || psm == PSMT8H;
    Memo &m = memo[eight ? 1 : 0][eight ? 0 : (csa & 15u)];
    if (m.stamp == g_clut_stamp) {
        ++hits;
        ++gsdbg::c.sc_hits;
        if (hits % 256 == 0) {
            const std::uint32_t h = clut_hash_compute(psm, csa);
            if (h != m.hash) {
                ++bad;
                ++gsdbg::c.sc_bad;
                std::fprintf(stderr, "[hw] PS2_STATE_CACHE MISMATCH stamp %u psm %02X csa %u (%llu so far)\n", g_clut_stamp, psm, csa, static_cast<unsigned long long>(bad));
                m.hash = h;
            }
            if (hits % (256 * 400) == 0)
                std::fprintf(stderr, "[hw] PS2_STATE_CACHE %llu hits, %llu misses, %llu mismatches\n", static_cast<unsigned long long>(hits), static_cast<unsigned long long>(misses),
                             static_cast<unsigned long long>(bad));
            return h;
        }
        return m.hash;
    }
    ++misses;
    ++gsdbg::c.sc_misses;
    m.hash = clut_hash_compute(psm, csa);
    m.stamp = g_clut_stamp;
    return m.hash;
}

Setup make_setup(const State &st) {
    Setup s{};
    std::uint64_t attr = st.prim;
    if (!(st.prmodecont & 1u)) attr = (st.prim & 7u) | (st.prmode & ~7ull);
    const std::uint32_t prim = static_cast<std::uint32_t>(st.prim) & 7u;
    s.kind = prim == 0 ? 0u : prim <= 2 ? 1u : 2u;
    g_iip = attr & 0x8u;
    s.tme = (attr >> 4) & 1u;
    s.fge = (attr >> 5) & 1u;
    s.abe = (attr >> 6) & 1u;
    s.fst = (attr >> 8) & 1u;
    const Context &c = st.ctx[(attr >> 9) & 1u];
    s.fbp = (static_cast<std::uint32_t>(c.frame) & 0x1FFu) * 32u;
    s.fbw = static_cast<std::uint32_t>(c.frame >> 16) & 0x3Fu;
    s.fpsm = static_cast<std::uint32_t>(c.frame >> 24) & 0x3Fu;
    s.fbmsk = static_cast<std::uint32_t>(c.frame >> 32);
    s.ate = c.test & 1u;
    if (s.ate) {
        s.atst = static_cast<std::uint32_t>(c.test >> 1) & 7u;
        s.aref = static_cast<std::uint32_t>(c.test >> 4) & 0xFFu;
        s.afail = static_cast<std::uint32_t>(c.test >> 12) & 3u;
    }
    s.date = (c.test >> 14) & 1u;
    s.datm = s.date ? (c.test >> 15) & 1u : 0u;
    s.zte = (c.test >> 16) & 1u;
    if (s.zte) {
        s.ztst = static_cast<std::uint32_t>(c.test >> 17) & 3u;
        s.zbp = (static_cast<std::uint32_t>(c.zbuf) & 0x1FFu) * 32u;
        s.zpsm = 0x30u | (static_cast<std::uint32_t>(c.zbuf >> 24) & 0xFu);
        s.zmsk = (c.zbuf >> 32) & 1u;
    }
    if (s.abe) {
        s.a = static_cast<std::uint32_t>(c.alpha) & 3u;
        s.b = static_cast<std::uint32_t>(c.alpha >> 2) & 3u;
        s.c = static_cast<std::uint32_t>(c.alpha >> 4) & 3u;
        s.d = static_cast<std::uint32_t>(c.alpha >> 6) & 3u;
        s.fix = static_cast<std::uint32_t>(c.alpha >> 32) & 0xFFu;
        s.pabe = st.pabe & 1u;
    }
    s.colclamp = st.colclamp & 1u;
    s.fba = c.fba & 1u;
    s.scax0 = static_cast<std::uint32_t>(c.scissor & 0x7FFu);
    s.scax1 = static_cast<std::uint32_t>((c.scissor >> 16) & 0x7FFu);
    s.scay0 = static_cast<std::uint32_t>((c.scissor >> 32) & 0x7FFu);
    s.scay1 = static_cast<std::uint32_t>((c.scissor >> 48) & 0x7FFu);
    if (s.tme) {
        s.tbp = static_cast<std::uint32_t>(c.tex0) & 0x3FFFu;
        s.tbw = static_cast<std::uint32_t>(c.tex0 >> 14) & 0x3Fu;
        s.tpsm = static_cast<std::uint32_t>(c.tex0 >> 20) & 0x3Fu;
        s.tw = std::min<std::uint32_t>(static_cast<std::uint32_t>(c.tex0 >> 26) & 0xFu, 10u);
        s.th = std::min<std::uint32_t>(static_cast<std::uint32_t>(c.tex0 >> 30) & 0xFu, 10u);
        s.tcc = (c.tex0 >> 34) & 1u;
        s.tfx = static_cast<std::uint32_t>(c.tex0 >> 35) & 3u;
        s.bilinear = (c.tex1 >> 5) & 1u;
        if (g_nearest_pal && (s.tpsm == PSMT8 || s.tpsm == PSMT8H || s.tpsm == PSMT4 || s.tpsm == PSMT4HL || s.tpsm == PSMT4HH)) s.bilinear = 0;  // 2 reads a pixel, not 8
        s.wms = static_cast<std::uint32_t>(c.clamp) & 3u;
        s.wmt = static_cast<std::uint32_t>(c.clamp >> 2) & 3u;
        if (s.wms >= 2) {
            s.minu = static_cast<std::uint32_t>(c.clamp >> 4) & 0x3FFu;
            s.maxu = static_cast<std::uint32_t>(c.clamp >> 14) & 0x3FFu;
        }
        if (s.wmt >= 2) {
            s.minv = static_cast<std::uint32_t>(c.clamp >> 24) & 0x3FFu;
            s.maxv = static_cast<std::uint32_t>(c.clamp >> 34) & 0x3FFu;
        }
        const bool palette = s.tpsm == PSMT8 || s.tpsm == PSMT4 || s.tpsm == PSMT8H || s.tpsm == PSMT4HL || s.tpsm == PSMT4HH;
        if (palette) {
            s.cpsm = static_cast<std::uint32_t>(c.tex0 >> 51) & 0xFu;
            s.csa = static_cast<std::uint32_t>(c.tex0 >> 56) & 0x1Fu;
            // A kept CLUT serves PSMT8 draws whose colours the shader looks up (bind_texture's
            // `palette`); any other draw reads g_state.clut on the CPU.
            if (g_gpu_clut.on) {
                const Target &ct = *g_gpu_clut.t;
                if (ct.bp == s.fbp && ct.bw == s.fbw && ct.psm == storage(s.fpsm)) materialize_clut(kClutSameTarget);  // GL cannot read the target it draws into
                else if (s.tpsm == PSMT8 && s.cpsm == PSMCT32 && !s.fge && (!s.bilinear || (s.wms != 3 && s.wmt != 3))) s.gpu_clut = ct.uid;
                else materialize_clut(kClutFormat);
            }
            s.clut = s.gpu_clut ? s.gpu_clut : clut_hash(s.tpsm, s.csa);
            if (pal_vtx_on() && !s.gpu_clut && !g_pal_cpu && (!s.bilinear || (s.wms != 3 && s.wmt != 3))) {
                s.palv = 1;
                s.clut = 0;
                if (s.tpsm == PSMT8 || s.tpsm == PSMT8H) s.csa = 0;
            }
        }
        const bool texa = s.tpsm == PSMCT24 || s.tpsm == PSMZ24 || is16(s.tpsm) || (palette && s.cpsm != PSMCT32 && s.cpsm != PSMCT24);
        if (texa) {
            s.ta0 = static_cast<std::uint32_t>(st.texa) & 0xFFu;
            s.aem = (st.texa >> 15) & 1u;
            s.ta1 = static_cast<std::uint32_t>(st.texa >> 32) & 0xFFu;
        }
    }
    if (s.fge) s.fogcol = static_cast<std::uint32_t>(st.fogcol) & 0xFFFFFFu;
    g_ofx = static_cast<float>(c.xyoffset & 0xFFFFu);
    g_ofy = static_cast<float>((c.xyoffset >> 32) & 0xFFFFu);
    g_zmax = z_max(s.zpsm);
    g_zscale = 1.0 / static_cast<double>(g_zmax);
    // FBW 0 is drawn too (into_page): GT4 draws page by page that way at the race start (test 23).
    g_valid = storage(s.fpsm) != ~0u;
    if (!g_valid) {  // which one, for the log
        char what[128];
        std::snprintf(what, sizeof what, "a frame buffer format the renderer has no target for (fbp %u fbw %u psm %02X; its draws are skipped)", s.fbp, s.fbw, s.fpsm);
        warn(what);
    }
    return s;
}

// ---------------------------------------------------------------- shaders

// Feature bits of a fragment shader variant.
enum : std::uint32_t {
    kTex = 1u << 0, kTfxShift = 1, kTcc = 1u << 3, kFog = 1u << 4,
    kAtstShift = 5,                 // 0 none, 1 less, 2 lequal, 3 equal, 4 gequal, 5 greater, 6 notequal
    kWrapSShift = 8, kWrapTShift = 10, // 0 GL wrap, 1 repeat in the shader, 2 clamp to [lo, hi], 3 region repeat
    kRgb24 = 1u << 12,              // alpha comes from TEXA (CT24 sampled from a CT32 target); with kPalette (never otherwise): kAtlas
    kAtlas = kRgb24,                // with kPalette: the texture is a slot of an atlas page (PS2_TEX_ATLAS): its place and size come per vertex (a_atl), wraps are per tap
    kCsrcShift = 13,                // factor c: 0 none, 1 As, 2 FIX
    kRgbOutShift = 15,              // 0 Cs, 1 Cs*c, 2 c, 3 Cs*(1-c)
    kAlphaC = 1u << 17,             // output alpha is c (the blend factor), not As
    kDateShift = 18,                // 0 off, 1 pass where dst alpha < 0x80, 2 where >= 0x80
    kFba = 1u << 20,
    kFetch = 1u << 21,              // blend and FBMSK in the shader against a copy of the target
    kNearest = 1u << 22,
    kPalette = 1u << 23,            // the texture holds CLUT indices; colours come from u_pal
    kRemap = 1u << 24,              // with kPalette: PSMT8 indices read from the 32-bit target GL drew them in
    kPalTarget = 1u << 25,          // with kPalette: the CLUT is read from the target GL drew it in (u_pal, u_pc)
    kLut = 1u << 26,                // red, green and blue each looked up in a palette row (u_pal, u_palrow): filter_draw
    kZSwap = 1u << 27,              // a Z-format texture sampled in a colour target or the reverse (bind_texture)
    kFlat = 1u << 29,               // PS2_GL_FLAT / the benchmark: a flat vertex-colour shader
    kAlphaIdx = 1u << 28,           // with kPalette: PSMT8H indices, the alpha of the 32-bit target sampled in place
    kPalVtx = 1u << 31,             // with kPalette: the palette row comes per vertex (fog slot), Setup::palv
    kMaskBits = 1u << 30,           // with kFetch: FBMSK keeps single bits (band); without, each byte is kept whole or not (mix)
};

// The atlas variant: also carries the slot (x, y, width, height of the texture in its page) to the fragment shader.
const char *kVertexShaderAtlas = R"(
attribute vec3 a_pos;
attribute vec4 a_color;
attribute vec4 a_tex;
attribute vec4 a_atl;
uniform vec4 u_xform;
varying vec4 v_color;
varying vec4 v_tex;
varying vec4 v_atl;
varying vec3 v_atl2;
varying vec2 v_atl3;
void main() {
    v_color = a_color;
    v_tex = a_tex;
    float ay = floor(a_atl.x / 1024.0);
    float md = floor(a_atl.y / 262144.0);
    float kb = a_atl.y - md * 262144.0;
    float kh = floor(kb / 512.0);
    float y0 = floor(a_atl.z / 1024.0);
    v_atl = vec4(a_atl.x - ay * 1024.0, ay, kb - kh * 512.0, kh);
    v_atl2 = vec3(md, a_atl.z - y0 * 1024.0, y0);
    float sh = floor(a_atl.w / 2048.0);
    v_atl3 = vec2(a_atl.w - sh * 2048.0, sh);
    gl_Position = vec4(a_pos.x * u_xform.x - 1.0, a_pos.y * u_xform.y - 1.0, a_pos.z * 2.0 - 1.0, 1.0);
    gl_PointSize = 1.0;
}
)";

const char *kVertexShader = R"(
attribute vec3 a_pos;
attribute vec4 a_color;
attribute vec4 a_tex;
uniform vec4 u_xform;
varying vec4 v_color;
varying vec4 v_tex;
void main() {
    v_color = a_color;
    v_tex = a_tex;
    gl_Position = vec4(a_pos.x * u_xform.x - 1.0, a_pos.y * u_xform.y - 1.0, a_pos.z * 2.0 - 1.0, 1.0);
    gl_PointSize = 1.0;
}
)";

const char *kFragmentShader = R"(
varying vec4 v_color;
varying vec4 v_tex;
#if ATLAS
varying vec4 v_atl;
varying vec3 v_atl2;
varying vec2 v_atl3;
#endif
uniform sampler2D u_tex;
uniform sampler2D u_dst;
uniform sampler2D u_pal;    // palettes, one per row of 256 texels
uniform float u_palrow;     // this draw's row, as a texture coordinate
uniform vec4 u_st;    // xy: scale of s,t to texels; zw: texels to texture coordinates
uniform vec4 u_off;   // xy: texel offset into the GL texture; zw: texture size for shader repeat
uniform vec4 u_wrap;  // clamp or region-repeat bounds: lo s, lo t, hi s, hi t
uniform vec4 u_fog;   // fog colour, 0-255
uniform vec4 u_ref;   // aref, FIX, TA0, AEM
uniform vec4 u_dstn;  // 1/w, 1/h of the target copy; z: frame is CT24; w: PABE
uniform vec4 u_sa;    // fetch blend selectors (weight of Cs, weight of Cd) for A, B, D
uniform vec4 u_sb;
uniform vec4 u_sd;
uniform vec4 u_sc;    // weights of As, Ad, FIX for C; w: COLCLAMP
uniform vec4 u_mask;  // FBMSK bytes

// GLSL mod. vitaGL turns mod into Cg fmod, which keeps the sign of x.
float pmod(float x, float y) { return x - y * floor(x / y); }
vec3 pmod3(vec3 x, float y) { return x - y * floor(x / y); }

// v & m for whole numbers below 1024 (GLSL ES 1.00 has no integer bit operations).
float band(float v, float m) {
    float r = 0.0;
    float p = 1.0;
    for (int i = 0; i < 10; ++i) {
        if (pmod(floor(v / p), 2.0) == 1.0 && pmod(floor(m / p), 2.0) == 1.0) r += p;
        p *= 2.0;
    }
    return r;
}

float wrap(float x, float lo, float hi, float size, int mode) {
    if (mode == 1) return pmod(x, size);
    if (mode == 2) return clamp(x, lo, hi);
    if (mode == 3) {
        float a = band(floor(x), lo);  // region repeat: (u & MINU) | MAXU
        return a + hi - band(a, hi) + 0.5;
    }
    return x;
}

#if PALETTE && REMAP
// u_tex is the 32-bit target holding the texture's pages. u_remap gives, per texel of a
// PSMT8 page, the pixel of the 32-bit page holding it (r, g) and which of its bytes (b).
uniform sampler2D u_remap;
uniform vec4 u_rp;  // the texture's first page in the target, texture pages per row, target pages per row
// Names avoid the Vita compiler's reserved words (`row` is one).
float pal_index(vec2 texel) {
    if (u_rp.w > 0.5) {
        // PSMT4: u_rp.x is the texture's offset in the target in words, not pages.
        vec2 rm_g = floor(texel / 128.0);
        vec4 rm_a = floor(texture2D(u_remap, (texel - rm_g * 128.0) / vec2(128.0, 160.0)) * 255.0 + 0.5);
        float rm_t = u_rp.x + (rm_g.y * u_rp.y + rm_g.x) * 2048.0 + rm_a.r + rm_a.g * 256.0;
        float rm_pn = floor(rm_t / 2048.0);
        float rm_wd = rm_t - rm_pn * 2048.0;
        float rm_r = floor(rm_wd / 64.0);
        float rm_zc = u_rp.w > 1.5 ? 64.0 : 0.0;  // PSMZ32 target: its columns of the table
        vec4 rm_xy = floor(texture2D(u_remap, vec2(rm_wd - rm_r * 64.0 + 0.5 + rm_zc, 128.5 + rm_r) / vec2(128.0, 160.0)) * 255.0 + 0.5);
        float rm_ty = floor((rm_pn + 0.5) / u_rp.z);
        vec2 rm_q = vec2((rm_pn - rm_ty * u_rp.z) * 64.0 + rm_xy.r + 0.5, rm_ty * 32.0 + rm_xy.g + 0.5);
        vec4 rm_c = floor(texture2D(u_tex, rm_q * u_st.zw) * 255.0 + 0.5);
        float rm_hi = rm_a.b > 3.5 ? 1.0 : 0.0;
        float rm_by = rm_a.b - rm_hi * 4.0;
        float rm_v = rm_by < 0.5 ? rm_c.r : rm_by < 1.5 ? rm_c.g : rm_by < 2.5 ? rm_c.b : rm_c.a;
        float rm_top = floor(rm_v / 16.0);
        return rm_hi > 0.5 ? rm_top : rm_v - rm_top * 16.0;
    }
    vec2 rm_pg = floor(texel / vec2(128.0, 64.0));
    vec4 rm_at = floor(texture2D(u_remap, (texel - rm_pg * vec2(128.0, 64.0)) / vec2(128.0, 64.0)) * 255.0 + 0.5);
    float rm_k = u_rp.x + rm_pg.y * u_rp.y + rm_pg.x;
    float rm_y = floor((rm_k + 0.5) / u_rp.z);
    vec2 rm_px = vec2((rm_k - rm_y * u_rp.z) * 64.0 + rm_at.r + 0.5, rm_y * 32.0 + rm_at.g + 0.5);
    vec4 rm_w = floor(texture2D(u_tex, rm_px * u_st.zw) * 255.0 + 0.5);
    return rm_at.b < 0.5 ? rm_w.r : rm_at.b < 1.5 ? rm_w.g : rm_at.b < 2.5 ? rm_w.b : rm_w.a;
}
// A filter tap: GL's wrap does not apply to texels found this way.
vec2 pal_tap(vec2 p) { return vec2(wrap(p.x, u_wrap.x, u_wrap.z, u_off.z, WRAPS), wrap(p.y, u_wrap.y, u_wrap.w, u_off.w, WRAPT)); }
#elif PALETTE && ALPHAIDX
float pal_index(vec2 texel) { return floor(texture2D(u_tex, texel * u_st.zw).a * 255.0 + 0.5); }
// A filter tap in the target: wrapped (or clamped to the region) as the texture's own texels.
vec2 pal_tap(vec2 p) {
    vec2 q = p - u_off.xy;
    return vec2(wrap(q.x, u_wrap.x, u_wrap.z, u_off.z, WRAPS), wrap(q.y, u_wrap.y, u_wrap.w, u_off.w, WRAPT)) + u_off.xy;
}
#elif PALETTE
float pal_index(vec2 texel) { return floor(texture2D(u_tex, texel * u_st.zw).r * 255.0 + 0.5); }
#if ATLAS
// An atlas texture: the tap (a texel centre of the texture) is wrapped or clamped to the texture's region, then moved to its slot.
float atl_axis(float x, float size, float clamped) { return clamped > 0.5 ? clamp(x, 0.5, size - 0.5) : pmod(x, size); }
vec2 pal_tap(vec2 p) {
    vec4 a = floor(v_atl + 0.5);
    vec3 e = floor(v_atl2 + 0.5);  // wms + 2 * wmt (0 REPEAT, 1 CLAMP, clamps within the region), then the region's origin in the texture
    float mt = floor(e.x / 2.0);
    return vec2(atl_axis(p.x - e.y, a.z, e.x - 2.0 * mt), atl_axis(p.y - e.z, a.w, mt)) + a.xy;
}
#else
vec2 pal_tap(vec2 p) { return p; }
#endif
#endif
#if PALETTE && PALTARGET
// u_pal is the target holding the CLUT: 16 x 16 pixels from u_pc.xy, entries 8-15 and 16-23
// of every 32 in each other's place (CSM1, as gs.cpp load_clut reads them).
// The CLUT's first pixel comes per vertex (one batch reads many CLUTs) in the fog slot, as
// x / 8 + y / 8 * 256: a vertex attribute of its own read wrong on the Vita (test 27).
uniform vec4 u_pc;  // zw: 1 / the target texture's size
vec4 pal_colour(float i) {
    float pc_k = floor(v_tex.w + 0.5);
    vec2 pc_o = vec2(pmod(pc_k, 256.0), floor(pc_k / 256.0)) * 8.0;
    float pc_j = i + 8.0 * (pmod(floor(i / 8.0), 2.0) - pmod(floor(i / 16.0), 2.0));
    return texture2D(u_pal, (pc_o + vec2(pmod(pc_j, 16.0), floor(pc_j / 16.0)) + 0.5) * u_pc.zw);
}
#elif PALETTE && PALVTX
vec4 pal_colour(float i) { return texture2D(u_pal, vec2((i + 0.5) / 256.0, u_palrow + (floor((v_tex.w + 0.25) / 256.0) + 0.5) / 1024.0)); }
#elif PALETTE
vec4 pal_colour(float i) { return texture2D(u_pal, vec2((i + 0.5) / 256.0, u_palrow)); }
#endif

void main() {
    vec4 c = floor(v_color * 255.0 + 0.01);
#if TEX
#if ATLAS
    vec2 uv = v_tex.xy / v_tex.z * floor(v_atl3 + 0.5);  // the texture's size (ST), 1 (UV): as the plain path's u_st
#else
    vec2 uv = v_tex.xy / v_tex.z * u_st.xy;
#endif
#if NEAREST
    uv = floor(uv + 0.001) + 0.5;
#endif
#if !ATLAS
    uv.x = wrap(uv.x, u_wrap.x, u_wrap.z, u_off.z, WRAPS);
    uv.y = wrap(uv.y, u_wrap.y, u_wrap.w, u_off.w, WRAPT);
#endif
#if ZSWAP
    // Within each 64 x 32 page the GS keeps Z-format block (x, y) where the colour formats keep
    // block (x ^ 32, y ^ 16): texel u, v of the one is pixel u ^ 32, v ^ 16 of the other.
    uv += vec2(pmod(floor(uv.x / 32.0), 2.0) < 0.5 ? 32.0 : -32.0, pmod(floor(uv.y / 16.0), 2.0) < 0.5 ? 16.0 : -16.0);
#endif
#if PALETTE && NEAREST && ATLAS
    vec4 tx = floor(pal_colour(pal_index(pal_tap(uv))) * 255.0 + 0.5);
#elif PALETTE && NEAREST
    vec4 tx = floor(pal_colour(pal_index(uv + u_off.xy)) * 255.0 + 0.5);
#elif PALETTE
    // Filtering indices would blend indices: look up the four texels' colours, then blend.
    vec2 pq = uv + u_off.xy - 0.5;
    vec2 pf = fract(pq);
    vec2 pb = floor(pq) + 0.5;
    vec4 pc0 = mix(pal_colour(pal_index(pal_tap(pb))), pal_colour(pal_index(pal_tap(pb + vec2(1.0, 0.0)))), pf.x);
    vec4 pc1 = mix(pal_colour(pal_index(pal_tap(pb + vec2(0.0, 1.0)))), pal_colour(pal_index(pal_tap(pb + vec2(1.0, 1.0)))), pf.x);
    vec4 tx = floor(mix(pc0, pc1, pf.y) * 255.0 + 0.5);
#else
    vec4 tx = floor(texture2D(u_tex, (uv + u_off.xy) * u_st.zw) * 255.0 + 0.5);
#endif
#if RGB24
    tx.a = (u_ref.w > 0.5 && tx.r + tx.g + tx.b == 0.0) ? 0.0 : u_ref.z;
#endif
#if LUT
    tx.rgb = floor(vec3(texture2D(u_pal, vec2((tx.r + 0.5) / 256.0, u_palrow)).r, texture2D(u_pal, vec2((tx.g + 0.5) / 256.0, u_palrow)).g,
                        texture2D(u_pal, vec2((tx.b + 0.5) / 256.0, u_palrow)).b) * 255.0 + 0.5);
#endif
#if TFX == 0
    c.rgb = min(floor(tx.rgb * c.rgb / 128.0), 255.0);
#if TCC
    c.a = min(floor(tx.a * c.a / 128.0), 255.0);
#endif
#elif TFX == 1
    c.rgb = tx.rgb;
#if TCC
    c.a = tx.a;
#endif
#else
    c.rgb = min(floor(tx.rgb * c.rgb / 128.0) + c.a, 255.0);
#if TCC
    c.a = TFX == 2 ? min(tx.a + c.a, 255.0) : tx.a;
#endif
#endif
#endif
#if FOG
#if PALVTX
    float f = floor(v_tex.w - 256.0 * floor((v_tex.w + 0.25) / 256.0) + 0.01);  // the palette row is above the fog byte
#else
    float f = floor(v_tex.w + 0.01);
#endif
    c.rgb = floor((f * c.rgb + (255.0 - f) * u_fog.rgb) / 256.0);
#endif
#if ATST == 1
    if (!(c.a < u_ref.x)) discard;
#elif ATST == 2
    if (!(c.a <= u_ref.x)) discard;
#elif ATST == 3
    if (!(c.a == u_ref.x)) discard;
#elif ATST == 4
    if (!(c.a >= u_ref.x)) discard;
#elif ATST == 5
    if (!(c.a > u_ref.x)) discard;
#elif ATST == 6
    if (!(c.a != u_ref.x)) discard;
#endif
#if FBFETCH
    vec4 d = floor(FB_READ * 255.0 + 0.5);  // the frame as it is (framebuffer fetch), see fetch_probe
    if (u_dstn.z > 0.5) d.a = 128.0;
#elif DATE || FETCH
    vec4 d = floor(texture2D(u_dst, (floor(gl_FragCoord.xy) + 0.5) * u_dstn.xy) * 255.0 + 0.5);
    if (u_dstn.z > 0.5) d.a = 128.0;
#endif
#if DATE == 1
    if (d.a >= 128.0) discard;
#elif DATE == 2
    if (d.a < 128.0) discard;
#endif
    float a = c.a;
#if FBA
    if (a < 128.0) a += 128.0;
#endif
#if FETCH
    vec3 rgb = c.rgb;
    if (u_sc.x + u_sc.y + u_sc.z > 0.0 && (u_dstn.w < 0.5 || c.a >= 128.0)) {
        float k = dot(u_sc.xyz, vec3(c.a, d.a, u_ref.y));
        vec3 av = u_sa.x * c.rgb + u_sa.y * d.rgb;
        vec3 bv = u_sb.x * c.rgb + u_sb.y * d.rgb;
        vec3 dv = u_sd.x * c.rgb + u_sd.y * d.rgb;
        rgb = floor((av - bv) * k / 128.0) + dv;
    }
    rgb = u_sc.w > 0.5 ? clamp(rgb, 0.0, 255.0) : pmod3(rgb, 256.0);
    vec4 o = vec4(rgb, a);
#if MASKBITS
    o.r = o.r - band(o.r, u_mask.r) + band(d.r, u_mask.r);
    o.g = o.g - band(o.g, u_mask.g) + band(d.g, u_mask.g);
    o.b = o.b - band(o.b, u_mask.b) + band(d.b, u_mask.b);
    o.a = o.a - band(o.a, u_mask.a) + band(d.a, u_mask.a);
#else
    // Every mask byte is 0 or 255 here: keep the frame's byte or ours whole (the same result as
    // band, without its 10-step loops: 8 of them a pixel were most of a fetch shader's work).
    o = mix(o, d, u_mask / 255.0);
#endif
    gl_FragColor = o / 255.0;
#else
    float k = CSRC == 1 ? c.a : u_ref.y;
#if RGBOUT == 1
    vec3 rgb = floor(c.rgb * k / 128.0) / 255.0;
#elif RGBOUT == 2
    vec3 rgb = vec3(k, k, k) / 128.0;
#elif RGBOUT == 3
    vec3 rgb = floor(c.rgb * max(128.0 - k, 0.0) / 128.0) / 255.0;
#else
    vec3 rgb = c.rgb / 255.0;
#endif
#if ALPHAC
    gl_FragColor = vec4(rgb, min(k / 128.0, 1.0));
#else
    gl_FragColor = vec4(rgb, a / 255.0);
#endif
#endif
}
)";

const char *kBlitVertex = R"(
attribute vec2 a_pos;
attribute vec2 a_uv;
varying vec2 v_uv;
void main() {
    v_uv = a_uv;
    gl_Position = vec4(a_pos, 0.0, 1.0);
}
)";

const char *kCopyFragment = R"(
varying vec2 v_uv;
uniform sampler2D u_tex;
void main() {
    gl_FragColor = texture2D(u_tex, v_uv);
}
)";

const char *kBlitFragment = R"(
varying vec2 v_uv;
uniform sampler2D u_tex;
void main() {
    gl_FragColor = vec4(texture2D(u_tex, v_uv).rgb, 1.0);
}
)";

struct Program {
    GLuint id = 0;
    GLint xform, st, off, wrap, fog, ref, dstn, sa, sb, sd, sc, mask, palrow, rp, pc;
    mutable float uv[16][4] = {};  // PS2_P4_UNIFORMS: the last value sent per uniform slot
    mutable std::uint32_t uv_set = 0;
};
std::unordered_map<std::uint32_t, Program> g_programs;
GLuint g_blit = 0, g_copy = 0;
double g_compile_ms = 0.0;  // the Vita compiles shaders on the device

GLuint compile(GLenum type, const std::string &src) {
    const GLuint s = glCreateShader(type);
    const char *text = src.c_str();
    glShaderSource(s, 1, &text, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = {};
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        std::fprintf(stderr, "[hw] shader compile failed: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

GLuint link(const std::string &vs, const std::string &fs, const std::vector<const char *> &attributes) {
    const GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
    if (!v || !f) return 0;
    const GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    for (std::size_t i = 0; i < attributes.size(); ++i) glBindAttribLocation(p, static_cast<GLuint>(i), attributes[i]);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048] = {};
        glGetProgramInfoLog(p, sizeof log, nullptr, log);
        std::fprintf(stderr, "[hw] shader link failed: %s\n", log);
        // vitaGL compiles GLSL when linking: the compiler's errors are in the shaders' logs.
        for (const GLuint sh : {v, f}) {
            log[0] = 0;
            glGetShaderInfoLog(sh, sizeof log, nullptr, log);
            if (log[0]) std::fprintf(stderr, "[hw]   %s shader: %.600s\n", sh == v ? "vertex" : "fragment", log);
        }
        return 0;
    }
    return p;
}

const std::string kPrecision = "#ifdef GL_ES\nprecision highp float;\n#endif\n";

// Framebuffer fetch: fragment shaders that read the pixel they write, instead of a copy of
// the target (copy_for_reads), which on the Vita makes vitaGL switch render targets and wait
// for the GPU. GLES2 has no standard way; the variant that works is found by fetch_probe at
// start: GL_EXT_shader_framebuffer_fetch (Mesa), or the Vita's programmable blending (a Cg
// input with the FRAGCOLOR semantic, which vitaGL's GLSL translation passes through).
// PS2_NO_FB_FETCH=1 keeps the copies.
struct Fetch {
    bool on = false;
    std::string head;  // before everything (an #extension) or declarations
    std::string read;  // the pixel as vec4 0..1
    std::string entry;  // put before the fragment shader's "void main()" (Vita: __nativecolor)
    std::string conv;   // when set: main writes a vec4 that this turns into the output's format
    bool blend = false;  // also in draws that blend (DATE draws: they only read alpha)
} g_fetch;

std::string with_entry(std::string fs, const std::string &entry, const std::string &conv = std::string()) {
    if (entry.empty()) return fs;
    const auto at = fs.find("void main()");
    if (at == std::string::npos) return fs;
    if (conv.empty()) {
        fs.insert(at, entry);
        return fs;
    }
    // The shader's main becomes vgl_body writing vgl_color; a new main converts it.
    fs.replace(at, 11, "#define gl_FragColor vgl_color\nstatic vec4 vgl_color;\nvoid vgl_body()");
    fs += "\n#undef gl_FragColor\n" + entry + "void main() {\n    vgl_body();\n    gl_FragColor = " + conv + ";\n}\n";
    return fs;
}

const Program *program(std::uint32_t bits) {
    static std::uint32_t memo_bits = 0;
    static const Program *memo_prog = nullptr;  // g_programs is node based and never erased: the pointer stays good
    const bool memo = glcache::p4_memo();
    if (memo) {
        ++glcache::p4c.memo_lookups;
        if (memo_prog && memo_bits == bits) {
            ++glcache::p4c.memo_hits;
            return memo_prog;
        }
    }
    const auto it = g_programs.find(bits);
    if (it != g_programs.end()) {
        if (it->second.id && memo) memo_bits = bits, memo_prog = &it->second;
        return it->second.id ? &it->second : nullptr;
    }
    const bool fb_fetch = g_fetch.on && ((bits & kFetch) || (g_fetch.blend && ((bits >> kDateShift) & 3u)));
    std::string defs = (fb_fetch ? g_fetch.head : std::string()) + kPrecision;
    if (fb_fetch) defs += "#define FBFETCH 1\n#define FB_READ (" + g_fetch.read + ")\n";
    else defs += "#define FBFETCH 0\n";
    const auto def = [&](const char *name, std::uint32_t value) { defs += "#define " + std::string(name) + " " + std::to_string(value) + "\n"; };
    def("TEX", bits & kTex ? 1 : 0);
    def("TFX", (bits >> kTfxShift) & 3u);
    def("TCC", bits & kTcc ? 1 : 0);
    def("FOG", bits & kFog ? 1 : 0);
    def("ATST", (bits >> kAtstShift) & 7u);
    def("WRAPS", (bits >> kWrapSShift) & 3u);
    def("WRAPT", (bits >> kWrapTShift) & 3u);
    def("RGB24", (bits & kRgb24) && !(bits & kPalette) ? 1 : 0);
    def("ATLAS", (bits & kAtlas) && (bits & kPalette) ? 1 : 0);
    def("CSRC", (bits >> kCsrcShift) & 3u);
    def("RGBOUT", (bits >> kRgbOutShift) & 3u);
    def("ALPHAC", bits & kAlphaC ? 1 : 0);
    def("DATE", (bits >> kDateShift) & 3u);
    def("FBA", bits & kFba ? 1 : 0);
    def("FETCH", bits & kFetch ? 1 : 0);
    def("MASKBITS", bits & kMaskBits ? 1 : 0);
    def("NEAREST", bits & kNearest ? 1 : 0);
    def("PALETTE", bits & kPalette ? 1 : 0);
    def("PALVTX", bits & kPalVtx ? 1 : 0);
    def("REMAP", bits & kRemap ? 1 : 0);
    def("PALTARGET", bits & kPalTarget ? 1 : 0);
    def("LUT", bits & kLut ? 1 : 0);
    def("ZSWAP", bits & kZSwap ? 1 : 0);
    def("ALPHAIDX", bits & kAlphaIdx ? 1 : 0);
    Program p;
    const auto started = std::chrono::steady_clock::now();
    // PS2_GL_FLAT=1: every draw uses a flat vertex-colour shader (no texture, blend or CLUT work), to
    // separate shading cost from scene/sync cost when measuring. The picture is wrong on purpose.
    const bool flat = (bits & kFlat) != 0;
    const bool atlas_prog = (bits & kAtlas) && (bits & kPalette);
    p.id = link(kPrecision + (atlas_prog ? kVertexShaderAtlas : kVertexShader), with_entry(defs + (flat ? "varying vec4 v_color;\nvoid main() { gl_FragColor = v_color / 255.0; }\n" : kFragmentShader), fb_fetch ? g_fetch.entry : std::string(), fb_fetch ? g_fetch.conv : std::string()),
                atlas_prog ? std::vector<const char *>{"a_pos", "a_color", "a_tex", "a_atl"} : std::vector<const char *>{"a_pos", "a_color", "a_tex"});
    const double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    g_compile_ms += took;
    if (took > 1000.0) std::fprintf(stderr, "[hw] shader warm candidate: PS2_SHADER_WARM=%08X (took %.0f ms)\n", bits, took);
    std::fprintf(stderr, "[hw] shader %llu built in %.0f ms%s (bits %08X: tex %u tfx %u palette %u remap %u CLUT in target %u fetch %u date %u atst %u wrap %u %u lut %u zswap %u alpha index %u)\n",
                 static_cast<unsigned long long>(g_programs.size() + 1), took,
                 p.id ? "" : " FAILED", bits, bits & kTex ? 1u : 0u, (bits >> kTfxShift) & 3u, bits & kPalette ? 1u : 0u, bits & kRemap ? 1u : 0u,
                 bits & kPalTarget ? 1u : 0u, bits & kFetch ? 1u : 0u,
                 (bits >> kDateShift) & 3u, (bits >> kAtstShift) & 7u, (bits >> kWrapSShift) & 3u, (bits >> kWrapTShift) & 3u, bits & kLut ? 1u : 0u, bits & kZSwap ? 1u : 0u,
                 bits & kAlphaIdx ? 1u : 0u);
    if (p.id) {
        glUseProgram(p.id);
        glUniform1i(glGetUniformLocation(p.id, "u_tex"), 0);
        glUniform1i(glGetUniformLocation(p.id, "u_dst"), 1);
        glUniform1i(glGetUniformLocation(p.id, "u_pal"), 2);
        glUniform1i(glGetUniformLocation(p.id, "u_remap"), 3);
        p.xform = glGetUniformLocation(p.id, "u_xform");
        p.st = glGetUniformLocation(p.id, "u_st");
        p.off = glGetUniformLocation(p.id, "u_off");
        p.wrap = glGetUniformLocation(p.id, "u_wrap");
        p.fog = glGetUniformLocation(p.id, "u_fog");
        p.ref = glGetUniformLocation(p.id, "u_ref");
        p.dstn = glGetUniformLocation(p.id, "u_dstn");
        p.sa = glGetUniformLocation(p.id, "u_sa");
        p.sb = glGetUniformLocation(p.id, "u_sb");
        p.sd = glGetUniformLocation(p.id, "u_sd");
        p.sc = glGetUniformLocation(p.id, "u_sc");
        p.mask = glGetUniformLocation(p.id, "u_mask");
        p.palrow = glGetUniformLocation(p.id, "u_palrow");
        p.rp = glGetUniformLocation(p.id, "u_rp");
        p.pc = glGetUniformLocation(p.id, "u_pc");
    }
    const Program &stored = g_programs[bits] = p;
    return stored.id ? &stored : nullptr;
}

// Tries the ways to read the frame in a fragment shader (Fetch) on an 8 x 8 target: a draw
// that outputs what it reads must give back the clear colour (any component order and scale
// of the raw read is found and undone), and two draws that each add 10 must add 20 (the
// second reads what the first wrote). The first variant that passes is used.
void texture_params(GLenum filter, GLenum wrap_s, GLenum wrap_t);

// PS2_SHADER_WARM=bits[,bits...] (hex, default off): builds those programs while the renderer starts (the loading phase) instead of on
// the first draw that needs them. The bits are the "bits XXXXXXXX" of a "[hw] shader N built in ... ms" line (every slow build also prints
// "[hw] shader warm candidate"). Building a program only compiles and caches it; draws still pick it by the same bits, so the picture is
// unchanged. Failed or unknown entries are skipped.
void warm_shaders() {
    const char *e = std::getenv("PS2_SHADER_WARM");
    if (!e || !*e) return;
    unsigned n = 0, ok = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (const char *c = e; *c;) {
        char *endp = nullptr;
        const unsigned long v = std::strtoul(c, &endp, 16);
        if (endp == c) {
            ++c;
            continue;
        }
        c = endp;
        ++n;
        if (program(static_cast<std::uint32_t>(v))) ++ok;
    }
    glUseProgram(0);
    std::fprintf(stderr, "[hw] PS2_SHADER_WARM: %u programs requested, %u built, %.0f ms in all\n", n, ok,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
}

void fetch_probe() {
    if (std::getenv("PS2_NO_FB_FETCH")) {
        std::fprintf(stderr, "[hw] framebuffer fetch: off (PS2_NO_FB_FETCH)\n");
        return;
    }
    struct Variant {
        const char *name, *head, *raw, *entry, *conv;
    };
    static const Variant kVariants[] = {
#ifdef __vita__
        // vitaGL rewrites every line holding the word "varying" (it adds its own semantic);
        // its header defines vgl as varying, so "vgl in" reaches the Cg compiler as written.
        // The Cg compiler wants (tests 36, 37): the entry declared __nativecolor, FRAGCOLOR
        // inputs and the COLOR output __regformat. tools/vitagl-native-color.patch declares
        // gl_FragColor __regformat half4, or unsigned char4 when "VGL_OUT_UCHAR4" is in the source.
        // Test 38: half4 output does not write (as is) or writes raw bits (x 255); unsigned
        // char4 output x 255 + 0.5 read 61 121 180 241 for 60 120 180 240 (the cast rounds).
        {"Cg native unsigned char4, output floor(x 255 + 0.5)", "// VGL_OUT_UCHAR4\nvgl in __regformat unsigned char4 vgl_fb : FRAGCOLOR;\n", "vec4(vgl_fb)", "__nativecolor ",
         "(unsigned char4)(floor(clamp(vgl_color, 0.0, 1.0) * 255.0 + 0.5))"},
        {"Cg native unsigned char4, output x 255", "// VGL_OUT_UCHAR4\nvgl in __regformat unsigned char4 vgl_fb : FRAGCOLOR;\n", "vec4(vgl_fb)", "__nativecolor ",
         "(unsigned char4)(clamp(vgl_color, 0.0, 1.0) * 255.0)"},
#else
        {"GL_EXT_shader_framebuffer_fetch", "#extension GL_EXT_shader_framebuffer_fetch : require\n", "gl_LastFragData[0]", "", ""},
#endif
    };
    const char *vs = "attribute vec2 a_pos;\nvoid main() { gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
    GLuint tex = 0, fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    texture_params(GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glViewport(0, 0, 8, 8);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    static const float quad[8] = {-1, -1, 1, -1, -1, 1, 1, 1};
    const auto run = [&](GLuint prog, const std::uint8_t clear[4], int draws, float scale, float add, std::uint8_t out[4]) {
        glClearColor(clear[0] / 255.0f, clear[1] / 255.0f, clear[2] / 255.0f, clear[3] / 255.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(prog);
        glUniform4f(glGetUniformLocation(prog, "u_k"), scale, add, 0, 0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, quad);
        glEnableVertexAttribArray(0);
        glDisableVertexAttribArray(1);
        glDisableVertexAttribArray(2);
        for (int i = 0; i < draws; ++i) glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glReadPixels(3, 3, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, out);
    };
    for (const Variant &v : kVariants) {
        // The head only in the fragment shader: only it may read the frame.
        const auto build_fs = [&](const std::string &expr) {
            return link(std::string(kPrecision) + vs,
                        with_entry(std::string(v.head) + kPrecision + "uniform vec4 u_k;\nvoid main() { gl_FragColor = (" + expr + ") * u_k.x + vec4(u_k.y); }\n", v.entry, v.conv),
                        {"a_pos"});
        };
        GLuint prog = build_fs(v.raw);
        if (!prog) {
            std::fprintf(stderr, "[hw] framebuffer fetch: %s does not build\n", v.name);
            continue;
        }
        static const std::uint8_t kClear[4] = {60, 120, 180, 240};
        std::uint8_t got[4];
        float scale = 0;
        int order[4] = {-1, -1, -1, -1};
        for (const float sc : {1.0f, 1.0f / 255.0f}) {
            run(prog, kClear, 1, sc, 0, got);
            int found = 0;
            for (int j = 0; j < 4; ++j)
                for (int k = 0; k < 4; ++k)
                    if (got[k] == kClear[j]) order[j] = k, ++found;
            if (found == 4) {
                scale = sc;
                break;
            }
        }
        glDeleteProgram(prog);
        if (!scale) {
            std::fprintf(stderr, "[hw] framebuffer fetch: %s reads %u %u %u %u for 60 120 180 240\n", v.name, got[0], got[1], got[2], got[3]);
            continue;
        }
        static const char kXyzw[] = "xyzw";
        std::string swizzle;
        for (int j = 0; j < 4; ++j) swizzle += kXyzw[order[j]];
        char read[160];
        std::snprintf(read, sizeof read, "(%s).%s * %.9f", v.raw, swizzle.c_str(), static_cast<double>(scale));
        prog = build_fs(read);
        static const std::uint8_t kEdge[4] = {0, 255, 1, 128};
        std::uint8_t twice[4] = {}, edge[4] = {};
        if (prog) {
            run(prog, kClear, 2, 1.0f, 10.0f / 255.0f, twice);
            run(prog, kEdge, 1, 1.0f, 0.0f, edge);
            glDeleteProgram(prog);
        }
        const bool ok = prog && twice[0] == 80 && twice[1] == 140 && twice[2] == 200 && twice[3] == 255 && std::memcmp(edge, kEdge, 4) == 0;
        std::fprintf(stderr, "[hw] framebuffer fetch: %s, read as %s: draw twice +10 gives %u %u %u %u, edge values %u %u %u %u: %s\n", v.name, read, twice[0],
                     twice[1], twice[2], twice[3], edge[0], edge[1], edge[2], edge[3], ok ? "used" : "not used");
        if (!ok) continue;
        g_fetch.on = true;
        g_fetch.head = v.head;
        g_fetch.read = read;
        g_fetch.entry = v.entry;
        g_fetch.conv = v.conv;
        // With blending on (DATE draws): a pixel whose alpha is 128 or more is left alone,
        // the others get 1 added (GL_ONE, GL_ONE).
        const GLuint date = link(std::string(kPrecision) + vs,
                                 with_entry(std::string(v.head) + kPrecision + "uniform vec4 u_k;\nvoid main() {\n    if ((" + read +
                                     ").a * 255.0 >= 127.5) discard;\n    gl_FragColor = vec4(u_k.x);\n}\n", v.entry, v.conv),
                                 {"a_pos"});
        std::uint8_t low[4] = {}, high[4] = {};
        if (date) {
            static const std::uint8_t kLow[4] = {60, 120, 180, 100}, kHigh[4] = {60, 120, 180, 240};
            glEnable(GL_BLEND);
            glBlendFunc(GL_ONE, GL_ONE);
            glBlendEquation(GL_FUNC_ADD);
            run(date, kLow, 2, 1.0f / 255.0f, 0, low);
            run(date, kHigh, 1, 1.0f / 255.0f, 0, high);
            glDisable(GL_BLEND);
            glDeleteProgram(date);
        }
        g_fetch.blend = date && low[0] == 62 && low[1] == 122 && low[2] == 182 && low[3] == 102 && high[0] == 60 && high[3] == 240;
        if (std::getenv("PS2_FETCH_NO_BLEND")) g_fetch.blend = false;  // the Vita's case, on the PC
        std::fprintf(stderr, "[hw] framebuffer fetch with blending: alpha 100 twice gives %u %u %u %u, alpha 240 gives %u %u %u %u: %s\n", low[0], low[1], low[2],
                     low[3], high[0], high[1], high[2], high[3], g_fetch.blend ? "used for DATE" : "not used (DATE draws blend in the shader)");
        break;
    }
    if (!g_fetch.on) std::fprintf(stderr, "[hw] framebuffer fetch: none works; draws that read their frame use copies\n");
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
}

// ---------------------------------------------------------------- context

#ifndef __vita__
bool make_context() {
    const auto get_display = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
    EGLDisplay dpy = get_display ? get_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr) : EGL_NO_DISPLAY;
    EGLint major = 0, minor = 0;
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &major, &minor)) return false;
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint config_attr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
    EGLConfig config = nullptr;
    EGLint configs = 0;
    eglChooseConfig(dpy, config_attr, &config, 1, &configs);
    const EGLint context_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext ctx = eglCreateContext(dpy, configs ? config : nullptr, EGL_NO_CONTEXT, context_attr);
    return ctx != EGL_NO_CONTEXT && eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
}
#else
bool make_context() { return true; }  // the frontend brought vitaGL up
#endif

bool ensure() {
    if (g_ready) return true;
    if (g_broken || !g_wanted) return false;
    glt::start();  // PS2_GL_THREAD: the context is made (and every GL call runs) on the GL thread from here
    bool context_ok = false;
    glt::sync([&] { context_ok = make_context(); });
    if (!context_ok) {
        std::fprintf(stderr, "[hw] no GLES2 context; using the software renderer\n");
        g_broken = true;
        return false;
    }
    g_blit = link(kPrecision + kBlitVertex, kPrecision + kBlitFragment, {"a_pos", "a_uv"});
    g_copy = link(kPrecision + kBlitVertex, kPrecision + kCopyFragment, {"a_pos", "a_uv"});
    if (!g_blit || !g_copy || !program(kTex)) {
        std::fprintf(stderr, "[hw] shaders did not build; using the software renderer\n");
        g_broken = true;
        return false;
    }
    glUseProgram(g_blit);
    glUniform1i(glGetUniformLocation(g_blit, "u_tex"), 0);
    glUseProgram(g_copy);
    glUniform1i(glGetUniformLocation(g_copy, "u_tex"), 0);
    glGenTextures(2, g_scratch);
    glGenFramebuffers(2, g_scratch_fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    std::fprintf(stderr, "[hw] GLES2 renderer: %s / %s\n", reinterpret_cast<const char *>(glGetString(GL_RENDERER)),
                 reinterpret_cast<const char *>(glGetString(GL_VERSION)));
    fetch_probe();
    warm_shaders();
    g_ready = true;
    return true;
}

void texture_params(GLenum filter, GLenum wrap_s, GLenum wrap_t) { glcache::tex_param(filter, wrap_s, wrap_t); }

// ---------------------------------------------------------------- targets

// A scaled target, CPU side: RAM pixels x0..x1, y0..y1 (logical, exclusive ends) box-filtered into its texture memory (the
// non-slot upload path). The GL pixels written are the ones that round to the box, as the scissor does.
void upload_scaled_cpu(Target &t, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
    const int k = t.sk, w = static_cast<int>(x1 - x0), h = static_cast<int>(y1 - y0);
    int dx0 = (static_cast<int>(x0) * k + 4) / 8, dy0 = (static_cast<int>(y0) * k + 4) / 8, dx1 = (static_cast<int>(x1) * k + 4) / 8, dy1 = (static_cast<int>(y1) * k + 4) / 8;
    dx0 = std::min(dx0, static_cast<int>(t.gw) - 1), dy0 = std::min(dy0, static_cast<int>(t.gh) - 1);
    dx1 = std::min(std::max(dx1, dx0 + 1), static_cast<int>(t.gw)), dy1 = std::min(std::max(dy1, dy0 + 1), static_cast<int>(t.gh));
    g_pixels.resize(static_cast<std::size_t>(w) * h);
    for (int y = 0; y < h; ++y) {
        std::uint32_t *row = g_pixels.data() + static_cast<std::size_t>(y) * w;
        read_row(t.psm, t.bp, t.bw, x0, y0 + static_cast<std::uint32_t>(y), static_cast<std::uint32_t>(w), row);
    }
    static std::vector<std::uint32_t> scaled;
    const int sw = dx1 - dx0, sh = dy1 - dy0;
    scaled.resize(static_cast<std::size_t>(sw) * sh);
    rscale::box_down(g_pixels.data(), static_cast<int>(x0), static_cast<int>(y0), w, h, k, scaled.data(), sw, dx0, dy0, dx1, dy1);
    glBindTexture(GL_TEXTURE_2D, t.tex);
#ifdef __vita__
    gpu_wait_for(t, true, 0);
#endif
    glt::tex_rect(dx0, dy0, sw, sh, static_cast<int>(t.gw), scaled.data(), false);
}

// A scaled target, CPU side: logical pixels x0..x1, y0..y1 of t, bilinear from its texture (tex_mem: the texture memory on the
// Vita, null elsewhere, where the bound g_read_fbo is read). Returns rows (x1 - x0) wide.
const std::uint32_t *scaled_download(const Target &t, const std::uint32_t *tex_mem, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
    static std::vector<std::uint32_t> from, up;
    const int k = t.sk, gw = static_cast<int>(t.gw), gh = static_cast<int>(t.gh);
    int sx0, sx1, sy0, sy1;
    rscale::up_range(static_cast<int>(x0), static_cast<int>(x1), k, gw, sx0, sx1);
    rscale::up_range(static_cast<int>(y0), static_cast<int>(y1), k, gh, sy0, sy1);
    const int sw = sx1 - sx0, sh = sy1 - sy0;
    from.resize(static_cast<std::size_t>(sw) * sh);
#ifdef __vita__
    for (int y = 0; y < sh; ++y) std::memcpy(from.data() + static_cast<std::size_t>(y) * sw, tex_mem + static_cast<std::size_t>(sy0 + y) * gw + sx0, static_cast<std::size_t>(sw) * 4);
#else
    (void)tex_mem;
    glt::fence_kind(1);
    glReadPixels(sx0, sy0, sw, sh, GL_RGBA, GL_UNSIGNED_BYTE, from.data());
#endif
    up.resize(static_cast<std::size_t>(x1 - x0) * (y1 - y0));
    rscale::bilinear_up(from.data(), sw, sx0, sy0, gw, gh, k, static_cast<int>(x0), static_cast<int>(y0), static_cast<int>(x1), static_cast<int>(y1), up.data());
    return up.data();
}

// Sends GL the pixels x0..x1, y0..y1 (exclusive ends) of t from RAM.
GLuint target_fbo(Target &t);
std::uint8_t g_up_mask = 0xF;  // PS2_UPLOAD_TO_TARGET: the colour channels (bit 0 = R) the next upload() writes; the others keep GL's pixels
void upload(Target &t, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1, int why) {
    const Timed timed(g_us.upload, "uploads to GL", true);
    x1 = std::min(x1, t.w);
    y1 = std::min(y1, t.h);
    if (x0 >= x1 || y0 >= y1) return;
    if (g_no_effect_up && (t.bp == 12224u || t.bp == 12576u || t.bp == 11936u || (t.bw == 10 && t.h <= 224 && (t.psm == PSMZ32 || t.psm == PSMZ24)))) {
        // Experiment: RAM-changed uploads into the race effect buffers wait for the GPU each (gpu_wait: 4.8 ms
        // each, 8-9.6 s of the render thread per 30 s in test 57), and their draws are dropped anyway.
        const std::uint64_t seen = g_race_seen_us.load(std::memory_order_relaxed);
        if (seen && platform::clock_us() - seen < 2000000u) return;
    }
    if (g_gpu_clut.on && g_gpu_clut.t == &t && clut_hits(static_cast<int>(x0), static_cast<int>(y0), static_cast<int>(x1), static_cast<int>(y1)))
        materialize_clut(kClutUploaded);
    const Timed timed_why(g_up_why[why].us, "uploads to GL");
    trace("  upload to bp %u bw %u psm %02X: %ux%u at %u,%u (%s)", t.bp, t.bw, t.psm, x1 - x0, y1 - y0, x0, y0, kUpName[why]);
    ++g_up_why[why].n;
    g_up_why[why].px += static_cast<std::uint64_t>(x1 - x0) * (y1 - y0);
    char by[64];
    std::snprintf(by, sizeof by, "%sbp %u bw %u psm %02X h %u", why == kUpNew ? "new " : why == kUpGrow ? "grown " : "", t.bp, t.bw, t.psm, t.h);
    WhyCount &bc = g_up_by[by];
    ++bc.n;
    bc.px += static_cast<std::uint64_t>(x1 - x0) * (y1 - y0);
    const std::uint32_t w = x1 - x0;
    if (t.scaled) {
        ++g_rs_stats.down_n;
        g_rs_stats.down_px += static_cast<std::uint64_t>(w) * (y1 - y0);
    }
    // A target that has its framebuffer gets the pixels by a draw from a staging texture: no
    // GPU wait (test 49; on the Vita each wait cost about 5 ms, 30 a race frame). vitaGL frees a
    // re-specified texture only once the GPU is done with it. PS2_UPLOAD_WAIT=1: the old way.
    static const bool wait_upload = std::getenv("PS2_UPLOAD_WAIT") != nullptr;
    if (g_up_mask != 0xF && !(t.slot >= 0 && g_slots[t.slot].owner == &t)) target_fbo(t);  // a masked upload is a draw: it needs the framebuffer
    if ((!wait_upload || g_up_mask != 0xF) && t.slot >= 0 && g_slots[t.slot].owner == &t) {
        static GLuint staging = 0;
        if (!staging) glGenTextures(1, &staging);
        g_pixels.resize(static_cast<std::size_t>(w) * (y1 - y0));
        std::uint32_t *row = g_pixels.data();
        for (std::uint32_t y = y0; y < y1; ++y, row += w) {
            read_row(t.psm, t.bp, t.bw, x0, y, w, row);
            if (is16(t.psm))
                for (std::uint32_t x = 0; x < w; ++x) row[x] = to_gl(t.psm, row[x]);
        }
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, staging);
        static std::uint16_t stg_w = 0, stg_h = 0;
        tex_image_rgba(static_cast<GLsizei>(w), static_cast<GLsizei>(y1 - y0), g_pixels.data(), stg_w, stg_h);
        texture_params(t.scaled ? GL_LINEAR : GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);  // scaled: a (box) filter down to the target
        const GLuint fbo = g_slots[t.slot].fbo;
        gpu_drew(t);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        gpu_time::label(fbo, t.bp, t.bw, t.psm, t.h, t.sk);
        if (fbo != g_last_fbo) {
            g_last_fbo = fbo;
            ++g_count.fb_switches;
            g_count.fb_switch_px += static_cast<std::uint64_t>(t.gw) * t.gh;
            trace("  framebuffer switch to bp %u bw %u psm %02X h %u (upload)", t.bp, t.bw, t.psm, t.h);
        }
        const float tw = static_cast<float>(t.w), th = static_cast<float>(t.ah);
        const float ax = static_cast<float>(x0) / tw * 2 - 1, bx = static_cast<float>(x1) / tw * 2 - 1;
        const float ay = static_cast<float>(y0) / th * 2 - 1, by = static_cast<float>(y1) / th * 2 - 1;
        const float quad[16] = {ax, ay, 0, 0, bx, ay, 1, 0, ax, by, 0, 1, bx, by, 1, 1};
        glViewport(0, 0, static_cast<GLsizei>(t.gw), static_cast<GLsizei>(t.gh));
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        glColorMask(g_up_mask & 1 ? GL_TRUE : GL_FALSE, g_up_mask & 2 ? GL_TRUE : GL_FALSE, g_up_mask & 4 ? GL_TRUE : GL_FALSE, g_up_mask & 8 ? GL_TRUE : GL_FALSE);
        glUseProgram(g_copy);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, quad);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, quad + 2);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glDisableVertexAttribArray(2);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        if (g_up_mask != 0xF) glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        g_gpu_busy = true;
        ++g_count.gpu_uploads;
        ++g_count.uploads;
        g_count.upload_px += static_cast<std::uint64_t>(w) * (y1 - y0);
        if (t.scaled) ++g_rs_stats.down_gpu;
        rc_drawn(t, static_cast<int>(x0), static_cast<int>(y0), static_cast<int>(x1), static_cast<int>(y1));
        return;
    }
    if (t.scaled) {
        upload_scaled_cpu(t, x0, y0, x1, y1);
        ++g_count.uploads;
        g_count.upload_px += static_cast<std::uint64_t>(w) * (y1 - y0);
        rc_drawn(t, static_cast<int>(x0), static_cast<int>(y0), static_cast<int>(x1), static_cast<int>(y1));
        return;
    }
    glBindTexture(GL_TEXTURE_2D, t.tex);
    if (glt::on()) {
        // PS2_GL_THREAD: the rows are decoded into a blob of the GL ring and the GL thread copies them into the texture (in order, after the wait).
#ifdef __vita__
        gpu_wait_for(t, true, 0);
#endif
        const std::size_t count = static_cast<std::size_t>(w) * (y1 - y0);
        std::uint32_t *blob = static_cast<std::uint32_t *>(glt::stage(count * 4));
        const bool staged = blob != nullptr;
        if (!staged) {
            g_pixels.resize(count);
            blob = g_pixels.data();
        }
        std::uint32_t *at = blob;
        for (std::uint32_t y = y0; y < y1; ++y, at += w) {
            read_row(t.psm, t.bp, t.bw, x0, y, w, g_row);
            if (is16(t.psm))
                for (std::uint32_t x = 0; x < w; ++x) g_row[x] = to_gl(t.psm, g_row[x]);
            std::memcpy(at, g_row, static_cast<std::size_t>(w) * 4);
        }
        glt::tex_rect(static_cast<int>(x0), static_cast<int>(y0), static_cast<int>(w), static_cast<int>(y1 - y0), static_cast<int>(t.w), blob, staged);
        ++g_count.uploads;
        g_count.upload_px += static_cast<std::uint64_t>(w) * (y1 - y0);
        rc_drawn(t, static_cast<int>(x0), static_cast<int>(y0), static_cast<int>(x1), static_cast<int>(y1));
        return;
    }
#ifdef __vita__
    // Straight into the texture memory: vitaGL's glTexSubImage2D moves a recently sampled
    // texture to new memory, and the framebuffer it is attached to would keep the old one.
    // Rows are bw * 64 texels, already the 8-texel stride vitaGL uses.
    gpu_wait_for(t, true, 0);
    std::uint32_t *out = static_cast<std::uint32_t *>(vglGetTexDataPointer(GL_TEXTURE_2D)) + static_cast<std::size_t>(y0) * t.w + x0;
    const std::uint32_t stride = t.w;
#else
    g_pixels.resize(static_cast<std::size_t>(w) * (y1 - y0));
    std::uint32_t *out = g_pixels.data();
    const std::uint32_t stride = w;
#endif
    for (std::uint32_t y = y0; y < y1; ++y, out += stride) {
        read_row(t.psm, t.bp, t.bw, x0, y, w, g_row);
        if (is16(t.psm))
            for (std::uint32_t x = 0; x < w; ++x) g_row[x] = to_gl(t.psm, g_row[x]);
        std::memcpy(out, g_row, static_cast<std::size_t>(w) * 4);  // on the Vita, one block store into uncached memory
    }
#ifndef __vita__
    glTexSubImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(x0), static_cast<GLint>(y0), static_cast<GLsizei>(w), static_cast<GLsizei>(y1 - y0), GL_RGBA,
                    GL_UNSIGNED_BYTE, g_pixels.data());
#endif
    ++g_count.uploads;
    g_count.upload_px += static_cast<std::uint64_t>(w) * (y1 - y0);
    rc_drawn(t, static_cast<int>(x0), static_cast<int>(y0), static_cast<int>(x1), static_cast<int>(y1));
}

void forget_needed(Target &t) {
    for (std::uint32_t r = 0; r < 64; ++r)
        if (t.need >> r & 1) t.need_cols[r] = 0;
    t.need = 0;
}

// RAM changed GS memory bytes [first, end): t's pages there go to GL when it next uses t.
void mark_needed(Target &t, std::uint32_t first, std::uint32_t end) {
    const Pages p = pages_in(t, first, end);
    if (p.lo > p.hi) return;
    const std::uint32_t per_row = pages_per_row(t);
    for (std::uint32_t r = p.lo / per_row; r <= std::min<std::uint32_t>(p.hi / per_row, 63); ++r) {
        const std::uint64_t c = columns(p, r, per_row);
        if (!c) continue;
        t.need_cols[r] |= c;
        t.need |= 1ull << r;
    }
}

// Sends t's fresh blocks to GL (8 x 8 pixels each, from RAM) before GL draws into t or reads it.
void flush_fresh(Target &t) {
    if (!g_fresh_pages || !t.dirty || t.bp % 32) return;
    // Block b of a 32-bit page: its column of blocks (low 4 bits) and row; colour, then Z.
    static const auto kAt = [] {
        static const int kBlock32[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23}, {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
        static const int kBlockZ32[4][8] = {{24, 25, 28, 29, 8, 9, 12, 13}, {26, 27, 30, 31, 10, 11, 14, 15}, {16, 17, 20, 21, 0, 1, 4, 5}, {18, 19, 22, 23, 2, 3, 6, 7}};
        std::array<std::array<std::uint8_t, 32>, 2> at{};
        for (int y = 0; y < 4; ++y)
            for (int x = 0; x < 8; ++x) {
                at[0][kBlock32[y][x]] = static_cast<std::uint8_t>(y << 4 | x);
                at[1][kBlockZ32[y][x]] = static_cast<std::uint8_t>(y << 4 | x);
            }
        return at;
    }();
    const bool zfmt = t.psm == PSMZ32 || t.psm == PSMZ24;
    const std::uint32_t per_row = pages_per_row(t), first = t.bp / 32;
    for (std::uint32_t r = 0; r < 64; ++r) {
        if (!(t.dirty >> r & 1)) continue;
        for (std::uint32_t c = 0; c < per_row && c < 64; ++c) {
            const std::uint32_t p = first + r * per_row + c;
            if (!(t.cols[r] >> c & 1) || p >= kPages || !g_fresh[p]) continue;
            if (fresh_kind(t.psm)) {
                // PS2_GPU_FRESH_MERGE (default OFF; PS2_GPU_FRESH_MERGE=1: on): the blocks of one page go out as
                // rectangles made of exactly the fresh blocks (same pixels, from the same RAM, into the same
                // target; blocks do not overlap, so their order does not matter) instead of one upload each.
                static const bool merge = [] {
                    const char *e = std::getenv("PS2_GPU_FRESH_MERGE");
                    return e && *e && *e != '0';  // default OFF until a Vita run shows identical pictures (test 63 lesson)
                }();
                std::uint8_t grid[4] = {};  // per block row: bit x = block at (x, row) is fresh
                std::uint32_t blocks = 0;
                for (std::uint32_t b = 0; b < 32; ++b)
                    if (g_fresh[p] >> b & 1) {
                        const std::uint8_t at = kAt[zfmt][b];
                        if (merge) {
                            grid[at >> 4] |= static_cast<std::uint8_t>(1u << (at & 15u));
                            ++blocks;
                            continue;
                        }
                        const std::uint32_t x = c * 64 + (at & 15u) * 8, y = r * 32 + (at >> 4) * 8;
                        upload(t, x, y, x + 8, y + 8, kUpChanged);
                        ++g_count.fresh_sent;
                        ++g_gpu_notes.fresh_in;
                        ++g_gpu_notes.fresh_out;
                    }
                for (std::uint32_t by = 0; merge && by < 4; ++by)
                    for (std::uint32_t bx = 0; bx < 8;) {
                        if (!(grid[by] >> bx & 1)) {
                            ++bx;
                            continue;
                        }
                        std::uint32_t ex = bx;
                        while (ex < 8 && (grid[by] >> ex & 1)) ++ex;
                        const std::uint8_t run = static_cast<std::uint8_t>(((1u << ex) - 1) & ~((1u << bx) - 1));
                        std::uint32_t ey = by + 1;
                        while (ey < 4 && (grid[ey] & run) == run) ++ey;
                        for (std::uint32_t y = by; y < ey; ++y) grid[y] &= static_cast<std::uint8_t>(~run);
                        upload(t, c * 64 + bx * 8, r * 32 + by * 8, c * 64 + ex * 8, r * 32 + ey * 8, kUpChanged);
                        ++g_gpu_notes.fresh_out;
                        bx = ex;
                    }
                if (merge) {
                    g_count.fresh_sent += blocks;
                    g_gpu_notes.fresh_in += blocks;
                }
            }
            clear_fresh(p);
        }
    }
}

// Sends GL the pages of t that RAM changed: before GL draws into t or reads it. Many CPU
// writes cost one GPU wait this way, and only the pages written are sent (the others of a
// row may hold drawing RAM lacks).
void upload_needed(Target &t) {
    flush_fresh(t);
    if (!t.need) return;
    // A page GL holds drawing on is never sent whole: RAM changed only its fresh blocks there.
    for (std::uint32_t r = 0; r < 64; ++r)
        if ((t.need >> r & 1) && (t.dirty >> r & 1)) {
            t.need_cols[r] &= ~t.cols[r];
            if (!t.need_cols[r]) t.need &= ~(1ull << r);
        }
    if (!t.need) return;
    std::uint32_t pw, ph;
    page_dims(t.psm, pw, ph);
    // Pages the CPU draws in stay needed but are not sent (see g_cpu_page).
    std::uint64_t held[64] = {};
    bool holding = false;
    if (g_cpu_pages) {
        const std::uint32_t per_row = pages_per_row(t), base = t.bp * 256;
        for (std::uint32_t r = 0; r < 64; ++r) {
            if (!(t.need >> r & 1)) continue;
            for (std::uint32_t c = 0; c < 64; ++c) {
                if (!(t.need_cols[r] >> c & 1)) continue;
                const std::uint64_t at = base + static_cast<std::uint64_t>(r * per_row + c) * kPage;
                if (at < kMemorySize && cpu_hit(static_cast<std::uint32_t>(at), static_cast<std::uint32_t>(std::min<std::uint64_t>(at + kPage, kMemorySize)))) {
                    held[r] |= 1ull << c;
                    holding = true;
                }
            }
            t.need_cols[r] &= ~held[r];
            if (!t.need_cols[r]) t.need &= ~(1ull << r);
        }
    }
    for (std::uint32_t r = 0; r < 64;) {
        if (!(t.need >> r & 1)) {
            ++r;
            continue;
        }
        // Rows of pages with the same columns go in one piece.
        const std::uint64_t cols = t.need_cols[r];
        std::uint32_t e = r + 1;
        while (e < 64 && (t.need >> e & 1) && t.need_cols[e] == cols) ++e;
        for (std::uint32_t c = 0; c < 64;) {
            if (!(cols >> c & 1)) {
                ++c;
                continue;
            }
            std::uint32_t ce = c;
            while (ce < 64 && (cols >> ce & 1)) ++ce;
            upload(t, c * pw, r * ph, ce * pw, e * ph, kUpChanged);
            c = ce;
        }
        r = e;
    }
    forget_needed(t);
    if (holding)
        for (std::uint32_t r = 0; r < 64; ++r)
            if (held[r]) {
                t.need_cols[r] = held[r];
                t.need |= 1ull << r;
            }
}

// Hands the dirty pages among `want` to RAM (all of them by default).
#ifdef __vita__
// vitaGL fastpath patch (tools/vitagl-fastpath.patch): weak so an older libvitaGL still links.
extern "C" GLboolean vglReadTexRect(GLint, GLint, GLsizei, GLsizei, void *, uint32_t) __attribute__((weak));
extern "C" void vglReadTexRectStats(uint64_t *, uint64_t *, uint64_t *, uint64_t *) __attribute__((weak));
// PS2_GPU_BOUNCE=1 (default off): a download reads the target through a GPU transfer into uncached RAM instead of reading CDRAM by CPU.
const bool g_gpu_bounce = [] {
    const char *e = std::getenv("PS2_GPU_BOUNCE");
    return e && e[0] == '1';
}();
std::vector<std::uint32_t> g_bounce;
#endif

void download(Target &t, int why, Pages want = kAllPages) {
    if (!dirty_in(t, want)) return;
    // A CLUT or a CPU read of a scaled target needs its exact pixels, which GL no longer has: full size from now on.
    if (t.scaled && (why == kWhyClut || why == kWhyTransfer)) {
        demote_scale(t, why == kWhyClut ? "a CLUT is loaded from it" : "the CPU reads it back (image transfer)");
        return;
    }
    // Fresh blocks are newer in RAM than in GL: kept over the download, and the page then goes
    // to GL whole when it next uses t.
    std::vector<std::pair<std::uint32_t, std::array<std::uint8_t, 256>>> kept;
    if (g_fresh_pages && t.bp % 32 == 0) {
        const std::uint32_t per_row = pages_per_row(t), hi = std::min<std::uint32_t>(want.hi, per_row * 64 - 1);
        for (std::uint32_t k = want.lo; k <= hi; ++k) {
            const std::uint32_t p = t.bp / 32 + k;
            std::uint32_t r, c;
            if (p >= kPages || !g_fresh[p] || !page_dirty(t, p, r, c)) continue;
            for (std::uint32_t b = 0; b < 32; ++b)
                if (g_fresh[p] >> b & 1) {
                    kept.emplace_back();
                    kept.back().first = p * kPage + b * 256;
                    std::memcpy(kept.back().second.data(), memory() + kept.back().first, 256);
                }
        }
    }
    struct Restore {
        Target &t;
        std::vector<std::pair<std::uint32_t, std::array<std::uint8_t, 256>>> &kept;
        ~Restore() {
            for (const auto &k : kept) {
                std::memcpy(memory() + k.first, k.second.data(), 256);
                clear_fresh(k.first / kPage);
                mark_needed(t, k.first & ~(kPage - 1), (k.first & ~(kPage - 1)) + kPage);
            }
        }
    } restore{t, kept};
    const Timed timed(g_us.download, "downloads from GL", true);
    const Timed timed_why(g_why[why].us, "downloads from GL");
    gpu_wait_for(t, false, 1);
    // PS2_GS_DEBUG: every 32nd download whose GPU wait was avoided is checked: hash the rows, glFinish, hash again.
    const bool ew_check = g_wait_skipped && (++gsdbg::c.ew_skipped % 32 == 0) && gsdbg::on();
    std::uint32_t pw, ph;
    page_dims(t.psm, pw, ph);
    const std::uint32_t per_row = pages_per_row(t), base = t.bp * 256;
#ifdef __vita__
    // Straight from the texture memory: vitaGL's glReadPixels goes through a temporary
    // buffer as large as the target.
    glBindTexture(GL_TEXTURE_2D, t.tex);
    const std::uint32_t *texels = static_cast<const std::uint32_t *>(vglGetTexDataPointer(GL_TEXTURE_2D));
    auto texel_hash = [&] {
        std::uint64_t h = 1469598103934665603ull;
        for (std::uint32_t y = 0; y < std::min<std::uint32_t>(t.h, t.gh); ++y) {
            const std::uint32_t *row = texels + static_cast<std::size_t>(y) * t.gw;
            for (std::uint32_t x = 0; x < std::min<std::uint32_t>(t.w, t.gw); x += 7) h = (h ^ row[x]) * 1099511628211ull;
        }
        return h;
    };
    const std::uint64_t ew_before = ew_check ? texel_hash() : 0;
#else
    if (!g_read_fbo) glGenFramebuffers(1, &g_read_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_read_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.tex, 0);
#endif
    for (std::uint32_t r = want.lo / per_row; r <= std::min<std::uint32_t>(want.hi / per_row, 63); ++r) {
        if (!(t.dirty >> r & 1)) continue;
        const std::uint64_t cols = t.cols[r] & columns(want, r, per_row);
        if (!cols) continue;
        // Each run of consecutive dirty pages of the row in one go.
        for (std::uint32_t c = 0; c < 64;) {
            if (!(cols >> c & 1)) {
                ++c;
                continue;
            }
            std::uint32_t e = c;
            while (e < 64 && (cols >> e & 1)) ++e;
            const std::uint32_t x0 = c * pw, x1 = std::min(e * pw, t.w), y0 = r * ph, y1 = std::min((r + 1) * ph, t.h);
            const std::uint32_t first_page = r * per_row + c, end_page = r * per_row + e;
            c = e;
            if (x0 >= x1 || y0 >= y1) continue;
            const std::uint32_t w = x1 - x0;
#ifdef __vita__
            const std::uint32_t *in = texels + static_cast<std::size_t>(y0) * t.gw + x0;
            std::uint32_t stride = t.gw;
            bool bounced = false;
            if (g_gpu_bounce && !t.scaled && vglReadTexRect) {
                g_bounce.resize(static_cast<std::size_t>(w) * (y1 - y0));
                GLboolean got = GL_FALSE;
                glt::fence_kind(1);
                glt::sync([&] { got = vglReadTexRect(static_cast<GLint>(x0), static_cast<GLint>(y0), static_cast<GLsizei>(w), static_cast<GLsizei>(y1 - y0), g_bounce.data(), w * 4); });
                if (got) {
                    in = g_bounce.data();
                    stride = w;
                    bounced = true;
                }
            }
#else
            const std::uint32_t *in;
            std::uint32_t stride = w;
            if (!t.scaled) {
                g_pixels.resize(static_cast<std::size_t>(w) * (y1 - y0));
                glt::fence_kind(1);
                glReadPixels(static_cast<GLint>(x0), static_cast<GLint>(y0), static_cast<GLsizei>(w), static_cast<GLsizei>(y1 - y0), GL_RGBA, GL_UNSIGNED_BYTE,
                             g_pixels.data());
                in = g_pixels.data();
            }
#endif
            bool in_ram = false;  // rows already in cached memory (resampled)
#ifdef __vita__
            in_ram = bounced;
#endif
            (void)in_ram;
            if (t.scaled) {
#ifdef __vita__
                in = scaled_download(t, texels, x0, y0, x1, y1);
#else
                in = scaled_download(t, nullptr, x0, y0, x1, y1);
#endif
                stride = w;
                in_ram = true;
                ++g_rs_stats.up_n;
                g_rs_stats.up_px += static_cast<std::uint64_t>(w) * (y1 - y0);
            }
            for (std::uint32_t y = y0; y < y1; ++y, in += stride) {
#ifdef __vita__
                // Texture memory is uncached: one block copy per row reads it many times faster
                // than pixel by pixel.
                const std::uint32_t *src = in;
                if (!in_ram) {
                    std::memcpy(g_row, in, static_cast<std::size_t>(w) * 4);
                    src = g_row;
                }
#else
                const std::uint32_t *src = in;
#endif
                if (!is16(t.psm)) {
                    write_row(t.psm, t.bp, t.bw, x0, y, w, src);
                    continue;
                }
                for (std::uint32_t x = 0; x < w; ++x) g_row[x] = from_gl(t.psm, src[x]);
                write_row(t.psm, t.bp, t.bw, x0, y, w, g_row);
            }
            bump({base + first_page * kPage, base + end_page * kPage});
            // RAM now holds t's drawing there: other targets over these pages are behind.
            for (auto &o : g_targets)
                if (o.get() != &t && !o->stale && o->span.hits(base + first_page * kPage, base + end_page * kPage))
                    mark_needed(*o, base + first_page * kPage, base + end_page * kPage);
            const std::uint64_t px = static_cast<std::uint64_t>(w) * (y1 - y0);
            g_why[why].px += px;
            g_count.download_px += px;
        }
        t.cols[r] &= ~cols;
        if (!t.cols[r]) t.dirty &= ~(1ull << r);
    }
#ifdef __vita__
    if (ew_check) {  // the wait was avoided: really wait now and see whether the texels moved under the copy
        gpu_wait();
        ++gsdbg::c.ew_checks;
        if (texel_hash() != ew_before) {
            ++gsdbg::c.ew_bad;
            std::fprintf(stderr, "[gsdbg] STALE DOWNLOAD: target bp %u bw %u psm %02X (%s) changed while the GPU wait was skipped; last drawn: %s\n", t.bp, t.bw, t.psm, kWhyName[why], drew_text(t));
        }
    }
#endif
    ++g_why[why].n;
    ++g_count.downloads;
    trace("  download from bp %u bw %u psm %02X pages %u-%u (%s), last drawn: %s", t.bp, t.bw, t.psm, want.lo, std::min(want.hi, 9999u), kWhyName[why], drew_text(t));
    if (why == kWhyClut && g_why[kWhyClut].n >= kTraceAfter) start_trace("CLUT download", g_why[kWhyClut].n);
}

// Every GXM render target that may exist: slots, the two scratch copies, the display, and
// framebuffers deleted or resized in the last frames that vitaGL has not freed yet.
std::size_t render_targets() {
    std::size_t n = g_slots.size() + 3;
    for (std::uint32_t d : g_deleted) n += d;
    return n;
}

// Forgets target i (its pixels must be in RAM already); its slot becomes free.
void drop_target(std::size_t i) {
    Target &t = *g_targets[i];
    if (g_gpu_clut.on && g_gpu_clut.t == &t) materialize_clut(kClutDropped);
    if (g_read_copy.of == &t) g_read_copy.of = nullptr;
    if (t.slot >= 0 && g_slots[t.slot].owner == &t) g_slots[t.slot].owner = nullptr;
    glDeleteTextures(1, &t.tex);
    g_targets.erase(g_targets.begin() + static_cast<std::ptrdiff_t>(i));
}

// PS2_KEEP_DEPTH (default off): a target's depth lives only on the GPU with its framebuffer slot, so a target that had to be made again for more
// rows (find_target: download, drop, make) started with a fresh Z buffer; on the PS2 Z stays in VRAM. With the switch a target's texture (and so its
// slot and depth buffer, which are sized by the texture) is made at least min(512 rows, what VRAM leaves from its base) high, so a draw that
// needs more rows grows it in place and the depth survives.
bool keep_depth_on() {
    static const bool on = [] {
        const char *e = std::getenv("PS2_KEEP_DEPTH");
        const bool b = e && *e && *e != '0';
        std::fprintf(stderr, "[hw] PS2_KEEP_DEPTH %s (targets get up to 512 rows of texture at once so growing keeps their depth)\n", b ? "on" : "off");
        return b;
    }();
    return on;
}

// PS2_DEPTH_PER_ZBP (default off): depth buffers keyed by (ZBP, ZPSM, width) instead of one per framebuffer slot, so two Z buffers drawn into one
// colour target no longer see each other's Z, and Z survives a slot being lent to another target (the PS2 keeps Z in VRAM at ZBP). A draw that uses depth
// attaches the right renderbuffer to its slot's framebuffer (attachment swap, no extra framebuffers: those cost GXM render targets on the Vita).
bool depth_per_zbp_on() {
    static const bool on = [] {
        const char *e = std::getenv("PS2_DEPTH_PER_ZBP");
        const bool b = e && *e && *e != '0';
        std::fprintf(stderr, "[hw] PS2_DEPTH_PER_ZBP %s (depth buffers keyed by ZBP, ZPSM and width)\n", b ? "on" : "off");
        return b;
    }();
    return on;
}
// PS2_GPU_GROW (default off): a target that needs more rows than its texture has is grown on the GPU (new taller texture, colour copied by a draw)
// instead of find_target's download, drop and make again; the Target object stays, so its RAM / dirty / need bookkeeping stays as it was.
bool gpu_grow_on() {
    static const bool on = [] {
        const char *e = std::getenv("PS2_GPU_GROW");
        const bool b = e && *e && *e != '0';
        std::fprintf(stderr, "[hw] PS2_GPU_GROW %s (targets grow by a GPU copy instead of a download)\n", b ? "on" : "off");
        return b;
    }();
    return on;
}
struct ZDepthStats {
    std::uint64_t made = 0, remade = 0, attaches = 0, gpu_grows = 0, gpu_grow_failed = 0;
} g_zstats, g_zstats_shown;

std::uint32_t texture_rows(std::uint32_t height) {
    std::uint32_t rows = 64;
    while (rows < height) rows *= 2;
    return rows;
}

// Nothing in the renderer uses stencil: on the Vita the depth buffer is DF32M alone (vitaGL
// adds 1 byte of stencil a pixel for a format with stencil, loaded and stored with it).
#ifdef __vita__
constexpr GLenum kDepthFormat = GL_DEPTH_COMPONENT24;
#else
constexpr GLenum kDepthFormat = GL_DEPTH24_STENCIL8;
#endif

void clear_depth() {
    glDisable(GL_SCISSOR_TEST);
    glDepthMask(GL_TRUE);
    glClearDepthf(0.0f);
    glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    g_gpu_busy = true;
}

// t's lend gets its depth buffer, cleared as a lend's depth always started (its framebuffer
// must be bound; the caller sets the scissor again).
void depth_on(Target &t) {
    if (t.slot < 0) return;
    Slot &l = g_slots[t.slot];
    if (l.depth_on) return;
    l.depth_on = true;
#ifdef __vita__
    vglSetFramebufferDepthOff(l.fbo, GL_FALSE);
#endif
    clear_depth();
    ++g_count.depth_on;
}

// PS2_DEPTH_PER_ZBP: the pool of Z renderbuffers. On the Vita a renderbuffer must match its colour texture exactly, so there the key includes the rows
// (a grown target gets a new Z buffer); elsewhere a Z buffer is made at least 512 rows tall (unscaled) so growing a target keeps its Z.
struct ZDepth {
    std::uint32_t zbp, zpsm, w, rows;
    GLuint rb;
    std::uint64_t used;
};
std::vector<ZDepth> g_zdepth;
#ifdef __vita__
constexpr std::size_t kZDepthMax = 8;
#else
constexpr std::size_t kZDepthMax = 24;
#endif

void attach_depth(Slot &l, GLuint rb) {
    if (l.attached == rb) return;
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb);
#ifndef __vita__
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb);
#endif
    l.attached = rb;
}

void zdepth_forget(std::size_t i) {
    for (Slot &l : g_slots)
        if (l.attached == g_zdepth[i].rb) l.attached = 0;
    glDeleteRenderbuffers(1, &g_zdepth[i].rb);
    g_zdepth.erase(g_zdepth.begin() + static_cast<std::ptrdiff_t>(i));
}

void zdepth_reset() {
    while (!g_zdepth.empty()) zdepth_forget(g_zdepth.size() - 1);
}

// t's framebuffer is bound: gives it the Z buffer for s.zbp / s.zpsm (cleared when new).
void depth_attach(Target &t, const Setup &s) {
    if (t.slot < 0) return;
    Slot &l = g_slots[t.slot];
    if (!l.depth_on) {
        l.depth_on = true;
#ifdef __vita__
        vglSetFramebufferDepthOff(l.fbo, GL_FALSE);
#endif
        ++g_count.depth_on;
    }
#ifdef __vita__
    const std::uint32_t want_rows = t.gh;
#else
    const std::uint32_t want_rows = t.scaled ? t.gh : std::max<std::uint32_t>(t.gh, 512);
#endif
    std::size_t at = g_zdepth.size();
    bool remake = false;
    for (std::size_t i = 0; i < g_zdepth.size(); ++i) {
        const ZDepth &z = g_zdepth[i];
        if (z.zbp != s.zbp || z.zpsm != s.zpsm || z.w != t.gw) continue;
#ifdef __vita__
        if (z.rows != t.gh) continue;
#else
        if (z.rows < t.gh) {
            at = i, remake = true;  // too short (a target grew past it): made again, Z lost
            break;
        }
#endif
        at = i;
        break;
    }
    bool fresh = false;
    if (at == g_zdepth.size() || remake) {
        if (remake) {
            ++g_zstats.remade;
            zdepth_forget(at);
        } else {
            ++g_zstats.made;
            if (g_zdepth.size() >= kZDepthMax) {
                std::size_t old = 0;
                for (std::size_t i = 1; i < g_zdepth.size(); ++i)
                    if (g_zdepth[i].used < g_zdepth[old].used) old = i;
                zdepth_forget(old);
            }
        }
        ZDepth z{s.zbp, s.zpsm, t.gw, want_rows, 0, 0};
        glGenRenderbuffers(1, &z.rb);
        glBindRenderbuffer(GL_RENDERBUFFER, z.rb);
        glRenderbufferStorage(GL_RENDERBUFFER, kDepthFormat, static_cast<GLsizei>(z.w), static_cast<GLsizei>(z.rows));
        g_zdepth.push_back(z);
        at = g_zdepth.size() - 1;
        fresh = true;
    }
    g_zdepth[at].used = ++g_use_clock;
    if (l.attached != g_zdepth[at].rb) ++g_zstats.attaches;
    attach_depth(l, g_zdepth[at].rb);
    if (fresh) clear_depth();
}

// The framebuffer target t draws through, 0 if no render target can be had right now.
GLuint target_fbo(Target &t) {
    const Timed timed(g_us.fbo, "framebuffer setup");
    gpu_drew(t);  // every path below returns a framebuffer GL then draws into
    if (t.slot >= 0 && g_slots[t.slot].owner == &t) {
        g_slots[t.slot].used = ++g_use_clock;
        return g_slots[t.slot].fbo;
    }
    // A free slot of this size, else a new one, else the least recently used of this size, else
    // (resizing it costs a render target too) the least recently used of any size.
    int pick = -1, same = -1, any = -1;
    for (int i = 0; i < static_cast<int>(g_slots.size()); ++i) {
        const Slot &l = g_slots[i];
        const bool fits = l.w == t.gw && l.h == t.gh;
        if (fits && !l.owner) pick = i;
        if (fits && (same < 0 || l.used < g_slots[same].used)) same = i;
        if (any < 0 || l.used < g_slots[any].used) any = i;
    }
    const bool room = render_targets() + 1 <= kRenderTargets;
    if (pick < 0 && g_slots.size() < kSlots && room) {
        Slot l;
        l.w = t.gw;
        l.h = t.gh;
        glGenRenderbuffers(1, &l.depth);
        glBindRenderbuffer(GL_RENDERBUFFER, l.depth);
        glRenderbufferStorage(GL_RENDERBUFFER, kDepthFormat, static_cast<GLsizei>(l.w), static_cast<GLsizei>(l.h));
        glGenFramebuffers(1, &l.fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, l.fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.tex, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, l.depth);
#ifndef __vita__
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, l.depth);
#endif
        const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            std::fprintf(stderr, "[hw] framebuffer %ux%u incomplete (%04X)\n", l.w, l.h, status);
            glDeleteFramebuffers(1, &l.fbo);
            glDeleteRenderbuffers(1, &l.depth);
            ++g_deleted[g_deleted_at];
            return 0;
        }
        l.attached = l.depth;
        g_slots.push_back(l);
        pick = static_cast<int>(g_slots.size()) - 1;
    } else if (pick < 0 && same >= 0) {
        pick = same;
    } else if (pick < 0 && any >= 0 && room) {
        pick = any;
        g_slots[pick].w = t.gw;  // vitaGL replaces the render target of a resized framebuffer
        g_slots[pick].h = t.gh;
        glBindRenderbuffer(GL_RENDERBUFFER, g_slots[pick].depth);
        glRenderbufferStorage(GL_RENDERBUFFER, kDepthFormat, static_cast<GLsizei>(t.gw), static_cast<GLsizei>(t.gh));
        ++g_deleted[g_deleted_at];
        ++g_resized;
    }
    if (pick < 0) {
        if (!g_starved++) std::fprintf(stderr, "[hw] out of GXM render targets: skipping draws until vitaGL frees some (wanted %ux%u)\n", t.gw, t.gh);
        return 0;
    }
    Slot &l = g_slots[pick];
    l.owner = &t;
    l.used = ++g_use_clock;
    t.slot = pick;
    ++g_lent;
    glBindFramebuffer(GL_FRAMEBUFFER, l.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.tex, 0);
    if (depth_per_zbp_on()) attach_depth(l, l.depth);  // a pooled Z buffer may not fit this colour size: a draw that needs Z attaches its own again
    // Depth starts cleared, as for a new target: now, or at the first pass that needs it.
    if (depth_always()) {
        l.depth_on = true;
        clear_depth();
    } else {
        l.depth_on = false;
#ifdef __vita__
        vglSetFramebufferDepthOff(l.fbo, GL_TRUE);
#endif
    }
    return l.fbo;
}

Target *make_target(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t height) {
    auto made = std::make_unique<Target>();
    Target &t = *made;
    t.bp = bp;
    t.bw = bw;
    t.psm = psm;
    t.w = bw * 64;
    t.h = height;
    t.ah = texture_rows(height);
    if (keep_depth_on() && t.ah < 512) {
        std::uint32_t pw, ph;
        page_dims(psm, pw, ph);
        const std::uint32_t pages_left = bp < 16384u ? (16384u - bp) / 32u : 0u;
        const std::uint32_t vram_rows = bw ? pages_left / bw * ph : 0u;
        std::uint32_t want = 512;
        while (want > t.ah && want > vram_rows) want /= 2;  // a power of two, as texture_rows makes them
        t.ah = std::max(t.ah, want);
    }
    t.span = span_of(bp, bw, psm, 0, 0, t.w, t.h);
    t.uid = ++g_target_uids;
    t.stale = true;  // filled from RAM by find_target
    t.gw = t.w, t.gh = t.ah;
    if (const int k = scale_for(bp, bw, psm, t.w, t.ah); k < 8) {
        t.scaled = true, t.sk = k;
        t.gw = rscale::gl_size(t.w, k), t.gh = rscale::gl_size(t.ah, k);
        ++g_rs_stats.made;
        static int said = 0;
        if (++said <= 8 || (said & (said - 1)) == 0)
            std::fprintf(stderr, "[hw] render scale: target bp %u bw %u psm %02X h %u drawn at %d/8 = %.3f: texture %ux%u instead of %ux%u (made %d)\n", bp, bw, psm, height,
                         k, k / 8.0, t.gw, t.gh, t.w, t.ah, said);
    }
    glGenTextures(1, &t.tex);
    glBindTexture(GL_TEXTURE_2D, t.tex);
    texture_params(GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(t.gw), static_cast<GLsizei>(t.gh), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    ++g_count.targets;
    g_targets.push_back(std::move(made));
    return g_targets.back().get();
}

// Gives a scaled target back its full size, for good (its base is kept at 1.0 from now on): its pixels go to RAM (resampled up, the
// last time), its texture is made again full size and filled from RAM. In place, so pointers to the target stay good.
void demote_scale(Target &t, const char *why) {
    if (!t.scaled) return;
    ++g_rs_stats.demoted;
    if (std::find(g_rs.refused.begin(), g_rs.refused.end(), rs_key(t)) == g_rs.refused.end()) g_rs.refused.push_back(rs_key(t));
    std::fprintf(stderr, "[hw] render scale: bp %u bw %u psm %02X goes back to full size (%s); this base stays at 1.0\n", t.bp, t.bw, t.psm, why);
    download(t, kWhyEvict);  // t.scaled is still set: the pixels GL has come up to RAM
    if (g_gpu_clut.on && g_gpu_clut.t == &t) materialize_clut(kClutDropped);
    if (g_read_copy.of == &t) g_read_copy.of = nullptr;
    if (t.slot >= 0 && g_slots[t.slot].owner == &t) g_slots[t.slot].owner = nullptr;
    t.slot = -1;
    glDeleteTextures(1, &t.tex);
    t.scaled = false, t.sk = 8, t.gw = t.w, t.gh = t.ah;
    glGenTextures(1, &t.tex);
    glBindTexture(GL_TEXTURE_2D, t.tex);
    texture_params(GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(t.gw), static_cast<GLsizei>(t.gh), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    upload(t, 0, 0, t.w, t.h, kUpNew);
    forget_needed(t);
}

// Drops the least recently used targets beyond kTargetPixels (their pixels go to RAM first).
void evict_targets(const Target *keep) {
    for (;;) {
        std::uint64_t total = 0;
        std::size_t oldest = g_targets.size();
        for (std::size_t i = 0; i < g_targets.size(); ++i) {
            const Target &t = *g_targets[i];
            total += static_cast<std::uint64_t>(t.gw) * t.gh;
            // Nor the target holding the kept CLUTs the batch being drawn reads.
            if (&t != keep && !(g_batch.s.gpu_clut && t.uid == g_batch.s.gpu_clut) && (oldest == g_targets.size() || t.used < g_targets[oldest]->used)) oldest = i;
        }
        if (total <= kTargetPixels || oldest == g_targets.size()) return;
        download(*g_targets[oldest], kWhyEvict);
        drop_target(oldest);
    }
}

// Pages a target takes over from another of the same format, copied on the GPU instead of
// going through RAM (test 26): in a race GT4 draws a 128 x 256 picture (bp 6720 bw 2) over
// the first pages of its 640 x 448 frame (bp 6720 bw 10) and back every frame, and each way
// was a download that waited for the GPU and then an upload (test 25: 47 times each way in
// 30 s). Calls f(o page k, row, column, source x, y, t's row, column, x, y) for each page of
// `shared` GL drew in o; false when one of them cannot be copied (then none is).
template <class F> bool each_move(const Target &o, const Target &t, Pages shared, F f) {
    if (o.psm != t.psm || o.sk != t.sk) return false;  // a scaled and a full-size target go through RAM (resampled)
    const std::int64_t diff = static_cast<std::int64_t>(o.bp) - static_cast<std::int64_t>(t.bp);  // blocks; 32 a page
    if (diff % 32) return false;
    std::uint32_t pw, ph;
    page_dims(o.psm, pw, ph);
    const std::uint32_t oper = pages_per_row(o), tper = pages_per_row(t);
    for (std::uint32_t r = shared.lo / oper; r <= std::min<std::uint32_t>(shared.hi / oper, 63); ++r) {
        if (!(o.dirty >> r & 1)) continue;
        const std::uint64_t cols = o.cols[r] & columns(shared, r, oper);
        for (std::uint32_t c = 0; c < 64; ++c) {
            if (!(cols >> c & 1)) continue;
            if ((o.need >> r & 1) && (o.need_cols[r] >> c & 1)) {
                // PS2_MOVE_NEED: on a page GL holds drawing on, a need bit is only what a CPU write left: its fresh blocks (move_pages
                // sends them first, flush_fresh) or its pixels (apply_written already sent them); a page is never sent whole over drawing.
                if (!move_need_on() || g_cpu_pages) return false;  // RAM changed there too
            }
            const std::int64_t kt = static_cast<std::int64_t>(r) * oper + c + diff / 32;
            if (kt < 0) return false;
            const std::uint32_t tr = static_cast<std::uint32_t>(kt) / tper, tc = static_cast<std::uint32_t>(kt) % tper;
            const std::uint32_t ox = c * pw, oy = r * ph, tx = tc * pw, ty = tr * ph;
            if (tr >= 64 || tc >= 64 || ox + pw > o.w || oy + ph > o.h || tx + pw > t.w || ty + ph > t.h) return false;
            if (!f(r * oper + c, r, c, ox, oy, tr, tc, tx, ty)) return false;
        }
    }
    return true;
}

bool can_move(const Target &o, const Target &t, Pages shared) {
    if (no_page_moves()) return false;
    if (o.sk != t.sk && o.psm == t.psm) ++g_rs_stats.moves_refused;
    return each_move(o, t, shared, [](std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
                                      std::uint32_t) { return true; });
}

// t's pages that come from o by move_pages need not come from RAM first.
void skip_moved_uploads(const Target &o, Target &t, Pages shared) {
    each_move(o, t, shared, [&](std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t tr, std::uint32_t tc, std::uint32_t,
                                std::uint32_t) {
        t.need_cols[tr] &= ~(1ull << tc);
        if (!t.need_cols[tr]) t.need &= ~(1ull << tr);
        return true;
    });
}

void move_pages(Target &o, Target &t, Pages shared) {
    flush_fresh(o);  // what moves must be what RAM and GL hold together
    const GLuint fbo = target_fbo(t);
    if (!fbo) {  // no render target for t right now: through RAM, as before
        download(o, kWhyOverlap, shared);
        upload_needed(t);
        return;
    }
    const Timed timed(g_us.copy, "target copies");
    std::uint32_t pw, ph;
    page_dims(o.psm, pw, ph);
    static std::vector<float> quads;
    quads.clear();
    const float tw = static_cast<float>(t.w), th = static_cast<float>(t.ah), sw = static_cast<float>(o.w), sh = static_cast<float>(o.ah);
    std::uint32_t moved = 0;
    each_move(o, t, shared, [&](std::uint32_t k, std::uint32_t r, std::uint32_t c, std::uint32_t ox, std::uint32_t oy, std::uint32_t tr, std::uint32_t tc,
                                std::uint32_t tx, std::uint32_t ty) {
        if (g_gpu_clut.on && g_gpu_clut.t == &t && clut_hits(static_cast<int>(tx), static_cast<int>(ty), static_cast<int>(tx + pw), static_cast<int>(ty + ph)))
            materialize_clut(kClutDrawnOver);
        const float ax = static_cast<float>(tx) / tw * 2 - 1, bx = static_cast<float>(tx + pw) / tw * 2 - 1;
        const float ay = static_cast<float>(ty) / th * 2 - 1, by = static_cast<float>(ty + ph) / th * 2 - 1;
        const float u0 = static_cast<float>(ox) / sw, u1 = static_cast<float>(ox + pw) / sw, v0 = static_cast<float>(oy) / sh, v1 = static_cast<float>(oy + ph) / sh;
        const float q[24] = {ax, ay, u0, v0, bx, ay, u1, v0, ax, by, u0, v1, bx, ay, u1, v0, bx, by, u1, v1, ax, by, u0, v1};
        quads.insert(quads.end(), q, q + 24);
        // t holds the page now; o's copy of it is behind (o gets it back from t, or from RAM).
        o.cols[r] &= ~(1ull << c);
        if (!o.cols[r]) o.dirty &= ~(1ull << r);
        mark_needed(o, o.bp * 256 + k * kPage, o.bp * 256 + (k + 1) * kPage);
        t.cols[tr] |= 1ull << tc;
        t.dirty |= 1ull << tr;
        t.need_cols[tr] &= ~(1ull << tc);
        if (!t.need_cols[tr]) t.need &= ~(1ull << tr);
        ++moved;
        return true;
    });
    if (!moved) return;
    if (g_read_copy.of == &t) g_read_copy.of = nullptr;
    gpu_drew(t);
    gpu_sampled(o);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    gpu_time::label(fbo, t.bp, t.bw, t.psm, t.h, t.sk);
    if (fbo != g_last_fbo) {
        g_last_fbo = fbo;
        ++g_count.fb_switches;
        g_count.fb_switch_px += static_cast<std::uint64_t>(t.gw) * t.gh;
    }
    glViewport(0, 0, static_cast<GLsizei>(t.gw), static_cast<GLsizei>(t.gh));
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glUseProgram(g_copy);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, o.tex);
    texture_params(GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, quads.data());
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, quads.data() + 2);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(moved * 6));
    g_gpu_busy = true;
    g_count.moved_pages += moved;
    ++g_count.moved_batches;
    {
        char key[256];
        std::snprintf(key, sizeof key, "bp %u bw %u psm %02X h %u (last %s) into bp %u bw %u psm %02X h %u", o.bp, o.bw, o.psm, o.h, drew_text(o), t.bp, t.bw, t.psm, t.h);
        g_move_from[key] += moved;
    }
    trace("  %u pages of bp %u bw %u psm %02X copied on the GPU into bp %u bw %u (pages %u-%u)", moved, o.bp, o.bw, o.psm, t.bp, t.bw, shared.lo,
          std::min(shared.hi, 9999u));
}

// PS2_GPU_GROW: t (rows h of its texture are valid, its texture has ah < height rows) gets a taller texture with its colour copied on the GPU. The Target
// stays the same object (pointers, uid, dirty / need bookkeeping, kept CLUT stay as they are): rows below h hold what they held, the rows from h up are
// filled from RAM by the caller (upload kUpGrow) as for a target grown inside its texture. false: nothing changed, the caller does the old download.
bool grow_on_gpu(Target &t, std::uint32_t height) {
    if (t.scaled || !g_copy) return false;
    const GLuint old_tex = t.tex;
    const std::uint32_t old_ah = t.ah, old_gh = t.gh, old_h = t.h;
    const int old_slot = t.slot;
    std::uint32_t ah = texture_rows(height);
    if (keep_depth_on() && ah < 512) ah = 512;
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    texture_params(GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(t.gw), static_cast<GLsizei>(ah), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    if (t.slot >= 0 && g_slots[t.slot].owner == &t) g_slots[t.slot].owner = nullptr;
    t.slot = -1;
    t.tex = tex, t.ah = ah, t.gh = ah;
    const GLuint fbo = target_fbo(t);
    if (!fbo) {
        t.tex = old_tex, t.ah = old_ah, t.gh = old_gh;
        t.slot = old_slot;  // owner is gone: target_fbo lends again later
        glDeleteTextures(1, &tex);
        ++g_zstats.gpu_grow_failed;
        return false;
    }
    gpu_sampled(t);  // the old texture is read
    const Timed timed(g_us.copy, "target copies");
    const float th = static_cast<float>(ah), sh = static_cast<float>(old_ah);
    const float ay = -1.0f, by = static_cast<float>(old_h) / th * 2 - 1, v1 = static_cast<float>(old_h) / sh;
    const float q[16] = {-1, ay, 0, 0, 1, ay, 1, 0, -1, by, 0, v1, 1, by, 1, v1};
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    gpu_time::label(fbo, t.bp, t.bw, t.psm, t.h, t.sk);
    if (fbo != g_last_fbo) {
        g_last_fbo = fbo;
        ++g_count.fb_switches;
        g_count.fb_switch_px += static_cast<std::uint64_t>(t.gw) * t.gh;
    }
    glViewport(0, 0, static_cast<GLsizei>(t.gw), static_cast<GLsizei>(t.gh));
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glUseProgram(g_copy);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, old_tex);
    texture_params(GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, q);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, q + 2);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    g_gpu_busy = true;
    gpu_drew(t);
    if (g_read_copy.of == &t) g_read_copy.of = nullptr;
    glDeleteTextures(1, &old_tex);
    ++g_zstats.gpu_grows;
    trace("  bp %u bw %u psm %02X grown on the GPU from %u to %u rows (texture %u to %u)", t.bp, t.bw, t.psm, old_h, height, old_ah, ah);
    return true;
}

// The target for frame buffer bp/bw/psm, at least `height` rows, holding what RAM holds.
// One target owns any page at a time: others that overlap it hand their pixels to RAM and
// go stale (kept, and reloaded when drawn into again).
Target *find_target(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t height) {
    const RenderDoing doing("draw setup: finding the target");
    std::uint32_t pw, ph;
    page_dims(psm, pw, ph);
    height = std::min<std::uint32_t>((std::max<std::uint32_t>(height, 1) + ph - 1) / ph * ph, 2048);
    Target *found = nullptr;
    std::uint32_t grown_from = 0;  // rows the target had before growing in place
    for (std::size_t i = 0; i < g_targets.size(); ++i) {
        Target &t = *g_targets[i];
        if (t.bp != bp || t.bw != bw || t.psm != psm) continue;
        if (t.h >= height) {
            found = &t;
        } else if (t.ah >= height) {
            // Grows on its own surface: the new rows come from RAM below.
            grown_from = t.h;
            ++g_count.regrows_in_place;
            t.h = height;
            t.span = span_of(bp, bw, psm, 0, 0, t.w, t.h);
            found = &t;
        } else if (gpu_grow_on() && grow_on_gpu(t, height)) {
            grown_from = t.h;
            ++g_count.regrows_in_place;
            t.h = height;
            t.span = span_of(bp, bw, psm, 0, 0, t.w, t.h);
            found = &t;
        } else {
            ++g_count.regrows;
            download(t, kWhyGrow);  // grows: made again below and filled from RAM
            drop_target(i);
        }
        break;
    }
    if (!found && !(found = make_target(bp, bw, psm, height))) return nullptr;
    // Pages found shares with other targets: their drawing goes to RAM, and from there to
    // found (download marks them needed by every other target over them), or straight to
    // found on the GPU (move_pages) once found has what RAM has for it.
    struct Move {
        Target *o;
        Pages p;
    };
    constexpr int kMoves = 8;
    Move moves[kMoves];
    int nmoves = 0;
    for (auto &o : g_targets) {
        if (o.get() == found || o->stale || !o->span.hits(found->span.first, found->span.end)) continue;
        const Pages shared = pages_in(*o, found->span.first, found->span.end);
        if (!dirty_in(*o, shared)) continue;
        if (nmoves < kMoves && can_move(*o, *found, shared)) {
            moves[nmoves++] = {o.get(), shared};
            skip_moved_uploads(*o, *found, shared);
        } else {
            download(*o, kWhyOverlap, shared);
        }
        const Overlap key{found->bp, found->bw, found->psm, found->h, o->bp, o->bw, o->psm, o->h, 0};
        auto it = std::find_if(g_overlaps.begin(), g_overlaps.end(), [&](const Overlap &v) {
            return v.bp == key.bp && v.bw == key.bw && v.psm == key.psm && v.h == key.h && v.obp == key.obp && v.obw == key.obw && v.opsm == key.opsm && v.oh == key.oh;
        });
        if (it == g_overlaps.end()) it = g_overlaps.insert(g_overlaps.end(), key);
        ++it->n;
    }
    if (found->stale) {
        upload(*found, 0, 0, found->w, found->h, kUpNew);
        found->stale = false;
        forget_needed(*found);
    } else {
        if (grown_from) upload(*found, 0, grown_from, found->w, found->h, kUpGrow);
        upload_needed(*found);
    }
    for (int i = 0; i < nmoves; ++i) move_pages(*moves[i].o, *found, moves[i].p);
    found->used = ++g_use_clock;
    evict_targets(found);
    return found;
}

// Small PSMCT32 writes that do not cover whole blocks, over pages a 32-bit target holds
// drawing on (test 49): instead of reading the page back first, the written pixels go to GL
// by themselves once RAM has them (apply_written). Was about 100 read-backs per 30 s in a race
// (8 x 2 and 24 x 24 patches into GT4's small HUD targets). PS2_NO_PARTIAL=1: read back as before.
struct PartialWrite {
    Target *t;
    std::uint32_t x0, y0, x1, y1;
    std::uint8_t mask = 0xF;  // channels the pixels' RAM bytes replace (PS2_UPLOAD_TO_TARGET)
};
std::vector<PartialWrite> g_partial;
void upload(Target &t, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1, int why);

void apply_written() {
    if (!g_partial.empty()) {
        // g_written's spans are marked first (below) only for targets that do not hold the
        // page; GL's copy of a page it drew on gets just the written pixels here.
        std::vector<PartialWrite> todo;
        todo.swap(g_partial);
        for (const PartialWrite &w : todo)
            for (auto &tp : g_targets)
                if (tp.get() == w.t && !w.t->stale) {
                    g_up_mask = w.mask;
                    upload(*w.t, w.x0, w.y0, w.x1, w.y1, kUpChanged);
                    g_up_mask = 0xF;
                    ++g_count.partial_sent;
                }
    }
    if (g_written.empty()) return;
    for (const Span &w : g_written) {
            bump(w);
        for (auto &tp : g_targets) {
            Target &t = *tp;
            if (!t.stale && t.span.hits(w.first, w.end)) mark_needed(t, w.first, w.end);
        }
    }
    g_written.clear();
}

// ---------------------------------------------------------------- textures

struct Bound {
    GLuint tex = 0;
    float norm_w = 1, norm_h = 1, off_x = 0, off_y = 0;
    bool direct = false, rgb24 = false, palette = false, remap = false, remap4 = false;  // remap4: PSMT4 (make_remap4_table)
    bool zswap = false, alpha_index = false;  // kZSwap, kAlphaIdx (with direct)
    bool scaled_src = false;                  // direct from a scaled target (render scale): sampled with the linear filter
    float palette_row = 0;  // u_palrow
    float rp[4] = {};       // u_rp, for remap
    GLuint pal_tex = 0;     // the target holding a kept CLUT (kPalTarget), else g_palettes is used
    float pc[4] = {};       // u_pc
};

// ---- Track C: PS2_CLUT_CACHE (default OFF). A batch resolves its palette (palette_row, texel) when it is flushed, from
// g_state.clut, so every CLUT load had to flush the open batch first (test 62: 6-19 s of 30 s). With the cache on, a CLUT
// load that does not touch the open batch's destination copies g_state.clut to g_clut_snap just before it changes, leaves
// the batch open, and the batch's flush reads the copy (clut_now). The batch's Setup holds the CLUT's content hash, so a
// draw with other colours cannot join it: it ends the batch first, whose flush clears the copy.
bool clut_cache_on() {
    static const bool on = [] {
        const char *e = std::getenv("PS2_CLUT_CACHE");
        const bool b = e && *e && *e != '0';
        std::fprintf(stderr, "[hw] PS2_CLUT_CACHE %s (open batches stay open over CLUT loads, palette copied)\n", b ? "on" : "off");
        return b;
    }();
    return on;
}
std::uint32_t g_clut_snap[512];
bool g_clut_snap_live = false;  // g_clut_snap holds the CLUT the open batch's draws saw
bool g_clut_in_flush = false;   // a batch with a copy is being drawn: read the copy
std::uint64_t g_clut_cache_spared = 0, g_clut_cache_spared_shown = 0;  // flushes not made
inline const std::uint32_t *clut_now() { return g_clut_in_flush ? g_clut_snap : g_state.clut; }
struct ClutSnapScope {  // in flush(): the batch being drawn reads its copy; afterwards the copy is gone
    ClutSnapScope() {
        g_clut_in_flush = g_clut_snap_live;
        if (g_clut_snap_live) ++gsdbg::c.cc_snap_flushes;
    }
    ~ClutSnapScope() { g_clut_in_flush = g_clut_snap_live = false; }
};

std::uint32_t texel(const Setup &s, std::uint32_t raw) {
    switch (s.tpsm) {
    case PSMCT32: case PSMZ32: return raw;
    case PSMCT24: case PSMZ24: return (raw & 0xFFFFFFu) | (((s.aem && !(raw & 0xFFFFFFu)) ? 0u : s.ta0) << 24);
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return expand16(raw, s.ta0, s.ta1, s.aem);
    case PSMT8: case PSMT8H: {
        const std::uint32_t e = clut_now()[raw & 255u];
        return s.cpsm == PSMCT32 || s.cpsm == PSMCT24 ? e : expand16(e, s.ta0, s.ta1, s.aem);
    }
    case PSMT4: case PSMT4HL: case PSMT4HH: {
        const std::uint32_t e = clut_now()[((s.csa & 15u) * 16u + (raw & 15u)) & 511u];
        return s.cpsm == PSMCT32 || s.cpsm == PSMCT24 ? e : expand16(e, s.ta0, s.ta1, s.aem);
    }
    default: return raw;
    }
}

// texel() for a row in place, with the format decided once.
void texels(const Setup &s, std::uint32_t *px, std::uint32_t n) {
    switch (s.tpsm) {
    case PSMCT32: case PSMZ32: return;
    case PSMT8: case PSMT8H:
        if (s.cpsm == PSMCT32 || s.cpsm == PSMCT24)
            for (std::uint32_t i = 0; i < n; ++i) px[i] = clut_now()[px[i] & 255u];
        else
            for (std::uint32_t i = 0; i < n; ++i) px[i] = texel(s, px[i]);
        return;
    case PSMT4: case PSMT4HL: case PSMT4HH:
        if (s.cpsm == PSMCT32 || s.cpsm == PSMCT24) {
            const std::uint32_t *clut = clut_now() + (s.csa & 15u) * 16u;
            for (std::uint32_t i = 0; i < n; ++i) px[i] = clut[px[i] & 15u];
        } else {
            for (std::uint32_t i = 0; i < n; ++i) px[i] = texel(s, px[i]);
        }
        return;
    default:
        for (std::uint32_t i = 0; i < n; ++i) px[i] = texel(s, px[i]);
        return;
    }
}

// A 64-bit fingerprint (xxHash64's round) of GS memory bytes [first, end). Games re-send
// textures every frame; when the bytes come back the same, the decoded texture stays.
std::uint64_t fingerprint(const std::uint8_t *m, std::size_t n) {
    constexpr std::uint64_t k1 = 0x9E3779B185EBCA87ull, k2 = 0xC2B2AE3D27D4EB4Full;
    const auto round = [](std::uint64_t acc, std::uint64_t v) {
        acc += v * k2;
        acc = (acc << 31) | (acc >> 33);
        return acc * k1;
    };
    std::uint64_t a = k1, b = k2, c = n;
    std::size_t i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    // 64 bytes a step on four 32-bit-lane accumulators (the scalar xxHash rounds above are 64-bit multiplies, slow on the Vita's 32-bit ARM). Only ever
    // compared with a fingerprint made by this same function, so the values need not match the scalar ones.
    if (n >= 64) {
        const uint32x4_t m1 = vdupq_n_u32(0x9E3779B1u), m2 = vdupq_n_u32(0x85EBCA77u);
        uint32x4_t s0 = vdupq_n_u32(0x243F6A88u), s1 = vdupq_n_u32(0x85A308D3u), s2 = vdupq_n_u32(0x13198A2Eu), s3 = vdupq_n_u32(0x03707344u);
        for (; i + 64 <= n; i += 64) {
            const uint32x4_t v0 = vreinterpretq_u32_u8(vld1q_u8(m + i)), v1 = vreinterpretq_u32_u8(vld1q_u8(m + i + 16));
            const uint32x4_t v2 = vreinterpretq_u32_u8(vld1q_u8(m + i + 32)), v3 = vreinterpretq_u32_u8(vld1q_u8(m + i + 48));
            s0 = vmlaq_u32(vorrq_u32(vshlq_n_u32(s0, 13), vshrq_n_u32(s0, 19)), v0, m2);
            s1 = vmlaq_u32(vorrq_u32(vshlq_n_u32(s1, 13), vshrq_n_u32(s1, 19)), v1, m2);
            s2 = vmlaq_u32(vorrq_u32(vshlq_n_u32(s2, 13), vshrq_n_u32(s2, 19)), v2, m2);
            s3 = vmlaq_u32(vorrq_u32(vshlq_n_u32(s3, 13), vshrq_n_u32(s3, 19)), v3, m2);
            s0 = vmulq_u32(s0, m1), s1 = vmulq_u32(s1, m1), s2 = vmulq_u32(s2, m1), s3 = vmulq_u32(s3, m1);
        }
        std::uint32_t w[16];
        vst1q_u32(w, s0), vst1q_u32(w + 4, s1), vst1q_u32(w + 8, s2), vst1q_u32(w + 12, s3);
        for (int k = 0; k < 16; k += 2) a = round(a, static_cast<std::uint64_t>(w[k]) | static_cast<std::uint64_t>(w[k + 1]) << 32);
    }
#endif
    for (; i + 16 <= n; i += 16) {
        std::uint64_t x, y;
        std::memcpy(&x, m + i, 8);
        std::memcpy(&y, m + i + 8, 8);
        a = round(a, x);
        b = round(b, y);
    }
    for (; i < n; ++i) c = round(c, m[i]);
    return round(round(a, b), c);
}

std::uint64_t fingerprint(Span sp) { return fingerprint(memory() + sp.first, sp.end - sp.first); }

// Palettes for indexed textures: the texture keeps the CLUT
// indices (so one decode serves every CLUT), and each distinct palette, in the colours
// texel() would give, gets a row of g_palettes. GT4 draws one 8x32 PSMT8 texture with
// hundreds of CLUTs per race frame. Rows are handed out in order; before reusing them the
// GPU must be done with the draws that read them.
constexpr std::uint32_t kPaletteRows = 1024;  // 1 MB; GT4 races make about 560 new ones per frame
GLuint g_palettes = 0;
std::uint32_t g_palette_next = 0;
std::vector<std::uint32_t> g_palette_data;                       // kPaletteRows * 256: what each row holds
std::unordered_map<std::uint64_t, std::uint32_t> g_palette_rows;  // fingerprint -> row

// Per texel of a PSMT8 page: the pixel (red, green) of a PSMCT32 page over the same bytes
// that holds it, and which byte (blue). For kRemap.
GLuint g_remap = 0;
void make_remap_table() {
    if (g_remap) return;
    std::uint8_t at[2048][2];
    for (std::uint32_t y = 0; y < 32; ++y)
        for (std::uint32_t x = 0; x < 64; ++x) {
            const std::uint32_t word = (address32(0, 1, x, y) & 8191u) / 4;
            at[word][0] = static_cast<std::uint8_t>(x);
            at[word][1] = static_cast<std::uint8_t>(y);
        }
    std::vector<std::uint32_t> table(128 * 64);
    for (std::uint32_t y = 0; y < 64; ++y)
        for (std::uint32_t x = 0; x < 128; ++x) {
            const std::uint32_t off = address8(0, 2, x, y) & 8191u, word = off / 4;
            table[y * 128 + x] = at[word][0] | static_cast<std::uint32_t>(at[word][1]) << 8 | (off & 3u) << 16 | 0xFF000000u;
        }
    glGenTextures(1, &g_remap);
    glBindTexture(GL_TEXTURE_2D, g_remap);
    texture_params(GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 128, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, table.data());
}

// For a PSMT4 texture read from a 32-bit target at any block offset: 128 x 160, rows 0-127 give per texel of a
// PSMT4 page its word in the 8 KB page (r + 256 g) and byte + 4 * nibble (b); rows 128-159, columns 0-63, give per word
// of a PSMCT32 page its pixel (r, g), columns 64-127 the same for a PSMZ32 page. The shader adds the texture's offset in the target and walks through both.
GLuint g_remap4 = 0;
void make_remap4_table() {
    if (g_remap4) return;
    std::vector<std::uint32_t> table(128 * 160, 0);
    for (std::uint32_t y = 0; y < 128; ++y)
        for (std::uint32_t x = 0; x < 128; ++x) {
            const std::uint32_t n = address4(0, 2, x, y) & 16383u, word = n / 8;
            table[y * 128 + x] = (word & 255u) | (word >> 8) << 8 | (((n / 2) & 3u) | (n & 1u) << 2) << 16 | 0xFF000000u;
        }
    for (std::uint32_t y = 0; y < 32; ++y)
        for (std::uint32_t x = 0; x < 64; ++x) {
            const std::uint32_t word = (address32(0, 1, x, y) & 8191u) / 4;
            table[(128 + word / 64) * 128 + word % 64] = x | y << 8 | 0xFF000000u;
            // columns 64-127: the same for a PSMZ32 page (test 49: GT4's race effect buffer bp 12224 is one)
            const std::uint32_t zword = (pixel_address(PSMZ32, 0, 1, x, y) & 8191u) / 4;
            table[(128 + zword / 64) * 128 + 64 + zword % 64] = x | y << 8 | 0xFF000000u;
        }
    glGenTextures(1, &g_remap4);
    glBindTexture(GL_TEXTURE_2D, g_remap4);
    texture_params(GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 128, 160, 0, GL_RGBA, GL_UNSIGNED_BYTE, table.data());
}

bool indexed(std::uint32_t psm) { return psm == PSMT8 || psm == PSMT8H || psm == PSMT4 || psm == PSMT4HL || psm == PSMT4HH; }

float palette_row(const std::uint32_t *row);
std::uint32_t palette_index(const std::uint32_t *row);

void palette_of(const Setup &s, std::uint32_t *row) {
    const bool four = s.tpsm == PSMT4 || s.tpsm == PSMT4HL || s.tpsm == PSMT4HH;
    const bool wide = s.cpsm == PSMCT32 || s.cpsm == PSMCT24;
    for (std::uint32_t i = 0; i < (four ? 16u : 256u); ++i) {
        const std::uint32_t e = four ? clut_now()[((s.csa & 15u) * 16u + i) & 511u] : clut_now()[i];
        row[i] = wide ? e : expand16(e, s.ta0, s.ta1, s.aem);
    }
}

constexpr std::uint32_t kPalvGroup = 64;  // rows a batch names per group: fog byte + 256 * row stays under 2^15, so a float keeps 0.002 of a fog step
std::uint32_t g_palette_gen = 1;  // counts the times the rows were handed out again

// PS2_PAL_VTX: the row (an index) of the palette draw `s` reads now, remembered per CLUT stamp and its parameters.
std::uint32_t palv_index(const Setup &s) {
    static struct {
        std::uint32_t stamp = 0, gen = 0, four = 0, csa = 0, cpsm = 0, ta0 = 0, ta1 = 0, aem = 0, row = 0;
    } memo;
    const std::uint32_t four = s.tpsm == PSMT4 || s.tpsm == PSMT4HL || s.tpsm == PSMT4HH;
    if (memo.stamp == g_clut_stamp && memo.gen == g_palette_gen && memo.four == four && memo.csa == s.csa && memo.cpsm == s.cpsm && memo.ta0 == s.ta0 && memo.ta1 == s.ta1 && memo.aem == s.aem)
        return memo.row;
    std::uint32_t row[256] = {};
    palette_of(s, row);
    std::uint32_t r = palette_index(row);
    memo.stamp = g_clut_stamp, memo.gen = g_palette_gen, memo.four = four, memo.csa = s.csa, memo.cpsm = s.cpsm, memo.ta0 = s.ta0, memo.ta1 = s.ta1, memo.aem = s.aem, memo.row = r;
    return r;
}

float palette_row(const Setup &s) {
    const RenderDoing doing("draw setup: palette rows");
    std::uint32_t row[256] = {};
    palette_of(s, row);
    return palette_row(row);
}

// The row of g_palettes holding these 256 colours (made when none does yet).
float palette_row(const std::uint32_t *row) { return (static_cast<float>(palette_index(row)) + 0.5f) / kPaletteRows; }

std::uint32_t palette_index(const std::uint32_t *row) {
    const std::size_t bytes = 256 * sizeof(std::uint32_t);
    const std::uint64_t print = fingerprint(reinterpret_cast<const std::uint8_t *>(row), bytes);
    const auto it = g_palette_rows.find(print);
    if (it != g_palette_rows.end() && std::memcmp(&g_palette_data[static_cast<std::size_t>(it->second) * 256], row, bytes) == 0)
        return it->second;
    if (!g_palettes) {
        glGenTextures(1, &g_palettes);
        glBindTexture(GL_TEXTURE_2D, g_palettes);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, kPaletteRows, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        texture_params(GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);
        g_palette_data.assign(static_cast<std::size_t>(kPaletteRows) * 256, 0);
    }
    if (g_palette_next == kPaletteRows) {
        flush();  // PS2_PAL_VTX: an open batch names rows by number: it is drawn before they are handed out again
        gpu_wait(true);  // the draws reading the old rows are done
        ++g_palette_gen;
        g_palette_rows.clear();
        g_palette_next = 0;
    }
    const std::uint32_t r = g_palette_next++;
    std::memcpy(&g_palette_data[static_cast<std::size_t>(r) * 256], row, bytes);
    glBindTexture(GL_TEXTURE_2D, g_palettes);
    // Vita: straight into the texture memory (rows are 256 texels): glTexSubImage2D would move a texture the GPU still reads to new memory.
    glt::tex_rect(0, static_cast<int>(r), 256, 1, 256, row, false);
    g_palette_rows[print] = r;
    ++g_count.palettes;
    return r;
}

// Brings the kept CLUT to g_state.clut: its pixels straight from GL (the target's pages in
// RAM may hold something newer by now), in the order gs.cpp load_clut reads them.
void materialize_clut(int why) {
    if (!g_gpu_clut.on) return;
    const GpuClut c = g_gpu_clut;
    g_gpu_clut.on = false;
    ++g_clut_ram[why];
    trace("  CLUT at %X to RAM: %s", c.cbp * 256u, kClutName[why]);
    const Timed timed(g_us.download, "downloads from GL", true);
    gpu_wait();
    std::uint32_t px[256];
#ifdef __vita__
    glBindTexture(GL_TEXTURE_2D, c.t->tex);
    const std::uint32_t *texels = static_cast<const std::uint32_t *>(vglGetTexDataPointer(GL_TEXTURE_2D));
    for (std::uint32_t y = 0; y < 16; ++y) std::memcpy(px + y * 16, texels + static_cast<std::size_t>(c.oy + y) * c.t->w + c.ox, 16 * 4);
#else
    if (!g_read_fbo) glGenFramebuffers(1, &g_read_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_read_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c.t->tex, 0);
    glt::fence_kind(2);
    glReadPixels(static_cast<GLint>(c.ox), static_cast<GLint>(c.oy), 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, px);
#endif
    ++g_clut_stamp;
    for (std::uint32_t i = 0; i < 256; ++i) g_state.clut[i] = px[(i & ~0x18u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1)];
}

// Where in 32-bit target t a 256-entry CSM1 CLUT at cbp lies as one 16 x 16 square, pixel for
// pixel at the addresses load_clut reads; false when it does not. Remembered per bp, bw, cbp.
std::unordered_map<std::uint64_t, std::uint32_t> g_clut_places;  // ox | oy << 16 | 1 << 31, or 0: none
bool clut_place(const Target &t, std::uint32_t cbp, std::uint32_t &ox, std::uint32_t &oy) {
    if (t.scaled) return false;  // a CLUT is read texel for texel: never from a scaled target (render scale)
    if ((t.psm != PSMCT32 && t.psm != PSMZ32) || cbp < t.bp || !t.bw) return false;
    // A PSMZ32 target (test 49: the race's bp 13664) orders its blocks differently, but a CLUT's
    // four blocks are still one 16 x 16 square in it.
    const auto at = [&t](std::uint32_t x, std::uint32_t y) { return t.psm == PSMZ32 ? pixel_address(PSMZ32, t.bp, t.bw, x, y) : address32(t.bp, t.bw, x, y); };
    const std::uint64_t key = t.bp | static_cast<std::uint64_t>(t.bw) << 14 | static_cast<std::uint64_t>(cbp) << 20 | static_cast<std::uint64_t>(t.psm == PSMZ32) << 40;
    auto it = g_clut_places.find(key);
    if (it == g_clut_places.end()) {
        std::uint32_t v = 0;
        const std::uint32_t k = (cbp - t.bp) / 32, per_row = pages_per_row(t);
        const std::uint32_t px = k % per_row * 64, py = k / per_row * 32, start = address32(cbp, 1, 0, 0);
        for (std::uint32_t y = 0; y < 32 && !v; ++y)
            for (std::uint32_t x = 0; x < 64; ++x)
                if (at(px + x, py + y) == start) {
                    v = (px + x) | (py + y) << 16 | 1u << 31;
                    break;
                }
        for (std::uint32_t y = 0; y < 16 && v; ++y)
            for (std::uint32_t x = 0; x < 16; ++x)
                if (address32(cbp, 1, x, y) != at((v & 0xFFFFu) + x, ((v >> 16) & 0x7FFFu) + y)) {
                    v = 0;
                    break;
                }
        it = g_clut_places.emplace(key, v).first;
    }
    if (!it->second) return false;
    ox = it->second & 0xFFFFu;
    oy = (it->second >> 16) & 0x7FFFu;
    return ox + 16 <= t.w && oy + 16 <= t.h;
}

// The draw's palette: the kept CLUT, read where GL drew it, or a row of g_palettes.
void use_palette(const Setup &s, const Target &into, Bound &out) {
    out.palette = true;
    ++g_count.palette_draws;
    if (s.gpu_clut) {
        const Target *t = nullptr;
        for (const auto &tp : g_targets)
            if (tp->uid == s.gpu_clut) t = tp.get();
        if (t && t != &into && !t->scaled) {
            out.pal_tex = t->tex;
            gpu_sampled(*const_cast<Target *>(t));
            out.pc[2] = 1.0f / static_cast<float>(t->w);
            out.pc[3] = 1.0f / static_cast<float>(t->ah);
            ++g_count.gpu_clut_batches;
            return;
        }
        // Not expected (make_setup keeps draws into the CLUT's own target off this path, and
        // evict_targets keeps the target): colours come from g_state.clut instead.
        ++g_count.gpu_clut_lost;
        warn("a batch's kept-CLUT target was gone or drawn into (colours from the last CPU CLUT)");
    }
    if (s.palv) return;  // the rows come per vertex
    out.palette_row = palette_row(s);
}

// Past kTextureEntries entries or kTextureTexels, drops the least recently used third.
void evict_textures() {
    if (g_textures.size() < kTextureEntries && g_texture_texels < kTextureTexels) return;
    {  // stability: say when the cache cap is reached (first 5 times, then every 100th), so a memory problem shows in the log
        static unsigned capped = 0;
        if (++capped <= 5 || capped % 100 == 0)
            std::fprintf(stderr, "[hw] texture cache capped (#%u): %llu entries, %llu texels; dropping the oldest third\n", capped,
                         static_cast<unsigned long long>(g_textures.size()), static_cast<unsigned long long>(g_texture_texels));
    }
    std::vector<std::uint64_t> ages;
    ages.reserve(g_textures.size());
    for (const auto &e : g_textures) ages.push_back(e.second.used);
    const std::size_t third = ages.size() / 3;
    std::nth_element(ages.begin(), ages.begin() + static_cast<std::ptrdiff_t>(third), ages.end());
    const std::uint64_t cut = ages[third];
    for (auto it = g_textures.begin(); it != g_textures.end();) {
        if (it->second.used <= cut) {
            glDeleteTextures(1, &it->second.tex);
            g_texture_texels -= it->second.texels;
            it = g_textures.erase(it);
        } else {
            ++it;
        }
    }
}

// Copies x0..x1, y0..y1 of target t into scratch copy i by drawing it (vitaGL's
// glCopyTexSubImage2D is a CPU readback through a temporary buffer, then an upload).
// Leaves the scratch framebuffer bound and blending, depth test and scissor off.
GLuint copy_target(int i, const Target &t, int x0, int y0, int x1, int y1) {
    const Timed timed(g_us.copy, "target copies");
    // A scaled target is copied in GL pixels (the copy is read at gl_FragCoord of a draw into a target of the same scale): the box
    // rounds outward, and every size and coordinate below is in GL pixels. With k == 8 each of these is the logical value.
    const int k = t.sk;
    x0 = rscale::gl_floor(x0, k), y0 = rscale::gl_floor(y0, k), x1 = rscale::gl_ceil(x1, k), y1 = rscale::gl_ceil(y1, k);
    const std::uint32_t need_w = t.gw, need_h = static_cast<std::uint32_t>(rscale::gl_ceil(static_cast<int>(t.h), k));
    if (t.scaled) ++g_rs_stats.sampled_copy;
    if (need_w > g_scratch_w[i] || need_h > g_scratch_h[i]) {
        if (g_scratch_w[i]) ++g_deleted[g_deleted_at];  // vitaGL replaces the render target of a resized framebuffer
        g_scratch_w[i] = std::max(g_scratch_w[i], need_w);
        g_scratch_h[i] = std::max(g_scratch_h[i], need_h);
        glBindTexture(GL_TEXTURE_2D, g_scratch[i]);
        texture_params(GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(g_scratch_w[i]), static_cast<GLsizei>(g_scratch_h[i]), 0, GL_RGBA, GL_UNSIGNED_BYTE,
                     nullptr);
        glBindFramebuffer(GL_FRAMEBUFFER, g_scratch_fbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_scratch[i], 0);
    }
    const float sw = static_cast<float>(g_scratch_w[i]), sh = static_cast<float>(g_scratch_h[i]);
    const float tw = static_cast<float>(t.gw), th = static_cast<float>(t.gh);
    const float ax = static_cast<float>(x0) / sw * 2 - 1, bx = static_cast<float>(x1) / sw * 2 - 1;
    const float ay = static_cast<float>(y0) / sh * 2 - 1, by = static_cast<float>(y1) / sh * 2 - 1;
    const float u0 = static_cast<float>(x0) / tw, u1 = static_cast<float>(x1) / tw, v0 = static_cast<float>(y0) / th, v1 = static_cast<float>(y1) / th;
    const float quad[16] = {ax, ay, u0, v0, bx, ay, u1, v0, ax, by, u0, v1, bx, by, u1, v1};
    glBindFramebuffer(GL_FRAMEBUFFER, g_scratch_fbo[i]);
    gpu_sampled(const_cast<Target &>(t));
    glViewport(0, 0, static_cast<GLsizei>(g_scratch_w[i]), static_cast<GLsizei>(g_scratch_h[i]));
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glUseProgram(g_copy);
    glBindTexture(GL_TEXTURE_2D, t.tex);
    texture_params(GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, quad);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, quad + 2);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    g_gpu_busy = true;
    ++g_count.copies;
    return g_scratch[i];
}

// The texture of setup s, for drawing into target `into`. RAM must be current for the
// texture's pages unless a target in the same layout holds them (sampled directly).
bool bind_texture(const Setup &s, Target &into, Bound &out) {
    const RenderDoing doing("draw setup: texture lookup");
    const std::uint32_t tw = 1u << s.tw, th = 1u << s.th;
    // A region clamp reads only MINU..MAXU, MINV..MAXV (the shader clamps to them), so only
    // those texels are decoded and kept, at an offset in a smaller GL texture.
    std::uint32_t x0 = 0, y0 = 0, x1 = tw, y1 = th;
    if (s.wms == 2 && s.minu <= s.maxu && s.maxu < tw) x0 = s.minu, x1 = s.maxu + 1;
    if (s.wmt == 2 && s.minv <= s.maxv && s.maxv < th) y0 = s.minv, y1 = s.maxv + 1;
    const std::uint32_t kw = x1 - x0, kh = y1 - y0;
    const Span span = span_of(s.tbp, s.tbw, s.tpsm, x0, y0, kw, kh);
    check_depth(span, "a texture reads a Z buffer (depth is kept on the GPU only)");
    // Filtered, the shader blends four looked-up texels; region repeat stays on the CPU.
    bool palette = indexed(s.tpsm) && (!s.bilinear || (s.wms != 3 && s.wmt != 3));
    if (palette && g_pal_cpu && !s.gpu_clut) {
        // PS2_PAL_CPU=1 (experiment, "step 2"): a palette texture that lives in RAM (no target holds its pages) is
        // decoded with its CLUT on the CPU once per (texture, CLUT) (the TexKey has the CLUT hash) and sampled with
        // the hardware's bilinear: one read a pixel instead of up to 8 dependent ones.
        bool in_gl = false;
        for (auto &tp : g_targets)
            if (dirty_in(*tp, pages_in(*tp, span.first, span.end))) {
                in_gl = true;
                break;
            }
        if (!in_gl) palette = false;
    }
    Target *direct = nullptr, *remap = nullptr;
    bool remap_four = false;
    // Targets the texture is not sampled from are downloaded only when it is decoded from
    // RAM: sampled in place (direct or remap), GL reads that target alone, so the others'
    // pages are not read. GT4's full-screen passes declare a 1024 x 1024 texture over the
    // 640 x 224 frame, which spans the half-size effect buffers below it (PC showroom run,
    // 2,300 frames: 3,787 downloads, 272 Mpx).
    std::vector<std::pair<Target *, Pages>> others;
    std::vector<std::string> keys;  // per entry of others, for the stats line
    for (auto &tp : g_targets) {
        Target &t = *tp;
        const Pages pages = pages_in(t, span.first, span.end);
        if (!dirty_in(t, pages)) continue;
        if (t.scaled && storage(s.tpsm) != PSMCT32 && storage(s.tpsm) != PSMZ32) {
            // Index and 16-bit reads need the exact words GL no longer has: full size, and this texture comes from RAM (render scale).
            demote_scale(t, "read as an index or 16-bit texture");
            continue;
        }
        const std::uint32_t skip = t.bw ? (s.tbp >= t.bp ? (s.tbp - t.bp) / 32 / t.bw : 0) : 0;
        // Sampled in place also: a Z-format texture read from a colour target or the reverse,
        // unfiltered (GT4 copies each race frame into its Z buffer as PSMZ24, test 29: a
        // download and a 640 x 448 decode a frame), and PSMT8H indices (the target's alpha).
        const bool zswap_kind = (storage(s.tpsm) == PSMZ32 && t.psm == PSMCT32) || (storage(s.tpsm) == PSMCT32 && t.psm == PSMZ32);
        const bool alpha_kind = palette && s.tpsm == PSMT8H && t.psm == PSMCT32;
        const bool zswap = zswap_kind && !s.bilinear && !no_in_place(), alpha_index = alpha_kind && !no_in_place();
        const bool same = (storage(s.tpsm) == t.psm || zswap || alpha_index) && !is16(t.psm) && s.tbw == t.bw && s.tbp >= t.bp &&
                          (s.tbp - t.bp) % (32 * t.bw) == 0 && skip * 32 < t.h;
        if (same && !direct) {
            direct = &t;
            out.zswap = zswap;
            out.alpha_index = alpha_index;
            continue;
        }
        // GT4 draws PSMT8 textures into 32-bit targets (about 140 a race frame): the shader
        // reads their indices where GL drew them instead of waiting for a download.
        if (palette && !remap && s.tpsm == PSMT8 && t.psm == PSMCT32 && s.tbp >= t.bp && (s.tbp - t.bp) % 32 == 0 &&
            span.first >= t.span.first && span.end <= t.span.end) {
            remap = &t;
            continue;
        }
        // PSMT4 likewise, at any block offset (PS2_NO_REMAP4=1 turns it off).
        if (palette && !remap && s.tpsm == PSMT4 && (t.psm == PSMCT32 || t.psm == PSMZ32) && s.tbp >= t.bp && span.first >= t.span.first && span.end <= t.span.end &&
            !g_no_remap4) {
            remap = &t;
            remap_four = true;
            continue;
        }
        // Why GL's pixels could not be sampled where they are, for the stats line.
        int why = storage(s.tpsm) != t.psm && !zswap && !alpha_index ? 0 : is16(t.psm) ? 1 : s.tbw != t.bw ? 2 : s.tbp < t.bp ? 3 : (s.tbp - t.bp) % (32 * t.bw) ? 4 : !same ? 5 : 6;
        if (s.tpsm == PSMT8 && t.psm == PSMCT32)
            why = !palette ? 7 : s.tbp < t.bp ? 9 : (s.tbp - t.bp) % 32 ? 10 : (span.first < t.span.first || span.end > t.span.end) ? 11 : 12;
        if (zswap_kind && s.bilinear) why = 8;
        others.push_back({&t, pages});
        ++g_texture_why[why][s.tpsm & 63];
        {
            char key[256];
            std::snprintf(key, sizeof key, "tex tbp %u tbw %u psm %02X %ux%u%s (%s) from bp %u bw %u psm %02X h %u, last %s", s.tbp, s.tbw, s.tpsm, tw, th,
                          s.bilinear ? " filtered" : "", kWhyNotShort[why], t.bp, t.bw, t.psm, t.h, drew_text(t));
            keys.push_back(key);
        }
    }
    if (direct || remap) g_count.texdown_skipped += others.size();
    for (std::size_t i = 0; i < others.size(); ++i) {  // which (target psm/bw -> texture psm/bw) pairs reach here, and what became of them
        const bool fresh = !(direct || remap) && fresh_covers(*others[i].first, s.tbp, s.tbw, s.tpsm, x0, y0, kw, kh);
        char key[160];
        std::snprintf(key, sizeof key, "target psm %02X bw %u -> texture psm %02X bw %u: %s", others[i].first->psm, others[i].first->bw, s.tpsm, s.tbw,
                      direct || remap ? "skipped, another target sampled in place" : fresh ? "fresh in RAM" : "DOWNLOAD");
        ++g_texcombo[key];
    }
    if (!(direct || remap))
        for (std::size_t i = 0; i < others.size(); ++i) {
            const auto &o = others[i];
            if (fresh_covers(*o.first, s.tbp, s.tbw, s.tpsm, x0, y0, kw, kh)) {
                ++g_count.fresh_reads;
                continue;
            }
            ++g_texdown_from[keys[i]];  // only real downloads (sampled in place, nothing is downloaded)
            download(*o.first, kWhyTexture, o.second);
        }
    if (direct || remap) cpu_mark(span.first, span.end, false);  // GL reads these pages: they go to GL again
    if (direct) {
        Target &t = *direct;
        upload_needed(t);
        out.direct = true;
        out.rgb24 = s.tpsm == PSMCT24 || s.tpsm == PSMZ24;
        if (out.zswap) ++g_count.zswap;
        if (out.alpha_index) {
            use_palette(s, into, out);
            ++g_count.alpha_index;
        }
        out.norm_w = 1.0f / static_cast<float>(t.w);
        out.norm_h = 1.0f / static_cast<float>(t.ah);
        out.off_y = static_cast<float>((s.tbp - t.bp) / 32 / t.bw * 32);
        out.tex = t.tex;
        gpu_sampled(t);
        if (t.scaled) {
            out.scaled_src = true;  // sampled with GL's linear filter (the lower-resolution picture, smoothed)
            ++g_rs_stats.sampled_direct;
        }
        if (&t == &into) {
            // The GS reads the frame it draws into; GL may not, so sample a copy.
            out.tex = copy_target(1, t, 0, 0, static_cast<int>(t.w), static_cast<int>(t.h));
            out.norm_w = 1.0f / static_cast<float>(g_scratch_w[1]);
            out.norm_h = 1.0f / static_cast<float>(g_scratch_h[1]);
            if (t.scaled) out.norm_w *= static_cast<float>(t.sk) / 8.0f, out.norm_h *= static_cast<float>(t.sk) / 8.0f;  // texels are logical, the copy is in GL pixels
        }
        ++g_count.direct;
        return true;
    }
    if (remap) {
        Target &t = *remap;
        if (remap_four) make_remap4_table();
        else make_remap_table();
        upload_needed(t);
        out.remap = true;
        out.remap4 = remap_four;
        out.tex = t.tex;
        gpu_sampled(t);
        out.norm_w = 1.0f / static_cast<float>(t.w);
        out.norm_h = 1.0f / static_cast<float>(t.ah);
        if (&t == &into) {
            out.tex = copy_target(1, t, 0, 0, static_cast<int>(t.w), static_cast<int>(t.h));
            out.norm_w = 1.0f / static_cast<float>(g_scratch_w[1]);
            out.norm_h = 1.0f / static_cast<float>(g_scratch_h[1]);
        }
        out.rp[0] = remap_four ? static_cast<float>((s.tbp - t.bp) * 64) : static_cast<float>((s.tbp - t.bp) / 32);
        out.rp[1] = static_cast<float>(std::max<std::uint32_t>(1, s.tbw / 2));  // pages per row, as page_address counts them
        out.rp[2] = static_cast<float>(t.bw);
        out.rp[3] = remap_four ? (t.psm == PSMZ32 ? 2.0f : 1.0f) : 0.0f;  // 2: the target is PSMZ32 (its own word order)
        use_palette(s, into, out);
        ++g_count.remapped;
        return true;
    }
    const TexKey key = palette ? TexKey{s.tbp, s.tbw, s.tpsm, s.tw, s.th, 0, 0, 0, 0, 0, 0, x0, y0, x1, y1, 1}
                               : TexKey{s.tbp, s.tbw, s.tpsm, s.tw, s.th, s.cpsm,
                                        (s.tpsm == PSMT4 || s.tpsm == PSMT4HL || s.tpsm == PSMT4HH) ? s.csa : 0u, s.clut, s.ta0, s.ta1, s.aem,
                                        x0, y0, x1, y1, 0};
    Texture &e = g_textures[key];
    e.used = ++g_use_clock;
    if (!e.tex || !unchanged(e.span, e.stamp)) {
        const Timed timed(g_us.decode, "texture decodes");
        // Fingerprinting pays when the span is mostly this texture's bytes.
        const std::uint32_t bits = s.tpsm == PSMT4 ? 4 : s.tpsm == PSMT8 ? 8 : is16(s.tpsm) ? 16 : 32;
        const bool cheap = span.end > span.first && span.end - span.first <= static_cast<std::uint64_t>(kw) * kh * bits / 8 * 2 + kPage;
        const std::uint64_t print = cheap ? fingerprint(span) : 0;
        if (e.tex && cheap && e.fingerprinted && print == e.fingerprint) {
            e.stamp = g_clock;
            ++g_count.decode_same;
            static std::uint64_t same_n = 0;
            if (gsdbg::on() && e.dbg_hash && ++same_n % 64 == 0) {  // PS2_GS_DEBUG: the fingerprint said unchanged: decode again and compare with what was uploaded
                std::vector<std::uint32_t> fresh(static_cast<std::size_t>(kw) * kh);
                std::uint32_t *fp = fresh.data();
                for (std::uint32_t y = y0; y < y1; ++y, fp += kw) {
                    read_row(s.tpsm, s.tbp, s.tbw, x0, y, kw, fp);
                    if (!palette) {
                        texels(s, fp, kw);
                    } else {
                        const std::uint32_t mask = s.tpsm == PSMT8 || s.tpsm == PSMT8H ? 255u : 15u;
                        for (std::uint32_t i = 0; i < kw; ++i) fp[i] &= mask;
                    }
                }
                std::uint64_t h = 1469598103934665603ull;
                for (const std::uint32_t v : fresh) h = (h ^ v) * 1099511628211ull;
                ++gsdbg::c.tx_checks;
                if (h != e.dbg_hash) {
                    ++gsdbg::c.tx_bad;
                    if (gsdbg::c.tx_bad <= 20)
                        std::fprintf(stderr, "[gsdbg] STALE TEXTURE: tbp %u psm %02X %ux%u said unchanged by its fingerprint but decodes differently now\n", s.tbp, s.tpsm, kw, kh);
                    e.fingerprinted = false;  // decode it properly next time
                }
            }
        } else {
            const std::uint64_t decode_start = platform::clock_us();
            const std::uint64_t decode_key = static_cast<std::uint64_t>(s.tbp) | static_cast<std::uint64_t>(s.tpsm) << 14 | static_cast<std::uint64_t>(kw) << 20 |
                                             static_cast<std::uint64_t>(kh) << 32 | static_cast<std::uint64_t>(e.tex ? 0 : 1) << 44 |
                                             static_cast<std::uint64_t>(palette ? 1 : 0) << 45;
            e.fingerprinted = cheap;
            e.fingerprint = print;
            // PS2_GL_THREAD: the texture and its bind come first, then the pixels are decoded straight into the GL ring (nothing may publish between
            // that and glTexImage2D); otherwise into g_pixels.
            if (!e.tex) {
                glGenTextures(1, &e.tex);
                ++g_count.decode_new;
                e.texels = kw * kh;
                g_texture_texels += e.texels;
            }
            glBindTexture(GL_TEXTURE_2D, e.tex);
            std::uint32_t *const dst = static_cast<std::uint32_t *>(glt::zerocopy() ? glt::stage(static_cast<std::size_t>(kw) * kh * 4) : nullptr);
            std::uint32_t *px = dst;
            if (!dst) {
                g_pixels.resize(static_cast<std::size_t>(kw) * kh);
                px = g_pixels.data();
            }
            const std::uint32_t *const pix0 = px;
            for (std::uint32_t y = y0; y < y1; ++y, px += kw) {
                read_row(s.tpsm, s.tbp, s.tbw, x0, y, kw, px);
                if (!palette) {
                    texels(s, px, kw);
                } else {
                    const std::uint32_t mask = s.tpsm == PSMT8 || s.tpsm == PSMT8H ? 255u : 15u;
                    for (std::uint32_t i = 0; i < kw; ++i) px[i] &= mask;
                }
            }
            if (gsdbg::on()) {
                std::uint64_t h = 1469598103934665603ull;
                for (std::size_t i = 0, n = static_cast<std::size_t>(kw) * kh; i < n; ++i) h = (h ^ pix0[i]) * 1099511628211ull;
                e.dbg_hash = h;
            }
            {
                const Timed timed_gl(g_us.teximage, "glTexImage2D");
                tex_image_rgba(static_cast<GLsizei>(kw), static_cast<GLsizei>(kh), pix0, e.iw, e.ih);
            }
            if (kw * kh <= 1024) ++g_count.decode_small;
            e.span = span;
            e.stamp = g_clock;
            ++g_count.decodes;
            g_count.decode_px += static_cast<std::uint64_t>(kw) * kh;
            DecodeCount &dc = g_decoded[decode_key];
            ++dc.n;
            dc.us += platform::clock_us() - decode_start;
        }
    }
    out.tex = e.tex;
    out.norm_w = 1.0f / static_cast<float>(kw);
    out.norm_h = 1.0f / static_cast<float>(kh);
    out.off_x = -static_cast<float>(x0);
    out.off_y = -static_cast<float>(y0);
    if (palette) use_palette(s, into, out);
    evict_textures();  // after the copy of e.tex above: eviction never takes the newest entry
    return true;
}


// ---------------------------------------------------------------- texture atlas (PS2_TEX_ATLAS)
// A draw of a small indexed texture (PSMT8/PSMT4, at most 256 x 256, from RAM, palette per vertex) does not bind its own GL texture: the
// indices are decoded at draw time into a slot of a shared page and every vertex names its slot (attribute 3: place and size), so draws of different
// textures share a batch and one GL bind. The shader wraps (REPEAT) or clamps (CLAMP) each tap to the texture's own size before moving it to the slot,
// so nothing bleeds between slots and no border is needed; region clamp/repeat and anything sampled from a target take the old path.
// A slot is never rewritten while it may be read: changed content takes a new slot.
bool batch_hits_span(std::uint32_t first, std::uint32_t end);
constexpr std::uint32_t kAtlasSize = 1024;
struct AtlasPage {
    GLuint tex = 0;
    std::uint32_t gen = 1;           // moves on when the page is handed out again
    std::uint32_t sx = 0, sy = 0, shelf = 0;  // next free spot, height of the current shelf
};
struct AtlasSlot {
    int page = -1;
    std::uint32_t gen = 0, ax = 0, ay = 0;  // texel (x0, y0) of the texture (its region) in the page
    std::uint32_t x0 = 0, y0 = 0, kw = 0, kh = 0;  // the region kept
    Span span;
    std::uint32_t stamp = 0;
    bool fingerprinted = false;
    std::uint64_t fingerprint = 0;
};
std::vector<AtlasPage> g_atlas_pages;
std::unordered_map<TexKey, AtlasSlot, TexHash> g_atlas_slots;
unsigned g_atlas_next = 0;  // the page slots are made in
struct AtlasStats {
    std::uint64_t draws = 0, fb_target = 0, fb_other = 0, slots = 0, resets = 0, same = 0, texels = 0;
} g_atl;

unsigned atlas_pages_max() {
    static const unsigned n = [] {
        const char *e = std::getenv("PS2_TEX_ATLAS_PAGES");
        const long v = e && *e ? std::strtol(e, nullptr, 10) : 6;
        return v < 1 ? 1u : v > 8 ? 8u : static_cast<unsigned>(v);
    }();
    return n;
}

// A w x h block (borders included) in some page: the page, x, y. May draw the open batch and wait for the GPU when it hands a page out again.
bool atlas_alloc(std::uint32_t w, std::uint32_t h, int &page, std::uint32_t &x, std::uint32_t &y) {
    const auto fit = [&](AtlasPage &pg) {
        if (pg.sx + w > kAtlasSize) pg.sx = 0, pg.sy += pg.shelf, pg.shelf = 0;
        if (pg.sy + h > kAtlasSize) return false;
        x = pg.sx, y = pg.sy;
        pg.sx += w;
        pg.shelf = std::max(pg.shelf, h);
        return true;
    };
    if (!g_atlas_pages.empty() && fit(g_atlas_pages[g_atlas_next])) {
        page = static_cast<int>(g_atlas_next);
        return true;
    }
    if (g_atlas_pages.size() < atlas_pages_max()) {
        AtlasPage pg;
        glGenTextures(1, &pg.tex);
        glBindTexture(GL_TEXTURE_2D, pg.tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kAtlasSize, kAtlasSize, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        texture_params(GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);
        g_atlas_pages.push_back(pg);
        g_atlas_next = static_cast<unsigned>(g_atlas_pages.size() - 1);
    } else {
        // All pages are full: the one after the current (the oldest) is handed out again.
        flush();  // the open batch may name its slots
        gpu_wait(true);
        AtlasPage &pg = g_atlas_pages[(g_atlas_next + 1) % g_atlas_pages.size()];
        ++pg.gen;
        pg.sx = pg.sy = pg.shelf = 0;
        g_atlas_next = (g_atlas_next + 1) % static_cast<unsigned>(g_atlas_pages.size());
        ++g_atl.resets;
    }
    page = static_cast<int>(g_atlas_next);
    return fit(g_atlas_pages[g_atlas_next]);
}

// The slot of the texture `s` reads (decoded now when it is new or its RAM changed), or null when it cannot be an atlas texture now.
AtlasSlot *atlas_slot(const Setup &s) {
    const std::uint32_t tw = 1u << s.tw, th = 1u << s.th;
    // A region clamp keeps only MINU..MAXU, MINV..MAXV (as bind_texture does).
    std::uint32_t x0 = 0, y0 = 0, x1 = tw, y1 = th;
    if (s.wms == 2) x0 = s.minu, x1 = s.maxu + 1;
    if (s.wmt == 2) y0 = s.minv, y1 = s.maxv + 1;
    if (x1 > tw || y1 > th || x0 >= x1 || y0 >= y1) return ++g_atl.fb_other, nullptr;
    const std::uint32_t kw = x1 - x0, kh = y1 - y0;
    if (kw > 256 || kh > 256) return ++g_atl.fb_other, nullptr;
    apply_written();
    const Span span = span_of(s.tbp, s.tbw, s.tpsm, x0, y0, kw, kh);
    // Pending draws of the open batch (not yet in any target's dirty pages) may have drawn over the texture: the old path ends the batch first.
    if (batch_hits_span(span.first, span.end)) return ++g_atl.fb_target, nullptr;
    // A texture over the pages this draw draws into must be sampled from GL after the draws before it (the old path ends the batch between them): not here.
    if (span_of(s.fbp, s.fbw, s.fpsm, 0, 0, std::max<std::uint32_t>(s.fbw, 1) * 64, s.scay1 + 1).hits(span.first, span.end)) return ++g_atl.fb_target, nullptr;
    for (auto &tp : g_targets)
        if (tp->dirty && tp->span.hits(span.first, span.end) && dirty_in(*tp, pages_in(*tp, span.first, span.end))) return ++g_atl.fb_target, nullptr;  // GL holds newer pixels there: the old path samples them in place
    const TexKey key{s.tbp, s.tbw, s.tpsm, s.tw, s.th, 0, 0, 0, 0, 0, 0, x0, y0, x1, y1, 1};
    AtlasSlot &e = g_atlas_slots[key];
    const bool valid = e.page >= 0 && g_atlas_pages[static_cast<std::size_t>(e.page)].gen == e.gen;
    if (valid && unchanged(e.span, e.stamp)) return &e;
    const std::uint32_t bits = s.tpsm == PSMT4 ? 4 : 8;
    const bool cheap = span.end > span.first && span.end - span.first <= static_cast<std::uint64_t>(kw) * kh * bits / 8 * 2 + kPage;
    const std::uint64_t print = cheap ? fingerprint(span) : 0;
    if (valid && cheap && e.fingerprinted && print == e.fingerprint) {
        e.stamp = g_clock;
        ++g_atl.same;
        return &e;
    }
    const Timed timed(g_us.decode, "texture decodes");
    std::vector<std::uint32_t> &blk = g_pixels;
    blk.resize(static_cast<std::size_t>(kw) * kh);
    const std::uint32_t mask = s.tpsm == PSMT8 ? 255u : 15u;
    for (std::uint32_t y = 0; y < kh; ++y) {
        std::uint32_t *row = &blk[static_cast<std::size_t>(y) * kw];
        read_row(s.tpsm, s.tbp, s.tbw, x0, y0 + y, kw, row);
        for (std::uint32_t i = 0; i < kw; ++i) row[i] &= mask;
    }
    int page = 0;
    std::uint32_t x = 0, y = 0;
    if (!atlas_alloc(kw, kh, page, x, y)) return ++g_atl.fb_other, nullptr;
    glBindTexture(GL_TEXTURE_2D, g_atlas_pages[static_cast<std::size_t>(page)].tex);
    glt::tex_rect(static_cast<int>(x), static_cast<int>(y), static_cast<int>(kw), static_cast<int>(kh), static_cast<int>(kAtlasSize), blk.data(), false);
    e.page = page;
    e.gen = g_atlas_pages[static_cast<std::size_t>(page)].gen;
    e.ax = x, e.ay = y;
    e.x0 = x0, e.y0 = y0, e.kw = kw, e.kh = kh;
    e.span = span;
    e.stamp = g_clock;
    e.fingerprinted = cheap;
    e.fingerprint = print;
    ++g_atl.slots;
    g_atl.texels += static_cast<std::uint64_t>(kw) * kh;
    ++g_count.decodes;
    g_count.decode_px += static_cast<std::uint64_t>(kw) * kh;
    return &e;
}

// For a draw with setup `s`: true when it joins the atlas; `out` is then the Setup to batch it under and `slot` where its texture is.
bool atlas_try(const Setup &s, std::uint32_t prim, int count, Setup &out, AtlasSlot *&slot) {
    if (!s.tme || !s.palv || s.lut || s.gpu_clut || s.kind != 2 || prim < 3 || (prim < 6 && count < 3)) return false;
    if ((s.tpsm != PSMT8 && s.tpsm != PSMT4) || s.wms > 2 || s.wmt > 2) return false;

    slot = atlas_slot(s);
    if (!slot) return false;
    out = s;
    out.tbp = out.tbw = out.tw = out.th = out.wms = out.wmt = out.minu = out.maxu = out.minv = out.maxv = 0;
    out.csa = out.cpsm = 0;  // the palette row is per vertex (palv): which CLUT part and format only matter to palv_index
    out.atlas = static_cast<std::uint32_t>(slot->page) + 1;
    ++g_atl.draws;
    return true;
}

// ---------------------------------------------------------------- blending

struct Blend {
    bool on = false, fetch = false, alpha_c = false, twice = false;
    GLenum src = GL_ONE, dst = GL_ZERO, eq = GL_FUNC_ADD;
    std::uint32_t rgbout = 0, csrc = 0, fix = 0;
};

// GS blending is ((A - B) * C >> 7) + D with A, B, D from {Cs, Cd, 0} and C from {As, Ad, FIX}.
// GL has Cs * Fs (+/-) Cd * Fd. The shader can scale Cs or put a factor in its output
// alpha; Ad only exists as GL's DST_ALPHA, which is Ad/255 against the GS's Ad/128, so
// those forms run twice. Anything else is blended in the shader from a copy (fetch).
Blend map_blend(const Setup &s, bool ad_is_128) {
    Blend b;
    std::uint32_t c = s.c;
    b.fix = s.fix;
    if (c == 1 && ad_is_128) {
        c = 2;
        b.fix = 128;
    }
    if (s.a == 3 || s.b == 3 || s.d == 3 || c == 3) {
        b.fetch = true;
        return b;
    }
    if (s.a == s.b) {
        if (s.d == 1) b.on = true, b.src = GL_ZERO, b.dst = GL_ONE;
        else if (s.d == 2) b.on = true, b.src = GL_ZERO, b.dst = GL_ZERO;
        return b;
    }
    const bool ad = c == 1;
    b.csrc = c == 0 ? 1u : c == 2 ? 2u : 0u;
    b.on = true;
    const auto fetch = [&] { b = Blend{}; b.fetch = true; };
    const auto factor = [&](GLenum src, GLenum dst, GLenum eq) { b.alpha_c = true, b.src = src, b.dst = dst, b.eq = eq; };
    switch (s.a * 16 + s.b * 4 + s.d) {
    case 0 * 16 + 2 * 4 + 1:  // (Cs - 0) * C + Cd
        if (ad) b.src = GL_DST_ALPHA, b.dst = GL_ONE, b.twice = true;
        else b.rgbout = 1, b.src = GL_ONE, b.dst = GL_ONE;
        break;
    case 0 * 16 + 2 * 4 + 2:  // (Cs - 0) * C
        if (ad) fetch();
        else b.rgbout = 1, b.on = false;
        break;
    case 0 * 16 + 1 * 4 + 1:  // (Cs - Cd) * C + Cd
        if (ad) fetch();
        else factor(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_FUNC_ADD);
        break;
    case 0 * 16 + 1 * 4 + 2:  // (Cs - Cd) * C
        if (ad) fetch();
        else factor(GL_SRC_ALPHA, GL_SRC_ALPHA, GL_FUNC_SUBTRACT);
        break;
    case 1 * 16 + 0 * 4 + 0:  // (Cd - Cs) * C + Cs
        if (ad) fetch();
        else factor(GL_ONE_MINUS_SRC_ALPHA, GL_SRC_ALPHA, GL_FUNC_ADD);
        break;
    case 1 * 16 + 0 * 4 + 2:  // (Cd - Cs) * C
        if (ad) fetch();
        else factor(GL_SRC_ALPHA, GL_SRC_ALPHA, GL_FUNC_REVERSE_SUBTRACT);
        break;
    case 1 * 16 + 2 * 4 + 2:  // (Cd - 0) * C
        if (ad) fetch();
        else factor(GL_ZERO, GL_SRC_ALPHA, GL_FUNC_ADD);
        break;
    case 1 * 16 + 2 * 4 + 0:  // (Cd - 0) * C + Cs
        if (ad) fetch();
        else factor(GL_ONE, GL_SRC_ALPHA, GL_FUNC_ADD);
        break;
    case 1 * 16 + 2 * 4 + 1:  // (Cd - 0) * C + Cd
        if (ad) fetch();
        else b.rgbout = 2, b.src = GL_DST_COLOR, b.dst = GL_ONE;
        break;
    case 2 * 16 + 0 * 4 + 1:  // Cd - Cs * C
        if (ad) b.src = GL_DST_ALPHA, b.dst = GL_ONE, b.eq = GL_FUNC_REVERSE_SUBTRACT, b.twice = true;
        else b.rgbout = 1, b.src = GL_ONE, b.dst = GL_ONE, b.eq = GL_FUNC_REVERSE_SUBTRACT;
        break;
    case 2 * 16 + 0 * 4 + 0:  // Cs - Cs * C
        if (ad) fetch();
        else b.rgbout = 3, b.on = false;
        break;
    case 2 * 16 + 1 * 4 + 0:  // Cs - Cd * C
        if (ad) fetch();
        else factor(GL_ONE, GL_SRC_ALPHA, GL_FUNC_SUBTRACT);
        break;
    case 2 * 16 + 1 * 4 + 1:  // Cd - Cd * C
        if (ad) fetch();
        else factor(GL_ZERO, GL_ONE_MINUS_SRC_ALPHA, GL_FUNC_ADD);
        break;
    case 2 * 16 + 0 * 4 + 2:  // -Cs * C, clamped to 0
    case 2 * 16 + 1 * 4 + 2:  // -Cd * C
        b.src = GL_ZERO, b.dst = GL_ZERO, b.csrc = 0;
        break;
    default:
        fetch();
        break;
    }
    return b;
}

// ---------------------------------------------------------------- drawing a batch

struct Pass {
    std::uint32_t bits;
    GLboolean mask[4];
    bool depth_test, depth_write;
    GLenum depth_func;
    bool blend;
    GLenum src, dst, eq;
};

// Puts in g_scratch[0] at least pixels x0..x1, y0..y1 (exclusive ends) of t as they are
// now; a copy is of the whole area (scissor) a0..a1, b0..b1 so that later draws can share it.
void copy_for_reads(Target &t, int x0, int y0, int x1, int y1, int a0, int b0, int a1, int b1) {
    x0 = std::max(x0, 0), y0 = std::max(y0, 0);
    x1 = std::min(x1, static_cast<int>(t.w)), y1 = std::min(y1, static_cast<int>(t.h));
    if (x0 >= x1 || y0 >= y1) return;
    ReadCopy &c = g_read_copy;
    if (c.of == &t && x0 >= c.x0 && y0 >= c.y0 && x1 <= c.x1 && y1 <= c.y1 &&
        std::none_of(c.drawn, c.drawn + c.n, [&](const int *d) { return d[0] < x1 && x0 < d[2] && d[1] < y1 && y0 < d[3]; })) {
        ++g_count.copies_shared;
        return;
    }
    a0 = std::min(std::max(a0, 0), x0), b0 = std::min(std::max(b0, 0), y0);
    a1 = std::max(std::min(a1, static_cast<int>(t.w)), x1), b1 = std::max(std::min(b1, static_cast<int>(t.h)), y1);
    copy_target(0, t, a0, b0, a1, b1);
    c.of = &t;
    c.x0 = a0, c.y0 = b0, c.x1 = a1, c.y1 = b1;
    c.n = 0;
}

int wrap_mode(std::uint32_t wm, bool direct) {
    switch (wm) {
    case 0: return direct ? 1 : 0;
    case 1: return direct ? 2 : 0;
    case 2: return 2;
    default: return 3;
    }
}

void run(Batch &b) {
    const Timed timed(g_us.draw, "draw setup");
    const Setup &s = b.s;
    const std::uint32_t cls = storage(s.fpsm);
    const int bottom = std::min(static_cast<int>(s.scay1), static_cast<int>(std::ceil(b.maxy)));
    if (bottom < 0 || b.maxx < static_cast<float>(s.scax0) || b.maxy < static_cast<float>(s.scay0)) return;
    Target *t = find_target(s.fbp, s.fbw, cls, static_cast<std::uint32_t>(bottom) + 1);
    if (!t) return;
    Bound tex;
    if (s.tme && s.atlas) {
        tex.tex = g_atlas_pages[s.atlas - 1].tex;
        tex.norm_w = tex.norm_h = 1.0f / static_cast<float>(kAtlasSize);
        tex.palette = true;
    } else if (s.tme && !bind_texture(s, *t, tex)) {
        return;
    }
    const float lut_row = s.lut ? palette_row(b.lut) : 0.0f;
    if (s.zte && !s.zmsk) {
        const Span z = span_of(s.zbp, s.fbw, s.zpsm, 0, 0, t->w, t->h);
        if (std::none_of(g_depth.begin(), g_depth.end(), [&](const Span &d) { return d.first == z.first && d.end == z.end; })) g_depth.push_back(z);
    }
    if (s.zte && t->zbp != s.zbp) {
        if (t->zbp != ~0u && !depth_per_zbp_on()) warn("a target drawn with two Z buffers (they share one depth buffer)");
        t->zbp = s.zbp;
    }

    // Colour write masks: whole bytes go to glColorMask, anything finer to the shader.
    const bool ct24 = s.fpsm == PSMCT24 || s.fpsm == PSMZ24;
    std::uint32_t fbmsk = s.fbmsk;
    if (ct24) fbmsk |= 0xFF000000u;
    if (is16(s.fpsm)) {
        std::uint32_t m = 0;
        for (int i = 0; i < 3; ++i) m |= ((fbmsk >> (8 * i + 3)) & 0x1Fu) == 0x1Fu ? 0xFFu << (8 * i) : ((fbmsk >> (8 * i + 3)) & 0x1Fu) ? 0x08u << (8 * i) : 0u;
        fbmsk = m | ((fbmsk & 0x80000000u) ? 0xFF000000u : 0u);
    }
    GLboolean write[4];
    bool partial = false;
    for (int i = 0; i < 4; ++i) {
        const std::uint32_t byte = (fbmsk >> (8 * i)) & 0xFFu;
        write[i] = byte != 0xFFu;
        if (byte != 0 && byte != 0xFFu) partial = true;
    }
    if (s.date && ct24 && !s.datm) return;  // CT24 reads alpha 0x80: DATM 0 passes nothing
    const std::uint32_t date = s.date && !(ct24 && s.datm) ? (s.datm ? 2u : 1u) : 0u;
    const Blend blend = s.abe ? map_blend(s, ct24) : Blend{};
    // With framebuffer fetch but no GL blending over it (the Vita: a __nativecolor shader
    // skips the blend unit), DATE draws blend in the shader too instead of reading a copy.
    const bool fetch = partial || blend.fetch || (s.abe && s.pabe) || (date && g_fetch.on && !g_fetch.blend);
    // PS2_DRAW_STATS_EVERY (default 8, 1 = every draw as before): the statistics maps below (a string key
    // is formatted per partial-mask draw) are only fed by every Nth draw. They are reports only; the picture is unchanged.
    static const unsigned stats_every = [] {
        const char *e = std::getenv("PS2_DRAW_STATS_EVERY");
        const long v = e && *e ? std::strtol(e, nullptr, 10) : 8;
        return v < 1 ? 1u : static_cast<unsigned>(v);
    }();
    static thread_local unsigned stats_n = 0;
    const bool stats = stats_every <= 1 || ++stats_n >= stats_every;
    if (stats) stats_n = 0;
    else g_draw_stats_skipped.fetch_add(1, std::memory_order_relaxed);
    if (stats && (fetch || date))
        ++g_fetch_why[(partial ? 0x1000u : 0u) | (blend.fetch ? 0x2000u : 0u) | ((s.abe && s.pabe) ? 0x4000u : 0u) | (date ? 0x8000u : 0u) |
                      (s.abe ? (s.a << 6 | s.b << 4 | s.c << 2 | s.d) : 0xFFu) | (blend.fetch && s.c == 1 && ct24 ? 0x100u : 0u)];
    if (partial && stats) {
        ++g_partial_masks[static_cast<std::uint64_t>(s.fpsm) << 32 | s.fbmsk];
        char key[160];
        std::snprintf(key, sizeof key, "fb bp %u bw %u, %dx%d, tme %u tbp %u psm %02X, abe %u, ate %u atst %u aref %u", s.fbp, s.fbw,
                      static_cast<int>(b.maxx - b.minx), static_cast<int>(b.maxy - b.miny), s.tme, s.tme ? s.tbp : 0u, s.tme ? s.tpsm : 0u, s.abe, s.ate,
                      s.atst, s.aref);
        ++g_partial_draws[key];
    }
    if (!s.colclamp && s.abe && !fetch) warn("COLCLAMP off with fixed-function blending (clamped instead of wrapped)");

    std::uint32_t common = g_flat ? kFlat : 0u;
    if (s.tme) {
        common |= kTex | (s.tfx << kTfxShift) | (s.tcc ? kTcc : 0u) | (tex.rgb24 ? kRgb24 : 0u) | (s.bilinear ? 0u : kNearest) | (tex.palette ? kPalette : 0u) |
                  (tex.remap ? kRemap : 0u) | (tex.pal_tex ? kPalTarget : 0u) | (s.lut ? kLut : 0u) | (tex.zswap ? kZSwap : 0u) |
                  (tex.alpha_index ? kAlphaIdx : 0u) | (s.palv && tex.palette && !tex.pal_tex ? kPalVtx : 0u);
        common |= static_cast<std::uint32_t>(wrap_mode(s.wms, tex.direct || tex.remap)) << kWrapSShift;  // atlas: wms = wmt = 0 here, the modes are per vertex
        common |= static_cast<std::uint32_t>(wrap_mode(s.wmt, tex.direct || tex.remap)) << kWrapTShift;
        if (s.atlas) common |= kAtlas;
    }
    if (s.fge) common |= kFog;
    if (s.fba) common |= kFba;
    common |= date << kDateShift;

    // Alpha test: the passing pixels, then (AFAIL) the failing ones with what they still write.
    static const std::uint32_t kInverse[8] = {0, 0, 4, 5, 6, 1, 2, 3};  // never/always, less<->gequal, lequal<->greater, equal<->notequal
    static const std::uint32_t kOp[8] = {0, 0, 1, 2, 3, 4, 5, 6};
    struct Stage {
        std::uint32_t op;
        int afail;  // -1 passing pixels, else the AFAIL mode for failing ones
    };
    Stage stages[2];
    int nstages = 0;
    if (!s.ate || s.atst == 1) stages[nstages++] = {0, -1};
    else if (s.atst == 0) {
        if (s.afail) stages[nstages++] = {0, static_cast<int>(s.afail)};
    } else {
        stages[nstages++] = {kOp[s.atst], -1};
        if (s.afail) stages[nstages++] = {kInverse[s.atst], static_cast<int>(s.afail)};
    }

    static const GLenum kDepth[4] = {GL_NEVER, GL_ALWAYS, GL_GEQUAL, GL_GREATER};
    std::vector<Pass> passes;
    for (int i = 0; i < nstages; ++i) {
        const Stage &st = stages[i];
        Pass p{};
        p.bits = common | (st.op << kAtstShift);
        std::copy(write, write + 4, p.mask);
        p.depth_test = s.zte;
        p.depth_func = kDepth[s.ztst];
        p.depth_write = s.zte && !s.zmsk;
        if (st.afail == 1) p.depth_write = false;
        if (st.afail == 2) p.mask[0] = p.mask[1] = p.mask[2] = p.mask[3] = GL_FALSE;
        if (st.afail == 3) p.depth_write = false, p.mask[3] = GL_FALSE;
        const bool colour = p.mask[0] || p.mask[1] || p.mask[2] || p.mask[3];
        if (!colour) {
            if (!p.depth_write) continue;
            p.bits &= ~(kFba);
            passes.push_back(p);
            continue;
        }
        if (fetch) {
            p.bits |= kFetch | (partial ? kMaskBits : 0u);
            passes.push_back(p);
            continue;
        }
        if (!s.abe || (!blend.on && !blend.rgbout)) {
            passes.push_back(p);
            continue;
        }
        p.bits |= (blend.csrc << kCsrcShift) | (blend.rgbout << kRgbOutShift) | (blend.alpha_c ? kAlphaC : 0u);
        p.blend = blend.on;
        p.src = blend.src;
        p.dst = blend.dst;
        p.eq = blend.eq;
        const bool alpha_later = blend.alpha_c || blend.twice;
        const GLboolean alpha = p.mask[3];
        if (alpha_later) p.mask[3] = GL_FALSE;
        passes.push_back(p);
        const GLenum again = p.depth_write ? GL_EQUAL : p.depth_func;
        if (blend.twice) {
            Pass q = p;
            q.depth_func = again;
            q.depth_write = false;
            passes.push_back(q);
        }
        if (alpha_later && alpha) {
            Pass q = p;
            q.bits = (p.bits & ~(kAlphaC | (3u << kRgbOutShift) | (3u << kCsrcShift)));
            q.mask[0] = q.mask[1] = q.mask[2] = GL_FALSE;
            q.mask[3] = GL_TRUE;
            q.blend = false;
            q.depth_func = again;
            q.depth_write = false;
            passes.push_back(q);
        }
    }
    if (passes.empty()) return;
    if (nstages > 1) ++g_brk.mp_atst;
    if (blend.twice && s.abe) ++g_brk.mp_twice;
    if (s.abe && blend.alpha_c) ++g_brk.mp_alpha;

    const int sx0 = static_cast<int>(s.scax0), sy0 = static_cast<int>(s.scay0);
    const int sx1 = std::min(static_cast<int>(s.scax1), static_cast<int>(t->w) - 1), sy1 = std::min(static_cast<int>(s.scay1), static_cast<int>(t->h) - 1);
    if (sx1 < sx0 || sy1 < sy0) return;
    // The pixels the draw can reach. GL fills the pixels of a triangle whose centres lie
    // inside it, right and bottom edges left out: vertices are at GS x + 0.5, so pixel i
    // is filled only when i < max x - 0.5. Points and lines reach at most the pixel holding
    // max x. (Before test 25 this was max x + 1: a 64 x 32 draw into one page marked the
    // pages right of and below it as drawn, and their bytes were downloaded for nothing.)
    const bool tri = s.kind == 2;
    const auto last = [&](float m) { return static_cast<int>(tri ? std::ceil(m - 0.5f) - 1.0f : std::floor(m)); };
    const int dx0 = std::max(sx0, static_cast<int>(std::floor(b.minx))), dx1 = std::min(sx1, last(b.maxx));
    const int dy0 = std::max(sy0, static_cast<int>(std::floor(b.miny))), dy1 = std::min(sy1, last(b.maxy));
    if (g_gpu_clut.on && g_gpu_clut.t == t && dx0 <= dx1 && dy0 <= dy1 && clut_hits(dx0, dy0, dx1 + 1, dy1 + 1)) materialize_clut(kClutDrawnOver);
    const bool copy = (fetch && !g_fetch.on) || (date && !fetch && !g_fetch.blend);  // what the shader reads: a copy, or the frame itself
    if (copy)
        copy_for_reads(*t, std::max(sx0, static_cast<int>(std::floor(b.minx))), std::max(sy0, static_cast<int>(std::floor(b.miny))),
                       std::min(sx1, static_cast<int>(std::ceil(b.maxx))) + 1, std::min(sy1, static_cast<int>(std::ceil(b.maxy))) + 1, sx0, sy0, sx1 + 1,
                       sy1 + 1);
    const GLuint fbo = target_fbo(*t);
    if (!fbo) {
        g_count.dropped += passes.size();
        return;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    gpu_time::label(fbo, t->bp, t->bw, t->psm, t->h, t->sk);
    if (fbo != g_last_fbo) {
        g_last_fbo = fbo;
        ++g_count.fb_switches;
        g_count.fb_switch_px += static_cast<std::uint64_t>(t->gw) * t->gh;
        trace("  framebuffer switch to bp %u bw %u psm %02X h %u", t->bp, t->bw, t->psm, t->h);
    }
    glViewport(0, 0, static_cast<GLsizei>(t->gw), static_cast<GLsizei>(t->gh));
    for (const Pass &p : passes)
        if (p.depth_write || (p.depth_test && p.depth_func != GL_ALWAYS)) {
            if (depth_per_zbp_on() && s.zte)
                depth_attach(*t, s);
            else
                depth_on(*t);
            break;
        }
    glEnable(GL_SCISSOR_TEST);
    if (t->scaled) {
        int box[4];
        rscale::scissor(sx0, sy0, sx1, sy1, t->sk, static_cast<int>(t->gw), static_cast<int>(t->gh), box);
        glScissor(box[0], box[1], box[2], box[3]);
    } else {
        glScissor(sx0, sy0, sx1 - sx0 + 1, sy1 - sy0 + 1);
    }

    if (copy) {
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, g_scratch[0]);
        glActiveTexture(GL_TEXTURE0);
    }
    if (fetch) ++g_count.fetch;
    if (s.tme) {
        if (tex.palette || s.lut) {
            glActiveTexture(GL_TEXTURE2);
            glBindTexture(GL_TEXTURE_2D, tex.pal_tex ? tex.pal_tex : g_palettes);
            if (tex.pal_tex) texture_params(GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);
            if (tex.remap) {
                glActiveTexture(GL_TEXTURE3);
                glBindTexture(GL_TEXTURE_2D, tex.remap4 ? g_remap4 : g_remap);
            }
            glActiveTexture(GL_TEXTURE0);
        }
        glBindTexture(GL_TEXTURE_2D, tex.tex);
        const GLenum filter = (s.bilinear && !tex.palette) || tex.scaled_src ? GL_LINEAR : GL_NEAREST;
        const auto gl_wrap = [&](std::uint32_t wm) { return !tex.direct && !tex.remap && !s.atlas && wm == 0 ? GL_REPEAT : GL_CLAMP_TO_EDGE; };
        texture_params(filter, gl_wrap(s.wms), gl_wrap(s.wmt));
    }

    const GLVertex *v = b.v.data();
    // PS2_GL_THREAD: the batch's passes share one copy of the vertices; a big batch of g_batch is lent to the GL thread instead of copied (flush hands the vector over).
    glt::vertex_cache(true, &b == &g_batch && b.v.size() * sizeof(GLVertex) >= 16384 && glt::lend_room(b.v.capacity() * sizeof(GLVertex)));
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(GLVertex), &v->x);
    glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GLVertex), &v->r);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(GLVertex), &v->s);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    if (s.atlas) {
        glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, sizeof(GLVertex), &v->atl_a);
        glEnableVertexAttribArray(3);
    }
    const GLenum mode = s.kind == 0 ? GL_POINTS : s.kind == 1 ? GL_LINES : GL_TRIANGLES;

    const float tw = static_cast<float>(1u << s.tw), th = static_cast<float>(1u << s.th);
    const auto bounds = [&](std::uint32_t wm, std::uint32_t lo, std::uint32_t hi, float size, float &out_lo, float &out_hi) {
        if (wm == 3) {
            out_lo = static_cast<float>(lo);
            out_hi = static_cast<float>(hi);
            return;
        }
        float a = wm == 2 ? static_cast<float>(lo) : 0.0f, z = wm == 2 ? static_cast<float>(hi) + 1.0f : size;
        if (s.bilinear) out_lo = a + 0.5f, out_hi = z - 0.5f;
        else out_lo = a, out_hi = z - 0.001f;
    };
    float lo_s = 0, hi_s = 0, lo_t = 0, hi_t = 0;
    if (s.tme) {
        bounds(s.wms, s.minu, s.maxu, tw, lo_s, hi_s);
        bounds(s.wmt, s.minv, s.maxv, th, lo_t, hi_t);
    }
    const float st_x = s.fst || s.atlas ? 1.0f : tw, st_y = s.fst || s.atlas ? 1.0f : th;  // atlas: the vertices hold texels

    const std::uint64_t gl_start = platform::clock_us();
    const char *const doing_before = g_render_doing.exchange("GL draw calls", std::memory_order_relaxed);
    // PS2_P4_UNIFORMS: a uniform the program already holds is not sent again (the Vita pays per GL call).
    const bool p4u = glcache::p4_uniforms();
    const auto u4 = [&](const Program &pr, int slot, GLint loc, float x, float y, float z, float w, bool one = false) {
        if (p4u) {
            ++glcache::p4c.uni_in;
            float *c = pr.uv[slot];
            const std::uint32_t bit = 1u << slot;
            if ((pr.uv_set & bit) && c[0] == x && c[1] == y && c[2] == z && c[3] == w) {
                ++glcache::p4c.uni_skipped;
                return;
            }
            pr.uv_set |= bit;
            c[0] = x, c[1] = y, c[2] = z, c[3] = w;
        }
        if (one) glUniform1f(loc, x);
        else glUniform4f(loc, x, y, z, w);
    };
    for (const Pass &p : passes) {
        const Program *prog = program(p.bits);
        if (!prog) {
            ++g_count.dropped;
            continue;
        }
        glUseProgram(prog->id);
        u4(*prog, 0, prog->xform, 2.0f / static_cast<float>(t->w), 2.0f / static_cast<float>(t->ah), 0, 0);
        if (s.tme) {
            if (tex.pal_tex) u4(*prog, 1, prog->pc, 0, 0, tex.pc[2], tex.pc[3]);
            else if (tex.palette) u4(*prog, 2, prog->palrow, s.palv ? static_cast<float>(b.palbase) / kPaletteRows : tex.palette_row, 0, 0, 0, true);
            if (s.lut) u4(*prog, 2, prog->palrow, lut_row, 0, 0, 0, true);
            if (tex.remap) u4(*prog, 3, prog->rp, tex.rp[0], tex.rp[1], tex.rp[2], tex.rp[3]);
            u4(*prog, 4, prog->st, st_x, st_y, tex.norm_w, tex.norm_h);
            u4(*prog, 5, prog->off, tex.off_x, tex.off_y, tw, th);
            u4(*prog, 6, prog->wrap, lo_s, lo_t, hi_s, hi_t);
        }
        u4(*prog, 7, prog->fog, static_cast<float>(s.fogcol & 0xFFu), static_cast<float>((s.fogcol >> 8) & 0xFFu), static_cast<float>((s.fogcol >> 16) & 0xFFu), 0);
        u4(*prog, 8, prog->ref, static_cast<float>(s.aref), static_cast<float>(blend.fix), static_cast<float>(s.ta0), s.aem ? 1.0f : 0.0f);
        u4(*prog, 9, prog->dstn, 1.0f / static_cast<float>(g_scratch_w[0] ? g_scratch_w[0] : 1), 1.0f / static_cast<float>(g_scratch_h[0] ? g_scratch_h[0] : 1),
                    ct24 ? 1.0f : 0.0f, s.pabe ? 1.0f : 0.0f);
        if (p.bits & kFetch) {
            const auto sel = [&](std::uint32_t x, int slot, GLint loc) { u4(*prog, slot, loc, x == 0 ? 1.0f : 0.0f, x == 1 ? 1.0f : 0.0f, 0, 0); };
            sel(s.abe ? s.a : 0, 10, prog->sa);
            sel(s.abe ? s.b : 0, 11, prog->sb);
            sel(s.abe ? s.d : 0, 12, prog->sd);
            u4(*prog, 13, prog->sc, s.abe && s.c == 0 ? 1.0f : 0.0f, s.abe && s.c == 1 ? 1.0f : 0.0f, s.abe && s.c == 2 ? 1.0f : 0.0f, s.colclamp ? 1.0f : 0.0f);
            // Channels the pass does not write are masked whole in the shader as well: a
            // __nativecolor shader on the Vita may not go through glColorMask.
            const auto byte = [&](int i) { return static_cast<float>(p.mask[i] ? (fbmsk >> (8 * i)) & 0xFFu : 0xFFu); };
            u4(*prog, 14, prog->mask, byte(0), byte(1), byte(2), byte(3));
        }
        glColorMask(p.mask[0], p.mask[1], p.mask[2], p.mask[3]);
        if (p.depth_test) {
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(p.depth_func);
        } else {
            glDisable(GL_DEPTH_TEST);
        }
        glDepthMask(p.depth_write ? GL_TRUE : GL_FALSE);
        if (p.blend) {
            glEnable(GL_BLEND);
            glBlendEquationSeparate(p.eq, GL_FUNC_ADD);
            glBlendFuncSeparate(p.src, p.dst, GL_ONE, GL_ZERO);
        } else {
            glDisable(GL_BLEND);
        }
        glDrawArrays(mode, 0, static_cast<GLsizei>(b.v.size()));
        g_gpu_busy = true;
        ++g_count.passes;
        note_program_pixels(p.bits, b, mode);
    }
    glt::vertex_cache(false);
    if (s.atlas) glDisableVertexAttribArray(3);
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    g_us.gl += platform::clock_us() - gl_start;
    g_render_doing.store(doing_before, std::memory_order_relaxed);
    {
        const int x0 = dx0, x1 = dx1, y0 = dy0, y1 = dy1;
        if (x0 <= x1 && y0 <= y1) {
            mark_dirty(*t, static_cast<std::uint32_t>(std::max(x0, 0)), static_cast<std::uint32_t>(std::max(y0, 0)), static_cast<std::uint32_t>(x1),
                       static_cast<std::uint32_t>(y1));
            rc_drawn(*t, x0, y0, x1 + 1, y1 + 1);
            if (t->scaled) {
                ++g_rs_stats.batches;
                const std::uint64_t px = static_cast<std::uint64_t>(x1 - x0 + 1) * static_cast<std::uint64_t>(y1 - y0 + 1) * passes.size();
                g_rs_stats.logical_px += px;
                g_rs_stats.shaded_px += px * static_cast<std::uint64_t>(t->sk) * static_cast<std::uint64_t>(t->sk) / 64u;
            }
            if (glcache::p4_lean()) {
                ++glcache::p4c.lean_skipped;
                t->drew_raw[0] = x1 - x0 + 1, t->drew_raw[1] = y1 - y0 + 1, t->drew_raw[2] = x0, t->drew_raw[3] = y0, t->drew_raw[4] = static_cast<int>(s.tme);
                t->drew_raw[5] = static_cast<int>(s.tme ? s.tbp : 0u), t->drew_raw[6] = static_cast<int>(s.tme ? s.tpsm : 0u), t->drew_raw[7] = static_cast<int>(s.abe);
                t->drew_lazy = true;
            } else {
                t->drew_lazy = false;
                std::snprintf(t->drew, sizeof t->drew, "%dx%d at %d,%d tme %u tbp %u psm %02X abe %u", x1 - x0 + 1, y1 - y0 + 1, x0, y0, s.tme, s.tme ? s.tbp : 0u,
                              s.tme ? s.tpsm : 0u, s.abe);
            }
        }
    }
    ++g_count.batches;
    if (s.lut) ++g_count.filter_batches;
    glt::commit_if_idle();
}

void grow(Batch &b, float x, float y) {
    b.minx = std::min(b.minx, x);
    b.maxx = std::max(b.maxx, x);
    b.miny = std::min(b.miny, y);
    b.maxy = std::max(b.maxy, y);
}

GLVertex convert(const Setup &s, const Vertex &p, const Vertex &colour, const Vertex &zq) {
    GLVertex o;
    o.x = (static_cast<float>(p.x) - g_ofx) / 16.0f + 0.5f;
    o.y = (static_cast<float>(p.y) - g_ofy) / 16.0f + 0.5f;
    o.z = static_cast<float>(static_cast<double>(std::min(zq.z, g_zmax)) * g_zscale);
    o.r = colour.r;
    o.g = colour.g;
    o.b = colour.b;
    o.a = colour.a;
    if (s.fst) {
        o.s = static_cast<float>(p.u) / 16.0f;
        o.t = static_cast<float>(p.v) / 16.0f;
        o.q = 1.0f;
    } else {
        o.s = p.s;
        o.t = p.t;
        o.q = zq.q != 0.0f ? zq.q : 1.0f;
    }
    o.f = static_cast<float>(zq.f);
    return o;
}

// ---------------------------------------------------------------- race colour filter
// Each race frame GT4 puts its 640 x 224 picture through a colour curve, one 64 x 32 page
// ("block") at a time, 70 blocks (docs/PORT_NOTES.md, "Changes for test 29"):
//  - 3 passes of 16 sprites read the page as a PSMT8 texture (each byte of a pixel an index),
//    look the bytes up in one CLUT and draw red, then blue, then green of every pixel into a
//    temporary 64 x 32 page (FBMSK keeps its alpha);
//  - 8 sprites of 8 x 32 then bring that page back over the picture: each loads 256 of its
//    pixels as a CLUT and draws them through an index texture that undoes the shuffle.
// Worked through for every pixel (GS layouts, sprite coordinates, the index texture), the
// block ends up with red, green and blue each looked up in that CLUT: out.r = clut[in.r].r
// and so on, alpha untouched. 11 GS draws a block (some 1,500 GL batches and 140 target
// switches a frame) become one sprite of a lookup, and a frame's blocks share one GL draw.
// The draws are recognised sprite by sprite; the replacing sprite goes out with the last.
// PS2_NO_FILTER_HLE=1 turns this off.
struct Filter {
    int step = 0;  // the next sprite: 0-15 pass 1, 16-31 pass 2, 32-47 pass 3, 48-55 the strips
    std::uint32_t temp = 0, page = 0;  // the temporary page (FBP), the picture's page (TBP)
    std::uint32_t lut[256] = {};       // the passes' CLUT
} g_filter;

constexpr std::uint32_t kStripClut[8] = {0, 4, 16, 20, 8, 12, 24, 28};  // blocks of the temporary page each strip loads its CLUT from
constexpr std::uint32_t kStripIndices = 36;                            // block of the strips' 8 x 32 index texture

bool filter_off() {  // read at the first call: on the Vita, options.txt sets the environment after static init
    static const bool v = std::getenv("PS2_NO_FILTER_HLE") != nullptr;
    return v;
}

struct Rect {
    std::uint32_t x0, y0, x1, y1, u0, v0, u1, v1;
};

// Sprite i of pass p (0-2), in the temporary page and the PSMT8 view of the picture's page.
Rect pass_sprite(int p, int i) {
    static const std::uint32_t du[3] = {0, 8, 4}, dv[3] = {0, 0, 2};
    const std::uint32_t x0 = 8u * static_cast<std::uint32_t>(i % 8), y0 = 16u * static_cast<std::uint32_t>(i / 8);
    const std::uint32_t u0 = 16u * static_cast<std::uint32_t>(i % 8 / 2) + 64u * static_cast<std::uint32_t>(i / 8) + du[p];
    const std::uint32_t v0 = static_cast<std::uint32_t>(i % 2) + dv[p];
    return {x0, y0, x0 + 8, y0 + 16, u0, v0, u0 + 8, v0 + 64};
}

// The index texture under which the strips put every pixel's looked-up channels back on that
// pixel, worked out from the GS layouts as the GS would draw the passes and strips (texel
// floor(u0 + x - x0), floor(v0 + 4 (y - y0)); pass 3's region repeat clears bit 3 of u).
// Empty if no single texture does that.
const std::vector<std::uint8_t> &strip_indices() {
    static std::vector<std::uint8_t> table;
    static bool made = false;
    if (made) return table;
    made = true;
    static const int kChannel[3] = {0, 2, 1};  // pass 1 draws red, pass 2 blue, pass 3 green
    std::vector<std::uint32_t> read(64 * 32 * 3, ~0u);  // per temporary pixel and channel: the picture byte it holds (offset in the page)
    for (int p = 0; p < 3; ++p)
        for (int i = 0; i < 16; ++i) {
            const Rect r = pass_sprite(p, i);
            for (std::uint32_t y = r.y0; y < r.y1; ++y)
                for (std::uint32_t x = r.x0; x < r.x1; ++x) {
                    std::uint32_t u = r.u0 + (x - r.x0), v = r.v0 + 4 * (y - r.y0);
                    if (p == 2) u &= 0x3F7u;
                    read[(y * 64 + x) * 3 + static_cast<std::uint32_t>(kChannel[p])] = address8(0, 2, u & 127u, v & 63u) & (kPage - 1);
                }
        }
    std::vector<std::int32_t> holder(kPage / 4, -1);  // temporary pixel holding each picture word's bytes 0-2
    for (std::uint32_t q = 0; q < 64 * 32; ++q) {
        const std::uint32_t *c = &read[q * 3];
        if (c[0] % 4 == 0 && c[1] == c[0] + 1 && c[2] == c[0] + 2) holder[c[0] / 4] = static_cast<std::int32_t>(q);
    }
    std::vector<std::int32_t> entry(64 * 32, -1);  // per temporary pixel: strip j's CLUT entry there, j * 256 + entry
    for (std::uint32_t j = 0; j < 8; ++j)
        for (std::uint32_t e = 0; e < 256; ++e) {
            const std::uint32_t k = (e & ~0x18u) | ((e & 0x08u) << 1) | ((e & 0x10u) >> 1);  // CSM1 order
            const std::uint32_t word = (address32(kStripClut[j], 1, k % 16, k / 16) & (kPage - 1)) / 4;
            for (std::uint32_t q = 0; q < 64 * 32; ++q)
                if ((address32(0, 1, q % 64, q / 64) & (kPage - 1)) / 4 == word) entry[q] = static_cast<std::int32_t>(j * 256 + e);
        }
    std::vector<std::uint8_t> t(256);
    for (std::uint32_t j = 0; j < 8; ++j)
        for (std::uint32_t v = 0; v < 32; ++v)
            for (std::uint32_t u = 0; u < 8; ++u) {
                const std::int32_t q = holder[(address32(0, 1, 8 * j + u, v) & (kPage - 1)) / 4];
                if (q < 0 || entry[static_cast<std::size_t>(q)] < 0 || static_cast<std::uint32_t>(entry[static_cast<std::size_t>(q)]) / 256 != j) return table;
                const std::uint8_t e = static_cast<std::uint8_t>(entry[static_cast<std::size_t>(q)] & 255);
                if (j && t[v * 8 + u] != e) return table;
                t[v * 8 + u] = e;
            }
    table = t;
    return table;
}

bool no_depth_effect(const Setup &s) { return !s.zte || (s.ztst == 1 && s.zmsk); }

bool pass_shaped(const Setup &s) {
    return s.kind == 2 && s.tme && s.fst && !s.fge && s.tpsm == PSMT8 && s.tbw == 2 && s.tw == 7 && s.th == 6 && s.cpsm == PSMCT32 && !s.csa && s.tfx == 0 &&
           !s.bilinear && !s.gpu_clut && s.fpsm == PSMCT32 && s.fbmsk == 0xFF000000u && s.tbp % 32 == 0 && !s.ate && !s.date && no_depth_effect(s) &&
           s.wmt == 0;
}

bool pass_is(const Setup &s, int p) {
    if (p == 0) return !s.abe && s.wms == 0;
    const bool add = s.abe && s.a == 0 && s.b == 2 && s.c == 2 && s.d == 1 && s.fix == 128 && !s.pabe;
    return add && (p == 1 ? s.wms == 0 : s.wms == 3 && s.minu == 0x3F7u && s.maxu == 0);
}

bool strip_shaped(const Setup &s) {
    return s.kind == 2 && s.tme && s.fst && !s.fge && s.tpsm == PSMT8 && s.tbw == 1 && s.tw == 3 && s.th == 5 && s.cpsm == PSMCT32 && !s.csa && s.tfx == 1 &&
           !s.bilinear && !s.abe && !s.ate && !s.date && no_depth_effect(s) && (s.fpsm == PSMCT24 || s.fpsm == PSMCT32) && s.fbmsk == 0xFF000000u &&
           s.wms == 0 && s.wmt == 0 && s.fbw != 0;
}

bool filter_shaped(const State &st, const Setup &s) { return !filter_off() && (st.prim & 7u) == 6 && (pass_shaped(s) || strip_shaped(s)); }

// The sprite's corners as whole pixels and texels; false when it is not on whole ones.
bool sprite_rect(const Vertex *v, Rect &r) {
    // (std::fmod on doubles is a libm call on the Vita's 32-bit ARM, 8 times per colour filter sprite, ~215,000 sprites per 30 s of race: integer test instead,
    // equal to the fmod form for every double: native/tools/gifpath/whole_test.cpp)
    const auto whole = [](double a, std::uint32_t &out) {
        if (a < 0) return false;
        if (a < 1073741824.0) {
            const std::uint32_t ia = static_cast<std::uint32_t>(a);
            if (static_cast<double>(ia) != a || (ia & 15u)) return false;
            out = ia >> 4;
            return true;
        }
        if (std::fmod(a, 16.0) != 0) return false;
        out = static_cast<std::uint32_t>(a / 16);
        return true;
    };
    return whole(v[0].x - g_ofx, r.x0) && whole(v[0].y - g_ofy, r.y0) && whole(v[1].x - g_ofx, r.x1) && whole(v[1].y - g_ofy, r.y1) && whole(v[0].u, r.u0) &&
           whole(v[0].v, r.v0) && whole(v[1].u, r.u1) && whole(v[1].v, r.v1);
}

bool same_rect(const Rect &a, const Rect &b) { return std::memcmp(&a, &b, sizeof a) == 0; }

// Whether the sprite is step k of the block g_filter holds (step 0: of a new block).
bool filter_step(const State &st, const Setup &s, const Vertex *v, int k) {
    Rect r;
    if (!sprite_rect(v, r)) return false;
    if (k < 48) {
        const int p = k / 16;
        static const std::uint8_t kColour[3][3] = {{128, 0, 0}, {0, 0, 128}, {0, 128, 0}};
        if (!pass_shaped(s) || !pass_is(s, p) || v[1].r != kColour[p][0] || v[1].g != kColour[p][1] || v[1].b != kColour[p][2]) return false;
        if (k && (s.fbp != g_filter.temp || s.tbp != g_filter.page)) return false;
        return same_rect(r, pass_sprite(p, k % 16));
    }
    const std::uint32_t j = static_cast<std::uint32_t>(k - 48);
    const std::uint64_t attr = (st.prmodecont & 1u) ? st.prim : (st.prim & 7u) | (st.prmode & ~7ull);
    const std::uint32_t cbp = static_cast<std::uint32_t>(st.ctx[(attr >> 9) & 1u].tex0 >> 37) & 0x3FFFu;
    if (!strip_shaped(s) || s.tbp != g_filter.temp + kStripIndices || cbp != g_filter.temp + kStripClut[j]) return false;
    if (g_filter.page < s.fbp || (g_filter.page - s.fbp) % 32) return false;
    const std::uint32_t n = (g_filter.page - s.fbp) / 32, px = n % s.fbw * 64, py = n / s.fbw * 32;
    return same_rect(r, {px + 8 * j, py, px + 8 * j + 8, py + 32, 0, 0, 8, 32});
}

// The block's replacement: its 64 x 32 pixels drawn from themselves through the lookup, into
// the batch other blocks of the frame join (the texture is a copy of the picture made when
// the batch goes out; anything else drawn or written there sends the batch out first).
void filter_emit(const Setup &strip) {
    Setup l{};
    l.kind = 2;
    l.tme = l.fst = 1;
    l.fbp = strip.fbp, l.fbw = strip.fbw, l.fpsm = strip.fpsm, l.fbmsk = strip.fbmsk;
    l.colclamp = strip.colclamp;
    l.scax0 = strip.scax0, l.scax1 = strip.scax1, l.scay0 = strip.scay0, l.scay1 = strip.scay1;
    l.tbp = strip.fbp, l.tbw = strip.fbw, l.tpsm = strip.fpsm, l.tw = 10, l.th = 10, l.tfx = 1;
    // Only the picture's pixels are read (clamped to the scissor): the texture spans no more pages.
    l.wms = l.wmt = 2;
    l.maxu = std::min<std::uint32_t>(strip.scax1, std::min<std::uint32_t>(strip.fbw * 64, 1024) - 1);
    l.maxv = std::min<std::uint32_t>(strip.scay1, 1023);
    l.lut = static_cast<std::uint32_t>(fingerprint(reinterpret_cast<const std::uint8_t *>(g_filter.lut), sizeof g_filter.lut)) | 1u;
    Batch &b = g_batch;
    if (b.open && (std::memcmp(&b.s, &l, sizeof l) != 0 || std::memcmp(b.lut, g_filter.lut, sizeof b.lut) != 0)) {
        if (std::memcmp(&b.s, &l, sizeof l) != 0) brk_setup(b.s, l), g_brk_diff |= kDfFilter;
        else g_brk_next = kBrkFilter;
        flush();
    }
    if (!b.open) {
        b.open = true;
        g_batch_serial = 0;
        b.s = l;
        std::memcpy(b.lut, g_filter.lut, sizeof b.lut);
        b.minx = b.miny = 1e9f;
        b.maxx = b.maxy = -1e9f;
    }
    const std::uint32_t n = (g_filter.page - strip.fbp) / 32;
    const float x0 = static_cast<float>(n % strip.fbw * 64), y0 = static_cast<float>(n / strip.fbw * 32);
    const auto corner = [&](float x, float y) {
        GLVertex o{};
        o.x = x + 0.5f, o.y = y + 0.5f;
        o.r = o.g = o.b = o.a = 0x80;
        o.s = x, o.t = y, o.q = 1.0f;
        return o;
    };
    const GLVertex a = corner(x0, y0), c = corner(x0 + 64, y0 + 32), x1y0 = corner(x0 + 64, y0), x0y1 = corner(x0, y0 + 32);
    const GLVertex quad[6] = {a, x1y0, x0y1, x1y0, c, x0y1};
    b.v.insert(b.v.end(), quad, quad + 6);
    grow(b, a.x, a.y);
    grow(b, c.x, c.y);
    ++g_count.filter_blocks;
}

std::uint64_t g_frames = 0;     // frames shown (frame_shown)
std::uint64_t g_race_from = 0;  // g_frames + 1 when the race colour filter first drew, 0 before

// True when the draw belongs to the race colour filter and has been taken care of.
bool filter_draw(const State &st, const Vertex *v) {
    if (!filter_shaped(st, g_setup)) return false;
    const Setup &s = g_setup;
    if (g_filter.step && !filter_step(st, s, v, g_filter.step)) {
        // Not observed: the block's sprites so far are lost (the warning says so in the log).
        ++g_count.filter_abandoned;
        warn("race colour filter: a block's draws broke off (that block is left unfiltered)");
        g_filter.step = 0;
    }
    if (!g_filter.step) {
        if (!filter_step(st, s, v, 0)) return false;
        // The strips' index texture must be the one that puts pixels back where they were.
        const std::vector<std::uint8_t> &want = strip_indices();
        if (want.empty()) return false;
        for (std::uint32_t y = 0; y < 32; ++y)
            for (std::uint32_t x = 0; x < 8; ++x)
                if ((read_pixel(PSMT8, s.fbp + kStripIndices, 1, x, y) & 255u) != want[y * 8 + x]) return false;
        g_filter.temp = s.fbp;
        g_filter.page = s.tbp;
        if (!g_race_from) g_race_from = g_frames + 1;  // PS2_BENCH_RACE counts from here
        g_race_seen_us.store(platform::clock_us(), std::memory_order_relaxed);
        std::memcpy(g_filter.lut, g_state.clut, sizeof g_filter.lut);
    }
    ++g_count.filter_dropped;
    if (++g_filter.step == 56) {
        g_filter.step = 0;
        filter_emit(s);
    }
    return true;
}

// An open batch that leaves bytes [first, end) alone: one of strips reading kept CLUTs or of
// filter blocks (their colours do not come from g_state.clut), drawing nowhere in them.
bool clut_noflush() {
    static const bool any = std::getenv("PS2_CLUT_NOFLUSH") != nullptr;
    return any;
}

bool batch_hits_span(std::uint32_t first, std::uint32_t end) {
    const Batch &b = g_batch;
    return b.open && span_of(b.s.fbp, b.s.fbw, b.s.fpsm, 0, 0, std::max<std::uint32_t>(b.s.fbw, 1) * 64, static_cast<std::uint32_t>(std::max(0.0f, std::ceil(b.maxy))) + 1).hits(first, end);
}

bool batch_spares(std::uint32_t first, std::uint32_t end) {
    const Batch &b = g_batch;
    // PS2_CLUT_NOFLUSH=1 (experiment): any open batch that draws nowhere near this CLUT stays open, not only the ones reading kept CLUTs; a CLUT load
    // then no longer closes every batch (each flush costs a GL submit; test 62's showroom spent 6-19 s of 30 s in CLUT loads).
    return b.open && (clut_noflush() || b.s.gpu_clut || b.s.lut || b.s.palv || (pal_vtx_on() && !(b.s.tme && indexed(b.s.tpsm)))) &&
           !span_of(b.s.fbp, b.s.fbw, b.s.fpsm, 0, 0, std::max<std::uint32_t>(b.s.fbw, 1) * 64, static_cast<std::uint32_t>(std::max(0.0f, std::ceil(b.maxy))) + 1)
                .hits(first, end);
}

// PS2_CLUT_CACHE: an open batch that reads a CPU palette (not kept-on-GPU CLUT, not the colour filter) and draws nowhere in
// bytes [first, end) may stay open over the CLUT load about to change g_state.clut: its palette is copied first (once).
bool clut_cache_spares(std::uint32_t first, std::uint32_t end) {
    const Batch &b = g_batch;
    if (!clut_cache_on()) return false;
    if (!b.open || b.s.gpu_clut || b.s.lut || !indexed(b.s.tpsm)) return ++gsdbg::c.cc_declined, false;
    if (span_of(b.s.fbp, b.s.fbw, b.s.fpsm, 0, 0, std::max<std::uint32_t>(b.s.fbw, 1) * 64, static_cast<std::uint32_t>(std::max(0.0f, std::ceil(b.maxy))) + 1).hits(first, end))
        return ++gsdbg::c.cc_declined, false;
    if (!g_clut_snap_live) {
        std::memcpy(g_clut_snap, g_state.clut, sizeof g_clut_snap);
        g_clut_snap_live = true;
    }
    ++g_clut_cache_spared;
    return true;
}

}  // namespace

bool on() { return g_wanted && !g_broken; }

void init() {
    const char *backend = std::getenv("PS2_GS");
    g_wanted = backend && std::strcmp(backend, "hw") == 0;
}

void range(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h,
           std::uint32_t &first, std::uint32_t &end) {
    first = end = 0;
    if (!w || !h) return;
    std::uint32_t pw, ph;
    page_dims(psm, pw, ph);
    const std::uint32_t per_row = std::max<std::uint32_t>(1, bw * 64 / pw);
    const std::uint32_t lo = x / pw + (y / ph) * per_row, hi = (x + w - 1) / pw + ((y + h - 1) / ph) * per_row;
    first = std::min((bp * 256 + lo * kPage) & ~(kPage - 1), kMemorySize);
    end = std::min((bp * 256 + hi * kPage + kPage + kPage - 1) & ~(kPage - 1), kMemorySize);
}

// A frame buffer FBW 0 wide: a row of pages is 0 pages long, so on the GS every page-high
// band of rows (32 for 32-bit) lands on the same page, and x runs on into the next pages.
// GT4 clears or fills memory this way at the race start, one page per draw over pages
// 0-209 (test 23: those draws were skipped, and a purple block of old memory showed
// through). A draw inside one page goes into the target that holds that page, moved to
// where the page lies in it; with no such target it gets a one-page-wide target of its own.
// Pixels outside the page are clipped (the GS would wrap them; GT4 stays inside).
// False: nothing of the draw is inside the page.
bool into_page(Batch &b) {
    Setup &s = b.s;
    std::uint32_t pw, ph;
    page_dims(s.fpsm, pw, ph);
    const std::uint32_t x0 = s.scax0, y0 = s.scay0;
    const std::uint32_t x1 = std::min<std::uint32_t>(s.scax1, pw - 1), y1 = std::min<std::uint32_t>(s.scay1, ph - 1);
    char what[200];
    const auto note = [&](const char *where) {  // what GT4 draws this way, once per kind
        std::snprintf(what, sizeof what,
                      "FBW 0 draw (%s): psm %02X kind %u box %.0fx%.0f, scissor %u-%u x %u-%u, tme %u tbp %u tbw %u psm %02X, abe %u abcd %u%u%u%u fix %u, "
                      "zte %u ztst %u zmsk %u, fbmsk %08X, ate %u atst %u",
                      where, s.fpsm, s.kind, b.maxx - b.minx, b.maxy - b.miny, s.scax0, s.scax1, s.scay0, s.scay1, s.tme, s.tme ? s.tbp : 0u,
                      s.tme ? s.tbw : 0u, s.tme ? s.tpsm : 0u, s.abe, s.a, s.b, s.c, s.d, s.fix, s.zte, s.ztst, s.zmsk, s.fbmsk, s.ate, s.atst);
        warn(what);
    };
    if (x0 > x1 || y0 > y1) {
        ++g_count.page_skipped;
        note("outside its page, skipped");
        return false;
    }
    const std::uint32_t cls = storage(s.fpsm);
    // Depth would land at the page's place in the target's own Z buffer, which need not be
    // where ZBP points: only draws that neither test nor write Z are moved.
    const bool no_depth = !s.zte || (s.ztst == 1 && s.zmsk);
    Target *into = nullptr;
    std::uint32_t k = 0;
    for (auto &o : g_targets) {
        Target &t = *o;
        if (!no_depth || t.psm != cls || s.fbp < t.bp || (s.fbp - t.bp) % 32u) continue;
        const std::uint32_t page = (s.fbp - t.bp) / 32u;
        if (page >= pages_per_row(t) * (t.h / ph)) continue;
        if (!into || (into->stale && !t.stale) || (into->stale == t.stale && t.used > into->used)) into = &t, k = page;
    }
    if (into) {
        const std::uint32_t dx = (k % pages_per_row(*into)) * pw, dy = (k / pages_per_row(*into)) * ph;
        for (GLVertex &v : b.v) v.x += static_cast<float>(dx), v.y += static_cast<float>(dy);
        b.minx += static_cast<float>(dx), b.maxx += static_cast<float>(dx);
        b.miny += static_cast<float>(dy), b.maxy += static_cast<float>(dy);
        s.fbp = into->bp;
        s.fbw = into->bw;
        s.scax0 = x0 + dx, s.scax1 = x1 + dx, s.scay0 = y0 + dy, s.scay1 = y1 + dy;
        if (s.zte) s.zte = 0, s.ztst = 0, s.zbp = 0, s.zmsk = 0;  // no_depth: Z changes nothing
        ++g_count.page_moved;
        note("moved into the target holding its page");
    } else {
        s.fbw = 1;
        s.scax1 = x1, s.scay1 = y1;
        ++g_count.page_own;
        note("on a one-page target");
    }
    return true;
}

// PS2_GL_THREAD: vertex vectors lent to the GL thread (see flush); the GL thread gives them back here.
std::mutex g_lent_mu;
std::vector<std::vector<GLVertex> *> g_lent_free;
std::vector<GLVertex> *lent_pool_take() {
    {
        std::lock_guard<std::mutex> lk(g_lent_mu);
        if (!g_lent_free.empty()) {
            std::vector<GLVertex> *v = g_lent_free.back();
            g_lent_free.pop_back();
            return v;
        }
    }
    return new std::vector<GLVertex>();
}
void lent_pool_give(void *p) {  // on the GL thread
    std::vector<GLVertex> *v = static_cast<std::vector<GLVertex> *>(p);
    glt::lent_returned(v->capacity() * sizeof(GLVertex));
    v->clear();
    std::lock_guard<std::mutex> lk(g_lent_mu);
    if (g_lent_free.size() < 8) g_lent_free.push_back(v);
    else delete v;
}

void flush() {
    if (!g_batch.open) {
        g_brk_next = kBrkOther;
        return;
    }
    const ClutSnapScope clut_snap_scope;  // PS2_CLUT_CACHE: read the batch's palette copy, then drop it
    if (g_clut_snap_live && gsdbg::on() && !g_batch.s.gpu_clut && !g_batch.s.lut && indexed(g_batch.s.tpsm) && !g_batch.s.palv && !g_batch.v.empty()) {
        // PS2_GS_DEBUG: the copy must hold the colours the batch's Setup hashed when its draws were made.
        const bool eight = g_batch.s.tpsm == PSMT8 || g_batch.s.tpsm == PSMT8H;
        const std::uint32_t first = eight ? 0u : (g_batch.s.csa & 15u) * 16u, count = eight ? 256u : 16u;
        std::uint32_t h = 2166136261u;
        for (std::uint32_t i = 0; i < count; ++i) h = (h ^ g_clut_snap[(first + i) & 511u]) * 16777619u;
        ++gsdbg::c.cc_checks;
        if (h != g_batch.s.clut) ++gsdbg::c.cc_bad;
    }
    g_batch.open = false;
    const int brk_why = g_brk_next;
    g_brk_next = kBrkOther;
    if (g_batch.v.empty()) return;
    ++g_brk.n[brk_why];
    g_brk.verts[brk_why] += g_batch.v.size();
    if (brk_why == kBrkSetup) ++g_brk.diff[g_brk_diff];
    if (brk_why == kBrkClutGpu || brk_why == kBrkReadClut) {
        const Setup &q = g_batch.s;
        ++g_brk.diff[0x10000u | q.tme | indexed(q.tpsm) << 1 | q.palv << 2 | q.fge << 3 | q.bilinear << 4 | (q.gpu_clut ? 1u : 0u) << 5 | (q.lut ? 1u : 0u) << 6];
    }
    apply_written();
    const Counters before = g_count;
    if (g_batch.s.fbw != 0 || into_page(g_batch)) run(g_batch);
    // Draws into Z-format targets, a few well into a race (test 26; from the 151st in test 27): GT4 draws its 640 x 224
    // target in format 30 whole every frame, after RAM sent it again (5 Mpx of uploads in 30 s).
    // Whether that upload can be skipped depends on how it is drawn, which this shows.
    static std::uint64_t z_draws = 0;
    const bool z_show = (storage(g_batch.s.fpsm) & 0x30u) == 0x30u && ++z_draws > 150 && z_draws <= 162;
    if (g_trace_left > 0 || z_show) {
        const Setup &s = g_batch.s;
        const Counters &n = g_count;
        char line[640];
        std::snprintf(line, sizeof line, "draw into bp %u bw %u psm %02X: kind %u, %u vertices, box %.0f,%.0f-%.0f,%.0f; tex %u tbp %u tbw %u psm %02X %ux%u cpsm %02X csa %u (%s%s%s%s); "
              "abe %u abcd %u%u%u%u fix %u; ate %u atst %u aref %u afail %u; zte %u ztst %u zmsk %u; fbmsk %08X; date %u",
              s.fbp, s.fbw, s.fpsm, s.kind, static_cast<unsigned>(g_batch.v.size()), g_batch.minx, g_batch.miny, g_batch.maxx, g_batch.maxy, s.tme, s.tbp,
              s.tbw, s.tpsm, 1u << s.tw, 1u << s.th, s.cpsm, s.csa,
              n.direct != before.direct ? "sampled in place" : n.remapped != before.remapped ? "indices read in place" : "",
              n.decodes != before.decodes ? "decoded" : n.decode_same != before.decode_same ? "unchanged" : "",
              n.gpu_clut_batches != before.gpu_clut_batches ? ", CLUT read on the GPU" : n.palettes != before.palettes ? ", new palette" : "", n.copies != before.copies ? ", copied" : "", s.abe, s.a, s.b, s.c, s.d, s.fix, s.ate,
              s.atst, s.aref, s.afail, s.zte, s.ztst, s.zmsk, s.fbmsk, s.date);
        trace("%s", line);
        if (z_show) {
            // Sprites arrive as two triangles each: the first few rectangles show how it is cut.
            std::string rects;
            for (std::size_t i = 0; i + 5 < g_batch.v.size() && i < 6 * 6; i += 6) {
                float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
                for (std::size_t j = i; j < i + 6; ++j)
                    x0 = std::min(x0, g_batch.v[j].x), y0 = std::min(y0, g_batch.v[j].y), x1 = std::max(x1, g_batch.v[j].x), y1 = std::max(y1, g_batch.v[j].y);
                char r[64];
                std::snprintf(r, sizeof r, "%s%.1f,%.1f-%.1f,%.1f", rects.empty() ? "" : " ", x0, y0, x1, y1);
                rects += r;
            }
            std::fprintf(stderr, "[hw] Z-format target draw %llu: %s; uploads before it %llu (%llu px), downloads %llu; first rectangles %s\n",
                         static_cast<unsigned long long>(z_draws), line, static_cast<unsigned long long>(n.uploads - before.uploads),
                         static_cast<unsigned long long>(n.upload_px - before.upload_px), static_cast<unsigned long long>(n.downloads - before.downloads),
                         rects.c_str());
        }
    }
    if (glt::lent_taken()) {
        // The GL thread reads these vertices in place: the vector goes with the draws and comes back (cleared, capacity kept) once they ran.
        std::vector<GLVertex> *own = lent_pool_take();
        own->swap(g_batch.v);
        glt::lend_release(&lent_pool_give, own, own->capacity() * sizeof(GLVertex));
    }
    g_batch.v.clear();
}

// ---- Track A step 3, complete (PS2_STATE_CACHE=1, default off): the Setup for one combination of GS registers
// (PRIM attributes, both contexts' TEX0/TEX1/CLAMP/ALPHA/TEST/FRAME/ZBUF/..., TEXA, FOGCOL, COLCLAMP, PABE) and one CLUT stamp
// is worked out once and remembered (direct-mapped, 256 entries). make_setup's other outputs (g_iip, g_ofx, g_ofy, g_zmax,
// g_zscale, g_valid) are remembered with it. Never used while a kept CLUT is on the GPU (make_setup then materialises or
// binds it, which has side effects) or for a Setup that is not valid (it warns). Every 64th hit is worked out again and
// compared byte for byte; a difference is logged, counted and the fresh value used.
bool state_cache_on() {
    static const bool on = [] {
        const char *e = std::getenv("PS2_STATE_CACHE");
        const bool b = e && *e && *e != '0';
        std::fprintf(stderr, "[hw] PS2_STATE_CACHE %s (Setup per register combination, cached)\n", b ? "on" : "off");
        return b;
    }();
    return on;
}

Setup make_setup_cached(const State &st) {
    if (!state_cache_on() || g_gpu_clut.on) return make_setup(st);
    struct Key {
        std::uint64_t w[9 + 26];
        std::uint32_t stamp;
        std::uint32_t pad;
    };
    struct Entry {
        bool used = false;
        Key key;
        Setup setup;
        bool iip;
        float ofx, ofy;
        std::uint32_t zmax;
        double zscale;
    };
    static Entry table[256];
    static std::uint64_t hits = 0, misses = 0, bad = 0;
    Key k;
    std::memset(&k, 0, sizeof k);
    const std::uint64_t head[9] = {st.prim, st.prmode, st.prmodecont, st.texa, st.fogcol, st.dimx, st.dthe, st.colclamp, st.pabe};
    std::memcpy(k.w, head, sizeof head);
    for (int c = 0; c < 2; ++c) {
        const Context &x = st.ctx[c];
        const std::uint64_t cw[13] = {x.tex0, x.clamp, x.tex1, x.tex2, x.xyoffset, x.miptbp1, x.miptbp2, x.scissor, x.alpha, x.test, x.fba, x.frame, x.zbuf};
        std::memcpy(k.w + 9 + c * 13, cw, sizeof cw);
    }
    k.stamp = g_clut_stamp;
    std::uint64_t h = 1469598103934665603ull;
    for (const std::uint64_t w : k.w) h = (h ^ w) * 1099511628211ull;
    h = (h ^ k.stamp) * 1099511628211ull;
    Entry &e = table[(h ^ (h >> 29)) & 255u];
    if (e.used && std::memcmp(&e.key, &k, sizeof k) == 0) {
        ++hits;
        ++gsdbg::c.su_hits;
        if (hits % 64 == 0) {
            const Setup fresh = make_setup(st);
            if (std::memcmp(&fresh, &e.setup, sizeof fresh) != 0) {
                ++bad;
                ++gsdbg::c.su_bad;
                std::fprintf(stderr, "[hw] PS2_STATE_CACHE MISMATCH in a Setup (%llu so far); the fresh one is used\n", static_cast<unsigned long long>(bad));
                e.used = false;
                return fresh;
            }
            if (hits % (64 * 2000) == 0)
                std::fprintf(stderr, "[hw] PS2_STATE_CACHE %llu hits, %llu misses, %llu mismatches\n", static_cast<unsigned long long>(hits), static_cast<unsigned long long>(misses),
                             static_cast<unsigned long long>(bad));
            return fresh;
        }
        g_iip = e.iip;
        g_ofx = e.ofx;
        g_ofy = e.ofy;
        g_zmax = e.zmax;
        g_zscale = e.zscale;
        g_valid = true;
        return e.setup;
    }
    ++misses;
    ++gsdbg::c.su_misses;
    const Setup made = make_setup(st);
    if (g_valid && !g_gpu_clut.on && !made.gpu_clut) {
        e.used = true;
        e.key = k;
        e.setup = made;
        e.iip = g_iip;
        e.ofx = g_ofx;
        e.ofy = g_ofy;
        e.zmax = g_zmax;
        e.zscale = g_zscale;
    }
    return made;
}

void update_setup(const State &st) {
    // A Setup reading kept CLUTs stays good only while one of its target is kept: after a CPU
    // load or materialize_clut, draws read g_state.clut again (a new Setup, a new batch).
    if (g_setup.gpu_clut && !(g_gpu_clut.on && g_gpu_clut.t->uid == g_setup.gpu_clut)) g_generation = g_setup_generation - 1;
    if (g_setup_generation == g_generation) return;
    g_generation = g_setup_generation;
    const Setup s = make_setup_cached(st);
    // The race colour filter's draws do not end a batch (filter_draw takes them, or draw() ends it).
    if (g_batch.open && !g_batch.s.atlas && std::memcmp(&s, &g_batch.s, sizeof s) != 0 && !filter_shaped(st, s)) brk_setup(g_batch.s, s), flush();  // an atlas batch is judged per draw (it holds a Setup no state ever is)
    g_setup = s;
    if (!++g_setup_serial) ++g_setup_serial;
}

// The race colour filter's draws (filter_shaped) for the Setup g_setup holds, worked out once per Setup.
bool g_shaped = false;
std::uint32_t g_shaped_serial = 0;
inline bool setup_shaped() {
    if (g_shaped_serial != g_setup_serial) {
        g_shaped_serial = g_setup_serial;
        g_shaped = pass_shaped(g_setup) || strip_shaped(g_setup);
    }
    return g_shaped;
}

// Whether the race effect buffers' draws are dropped now: seen + 2 s has not passed. A clock read
// costs 0.7 us on the Vita, so with PS2_FAST_GIF the time is read again for a new `seen`, and
// then only after 64 calls (once it is past, it stays past until `seen` changes).
bool race_window_open(std::uint64_t seen) {
    static std::uint64_t c_seen = 0, c_now = 0;
    static std::uint32_t c_calls = 0;
    if (seen != c_seen) {
        c_seen = seen;
        c_now = platform::clock_us();
        c_calls = 0;
    } else if (c_now - c_seen >= 2000000u) {
        return false;
    } else if (++c_calls >= 64) {
        c_now = platform::clock_us();
        c_calls = 0;
    }
    return c_now - c_seen < 2000000u;
}

// Race detection from the draws themselves (PS2_RACE_DETECT, default on; 0 = only the colour filter opens the race window, as before). The race colour filter
// (filter_draw) is the old and only signal, and it never fired in test 70's race (low effects and fast race stayed off). A race is recognised by its frame
// layout instead: the race frame is a 640-wide (bw 10) PSMCT32 colour target, and the reflection map (bw 2, 128 x 256) is drawn into the SAME base,
// aliasing the frame's first pages. Seeing a bw 2 colour draw at the base of a bw 10 target that took >= 32 draws opens the race window (the same
// g_race_seen_us the filter sets, at most once per presented frame) and remembers that base as the race frame bp (g_race_fbp), which low effects use
// instead of the hardcoded 6720. Real capture (test 70): frame bp 6720 bw 10, map bp 6720 bw 2, display copy 6720 -> DISPFB bp 4480 / 0 (PSMCT24).
bool g_race_detect = true;
std::uint32_t g_race_fbp = 0;  // learned race frame base (0: none yet)
struct RaceDetect {
    struct Slot {
        std::uint32_t bp = ~0u, n = 0;
        std::uint64_t used = 0;
    } slot[4];
    std::uint64_t stored_frame = ~0ull, seen = 0, detections = 0;
    std::uint32_t last_bp = ~0u;
} g_rd;
inline void race_detect(const Setup &s) {
    if (s.fpsm != PSMCT32 || (s.fbw != 10u && s.fbw != 2u)) return;
    RaceDetect::Slot *hit = nullptr, *oldest = &g_rd.slot[0];
    for (auto &sl : g_rd.slot) {
        if (sl.bp == s.fbp) hit = &sl;
        if (sl.used < oldest->used) oldest = &sl;
    }
    if (s.fbw == 10u) {
        if (!hit) {
            hit = oldest;
            hit->bp = s.fbp;
            hit->n = 0;
        }
        if (hit->n < 1000000u) ++hit->n;
        hit->used = g_rd.seen = g_rd.seen + 1;
        return;
    }
    if (!hit || hit->n < 32u || g_rd.stored_frame == g_frames) return;
    g_rd.stored_frame = g_frames;
    g_race_seen_us.store(platform::clock_us(), std::memory_order_relaxed);
    if (!g_race_from) g_race_from = g_frames + 1;
    if (g_race_fbp != s.fbp) {
        g_race_fbp = s.fbp;
        ++g_rd.detections;
        std::fprintf(stderr, "[lowfx] race detected from the draws: frame bp %u (bw 10 colour target, %u draws) with a bw 2 map drawn at the same base (detection #%llu)\n", s.fbp, hit->n,
                     static_cast<unsigned long long>(g_rd.detections));
    }
}

// PS2_LOW_FX (default on, PS2_LOW_FX=0 = exact old behaviour): trades race effects for fps by dropping draws as early as the Setup is known
// (before the colour filter, vertex conversion, batching and state setup). Only while a race is on (race_window_open, the colour filter drew in the last 2 s).
//  a) the 128 x 256 map (bp 6720 bw 2) is redrawn every PS2_LOW_FX_MAP_EVERY-th frame (default 4, 0 = never); in between its draws are dropped (stale reflections).
//  b) PS2_LOW_FX_POST (default 1): full-screen (>= 90% of 640 x 448) blended sprites into the race frame (bp PS2_LOW_FX_FRAME_BP, default 6720, bw 10)
//     that texture from a render target (blur / glow / colour filter / heat haze feedback) are dropped. Opaque draws, the clear and the display copy
//     (other target, no blending) are kept.
bool g_lowfx = true, g_lowfx_post = true, g_lowfx_bp_set = false;
std::uint32_t g_lowfx_every = 4, g_lowfx_bp = 6720;
struct LowFxCount {
    std::uint64_t map_drop = 0, map_keep = 0, post_passes = 0, post_prims = 0;
    bool in_post = false;
} g_lfc, g_lfc_shown;
inline bool lowfx_drop(const State &st, const Vertex *v, int count, bool fast) {
    const Setup &s = g_setup;
    // the race frame base: PS2_LOW_FX_FRAME_BP when given, else the one race_detect learned, else the old 6720
    const std::uint32_t frame_bp = g_lowfx_bp_set ? g_lowfx_bp : g_race_fbp ? g_race_fbp : g_lowfx_bp;
    if (s.fbp == frame_bp && s.fbw == 2u) {
        const std::uint64_t seen = g_race_seen_us.load(std::memory_order_relaxed);
        if (!seen || !(fast ? race_window_open(seen) : platform::clock_us() - seen < 2000000u)) return false;
        g_lfc.in_post = false;
        if (g_lowfx_every && g_frames % g_lowfx_every == 0) {
            ++g_lfc.map_keep;
            return false;
        }
        ++g_lfc.map_drop;
        return true;
    }
    if (!g_lowfx_post || s.fbp != frame_bp || s.fbw != 10u || !s.tme || !s.abe || (st.prim & 7u) != 6 || count < 2) return false;
    if (s.fpsm == PSMZ32 || s.fpsm == PSMZ24 || storage(s.fpsm) == PSMZ32) return false;
    const std::int64_t dx = static_cast<std::int64_t>(v[1].x) - static_cast<std::int64_t>(v[0].x);
    const std::int64_t dy = static_cast<std::int64_t>(v[1].y) - static_cast<std::int64_t>(v[0].y);
    // 12.4 fixed point: area in pixels = |dx * dy| / 256; 90% of 640 x 448 = 258048 px
    if ((dx < 0 ? -dx : dx) * (dy < 0 ? -dy : dy) < 258048ll * 256ll) {
        g_lfc.in_post = false;
        return false;
    }
    bool from_target = false;
    for (const auto &t : g_targets)
        if (t->bp == s.tbp && !t->stale) {
            from_target = true;
            break;
        }
    if (!from_target) {
        g_lfc.in_post = false;
        return false;
    }
    const std::uint64_t seen = g_race_seen_us.load(std::memory_order_relaxed);
    if (!seen || !(fast ? race_window_open(seen) : platform::clock_us() - seen < 2000000u)) return false;
    if (!g_lfc.in_post) ++g_lfc.post_passes;
    g_lfc.in_post = true;
    ++g_lfc.post_prims;
    return true;
}

AtlasSlot *g_atlas_last = nullptr;  // the slot of the last atlas draw in the open batch (null: none, or a plain draw)

// True when, run draw by draw, the draw `v` would find its target too short and make it grow after the open batch ran (see draw).
bool atlas_would_grow(const Batch &b, const Setup &s, const State &st, const Vertex *v, int count) {
    if (!s.zte) return false;
    float maxy = -1e9f;
    const int n = std::min(count, (st.prim & 7u) == 6 ? 2 : 3);
    for (int i = 0; i < n; ++i) maxy = std::max(maxy, (static_cast<float>(v[i].y) - g_ofy) / 16.0f + 0.5f);
    const int bottom_new = std::min(static_cast<int>(s.scay1), static_cast<int>(std::ceil(maxy)));
    if (bottom_new < 0) return false;
    std::uint32_t pw, ph;
    const std::uint32_t cls = storage(s.fpsm);
    page_dims(cls, pw, ph);
    (void)pw;
    const auto rows = [&](int bottom) { return std::min<std::uint32_t>((static_cast<std::uint32_t>(std::max(bottom, 0)) + 1 + ph - 1) / ph * ph, 2048u); };
    std::uint32_t have = rows(std::min(static_cast<int>(b.s.scay1), static_cast<int>(std::ceil(b.maxy))));
    for (const auto &t : g_targets)
        if (t->bp == s.fbp && t->bw == s.fbw && t->psm == cls) have = std::max(have, t->h);
    return rows(bottom_new) > have;
}

void draw(const State &st, const Vertex *v, int count) {
    if (!g_ready && !ensure()) return;
    const bool fast = ps2::gs::g_fast_gif > 0;
    update_setup(st);
    if (!g_valid) return;
    if (g_skip_all) return;
    for (const std::uint32_t f : g_skip) if (f == g_setup.fbp) return;
    for (const auto &f : g_skip_fb) if (f.first == g_setup.fbp && f.second == g_setup.fbw) return;
    if (g_race_detect) race_detect(g_setup);
    if (g_lowfx && lowfx_drop(st, v, count, fast)) return;
    if (g_setup.fbp == 12224u || g_setup.fbp == 12576u || g_setup.fbp == 11936u || (g_setup.fbw == 10 && (g_setup.fpsm == PSMZ32 || g_setup.fpsm == PSMZ24 || storage(g_setup.fpsm) == PSMZ32))) {
        // (test 58: another race had the effect buffers at bp 13632/13664/13696, so a Z-format colour target 640 wide counts too)
        // Race effect buffers (blur/bloom/heat haze, RENDERER_MAP): test 54/55 measured 2.2 -> 3.9 fps
        // with their draws dropped, only while a race is on (the colour filter drew in the last 2 s).
        // PS2_FAST_RACE=0 keeps them.
        if (g_fast_race) {
            const std::uint64_t seen = g_race_seen_us.load(std::memory_order_relaxed);
            if (seen && (fast ? race_window_open(seen) : platform::clock_us() - seen < 2000000u)) return;
        }
    }
    if (fast ? ((st.prim & 7u) == 6 && !filter_off() && setup_shaped() && filter_draw(st, v)) : filter_draw(st, v)) return;
    // PS2_PAL_VTX: the palette's row is settled before the batch is looked at (a wrap of the rows draws the open batch first).
    const std::uint32_t palv_row = g_setup.palv ? palv_index(g_setup) : 0u;
    const std::uint32_t palv_base = palv_row / kPalvGroup * kPalvGroup;
    Batch &b = g_batch;
    // PS2_TEX_ATLAS: a draw of a small indexed texture is batched under a Setup without the texture's address (its slot is in the vertices).
    Setup atl_setup;
    AtlasSlot *atl_slot = nullptr;
    const bool atl = atlas_on() && atlas_try(g_setup, static_cast<std::uint32_t>(st.prim) & 7u, count, atl_setup, atl_slot);
    const Setup &gsu = atl ? atl_setup : g_setup;
    if (b.open && b.s.palv && g_setup.palv && b.palbase != palv_base) g_brk_next = kBrkPalGroup, flush();
    if (b.open) {
        if (atl || !fast || g_batch_serial != g_setup_serial) {
            if (std::memcmp(&b.s, &gsu, sizeof gsu) != 0) brk_setup(b.s, gsu), flush();
            else if (!atl) g_batch_serial = g_setup_serial;  // equal: the batch holds this Setup (a no-op for the old path, which never reads it)
        }
    }
    // PS2_TEX_ATLAS: where the old path ends a batch because the texture changes, a target that would have to grow for this draw has its depth buffer
    // made again by the growth (find_target drops and remakes it): the earlier draws' Z is gone for this one. A joined batch would keep it, so it ends here.
    if (b.open && atl && g_atlas_last && g_atlas_last != atl_slot && atlas_would_grow(b, g_setup, st, v, count)) g_brk_next = kBrkOther, flush();
    if (!b.open) {
        g_atlas_last = nullptr;
        b.open = true;
        g_batch_serial = atl ? 0u : g_setup_serial;  // 0: no Setup serial matches (an atlas batch holds a Setup g_setup never was)
        b.s = gsu;
        b.palbase = palv_base;
        if (fast && b.v.capacity() == 0) b.v.reserve(8192);
        b.minx = b.miny = 1e9f;
        b.maxx = b.maxy = -1e9f;
    }
    g_atlas_last = atl ? atl_slot : nullptr;
    const Setup &s = b.s;
    const std::uint32_t prim = static_cast<std::uint32_t>(st.prim) & 7u;
    ++g_count.prims;
    const std::size_t had = b.v.size();
    switch (prim) {
    case 0: {
        GLVertex o = convert(s, v[0], v[0], v[0]);
        o.x = std::floor(o.x - 0.5f) + 0.5f;
        o.y = std::floor(o.y - 0.5f) + 0.5f;
        b.v.push_back(o);
        grow(b, o.x, o.y);
        break;
    }
    case 1: case 2:
        for (int i = 0; i < 2; ++i) {
            const GLVertex o = convert(s, v[i], g_iip ? v[i] : v[1], v[i]);
            b.v.push_back(o);
            grow(b, o.x, o.y);
        }
        break;
    case 3: case 4: case 5:
        if (count < 3) break;
        for (int i = 0; i < 3; ++i) {
            const GLVertex o = convert(s, v[i], g_iip ? v[i] : v[2], v[i]);
            b.v.push_back(o);
            grow(b, o.x, o.y);
        }
        break;
    case 6: {
        // Colour, Z, Q and fog of the second vertex; S/T (or U/V) spread across the rectangle.
        const GLVertex a = convert(s, v[0], v[1], v[1]), c = convert(s, v[1], v[1], v[1]);
        GLVertex x1y0 = c, x0y1 = a;
        x1y0.y = a.y, x1y0.t = a.t;
        x0y1.y = c.y, x0y1.t = c.t;
        const GLVertex quad[6] = {a, x1y0, x0y1, x1y0, c, x0y1};
        b.v.insert(b.v.end(), quad, quad + 6);
        grow(b, a.x, a.y);
        grow(b, c.x, c.y);
        break;
    }
    default:
        break;
    }
    if (atl) {
        // The slot, its region, the wrap modes and the s, t scale ride in attribute 3.
        const float tw = static_cast<float>(1u << g_setup.tw), th = static_cast<float>(1u << g_setup.th);
        const float pa = static_cast<float>(atl_slot->ax + 1024u * atl_slot->ay);
        const float pb = static_cast<float>(atl_slot->kw + 512u * atl_slot->kh + 262144u * ((g_setup.wms != 0) + 2u * (g_setup.wmt != 0)));  // modes: 0 repeat, 1 clamp (a region clamps within the region)
        const float pc = static_cast<float>(atl_slot->x0 + 1024u * atl_slot->y0);
        const float pd = s.fst ? 1.0f + 2048.0f : tw + 2048.0f * th;
        for (std::size_t i = had; i < b.v.size(); ++i) {
            GLVertex &o = b.v[i];
            o.atl_a = pa, o.atl_b = pb, o.atl_c = pc, o.atl_d = pd;
        }
    }
    if (s.palv) {
        for (std::size_t i = had; i < b.v.size(); ++i) b.v[i].f = (s.fge ? b.v[i].f : 0.0f) + 256.0f * static_cast<float>(palv_row - b.palbase);
    }
    if (s.gpu_clut) {
        // update_setup made sure the kept CLUT is in s.gpu_clut's target; make_setup that the
        // draw has no fog, so the fog slot carries where the CLUT lies (clut_on_gpu: x and y
        // are multiples of 8).
        const float k = static_cast<float>(g_gpu_clut.ox / 8 + g_gpu_clut.oy / 8 * 256);
        if (had == 0 || b.v[had - 1].f != k) ++g_count.gpu_clut_draws;
        for (std::size_t i = had; i < b.v.size(); ++i) b.v[i].f = k;
    }
}

bool draw_strips(const State &st, const Vertex *v, const int *lens, int n) {
    if (!g_ready && !ensure()) return false;
    int total = 0;
    for (int k = 0; k < n; ++k) {
        if (lens[k] < 3) return false;
        total += lens[k];
    }
    for (int i = 0; i < total; ++i)
        if (v[i].x > 0xFFFFu || v[i].y > 0xFFFFu) return false;  // clip pre-pass: the guard band is 12.4 fixed point in 16 bits
    State s = st;
    s.prim = (s.prim & ~7ull) | 3ull;  // triangles: the provoking vertex (last) is the same as in a strip
    const Vertex *p = v;
    for (int k = 0; k < n; ++k, p += lens[k - 1])
        for (int i = 2; i < lens[k]; ++i) {
            // strip winding alternates; the GS does not cull, so only the vertex order for flat colour matters
            const Vertex tri[3] = {p[i - 2], p[i - 1], p[i]};
            draw(s, tri, 3);
        }
    ++g_native_strips_calls;
    return true;
}

void before_read(std::uint32_t first, std::uint32_t end, int why) {
    if (!g_ready) return;
    if (why != kWhyWrite && end - first < kMemorySize) trace("CPU reads bytes %X-%X (%s)", first, end, kWhyName[why]);
    if (end - first < kMemorySize) check_depth({first, end}, "the CPU reads or writes a Z buffer (depth is kept on the GPU only)");
    if (!((g_batch.s.lut || (why == kWhyClut && (clut_noflush() || g_batch.s.palv || (pal_vtx_on() && !(g_batch.s.tme && indexed(g_batch.s.tpsm)))))) && batch_spares(first, end)) && !(why == kWhyClut && clut_cache_spares(first, end))) g_brk_next = (why == kWhyClut && batch_hits_span(first, end)) ? kBrkClutHit : kBrkReadTransfer + why, flush();  // a filter batch stays open over the CLUT loads between its blocks
    apply_written();
    for (auto &t : g_targets)
        if (t->dirty && t->span.hits(first, end)) {
            if (why == kWhyClut && dirty_in(*t, pages_in(*t, first, end))) {
                char key[192];
                std::snprintf(key, sizeof key, "clut page %u in bp %u bw %u psm %02X h %u, last %s", first / kPage, t->bp, t->bw, t->psm, t->h, drew_text(*t));
                ++g_clut_from[key];
                if (kCpuDraws) cpu_mark(first, end, true);  // draws there go to the CPU from now on
            }
            if (fresh_covers(*t, first, end)) {
                ++g_count.fresh_reads;
                continue;
            }
            if (why == kWhyWrite && dirty_in(*t, pages_in(*t, first, end))) {
                char key[256];
                std::snprintf(key, sizeof key, "%s over bp %u bw %u psm %02X h %u, last %s", g_write_desc, t->bp, t->bw, t->psm, t->h, drew_text(*t));
                ++g_write_from[key];
            }
            download(*t, why, pages_in(*t, first, end));
        }
}

// Pages a transfer writes every byte of: what GL drew there is replaced, so it need not come
// to RAM first. In a race GT4 sends its textures each frame over the pages a 640 x 224
// target was drawn in (test 25: about 20 downloads a frame, 957 in 30 s, for this).
// Formats that write only some bits of each word (24-bit, 8H, 4HL, 4HH) are left out.
void forget_overwritten(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) {
    switch (psm) {
    case PSMCT32: case PSMCT16: case PSMCT16S: case PSMT8: case PSMT4: case PSMZ32: case PSMZ16: case PSMZ16S: break;
    default: return;
    }
    std::uint32_t pw, ph;
    page_dims(psm, pw, ph);
    if (!bw || (bw * 64) % pw || x + w > 2048 || y + h > 2048) return;
    const std::uint32_t per_row = bw * 64 / pw;
    const std::uint32_t c0 = (x + pw - 1) / pw, c1 = std::min((x + w) / pw, per_row);  // whole page columns [c0, c1)
    const std::uint32_t r0 = (y + ph - 1) / ph, r1 = (y + h) / ph;                      // whole page rows [r0, r1)
    if (c0 >= c1 || r0 >= r1) return;
    for (std::uint32_t r = r0; r < r1; ++r) {
        // Bytes [a, z) of memory the transfer replaces in this row of its pages.
        const std::uint64_t a = static_cast<std::uint64_t>(bp) * 256 + static_cast<std::uint64_t>(r * per_row + c0) * kPage;
        const std::uint64_t z = static_cast<std::uint64_t>(bp) * 256 + static_cast<std::uint64_t>(r * per_row + c1) * kPage;
        if (z > kMemorySize) break;
        for (auto &tp : g_targets) {
            Target &t = *tp;
            if (!t.dirty || !t.span.hits(static_cast<std::uint32_t>(a), static_cast<std::uint32_t>(z))) continue;
            const std::uint64_t base = static_cast<std::uint64_t>(t.bp) * 256;
            if (z <= base) continue;
            // t's pages lying wholly inside [a, z).
            const std::uint64_t k0 = a <= base ? 0 : (a - base + kPage - 1) / kPage, k1 = (z - base) / kPage;
            const std::uint32_t tper = pages_per_row(t);
            for (std::uint64_t k = k0; k < k1; ++k) {
                const std::uint64_t row = k / tper, col = k % tper;
                if (row >= 64 || col >= 64) break;
                if (!(t.dirty >> row & 1) || !(t.cols[row] >> col & 1)) continue;
                if (t.bp % 32 == 0) clear_fresh(t.bp / 32 + static_cast<std::uint32_t>(k));
                t.cols[row] &= ~(1ull << col);
                if (!t.cols[row]) t.dirty &= ~(1ull << row);
                ++g_count.write_skipped;
            }
        }
    }
}

// A PSMCT32 transfer of whole 8 x 8 blocks over pages 32-bit colour targets hold drawing on:
// its blocks become fresh instead of the pages coming to RAM first (see g_fresh).
bool fresh_write(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h,
                 std::uint32_t first, std::uint32_t end) {
    if (no_fresh() || psm != PSMCT32 || !bw || ((x | y | w | h) & 7u) || !w || !h || x + w > 2048 || y + h > 2048 || w * h > 256 * 256) return false;
    bool any = false;
    for (auto &tp : g_targets) {
        const Target &t = *tp;
        if (!t.dirty || t.stale || !t.span.hits(first, end) || !dirty_in(t, pages_in(t, first, end))) continue;
        if (!fresh_kind(t.psm) || t.bp % 32) return false;
        any = true;
    }
    if (!any) return false;
    for (std::uint32_t by = y; by < y + h; by += 8)
        for (std::uint32_t bx = x; bx < x + w; bx += 8)
            if (address32(bp, bw, bx, by) % 256) return false;
    for (std::uint32_t by = y; by < y + h; by += 8)
        for (std::uint32_t bx = x; bx < x + w; bx += 8) {
            const std::uint32_t a = address32(bp, bw, bx, by), p = a / kPage;
            if (p >= kPages) continue;
            bool drawn = false;
            for (const auto &tp : g_targets) {
                std::uint32_t r, c;
                if (!tp->stale && page_dirty(*tp, p, r, c)) drawn = true;
            }
            if (!drawn) continue;
            if (!g_fresh[p]) ++g_fresh_pages;
            g_fresh[p] |= 1u << ((a % kPage) / 256);
            ++g_count.fresh_blocks;
        }
    ++g_count.fresh_writes;
    return true;
}

// See PartialWrite: true when the write's pixels form one rectangle of the only 32-bit
// target holding drawing there (then no read-back is needed).
bool partial_write(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h,
                   std::uint32_t first, std::uint32_t end) {
    static const bool off = std::getenv("PS2_NO_PARTIAL") != nullptr;
    if (off || psm != PSMCT32 || !bw || !w || !h || w * h > 64 * 64) return false;
    Target *only = nullptr;
    for (auto &tp : g_targets) {
        Target &t = *tp;
        if (!t.dirty || t.stale || !t.span.hits(first, end) || !dirty_in(t, pages_in(t, first, end))) continue;
        if (only || t.psm != PSMCT32 || t.bp % 32) return false;
        only = &t;
    }
    if (!only) return false;
    // The pixel of a PSMCT32 page holding each of its words.
    static const std::vector<std::uint16_t> where = [] {
        std::vector<std::uint16_t> v(2048);
        for (std::uint32_t py = 0; py < 32; ++py)
            for (std::uint32_t px = 0; px < 64; ++px) v[(address32(0, 1, px, py) & 8191u) / 4] = static_cast<std::uint16_t>(px | py << 8);
        return v;
    }();
    const Target &t = *only;
    const std::uint32_t per_row = pages_per_row(t), base = t.bp / 32;
    std::uint32_t x0 = ~0u, y0 = ~0u, x1 = 0, y1 = 0;
    for (std::uint32_t j = 0; j < h; ++j)
        for (std::uint32_t i = 0; i < w; ++i) {
            const std::uint32_t a = address32(bp, bw, (x + i) & 0x7FFu, (y + j) & 0x7FFu), pg = a / kPage;
            if (pg < base) return false;
            const std::uint32_t k = pg - base, row = k / per_row, col = k % per_row;
            const std::uint32_t at = where[(a % kPage) / 4];
            const std::uint32_t tx = col * 64 + (at & 255u), ty = row * 32 + (at >> 8);
            if (tx >= t.w || ty >= t.h) return false;
            x0 = std::min(x0, tx), y0 = std::min(y0, ty), x1 = std::max(x1, tx + 1), y1 = std::max(y1, ty + 1);
        }
    if ((x1 - x0) * (y1 - y0) != w * h) return false;  // not one rectangle in the target
    g_partial.push_back({only, x0, y0, x1, y1});
    ++g_count.partial_writes;
    trace("  CPU write kept for GL as pixels %u,%u-%u,%u of bp %u", x0, y0, x1, y1, t.bp);
    return true;
}

// PS2_UPLOAD_TO_TARGET (default OFF): a CPU write (image transfer, any of CT32/CT16/CT16S/T8/T4) over pages one 32-bit colour
// target holds drawing on. Every 32-bit word the write covers whole (all 8 nibbles) on a page GL holds newer is a pixel of the
// target: those pixels go to GL from RAM by themselves (apply_written, as PartialWrite), the page's other pixels stay GL's, and the
// target is not read back. A word the write covers only in part on such a page (RAM would need GL's other bits) -> false, read back.
bool upload_to_target(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h,
                      std::uint32_t first, std::uint32_t end) {
    if (!upload_to_target_on() || !bw || !w || !h || w * h > 256 * 256) return false;
    std::uint32_t nibbles;  // per pixel
    switch (psm) {
    case PSMCT32: nibbles = 8; break;
    case PSMCT16: case PSMCT16S: nibbles = 4; break;
    case PSMT8: nibbles = 2; break;
    case PSMT4: nibbles = 1; break;
    default: return false;
    }
    Target *only = nullptr;
    for (auto &tp : g_targets) {
        Target &t = *tp;
        if (!t.dirty || t.stale || !t.span.hits(first, end) || !dirty_in(t, pages_in(t, first, end))) continue;
        if (only || t.psm != PSMCT32 || t.bp % 32 || t.scaled) return false;
        only = &t;
    }
    if (!only) return false;
    static const std::vector<std::uint16_t> where = [] {
        std::vector<std::uint16_t> v(2048);
        for (std::uint32_t py = 0; py < 32; ++py)
            for (std::uint32_t px = 0; px < 64; ++px) v[(address32(0, 1, px, py) & 8191u) / 4] = static_cast<std::uint16_t>(px | py << 8);
        return v;
    }();
    // (word index << 3 | nibble within the word) of every nibble the write sets.
    std::vector<std::uint32_t> nib;
    nib.reserve(static_cast<std::size_t>(w) * h * nibbles);
    for (std::uint32_t j = 0; j < h; ++j)
        for (std::uint32_t i = 0; i < w; ++i) {
            const std::uint32_t xx = (x + i) & 0x7FFu, yy = (y + j) & 0x7FFu;
            std::uint32_t n;  // first nibble address
            if (psm == PSMT4) n = address4(bp, bw, xx, yy);
            else n = pixel_address(psm, bp, bw, xx, yy) * 2;
            for (std::uint32_t k = 0; k < nibbles; ++k) nib.push_back((n + k) % (kMemorySize * 2));
        }
    std::sort(nib.begin(), nib.end());
    nib.erase(std::unique(nib.begin(), nib.end()), nib.end());
    const Target &t = *only;
    const std::uint32_t per_row = pages_per_row(t), base = t.bp / 32;
    struct Run {
        std::uint32_t y, x0, x1, mask;
    };
    struct Px {
        std::uint32_t y, x, mask;
        bool operator<(const Px &o) const { return mask != o.mask ? mask < o.mask : y != o.y ? y < o.y : x < o.x; }
    };
    std::vector<Run> runs;
    std::vector<Px> px;  // covered words on dirty pages: where, and which bytes the write sets
    for (std::size_t i = 0; i < nib.size();) {
        const std::uint32_t word = nib[i] / 8;
        std::size_t e = i;
        while (e < nib.size() && nib[e] / 8 == word) ++e;
        const std::uint32_t a = word * 4, pg = a / kPage;
        std::uint32_t row, col;
        const bool drawn = pg >= base && page_dirty(t, pg, row, col);
        if (drawn) {
            unsigned m = 0;
            for (std::size_t q = i; q < e; ++q) m |= 1u << (nib[q] & 7u);
            unsigned bytes = 0;  // bytes of the word the write sets whole; one nibble of a byte -> GL's other nibble is needed
            for (unsigned b = 0; b < 4; ++b) {
                const unsigned pair = m >> (2 * b) & 3u;
                if (pair == 3u) bytes |= 1u << b;
                else if (pair) return false;
            }
            if (bytes != 0xFu && (std::getenv("PS2_UPLOAD_WAIT") || !target_fbo(*only))) return false;  // a masked upload is a draw
            const std::uint32_t k = pg - base, at = where[(a % kPage) / 4];
            const std::uint32_t tx = (k % per_row) * 64 + (at & 255u), ty = (k / per_row) * 32 + (at >> 8);
            if (tx < t.w && ty < t.h) px.push_back({ty, tx, bytes});
        }
        i = e;
    }
    if (px.empty()) return false;
    std::sort(px.begin(), px.end());
    for (std::size_t i = 0; i < px.size();) {
        std::size_t e = i + 1;
        while (e < px.size() && px[e].mask == px[i].mask && px[e].y == px[i].y && px[e].x == px[e - 1].x + 1) ++e;
        runs.push_back({px[i].y, px[i].x, px[e - 1].x + 1, px[i].mask});
        i = e;
    }
    std::sort(runs.begin(), runs.end(), [](const Run &a, const Run &b) { return a.mask != b.mask ? a.mask < b.mask : a.x0 != b.x0 ? a.x0 < b.x0 : a.x1 != b.x1 ? a.x1 < b.x1 : a.y < b.y; });
    for (std::size_t i = 0; i < runs.size();) {
        std::size_t e = i + 1;
        while (e < runs.size() && runs[e].mask == runs[i].mask && runs[e].x0 == runs[i].x0 && runs[e].x1 == runs[i].x1 && runs[e].y == runs[e - 1].y + 1) ++e;
        g_partial.push_back({only, runs[i].x0, runs[i].y, runs[i].x1, runs[e - 1].y + 1, static_cast<std::uint8_t>(runs[i].mask)});
        ++g_count.upload_target_rects;
        i = e;
    }
    ++g_count.upload_target_writes;
    trace("  CPU write psm %02X kept for GL as %u words of bp %u", psm, static_cast<unsigned>(px.size()), t.bp);
    return true;
}

void before_write(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) {
    if (!g_ready) return;
    std::uint32_t first, end;
    range(bp, bw, psm, x, y, w, h, first, end);
    trace("CPU writes bytes %X-%X (image transfer: psm %02X bw %u, %ux%u at %u,%u)", first, end, psm, bw, w, h, x, y);
    std::snprintf(g_write_desc, sizeof g_write_desc, "write bp %u bw %u psm %02X %ux%u at %u,%u", bp, bw, psm, w, h, x, y);
    g_brk_next = kBrkUpload;
    flush();  // draws so far land before the transfer
    apply_written();
    if (!no_write_skip()) forget_overwritten(bp, bw, psm, x, y, w, h);
    if (!fresh_write(bp, bw, psm, x, y, w, h, first, end) && !partial_write(bp, bw, psm, x, y, w, h, first, end) &&
        !upload_to_target(bp, bw, psm, x, y, w, h, first, end)) before_read(first, end, kWhyWrite);
    if (first < end) g_written.push_back({first, end});
}

// PS2_UPLOAD_SAME_SKIP: whether RAM bytes [first, end) are the whole truth: no live render target holds (possibly newer) pixels there and the open
// batch draws nowhere near. Then an upload equal to RAM changes nothing for any target or texture.
bool upload_ram_current(std::uint32_t first, std::uint32_t end) {
    if (!g_ready || g_broken) return false;
    for (const auto &tp : g_targets)
        if (!tp->stale && tp->span.hits(first, end)) return false;
    const Batch &b = g_batch;
    if (b.open &&
        span_of(b.s.fbp, b.s.fbw, b.s.fpsm, 0, 0, std::max<std::uint32_t>(b.s.fbw, 1) * 64, static_cast<std::uint32_t>(std::max(0.0f, std::ceil(b.maxy))) + 1).hits(first, end))
        return false;
    return true;
}

bool clut_on_gpu(std::uint32_t cbp) {
    if (!g_ready || g_broken || gpu_cluts_off()) return false;
    const std::uint32_t first = cbp * 256u, end = first + 1024u;
    if (end > kMemorySize) return false;
    // Draws so far must be in GL before its pixels are looked for. A batch of strips reading
    // kept CLUTs (or of filter blocks) stays open (the next one joins it) unless it draws where
    // this CLUT lies: what GT4 drew into the CLUT's target went out when that batch began.
    if (!batch_spares(first, end) && !clut_cache_spares(first, end)) g_brk_next = batch_hits_span(first, end) ? kBrkClutHit : kBrkClutGpu, flush();
    apply_written();
    Target *found = nullptr;
    for (auto &tp : g_targets) {
        Target &t = *tp;
        if (t.stale || !t.span.hits(first, end) || !dirty_in(t, pages_in(t, first, end))) continue;
        if (found) {
            ++g_clut_refused[kRefusedTwo];
            return false;
        }
        found = &t;
    }
    if (!found) return false;  // RAM has it: loading it costs no wait
    if (fresh_in(*found, first, end)) return false;  // the CPU wrote it since: RAM has it
    std::uint32_t ox, oy;
    if (!clut_place(*found, cbp, ox, oy) || ox % 8 || oy % 8 || oy / 8 >= 256) {
        ++g_clut_refused[kRefusedPlace];
        return false;
    }
    const Pages p = pages_in(*found, first, end);
    const std::uint32_t per_row = pages_per_row(*found);
    for (std::uint32_t k = p.lo; k <= p.hi; ++k)
        if (k / per_row < 64 && (found->need >> (k / per_row) & 1) && (found->need_cols[k / per_row] >> (k % per_row) & 1)) {
            ++g_clut_refused[kRefusedNeed];
            return false;
        }
    if (!++g_gpu_clut_ids) ++g_gpu_clut_ids;  // 0 means none
    g_gpu_clut = {true, found, cbp, ox, oy, g_gpu_clut_ids};
    ++g_count.gpu_cluts;
    trace("CLUT at %X kept on the GPU: bp %u bw %u at %u,%u", first, found->bp, found->bw, ox, oy);
    if (g_count.gpu_cluts >= kTraceAfter) start_trace("CLUT kept on the GPU", g_count.gpu_cluts);
    return true;
}

// Each filter block's 8 strips load their CLUTs from the temporary page, which the port no
// longer draws into: those loads read stale pixels, for strips that are left out. In test 29
// they were 33,600 CPU CLUT loads per 30 s of race, 9 s of the render thread. Only the load
// for the strip filter_step expects next is skipped. PS2_NO_CLUT_SKIP=1 does them all.
bool filter_skips_clut(std::uint32_t cbp) {
    static const bool off = std::getenv("PS2_NO_CLUT_SKIP") != nullptr;
    if (off || !g_ready || g_broken || filter_off() || g_filter.step < 48 || cbp != g_filter.temp + kStripClut[g_filter.step - 48]) return false;
    ++g_count.filter_cluts;
    return true;
}

void before_clut_load(bool whole) {
    if (!g_gpu_clut.on) return;
    if (!whole) {
        materialize_clut(kClutPartial);
        return;
    }
    g_gpu_clut.on = false;
    ++g_clut_ram[kClutReplaced];
}

void clut_to_ram() {
    if (g_gpu_clut.on) materialize_clut(kClutSaved);
}

bool draw_on_cpu(const State &st, const Vertex *v, int count) {
    if (!g_cpu_pages || !g_ready || g_broken) return false;
    update_setup(st);
    if (!g_valid) return false;
    const Setup &s = g_setup;
    const std::uint32_t prim = static_cast<std::uint32_t>(st.prim) & 7u;
    const int n = prim == 0 ? 1 : (prim == 1 || prim == 2 || prim == 6) ? 2 : 3;
    if (prim == 7 || count < n) return false;
    float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
    std::uint32_t minu = ~0u, minv = ~0u, maxu = 0, maxv = 0;
    for (int i = 0; i < n; ++i) {
        const float x = (static_cast<float>(v[i].x) - g_ofx) / 16.0f, y = (static_cast<float>(v[i].y) - g_ofy) / 16.0f;
        minx = std::min(minx, x), maxx = std::max(maxx, x);
        miny = std::min(miny, y), maxy = std::max(maxy, y);
        minu = std::min(minu, v[i].u), maxu = std::max(maxu, v[i].u);
        minv = std::min(minv, v[i].v), maxv = std::max(maxv, v[i].v);
    }
    const int x0 = std::max(static_cast<int>(s.scax0), static_cast<int>(std::floor(minx)));
    const int y0 = std::max(static_cast<int>(s.scay0), static_cast<int>(std::floor(miny)));
    const int x1 = std::min(static_cast<int>(s.scax1), static_cast<int>(std::ceil(maxx)));
    const int y1 = std::min(static_cast<int>(s.scay1), static_cast<int>(std::ceil(maxy)));
    if (x0 > x1 || y0 > y1 || x1 >= 2048 || y1 >= 2048) return false;
    std::uint32_t first, end;
    range(s.fbp, s.fbw, s.fpsm, static_cast<std::uint32_t>(x0), static_cast<std::uint32_t>(y0), static_cast<std::uint32_t>(x1 - x0 + 1),
          static_cast<std::uint32_t>(y1 - y0 + 1), first, end);
    if (!cpu_hit(first, end)) return false;
    const std::uint64_t px = static_cast<std::uint64_t>(x1 - x0 + 1) * static_cast<std::uint64_t>(y1 - y0 + 1);
    // Only the CLUT-making sprites (64x32 in test 18): test 19 also took the triangles GT4
    // draws into the same pages (80,000 a race interval) and the race got slower.
    bool ok = prim == 6 && px <= 4096 && (!s.zte || (s.ztst == 1 && s.zmsk)) &&
              (s.fpsm == PSMCT32 || s.fpsm == PSMCT24 || s.fpsm == PSMCT16 || s.fpsm == PSMCT16S);
    std::uint32_t tfirst = 0, tend = 0;
    if (ok && s.tme) {
        // The texels the draw reads: its U/V box when given in texels and inside the texture.
        const std::uint32_t tw = 1u << s.tw, th = 1u << s.th;
        std::uint32_t u0 = 0, v0 = 0, u1 = tw, v1 = th;
        if (s.fst && maxu / 16 < tw && maxv / 16 < th) u0 = minu / 16, v0 = minv / 16, u1 = maxu / 16 + 2, v1 = maxv / 16 + 2;
        u1 = std::min(u1, tw), v1 = std::min(v1, th);
        range(s.tbp, s.tbw, s.tpsm, u0, v0, u1 - u0, v1 - v0, tfirst, tend);
        ok = !(tfirst < end && first < tend);  // a draw reading its own frame stays on GL
    }
    if (!ok) {
        cpu_mark(first, end, false);
        ++g_cpu.refused;
        return false;
    }
    before_read(first, end, kWhyCpuDraw);
    if (s.tme) before_read(tfirst, tend, kWhyCpuDraw);
    g_written.push_back({first, end});
    ++g_cpu.draws;
    g_cpu.px += px;
    return true;
}

// A frame slower than 3 s says where the render thread's time went (shader builds stall the Vita).
struct FrameMark {
    Times us;
    double compile_ms;
    std::uint64_t programs, downloads, uploads, decodes;
    std::chrono::steady_clock::time_point at;
    bool set;
} g_frame_mark{};

void note_slow_frame() {
    const auto now = std::chrono::steady_clock::now();
    const FrameMark &m = g_frame_mark;
    const double ms = std::chrono::duration<double, std::milli>(now - m.at).count();
    if (m.set && ms > 3000.0)
        std::fprintf(stderr,
                     "[hw] slow frame: %.0f ms; render thread draw %.0f (texture decode %.0f, copies %.0f), upload %.0f, download %.0f; %llu shaders built (%.0f ms), "
                     "%llu downloads, %llu uploads, %llu texture decodes (the rest is the game itself)\n",
                     ms, (g_us.draw - m.us.draw) / 1e3, (g_us.decode - m.us.decode) / 1e3, (g_us.copy - m.us.copy) / 1e3, (g_us.upload - m.us.upload) / 1e3,
                     (g_us.download - m.us.download) / 1e3, static_cast<unsigned long long>(g_programs.size() - m.programs), g_compile_ms - m.compile_ms,
                     static_cast<unsigned long long>(g_count.downloads - m.downloads), static_cast<unsigned long long>(g_count.uploads - m.uploads),
                     static_cast<unsigned long long>(g_count.decodes - m.decodes));
    g_frame_mark = {g_us, g_compile_ms, g_programs.size(), g_count.downloads, g_count.uploads, g_count.decodes, now, true};
}

static bool present_draw(const DisplayRegs &r, std::uint32_t width, std::uint32_t height) {
    if (!ensure()) return false;
    note_slow_frame();
    const Timed timed(g_us.present, "present");
    g_brk_next = kBrkPresent;
    flush();
    trace("present");
    apply_written();
    const int circuit = (r.pmode & 2u) ? 1 : (r.pmode & 1u) ? 0 : -1;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (circuit < 0) return true;
    const std::uint64_t fb = r.dispfb[circuit], disp = r.display[circuit];
    const std::uint32_t fbp = static_cast<std::uint32_t>(fb) & 0x1FFu, fbw = static_cast<std::uint32_t>(fb >> 9) & 0x3Fu;
    const std::uint32_t psm = static_cast<std::uint32_t>(fb >> 15) & 0x1Fu;
    const std::uint32_t dbx = static_cast<std::uint32_t>(fb >> 32) & 0x7FFu, dby = static_cast<std::uint32_t>(fb >> 43) & 0x7FFu;
    const std::uint32_t magh = (static_cast<std::uint32_t>(disp >> 23) & 0xFu) + 1, magv = (static_cast<std::uint32_t>(disp >> 27) & 3u) + 1;
    const std::uint32_t w = ((static_cast<std::uint32_t>(disp >> 32) & 0xFFFu) + 1) / magh;
    std::uint32_t h = ((static_cast<std::uint32_t>(disp >> 44) & 0x7FFu) + 1) / magv;
    if ((r.smode2 & 3u) == 3u) h /= 2;  // field mode: each buffer line shows twice
    if (!fbw || !w || !h || w > 2048 || h > 2048 || storage(psm) == ~0u) return true;
    {
        std::uint32_t first, end;
        range(fbp * 32, fbw, storage(psm), 0, 0, fbw * 64, dby + h, first, end);
        cpu_mark(first, end, false);  // the shown frame comes from GL
    }
    Target *t = find_target(fbp * 32, fbw, storage(psm), dby + h);
    if (!t) return true;
    // 4:3 picture, centred.
    float sx = 1.0f, sy = 1.0f;
    const float aspect = static_cast<float>(width) / static_cast<float>(height);
    if (aspect > 4.0f / 3.0f) sx = (4.0f / 3.0f) / aspect;
    else sy = aspect / (4.0f / 3.0f);
    const float u0 = static_cast<float>(dbx) / static_cast<float>(t->w), u1 = static_cast<float>(dbx + w) / static_cast<float>(t->w);
    const float v0 = static_cast<float>(dby) / static_cast<float>(t->ah), v1 = static_cast<float>(dby + h) / static_cast<float>(t->ah);
    // GS row 0 is the top of the picture and GL's y points up.
    const float quad[16] = {-sx, sy, u0, v0, sx, sy, u1, v0, -sx, -sy, u0, v1, sx, -sy, u1, v1};
    glUseProgram(g_blit);
    gpu_sampled(*t);
    if (t->scaled) ++g_rs_stats.shown;
    glBindTexture(GL_TEXTURE_2D, t->tex);
    texture_params(GL_LINEAR, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, quad);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, quad + 2);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    g_gpu_busy = true;
    texture_params(GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);
    return true;
}

bool present(const DisplayRegs &r, std::uint32_t width, std::uint32_t height) {
    const bool shown = present_draw(r, width, height);
    if (glt::on()) {
        static const int ahead = [] {
            const char *e = std::getenv("PS2_GL_AHEAD");
            return e && *e ? std::max(1, std::atoi(e)) : 2;
        }();
        glt::frame_marker(ahead);  // at most `ahead` presented frames of GL work wait on the GL thread
    }
    return shown;
}

void gl_commit() { glt::commit(); }
bool gl_post(void (*fn)()) {
    if (!glt::on()) return false;
    glt::post_fn(fn);
    return true;
}
double gl_thread_cpu_ms() { return glt::on() ? glt::gl_cpu_ms() : 0.0; }

}  // namespace ps2::gs::hw
// For native/tools/capreplay/gs_analysis.cpp (built without PS2_HW, so it cannot call the hw:: functions).
extern "C" double ps2_gl_thread_cpu_ms() { return ps2::gs::hw::gl_thread_cpu_ms(); }
extern "C" void ps2_gl_fence() { glt::sync([] {}); }
namespace ps2::gs::hw {

// Called at each vblank, on the thread that renders. The Vita presents (and vitaGL collects
// garbage) once per vblank, and frees each frame's deletions FRAME_PURGE_FREQ (4) presents
// later; kDeletedFrames leaves a margin.
void set_skip(const char *list) {
    g_skip.clear();
    for (const char *p = list; *p;) {
        char *end = nullptr;
        const unsigned long n = std::strtoul(p, &end, 10);
        if (end == p) { ++p; continue; }
        g_skip.push_back(static_cast<std::uint32_t>(n));
        p = end;
    }
}

// PS2_BENCH="5400:flat=1;5500:flat=0,skip=12224 12576;5600:all=1;5700:all=0,skip=" (options.txt): at each vblank count the
// listed switches change (flat, all = drop every draw, skip = frame-buffer bases, remap4 = 0 turns the PSMT4 in-place read off), and the log says when, so the
// frame rate of each stretch of one scripted race run can be read off. Skip lists use spaces between numbers.
struct BenchStep {
    std::uint64_t frame;
    std::string what;
};
std::vector<BenchStep> g_bench;
std::size_t g_bench_next = 0;
bool g_bench_read = false, g_bench_race = false;

void bench_apply(const std::string &what) {
    for (std::size_t i = 0; i < what.size();) {
        const std::size_t e = what.find(',', i);
        const std::string kv = what.substr(i, e == std::string::npos ? std::string::npos : e - i);
        const std::size_t eq = kv.find('=');
        if (eq != std::string::npos) {
            const std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
            if (k == "flat") g_flat = v != "0";
            else if (k == "all") g_skip_all = v != "0";
            else if (k == "remap4") g_no_remap4 = v == "0";
            else if (k == "skip") set_skip(v.c_str());
            else if (k == "nearest") g_nearest_pal = v != "0";
            else if (k == "palcpu") g_pal_cpu = v != "0";
            else if (k == "noup") g_no_effect_up = v != "0";
            else if (k == "skipfb") set_skip_fb(v.c_str());
            else if (k == "fast") g_fast_race = v != "0";
        }
        if (e == std::string::npos) break;
        i = e + 1;
    }
}

void frame_shown() {
    g_deleted_at = (g_deleted_at + 1) % kDeletedFrames;
    g_deleted[g_deleted_at] = 0;
    ++g_frames;
    trace("frame %llu shown", static_cast<unsigned long long>(g_frames));
    // PS2_TRACE_FRAME=N (frames from the race start with PS2_BENCH_RACE): the GS events of the next two frames go to the log.
    static const char *const trace_frame = std::getenv("PS2_TRACE_FRAME");
    if (trace_frame && !g_trace_left && (!std::getenv("PS2_BENCH_RACE") || g_race_from) &&
        g_frames == (std::getenv("PS2_BENCH_RACE") ? g_race_from : 0) + std::strtoull(trace_frame, nullptr, 10)) {
        g_traced = false;
        start_trace("frame", g_frames);
        g_trace_left = 20000;
    }
    if (!g_bench_read) {
        g_bench_read = true;
#ifdef __vita__
        gpu_time::start();
#endif
        g_bench_race = std::getenv("PS2_BENCH_RACE") != nullptr;
        if (std::getenv("PS2_GL_FLAT")) g_flat = true;
        if (std::getenv("PS2_SKIP_ALL")) g_skip_all = true;
        if (std::getenv("PS2_NO_REMAP4")) g_no_remap4 = true;
        if (const char *e = std::getenv("PS2_SKIP_FBP")) set_skip(e);
        if (std::getenv("PS2_NEAREST_PAL")) g_nearest_pal = true;
        if (std::getenv("PS2_PAL_CPU")) g_pal_cpu = true;
        if (std::getenv("PS2_NO_EFFECT_UPLOAD")) g_no_effect_up = true;
        if (const char *e = std::getenv("PS2_SKIP_FB")) set_skip_fb(e);
        if (const char *e = std::getenv("PS2_FAST_RACE")) g_fast_race = std::strcmp(e, "0") != 0;
        if (const char *e = std::getenv("PS2_LOW_FX")) g_lowfx = std::strcmp(e, "0") != 0;
        if (const char *e = std::getenv("PS2_LOW_FX_POST")) g_lowfx_post = std::strcmp(e, "0") != 0;
        if (const char *e = std::getenv("PS2_LOW_FX_MAP_EVERY")) g_lowfx_every = static_cast<std::uint32_t>(std::strtoul(e, nullptr, 10));
        if (const char *e = std::getenv("PS2_LOW_FX_FRAME_BP")) g_lowfx_bp = static_cast<std::uint32_t>(std::strtoul(e, nullptr, 10)), g_lowfx_bp_set = true;
        if (const char *e = std::getenv("PS2_RACE_DETECT")) g_race_detect = std::strcmp(e, "0") != 0;
        if (g_lowfx)
            std::fprintf(stderr, "[lowfx] on: map (bw 2 at the race frame base) redrawn every %u frames (0 = never), full-screen blended render-target post passes into the race frame (bw 10) %s, in races only; frame bp %s (default %u); race window also opened by the draw-layout detector (PS2_RACE_DETECT %s); PS2_LOW_FX=0 = off\n",
                         g_lowfx_every, g_lowfx_post ? "dropped" : "kept", g_lowfx_bp_set ? "fixed by PS2_LOW_FX_FRAME_BP" : "learned from the draws", g_lowfx_bp, g_race_detect ? "on" : "off");
        else
            std::fprintf(stderr, "[lowfx] off (PS2_LOW_FX=0)\n");
        if (const char *e = std::getenv("PS2_BENCH")) {
            const std::string all = e;
            for (std::size_t i = 0; i < all.size();) {
                const std::size_t semi = all.find(';', i);
                const std::string step = all.substr(i, semi == std::string::npos ? std::string::npos : semi - i);
                const std::size_t colon = step.find(':');
                if (colon != std::string::npos) g_bench.push_back({std::strtoull(step.c_str(), nullptr, 10), step.substr(colon + 1)});
                if (semi == std::string::npos) break;
                i = semi + 1;
            }
        }
    }
    // PS2_BENCH_RACE=1: the step frames count from the first race colour filter draw (the race on screen), not from boot.
    const std::uint64_t base = g_bench_race ? g_race_from : 0;
    while ((!g_bench_race || g_race_from) && g_bench_next < g_bench.size() && g_frames >= base + g_bench[g_bench_next].frame) {
        bench_apply(g_bench[g_bench_next].what);
        std::fprintf(stderr, "[bench] frame %llu (clock %llu ms): %s (now flat %d, all %d, skip %llu bases)\n", static_cast<unsigned long long>(g_frames),
                     static_cast<unsigned long long>(platform::clock_us() / 1000), g_bench[g_bench_next].what.c_str(), g_flat ? 1 : 0, g_skip_all ? 1 : 0, static_cast<unsigned long long>(g_skip.size()));
        ++g_bench_next;
    }
}

void reset() {
    g_gpu_clut.on = false;  // GS memory was cleared or replaced (a save state loads g_state.clut itself)
    g_clut_snap_live = false;
    g_batch.open = false;
    g_batch.v.clear();
    g_written.clear();
    g_depth.clear();
    std::fill(std::begin(g_cpu_page), std::end(g_cpu_page), std::uint8_t{0});
    g_cpu_pages = 0;
    if (!g_ready) return;
    for (auto &t : g_targets) glDeleteTextures(1, &t->tex);
    g_targets.clear();
    g_read_copy.of = nullptr;
    zdepth_reset();
    for (auto &l : g_slots) l.owner = nullptr;  // kept: deleting them would cost render targets
    for (auto &e : g_textures) glDeleteTextures(1, &e.second.tex);
    g_textures.clear();
    g_texture_texels = 0;
    glDeleteTextures(1, &g_palettes);
    g_palettes = 0;
    glDeleteTextures(1, &g_remap);
    g_remap = 0;
    g_palette_rows.clear();
    g_palette_next = 0;
    g_generation = ~0u;
}

namespace {
// Pixels each shader program covers (the sum of its triangles' areas), for the stats line: which
// programs the GPU shades most. Only counting; the picture is not touched.
struct ProgramPixels {
    std::uint64_t passes = 0;
    double px = 0;
};
std::unordered_map<std::uint32_t, ProgramPixels> g_program_px;
std::mutex g_program_px_mutex;  // drawn on the render thread, reported from stats()
void note_program_pixels(std::uint32_t bits, const Batch &b, GLenum mode) {
    double area = 0;
    const auto tri = [&](const GLVertex &p, const GLVertex &q, const GLVertex &r) {
        area += std::fabs((q.x - p.x) * (r.y - p.y) - (r.x - p.x) * (q.y - p.y)) * 0.5;
    };
    const std::size_t n = b.v.size();
    if (mode == GL_TRIANGLES)
        for (std::size_t i = 0; i + 2 < n; i += 3) tri(b.v[i], b.v[i + 1], b.v[i + 2]);
    else if (mode == GL_TRIANGLE_STRIP)
        for (std::size_t i = 0; i + 2 < n; ++i) tri(b.v[i], b.v[i + 1], b.v[i + 2]);
    const std::lock_guard<std::mutex> lock(g_program_px_mutex);
    ProgramPixels &e = g_program_px[bits];
    ++e.passes;
    e.px += area;
}
void report_program_pixels() {
    const std::lock_guard<std::mutex> lock(g_program_px_mutex);
    if (g_program_px.empty()) return;
    std::vector<std::pair<std::uint32_t, ProgramPixels>> all(g_program_px.begin(), g_program_px.end());
    std::sort(all.begin(), all.end(), [](const auto &x, const auto &y) { return x.second.px > y.second.px; });
    double total = 0;
    for (const auto &e : all) total += e.second.px;
    std::string line;
    char one[200];
    for (std::size_t i = 0; i < all.size() && i < 8; ++i) {
        const std::uint32_t k = all[i].first;
        std::snprintf(one, sizeof one, "; bits %08X (palette %u remap %u fetch %u maskbits %u date %u): %.1f Mpx in %llu passes", k, k & kPalette ? 1u : 0u,
                      k & kRemap ? 1u : 0u, k & kFetch ? 1u : 0u, k & kMaskBits ? 1u : 0u, (k >> kDateShift) & 3u, all[i].second.px / 1e6,
                      static_cast<unsigned long long>(all[i].second.passes));
        line += one;
    }
    std::fprintf(stderr, "[hw] pixels shaded by program since last: %.1f Mpx in all%s\n", total / 1e6, line.c_str());
    g_program_px.clear();
}
}  // namespace

// The render scale line (nothing when PS2_RENDER_SCALE is off): scaled targets made / given back, resample edges, draws and the pixels
// they shade against what the PS2 draws. Scenes and GPU ms of the scaled targets are on the GPU time lines.
void report_render_scale() {
    if (g_rs.k >= 8) return;
    const RenderScaleStats &a = g_rs_stats, &b = g_rs_shown;
    const auto d = [](std::uint64_t x, std::uint64_t y) { return static_cast<unsigned long long>(x - y); };
    std::fprintf(stderr,
                 "[hw] render scale %d/8 since last: targets made %llu (kept at 1.0 %llu), given back %llu; resample edges: RAM down into scaled %llu (%.2f Mpx, %llu as GPU draws), "
                 "scaled up to RAM %llu (%.2f Mpx), page moves sent through RAM %llu; draws into scaled targets %llu (%.1f Mpx on the PS2, %.1f Mpx shaded = %.0f%%); "
                 "scaled targets sampled by draws %llu, copied %llu, shown %llu\n",
                 g_rs.k, d(a.made, b.made), d(a.refused_made, b.refused_made), d(a.demoted, b.demoted), d(a.down_n, b.down_n), static_cast<double>(a.down_px - b.down_px) / 1e6,
                 d(a.down_gpu, b.down_gpu), d(a.up_n, b.up_n), static_cast<double>(a.up_px - b.up_px) / 1e6, d(a.moves_refused, b.moves_refused), d(a.batches, b.batches),
                 static_cast<double>(a.logical_px - b.logical_px) / 1e6, static_cast<double>(a.shaded_px - b.shaded_px) / 1e6,
                 a.logical_px > b.logical_px ? 100.0 * static_cast<double>(a.shaded_px - b.shaded_px) / static_cast<double>(a.logical_px - b.logical_px) : 0.0,
                 d(a.sampled_direct, b.sampled_direct), d(a.sampled_copy, b.sampled_copy), d(a.shown, b.shown));
    g_rs_shown = g_rs_stats;
}

void stats() {
    if (!g_wanted) return;
    if (g_lowfx)
        std::fprintf(stderr, "[lowfx] map draws dropped %llu kept %llu, post passes dropped %llu (prims %llu), race frame bp %u (%llu detections), other effect targets: fast race (separate switch)\n",
                     static_cast<unsigned long long>(g_lfc.map_drop - g_lfc_shown.map_drop), static_cast<unsigned long long>(g_lfc.map_keep - g_lfc_shown.map_keep),
                     static_cast<unsigned long long>(g_lfc.post_passes - g_lfc_shown.post_passes), static_cast<unsigned long long>(g_lfc.post_prims - g_lfc_shown.post_prims),
                     g_race_fbp, static_cast<unsigned long long>(g_rd.detections));
    g_lfc_shown = g_lfc;
    gpu_time::report();
    if (glt::on()) {
        static glt::Stats shown;
        const glt::Stats &n = glt::g_stats;
        const auto d = [](std::uint64_t x, std::uint64_t y) { return static_cast<unsigned long long>(x - y); };
        std::fprintf(stderr,
                     "[hw] GL thread since last: %llu commands in %llu chunks (%.1f MB, of which blobs %.1f MB, %llu too big for the ring), fences %llu (producer waited %.0f ms), "
                     "ring space waits %.0f ms, frame waits %llu (%.0f ms), vertex copies shared %llu / made %llu; GL thread ran %llu commands, busy %.0f ms\n",
                     d(n.cmds, shown.cmds), d(n.chunks, shown.chunks), (n.chunk_bytes - shown.chunk_bytes) / 1e6, (n.blob_bytes - shown.blob_bytes) / 1e6, d(n.blob_big, shown.blob_big),
                     d(n.syncs, shown.syncs), (n.sync_us - shown.sync_us) / 1e3, (n.ring_waits_us - shown.ring_waits_us) / 1e3, d(n.frame_waits, shown.frame_waits),
                     (n.frame_wait_us - shown.frame_wait_us) / 1e3, d(n.vcache_hits, shown.vcache_hits), d(n.vcache_miss, shown.vcache_miss), d(n.exec_cmds, shown.exec_cmds),
                     (n.busy_us - shown.busy_us) / 1e3);
        std::string fences;
        for (int k = 0; k < 8; ++k)
            if (n.fence_by[k] != shown.fence_by[k]) {
                char f[96];
                std::snprintf(f, sizeof f, "%s%s %llu (%.0f ms)", fences.empty() ? "" : ", ", glt::kFenceName[k], d(n.fence_by[k], shown.fence_by[k]), (n.fence_us_by[k] - shown.fence_us_by[k]) / 1e3);
                fences += f;
            }
        std::fprintf(stderr, "[hw] GL thread fences by kind since last: %s; blob copies on the producer: vertices %.1f MB (lent in place %.1f MB in %llu batches), texture pixels %.1f MB (decoded in place %.1f MB)\n",
                     fences.c_str(), (n.copy_vtx_bytes - shown.copy_vtx_bytes) / 1e6, (n.lent_vtx_bytes - shown.lent_vtx_bytes) / 1e6, d(n.lent_batches, shown.lent_batches),
                     (n.copy_tex_bytes - shown.copy_tex_bytes) / 1e6, (n.inplace_tex_bytes - shown.inplace_tex_bytes) / 1e6);
        shown = n;
    }
    gpu_time::report();
    report_render_scale();
    report_program_pixels();
    // Since the last stats line: draw includes texture decodes, copies and the uploads and
    // downloads a draw needs; download includes its GPU wait.
    const Times &a = g_us, &b = g_us_shown;
    std::fprintf(stderr,
                 "[hw] render thread ms since last: draw %.0f (texture decode %.0f of which glTexImage2D %.0f, target copies %.0f, GL draw calls %.0f, framebuffers %.0f), upload %.0f, "
                 "download %.0f, GPU wait %.0f, present %.0f\n",
                 (a.draw - b.draw) / 1e3, (a.decode - b.decode) / 1e3, (a.teximage - b.teximage) / 1e3, (a.copy - b.copy) / 1e3, (a.gl - b.gl) / 1e3, (a.fbo - b.fbo) / 1e3,
                 (a.upload - b.upload) / 1e3, (a.download - b.download) / 1e3, (a.wait - b.wait) / 1e3, (a.present - b.present) / 1e3);
    g_us_shown = g_us;
    if (g_subimage_saved) std::fprintf(stderr, "[hw] texture reallocs avoided by PS2_TEX_SUBIMAGE: %llu\n", static_cast<unsigned long long>(g_subimage_saved));
#ifdef __vita__
    if (g_gpu_bounce && vglReadTexRectStats) {
        static std::uint64_t pc = 0, pb = 0, px = 0, pcp = 0;
        std::uint64_t c = 0, b = 0, x = 0, cp = 0;
        vglReadTexRectStats(&c, &b, &x, &cp);
        const std::uint64_t dc = c - pc, db = b - pb, dx = x - px, dcp = cp - pcp;
        pc = c, pb = b, px = x, pcp = cp;
        const double us = static_cast<double>(dx + dcp);
        std::fprintf(stderr, "[hw] gpu bounce: %llu reads, %.2f MB, xfer %.1f ms, copy %.1f ms, %.1f MB/s\n", static_cast<unsigned long long>(dc), db / 1048576.0, dx / 1e3,
                     dcp / 1e3, us > 0 ? db / 1048576.0 / (us / 1e6) : 0.0);
    }
#endif
    std::string why;
    for (int i = 0; i < kWhyCount; ++i) {
        const WhyCount &n = g_why[i], &o = g_why_shown[i];
        if (n.n == o.n) continue;
        char part[96];
        std::snprintf(part, sizeof part, "%s%s %llu (%.1f Mpx, %.0f ms)", why.empty() ? "" : ", ", kWhyName[i], static_cast<unsigned long long>(n.n - o.n),
                      (n.px - o.px) / 1e6, (n.us - o.us) / 1e3);
        why += part;
        g_why_shown[i] = n;
    }
    if (!why.empty()) std::fprintf(stderr, "[hw] downloads since last: %s\n", why.c_str());
    std::string up;
    for (int i = 0; i < kUpCount; ++i) {
        const WhyCount &n = g_up_why[i], &o = g_up_shown[i];
        if (n.n == o.n) continue;
        char part[96];
        std::snprintf(part, sizeof part, "%s%s %llu (%.1f Mpx, %.0f ms)", up.empty() ? "" : ", ", kUpName[i], static_cast<unsigned long long>(n.n - o.n),
                      (n.px - o.px) / 1e6, (n.us - o.us) / 1e3);
        up += part;
        g_up_shown[i] = n;
    }
    if (!up.empty()) std::fprintf(stderr, "[hw] uploads since last: %s; of all uploads drawn from a staging texture (no GPU wait): %llu\n", up.c_str(),
                                  static_cast<unsigned long long>(g_count.gpu_uploads));
    if (!g_up_by.empty()) {
        std::vector<std::pair<std::string, WhyCount>> v(g_up_by.begin(), g_up_by.end());
        std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second.n > b.second.n; });
        std::string line;
        for (std::size_t i = 0; i < v.size() && i < 6; ++i) {
            char part[128];
            std::snprintf(part, sizeof part, "%s%llu x %s (%.2f Mpx)", line.empty() ? "" : "; ", static_cast<unsigned long long>(v[i].second.n), v[i].first.c_str(),
                          v[i].second.px / 1e6);
            line += part;
        }
        std::fprintf(stderr, "[hw] uploads by target since last: %s\n", line.c_str());
        g_up_by.clear();
    }
    if (g_cpu.draws != g_cpu_shown.draws || g_cpu.refused != g_cpu_shown.refused)
        std::fprintf(stderr, "[hw] draws on the CPU since last: %llu (%.2f Mpx), %llu left to GL; %u pages marked\n",
                     static_cast<unsigned long long>(g_cpu.draws - g_cpu_shown.draws), (g_cpu.px - g_cpu_shown.px) / 1e6,
                     static_cast<unsigned long long>(g_cpu.refused - g_cpu_shown.refused), g_cpu_pages);
    g_cpu_shown = g_cpu;
    if (!g_decoded.empty()) {
        std::vector<std::pair<std::uint64_t, DecodeCount>> v(g_decoded.begin(), g_decoded.end());
        std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second.us > b.second.us; });
        std::string line;
        for (std::size_t i = 0; i < v.size() && i < 8; ++i) {
            const std::uint64_t k = v[i].first;
            char part[128];
            std::snprintf(part, sizeof part, "%s%llu x tbp %u psm %02X %ux%u%s%s (%.0f ms)", line.empty() ? "" : "; ", static_cast<unsigned long long>(v[i].second.n),
                          static_cast<unsigned>(k & 0x3FFFu), static_cast<unsigned>(k >> 14 & 0x3Fu), static_cast<unsigned>(k >> 20 & 0xFFFu),
                          static_cast<unsigned>(k >> 32 & 0xFFFu), k >> 44 & 1u ? " new" : " changed", k >> 45 & 1u ? " indices" : "", v[i].second.us / 1e3);
            line += part;
        }
        std::fprintf(stderr, "[hw] texture decodes since last, slowest first (%llu different): %s\n", static_cast<unsigned long long>(v.size()), line.c_str());
        g_decoded.clear();
    }
    {
        static const char *const kWhyNot[13] = {"other format", "16-bit", "other width", "below", "mid-row", "past the end", "?",
                                                "PSMT8 filtered region repeat", "Z/colour swap, filtered", "PSMT8 below", "PSMT8 mid-page", "PSMT8 past the target",
                                                "PSMT8 second target"};
        std::string tex;
        for (int i = 0; i < 13; ++i)
            for (int f = 0; f < 64; ++f)
                if (g_texture_why[i][f]) {
                    char part[64];
                    std::snprintf(part, sizeof part, "%s%s psm %02X %llu", tex.empty() ? "" : ", ", kWhyNot[i], f, static_cast<unsigned long long>(g_texture_why[i][f]));
                    tex += part;
                    g_texture_why[i][f] = 0;
                }
        if (!tex.empty()) std::fprintf(stderr, "[hw] texture downloads since last, why not sampled in place: %s\n", tex.c_str());
        static std::uint64_t zswap_shown = 0, alpha_shown = 0;
        if (g_count.zswap != zswap_shown || g_count.alpha_index != alpha_shown)
            std::fprintf(stderr, "[hw] textures sampled in place since last (no download, no decode): Z-format from colour or the reverse %llu, PSMT8H indices from alpha %llu\n",
                         static_cast<unsigned long long>(g_count.zswap - zswap_shown), static_cast<unsigned long long>(g_count.alpha_index - alpha_shown));
        zswap_shown = g_count.zswap, alpha_shown = g_count.alpha_index;
    }
    {
        static const bool dbg = [] { const char *e = std::getenv("PS2_SPEED_DEBUG"); return e && *e && *e != '0'; }();
        const std::uint64_t skipped = g_draw_stats_skipped.exchange(0);
        if (dbg && skipped) std::fprintf(stderr, "[speed3] PS2_DRAW_STATS_EVERY: %llu draws skipped the per-draw statistics maps\n", static_cast<unsigned long long>(skipped));
    }
    if (!g_fetch_why.empty()) {
        std::vector<std::pair<std::uint32_t, std::uint64_t>> v(g_fetch_why.begin(), g_fetch_why.end());
        std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        std::string line;
        for (std::size_t i = 0; i < v.size() && i < 8; ++i) {
            const std::uint32_t k = v[i].first;
            char part[96];
            std::snprintf(part, sizeof part, "%s%llu x%s%s%s%s abcd %u%u%u%u", line.empty() ? "" : "; ", static_cast<unsigned long long>(v[i].second),
                          k & 0x1000u ? " partial-mask" : "", k & 0x2000u ? " blend" : "", k & 0x4000u ? " pabe" : "", k & 0x8000u ? " date" : "",
                          (k >> 6) & 3u, (k >> 4) & 3u, (k >> 2) & 3u, k & 3u);
            line += part;
        }
        std::fprintf(stderr, "[hw] batches reading their own frame since last: %s\n", line.c_str());
        g_fetch_why.clear();
    }
    if (!g_partial_masks.empty()) {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> v(g_partial_masks.begin(), g_partial_masks.end());
        std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        std::string line;
        for (std::size_t i = 0; i < v.size() && i < 6; ++i) {
            char part[96];
            std::snprintf(part, sizeof part, "%s%llu x psm %02X fbmsk %08X", line.empty() ? "" : "; ", static_cast<unsigned long long>(v[i].second),
                          static_cast<unsigned>(v[i].first >> 32), static_cast<unsigned>(v[i].first));
            line += part;
        }
        std::fprintf(stderr, "[hw] partial write masks since last: %s\n", line.c_str());
        g_partial_masks.clear();
    }
    if (!g_partial_draws.empty()) {
        std::vector<std::pair<std::string, std::uint64_t>> v(g_partial_draws.begin(), g_partial_draws.end());
        std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        std::string line;
        for (std::size_t i = 0; i < v.size() && i < 6; ++i) line += (line.empty() ? "" : "; ") + std::to_string(v[i].second) + " x " + v[i].first;
        std::fprintf(stderr, "[hw] partial-mask batches since last: %s\n", line.c_str());
        g_partial_draws.clear();
    }
    for (auto *m : {&g_write_from, &g_move_from, &g_texdown_from, &g_texcombo}) {
        if (m->empty()) continue;
        std::vector<std::pair<std::string, std::uint64_t>> v(m->begin(), m->end());
        std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        std::string line;
        for (std::size_t i = 0; i < v.size() && i < 8; ++i) line += (line.empty() ? "" : "; ") + std::to_string(v[i].second) + " x " + v[i].first;
        std::fprintf(stderr, "[hw] %s since last: %s\n", m == &g_write_from ? "CPU writes that read a target back" : m == &g_move_from ? "pages handed between targets" : m == &g_texcombo ? "texture-from-target reinterpretations by format pair" : "texture downloads by texture", line.c_str());
        m->clear();
    }
    if (!g_clut_from.empty()) {
        std::vector<std::pair<std::string, std::uint64_t>> v(g_clut_from.begin(), g_clut_from.end());
        std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        std::string line;
        for (std::size_t i = 0; i < v.size() && i < 6; ++i) line += (line.empty() ? "" : "; ") + std::to_string(v[i].second) + " x " + v[i].first;
        std::fprintf(stderr, "[hw] CLUT downloads since last: %s\n", line.c_str());
        g_clut_from.clear();
    }
    {
        static std::uint64_t kept_shown = 0, draws_shown = 0, batches_shown = 0, lost_shown = 0;
        std::string ram, refused;
        for (int i = kClutPartial; i < kClutCount; ++i)
            if (g_clut_ram[i] != g_clut_ram_shown[i])
                ram += (ram.empty() ? "" : ", ") + std::string(kClutName[i]) + " " + std::to_string(g_clut_ram[i] - g_clut_ram_shown[i]);
        for (int i = 0; i < kRefusedCount; ++i)
            if (g_clut_refused[i] != g_clut_refused_shown[i])
                refused += (refused.empty() ? "" : ", ") + std::string(kRefusedName[i]) + " " + std::to_string(g_clut_refused[i] - g_clut_refused_shown[i]);
        if (g_count.gpu_cluts != kept_shown || !refused.empty() || gpu_cluts_off())
            std::fprintf(stderr,
                         "[hw] CLUTs kept on the GPU since last%s: %llu (palette draws reading one: %llu, sent to GL as %llu batches%s; replaced before the CPU needed them: %llu); "
                         "brought to RAM for: %s; not kept (downloaded): %s\n",
                         gpu_cluts_off() ? " (off: PS2_NO_GPU_CLUT)" : "", static_cast<unsigned long long>(g_count.gpu_cluts - kept_shown),
                         static_cast<unsigned long long>(g_count.gpu_clut_draws - draws_shown),
                         static_cast<unsigned long long>(g_count.gpu_clut_batches - batches_shown),
                         g_count.gpu_clut_lost != lost_shown ? (", " + std::to_string(g_count.gpu_clut_lost - lost_shown) + " with their CLUT target gone").c_str() : "",
                         static_cast<unsigned long long>(g_clut_ram[kClutReplaced] - g_clut_ram_shown[kClutReplaced]), ram.empty() ? "nothing" : ram.c_str(),
                         refused.empty() ? "none" : refused.c_str());
        kept_shown = g_count.gpu_cluts;
        draws_shown = g_count.gpu_clut_draws;
        batches_shown = g_count.gpu_clut_batches;
        lost_shown = g_count.gpu_clut_lost;
        std::copy(std::begin(g_clut_ram), std::end(g_clut_ram), g_clut_ram_shown);
        std::copy(std::begin(g_clut_refused), std::end(g_clut_refused), g_clut_refused_shown);
    }
    if (gsdbg::on()) {
        static gsdbg::Cnt shown{};
        const gsdbg::Cnt &n = gsdbg::c;
        const auto d = [](std::uint64_t a, std::uint64_t b) { return static_cast<unsigned long long>(a - b); };
        std::fprintf(stderr, "[gsdbg] GL_CACHE: %llu skipped, %llu passed to GL (totals), %llu forced forgets, %llu sampled compares with the real GL state, %llu DIFFERED\n",
                     static_cast<unsigned long long>(glcache::g.skipped), static_cast<unsigned long long>(glcache::g.passed), d(n.gl_forced, shown.gl_forced), d(n.gl_checks, shown.gl_checks),
                     d(n.gl_bad, shown.gl_bad));
        std::fprintf(stderr, "[gsdbg] CLUT_CACHE: %llu loads spared (batch kept open, totals), %llu declined (flushed as before), %llu batches drawn from a palette copy, %llu copies checked against the batch's hash, %llu DIFFERED\n",
                     static_cast<unsigned long long>(g_clut_cache_spared), d(n.cc_declined, shown.cc_declined), d(n.cc_snap_flushes, shown.cc_snap_flushes), d(n.cc_checks, shown.cc_checks), d(n.cc_bad, shown.cc_bad));
        std::fprintf(stderr, "[gsdbg] STATE_CACHE CLUT hash memo: %llu hits, %llu misses, %llu DIFFERED; Setup cache: %llu hits, %llu misses, %llu DIFFERED\n", d(n.sc_hits, shown.sc_hits),
                     d(n.sc_misses, shown.sc_misses), d(n.sc_bad, shown.sc_bad), d(n.su_hits, shown.su_hits), d(n.su_misses, shown.su_misses), d(n.su_bad, shown.su_bad));
        std::fprintf(stderr, "[gsdbg] CLUT_SAME: %llu CPU CLUT loads so far, %llu with unchanged colours (stamp kept), CLUT stamp now %u\n", static_cast<unsigned long long>(g_clut_same_loads),
                     static_cast<unsigned long long>(g_clut_same_same), g_clut_stamp);
        std::fprintf(stderr, "[gsdbg] texture 'unchanged' verdicts re-decoded: %llu checked, %llu STALE\n", d(n.tx_checks, shown.tx_checks), d(n.tx_bad, shown.tx_bad));
        std::fprintf(stderr, "[gsdbg] GPU_EPOCH_WAIT: %llu download waits avoided, %llu sampled checks (glFinish + re-hash), %llu STALE\n", d(n.ew_skipped, shown.ew_skipped), d(n.ew_checks, shown.ew_checks), d(n.ew_bad, shown.ew_bad));
        if (gpufence::on())
            std::fprintf(stderr, "[gsdbg] GPU_FENCE: %llu download waits ended at one scene (%.1f ms waiting), %llu already done, %llu fell back to glFinish\n", d(n.fn_scene, shown.fn_scene),
                         static_cast<double>(d(n.fn_us, shown.fn_us)) / 1e3, d(n.fn_done, shown.fn_done), d(n.fn_fallback, shown.fn_fallback));
        shown = n;
    }
    if (glcache::p4_viewport() || glcache::p4_uniforms() || glcache::p4_memo() || glcache::p4_lean()) {
        const glcache::P4Cnt &c = glcache::p4c;
        const auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
        std::fprintf(stderr,
                     "[gsdbg] P4 (totals): prims in %llu, batches out %llu, GL passes %llu; viewport/scissor %llu in, %llu skipped; uniforms %llu in, %llu skipped; program memo %llu/%llu hits; drew text formats avoided %llu\n",
                     u(g_count.prims), u(g_count.batches), u(g_count.passes), u(c.vp_in), u(c.vp_skipped), u(c.uni_in), u(c.uni_skipped), u(c.memo_hits), u(c.memo_lookups), u(c.lean_skipped));
    }
    if (clut_cache_on()) {
        std::fprintf(stderr, "[hw] PS2_CLUT_CACHE since last: %llu CLUT loads left the open batch open (palette copied), instead of a flush each\n",
                     static_cast<unsigned long long>(g_clut_cache_spared - g_clut_cache_spared_shown));
        g_clut_cache_spared_shown = g_clut_cache_spared;
    }
    {
        static Counters shown{};
        const Counters &n = g_count;
        if (n.filter_dropped != shown.filter_dropped || filter_off())
            std::fprintf(stderr,
                         "[hw] race colour filter since last%s: %llu blocks of 64 x 32 drawn as one colour lookup each, in %llu GL draws "
                         "(%llu GS sprites left out; %llu blocks broke off and stayed unfiltered; %llu strip CLUT loads skipped)%s\n",
                         filter_off() ? " (off: PS2_NO_FILTER_HLE)" : "", static_cast<unsigned long long>(n.filter_blocks - shown.filter_blocks),
                         static_cast<unsigned long long>(n.filter_batches - shown.filter_batches), static_cast<unsigned long long>(n.filter_dropped - shown.filter_dropped),
                         static_cast<unsigned long long>(n.filter_abandoned - shown.filter_abandoned),
                         static_cast<unsigned long long>(n.filter_cluts - shown.filter_cluts), strip_indices().empty() ? "; the strips' index texture could not be worked out, so nothing is replaced" : "");
        shown = n;
    }
    if (!g_overlaps.empty()) {
        std::sort(g_overlaps.begin(), g_overlaps.end(), [](const Overlap &a, const Overlap &b) { return a.n > b.n; });
        std::string line;
        for (std::size_t i = 0; i < g_overlaps.size() && i < 6; ++i) {
            const Overlap &v = g_overlaps[i];
            char part[160];
            std::snprintf(part, sizeof part, "%s%llu x bp %u bw %u psm %02X h %u over bp %u bw %u psm %02X h %u", line.empty() ? "" : "; ",
                          static_cast<unsigned long long>(v.n), v.bp, v.bw, v.psm, v.h, v.obp, v.obw, v.opsm, v.oh);
            line += part;
        }
        std::fprintf(stderr, "[hw] targets taking pages of others since last: %s\n", line.c_str());
        g_overlaps.clear();
    }
    {
        static std::uint64_t skipped_shown = 0, moved_shown = 0, batches_shown = 0;
        if (g_count.write_skipped != skipped_shown || g_count.moved_pages != moved_shown || no_write_skip() || no_page_moves())
            std::fprintf(stderr,
                         "[hw] since last: pages a CPU write replaced whole, so not read back first%s: %llu; pages handed to another target on the GPU "
                         "instead of through RAM%s: %llu (in %llu copies)\n",
                         no_write_skip() ? " (off: PS2_NO_WRITE_SKIP)" : "", static_cast<unsigned long long>(g_count.write_skipped - skipped_shown),
                         no_page_moves() ? " (off: PS2_NO_PAGE_MOVES)" : "", static_cast<unsigned long long>(g_count.moved_pages - moved_shown),
                         static_cast<unsigned long long>(g_count.moved_batches - batches_shown));
        skipped_shown = g_count.write_skipped;
        moved_shown = g_count.moved_pages;
        batches_shown = g_count.moved_batches;
    }
    {
        const GpuNotes &n = g_gpu_notes, &o = g_gpu_notes_shown;
        if (n.fresh_in != o.fresh_in || n.waits[0] != o.waits[0] || n.waits[1] != o.waits[1] || n.skipped[0] != o.skipped[0] || n.skipped[1] != o.skipped[1])
            std::fprintf(stderr,
                         "[hw] gpu notes since last: fresh blocks %llu sent as %llu uploads (PS2_GPU_FRESH_MERGE %s); GPU waits (waited, ms; skipped as the GPU "
                         "held no work on that texture) before upload writes %llu, %.0f ms, skipped %llu; before download reads %llu, %.0f ms, skipped %llu "
                         "(PS2_GPU_EPOCH_WAIT %s)\n",
                         static_cast<unsigned long long>(n.fresh_in - o.fresh_in), static_cast<unsigned long long>(n.fresh_out - o.fresh_out),
                         std::getenv("PS2_GPU_FRESH_MERGE") && *std::getenv("PS2_GPU_FRESH_MERGE") && *std::getenv("PS2_GPU_FRESH_MERGE") != '0' ? "on" : "off",
                         static_cast<unsigned long long>(n.waits[0] - o.waits[0]), static_cast<double>(n.wait_us[0] - o.wait_us[0]) / 1e3,
                         static_cast<unsigned long long>(n.skipped[0] - o.skipped[0]), static_cast<unsigned long long>(n.waits[1] - o.waits[1]),
                         static_cast<double>(n.wait_us[1] - o.wait_us[1]) / 1e3, static_cast<unsigned long long>(n.skipped[1] - o.skipped[1]),
                         gpu_epoch_wait() ? "on" : "off");
        g_gpu_notes_shown = n;
    }
    {
        static std::uint64_t switches = 0, px = 0, on = 0, lent = 0;
        if (g_count.fb_switches != switches)
            std::fprintf(stderr, "[hw] since last: draws into another framebuffer than the last: %llu (%.1f Mpx of target each time summed); lends %llu, "
                                 "of which given depth: %llu%s\n",
                         static_cast<unsigned long long>(g_count.fb_switches - switches), static_cast<double>(g_count.fb_switch_px - px) / 1e6,
                         static_cast<unsigned long long>(g_lent - lent), static_cast<unsigned long long>(g_count.depth_on - on),
                         depth_always() ? " (PS2_DEPTH_ALWAYS: all)" : "");
        switches = g_count.fb_switches, px = g_count.fb_switch_px, on = g_count.depth_on, lent = g_lent;
    }
    {
        static std::uint64_t writes = 0, blocks = 0, sent = 0, reads = 0;
        if (g_count.fresh_writes != writes || g_count.fresh_reads != reads)
            std::fprintf(stderr, "[hw] since last: CPU writes kept as fresh blocks instead of reading the target back: %llu (%llu blocks; %llu later sent to GL); "
                                 "reads RAM answered from fresh blocks: %llu%s\n",
                         static_cast<unsigned long long>(g_count.fresh_writes - writes), static_cast<unsigned long long>(g_count.fresh_blocks - blocks),
                         static_cast<unsigned long long>(g_count.fresh_sent - sent), static_cast<unsigned long long>(g_count.fresh_reads - reads),
                         no_fresh() ? " (off: PS2_NO_FRESH)" : "");
        static std::uint64_t rg = 0, rgi = 0;
        if (g_count.regrows != rg || g_count.regrows_in_place != rgi)
            std::fprintf(stderr, "[hw] since last: targets made again for more rows (depth lost): %llu, grown inside their texture (depth kept): %llu%s\n",
                         static_cast<unsigned long long>(g_count.regrows - rg), static_cast<unsigned long long>(g_count.regrows_in_place - rgi), keep_depth_on() ? " (PS2_KEEP_DEPTH)" : "");
        rg = g_count.regrows, rgi = g_count.regrows_in_place;
        if (g_zstats.made != g_zstats_shown.made || g_zstats.remade != g_zstats_shown.remade || g_zstats.gpu_grows != g_zstats_shown.gpu_grows ||
            g_zstats.gpu_grow_failed != g_zstats_shown.gpu_grow_failed)
            std::fprintf(stderr, "[hw] since last: Z buffers made %llu, made again (too short) %llu, attached %llu (pool %llu%s); targets grown by a GPU copy %llu (failed %llu%s)\n",
                         static_cast<unsigned long long>(g_zstats.made - g_zstats_shown.made), static_cast<unsigned long long>(g_zstats.remade - g_zstats_shown.remade),
                         static_cast<unsigned long long>(g_zstats.attaches - g_zstats_shown.attaches), static_cast<unsigned long long>(g_zdepth.size()),
                         depth_per_zbp_on() ? ", PS2_DEPTH_PER_ZBP" : "", static_cast<unsigned long long>(g_zstats.gpu_grows - g_zstats_shown.gpu_grows),
                         static_cast<unsigned long long>(g_zstats.gpu_grow_failed - g_zstats_shown.gpu_grow_failed), gpu_grow_on() ? ", PS2_GPU_GROW" : "");
        g_zstats_shown = g_zstats;
        static std::uint64_t pw = 0, ps = 0;
        if (g_count.partial_writes != pw)
            std::fprintf(stderr, "[hw] since last: small CPU writes sent to GL as their pixels instead of reading the target back: %llu (%llu uploads)\n",
                         static_cast<unsigned long long>(g_count.partial_writes - pw), static_cast<unsigned long long>(g_count.partial_sent - ps));
        static std::uint64_t uw = 0, ur = 0;
        if (g_count.upload_target_writes != uw)
            std::fprintf(stderr, "[hw] since last: CPU writes put into the target's texture (PS2_UPLOAD_TO_TARGET) instead of reading it back: %llu (%llu rectangles)\n",
                         static_cast<unsigned long long>(g_count.upload_target_writes - uw), static_cast<unsigned long long>(g_count.upload_target_rects - ur));
        uw = g_count.upload_target_writes, ur = g_count.upload_target_rects;
        pw = g_count.partial_writes, ps = g_count.partial_sent;
        writes = g_count.fresh_writes, blocks = g_count.fresh_blocks, sent = g_count.fresh_sent, reads = g_count.fresh_reads;
    }
    {
        static std::uint64_t shown = 0;
        if (g_count.texdown_skipped != shown)
            std::fprintf(stderr, "[hw] since last: other targets under a texture sampled in place, not downloaded: %llu\n",
                         static_cast<unsigned long long>(g_count.texdown_skipped - shown));
        shown = g_count.texdown_skipped;
    }
    {
        std::uint64_t total = 0;
        for (std::uint64_t n : g_brk.n) total += n;
        if (total) {
            std::string line;
            std::vector<std::pair<std::uint64_t, int>> r;
            for (int i = 0; i < kBrkCount; ++i)
                if (g_brk.n[i]) r.push_back({g_brk.n[i], i});
            std::sort(r.begin(), r.end(), [](const auto &x, const auto &y) { return x.first > y.first; });
            for (const auto &e : r) {
                char part[96];
                std::snprintf(part, sizeof part, "%s%s %llu (%.1f%%, %.1f verts/batch)", line.empty() ? "" : "; ", kBrkName[e.second], static_cast<unsigned long long>(e.first),
                              100.0 * static_cast<double>(e.first) / static_cast<double>(total), static_cast<double>(g_brk.verts[e.second]) / static_cast<double>(e.first));
                line += part;
            }
            std::fprintf(stderr, "[hw] batch breaks by reason (%llu batches): %s\n", static_cast<unsigned long long>(total), line.c_str());
            std::vector<std::pair<std::uint64_t, std::uint32_t>> d;
            for (const auto &kv : g_brk.diff) d.push_back({kv.second, kv.first});
            std::sort(d.begin(), d.end(), [](const auto &x, const auto &y) { return x.first > y.first; });
            std::string dl;
            for (std::size_t i = 0; i < d.size() && i < 24; ++i) {
                std::string names;
                for (int b = 0; b < 14; ++b)
                    if (!(d[i].second & 0x10000u) && d[i].second & (1u << b)) names += (names.empty() ? "" : "+") + std::string(kDfName[b]);
                if (d[i].second & 0x10000u) names = "CLUT-break batch tme/indexed/palv/fge/bilinear/gpuclut/lut bits " + std::to_string(d[i].second & 0xFFFFu);
                else if (names.empty()) names = "none (kind/serial only)";
                dl += (dl.empty() ? "" : "; ") + std::to_string(d[i].first) + " x " + names;
            }
            std::fprintf(stderr, "[hw] state-change breaks by differing fields: %s\n", dl.c_str());
            std::fprintf(stderr, "[hw] state-change breaks by texture sequence: same texture %llu, A-B-A %llu, one of the last 8 %llu, new %llu; only tex addr/CLUT differ %llu\n",
                         static_cast<unsigned long long>(g_brk.seq_same), static_cast<unsigned long long>(g_brk.seq_aba), static_cast<unsigned long long>(g_brk.seq_recent8),
                         static_cast<unsigned long long>(g_brk.seq_new), static_cast<unsigned long long>(g_brk.atlas_only));
            if (atlas_on()) {
                std::vector<std::pair<std::uint64_t, std::uint32_t>> k;
                for (const auto &kv : g_brk.plain_kind) k.push_back({kv.second, kv.first});
                std::sort(k.begin(), k.end(), [](const auto &x, const auto &y) { return x.first > y.first; });
                std::string kl;
                for (std::size_t i = 0; i < k.size() && i < 12; ++i) {
                    const std::uint32_t q = k[i].second;
                    char part[160];
                    std::snprintf(part, sizeof part, "%s%llu x tme %u psm %02X %s palv %u bil %u wms %u wmt %u gpuclut %u lut %u fst %u", kl.empty() ? "" : "; ", static_cast<unsigned long long>(k[i].first),
                                  q & 1u, (q >> 1) & 0xFFu, (q >> 9) & 1u ? "big" : "small", (q >> 10) & 1u, (q >> 11) & 1u, (q >> 12) & 3u, (q >> 14) & 3u, (q >> 16) & 1u, (q >> 17) & 1u, (q >> 18) & 1u);
                    kl += part;
                }
                std::fprintf(stderr, "[hw] state-change breaks into non-atlas draws by texture kind: %s\n", kl.c_str());
            }
            if (atlas_on())
                std::fprintf(stderr, "[hw] state-change breaks by atlas use (old batch -> new draw): plain->plain %llu, plain->atlas %llu, atlas->plain %llu, atlas->atlas %llu\n",
                             static_cast<unsigned long long>(g_brk.atl_pair[0]), static_cast<unsigned long long>(g_brk.atl_pair[1]), static_cast<unsigned long long>(g_brk.atl_pair[2]),
                             static_cast<unsigned long long>(g_brk.atl_pair[3]));
            if (atlas_on())
                std::fprintf(stderr, "[hw] texture atlas: %llu draws joined; left out: %llu (texture in a target) %llu (other), %llu slots made (%llu texels), %llu unchanged by fingerprint, %llu pages handed out again, %u pages\n",
                             static_cast<unsigned long long>(g_atl.draws), static_cast<unsigned long long>(g_atl.fb_target),
                             static_cast<unsigned long long>(g_atl.fb_other), static_cast<unsigned long long>(g_atl.slots), static_cast<unsigned long long>(g_atl.texels),
                             static_cast<unsigned long long>(g_atl.same), static_cast<unsigned long long>(g_atl.resets), static_cast<unsigned>(g_atlas_pages.size()));
            std::fprintf(stderr, "[hw] extra GL passes from batches: alpha-test stages %llu, blend twice %llu, alpha-writes-later %llu\n",
                         static_cast<unsigned long long>(g_brk.mp_atst), static_cast<unsigned long long>(g_brk.mp_twice), static_cast<unsigned long long>(g_brk.mp_alpha));
            g_brk = BrkStats{};
        }
    }
    std::fprintf(stderr,
                 "[hw] %llu batches, %llu passes, %llu primitives; %llu targets made, %llu downloads (%llu px), %llu uploads (%llu px); "
                 "%llu texture decodes (%llu new, %llu of 1024 texels or less; %llu texels), %llu re-sent unchanged, %llu palette draws (%llu palettes, %llu read from a 32-bit target), %llu direct target samples, %llu copies (%llu more shared one), %llu fetch batches, %llu passes dropped; %llu cached textures (%llu texels), "
                 "%llu targets kept, %llu framebuffers (lent %llu times, resized %llu), %llu render targets counted, %llu draws skipped for want of one; %llu shaders (%.0f ms to build)\n",
                 static_cast<unsigned long long>(g_count.batches), static_cast<unsigned long long>(g_count.passes), static_cast<unsigned long long>(g_count.prims),
                 static_cast<unsigned long long>(g_count.targets), static_cast<unsigned long long>(g_count.downloads),
                 static_cast<unsigned long long>(g_count.download_px), static_cast<unsigned long long>(g_count.uploads),
                 static_cast<unsigned long long>(g_count.upload_px), static_cast<unsigned long long>(g_count.decodes),
                 static_cast<unsigned long long>(g_count.decode_new), static_cast<unsigned long long>(g_count.decode_small),
                 static_cast<unsigned long long>(g_count.decode_px),
                 static_cast<unsigned long long>(g_count.decode_same), static_cast<unsigned long long>(g_count.palette_draws),
                 static_cast<unsigned long long>(g_count.palettes), static_cast<unsigned long long>(g_count.remapped), static_cast<unsigned long long>(g_count.direct),
                 static_cast<unsigned long long>(g_count.copies), static_cast<unsigned long long>(g_count.copies_shared), static_cast<unsigned long long>(g_count.fetch),
                 static_cast<unsigned long long>(g_count.dropped), static_cast<unsigned long long>(g_textures.size()),
                 static_cast<unsigned long long>(g_texture_texels), static_cast<unsigned long long>(g_targets.size()),
                 static_cast<unsigned long long>(g_slots.size()), static_cast<unsigned long long>(g_lent), static_cast<unsigned long long>(g_resized),
                 static_cast<unsigned long long>(render_targets()), static_cast<unsigned long long>(g_starved),
                 static_cast<unsigned long long>(g_programs.size()), g_compile_ms);
    if (g_count.page_moved || g_count.page_own || g_count.page_skipped)
        std::fprintf(stderr, "[hw] FBW 0 (page by page) draws so far: %llu moved into the target holding their page, %llu on one-page targets, %llu outside their page\n",
                     static_cast<unsigned long long>(g_count.page_moved), static_cast<unsigned long long>(g_count.page_own),
                     static_cast<unsigned long long>(g_count.page_skipped));
}

}
