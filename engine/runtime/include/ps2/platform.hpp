#pragma once

// What the runtime itself needs from the operating system. A port supplies one
// runtime/src/platform/<os>.cpp instead of patching emulation code. Window, input,
// audio and frame pacing belong to the host frontend (host/), which drives the
// runtime through ps2/system.hpp.

#include <cstddef>
#include <cstdint>
#include <ctime>

namespace ps2::platform {

// A read-only file addressed with 64-bit offsets. A dual-layer DVD is up to 8.5 GB
// (GT4's second layer starts past 2.6 GB), beyond a 32-bit off_t, which is what
// newlib on ARM and 32-bit Linux use by default.
struct File;
File *open_read(const char *path);
std::uint64_t size(const File *file);
std::size_t read_at(File *file, std::uint64_t offset, void *out, std::size_t bytes);

// Seconds since 1970 for the PS2 real-time clock. PS2_RTC=<seconds> fixes it, so
// that headless runs repeat exactly.
std::time_t wall_clock();

// Microseconds from a steady clock, cheap enough to time single draws. On the Vita,
// std::chrono::steady_clock goes through gettimeofday, a slow system call: timing each
// IPU command with it made test 21 slower than test 20.
std::uint64_t clock_us();

// Times the clocks this OS offers, keeps the cheapest for clock_us() and says what it
// found, for the log. Call once at start, before other threads time anything.
const char *choose_clock();

}
