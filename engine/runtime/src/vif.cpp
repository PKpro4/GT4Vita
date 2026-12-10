#include "vif.hpp"
#include "ps2/platform.hpp"

#include "dmac.hpp"
#include "framecap.hpp"
#include "gs/gif.hpp"
#include "gs/queue.hpp"
#include "hw.hpp"
#include "vu_micro.hpp"

#include "ps2/state.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <cstring>
#include <vector>

namespace ps2::vif {

namespace {

struct Unit {
    std::uint32_t stat = 0, err = 0, mark = 0, cycle = 0, mode = 0, num = 0, mask = 0, code = 0;
    std::uint32_t itops = 0, base = 0, ofst = 0, tops = 0, itop = 0, top = 0;
    std::uint32_t row[4] = {}, col[4] = {};
    bool dbf = false, stalled = false;
    std::vector<std::uint32_t> pending;
};

Unit g_units[2];
Unit g_vu_side;
std::uint64_t g_commands[2][128];
std::uint8_t g_dry_run[16384];

bool on_vu_thread() { return gs::queue::role() == gs::queue::Role::Vu; }
bool shadow(int unit) { return unit == 1 && gs::queue::vu_active() && !on_vu_thread(); }
Unit &state(int unit) { return unit == 1 && on_vu_thread() ? g_vu_side : g_units[unit]; }

std::uint8_t *vu_data(int unit) { return unit ? g_vu1_mem : g_vu0_mem; }
std::uint32_t vu_qwords(int unit) { return unit ? 1024u : 256u; }

std::uint32_t element_bits(std::uint32_t vl) {
    switch (vl) {
    case 0: return 32;
    case 1: return 16;
    case 2: return 8;
    default: return 16;
    }
}

std::uint32_t unpack_words(std::uint32_t cmd, const Unit &u, std::uint32_t num) {
    const std::uint32_t vn = (cmd >> 26) & 3u, vl = (cmd >> 24) & 3u;
    const std::uint32_t cl = u.cycle & 0xFFu, wl = (u.cycle >> 8) & 0xFFu;
    std::uint32_t data = num;
    if (wl > cl && wl) data = (num / wl) * cl + std::min(num % wl, cl);
    const std::uint32_t bits = (vn == 3 && vl == 3) ? 16u : (vn + 1) * element_bits(vl);
    return (data * bits + 31) / 32;
}

void run_vu(int unit, std::uint32_t address) {
    Unit &u = state(unit);
    if (unit == 1) {
        u.top = u.tops;
        u.itop = u.itops;
        u.dbf = !u.dbf;
        u.tops = u.base + (u.dbf ? u.ofst : 0);
        if (shadow(unit)) return;
        vu::set_tops(1, u.top, u.itop);
    } else {
        u.itop = u.itops;
        vu::set_tops(0, 0, u.itop);
    }
    vu::run(unit, address);
}

template <std::uint32_t Bits, std::uint32_t Components, bool Usn>
void unpack_fast(std::uint8_t *mem, std::uint32_t mask, std::uint32_t addr, std::uint32_t wl, std::uint32_t skip, const std::uint8_t *bytes, std::uint32_t num) {
    if constexpr (Bits == 32 && Components == 4) {
        // V4-32 with no skipping (the common vertex upload): whole runs of quadwords at once.
        if (skip == 0) {
            std::uint32_t n = 0;
            while (n < num) {
                const std::uint32_t at = addr & mask;
                const std::uint32_t run = std::min(num - n, mask + 1 - at);
                std::memcpy(mem + at * 16, bytes + static_cast<std::size_t>(n) * 16, static_cast<std::size_t>(run) * 16);
                n += run;
                addr += run;
            }
            return;
        }
    }
    if (skip == 0) {
        // No skipping (wl == cl): runs up to the memory wrap with no per-quadword cycle/wrap bookkeeping, same conversion per element.
        std::uint32_t n = 0;
        while (n < num) {
            const std::uint32_t at = addr & mask;
            const std::uint32_t run = std::min(num - n, mask + 1 - at);
            std::uint8_t *dst = mem + static_cast<std::size_t>(at) * 16;
            const std::uint8_t *src = bytes + static_cast<std::size_t>(n) * Components * (Bits / 8);
            for (std::uint32_t i = 0; i < run; ++i, dst += 16, src += Components * (Bits / 8)) {
                std::uint32_t value[4];
                for (std::uint32_t j = 0; j < Components; ++j) {
                    if constexpr (Bits == 32) {
                        std::memcpy(&value[j], src + j * 4, 4);
                    } else if constexpr (Bits == 16) {
                        std::uint16_t h;
                        std::memcpy(&h, src + j * 2, 2);
                        value[j] = Usn ? h : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(h)));
                    } else {
                        value[j] = Usn ? src[j] : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(src[j])));
                    }
                }
                if constexpr (Components == 1) {
                    value[1] = value[2] = value[3] = value[0];
                } else if constexpr (Components == 2) {
                    value[2] = value[0];
                    value[3] = value[1];
                } else if constexpr (Components == 3) {
                    value[3] = 0;
                }
                std::memcpy(dst, value, 16);
            }
            n += run;
            addr += run;
        }
        return;
    }
    std::uint32_t cycle = 0;
    for (std::uint32_t n = 0; n < num; ++n) {
        std::uint32_t value[4];
        for (std::uint32_t j = 0; j < Components; ++j) {
            const std::size_t at = static_cast<std::size_t>(n) * Components + j;
            if constexpr (Bits == 32) {
                std::memcpy(&value[j], bytes + at * 4, 4);
            } else if constexpr (Bits == 16) {
                std::uint16_t h;
                std::memcpy(&h, bytes + at * 2, 2);
                value[j] = Usn ? h : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(h)));
            } else {
                value[j] = Usn ? bytes[at] : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(bytes[at])));
            }
        }
        if constexpr (Components == 1) {
            value[1] = value[2] = value[3] = value[0];
        } else if constexpr (Components == 2) {
            value[2] = value[0];
            value[3] = value[1];
        } else if constexpr (Components == 3) {
            value[3] = 0;
        }
        std::memcpy(mem + (addr & mask) * 16, value, 16);
        ++addr;
        if (++cycle >= wl) {
            addr += skip;
            cycle = 0;
        }
    }
}

using FastUnpack = void (*)(std::uint8_t *, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, const std::uint8_t *, std::uint32_t);

template <std::uint32_t Bits>
constexpr FastUnpack fast_pair(std::uint32_t components, bool usn) {
    switch (components) {
    case 1: return usn ? unpack_fast<Bits, 1, true> : unpack_fast<Bits, 1, false>;
    case 2: return usn ? unpack_fast<Bits, 2, true> : unpack_fast<Bits, 2, false>;
    case 3: return usn ? unpack_fast<Bits, 3, true> : unpack_fast<Bits, 3, false>;
    default: return usn ? unpack_fast<Bits, 4, true> : unpack_fast<Bits, 4, false>;
    }
}

constexpr FastUnpack kFastUnpack[4][4][2] = {
    {{fast_pair<32>(1, false), fast_pair<32>(1, true)}, {fast_pair<32>(2, false), fast_pair<32>(2, true)}, {fast_pair<32>(3, false), fast_pair<32>(3, true)}, {fast_pair<32>(4, false), fast_pair<32>(4, true)}},
    {{fast_pair<16>(1, false), fast_pair<16>(1, true)}, {fast_pair<16>(2, false), fast_pair<16>(2, true)}, {fast_pair<16>(3, false), fast_pair<16>(3, true)}, {fast_pair<16>(4, false), fast_pair<16>(4, true)}},
    {{fast_pair<8>(1, false), fast_pair<8>(1, true)}, {fast_pair<8>(2, false), fast_pair<8>(2, true)}, {fast_pair<8>(3, false), fast_pair<8>(3, true)}, {fast_pair<8>(4, false), fast_pair<8>(4, true)}},
    {{fast_pair<16>(1, false), fast_pair<16>(1, true)}, {fast_pair<16>(2, false), fast_pair<16>(2, true)}, {fast_pair<16>(3, false), fast_pair<16>(3, true)}, {fast_pair<16>(4, false), fast_pair<16>(4, true)}},
};

// PS2_FAST_UNPACK=0 switches the specialised slow-shape unpack (masked, mode 1/2 offset and accumulate, fill when wl > cl) off: the general loop
// below runs for them as before. native/tools/vifunpack compares both with a copy of the original on random commands.
int g_fast_unpack = -1;
bool fast_unpack() {
    if (g_fast_unpack < 0) {
        const char *e = std::getenv("PS2_FAST_UNPACK");
        g_fast_unpack = (e && e[0] == '0') ? 0 : 1;
        std::fprintf(stderr, "[vu] PS2_FAST_UNPACK %s\n", g_fast_unpack ? "on" : "off");
    }
    return g_fast_unpack != 0;
}

// Everything the plain fast path does not take, except V4-5: masked, mode 1 / 2, fill (wl > cl), any cl / wl. Same result as the general loop in
// unpack_inner (the mask is decoded once per call into per-cycle-row codes, the row register is read and written in place).
template <std::uint32_t Bits, std::uint32_t Components, bool Usn>
void unpack_slow(Unit &u, std::uint8_t *mem, std::uint32_t wrap_mask, std::uint32_t addr, std::uint32_t cl, std::uint32_t wl, bool masked, std::uint32_t mode,
                 const std::uint8_t *bytes, std::uint32_t num) {
    std::uint32_t mm[4], mf[4];
    for (std::uint32_t r = 0; r < 4; ++r) {
        mm[r] = masked ? (u.mask >> (r * 8)) & 0xFFu : 0u;
        mf[r] = mm[r] | (~(mm[r] | (mm[r] >> 1)) & 0x55u);  // fill: a field of 0 means "row"
    }
    const bool fillable = wl > cl;
    std::uint32_t cycle = 0, k = 0;
    for (std::uint32_t n = 0; n < num; ++n) {
        const bool fill = fillable && cycle >= cl;
        const std::uint32_t mrow = cycle < 3u ? cycle : 3u;
        std::uint32_t value[4] = {0, 0, 0, 0};
        if (!fill) {
            for (std::uint32_t j = 0; j < Components; ++j) {
                const std::size_t at = static_cast<std::size_t>(k) * Components + j;
                if constexpr (Bits == 32) {
                    std::memcpy(&value[j], bytes + at * 4, 4);
                } else if constexpr (Bits == 16) {
                    std::uint16_t h;
                    std::memcpy(&h, bytes + at * 2, 2);
                    value[j] = Usn ? h : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(h)));
                } else {
                    value[j] = Usn ? bytes[at] : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(bytes[at])));
                }
            }
            ++k;
            if constexpr (Components == 1) {
                value[1] = value[2] = value[3] = value[0];
            } else if constexpr (Components == 2) {
                value[2] = value[0];
                value[3] = value[1];
            }
        }
        std::uint8_t *q = mem + (addr & wrap_mask) * 16;
        const std::uint32_t x = fill ? mf[mrow] : mm[mrow];
        if (x == 0) {
            if (mode == 1) {
                std::uint32_t out[4] = {value[0] + u.row[0], value[1] + u.row[1], value[2] + u.row[2], value[3] + u.row[3]};
                std::memcpy(q, out, 16);
            } else if (mode == 2) {
                for (std::uint32_t j = 0; j < 4; ++j) u.row[j] += value[j];
                std::memcpy(q, u.row, 16);
            } else {
                std::memcpy(q, value, 16);  // modes 0 and 3: as is
            }
        } else {
            for (std::uint32_t j = 0; j < 4; ++j) {
                const std::uint32_t m = (x >> (j * 2)) & 3u;
                std::uint32_t out;
                if (m == 3) continue;
                if (m == 1) out = u.row[j];
                else if (m == 2) out = u.col[mrow];
                else if (mode == 1) out = value[j] + u.row[j];
                else if (mode == 2) { out = value[j] + u.row[j]; u.row[j] = out; }
                else out = value[j];
                std::memcpy(q + j * 4, &out, 4);
            }
        }
        ++addr;
        ++cycle;
        if (cl >= wl) {
            if (cycle >= wl) {
                addr += cl - wl;
                cycle = 0;
            }
        } else if (cycle >= wl) {
            cycle = 0;
        }
    }
}

using SlowUnpack = void (*)(Unit &, std::uint8_t *, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, bool, std::uint32_t, const std::uint8_t *, std::uint32_t);

template <std::uint32_t Bits>
constexpr SlowUnpack slow_pair(std::uint32_t components, bool usn) {
    switch (components) {
    case 1: return usn ? unpack_slow<Bits, 1, true> : unpack_slow<Bits, 1, false>;
    case 2: return usn ? unpack_slow<Bits, 2, true> : unpack_slow<Bits, 2, false>;
    case 3: return usn ? unpack_slow<Bits, 3, true> : unpack_slow<Bits, 3, false>;
    default: return usn ? unpack_slow<Bits, 4, true> : unpack_slow<Bits, 4, false>;
    }
}

constexpr SlowUnpack kSlowUnpack[4][4][2] = {
    {{slow_pair<32>(1, false), slow_pair<32>(1, true)}, {slow_pair<32>(2, false), slow_pair<32>(2, true)}, {slow_pair<32>(3, false), slow_pair<32>(3, true)}, {slow_pair<32>(4, false), slow_pair<32>(4, true)}},
    {{slow_pair<16>(1, false), slow_pair<16>(1, true)}, {slow_pair<16>(2, false), slow_pair<16>(2, true)}, {slow_pair<16>(3, false), slow_pair<16>(3, true)}, {slow_pair<16>(4, false), slow_pair<16>(4, true)}},
    {{slow_pair<8>(1, false), slow_pair<8>(1, true)}, {slow_pair<8>(2, false), slow_pair<8>(2, true)}, {slow_pair<8>(3, false), slow_pair<8>(3, true)}, {slow_pair<8>(4, false), slow_pair<8>(4, true)}},
    {{slow_pair<16>(1, false), slow_pair<16>(1, true)}, {slow_pair<16>(2, false), slow_pair<16>(2, true)}, {slow_pair<16>(3, false), slow_pair<16>(3, true)}, {slow_pair<16>(4, false), slow_pair<16>(4, true)}},
};

// Calls and quadwords by path: plain fast, mode 1/2 unmasked, masked, fill, general loop (V4-5, or everything not plain with the switch off).
enum UnpackPath { kUpPlain, kUpOffset, kUpMasked, kUpFill, kUpGeneral, kUpPaths };
const char *const kUpName[kUpPaths] = {"plain", "offset/accumulate", "masked", "fill", "general"};
std::uint64_t g_up_path_calls[kUpPaths], g_up_path_qw[kUpPaths], g_up_path_shown[2][kUpPaths];

// VU1 unpack statistics for the 30 s log line (unit 1 only, which runs on the VU thread): calls, quadwords through the fast path
// and through the general loop, and the time of every 64th call (clock reads cost on the Vita), scaled up when printed.
std::uint64_t g_up_calls, g_up_fast_qw, g_up_slow_qw, g_up_sampled_us, g_up_sampled_n;
std::uint64_t g_up_shown[5];

void unpack_inner(int unit, std::uint32_t cmd, const std::uint32_t *data);

void unpack(int unit, std::uint32_t cmd, const std::uint32_t *data) {
    if (unit != 1) return unpack_inner(unit, cmd, data);
    if ((++g_up_calls & 63u) != 0) return unpack_inner(unit, cmd, data);
    const std::uint64_t t0 = platform::clock_us();
    unpack_inner(unit, cmd, data);
    g_up_sampled_us += platform::clock_us() - t0;
    ++g_up_sampled_n;
}

void unpack_inner(int unit, std::uint32_t cmd, const std::uint32_t *data) {
    Unit &u = state(unit);
    const bool dry = shadow(unit);
    if (dry && u.mode != 2) {
        u.num = 0;
        return;
    }
    const std::uint32_t vn = (cmd >> 26) & 3u, vl = (cmd >> 24) & 3u;
    const bool masked = (cmd >> 28) & 1u;
    const bool usn = (cmd >> 14) & 1u;
    std::uint32_t num = (cmd >> 16) & 0xFFu;
    if (!num) num = 256;
    std::uint32_t addr = cmd & 0x3FFu;
    if (unit == 1 && ((cmd >> 15) & 1u)) addr += u.tops;
    const std::uint32_t cl = u.cycle & 0xFFu, wl = (u.cycle >> 8) & 0xFFu;
    const std::uint32_t components = vn + 1;
    const std::uint32_t bits = element_bits(vl);
    std::size_t bit_pos = 0;
    auto read_element = [&]() -> std::uint32_t {
        const std::size_t word = bit_pos / 32, shift = bit_pos % 32;
        std::uint32_t raw = data[word] >> shift;
        if (bits < 32) raw &= (1u << bits) - 1u;
        bit_pos += bits;
        if (bits == 16) return usn ? raw : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(raw)));
        if (bits == 8) return usn ? raw : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(raw)));
        return raw;
    };
    std::uint32_t cycle = 0;
    std::uint8_t *mem = dry ? g_dry_run : vu_data(unit);
    const std::uint32_t wrap = vu_qwords(unit);
    if (!masked && u.mode == 0 && !(wl > cl) && !(vn == 3 && vl == 3)) {
        if (unit == 1) g_up_fast_qw += num, ++g_up_path_calls[kUpPlain], g_up_path_qw[kUpPlain] += num;
        kFastUnpack[vl][vn][usn ? 1 : 0](mem, wrap - 1, addr, wl, cl - wl, reinterpret_cast<const std::uint8_t *>(data), num);
        u.num = 0;
        return;
    }
    if (unit == 1) g_up_slow_qw += num;
    if (!(vn == 3 && vl == 3) && fast_unpack()) {
        const std::uint32_t path = masked ? kUpMasked : wl > cl ? kUpFill : kUpOffset;
        if (unit == 1) ++g_up_path_calls[path], g_up_path_qw[path] += num;
        kSlowUnpack[vl][vn][usn ? 1 : 0](u, mem, wrap - 1, addr, cl, wl, masked, u.mode, reinterpret_cast<const std::uint8_t *>(data), num);
        u.num = 0;
        return;
    }
    if (unit == 1) ++g_up_path_calls[kUpGeneral], g_up_path_qw[kUpGeneral] += num;
    for (std::uint32_t n = 0; n < num; ++n) {
        const bool fill = wl > cl && cycle >= cl;
        std::uint32_t value[4] = {0, 0, 0, 0};
        if (!fill) {
            if (vn == 3 && vl == 3) {
                const std::uint32_t c = read_element() & 0xFFFFu;
                value[0] = (c & 0x1Fu) << 3;
                value[1] = ((c >> 5) & 0x1Fu) << 3;
                value[2] = ((c >> 10) & 0x1Fu) << 3;
                value[3] = ((c >> 15) & 1u) << 7;
            } else {
                for (std::uint32_t j = 0; j < components; ++j) value[j] = read_element();
                if (components == 1) value[1] = value[2] = value[3] = value[0];
                else if (components == 2) { value[2] = value[0]; value[3] = value[1]; }
            }
        }
        std::uint8_t *q = mem + (addr % wrap) * 16;
        const std::uint32_t mrow = std::min<std::uint32_t>(cycle, 3u);
        for (std::uint32_t j = 0; j < 4; ++j) {
            std::uint32_t m = masked ? (u.mask >> ((mrow * 4 + j) * 2)) & 3u : 0u;
            if (fill && m == 0) m = 1;
            std::uint32_t out;
            if (m == 3) continue;
            if (m == 1) out = u.row[j];
            else if (m == 2) out = u.col[mrow];
            else if (u.mode == 1) out = value[j] + u.row[j];
            else if (u.mode == 2) { out = value[j] + u.row[j]; u.row[j] = out; }
            else out = value[j];
            std::memcpy(q + j * 4, &out, 4);
        }
        ++addr;
        ++cycle;
        if (cl >= wl) {
            if (cycle >= wl) {
                addr += cl - wl;
                cycle = 0;
            }
        } else if (cycle >= wl) {
            cycle = 0;
        }
    }
    u.num = 0;
}

std::uint32_t data_words(const Unit &u, std::uint32_t cmd) {
    const std::uint32_t op = (cmd >> 24) & 0x7Fu;
    const std::uint32_t num = (cmd >> 16) & 0xFFu;
    switch (op) {
    case 0x20: return 1;
    case 0x30: case 0x31: return 4;
    case 0x4A: return (num ? num : 256u) * 2u;
    case 0x50: case 0x51: return ((cmd & 0xFFFFu) ? (cmd & 0xFFFFu) : 0x10000u) * 4u;
    default:
        if ((op & 0x60u) == 0x60u) return unpack_words(cmd, u, num ? num : 256u);
        return 0;
    }
}

void execute(int unit, std::uint32_t cmd, const std::uint32_t *data) {
    Unit &u = state(unit);
    const std::uint32_t op = (cmd >> 24) & 0x7Fu, imm = cmd & 0xFFFFu, num = (cmd >> 16) & 0xFFu;
    u.code = cmd;
    if (!on_vu_thread()) ++g_commands[unit][op];
    switch (op) {
    case 0x00: break;
    case 0x01: u.cycle = imm; break;
    case 0x02: u.ofst = imm & 0x3FFu; u.dbf = false; u.tops = u.base; break;
    case 0x03: u.base = imm & 0x3FFu; break;
    case 0x04: u.itops = imm & 0x3FFu; break;
    case 0x05: u.mode = imm & 3u; break;
    case 0x06: gif::set_path3_masked((imm >> 15) & 1u); break;
    case 0x07: u.mark = imm; break;
    case 0x10: case 0x11: case 0x13: break;
    case 0x14: case 0x15: run_vu(unit, imm * 8u); break;
    case 0x17: run_vu(unit, shadow(unit) ? 0u : vu::tpc(unit)); break;
    case 0x20: u.mask = data[0]; break;
    case 0x30: std::memcpy(u.row, data, 16); break;
    case 0x31: std::memcpy(u.col, data, 16); break;
    case 0x4A: {
        if (shadow(unit)) break;
        std::uint8_t *code = unit ? g_vu1_code : g_vu0_code;
        const std::uint32_t size = unit ? 16384u : 4096u;
        const std::uint32_t count = num ? num : 256u;
        bool changed = false;
        for (std::uint32_t i = 0; i < count; ++i) {
            std::uint8_t *at = code + ((imm * 8u + i * 8u) & (size - 1));
            if (std::memcmp(at, data + i * 2, 8) == 0) continue;
            std::memcpy(at, data + i * 2, 8);
            changed = true;
        }
        if (changed) vu::code_changed(unit);
        break;
    }
    case 0x50: case 0x51:
        if (shadow(unit)) gif::scan_signals(2, reinterpret_cast<const std::uint8_t *>(data), imm ? imm : 0x10000u);
        else gif::transfer(2, reinterpret_cast<const std::uint8_t *>(data), imm ? imm : 0x10000u);
        break;
    default:
        if ((op & 0x60u) == 0x60u) unpack(unit, cmd, data);
        else std::fprintf(stderr, "[vif%d] unknown command 0x%08X\n", unit, cmd);
        break;
    }
    if ((cmd & 0x80000000u) && !(u.err & 1u)) {
        u.stat |= 0xC00u;
        u.stalled = true;
        if (!on_vu_thread()) hw::intc_raise(4u + static_cast<unsigned>(unit));
    }
}

std::size_t run(int unit, const std::uint32_t *words, std::size_t count) {
    Unit &u = state(unit);
    std::size_t pos = 0;
    while (pos < count && !u.stalled) {
        const std::uint32_t cmd = words[pos];
        const std::size_t start = pos + 1;
        const std::uint32_t need = data_words(u, cmd);
        if (start + need > count) break;
        execute(unit, cmd, words + start);
        pos = start + need;
    }
    return pos;
}

void process(int unit) {
    Unit &u = state(unit);
    const std::size_t pos = run(unit, u.pending.data(), u.pending.size());
    u.pending.erase(u.pending.begin(), u.pending.begin() + static_cast<std::ptrdiff_t>(pos));
}

}

void reset() {
    for (Unit &u : g_units) u = Unit{};
}

void reset_vu_side() { g_vu_side = Unit{}; }

// Frame capture: with a VU1 thread VIF1 really runs in g_vu_side; a replay has one thread and runs g_units[1].
void adopt_vu_side() { g_units[1] = g_vu_side; }

void dump(int unit, std::uint32_t *out) {
    const Unit &u = unit == 1 && gs::queue::vu_active() ? g_vu_side : g_units[unit];
    const std::uint32_t head[16] = {u.stat, u.err, u.mark, u.cycle, u.mode, u.num, u.mask, u.code, u.itops, u.base, u.ofst, u.tops, u.itop, u.top, u.dbf, u.stalled};
    std::memcpy(out, head, sizeof head);
    std::memcpy(out + 16, u.row, 16);
    std::memcpy(out + 20, u.col, 16);
}

void unpack_report() {
    const std::uint64_t calls = g_up_calls - g_up_shown[0], fast = g_up_fast_qw - g_up_shown[1], slow = g_up_slow_qw - g_up_shown[2];
    const std::uint64_t us = g_up_sampled_us - g_up_shown[3], n = g_up_sampled_n - g_up_shown[4];
    std::fprintf(stderr, "[vu] VIF1 unpacks since last: %llu calls, %llu quadwords on the fast path, %llu on the general loop; sampled %.2f us a call, about %.0f ms in all\n",
                 static_cast<unsigned long long>(calls), static_cast<unsigned long long>(fast), static_cast<unsigned long long>(slow), n ? static_cast<double>(us) / static_cast<double>(n) : 0.0,
                 n ? static_cast<double>(us) / static_cast<double>(n) * static_cast<double>(calls) / 1e3 : 0.0);
    std::string paths;
    for (int i = 0; i < kUpPaths; ++i) {
        const std::uint64_t c = g_up_path_calls[i] - g_up_path_shown[0][i], q = g_up_path_qw[i] - g_up_path_shown[1][i];
        g_up_path_shown[0][i] = g_up_path_calls[i], g_up_path_shown[1][i] = g_up_path_qw[i];
        if (!c) continue;
        char part[80];
        std::snprintf(part, sizeof part, "%s%s %llu calls %llu qw", paths.empty() ? "" : ", ", kUpName[i], static_cast<unsigned long long>(c), static_cast<unsigned long long>(q));
        paths += part;
    }
    std::fprintf(stderr, "[vu] VIF1 unpack paths (PS2_FAST_UNPACK %s): %s\n", fast_unpack() ? "on" : "off", paths.c_str());
    g_up_shown[0] = g_up_calls, g_up_shown[1] = g_up_fast_qw, g_up_shown[2] = g_up_slow_qw, g_up_shown[3] = g_up_sampled_us, g_up_shown[4] = g_up_sampled_n;
}

void stats() {
    for (int u = 0; u < 2; ++u) {
        std::fprintf(stderr, "[vif%d]", u);
        for (int op = 0; op < 128; ++op)
            if (g_commands[u][op]) std::fprintf(stderr, " %02X:%llu", op, static_cast<unsigned long long>(g_commands[u][op]));
        std::fprintf(stderr, "\n");
    }
}

void transfer(int unit, const std::uint8_t *data, std::uint32_t qwc) {
    if (unit == 1 && framecap::on() && !shadow(unit)) framecap::vif1_data(data, qwc);
    if (shadow(unit)) gs::queue::vu().post(gs::queue::kVif1, qwc, 0, data, qwc * 16);
    Unit &u = state(unit);
    if (u.pending.empty() && !u.stalled) {
        const auto *words = reinterpret_cast<const std::uint32_t *>(data);
        const std::size_t count = static_cast<std::size_t>(qwc) * 4;
        const std::size_t pos = run(unit, words, count);
        if (pos < count) u.pending.assign(words + pos, words + count);
        return;
    }
    const std::size_t old = u.pending.size();
    u.pending.resize(old + static_cast<std::size_t>(qwc) * 4);
    std::memcpy(u.pending.data() + old, data, static_cast<std::size_t>(qwc) * 16);
    process(unit);
}

bool stalled(int unit) { return state(unit).stalled; }

std::uint32_t read(int unit, std::uint32_t reg) {
    const Unit &u = state(unit);
    switch (reg) {
    case 0x00: {
        std::uint32_t stat = u.stat | (u.dbf ? 0x80u : 0u);
        // With FDR set the FIFO runs from the GS, and a download keeps it as full as the
        // game drains it: sceGsExecStoreImage polls FQC before each qword it reads.
        if (unit == 1 && (u.stat & 0x800000u)) stat |= 16u << 24;
        return stat;
    }
    case 0x20: return u.err;
    case 0x30: return u.mark;
    case 0x40: return u.cycle;
    case 0x50: return u.mode;
    case 0x60: return u.num;
    case 0x70: return u.mask;
    case 0x80: return u.code;
    case 0x90: return u.itops;
    case 0xA0: return u.base;
    case 0xB0: return u.ofst;
    case 0xC0: return u.tops;
    case 0xD0: return u.itop;
    case 0xE0: return u.top;
    default:
        if (reg >= 0x100 && reg < 0x140) return u.row[(reg - 0x100) >> 4];
        if (reg >= 0x140 && reg < 0x180) return u.col[(reg - 0x140) >> 4];
        return 0;
    }
}

void write(int unit, std::uint32_t reg, std::uint32_t value) {
    if (unit == 1 && framecap::on() && !shadow(unit)) framecap::vif1_write(reg, value);
    if (shadow(unit)) gs::queue::vu().post(gs::queue::kVif1Write, reg, value, nullptr, 0);
    Unit &u = state(unit);
    switch (reg) {
    case 0x00:
        if (unit == 1) u.stat = (u.stat & ~0x800000u) | (value & 0x800000u);
        break;
    case 0x10:
        if (value & 1u) {
            // A reset leaves the filling registers alone, as in PCSX2: Downhill
            // Domination sets ROW once and resets the VIF before every frame.
            Unit fresh{};
            std::memcpy(fresh.row, u.row, sizeof fresh.row);
            std::memcpy(fresh.col, u.col, sizeof fresh.col);
            u = fresh;
        }
        if (value & 8u) {
            u.stat &= ~0x3F00u;
            if (u.stalled) {
                u.stalled = false;
                process(unit);
                if (!u.stalled && !on_vu_thread()) dmac::resume(unit);
            }
        }
        break;
    case 0x20: u.err = value; break;
    case 0x30: u.mark = value; break;
    default:
        if (reg >= 0x100 && reg < 0x140) u.row[(reg - 0x100) >> 4] = value;
        else if (reg >= 0x140 && reg < 0x180) u.col[(reg - 0x140) >> 4] = value;
        break;
    }
}

}

namespace ps2::vif {

void state(ps2::state::Stream &s) {
    s.tag("vif");
    for (Unit *u : {&g_units[0], &g_units[1], &g_vu_side}) {
        s.pod(u->stat);
        s.pod(u->err);
        s.pod(u->mark);
        s.pod(u->cycle);
        s.pod(u->mode);
        s.pod(u->num);
        s.pod(u->mask);
        s.pod(u->code);
        s.pod(u->itops);
        s.pod(u->base);
        s.pod(u->ofst);
        s.pod(u->tops);
        s.pod(u->itop);
        s.pod(u->top);
        s.pod(u->row);
        s.pod(u->col);
        s.pod(u->dbf);
        s.pod(u->stalled);
        s.vec(u->pending);
    }
}

}
