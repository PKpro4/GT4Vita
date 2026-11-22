#pragma once

#include <cstddef>
#include <cstdint>

namespace ps2::state {
class Stream;
}

namespace ps2::dmac {

void state(ps2::state::Stream &s);

void reset();
void stats();
bool owns(std::uint32_t a);
std::uint32_t read(std::uint32_t a);
void write(std::uint32_t a, std::uint32_t v);
void resume(int ch);
bool ipu_pull(std::uint8_t *qword);
// The bytes IPU_TO could still deliver without the game's help (the current transfer and the
// chain after it, up to its end), at most max of them copied to out; changes nothing.
std::size_t ipu_peek(std::uint8_t *out, std::size_t max);
bool ipu_push(const std::uint8_t *qword);
// Up to `qwords` quadwords for fromIPU at once (what ipu_push does one at a time): how many it took.
std::size_t ipu_push_many(const std::uint8_t *data, std::size_t qwords);

}
