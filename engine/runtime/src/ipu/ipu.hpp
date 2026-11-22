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
// Whether the next 'bytes' input bytes, or all input up to the codes-th start code from here
// (and its first 4 bytes), can be read without the game's help (buffered, or still in IPU_TO's
// DMA): then no command that reads no further can starve. For natives.cpp's slice decoder;
// changes nothing.
bool input_ready(std::size_t bytes, int codes);
void stats();
void report();  // the last 30 s, for the log

}
