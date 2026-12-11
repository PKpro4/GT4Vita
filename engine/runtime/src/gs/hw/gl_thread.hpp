#pragma once

// PS2_GL_THREAD=1 (default off, experimental): the hardware GS renderer's GL calls run on their own thread.
//
// hw.cpp (the producer: GIF decode, state tracking, texture decode, batch building) calls the functions of namespace
// glt below instead of the global gl* ones (hw.cpp #defines every GL name to glt::name, gl_names.inc). With the switch off
// each one is a plain call. With it on:
//   - a call that returns nothing and takes values only (glDrawArrays, glUniform4f, glBindTexture, ...) is recorded as a
//     POD record in a chunk (written in place into a ring, queue.hpp Ring::reserve/publish) and runs later on the GL thread;
//   - client memory (vertex arrays, texture pixels, id lists) is copied into the chunk ("blob") and the record carries the
//     address of the copy, which stays valid until the GL thread has run the chunk;
//   - everything that gives a result or reads/writes client memory the producer needs (glGen*, glGetUniformLocation, glReadPixels,
//     glFinish, vglGetTexDataPointer, shader building, ...) is a fence: the open chunk is published, the GL thread runs
//     everything before it and then the call itself, and the producer waits for it (glt::sync).
// The GL thread owns the GL context (on Linux it makes the EGL context current; vitaGL has no per-thread state).
// Order is the order of the calls, so the shadow state of glcache (hw.cpp) stays right on the producer side.

#include "gl.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <tuple>
#include <type_traits>
#include <utility>

namespace glt {

struct Stats {
    // producer side
    std::uint64_t cmds = 0, chunks = 0, chunk_bytes = 0, blob_bytes = 0, blob_big = 0;
    std::uint64_t syncs = 0, sync_us = 0;         // fences: count, microseconds the producer waited for the GL thread
    std::uint64_t ring_waits_us = 0;              // waiting for ring space (the GL thread is behind)
    std::uint64_t frame_waits = 0, frame_wait_us = 0;  // waiting for the GL thread to be at most N presents behind
    std::uint64_t vcache_hits = 0, vcache_miss = 0;
    std::uint64_t copy_vtx_bytes = 0, lent_vtx_bytes = 0, lent_batches = 0;  // vertices memcpy'd into the ring / handed to the GL thread in place
    std::uint64_t copy_tex_bytes = 0, inplace_tex_bytes = 0;                 // texture pixels memcpy'd into the ring / decoded straight into it
    std::uint64_t fence_by[8] = {};                                          // fences by kind (fence_kind)
    std::uint64_t fence_us_by[8] = {};
    // GL thread
    std::uint64_t busy_us = 0, exec_cmds = 0, exec_chunks = 0;
};
extern bool g_on;
extern Stats g_stats;

inline bool on() { return g_on; }
bool zerocopy();                // PS2_GL_ZEROCOPY=0 turns off lent vertices, in-place texture decode and the asynchronous texture id pool (default on with the thread)
bool enabled();                 // PS2_GL_THREAD=1 was asked for
bool start();                   // starts the thread (once); true when the mode is on
void commit();                  // publishes the open chunk
void commit_if_idle();          // ... when the GL thread has nothing left to do
double gl_cpu_ms();             // CPU time of the GL thread so far (PC), wall busy time (Vita)
void post_fn(void (*fn)());     // runs fn on the GL thread, in order (the swap); fn runs at once when the mode is off
void frame_marker(int max_ahead);  // end of a presented frame: waits while the GL thread is more than max_ahead frames behind, then marks
void *alloc(std::size_t bytes);  // record memory (8-aligned) in the open chunk
void *stage(std::size_t bytes, std::size_t extra = 256);  // `extra`: room guaranteed after it in the same chunk for the records that name it; blob (16-aligned) in the open chunk; nullptr when the mode is off or it is too big for the ring
void sync_raw(void (*fn)(void *), void *arg);
// What the next fence is for (statistics only): 0 other, 1 download (glReadPixels / vglReadTexRect), 2 CLUT read from a target, 3 GL objects (glGen*), 4 scene flush / finish.
inline constexpr const char *kFenceName[8] = {"other", "download", "CLUT read", "GL objects (glGen*)", "scene flush", "glGetUniformLocation", "glFinish", "other GL call"};
void fence_kind(int k);
int g_fence_kind_get();

template <class F>
void sync(F &&f) {
    if (!g_on) {
        f();
        return;
    }
    sync_raw([](void *p) { (*static_cast<std::remove_reference_t<F> *>(p))(); }, &f);
}

template <class T>
struct Same {
    using type = T;
};
template <class... P>
struct Rec {
    std::size_t (*run)(const void *);
    void (*fn)(P...);
    std::tuple<P...> args;
};
template <class... P>
constexpr std::size_t rec_size() {
    return (sizeof(Rec<P...>) + 7) & ~std::size_t{7};
}
template <class... P>
std::size_t rec_run(const void *p) {
    const Rec<P...> *r = static_cast<const Rec<P...> *>(p);
    std::apply(r->fn, r->args);
    return rec_size<P...>();
}
void note_cmd();
void maybe_publish();
template <class... P>
void rec(void (*fn)(P...), typename Same<P>::type... p) {
    void *mem = alloc(rec_size<P...>());
    new (mem) Rec<P...>{&rec_run<P...>, fn, std::tuple<P...>(p...)};
    note_cmd();
}

// void (values only): recorded.
template <auto Fn>
struct W;
template <class... P, void (*Fn)(P...)>
struct W<Fn> {
    static void call(P... p) {
        if (!g_on) Fn(p...);
        else {
            rec<P...>(Fn, p...);
            maybe_publish();
        }
    }
};
// anything else: a fence.
template <auto Fn>
struct S;
template <class R, class... P, R (*Fn)(P...)>
struct S<Fn> {
    static R call(P... p) {
        if (!g_on) return Fn(p...);
        if (g_fence_kind_get() != 0) {}
        else if ((void *)Fn == (void *)&::glGetUniformLocation) fence_kind(5);
        else if ((void *)Fn == (void *)&::glFinish) fence_kind(6);
        else fence_kind(7);
        if constexpr (std::is_void_v<R>) {
            sync([&] { Fn(p...); });
        } else {
            R r{};
            sync([&] { r = Fn(p...); });
            return r;
        }
    }
};
#define GLT_REC(n) inline constexpr auto n = &W<&::n>::call;
#define GLT_SYNC(n) inline constexpr auto n = &S<&::n>::call;

GLT_REC(glActiveTexture)
GLT_REC(glBindTexture)
GLT_REC(glUseProgram)
GLT_REC(glBindFramebuffer)
GLT_REC(glBindRenderbuffer)
GLT_REC(glViewport)
GLT_REC(glScissor)
GLT_REC(glEnable)
GLT_REC(glDisable)
GLT_REC(glColorMask)
GLT_REC(glDepthMask)
GLT_REC(glDepthFunc)
GLT_REC(glBlendEquationSeparate)
GLT_REC(glBlendFuncSeparate)
GLT_REC(glBlendFunc)
GLT_REC(glBlendEquation)
GLT_REC(glTexParameteri)
GLT_REC(glUniform1i)
GLT_REC(glUniform1f)
GLT_REC(glUniform4f)
GLT_REC(glFramebufferTexture2D)
GLT_REC(glFramebufferRenderbuffer)
GLT_REC(glRenderbufferStorage)
GLT_REC(glClear)
GLT_REC(glClearColor)
GLT_REC(glClearDepthf)
GLT_REC(glPixelStorei)
GLT_REC(glCopyTexSubImage2D)
GLT_REC(glDeleteProgram)
GLT_REC(glDeleteShader)
GLT_REC(glAttachShader)
#ifdef __vita__
GLT_REC(vglSetFramebufferDepthOff)
#endif

GLT_SYNC(glGetUniformLocation)
GLT_SYNC(glGetString)
GLT_SYNC(glGetIntegerv)
GLT_SYNC(glIsEnabled)
GLT_SYNC(glReadPixels)
GLT_SYNC(glFinish)
GLT_SYNC(glCheckFramebufferStatus)
GLT_SYNC(glCreateShader)
GLT_SYNC(glCreateProgram)
GLT_SYNC(glShaderSource)
GLT_SYNC(glCompileShader)
GLT_SYNC(glLinkProgram)
GLT_SYNC(glGetShaderiv)
GLT_SYNC(glGetProgramiv)
GLT_SYNC(glGetShaderInfoLog)
GLT_SYNC(glGetProgramInfoLog)
GLT_SYNC(glBindAttribLocation)
GLT_SYNC(glGenFramebuffers)
GLT_SYNC(glGenRenderbuffers)
#ifdef __vita__
GLT_SYNC(vglGetTexDataPointer)
#endif

inline void finish_async() {
    if (!g_on) ::glFinish();
    else {
        rec<>(&::glFinish);
        maybe_publish();
    }
}

// ---- calls with client memory
void gen_textures(GLsizei n, GLuint *ids);
void delete_ids(void (*fn)(GLsizei, const GLuint *), GLsizei n, const GLuint *ids);
void vertex_attrib_pointer(GLuint idx, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *ptr);
void attrib_array(GLuint idx, bool enable);
void draw_arrays(GLenum mode, GLint first, GLsizei count);
void tex_image(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h, GLint border, GLenum fmt, GLenum type, const void *px);
void tex_sub_image(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void *px);
// The vertices of every draw between begin and end are the same memory: one copy serves all of a batch's passes.
// lend: the draws may name the producer's own memory (no copy) until lent_taken() / lend_release(): the caller must not touch that memory
// until the release record ran on the GL thread.
void vertex_cache(bool on, bool lend = false);
bool lend_room(std::size_t bytes);                                    // another `bytes` may be lent now
bool lent_taken();                                                    // a draw since vertex_cache(true, true) used the memory in place (clears the flag)
void lend_release(void (*fn)(void *), void *arg, std::size_t bytes);  // recorded after those draws: fn(arg) runs on the GL thread once they ran
void lent_returned(std::size_t bytes);                                // from that fn, on the GL thread
// Pixels (w x h, tightly packed RGBA) into the bound texture at x, y; the texture is `texw` texels wide. On the Vita straight into the
// texture memory (vitaGL's glTexSubImage2D may move a texture the GPU still reads), elsewhere glTexSubImage2D. `staged`: px came from stage().
// glTexImage2D / glTexSubImage2D / tex_rect given the pointer stage() returned last (no publish since) do not copy it again.
void tex_rect(int x, int y, int w, int h, int texw, const std::uint32_t *px, bool staged);

inline void glGenTextures(GLsizei n, GLuint *ids) {
    if (!g_on) ::glGenTextures(n, ids);
    else gen_textures(n, ids);
}
inline void glDeleteTextures(GLsizei n, const GLuint *ids) {
    if (!g_on) ::glDeleteTextures(n, ids);
    else delete_ids(&::glDeleteTextures, n, ids);
}
inline void glDeleteFramebuffers(GLsizei n, const GLuint *ids) {
    if (!g_on) ::glDeleteFramebuffers(n, ids);
    else delete_ids(&::glDeleteFramebuffers, n, ids);
}
inline void glDeleteRenderbuffers(GLsizei n, const GLuint *ids) {
    if (!g_on) ::glDeleteRenderbuffers(n, ids);
    else delete_ids(&::glDeleteRenderbuffers, n, ids);
}
inline void glVertexAttribPointer(GLuint idx, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *ptr) {
    if (!g_on) ::glVertexAttribPointer(idx, size, type, norm, stride, ptr);
    else vertex_attrib_pointer(idx, size, type, norm, stride, ptr);
}
inline void glEnableVertexAttribArray(GLuint idx) {
    if (!g_on) ::glEnableVertexAttribArray(idx);
    else attrib_array(idx, true);
}
inline void glDisableVertexAttribArray(GLuint idx) {
    if (!g_on) ::glDisableVertexAttribArray(idx);
    else attrib_array(idx, false);
}
inline void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    if (!g_on) ::glDrawArrays(mode, first, count);
    else draw_arrays(mode, first, count);
}
inline void glTexImage2D(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h, GLint border, GLenum fmt, GLenum type, const void *px) {
    if (!g_on) ::glTexImage2D(target, level, ifmt, w, h, border, fmt, type, px);
    else tex_image(target, level, ifmt, w, h, border, fmt, type, px);
}
inline void glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void *px) {
    if (!g_on) ::glTexSubImage2D(target, level, x, y, w, h, fmt, type, px);
    else tex_sub_image(target, level, x, y, w, h, fmt, type, px);
}

}  // namespace glt
