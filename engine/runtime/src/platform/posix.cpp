// Linux and other POSIX hosts.
#define _FILE_OFFSET_BITS 64 // before any system header: 64-bit off_t on 32-bit Linux too

#include "ps2/platform.hpp"

#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static_assert(sizeof(off_t) == 8, "the disc needs 64-bit file offsets");

namespace ps2::platform {

struct File {
    int fd;
    std::uint64_t size;
};

File *open_read(const char *path) {
    const int fd = ::open(path, O_RDONLY);
    if (fd < 0) return nullptr;
    struct stat st {};
    if (fstat(fd, &st) != 0) {
        ::close(fd);
        return nullptr;
    }
    return new File{fd, static_cast<std::uint64_t>(st.st_size)};
}

std::uint64_t size(const File *file) { return file->size; }

std::size_t read_at(File *file, std::uint64_t offset, void *out, std::size_t bytes) {
    std::size_t done = 0;
    while (done < bytes) {
        const ssize_t n = pread(file->fd, static_cast<char *>(out) + done, bytes - done, static_cast<off_t>(offset + done));
        if (n <= 0) break;
        done += static_cast<std::size_t>(n);
    }
    return done;
}

std::time_t wall_clock() {
    if (const char *fixed = std::getenv("PS2_RTC")) return static_cast<std::time_t>(std::strtoll(fixed, nullptr, 10));
    return std::time(nullptr);
}

std::uint64_t clock_us() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

const char *choose_clock() { return "std::chrono::steady_clock"; }

}
