#include "gl_thread.hpp"

#include "../queue.hpp"
#include "ps2/platform.hpp"

#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <vector>

#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#elif defined(__linux__)
#include <time.h>
#endif

namespace glt {

bool g_on = false;
Stats g_stats;

namespace {

using ps2::gs::queue::Header;
using ps2::gs::queue::Ring;

constexpr std::uint32_t kChunk = 128u << 10;  // payload bytes reserved for an ordinary chunk
constexpr std::uint32_t kPublishAt = 32u << 10;

Ring g_ring;
std::uint8_t *g_base = nullptr;  // open chunk
std::size_t g_cap = 0, g_used = 0;
std::uint32_t g_gen = 1;  // changes with each chunk
std::size_t g_blob_max = 0;
std::atomic<std::uint32_t> g_sync_done{0}, g_frames_done{0};
std::uint32_t g_frames_posted = 0;
pthread_t g_thread{};
bool g_started = false;

std::uint64_t now_us() { return ps2::platform::clock_us(); }

void open_chunk(std::size_t need) {
    const std::uint32_t cap = static_cast<std::uint32_t>(std::max<std::size_t>(kChunk, need));
    const std::uint64_t t0 = now_us();
    g_base = g_ring.reserve(static_cast<ps2::gs::queue::Type>(0x100), 0, 0, cap);
    const std::uint64_t dt = now_us() - t0;
    if (dt > 20) g_stats.ring_waits_us += dt;
    g_cap = cap;
    g_used = 0;
    ++g_gen;
}

void publish() {
    if (!g_base) return;
    if (g_used) {
        g_ring.publish(static_cast<std::uint32_t>(g_used));
        ++g_stats.chunks;
        g_stats.chunk_bytes += g_used;
    } else {
        g_ring.publish(0);
    }
    g_base = nullptr;
    g_cap = g_used = 0;
    ++g_gen;
}

// ---- records the thread runs itself
struct SyncRec {
    std::size_t (*run)(const void *);
    void (*fn)(void *);
    void *arg;
};
std::size_t sync_run(const void *p) {
    const SyncRec *r = static_cast<const SyncRec *>(p);
    r->fn(r->arg);
    g_sync_done.fetch_add(1);
    ps2::gs::queue::notify(g_sync_done);
    return (sizeof(SyncRec) + 7) & ~std::size_t{7};
}
struct alignas(16) SkipRec {  // a blob follows (16-aligned); the walk steps over it
    std::size_t (*run)(const void *);
    std::size_t bytes;
};
std::size_t skip_run(const void *p) { return sizeof(SkipRec) + ((static_cast<const SkipRec *>(p)->bytes + 15) & ~std::size_t{15}); }
std::size_t mark_pad(const void *) { return 8; }
struct FnRec {
    std::size_t (*run)(const void *);
    void (*fn)();
};
std::size_t fn_run(const void *p) {
    static_cast<const FnRec *>(p)->fn();
    return (sizeof(FnRec) + 7) & ~std::size_t{7};
}
struct MarkRec {
    std::size_t (*run)(const void *);
};
std::size_t mark_run(const void *) {
    g_frames_done.fetch_add(1);
    ps2::gs::queue::notify(g_frames_done);
    return 8;
}
struct RectRec {
    std::size_t (*run)(const void *);
    int x, y, w, h, texw;
    const std::uint32_t *px;
};
std::size_t rect_run(const void *p) {
    const RectRec *r = static_cast<const RectRec *>(p);
#ifdef __vita__
    std::uint32_t *out = static_cast<std::uint32_t *>(::vglGetTexDataPointer(GL_TEXTURE_2D)) + static_cast<std::size_t>(r->y) * r->texw + r->x;
    for (int row = 0; row < r->h; ++row, out += r->texw) std::memcpy(out, r->px + static_cast<std::size_t>(row) * r->w, static_cast<std::size_t>(r->w) * 4);
#else
    ::glTexSubImage2D(GL_TEXTURE_2D, 0, r->x, r->y, r->w, r->h, GL_RGBA, GL_UNSIGNED_BYTE, r->px);
#endif
    return (sizeof(RectRec) + 7) & ~std::size_t{7};
}

void *loop(void *) {
    ps2::gs::queue::role() = ps2::gs::queue::Role::Gl;
    for (;;) {
        Header h;
        const std::uint8_t *payload = nullptr;
        if (!g_ring.peek(h, payload)) {
            g_ring.wait_for_work(50);
            continue;
        }
        const std::uint64_t t0 = now_us();
        std::size_t off = 0;
        while (off < h.bytes) {
            const auto run = *reinterpret_cast<std::size_t (*const *)(const void *)>(payload + off);
            off += run(payload + off);
            ++g_stats.exec_cmds;
        }
        ++g_stats.exec_chunks;
        g_stats.busy_us += now_us() - t0;
        g_ring.pop(h);
    }
    return nullptr;
}

// ---- client arrays: what glVertexAttribPointer set, copied at the draw
struct Attrib {
    bool enabled = false;
    const std::uint8_t *ptr = nullptr;
    GLint size = 0;
    GLenum type = 0;
    GLboolean norm = 0;
    GLsizei stride = 0;
    const void *sent = nullptr;  // the address the GL thread was last told
};
Attrib g_attr[8];
bool g_vcache = false;
const std::uint8_t *g_vc_base = nullptr;
std::size_t g_vc_span = 0;
std::uint32_t g_vc_gen = 0;
std::uint8_t *g_vc_copy = nullptr;

std::size_t elem_bytes(const Attrib &a) { return static_cast<std::size_t>(a.size) * (a.type == GL_FLOAT ? 4 : a.type == GL_SHORT || a.type == GL_UNSIGNED_SHORT ? 2 : 1); }

std::vector<GLuint> g_tex_pool;

// zero-copy: the last blob stage() handed out, and the chunk it is in
const void *g_last_stage = nullptr;
std::uint32_t g_last_stage_gen = 0;
std::size_t g_last_stage_bytes = 0;
int g_fence_kind = 0;
bool g_vlend = false, g_lent_used = false;
std::atomic<std::size_t> g_lent_bytes{0};
#ifdef __vita__
constexpr std::size_t kLentMax = 3u << 20;
#else
constexpr std::size_t kLentMax = 24u << 20;
#endif

// px if it is the blob stage() returned last and its chunk is still open; else a staged copy of px. nullptr: too big for the ring.
void *take_blob(const void *px, std::size_t bytes, std::uint64_t Stats::*copied, std::uint64_t Stats::*inplace) {
    if (px && px == g_last_stage && g_last_stage_bytes == bytes) {
        if (g_last_stage_gen != g_gen) {
            std::fprintf(stderr, "[hw] PS2_GL_THREAD: a staged blob outlived its chunk (bug)\n");
            std::abort();
        }
        g_stats.*inplace += bytes;
        g_last_stage = nullptr;
        return const_cast<void *>(px);
    }
    void *blob = stage(bytes);
    if (!blob) return nullptr;
    std::memcpy(blob, px, bytes);
    g_stats.*copied += bytes;
    g_last_stage = nullptr;
    return blob;
}

}  // namespace

bool enabled() {
    static const bool v = [] {
        const char *e = std::getenv("PS2_GL_THREAD");
        return e && *e == '1';
    }();
    return v;
}

bool zerocopy() {
    static const bool v = [] {
        const char *e = std::getenv("PS2_GL_ZEROCOPY");
        return !(e && *e == '0');
    }();
    return v;
}

bool start() {
    if (g_started) return g_on;
    g_started = true;
    if (!enabled()) return false;
    const char *mb = std::getenv("PS2_GL_RING_MB");
#ifdef __vita__
    const std::size_t ring = (mb ? static_cast<std::size_t>(std::atoi(mb)) : 6u) << 20;
#else
    const std::size_t ring = (mb ? static_cast<std::size_t>(std::atoi(mb)) : 16u) << 20;
#endif
    g_ring.start(ring);
    g_ring.set_names("space in the GL ring", "work in the GL ring");
    g_blob_max = ring / 4;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 2u << 20);
    int core = 2;
    if (const char *c = std::getenv("PS2_GL_THREAD_CORE")) core = std::atoi(c);
    struct Boot {
        int core;
    };
    static Boot boot;
    boot.core = core;
    const int rc = pthread_create(&g_thread, &attr, [](void *arg) -> void * {
#ifdef __vita__
        sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_0 << static_cast<Boot *>(arg)->core);
#else
        (void)arg;
#endif
        return loop(nullptr);
    }, &boot);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        std::fprintf(stderr, "[hw] PS2_GL_THREAD: could not start the thread; GL stays on the render thread\n");
        return false;
    }
    g_on = true;
    std::fprintf(stderr, "[hw] PS2_GL_THREAD on: GL calls run on their own thread (core %d, ring %u MB, PS2_GL_THREAD_CORE / PS2_GL_RING_MB)\n", core,
                 static_cast<unsigned>(ring >> 20));
    return true;
}

void commit() {
    if (g_on) publish();
}
void commit_if_idle() {
    if (g_on && g_base && g_used && g_ring.idle()) publish();
}

double gl_cpu_ms() {
#ifdef __linux__
    clockid_t id;
    timespec t;
    if (g_started && g_on && pthread_getcpuclockid(g_thread, &id) == 0 && clock_gettime(id, &t) == 0) return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
#endif
    return static_cast<double>(g_stats.busy_us) / 1e3;
}

void *alloc(std::size_t bytes) {
    bytes = (bytes + 7) & ~std::size_t{7};
    if (!g_base || g_used + bytes > g_cap) {
        publish();
        open_chunk(bytes + 64);
    }
    void *p = g_base + g_used;
    g_used += bytes;
    return p;
}

void note_cmd() { ++g_stats.cmds; }
// Only between whole operations: a record never points into a chunk that was published before it.
void maybe_publish() {
    if (g_used >= kPublishAt) publish();
}

void *stage(std::size_t bytes, std::size_t extra) {
    if (!g_on) return nullptr;
    if (bytes + 64 > g_blob_max) {
        ++g_stats.blob_big;
        return nullptr;
    }
    const std::size_t need = ((bytes + 15) & ~std::size_t{15}) + 16 + 16 + extra;
    if (!g_base || g_used + need > g_cap) {
        publish();
        open_chunk(need + 64);
    }
    if (g_used & 8) {
        *reinterpret_cast<std::size_t (**)(const void *)>(g_base + g_used) = &mark_pad;
        g_used += 8;
    }
    new (g_base + g_used) SkipRec{&skip_run, bytes};
    g_used += sizeof(SkipRec);
    // chunk payload starts 16-aligned (ring header is 16 bytes, buffer from new[])
    void *p = g_base + g_used;
    g_used += (bytes + 15) & ~std::size_t{15};
    g_stats.blob_bytes += bytes;
    g_last_stage = p, g_last_stage_gen = g_gen, g_last_stage_bytes = bytes;
    return p;
}

void sync_raw(void (*fn)(void *), void *arg) {
    ++g_stats.syncs;
    const int kind = g_fence_kind;
    g_fence_kind = 0;
    ++g_stats.fence_by[kind];
    const std::uint64_t t0 = now_us();
    const std::uint32_t seen = g_sync_done.load();
    void *mem = alloc(sizeof(SyncRec));
    new (mem) SyncRec{&sync_run, fn, arg};
    publish();
    while (g_sync_done.load() == seen) ps2::gs::queue::wait(g_sync_done, seen, "the GL thread (fence)");
    g_stats.sync_us += now_us() - t0;
    g_stats.fence_us_by[kind] += now_us() - t0;
}

void fence_kind(int k) { g_fence_kind = k; }
int g_fence_kind_get() { return g_fence_kind; }

void post_fn(void (*fn)()) {
    if (!g_on) {
        fn();
        return;
    }
    void *mem = alloc(sizeof(FnRec));
    new (mem) FnRec{&fn_run, fn};
    ++g_stats.cmds;
    publish();
}

void frame_marker(int max_ahead) {
    if (!g_on) return;
    void *mem = alloc(sizeof(MarkRec));
    new (mem) MarkRec{&mark_run};
    ++g_stats.cmds;
    ++g_frames_posted;
    publish();
    for (;;) {
        const std::uint32_t done = g_frames_done.load();
        if (g_frames_posted - done <= static_cast<std::uint32_t>(max_ahead)) break;
        ++g_stats.frame_waits;
        const std::uint64_t t0 = now_us();
        ps2::gs::queue::wait(g_frames_done, done, "the GL thread (frames in flight)");
        g_stats.frame_wait_us += now_us() - t0;
    }
}

// Texture ids: the pool is refilled by a record the GL thread runs (32 ids into a shared buffer) before it runs dry, so the producer rarely waits.
GLuint g_gen_buf[2][32];
std::atomic<std::uint32_t> g_gen_done{0};
std::uint32_t g_gen_req = 0, g_gen_got = 0;
void gen_run(GLuint *dst) {
    ::glGenTextures(32, dst);
    g_gen_done.fetch_add(1);
    ps2::gs::queue::notify(g_gen_done);
}
void gen_collect() {
    const std::uint64_t t0 = now_us();
    bool waited = false;
    for (;;) {
        const std::uint32_t done = g_gen_done.load();
        if (done != g_gen_got) break;
        waited = true;
        ps2::gs::queue::wait(g_gen_done, done, "the GL thread (texture ids)");
    }
    if (waited) {
        ++g_stats.syncs;
        ++g_stats.fence_by[3];
        g_stats.sync_us += now_us() - t0;
        g_stats.fence_us_by[3] += now_us() - t0;
    }
    const GLuint *src = g_gen_buf[g_gen_got & 1];
    ++g_gen_got;
    for (int i = 31; i >= 0; --i) g_tex_pool.push_back(src[i]);
}
void gen_request() {
    rec<GLuint *>(&gen_run, g_gen_buf[g_gen_req & 1]);
    ++g_gen_req;
    publish();
}

void gen_textures(GLsizei n, GLuint *ids) {
    if (n != 1) {
        g_fence_kind = 3;
        sync([&] { ::glGenTextures(n, ids); });
        return;
    }
    if (!zerocopy()) {
        if (g_tex_pool.empty()) {
            g_fence_kind = 3;
            GLuint fresh[32];
            sync([&] { ::glGenTextures(32, fresh); });
            for (int i = 31; i >= 0; --i) g_tex_pool.push_back(fresh[i]);
        }
        ids[0] = g_tex_pool.back();
        g_tex_pool.pop_back();
        return;
    }
    if (g_gen_req != g_gen_got && g_gen_done.load() != g_gen_got && g_tex_pool.size() <= 24) gen_collect();
    if (g_tex_pool.size() <= 24 && g_gen_req == g_gen_got) gen_request();
    if (g_tex_pool.empty()) gen_collect();
    ids[0] = g_tex_pool.back();
    g_tex_pool.pop_back();
}

void delete_ids(void (*fn)(GLsizei, const GLuint *), GLsizei n, const GLuint *ids) {
    GLuint *copy = static_cast<GLuint *>(stage(static_cast<std::size_t>(n) * sizeof(GLuint)));
    if (!copy) {
        sync([&] { fn(n, ids); });
        return;
    }
    std::memcpy(copy, ids, static_cast<std::size_t>(n) * sizeof(GLuint));
    rec<GLsizei, const GLuint *>(fn, n, copy);
    maybe_publish();
}

void vertex_attrib_pointer(GLuint idx, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *ptr) {
    if (idx >= 8) {
        sync([&] { ::glVertexAttribPointer(idx, size, type, norm, stride, ptr); });
        return;
    }
    Attrib &a = g_attr[idx];
    a.ptr = static_cast<const std::uint8_t *>(ptr), a.size = size, a.type = type, a.norm = norm, a.stride = stride;
}

void attrib_array(GLuint idx, bool enable) {
    if (idx < 8) g_attr[idx].enabled = enable;
    if (enable) rec<GLuint>(&::glEnableVertexAttribArray, idx);
    else rec<GLuint>(&::glDisableVertexAttribArray, idx);
    maybe_publish();
}

void vertex_cache(bool on, bool lend) {
    g_vcache = on;
    g_vc_base = nullptr;
    g_vlend = on && lend && g_on;
    if (g_vlend) g_lent_used = false;
}

bool lend_room(std::size_t bytes) { return g_on && zerocopy() && g_lent_bytes.load() + bytes <= kLentMax; }
bool lent_taken() {
    const bool u = g_lent_used;
    g_lent_used = false;
    return u;
}
void lend_release(void (*fn)(void *), void *arg, std::size_t bytes) {
    g_lent_bytes.fetch_add(bytes);
    ++g_stats.lent_batches;
    rec<void *>(fn, arg);
    maybe_publish();
}
void lent_returned(std::size_t bytes) { g_lent_bytes.fetch_sub(bytes); }

void draw_arrays(GLenum mode, GLint first, GLsizei count) {
    const Attrib *use[8];
    int n = 0;
    for (int i = 0; i < 8; ++i)
        if (g_attr[i].enabled && g_attr[i].ptr) use[n++] = &g_attr[i];
    bool ok = n > 0;
    const std::uint8_t *base = nullptr;
    std::size_t span = 0;
    if (ok) {
        base = use[0]->ptr;
        for (int i = 0; i < n; ++i) {
            if (use[i]->stride != use[0]->stride || use[i]->stride <= 0) ok = false;
            base = std::min(base, use[i]->ptr);
        }
        if (ok) {
            std::size_t tail = 0;
            for (int i = 0; i < n; ++i) tail = std::max<std::size_t>(tail, static_cast<std::size_t>(use[i]->ptr - base) + elem_bytes(*use[i]));
            span = static_cast<std::size_t>(first + count - 1) * static_cast<std::size_t>(use[0]->stride) + tail;
        }
    }
    if (!ok || count <= 0) {
        // not a shape this knows (or no client arrays): the producer waits and the GL thread reads the arrays where they are
        sync([&] {
            for (int i = 0; i < 8; ++i)
                if (g_attr[i].enabled && g_attr[i].ptr) ::glVertexAttribPointer(i, g_attr[i].size, g_attr[i].type, g_attr[i].norm, g_attr[i].stride, g_attr[i].ptr);
            ::glDrawArrays(mode, first, count);
        });
        for (Attrib &a : g_attr) a.sent = nullptr;
        return;
    }
    std::uint8_t *copy = nullptr;
    if (g_vlend) {  // the producer's memory stays put until the release record: no copy
        copy = const_cast<std::uint8_t *>(base);
        g_lent_used = true;
        g_stats.lent_vtx_bytes += span;
    } else if (g_vcache && g_vc_base == base && g_vc_span == span && g_vc_gen == g_gen && g_vc_copy && g_base && g_used + 1024 <= g_cap) {
        copy = g_vc_copy;
        ++g_stats.vcache_hits;
    } else {
        copy = static_cast<std::uint8_t *>(stage(span, 1024));
        if (!copy) {
            sync([&] {
                for (int i = 0; i < n; ++i) ::glVertexAttribPointer(static_cast<GLuint>(use[i] - g_attr), use[i]->size, use[i]->type, use[i]->norm, use[i]->stride, use[i]->ptr);
                ::glDrawArrays(mode, first, count);
            });
            for (Attrib &a : g_attr) a.sent = nullptr;
            return;
        }
        std::memcpy(copy, base, span);
        g_stats.copy_vtx_bytes += span;
        ++g_stats.vcache_miss;
        if (g_vcache) {
            g_vc_base = base, g_vc_span = span, g_vc_gen = g_gen, g_vc_copy = copy;
        }
    }
    for (int i = 0; i < n; ++i) {
        Attrib &a = *const_cast<Attrib *>(use[i]);
        const void *at = copy + (a.ptr - base);
        if (a.sent == at) continue;
        a.sent = at;
        rec<GLuint, GLint, GLenum, GLboolean, GLsizei, const void *>(&::glVertexAttribPointer, static_cast<GLuint>(&a - g_attr), a.size, a.type, a.norm, a.stride, at);
    }
    rec<GLenum, GLint, GLsizei>(&::glDrawArrays, mode, first, count);
    maybe_publish();
}

void tex_image(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h, GLint border, GLenum fmt, GLenum type, const void *px) {
    if (!px) {
        rec<GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *>(&::glTexImage2D, target, level, ifmt, w, h, border, fmt, type, nullptr);
        return;
    }
    void *blob = fmt == GL_RGBA && type == GL_UNSIGNED_BYTE ? take_blob(px, static_cast<std::size_t>(w) * h * 4, &Stats::copy_tex_bytes, &Stats::inplace_tex_bytes) : nullptr;
    if (!blob) {
        sync([&] { ::glTexImage2D(target, level, ifmt, w, h, border, fmt, type, px); });
        return;
    }
    rec<GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *>(&::glTexImage2D, target, level, ifmt, w, h, border, fmt, type, blob);
    maybe_publish();
}

void tex_sub_image(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void *px) {
    void *blob = fmt == GL_RGBA && type == GL_UNSIGNED_BYTE ? take_blob(px, static_cast<std::size_t>(w) * h * 4, &Stats::copy_tex_bytes, &Stats::inplace_tex_bytes) : nullptr;
    if (!blob) {
        sync([&] { ::glTexSubImage2D(target, level, x, y, w, h, fmt, type, px); });
        return;
    }
    rec<GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *>(&::glTexSubImage2D, target, level, x, y, w, h, fmt, type, blob);
    maybe_publish();
}

void tex_rect(int x, int y, int w, int h, int texw, const std::uint32_t *px, bool staged) {
    if (!g_on) {
#ifdef __vita__
        std::uint32_t *out = static_cast<std::uint32_t *>(::vglGetTexDataPointer(GL_TEXTURE_2D)) + static_cast<std::size_t>(y) * texw + x;
        for (int row = 0; row < h; ++row, out += texw) std::memcpy(out, px + static_cast<std::size_t>(row) * w, static_cast<std::size_t>(w) * 4);
#else
        (void)texw;
        ::glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
#endif
        return;
    }
    if (!staged) {
        void *blob = take_blob(px, static_cast<std::size_t>(w) * h * 4, &Stats::copy_tex_bytes, &Stats::inplace_tex_bytes);
        if (blob) {
            px = static_cast<const std::uint32_t *>(blob);
            staged = true;
        }
    }
    if (!staged) {
        sync([&] {
            RectRec r{nullptr, x, y, w, h, texw, px};
            rect_run(&r);
        });
        return;
    }
    void *mem = alloc(sizeof(RectRec));
    new (mem) RectRec{&rect_run, x, y, w, h, texw, px};
    note_cmd();
    maybe_publish();
}

}  // namespace glt
