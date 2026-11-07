// PS Vita (vitasdk). newlib's off_t is 32-bit here, so the disc goes through sceIo,
// whose SceOff offsets are 64-bit.

#include "ps2/platform.hpp"

#include <cstdlib>
#include <psp2/io/fcntl.h>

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

}
