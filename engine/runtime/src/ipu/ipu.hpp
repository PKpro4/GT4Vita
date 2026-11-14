#pragma once

#include <cstddef>
#include <cstdint>

namespace ps2::state {
class Stream;
}

namespace ps2::ipu {

void state(ps2::state::Stream &s);

void reset();
std::uint32_t read32(std::uint32_t a);
void write32(std::uint32_t a, std::uint32_t v);
void write_fifo(const std::uint8_t *qword);
void read_fifo(std::uint8_t *qword);
void dma_started(int channel);
// Input bits already in the FIFO past the read position (0 while a command waits for input);
// pure, for the natives that issue bit-reader commands (natives.cpp).
std::size_t buffered_bits();
void stats();
void report();  // the last 30 s, for the log

}
