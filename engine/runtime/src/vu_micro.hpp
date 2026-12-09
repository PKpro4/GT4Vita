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
// `live` says which registers check_native compares (the VU state that later programs can read);
// null compares them all. VU1 memory, the kicks and the exit are always compared in full.
struct NativeLiveOut {
    std::uint32_t vf = 0xFFFFFFFFu;  // bit n: vf n
    std::uint16_t vi = 0xFFFFu;      // bit n: vi n
    bool acc = true, q = true, p = true, i = true, r = true, mac = true, status = true, clip = true, tpc = true;
};
void register_native_program(std::uint64_t key, void (*fn)(Vu0Regs &, std::uint8_t *), const NativeLiveOut *live = nullptr);
// Per-program counters (chunks, vertices, clip-path hits ...), printed in the "[vu] hand-written" line.
void register_native_stats(const char *name, const char *const *labels, const std::uint64_t *values, int count);
void print_native_stats();
// PS2_VU_DEBUG=1: a [vu-debug] line per change every 30 s (tried / taken / fell back by reason / bit-exact mismatches).
void register_debug(const char *name, const char *const *labels, const std::uint64_t *values, int count);
void print_debug();
bool debug_on();
// PS2_TRACKA_COUNTERS=1: per MSCAL entry calls / XGKICKs / GIF tags / qwords since the last line.
void print_entry_counters();
// Defined by the game (games/<game>/vu1_natives.cpp, linked into the executable); the runtime has an empty weak one.
void register_native_programs();
void memo_report();  // PS2_VU_MEMO: one [vu-memo] line
std::uint64_t native_calls();
std::uint64_t native_checks();
std::uint64_t native_mismatches();

}
