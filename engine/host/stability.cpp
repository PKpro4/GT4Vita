// Vita stability helpers (started from vita.cpp): crash report, log flush timer, stall watchdog,
// PS2_SAFE=1 and a warning for PS2_ keys in options.txt that nothing reads (typos).
#include "stability.hpp"

#include "ps2/stall.hpp"
#include "ps2/system.hpp"

#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <kubridge.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <exception>
#include <iterator>
#include <thread>
#include <vector>

namespace {

const char *const kKnown[] = {
#include "known_options.inc"
};

// Experimental switches: PS2_SAFE=1 removes them (they are off when absent).
const char *const kExperimental[] = {"PS2_RENDERER",      "PS2_NATIVE_BATCH",  "PS2_STATE_CACHE",     "PS2_CLUT_CACHE",  "PS2_CLUT_SAME",
                                     "PS2_STATIC_MODELS", "PS2_GPU_EPOCH_WAIT", "PS2_GPU_FRESH_MERGE", "PS2_RENDER_SCALE", "PS2_CLUT_NOFLUSH",
                                     "PS2_AUDIO_RT",      "PS2_HOT_CHECKHIT",   "PS2_HOT_SYMNAME",     "PS2_VU_MEMO",      "PS2_VU_CHECK_THROTTLE", "PS2_RING_SPIN_LONG", "PS2_GPU_FENCE",
                                     "PS2_IMG_MERGE",     "PS2_SHADER_WARM",   "PS2_RENDER_GPU_XFORM", "PS2_P4_VIEWPORT", "PS2_P4_UNIFORMS", "PS2_P4_PROGRAM_MEMO", "PS2_P4_LEAN_DRAW", "PS2_GPU_BOUNCE", "PS2_TEX_SUBIMAGE", "PS2_PAL_VTX", "PS2_TEX_ATLAS", "PS2_KEEP_DEPTH", "PS2_DEPTH_PER_ZBP", "PS2_GPU_GROW", "PS2_UPLOAD_TO_TARGET", "PS2_MOVE_NEED", "PS2_GL_THREAD", "PS2_CAPTURE"};
// Switches that are on by default in the code: PS2_SAFE=1 sets them to 0.
const char *const kDefaultOn[] = {"PS2_RACE_DETECT", "PS2_GL_CACHE", "PS2_ADAPTIVE_VSYNC", "PS2_DISC_CACHE", "PS2_RING_SPIN", "PS2_LOW_FX"};

int edit_distance(const std::string &a, const std::string &b) {
    std::vector<int> row(b.size() + 1);
    for (std::size_t j = 0; j <= b.size(); ++j) row[j] = static_cast<int>(j);
    for (std::size_t i = 1; i <= a.size(); ++i) {
        int diag = row[0];
        row[0] = static_cast<int>(i);
        for (std::size_t j = 1; j <= b.size(); ++j) {
            const int up = row[j];
            row[j] = std::min({row[j] + 1, row[j - 1] + 1, diag + (a[i - 1] == b[j - 1] ? 0 : 1)});
            diag = up;
        }
    }
    return row[b.size()];
}

std::string g_crash_path;
std::atomic<int> g_crashes{0};

void write_all(SceUID fd, const char *s) { sceIoWrite(fd, s, static_cast<SceSize>(std::strlen(s))); }

// Runs in the faulting thread: only system calls and snprintf, no allocation, no stdio locks.
void crash_handler(KuKernelExceptionContext *c) {
    static const char *const kType[] = {"data abort", "prefetch abort", "undefined instruction"};
    if (g_crashes.fetch_add(1) == 0) {
        char text[1024];
        const int n = std::snprintf(text, sizeof text,
                                    "CRASH %s: pc %08X lr %08X sp %08X fault address %08X FSR %08X\n"
                                    "  r0 %08X r1 %08X r2 %08X r3 %08X r4 %08X r5 %08X r6 %08X r7 %08X\n"
                                    "  r8 %08X r9 %08X r10 %08X r11 %08X r12 %08X\n"
                                    "  guest EE pc %08X, IOP pc %08X\n",
                                    c->exceptionType < 3 ? kType[c->exceptionType] : "?", c->pc, c->lr, c->sp, c->FAR, c->FSR, c->r0, c->r1, c->r2, c->r3,
                                    c->r4, c->r5, c->r6, c->r7, c->r8, c->r9, c->r10, c->r11, c->r12,
                                    __atomic_load_n(&ps2::g_cpu.pc, __ATOMIC_RELAXED), ps2::iop_pc());
        const SceUID fd = sceIoOpen(g_crash_path.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
        if (fd >= 0) {
            sceIoWrite(fd, text, static_cast<SceSize>(std::min(n, static_cast<int>(sizeof text) - 1)));
            sceIoClose(fd);
        }
        std::fputs(text, stderr);  // the log (line buffered) gets it too; best effort
        std::fflush(stderr);
        sceIoSync("ux0:data", 0);
    }
    // Hand the fault back to the system so the usual crash dump is made; a second fault ends the app.
    kuKernelReleaseExceptionHandler(KU_KERNEL_EXCEPTION_TYPE_DATA_ABORT);
    kuKernelReleaseExceptionHandler(KU_KERNEL_EXCEPTION_TYPE_PREFETCH_ABORT);
    kuKernelReleaseExceptionHandler(KU_KERNEL_EXCEPTION_TYPE_UNDEFINED_INSTRUCTION);
    if (g_crashes.load() > 1) sceKernelExitProcess(0);
}

const char *getenv_or(const char *k, const char *d) {
    const char *v = std::getenv(k);
    return v && *v ? v : d;
}

}  // namespace

void stability_options(void) {
    if (const char *s = std::getenv("PS2_SAFE"); s && *s == '1') {
        for (const char *k : kExperimental) unsetenv(k);
        for (const char *k : kDefaultOn) setenv(k, "0", 1);
        std::fprintf(stderr, "[stability] PS2_SAFE=1: %llu experimental switches removed, %llu default-on speedups set to 0\n",
                     static_cast<unsigned long long>(std::size(kExperimental)), static_cast<unsigned long long>(std::size(kDefaultOn)));
    }
    int unknown = 0;
    extern char **environ;
    for (char **e = environ; e && *e; ++e) {
        if (std::strncmp(*e, "PS2_", 4) != 0) continue;
        const char *eq = std::strchr(*e, '=');
        const std::string key(*e, eq ? static_cast<std::size_t>(eq - *e) : std::strlen(*e));
        if (key == "PS2_SAFE" || std::any_of(std::begin(kKnown), std::end(kKnown), [&](const char *k) { return key == k; })) continue;
        const char *best = nullptr;
        int best_d = 1 << 30;
        for (const char *k : kKnown) {
            const int d = edit_distance(key, k);
            if (d < best_d) best_d = d, best = k;
        }
        std::fprintf(stderr, "[stability] unknown option %s (nothing reads it)%s%s\n", key.c_str(), best_d <= 4 ? "; did you mean " : "", best_d <= 4 ? best : "");
        ++unknown;
    }
    if (unknown) std::fprintf(stderr, "[stability] %d unknown PS2_ option(s) in options.txt\n", unknown);
}

void stability_start(const char *dir) {
    g_crash_path = std::string(dir) + "/crash.txt";
    if (&kuKernelRegisterExceptionHandler) {  // kubridge is optional (weak stub)
        const int types[] = {KU_KERNEL_EXCEPTION_TYPE_DATA_ABORT, KU_KERNEL_EXCEPTION_TYPE_PREFETCH_ABORT, KU_KERNEL_EXCEPTION_TYPE_UNDEFINED_INSTRUCTION};
        int ok = 0;
        for (int t : types) ok += kuKernelRegisterExceptionHandler(static_cast<SceUInt32>(t), crash_handler, nullptr, nullptr) >= 0;
        std::fprintf(stderr, "[stability] crash report to %s: %d of 3 handlers installed\n", g_crash_path.c_str(), ok);
    } else {
        std::fprintf(stderr, "[stability] no kubridge: crash report off (the system's own dump still happens)\n");
    }
    std::set_terminate([] {  // an uncaught C++ exception: say which one in the log before the app ends
        const std::exception_ptr e = std::current_exception();
        if (e) {
            try {
                std::rethrow_exception(e);
            } catch (const std::exception &x) {
                std::fprintf(stderr, "[stability] uncaught exception: %s\n", x.what());
            } catch (...) {
                std::fprintf(stderr, "[stability] uncaught exception of unknown type\n");
            }
        } else {
            std::fprintf(stderr, "[stability] terminate called\n");
        }
        std::fflush(stderr);
        sceIoSync("ux0:data", 0);
        std::abort();
    });
    const int sync_every = std::atoi(getenv_or("PS2_LOG_SYNC", "15"));  // seconds; 0 = only flush the stdio buffer
    std::thread([sync_every] {
        std::string last;
        int same = 0, shown = 0, tick = 0;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            std::fflush(stderr);
            if (sync_every > 0 && ++tick % sync_every == 0) sceIoSync("ux0:data", 0);  // a battery death keeps the log up to here
            // Watchdog: the same EE pc, IOP pc, waits and render task for 5 s in a row.
            const char *doing = ps2::g_render_doing.load(std::memory_order_relaxed);
            char head[96];
            std::snprintf(head, sizeof head, "%08X %08X %s|", __atomic_load_n(&ps2::g_cpu.pc, __ATOMIC_RELAXED), ps2::iop_pc(), doing ? doing : "-");
            const std::string state = std::string(head) + ps2::thread_waits();
            if (state != last) {
                last = state;
                same = 0;
                continue;
            }
            if (++same >= 5 && same % 5 == 0 && shown < 20) {
                ++shown;
                std::fprintf(stderr, "[watchdog] nothing changed for %d s: EE guest pc %08X, IOP pc %08X, render doing '%s'; waits: %s; EE waits on '%s', render waits on '%s', VU waits on '%s'\n", same,
                             __atomic_load_n(&ps2::g_cpu.pc, __ATOMIC_RELAXED), ps2::iop_pc(), doing ? doing : "-", ps2::thread_waits().c_str(),
                             ps2::emulation_waits_on() ? ps2::emulation_waits_on() : "-", ps2::render_waits_on() ? ps2::render_waits_on() : "-",
                             ps2::vu_waits_on() ? ps2::vu_waits_on() : "-");
            }
        }
    }).detach();
}

// Layout pad: vita-elf-create needs a few KB free at the end of the code segment
// (before the next 64 KB boundary). The recompiled code size drifts with every
// change, so this keeps a little slack. Safe to resize if the link ever fails with
// "Cannot allocate ... bytes for SCE data at end of segment 0".
extern "C" const unsigned char g_ps2_layout_pad[12288] __attribute__((used)) = {1};
