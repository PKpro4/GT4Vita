// PS Vita (vitasdk). newlib's off_t is 32-bit here, so the disc goes through sceIo,
// whose SceOff offsets are 64-bit.

#include "ps2/platform.hpp"

#include <cstdio>
#include <cstdlib>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <sys/time.h>

namespace ps2::platform {

struct File {
    SceUID fd;
    std::uint64_t size;
};

File *open_read(const char *path) {
    const SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return nullptr;
    const SceOff end = sceIoLseek(fd, 0, SCE_SEEK_END);
    if (end < 0) {
        sceIoClose(fd);
        return nullptr;
    }
    return new File{fd, static_cast<std::uint64_t>(end)};
}

std::uint64_t size(const File *file) { return file->size; }

std::size_t read_at(File *file, std::uint64_t offset, void *out, std::size_t bytes) {
    std::size_t done = 0;
    while (done < bytes) {
        const int n = sceIoPread(file->fd, static_cast<char *>(out) + done, static_cast<SceSize>(bytes - done), static_cast<SceOff>(offset + done));
        if (n <= 0) break;
        done += static_cast<std::size_t>(n);
    }
    return done;
}

std::time_t wall_clock() {
    if (const char *fixed = std::getenv("PS2_RTC")) return static_cast<std::time_t>(std::strtoll(fixed, nullptr, 10));
    return std::time(nullptr);
}

namespace {

std::uint64_t process_time() { return sceKernelGetProcessTimeWide(); }
std::uint64_t system_time() { return static_cast<std::uint64_t>(sceKernelGetSystemTimeWide()); }
std::uint64_t time_of_day() {  // what std::chrono::steady_clock uses here
    timeval tv{};
    gettimeofday(&tv, nullptr);
    return static_cast<std::uint64_t>(tv.tv_sec) * 1000000u + static_cast<std::uint64_t>(tv.tv_usec);
}

struct Clock {
    const char *name;
    std::uint64_t (*read)();
};
constexpr Clock kClocks[] = {{"sceKernelGetProcessTimeWide", process_time}, {"sceKernelGetSystemTimeWide", system_time}, {"gettimeofday", time_of_day}};

std::uint64_t (*g_clock)() = process_time;
char g_report[256];

}

std::uint64_t clock_us() { return g_clock(); }

const char *choose_clock() {
    constexpr int kCalls = 20000;
    double best = 1e30;
    int at = std::snprintf(g_report, sizeof g_report, "clock cost per call:");
    const char *chosen = kClocks[0].name;
    for (const Clock &c : kClocks) {
        volatile std::uint64_t sink = 0;
        const std::uint64_t start = process_time();
        for (int i = 0; i < kCalls; ++i) sink = sink + c.read();
        const double ns = static_cast<double>(process_time() - start) * 1000.0 / kCalls;
        at += std::snprintf(g_report + at, sizeof g_report - static_cast<std::size_t>(at), " %s %.0f ns,", c.name, ns);
        if (ns < best) {
            best = ns;
            g_clock = c.read;
            chosen = c.name;
        }
    }
    std::snprintf(g_report + at, sizeof g_report - static_cast<std::size_t>(at), " using %s", chosen);
    return g_report;
}

}
