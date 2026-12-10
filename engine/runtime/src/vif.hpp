#pragma once

#include <cstdint>

namespace ps2::state {
class Stream;
}

namespace ps2::vif {

void state(ps2::state::Stream &s);

void reset();
void reset_vu_side();
void adopt_vu_side();
// Frame capture: 24 words: stat err mark cycle mode num mask code itops base ofst tops itop top dbf stalled, row[4], col[4]
void dump(int unit, std::uint32_t *out);
void stats();
void unpack_report();
void transfer(int unit, const std::uint8_t *data, std::uint32_t qwc);
bool stalled(int unit);
std::uint32_t read(int unit, std::uint32_t reg);
void write(int unit, std::uint32_t reg, std::uint32_t value);

}
