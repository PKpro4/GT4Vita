#pragma once

#include <string>

namespace ps2 {

// What each thread (emulation, VU, render) waits on right now, for reporting a stalled game.
// Kept out of system.hpp, which the translated game code includes.
std::string thread_waits();

}
