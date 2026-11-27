#pragma once

#include "ps2/cpu.hpp"

#include <cstdint>

namespace ps2::state {
class Stream;
}

namespace ps2::vu {

void state(ps2::state::Stream &s);

void reset();
void run(int unit, std::uint32_t address);
std::uint32_t tpc(int unit);
void set_tops(int unit, std::uint32_t top, std::uint32_t itop);
void code_changed(int unit);
Vu0Regs &regs(int unit);
std::uint64_t interpreted_calls();
// Hand-written VU1 programs (vu1_natives.cpp) and their checks against the translated ones.
void register_native_program(std::uint64_t key, void (*fn)(Vu0Regs &, std::uint8_t *));
std::uint64_t native_calls();
std::uint64_t native_checks();
std::uint64_t native_mismatches();

}
