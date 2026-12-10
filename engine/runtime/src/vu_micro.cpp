#include "vu_micro.hpp"
#include "render/render.hpp"

#include "framecap.hpp"
#include "gs/gif.hpp"
#include "gs/queue.hpp"
#include "vu_jit_web.hpp"
#include "hw.hpp"
#include "ps2/fpu.hpp"
#include "ps2/system.hpp"
#include "ps2/platform.hpp"
#include "ps2/vu.hpp"
#include "ps2/vu_ops.hpp"

#include "ps2/state.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace ps2::vu {

namespace {

struct Unit {
    int n;
    Vu0Regs *regs;
    std::uint8_t *code;
    std::uint8_t *data;
    std::uint32_t code_mask;
    std::uint32_t data_qwords;
    std::uint32_t tpc;
    vuops::FlagPipe *pipe = nullptr;
    // What a branch reads of the integer registers: the values from before the
    // previous instruction when that one wrote them (see BranchView).
    const std::uint16_t *branch_vi = nullptr;
    // FSSET waits for the upper instruction of its pair: the sticky flags it
    // sets replace those of the status that instruction writes (MGS3 clears
    // them next to an OPMSUB before testing its collision triangles)
    std::int32_t fsset = -1;
};

Vu0Regs g_vu1;
std::uint32_t g_generation[2] = {1, 1};
// Per unit: with the VU thread of the window and web builds, VIF0 starts VU0
// programs (setting TOP to 0) while a VU1 program runs, and one shared value
// let VU1 read VU0's TOP mid-program (MGS2 then drew from the wrong buffer)
std::uint32_t g_top[2] = {}, g_itop[2] = {};

struct QDelay {
    std::uint32_t generation = 0, value = 0;
};

QDelay g_q_delay[2][2048], g_q_kind[2][2048], g_stall[2][2048];

void read_q(const Unit &u, vuops::FlagPipe &pipe, Vu0Regs &r, std::uint32_t pc, std::uint32_t hi) {
    if (!pipe.q_pending || !reads_q(hi)) return;
    const int n = u.code == g_vu1_code ? 1 : 0;
    QDelay &d = g_q_kind[n][(pc & u.code_mask) >> 3];
    if (d.generation != g_generation[n]) {
        d.generation = g_generation[n];
        d.value = q_read_kind(u.code, u.code_mask, pc);
    }
    if (d.value == kQNew) pipe.flush_q(r);
    else if (d.value == kQDynamic) pipe.sync_q(r);
}

std::uint32_t q_delay_of(const Unit &u, std::uint32_t pc, std::uint32_t latency) {
    const int n = u.code == g_vu1_code ? 1 : 0;
    QDelay &d = g_q_delay[n][(pc & u.code_mask) >> 3];
    if (d.generation != g_generation[n]) {
        d.generation = g_generation[n];
        d.value = q_delay(u.code, u.code_mask, pc, latency);
    }
    return d.value;
}

std::uint32_t stall_of(const Unit &u, std::uint32_t pc) {
    QDelay &d = g_stall[u.n][(pc & u.code_mask) >> 3];
    if (d.generation != g_generation[u.n]) {
        d.generation = g_generation[u.n];
        d.value = stall(u.code, u.code_mask, pc);
    }
    return d.value;
}

std::uint64_t g_reported = 0;
bool g_reference_dry = false;

Unit unit_of(int n) {
    if (n == 0) return Unit{0, &g_cpu.vu0, g_vu0_code, g_vu0_mem, 4095u, 256u, g_cpu.vu0.tpc};
    return Unit{1, &g_vu1, g_vu1_code, g_vu1_mem, 16383u, 1024u, g_vu1.tpc};
}

struct UpperOut {
    int target = -1;
    Reg128 value{};
    unsigned dest = 0;
    bool flags = false;
    bool has_clip = false;
    std::uint32_t clip = 0;
};

constexpr int kAcc = 32;

std::uint32_t mac_flags(const Reg128 &v, unsigned dest) {
    std::uint32_t mac = 0;
    for (int i = 0; i < 4; ++i) {
        if (!(dest & (8u >> i))) continue;
        const std::uint32_t bit = 3u - static_cast<std::uint32_t>(i);
        const std::uint32_t x = v.w[i];
        if (!(x & 0x7F800000u)) mac |= 1u << bit;
        if (x & 0x80000000u) mac |= 1u << (bit + 4);
        if ((x & 0x7FFFFFFFu) == 0x7FFFFFFFu) mac |= 1u << (bit + 12);
    }
    return mac;
}

void set_flags(Vu0Regs &r, const Reg128 &v, unsigned dest) {
    const std::uint32_t mac = mac_flags(v, dest);
    r.mac = mac;
    std::uint32_t status = r.status & 0xFF0u;
    if (mac & 0x000Fu) status |= 0x1u;
    if (mac & 0x00F0u) status |= 0x2u;
    if (mac & 0x0F00u) status |= 0x4u;
    if (mac & 0xF000u) status |= 0x8u;
    status |= (status & 0xFu) << 6;
    r.status = (status & ~0x30u) | (r.status & 0x30u);
}

template <typename F>
UpperOut lanes(int target, unsigned dest, bool flags, F f) {
    UpperOut o;
    o.target = target;
    o.dest = dest;
    o.flags = flags;
    for (int i = 0; i < 4; ++i)
        if (dest & (8u >> i)) o.value.w[i] = f(i);
    return o;
}

UpperOut upper(Vu0Regs &r, std::uint32_t w) {
    const unsigned dest = (w >> 21) & 15u, ft = (w >> 16) & 31u, fs = (w >> 11) & 31u, fd = (w >> 6) & 31u, bc = w & 3u;
    const Reg128 s = r.vf[fs], t = r.vf[ft], acc = r.acc;
    const std::uint32_t b = t.w[bc];
    const unsigned funct = w & 63u;
    if (funct < 0x3C) {
        switch (funct) {
        case 0x00: case 0x01: case 0x02: case 0x03: return lanes(fd, dest, true, [&](int i) { return fp::add(s.w[i], b); });
        case 0x04: case 0x05: case 0x06: case 0x07: return lanes(fd, dest, true, [&](int i) { return fp::sub(s.w[i], b); });
        case 0x08: case 0x09: case 0x0A: case 0x0B: return lanes(fd, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], b)); });
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: return lanes(fd, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], b)); });
        case 0x10: case 0x11: case 0x12: case 0x13: return lanes(fd, dest, false, [&](int i) { return fp::max(s.w[i], b); });
        case 0x14: case 0x15: case 0x16: case 0x17: return lanes(fd, dest, false, [&](int i) { return fp::min(s.w[i], b); });
        case 0x18: case 0x19: case 0x1A: case 0x1B: return lanes(fd, dest, true, [&](int i) { return fp::mul(s.w[i], b); });
        case 0x1C: return lanes(fd, dest, true, [&](int i) { return fp::mul(s.w[i], r.q); });
        case 0x1D: return lanes(fd, dest, false, [&](int i) { return fp::max(s.w[i], r.i); });
        case 0x1E: return lanes(fd, dest, true, [&](int i) { return fp::mul(s.w[i], r.i); });
        case 0x1F: return lanes(fd, dest, false, [&](int i) { return fp::min(s.w[i], r.i); });
        case 0x20: return lanes(fd, dest, true, [&](int i) { return fp::add(s.w[i], r.q); });
        case 0x21: return lanes(fd, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], r.q)); });
        case 0x22: return lanes(fd, dest, true, [&](int i) { return fp::add(s.w[i], r.i); });
        case 0x23: return lanes(fd, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], r.i)); });
        case 0x24: return lanes(fd, dest, true, [&](int i) { return fp::sub(s.w[i], r.q); });
        case 0x25: return lanes(fd, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], r.q)); });
        case 0x26: return lanes(fd, dest, true, [&](int i) { return fp::sub(s.w[i], r.i); });
        case 0x27: return lanes(fd, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], r.i)); });
        case 0x28: return lanes(fd, dest, true, [&](int i) { return fp::add(s.w[i], t.w[i]); });
        case 0x29: return lanes(fd, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], t.w[i])); });
        case 0x2A: return lanes(fd, dest, true, [&](int i) { return fp::mul(s.w[i], t.w[i]); });
        case 0x2B: return lanes(fd, dest, false, [&](int i) { return fp::max(s.w[i], t.w[i]); });
        case 0x2C: return lanes(fd, dest, true, [&](int i) { return fp::sub(s.w[i], t.w[i]); });
        case 0x2D: return lanes(fd, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], t.w[i])); });
        case 0x2E: {
            UpperOut o;
            o.target = static_cast<int>(fd);
            o.dest = 0xEu;
            o.flags = true;
            o.value.w[0] = fp::sub(acc.w[0], fp::mul(s.w[1], t.w[2]));
            o.value.w[1] = fp::sub(acc.w[1], fp::mul(s.w[2], t.w[0]));
            o.value.w[2] = fp::sub(acc.w[2], fp::mul(s.w[0], t.w[1]));
            return o;
        }
        case 0x2F: return lanes(fd, dest, false, [&](int i) { return fp::min(s.w[i], t.w[i]); });
        default: return UpperOut{};
        }
    }
    const unsigned index = ((w >> 6) & 31u) * 4u + (funct & 3u);
    switch (index) {
    case 0x00: case 0x01: case 0x02: case 0x03: return lanes(kAcc, dest, true, [&](int i) { return fp::add(s.w[i], b); });
    case 0x04: case 0x05: case 0x06: case 0x07: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(s.w[i], b); });
    case 0x08: case 0x09: case 0x0A: case 0x0B: return lanes(kAcc, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], b)); });
    case 0x0C: case 0x0D: case 0x0E: case 0x0F: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], b)); });
    case 0x10: case 0x11: case 0x12: case 0x13: {
        static const int kFrac[4] = {0, 4, 12, 15};
        return lanes(ft, dest, false, [&](int i) { return fp::from_fixed(s.sw[i], kFrac[index & 3u]); });
    }
    case 0x14: case 0x15: case 0x16: case 0x17: {
        static const int kFrac[4] = {0, 4, 12, 15};
        return lanes(ft, dest, false, [&](int i) { return fp::to_fixed(s.w[i], kFrac[index & 3u]); });
    }
    case 0x18: case 0x19: case 0x1A: case 0x1B: return lanes(kAcc, dest, true, [&](int i) { return fp::mul(s.w[i], b); });
    case 0x1C: return lanes(kAcc, dest, true, [&](int i) { return fp::mul(s.w[i], r.q); });
    case 0x1D: return lanes(ft, dest, false, [&](int i) { return s.w[i] & fp::kAbs; });
    case 0x1E: return lanes(kAcc, dest, true, [&](int i) { return fp::mul(s.w[i], r.i); });
    case 0x1F: {
        UpperOut o;
        o.has_clip = true;
        o.clip = vuops::clip_value(r, s, t.w[3]);
        return o;
    }
    case 0x20: return lanes(kAcc, dest, true, [&](int i) { return fp::add(s.w[i], r.q); });
    case 0x21: return lanes(kAcc, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], r.q)); });
    case 0x22: return lanes(kAcc, dest, true, [&](int i) { return fp::add(s.w[i], r.i); });
    case 0x23: return lanes(kAcc, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], r.i)); });
    case 0x24: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(s.w[i], r.q); });
    case 0x25: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], r.q)); });
    case 0x26: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(s.w[i], r.i); });
    case 0x27: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], r.i)); });
    case 0x28: return lanes(kAcc, dest, true, [&](int i) { return fp::add(s.w[i], t.w[i]); });
    case 0x29: return lanes(kAcc, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], t.w[i])); });
    case 0x2A: return lanes(kAcc, dest, true, [&](int i) { return fp::mul(s.w[i], t.w[i]); });
    case 0x2C: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(s.w[i], t.w[i]); });
    case 0x2D: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], t.w[i])); });
    case 0x2E: {
        UpperOut o;
        o.target = kAcc;
        o.dest = 0xEu;
        o.flags = true;
        o.value.w[0] = fp::mul(s.w[1], t.w[2]);
        o.value.w[1] = fp::mul(s.w[2], t.w[0]);
        o.value.w[2] = fp::mul(s.w[0], t.w[1]);
        return o;
    }
    default: return UpperOut{};
    }
}

enum UpperKind : std::uint8_t { kNop, kAdd, kSub, kMadd, kMsub, kMax, kMin, kMul, kAbs, kFtoi, kItof, kClip, kOpmula, kOpmsub };
enum UpperSource : std::uint8_t { kVec, kBc, kQ, kI };

struct Decoded {
    std::uint32_t lo = 0, hi = 0;
    bool valid = false;
    UpperKind kind = kNop;
    UpperSource source = kVec;
    std::uint8_t target = 0, dest = 0, fs = 0, ft = 0, bc = 0, frac = 0;
    bool flags = false;
};

Decoded g_decoded[2][2048];
bool g_flags_used[2] = {true, true};
bool g_scan[2] = {true, true};

Decoded decode_upper(std::uint32_t lo, std::uint32_t hi) {
    Decoded d;
    d.lo = lo;
    d.hi = hi;
    d.valid = true;
    d.dest = static_cast<std::uint8_t>((hi >> 21) & 15u);
    d.ft = static_cast<std::uint8_t>((hi >> 16) & 31u);
    d.fs = static_cast<std::uint8_t>((hi >> 11) & 31u);
    d.bc = static_cast<std::uint8_t>(hi & 3u);
    const std::uint8_t fd = static_cast<std::uint8_t>((hi >> 6) & 31u);
    const unsigned funct = hi & 63u;
    const auto set = [&](UpperKind k, UpperSource src, int target, bool flags) {
        d.kind = k;
        d.source = src;
        d.target = static_cast<std::uint8_t>(target);
        d.flags = flags;
    };
    if (funct < 0x3C) {
        switch (funct) {
        case 0x00: case 0x01: case 0x02: case 0x03: set(kAdd, kBc, fd, true); break;
        case 0x04: case 0x05: case 0x06: case 0x07: set(kSub, kBc, fd, true); break;
        case 0x08: case 0x09: case 0x0A: case 0x0B: set(kMadd, kBc, fd, true); break;
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: set(kMsub, kBc, fd, true); break;
        case 0x10: case 0x11: case 0x12: case 0x13: set(kMax, kBc, fd, false); break;
        case 0x14: case 0x15: case 0x16: case 0x17: set(kMin, kBc, fd, false); break;
        case 0x18: case 0x19: case 0x1A: case 0x1B: set(kMul, kBc, fd, true); break;
        case 0x1C: set(kMul, kQ, fd, true); break;
        case 0x1D: set(kMax, kI, fd, false); break;
        case 0x1E: set(kMul, kI, fd, true); break;
        case 0x1F: set(kMin, kI, fd, false); break;
        case 0x20: set(kAdd, kQ, fd, true); break;
        case 0x21: set(kMadd, kQ, fd, true); break;
        case 0x22: set(kAdd, kI, fd, true); break;
        case 0x23: set(kMadd, kI, fd, true); break;
        case 0x24: set(kSub, kQ, fd, true); break;
        case 0x25: set(kMsub, kQ, fd, true); break;
        case 0x26: set(kSub, kI, fd, true); break;
        case 0x27: set(kMsub, kI, fd, true); break;
        case 0x28: set(kAdd, kVec, fd, true); break;
        case 0x29: set(kMadd, kVec, fd, true); break;
        case 0x2A: set(kMul, kVec, fd, true); break;
        case 0x2B: set(kMax, kVec, fd, false); break;
        case 0x2C: set(kSub, kVec, fd, true); break;
        case 0x2D: set(kMsub, kVec, fd, true); break;
        case 0x2E: set(kOpmsub, kVec, fd, true); d.dest = 0xE; break;
        case 0x2F: set(kMin, kVec, fd, false); break;
        default: break;
        }
        return d;
    }
    static const std::uint8_t kFrac[4] = {0, 4, 12, 15};
    const unsigned index = ((hi >> 6) & 31u) * 4u + (funct & 3u);
    switch (index) {
    case 0x00: case 0x01: case 0x02: case 0x03: set(kAdd, kBc, kAcc, true); break;
    case 0x04: case 0x05: case 0x06: case 0x07: set(kSub, kBc, kAcc, true); break;
    case 0x08: case 0x09: case 0x0A: case 0x0B: set(kMadd, kBc, kAcc, true); break;
    case 0x0C: case 0x0D: case 0x0E: case 0x0F: set(kMsub, kBc, kAcc, true); break;
    case 0x10: case 0x11: case 0x12: case 0x13: set(kItof, kVec, d.ft, false); d.frac = kFrac[index & 3u]; break;
    case 0x14: case 0x15: case 0x16: case 0x17: set(kFtoi, kVec, d.ft, false); d.frac = kFrac[index & 3u]; break;
    case 0x18: case 0x19: case 0x1A: case 0x1B: set(kMul, kBc, kAcc, true); break;
    case 0x1C: set(kMul, kQ, kAcc, true); break;
    case 0x1D: set(kAbs, kVec, d.ft, false); break;
    case 0x1E: set(kMul, kI, kAcc, true); break;
    case 0x1F: set(kClip, kVec, 0, false); break;
    case 0x20: set(kAdd, kQ, kAcc, true); break;
    case 0x21: set(kMadd, kQ, kAcc, true); break;
    case 0x22: set(kAdd, kI, kAcc, true); break;
    case 0x23: set(kMadd, kI, kAcc, true); break;
    case 0x24: set(kSub, kQ, kAcc, true); break;
    case 0x25: set(kMsub, kQ, kAcc, true); break;
    case 0x26: set(kSub, kI, kAcc, true); break;
    case 0x27: set(kMsub, kI, kAcc, true); break;
    case 0x28: set(kAdd, kVec, kAcc, true); break;
    case 0x29: set(kMadd, kVec, kAcc, true); break;
    case 0x2A: set(kMul, kVec, kAcc, true); break;
    case 0x2C: set(kSub, kVec, kAcc, true); break;
    case 0x2D: set(kMsub, kVec, kAcc, true); break;
    case 0x2E: set(kOpmula, kVec, kAcc, true); d.dest = 0xE; break;
    default: break;
    }
    return d;
}

float fin(std::uint32_t x) {
    const std::uint32_t e = x & 0x7F800000u;
    if (!e) x &= 0x80000000u;
    else if (e == 0x7F800000u) x = (x & 0x80000000u) | 0x7F7FFFFFu;
    float f;
    std::memcpy(&f, &x, 4);
    return f;
}

std::uint32_t fout(float f) {
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    const std::uint32_t e = x & 0x7F800000u;
    if (!e) return x & 0x80000000u;
    if (e == 0x7F800000u) return (x & 0x80000000u) | 0x7F7FFFFFu;
    return x;
}

float norm(float f) { return fin(fout(f)); }

void fast_upper(Vu0Regs &r, const Decoded &d, UpperOut &o) {
    o.target = -1;
    o.has_clip = false;
    if (d.kind == kNop) return;
    const Reg128 &s = r.vf[d.fs], &t = r.vf[d.ft];
    if (d.kind == kClip) {
        o.has_clip = true;
        o.clip = vuops::clip_value(r, s, t.w[3]);
        return;
    }
    o.target = d.target;
    o.dest = d.dest;
    o.flags = d.flags;
    switch (d.kind) {
    case kAbs:
        for (int i = 0; i < 4; ++i) o.value.w[i] = s.w[i] & fp::kAbs;
        return;
    case kFtoi:
        for (int i = 0; i < 4; ++i) if (d.dest & (8u >> i)) o.value.w[i] = fp::to_fixed(s.w[i], d.frac);
        return;
    case kItof:
        for (int i = 0; i < 4; ++i) if (d.dest & (8u >> i)) o.value.w[i] = fp::from_fixed(s.sw[i], d.frac);
        return;
    case kOpmula:
        o.value.w[0] = fout(norm(fin(s.w[1]) * fin(t.w[2])));
        o.value.w[1] = fout(norm(fin(s.w[2]) * fin(t.w[0])));
        o.value.w[2] = fout(norm(fin(s.w[0]) * fin(t.w[1])));
        return;
    case kOpmsub:
        o.value.w[0] = fout(fin(r.acc.w[0]) - norm(fin(s.w[1]) * fin(t.w[2])));
        o.value.w[1] = fout(fin(r.acc.w[1]) - norm(fin(s.w[2]) * fin(t.w[0])));
        o.value.w[2] = fout(fin(r.acc.w[2]) - norm(fin(s.w[0]) * fin(t.w[1])));
        return;
    default: break;
    }
    std::uint32_t b[4];
    switch (d.source) {
    case kVec: for (int i = 0; i < 4; ++i) b[i] = t.w[i]; break;
    case kBc: for (int i = 0; i < 4; ++i) b[i] = t.w[d.bc]; break;
    case kQ: for (int i = 0; i < 4; ++i) b[i] = r.q; break;
    case kI: for (int i = 0; i < 4; ++i) b[i] = r.i; break;
    }
    switch (d.kind) {
    case kAdd: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(fin(s.w[i]) + fin(b[i])); break;
    case kSub: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(fin(s.w[i]) - fin(b[i])); break;
    case kMul: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(fin(s.w[i]) * fin(b[i])); break;
    case kMadd: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(fin(r.acc.w[i]) + norm(fin(s.w[i]) * fin(b[i]))); break;
    case kMsub: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(fin(r.acc.w[i]) - norm(fin(s.w[i]) * fin(b[i]))); break;
    case kMax: for (int i = 0; i < 4; ++i) o.value.w[i] = fp::max(s.w[i], b[i]); break;
    case kMin: for (int i = 0; i < 4; ++i) o.value.w[i] = fp::min(s.w[i], b[i]); break;
    default: break;
    }
}

void scan_flags(int unit, const std::uint8_t *code, std::uint32_t size) {
    bool used = false;
    for (std::uint32_t pc = 0; pc < size && !used; pc += 8) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, code + pc, 4);
        std::memcpy(&hi, code + pc + 4, 4);
        if (hi & 0x80000000u) continue;
        switch (lo >> 25) {
        case 0x14: case 0x15: case 0x16: case 0x17: case 0x18: case 0x1A: case 0x1B: used = true; break;
        default: break;
        }
    }
    g_flags_used[unit] = used;
    g_scan[unit] = false;
}

void commit(Vu0Regs &r, const UpperOut &o) {
    if (o.target < 0) return;
    if (o.target > 0) {
        Reg128 &dst = o.target == kAcc ? r.acc : r.vf[o.target];
        for (int i = 0; i < 4; ++i)
            if (o.dest & (8u >> i)) dst.w[i] = o.value.w[i];
    }
    if (o.flags) set_flags(r, o.value, o.dest);
}

std::uint8_t *qword(Unit &u, std::uint32_t index) {
    return u.data + (index & (u.data_qwords - 1)) * 16;
}

void store_vi(Vu0Regs &r, unsigned index, std::uint32_t value) {
    if (index) r.vi[index] = static_cast<std::uint16_t>(value);
}

std::uint32_t f2u(float f) {
    std::uint32_t v;
    std::memcpy(&v, &f, 4);
    return v;
}

float u2f(std::uint32_t v) {
    if (!(v & 0x7F800000u)) v &= 0x80000000u;
    if ((v & 0x7F800000u) == 0x7F800000u) v = (v & 0x80000000u) | 0x7F7FFFFFu;
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

// Track A step 1 (docs/NEXT_TASK.md): per MSCAL entry, what the program sent to the GS. Only counted with
// PS2_TRACKA_COUNTERS=1 (default off); printed with the "[vu] VU1 programs" line.
struct EntryCount {
    std::atomic<std::uint64_t> calls{0}, kicks{0}, tags{0}, qwords{0};
};
EntryCount g_entry_count[2048];
std::uint32_t g_cur_entry = 0;  // VU1 thread only
bool tracka_counters() {
    static const bool on = [] {
        const char *v = std::getenv("PS2_TRACKA_COUNTERS");
        const bool b = v && *v && *v != '0';
        if (b) std::fprintf(stderr, "[tracka] PS2_TRACKA_COUNTERS=1: per-entry GS packet counters on\n");
        return b;
    }();
    return on;
}
void note_entry_call(std::uint32_t pc) {
    g_cur_entry = (pc & 16383u) >> 3;
    if (tracka_counters()) g_entry_count[g_cur_entry].calls.fetch_add(1, std::memory_order_relaxed);
}

// PS2_VU_MEMO recording: the buffers a program kicks (VU1 thread only)
std::vector<std::vector<std::uint8_t>> *g_kick_record = nullptr;

void xgkick(Unit &u, std::uint32_t address) {
    if (g_reference_dry) return;
    std::uint8_t buffer[16 * 1024 + 16];
    std::uint32_t q = address & (u.data_qwords - 1), count = 0, ntags = 0;
    bool done = false;
    while (!done && count < u.data_qwords) {
        Reg128 tag;
        std::memcpy(&tag, qword(u, q), 16);
        std::memcpy(buffer + count * 16, &tag, 16);
        ++q;
        ++count;
        ++ntags;
        const std::uint32_t nloop = static_cast<std::uint32_t>(tag.d[0]) & 0x7FFFu;
        const bool eop = (tag.d[0] >> 15) & 1u;
        const std::uint32_t flg = static_cast<std::uint32_t>(tag.d[0] >> 58) & 3u;
        std::uint32_t nreg = static_cast<std::uint32_t>(tag.d[0] >> 60) & 0xFu;
        if (!nreg) nreg = 16;
        std::uint32_t body = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        for (std::uint32_t i = 0; i < body && count < u.data_qwords; ++i, ++q, ++count)
            std::memcpy(buffer + count * 16, qword(u, q), 16);
        done = eop;
    }
    if (tracka_counters()) {
        EntryCount &e = g_entry_count[g_cur_entry];
        e.kicks.fetch_add(1, std::memory_order_relaxed);
        e.tags.fetch_add(ntags, std::memory_order_relaxed);
        e.qwords.fetch_add(count, std::memory_order_relaxed);
    }
    if (g_kick_record) g_kick_record->emplace_back(buffer, buffer + static_cast<std::size_t>(count) * 16);
    const VuDoing doing("XGKICK packets (VU1 to GS)");
    gif::transfer(1, buffer, count);
}

// A VU branch that reads an integer register the instruction right before it
// wrote sees the value from before that write: the integer pipeline commits
// after the branch unit reads, and compiled game code counts on it (a loop
// that decrements its counter just before testing it runs one pass more). A
// flag reading instruction (FMAND, FCAND...) writing the register does not
// delay it. PCSX2 calls this the branch VI delay.
struct BranchView {
    std::uint16_t before[16] = {};
    bool live = false;

    // Before an instruction runs: what its branch, if it is one, reads.
    void arm(Unit &u) const { u.branch_vi = live ? before : nullptr; }
    // Keep the registers as they are before this instruction for the next one.
    void snapshot(const Vu0Regs &r, std::uint16_t (&now)[16]) const { std::memcpy(now, r.vi, sizeof now); }
    void commit(const std::uint16_t (&was)[16], std::uint32_t lo, bool lower_ran) {
        std::memcpy(before, was, sizeof before);
        live = lower_ran && !branch_delay_exempt(lo);
    }
};

void lower(Unit &u, std::uint32_t w, std::uint32_t pc, std::uint32_t &npc, bool &branch) {
    Vu0Regs &r = *u.regs;
    const unsigned dest = (w >> 21) & 15u, it = (w >> 16) & 15u, is = (w >> 11) & 15u, id = (w >> 6) & 15u;
    const std::uint32_t ft = (w >> 16) & 31u, fs = (w >> 11) & 31u;
    const std::int32_t imm11 = static_cast<std::int32_t>(w << 21) >> 21;
    const auto clip_flags = [&]() { return u.pipe ? u.pipe->clip() : r.clip; };
    const auto status_flags = [&]() { return u.pipe ? u.pipe->status() : r.status; };
    const auto mac_flags_now = [&]() { return u.pipe ? u.pipe->mac() : r.mac; };
    const auto branch_to = [&](std::uint32_t target) {
        npc = target & u.code_mask;
        branch = true;
    };
    const auto bvi = [&](unsigned k) -> std::uint16_t { return u.branch_vi ? u.branch_vi[k] : r.vi[k]; };
    if ((w >> 25) == 0x40u) {
        const unsigned funct = w & 63u;
        if (funct < 0x3C) {
            switch (funct) {
            case 0x30: store_vi(r, id, r.vi[is] + r.vi[it]); break;
            case 0x31: store_vi(r, id, r.vi[is] - r.vi[it]); break;
            case 0x32: store_vi(r, it, r.vi[is] + static_cast<std::uint32_t>(static_cast<std::int32_t>(((w >> 6) & 31u) << 27) >> 27)); break;
            case 0x34: store_vi(r, id, r.vi[is] & r.vi[it]); break;
            case 0x35: store_vi(r, id, r.vi[is] | r.vi[it]); break;
            default:
                if (g_reported++ < 32) std::fprintf(stderr, "[vu] lower op 0x%08X at 0x%04X\n", w, pc);
                break;
            }
            return;
        }
        const unsigned index = ((w >> 6) & 31u) * 4u + (funct & 3u);
        const unsigned fsf = (w >> 21) & 3u, ftf = (w >> 23) & 3u;
        switch (index) {
        case 0x30: if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = r.vf[fs].w[i]; break;
        case 0x31: if (ft) { const Reg128 s = r.vf[fs]; for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = s.w[(i + 1) & 3]; } break;
        case 0x34: {
            const std::uint8_t *q = qword(u, r.vi[is]);
            if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(&r.vf[ft].w[i], q + i * 4, 4);
            store_vi(r, is, r.vi[is] + 1u);
            break;
        }
        case 0x35: {
            std::uint8_t *q = qword(u, r.vi[it]);
            for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(q + i * 4, &r.vf[fs].w[i], 4);
            store_vi(r, it, r.vi[it] + 1u);
            break;
        }
        case 0x36: {
            store_vi(r, is, r.vi[is] - 1u);
            const std::uint8_t *q = qword(u, r.vi[is]);
            if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(&r.vf[ft].w[i], q + i * 4, 4);
            break;
        }
        case 0x37: {
            store_vi(r, it, r.vi[it] - 1u);
            std::uint8_t *q = qword(u, r.vi[it]);
            for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(q + i * 4, &r.vf[fs].w[i], 4);
            break;
        }
        case 0x38: {
            const std::uint32_t before = u.pipe ? u.pipe->begin_q(r) : r.q;
            vu::div(r, r.vf[fs].w[fsf], r.vf[ft].w[ftf]);
            if (u.pipe) u.pipe->end_q(r, before, q_delay_of(u, pc, 7));
            break;
        }
        case 0x39: {
            const std::uint32_t before = u.pipe ? u.pipe->begin_q(r) : r.q;
            vu::sqrt(r, r.vf[ft].w[ftf]);
            if (u.pipe) u.pipe->end_q(r, before, q_delay_of(u, pc, 7));
            break;
        }
        case 0x3A: {
            const std::uint32_t before = u.pipe ? u.pipe->begin_q(r) : r.q;
            vu::rsqrt(r, r.vf[fs].w[fsf], r.vf[ft].w[ftf]);
            if (u.pipe) u.pipe->end_q(r, before, q_delay_of(u, pc, 13));
            break;
        }
        case 0x3B: if (u.pipe) u.pipe->flush_q(r); break;
        case 0x3C: store_vi(r, it, r.vf[fs].w[fsf]); break;
        case 0x3D: if (ft) { const std::uint32_t v = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(r.vi[is]))); for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = v; } break;
        case 0x3E: {
            const std::uint8_t *q = qword(u, r.vi[is]);
            for (int i = 0; i < 4; ++i)
                if (dest & (8u >> i)) {
                    std::uint16_t v;
                    std::memcpy(&v, q + i * 4, 2);
                    store_vi(r, it, v);
                    break;
                }
            break;
        }
        case 0x3F: {
            std::uint8_t *q = qword(u, r.vi[is]);
            const std::uint32_t v = r.vi[it];
            for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(q + i * 4, &v, 4);
            break;
        }
        case 0x40:
            r.r = vu::rand_next(r.r);
            if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = r.r | fp::kOne;
            break;
        case 0x41: if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = (r.r & 0x7FFFFFu) | fp::kOne; break;
        case 0x42: r.r = r.vf[fs].w[fsf] & 0x7FFFFFu; break;
        case 0x43: r.r = (r.r ^ r.vf[fs].w[fsf]) & 0x7FFFFFu; break;
        case 0x64: if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = r.p; break;
        case 0x68: store_vi(r, it, g_top[u.n]); break;
        case 0x69: store_vi(r, it, g_itop[u.n]); break;
        case 0x6C: xgkick(u, r.vi[is]); break;
        case 0x70: case 0x71: case 0x72: case 0x73: {
            const float x = u2f(r.vf[fs].w[0]), y = u2f(r.vf[fs].w[1]), z = u2f(r.vf[fs].w[2]);
            const float sum = x * x + y * y + z * z;
            float p = sum;
            if (index == 0x71) p = sum != 0.0f ? 1.0f / sum : 3.4e38f;
            if (index == 0x72) p = std::sqrt(sum);
            if (index == 0x73) p = sum != 0.0f ? 1.0f / std::sqrt(sum) : 3.4e38f;
            r.p = f2u(p);
            break;
        }
        case 0x74: r.p = f2u(std::atan2(u2f(r.vf[fs].w[1]), u2f(r.vf[fs].w[0]))); break;
        case 0x75: r.p = f2u(std::atan2(u2f(r.vf[fs].w[2]), u2f(r.vf[fs].w[0]))); break;
        case 0x76: r.p = f2u(u2f(r.vf[fs].w[0]) + u2f(r.vf[fs].w[1]) + u2f(r.vf[fs].w[2]) + u2f(r.vf[fs].w[3])); break;
        case 0x78: r.p = f2u(std::sqrt(std::fabs(u2f(r.vf[fs].w[fsf])))); break;
        case 0x79: { const float v = std::sqrt(std::fabs(u2f(r.vf[fs].w[fsf]))); r.p = f2u(v != 0.0f ? 1.0f / v : 3.4e38f); break; }
        case 0x7A: { const float v = u2f(r.vf[fs].w[fsf]); r.p = f2u(v != 0.0f ? 1.0f / v : 3.4e38f); break; }
        case 0x7B: break;
        case 0x7C: r.p = f2u(std::sin(u2f(r.vf[fs].w[fsf]))); break;
        case 0x7D: r.p = f2u(std::atan(u2f(r.vf[fs].w[fsf]))); break;
        case 0x7E: r.p = f2u(std::exp(-u2f(r.vf[fs].w[fsf]))); break;
        default:
            if (g_reported++ < 32) std::fprintf(stderr, "[vu] lower special 0x%X (0x%08X) at 0x%04X\n", index, w, pc);
            break;
        }
        return;
    }
    const std::uint32_t target = pc + 8u + static_cast<std::uint32_t>(imm11) * 8u;
    switch (w >> 25) {
    case 0x00: {
        const std::uint8_t *q = qword(u, r.vi[is] + static_cast<std::uint32_t>(imm11));
        if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(&r.vf[ft].w[i], q + i * 4, 4);
        break;
    }
    case 0x01: {
        std::uint8_t *q = qword(u, r.vi[it] + static_cast<std::uint32_t>(imm11));
        for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(q + i * 4, &r.vf[fs].w[i], 4);
        break;
    }
    case 0x04: {
        const std::uint8_t *q = qword(u, r.vi[is] + static_cast<std::uint32_t>(imm11));
        for (int i = 0; i < 4; ++i)
            if (dest & (8u >> i)) {
                std::uint16_t v;
                std::memcpy(&v, q + i * 4, 2);
                store_vi(r, it, v);
                break;
            }
        break;
    }
    case 0x05: {
        std::uint8_t *q = qword(u, r.vi[is] + static_cast<std::uint32_t>(imm11));
        const std::uint32_t v = r.vi[it];
        for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(q + i * 4, &v, 4);
        break;
    }
    case 0x08: store_vi(r, it, r.vi[is] + (((w >> 10) & 0x7800u) | (w & 0x7FFu))); break;
    case 0x09: store_vi(r, it, r.vi[is] - (((w >> 10) & 0x7800u) | (w & 0x7FFu))); break;
    case 0x10: store_vi(r, 1, (clip_flags() & 0xFFFFFFu) == (w & 0xFFFFFFu) ? 1u : 0u); break;
    case 0x11:
        r.clip = w & 0xFFFFFFu;
        if (u.pipe) u.pipe->set_clip(r.clip, u.pipe->now() - 4u);
        break;
    case 0x12: store_vi(r, 1, (clip_flags() & w & 0xFFFFFFu) ? 1u : 0u); break;
    case 0x13: store_vi(r, 1, ((clip_flags() | w) & 0xFFFFFFu) == 0xFFFFFFu ? 1u : 0u); break;
    case 0x14: store_vi(r, it, (status_flags() & 0xFFFu) == ((((w >> 10) & 0x800u) | (w & 0x7FFu))) ? 1u : 0u); break;
    case 0x15:
        if (u.pipe) {
            u.fsset = static_cast<std::int32_t>((((w >> 10) & 0x800u) | (w & 0x7FFu)) & 0xFC0u);
            break;
        }
        r.status = (status_flags() & 0x3Fu) | ((((w >> 10) & 0x800u) | (w & 0x7FFu)) & 0xFC0u);
        break;
    case 0x16: store_vi(r, it, status_flags() & (((w >> 10) & 0x800u) | (w & 0x7FFu))); break;
    case 0x17: store_vi(r, it, (status_flags() & 0xFFFu) | (((w >> 10) & 0x800u) | (w & 0x7FFu))); break;
    case 0x18: store_vi(r, it, (mac_flags_now() & 0xFFFFu) == r.vi[is] ? 1u : 0u); break;
    case 0x1A: store_vi(r, it, mac_flags_now() & r.vi[is]); break;
    case 0x1B: store_vi(r, it, (mac_flags_now() & 0xFFFFu) | r.vi[is]); break;
    case 0x1C: store_vi(r, it, clip_flags() & 0xFFFu); break;
    case 0x20: branch_to(target); break;
    case 0x21: store_vi(r, it, (pc + 16u) / 8u); branch_to(target); break;
    case 0x24: branch_to(static_cast<std::uint32_t>(r.vi[is]) * 8u); break;
    case 0x25: { const std::uint32_t t = static_cast<std::uint32_t>(r.vi[is]) * 8u; store_vi(r, it, (pc + 16u) / 8u); branch_to(t); break; }
    case 0x28: if (bvi(is) == bvi(it)) branch_to(target); break;
    case 0x29: if (bvi(is) != bvi(it)) branch_to(target); break;
    case 0x2C: if (static_cast<std::int16_t>(bvi(is)) < 0) branch_to(target); break;
    case 0x2D: if (static_cast<std::int16_t>(bvi(is)) > 0) branch_to(target); break;
    case 0x2E: if (static_cast<std::int16_t>(bvi(is)) <= 0) branch_to(target); break;
    case 0x2F: if (static_cast<std::int16_t>(bvi(is)) >= 0) branch_to(target); break;
    default:
        if (g_reported++ < 32) std::fprintf(stderr, "[vu] lower 0x%08X at 0x%04X\n", w, pc);
        break;
    }
}

}

void reset() {
    if (gs::queue::vu_active() && gs::queue::role() != gs::queue::Role::Vu) {
        gs::queue::vu().post(gs::queue::kVuReset, 0, 0, nullptr, 0);
        return;
    }
    std::memset(&g_vu1, 0, sizeof g_vu1);
    g_vu1.vf[0].w[3] = fp::kOne;
    std::memset(g_top, 0, sizeof g_top);
    std::memset(g_itop, 0, sizeof g_itop);
}

Vu0Regs &regs(int unit) { return unit ? g_vu1 : g_cpu.vu0; }

std::uint32_t tpc(int unit) { return regs(unit).tpc; }

void set_tops(int unit, std::uint32_t top, std::uint32_t itop) {
    g_top[unit] = top;
    g_itop[unit] = itop;
}

void run_fast(int n, std::uint32_t address);

std::unordered_map<std::uint64_t, ProgramFn> g_programs;

struct Candidate {
    std::vector<std::uint32_t> runs;
    std::vector<std::uint8_t> code;
    std::uint64_t key = 0;
    ProgramFn function = nullptr;
    ProgramFn jit = nullptr;
    ProgramFn reference = nullptr;  // the translated program when `function` is a hand-written one
};

struct EntryCache {
    std::uint32_t generation = 0;
    std::uint64_t key = 0;
    ProgramFn function = nullptr;
    ProgramFn jit = nullptr;
    ProgramFn reference = nullptr;
    std::vector<Candidate> candidates;
    std::uint32_t next = 0;
};

bool candidate_matches(const Candidate &c) {
    const std::uint8_t *code = c.code.data();
    for (std::size_t i = 0; i < c.runs.size(); i += 2) {
        if (std::memcmp(g_vu1_code + c.runs[i], code, c.runs[i + 1]) != 0) return false;
        code += c.runs[i + 1];
    }
    return true;
}

Candidate make_candidate(std::vector<std::uint32_t> pcs) {
    std::sort(pcs.begin(), pcs.end());
    Candidate c;
    for (std::uint32_t pc : pcs) {
        if (!c.runs.empty() && c.runs[c.runs.size() - 2] + c.runs.back() == pc) c.runs.back() += 8;
        else {
            c.runs.push_back(pc);
            c.runs.push_back(8);
        }
        c.code.insert(c.code.end(), g_vu1_code + pc, g_vu1_code + pc + 8);
    }
    return c;
}
std::unordered_map<std::uint64_t, ProgramFn> g_jit_programs;
std::vector<std::uint32_t> *g_kick_log = nullptr;
std::int64_t *g_capture = nullptr;

ProgramFn jit_program(std::uint64_t key, std::uint32_t address) {
    const auto it = g_jit_programs.find(key);
    if (it != g_jit_programs.end()) return it->second;
    const ProgramFn fn = jit::compile(g_vu1_code, address & 16383u);
    g_jit_programs[key] = fn;
    return fn;
}
EntryCache g_entries[2048];

void code_changed(int unit) {
    g_scan[unit & 1] = true;
    ++g_generation[unit & 1];
}

void register_programs(const Program *programs, std::uint32_t count) {
    for (std::uint32_t i = 0; i < count; ++i)
        if (programs[i].function) g_programs[programs[i].key] = programs[i].function;
    register_native_programs();
}

// Hand-written VU1 programs (vu1_natives.cpp), by program key: they replace the translated
// program with the same key; PS2_VU_NO_NATIVE turns them off.
std::unordered_map<std::uint64_t, ProgramFn> &native_programs() {
    static std::unordered_map<std::uint64_t, ProgramFn> m;
    return m;
}
std::unordered_map<ProgramFn, NativeLiveOut> &native_live() {
    static std::unordered_map<ProgramFn, NativeLiveOut> m;
    return m;
}
void register_native_program(std::uint64_t key, ProgramFn fn, const NativeLiveOut *live) {
    // PS2_VU_NATIVE_OFF=<16-hex program key>[,key...]: leave these hand-written programs out (10A8 is 6CD954479A2A5D0E)
    if (const char *off = std::getenv("PS2_VU_NATIVE_OFF")) {
        char hex[20];
        std::snprintf(hex, sizeof hex, "%016llX", static_cast<unsigned long long>(key));
        if (std::strstr(off, hex)) return;
    }
    native_programs()[key] = fn;
    if (live) native_live()[fn] = *live;
}
struct NativeStats {
    const char *name;
    const char *const *labels;
    const std::uint64_t *values;
    int count;
};
std::vector<NativeStats> &native_stats() {
    static std::vector<NativeStats> v;
    return v;
}
void register_native_stats(const char *name, const char *const *labels, const std::uint64_t *values, int count) { native_stats().push_back({name, labels, values, count}); }
void print_native_stats() {
    for (const NativeStats &s : native_stats()) {
        std::string line;
        char part[96];
        for (int i = 0; i < s.count; ++i) {
            std::snprintf(part, sizeof part, "%s%s %llu", i ? ", " : "", s.labels[i], static_cast<unsigned long long>(s.values[i]));
            line += part;
        }
        std::fprintf(stderr, "[vu] hand-written %s: %s\n", s.name, line.c_str());
    }
}
// PS2_VU_DEBUG=1: every 30 s one [vu-debug] line per change: what it tried, took, fell back on (with reasons) and how many
// bit-exact checks differed. Counters are registered by the code that owns the change.
void (*debug_refresh)() = nullptr;
bool debug_on() {
    static const bool on = [] {
        const char *v = std::getenv("PS2_VU_DEBUG");
        return v && v[0] && v[0] != '0';
    }();
    return on;
}
std::vector<NativeStats> &debug_stats() {
    static std::vector<NativeStats> v;
    return v;
}
void register_debug(const char *name, const char *const *labels, const std::uint64_t *values, int count) { debug_stats().push_back({name, labels, values, count}); }
void print_debug() {
    if (!debug_on()) return;
    if (debug_refresh) debug_refresh();
    for (const NativeStats &s : debug_stats()) {
        std::string line;
        char part[96];
        for (int i = 0; i < s.count; ++i) {
            std::snprintf(part, sizeof part, "%s%s %llu", i ? ", " : "", s.labels[i], static_cast<unsigned long long>(s.values[i]));
            line += part;
        }
        std::fprintf(stderr, "[vu-debug] %s: %s\n", s.name, line.c_str());
    }
}
void print_entry_counters() {
    if (!tracka_counters()) return;
    static std::uint64_t last[2048][4] = {};
    std::string line;
    char part[160];
    for (int i = 0; i < 2048; ++i) {
        const std::uint64_t c[4] = {g_entry_count[i].calls.load(std::memory_order_relaxed), g_entry_count[i].kicks.load(std::memory_order_relaxed),
                                    g_entry_count[i].tags.load(std::memory_order_relaxed), g_entry_count[i].qwords.load(std::memory_order_relaxed)};
        if (c[0] == last[i][0]) continue;
        std::snprintf(part, sizeof part, "%s%04X: %llu calls, %llu kicks, %llu GIF tags, %llu qwords", line.empty() ? "" : "; ", i << 3,
                      static_cast<unsigned long long>(c[0] - last[i][0]), static_cast<unsigned long long>(c[1] - last[i][1]),
                      static_cast<unsigned long long>(c[2] - last[i][2]), static_cast<unsigned long long>(c[3] - last[i][3]));
        line += part;
        for (int k = 0; k < 4; ++k) last[i][k] = c[k];
    }
    std::fprintf(stderr, "[tracka] per MSCAL entry since last: %s\n", line.empty() ? "nothing" : line.c_str());
}
bool g_kick_dry = false;  // a checked run: kicks are logged, not sent
// Per-call overhead switches (VU1 thread only):
//  PS2_VU_TIMING_EVERY=N (default 1 = every call timed as before): only every Nth program call reads the clock and charges the
//    profile; the other calls are only counted, and the timed ones are scaled by N. Diagnostic output only; the game is unaffected.
//  PS2_VU_CHECK_THROTTLE=0/1 (default 1): after 4096 bit-exact checks with 0 differences the every-64th-call check of the hand-written
//    programs runs 16 times less often (a check runs the hand-written and the translated program and copies VU1 memory three times).
//  PS2_VU_NATIVE_CHECK=N keeps its meaning (0 = never check).
std::atomic<std::uint64_t> g_native_calls{0}, g_native_checks{0}, g_native_mismatches{0};
std::uint64_t g_timing_every = 1, g_timing_n = 0;
bool g_check_throttle = true;
std::uint64_t g_dbg_calls = 0, g_dbg_timed = 0, g_dbg_checks_run = 0, g_dbg_checks_skipped = 0, g_dbg_check_mismatch = 0;
bool g_knobs_read = false;
void read_knobs() {
    g_knobs_read = true;
    if (const char *v = std::getenv("PS2_VU_TIMING_EVERY")) g_timing_every = std::max<std::uint64_t>(1, std::strtoull(v, nullptr, 10));
    if (const char *v = std::getenv("PS2_VU_CHECK_THROTTLE")) g_check_throttle = v[0] != '0';
    static const char *const timing_labels[] = {"program calls", "timed calls", "sampling every"};
    static std::uint64_t timing_values[3];
    static const char *const check_labels[] = {"checks run", "checks skipped by throttle", "mismatches"};
    static std::uint64_t check_values[3];
    // The registry keeps pointers: refresh these arrays from the live counters just before each print (see print_debug_refresh).
    register_debug("PS2_VU_TIMING_EVERY (sampled program timing)", timing_labels, timing_values, 3);
    register_debug("PS2_VU_CHECK_THROTTLE (fewer bit-exact checks)", check_labels, check_values, 3);
    debug_refresh = [] {
        timing_values[0] = g_dbg_calls, timing_values[1] = g_dbg_timed, timing_values[2] = g_timing_every;
        check_values[0] = g_dbg_checks_run, check_values[1] = g_dbg_checks_skipped, check_values[2] = g_native_mismatches.load();
    };
}

void kick(int unit, std::uint32_t address) {
    if (g_kick_log && unit == 1) g_kick_log->push_back(address);
    if (g_kick_dry) return;
    Unit u = unit_of(unit);
    xgkick(u, address);
}

std::uint32_t top(int unit) { return g_top[unit]; }
std::uint32_t itop(int unit) { return g_itop[unit]; }

ProgramFn lookup(std::uint32_t address);

std::atomic<std::uint64_t> g_interpreted_calls{0};

std::uint64_t interpreted_calls() { return g_interpreted_calls.load(std::memory_order_relaxed); }

// A hand-written program against the translated one, from the same state: the hand-written one
// runs first with its kicks only logged, then the translated one for real (its results stay).
// Registers, flags, VU1 memory, kick addresses and where each left for the interpreter must agree.
void check_native(ProgramFn reference, ProgramFn native) {
    static std::uint8_t before_mem[16384], native_mem[16384];
    const auto live_it = native_live().find(native);
    const NativeLiveOut *live = live_it == native_live().end() ? nullptr : &live_it->second;
    const Vu0Regs before = g_vu1;
    std::memcpy(before_mem, g_vu1_mem, sizeof before_mem);
    std::vector<std::uint32_t> native_kicks, kicks;
    std::int64_t native_escape = -1, escape = -1;
    g_kick_log = &native_kicks;
    g_kick_dry = true;
    g_capture = &native_escape;
    native(g_vu1, g_vu1_mem);
    g_kick_dry = false;
    const Vu0Regs after = g_vu1;
    std::memcpy(native_mem, g_vu1_mem, sizeof native_mem);
    g_vu1 = before;
    std::memcpy(g_vu1_mem, before_mem, sizeof before_mem);
    g_kick_log = &kicks;
    g_capture = &escape;
    reference(g_vu1, g_vu1_mem);
    g_capture = nullptr;
    g_kick_log = nullptr;
    g_native_checks.fetch_add(1, std::memory_order_relaxed);
    bool regs_same;
    if (!live) regs_same = std::memcmp(&after, &g_vu1, sizeof after) == 0;
    else {
        const Vu0Regs &t = g_vu1;
        regs_same = true;
        for (int i = 0; i < 32; ++i)
            if ((live->vf >> i & 1u) && std::memcmp(&after.vf[i], &t.vf[i], 16) != 0) regs_same = false;
        for (int i = 0; i < 16; ++i)
            if ((live->vi >> i & 1u) && after.vi[i] != t.vi[i]) regs_same = false;
        if ((live->acc && std::memcmp(&after.acc, &t.acc, 16) != 0) || (live->q && after.q != t.q) || (live->p && after.p != t.p) || (live->i && after.i != t.i) ||
            (live->r && after.r != t.r) || (live->mac && after.mac != t.mac) || (live->status && after.status != t.status) || (live->clip && after.clip != t.clip) ||
            (live->tpc && after.tpc != t.tpc))
            regs_same = false;
    }
    if (escape != native_escape || !regs_same || std::memcmp(native_mem, g_vu1_mem, sizeof native_mem) != 0 || kicks != native_kicks) {
        if (g_native_mismatches.fetch_add(1, std::memory_order_relaxed) < 10) {
            int vf = -1, word = -1;
            for (int i = 0; i < 32 && vf < 0; ++i)
                if (std::memcmp(&after.vf[i], &g_vu1.vf[i], 16) != 0) vf = i;
            for (int i = 0; i < 16384 && word < 0; ++i)
                if (native_mem[i] != g_vu1_mem[i]) word = i;
            std::fprintf(stderr, "[vu-native] mismatch at entry 0x%X: vf%d acc %d vi %d q/p/i/r %d flags %d mem byte %d (hand-written %08X, translated %08X) kicks %llu/%llu escape %lld/%lld\n",
                         before.tpc, vf, std::memcmp(&after.acc, &g_vu1.acc, 16) != 0, std::memcmp(after.vi, g_vu1.vi, sizeof after.vi) != 0,
                         after.q != g_vu1.q || after.p != g_vu1.p || after.i != g_vu1.i || after.r != g_vu1.r,
                         after.mac != g_vu1.mac || after.status != g_vu1.status || after.clip != g_vu1.clip, word,
                         word >= 0 ? static_cast<unsigned>(native_mem[word & ~3]) | native_mem[(word & ~3) + 1] << 8 | native_mem[(word & ~3) + 2] << 16 | static_cast<unsigned>(native_mem[(word & ~3) + 3]) << 24 : 0u,
                         word >= 0 ? static_cast<unsigned>(g_vu1_mem[word & ~3]) | g_vu1_mem[(word & ~3) + 1] << 8 | g_vu1_mem[(word & ~3) + 2] << 16 | static_cast<unsigned>(g_vu1_mem[(word & ~3) + 3]) << 24 : 0u,
                         static_cast<unsigned long long>(native_kicks.size()), static_cast<unsigned long long>(kicks.size()),
                         static_cast<long long>(native_escape), static_cast<long long>(escape));
        }
    }
    if (escape >= 0) interpret(1, static_cast<std::uint32_t>(escape));
}

void memo_report_impl();
void memo_report() { memo_report_impl(); }
std::uint64_t native_calls() { return g_native_calls.load(std::memory_order_relaxed); }
std::uint64_t native_checks() { return g_native_checks.load(std::memory_order_relaxed); }
std::uint64_t native_mismatches() { return g_native_mismatches.load(std::memory_order_relaxed); }

void check_jit(ProgramFn compiled, ProgramFn jit) {
    static std::uint64_t calls = 0, escapes = 0, mismatches = 0;
    static std::uint8_t before_mem[16384], jit_mem[16384];
    const Vu0Regs before = g_vu1;
    std::memcpy(before_mem, g_vu1_mem, sizeof before_mem);
    std::vector<std::uint32_t> jit_kicks, kicks;
    jit::g_dry = true;
    jit::g_escape = -1;
    jit::g_kicks = &jit_kicks;
    jit(g_vu1, g_vu1_mem);
    jit::g_dry = false;
    const std::int64_t jit_escape = jit::g_escape;
    const Vu0Regs after = g_vu1;
    std::memcpy(jit_mem, g_vu1_mem, sizeof jit_mem);
    g_vu1 = before;
    std::memcpy(g_vu1_mem, before_mem, sizeof before_mem);
    std::int64_t escape = -1;
    g_kick_log = &kicks;
    g_capture = &escape;
    compiled(g_vu1, g_vu1_mem);
    g_capture = nullptr;
    g_kick_log = nullptr;
    ++calls;
    if (escape >= 0) ++escapes;
    if (escape != jit_escape || std::memcmp(&after, &g_vu1, sizeof after) != 0 || std::memcmp(jit_mem, g_vu1_mem, sizeof jit_mem) != 0 || kicks != jit_kicks) {
        if (++mismatches <= 10) {
            int vf = -1;
            for (int i = 0; i < 32 && vf < 0; ++i)
                if (std::memcmp(&after.vf[i], &g_vu1.vf[i], 16) != 0) vf = i;
            std::fprintf(stderr, "[jit] mismatch at tpc 0x%X escape %lld/%lld: vf%d acc %d vi %d q/p/i/r %d flags %d mem %d kicks %llu/%llu\n", before.tpc, static_cast<long long>(jit_escape), static_cast<long long>(escape), vf,
                         std::memcmp(&after.acc, &g_vu1.acc, 16) != 0, std::memcmp(after.vi, g_vu1.vi, sizeof after.vi) != 0,
                         after.q != g_vu1.q || after.p != g_vu1.p || after.i != g_vu1.i || after.r != g_vu1.r,
                         after.mac != g_vu1.mac || after.status != g_vu1.status || after.clip != g_vu1.clip,
                         std::memcmp(jit_mem, g_vu1_mem, sizeof jit_mem) != 0, static_cast<unsigned long long>(jit_kicks.size()), static_cast<unsigned long long>(kicks.size()));
        }
    }
    if (calls % 2000 == 0)
        std::fprintf(stderr, "[jit] checked %llu calls, %llu mismatches, %llu through the interpreter\n", static_cast<unsigned long long>(calls),
                     static_cast<unsigned long long>(mismatches), static_cast<unsigned long long>(escapes));
    if (escape >= 0) interpret(1, static_cast<std::uint32_t>(escape));
}

void run_entry(int unit, std::uint32_t pc);
void run_fast(int n, std::uint32_t address);

void check_jit_against_interpreter(ProgramFn jit, std::uint32_t pc) {
    static std::uint64_t calls = 0, escapes = 0, mismatches = 0;
    static std::uint8_t before_mem[16384], jit_mem[16384];
    const Vu0Regs before = g_vu1;
    std::memcpy(before_mem, g_vu1_mem, sizeof before_mem);
    std::vector<std::uint32_t> jit_kicks;
    jit::g_dry = true;
    jit::g_escape = -1;
    jit::g_kicks = &jit_kicks;
    jit(g_vu1, g_vu1_mem);
    jit::g_dry = false;
    const std::int64_t jit_escape = jit::g_escape;
    const Vu0Regs after = g_vu1;
    std::memcpy(jit_mem, g_vu1_mem, sizeof jit_mem);
    g_vu1 = before;
    std::memcpy(g_vu1_mem, before_mem, sizeof before_mem);
    run_fast(1, pc);
    ++calls;
    if (jit_escape >= 0) ++escapes;
    else if (std::memcmp(&after, &g_vu1, sizeof after) != 0 || std::memcmp(jit_mem, g_vu1_mem, sizeof jit_mem) != 0) {
        if (++mismatches <= 20) {
            int vf = -1, vi = -1, word = -1;
            for (int i = 0; i < 32 && vf < 0; ++i)
                if (std::memcmp(&after.vf[i], &g_vu1.vf[i], 16) != 0) vf = i;
            for (int i = 0; i < 16 && vi < 0; ++i)
                if (after.vi[i] != g_vu1.vi[i]) vi = i;
            for (int i = 0; i < 16384 && word < 0; ++i)
                if (jit_mem[i] != g_vu1_mem[i]) word = i;
            std::fprintf(stderr, "[jit] differs from the interpreter at entry 0x%04X key %016llX: vf%d vi%d q/p/i/r %d flags %d mem %d\n", pc & 16383u,
                         static_cast<unsigned long long>(g_entries[(pc & 16383u) >> 3].key), vf, vi,
                         after.q != g_vu1.q || after.p != g_vu1.p || after.i != g_vu1.i || after.r != g_vu1.r,
                         after.mac != g_vu1.mac || after.status != g_vu1.status || after.clip != g_vu1.clip, word);
        }
    }
    if (calls % 2000 == 0)
        std::fprintf(stderr, "[jit] checked %llu interpreted calls, %llu mismatches, %llu left early\n", static_cast<unsigned long long>(calls),
                     static_cast<unsigned long long>(mismatches), static_cast<unsigned long long>(escapes));
}

bool g_chaining = false;
std::int64_t g_chained = -1;
std::uint64_t g_last_key = 0;

void interpret(int unit, std::uint32_t pc) {
    if (unit == 1 && g_capture) {
        *g_capture = pc;
        return;
    }
    if (unit != 1) {
        run_entry(unit, pc);
        return;
    }
    if (g_chaining) {
        g_chained = pc;
        return;
    }
    g_chaining = true;
    for (;;) {
        run_entry(1, pc);
        if (g_chained < 0) break;
        pc = static_cast<std::uint32_t>(g_chained);
        g_chained = -1;
    }
    g_chaining = false;
}

// ---------------------------------------------------------------------------------------------------------
// PS2_VU_MEMO (default off, risky: renderer rewrite "skip VU1 work for cached chunks"). A compiled VU1 program is a pure function
// of (VU1 registers, VU1 data memory, TOP/ITOP, program entry): its outputs are the registers and memory it leaves, the buffers it
// kicks to the GS and an optional chained entry. The first call with a given input is run for real and recorded (inputs hashed with
// two independent 64 bit hashes); a later call with the same input applies the recorded outputs and replays the kicks in order
// instead of running the program. Every 32nd hit is run for real anyway and compared (registers, memory, kick bytes, chained
// entry); a difference is counted, the entry dropped, and after 3 differences the whole cache switches itself off.
struct MemoEntry {
    std::uint64_t h2 = 0;
    std::uint32_t pc = 0;
    Vu0Regs after{};
    std::vector<std::pair<std::uint32_t, std::vector<std::uint8_t>>> mem;  // changed ranges of the data memory
    std::vector<std::vector<std::uint8_t>> kicks;
    std::int64_t chained = -1;
    std::uint32_t us = 0;  // what running the program cost when it was recorded
    std::size_t bytes = 0;
};
struct MemoStats {
    std::uint64_t calls = 0, hits = 0, records = 0, checks = 0, mismatches = 0, skipped_big = 0, flushes = 0, saved_us = 0, hash_us = 0, replay_us = 0;
};
std::unordered_map<std::uint64_t, MemoEntry> g_memo;
std::size_t g_memo_bytes = 0;
MemoStats g_memo_stats;
bool g_memo_dead = false;

bool memo_on() {
    static const bool on = [] {
        const char *e = std::getenv("PS2_VU_MEMO");
        const bool b = e && *e && *e != '0';
        std::fprintf(stderr, "[vu] PS2_VU_MEMO %s (programs with an input seen before are replayed from a recording instead of run)\n", b ? "on" : "off");
        return b;
    }();
    return on && !g_memo_dead;
}

void memo_hash(std::uint32_t pc, std::uint64_t &h1, std::uint64_t &h2) {
    std::uint64_t a = 0x9E3779B97F4A7C15ull ^ pc, b = 0xC2B2AE3D27D4EB4Full + (static_cast<std::uint64_t>(g_generation[1]) << 20) + g_top[1] * 977u + g_itop[1];
    auto mix = [&](const std::uint8_t *p, std::size_t n) {
        std::size_t i = 0;
        for (; i + 8 <= n; i += 8) {
            std::uint64_t w;
            std::memcpy(&w, p + i, 8);
            a = (a ^ w) * 0x100000001B3ull;
            a ^= a >> 29;
            b = (b + w) * 0xFF51AFD7ED558CCDull;
            b ^= b >> 32;
        }
        for (; i < n; ++i) a = (a ^ p[i]) * 0x100000001B3ull, b = (b + p[i]) * 0xFF51AFD7ED558CCDull;
    };
    mix(reinterpret_cast<const std::uint8_t *>(&g_vu1), sizeof g_vu1);
    mix(g_vu1_mem, sizeof g_vu1_mem);
    h1 = a;
    h2 = b;
}

// Runs the program for real while recording what it does; fills `e`.
void memo_run_recorded(ProgramFn fn, std::uint32_t pc, MemoEntry &e, std::uint8_t *before_mem) {
    std::memcpy(before_mem, g_vu1_mem, sizeof g_vu1_mem);
    std::vector<std::vector<std::uint8_t>> kicks;
    g_kick_record = &kicks;
    g_chained = -1;
    const std::uint64_t t0 = platform::clock_us();
    fn(g_vu1, g_vu1_mem);
    e.us = static_cast<std::uint32_t>(platform::clock_us() - t0);
    g_kick_record = nullptr;
    e.pc = pc;
    e.after = g_vu1;
    e.kicks = std::move(kicks);
    e.chained = g_chained;
    e.mem.clear();
    e.bytes = sizeof e.after;
    std::size_t i = 0;
    while (i < sizeof g_vu1_mem) {
        if (before_mem[i] == g_vu1_mem[i]) { ++i; continue; }
        std::size_t j = i, last = i;
        while (j < sizeof g_vu1_mem && j - last < 16) {
            if (before_mem[j] != g_vu1_mem[j]) last = j;
            ++j;
        }
        e.mem.emplace_back(static_cast<std::uint32_t>(i), std::vector<std::uint8_t>(g_vu1_mem + i, g_vu1_mem + last + 1));
        e.bytes += last + 1 - i + 24;
        i = last + 1;
    }
    for (const auto &k : e.kicks) e.bytes += k.size() + 24;
}

bool memo_same(const MemoEntry &a, const MemoEntry &b) {
    return std::memcmp(&a.after, &b.after, sizeof a.after) == 0 && a.chained == b.chained && a.kicks == b.kicks && a.mem == b.mem;
}

void memo_apply(const MemoEntry &e) {
    g_vu1 = e.after;
    for (const auto &r : e.mem) std::memcpy(g_vu1_mem + r.first, r.second.data(), r.second.size());
    g_chained = e.chained;
    for (const auto &k : e.kicks) {
        const std::uint32_t qwc = static_cast<std::uint32_t>(k.size() / 16);
        const VuDoing doing("XGKICK packets (VU1 to GS)");
        gif::transfer(1, k.data(), qwc);
    }
}

// True when the program was handled (run or replayed); false: the caller runs it as before (cache off).
bool memo_call(ProgramFn fn, std::uint32_t pc) {
    if (!memo_on()) return false;
    static std::uint8_t before_mem[16384];
    MemoStats &st = g_memo_stats;
    ++st.calls;
    if (st.calls == 20000 && st.hits * 20 < st.calls) {  // under 5% hits: the hashing and recording cost more than they save
        g_memo_dead = true;
        std::fprintf(stderr, "[vu-memo] switched off: only %llu hits in %llu calls\n", static_cast<unsigned long long>(st.hits), static_cast<unsigned long long>(st.calls));
    }
    const std::uint64_t th = platform::clock_us();
    std::uint64_t h1, h2;
    memo_hash(pc, h1, h2);
    st.hash_us += platform::clock_us() - th;
    const auto it = g_memo.find(h1);
    if (it != g_memo.end() && it->second.h2 == h2 && it->second.pc == pc) {
        ++st.hits;
        if (st.hits % 32 == 0) {  // check: run it for real and compare with the recording
            ++st.checks;
            MemoEntry fresh;
            memo_run_recorded(fn, pc, fresh, before_mem);
            if (!memo_same(fresh, it->second)) {
                ++st.mismatches;
                if (st.mismatches <= 10)
                    std::fprintf(stderr, "[vu-memo] MISMATCH at entry %04X: recording differs from a real run (regs %d, chained %d, kicks %d, mem %d)\n", pc & 16383u,
                                 std::memcmp(&fresh.after, &it->second.after, sizeof fresh.after) != 0, fresh.chained != it->second.chained, fresh.kicks != it->second.kicks, fresh.mem != it->second.mem);
                g_memo_bytes -= it->second.bytes;
                g_memo.erase(it);
                if (st.mismatches >= 3) {
                    g_memo_dead = true;
                    std::fprintf(stderr, "[vu-memo] 3 mismatches: PS2_VU_MEMO switched itself off\n");
                }
            }
            return true;  // the real run (with its kicks) already happened
        }
        const std::uint64_t tr = platform::clock_us();
        memo_apply(it->second);
        st.replay_us += platform::clock_us() - tr;
        st.saved_us += it->second.us;
        return true;
    }
    // miss: run for real and record
    MemoEntry e;
    e.h2 = h2;
    memo_run_recorded(fn, pc, e, before_mem);
    if (e.chained >= 0 || e.bytes > 96 * 1024) {  // chained entries are not recorded (the chain loop decides), neither are huge ones
        ++st.skipped_big;
        return true;
    }
    if (g_memo_bytes + e.bytes > 12u * 1024 * 1024 || g_memo.size() > 4096) {
        g_memo.clear();
        g_memo_bytes = 0;
        ++st.flushes;
    }
    g_memo_bytes += e.bytes;
    g_memo[h1] = std::move(e);
    ++st.records;
    return true;
}

void memo_report_impl() {
    const MemoStats &st = g_memo_stats;
    if (!st.calls) return;
    std::fprintf(stderr,
                 "[vu-memo] calls %llu, hits %llu (%.1f%%), recorded %llu, not recorded (chained/huge) %llu, checks %llu, MISMATCHES %llu, cache flushes %llu, cache %.1f MB / %llu entries; "
                 "hashing cost %.0f ms, replay cost %.0f ms, program time saved %.0f ms%s\n",
                 static_cast<unsigned long long>(st.calls), static_cast<unsigned long long>(st.hits), 100.0 * static_cast<double>(st.hits) / static_cast<double>(st.calls),
                 static_cast<unsigned long long>(st.records), static_cast<unsigned long long>(st.skipped_big), static_cast<unsigned long long>(st.checks),
                 static_cast<unsigned long long>(st.mismatches), static_cast<unsigned long long>(st.flushes), static_cast<double>(g_memo_bytes) / 1048576.0, static_cast<unsigned long long>(g_memo.size()),
                 static_cast<double>(st.hash_us) / 1e3, static_cast<double>(st.replay_us) / 1e3, static_cast<double>(st.saved_us) / 1e3, g_memo_dead ? " (SWITCHED OFF)" : "");
}

// PS2_RENDER_SHADOW: every 16th call of the 27A8 draw stage is run with its input copied and its kicks recorded, then handed to
// render::model_shadow (CPU model compared with the real output). The program itself runs unchanged.
bool shadow_call(ProgramFn fn, std::uint32_t pc) {
    if (!render::shadow_on() || g_entries[(pc & 16383u) >> 3].key != 0x936075FFBE07F724ull) return false;
    static std::uint64_t n = 0;
    if (++n % 16 != 0) return false;
    static std::uint8_t snap[16384], vfs[32 * 16];
    std::memcpy(snap, g_vu1_mem, sizeof snap);
    std::memcpy(vfs, &g_vu1.vf[0], sizeof vfs);  // the matrix/viewport constants live in vf24..vf31 when the stub did not reload them
    std::vector<std::vector<std::uint8_t>> kicks;
    g_kick_record = &kicks;
    fn(g_vu1, g_vu1_mem);
    g_kick_record = nullptr;
    render::model_shadow(snap, g_top[1], kicks, vfs);
    return true;
}

void run_entry_body(int unit, std::uint32_t pc) {
    // Compiled programs are the default; retain an interpreter override for
    // differential checks and diagnosing newly recorded programs.
    static const bool interpret_only = std::getenv("PS2_VU_INTERPRET") != nullptr;
    static const bool count = std::getenv("PS2_VU_COUNT") != nullptr;
    static std::uint64_t compiled = 0, interpreted = 0;
    static std::unordered_map<std::uint32_t, std::uint64_t> misses;
    if (unit == 1 && !interpret_only) {
        const ProgramFn fn = lookup(pc);
        if (fn) {
            ++compiled;
            const ProgramFn jit = g_entries[(pc & 16383u) >> 3].jit;
            static std::uint64_t sampled = 0;
            static const bool check_vs_interpreter = std::getenv("PS2_VU_CHECK") != nullptr;
            static bool checking = false;
            if (check_vs_interpreter && !checking && ++sampled % 64 == 0) {
                // The interpreter is the reference: run the compiled function
                // and, from the same state, the interpreter, and report the
                // first registers or memory they disagree on.
                static std::uint64_t checked = 0, mismatches = 0;
                static std::uint8_t before_mem[16384], run_mem[16384];
                const Vu0Regs before = g_vu1;
                std::memcpy(before_mem, g_vu1_mem, sizeof before_mem);
                std::int64_t escape = -1;
                const std::uint64_t key = program_key(g_vu1_code, reachable(g_vu1_code, 16383u, pc & 16383u), pc & 16383u);
                g_capture = &escape;
                fn(g_vu1, g_vu1_mem);
                g_capture = nullptr;
                const Vu0Regs after = g_vu1;
                std::memcpy(run_mem, g_vu1_mem, sizeof run_mem);
                g_vu1 = before;
                std::memcpy(g_vu1_mem, before_mem, sizeof g_vu1_mem);
                // The reference is the interpreter loop itself: interpret()
                // would only queue the entry while a chain is running.
                checking = true;
                g_reference_dry = true;
                run_fast(1, pc);
                g_reference_dry = false;
                checking = false;
                if (escape < 0 && (std::memcmp(&after, &g_vu1, sizeof after) != 0 || std::memcmp(run_mem, g_vu1_mem, sizeof run_mem) != 0)) {
                    if (++mismatches <= 20) {
                        int vf = -1;
                        for (int i = 0; i < 32 && vf < 0; ++i)
                            if (std::memcmp(&after.vf[i], &g_vu1.vf[i], 16) != 0) vf = i;
                        int vi = -1;
                        for (int i = 0; i < 16 && vi < 0; ++i)
                            if (after.vi[i] != g_vu1.vi[i]) vi = i;
                        std::uint32_t word = ~0u;
                        for (int i = 0; i < 16384 && word == ~0u; ++i) word = run_mem[i] ^ g_vu1_mem[i] ? i : ~0u;
                        std::fprintf(stderr, "[vu-check] key %016llX entry %04X call %llu: vf%d vi%d q/p/i/r %d flags %d mem %d\n", static_cast<unsigned long long>(key),
                                     pc & 16383u, static_cast<unsigned long long>(checked), vf, vi,
                                     after.q != g_vu1.q || after.p != g_vu1.p || after.i != g_vu1.i || after.r != g_vu1.r,
                                     after.mac != g_vu1.mac || after.status != g_vu1.status || after.clip != g_vu1.clip, word == ~0u ? -1 : static_cast<int>(word));
                    }
                }
                ++checked;
                if (checked == 1 || checked % 100 == 0)
                    std::fprintf(stderr, "[vu-check-summary] sampled %llu calls, %llu mismatches\n", static_cast<unsigned long long>(checked), static_cast<unsigned long long>(mismatches));
                g_vu1 = after;
                std::memcpy(g_vu1_mem, run_mem, sizeof g_vu1_mem);
                if (escape >= 0) interpret(1, static_cast<std::uint32_t>(escape));
                return;
            }
            note_entry_call(pc);
            if (!g_knobs_read) read_knobs();
            const ProgramFn reference = g_entries[(pc & 16383u) >> 3].reference;
            static const std::uint64_t check_every = [] {
                const char *v = std::getenv("PS2_VU_NATIVE_CHECK");
                return v ? std::strtoull(v, nullptr, 10) : 64ull;
            }();
            const auto body = [&] {
                if (reference) g_native_calls.fetch_add(1, std::memory_order_relaxed);
                bool check = false;
                if (reference && check_every) {
                    const std::uint64_t every = g_check_throttle && g_native_checks.load(std::memory_order_relaxed) > 4096 && !g_native_mismatches.load(std::memory_order_relaxed) ? check_every * 16 : check_every;
                    check = g_native_calls.load(std::memory_order_relaxed) % every == 0;
                    if (!check && g_native_calls.load(std::memory_order_relaxed) % check_every == 0) ++g_dbg_checks_skipped;
                }
                if (check) ++g_dbg_checks_run, check_native(reference, fn);
                else if (jit && jit != fn && ++sampled % 32 == 0) check_jit(fn, jit);
                else if (memo_call(fn, pc)) {
                }
                else if (shadow_call(fn, pc)) {
                }
                else fn(g_vu1, g_vu1_mem);
            };
            const char *const doing_name = reference ? "VU1 microcode, hand-written" : "VU1 microcode";
            ++g_dbg_calls;
            if (g_timing_every == 1 || ++g_timing_n % g_timing_every == 0) {
                ++g_dbg_timed;
                const std::uint64_t w0 = vu_waited_us();
                std::uint64_t t0;
                {
                    const VuDoing doing(doing_name);
                    t0 = vu_last_us();
                    body();
                }
                vu_note_program(pc, false, (vu_last_us() - t0 - (vu_waited_us() - w0)) * g_timing_every);
            } else {
                const char *const was = g_vu_doing.load(std::memory_order_relaxed);
                g_vu_doing.store(doing_name, std::memory_order_relaxed);
                body();
                g_vu_doing.store(was, std::memory_order_relaxed);
                vu_note_program(pc, false, 0);
            }
            return;
        }
    }
    if (unit == 1 && !interpret_only && jit::mode() == 3) {
        const ProgramFn jit = g_entries[(pc & 16383u) >> 3].jit;
        static std::uint64_t sampled = 0;
        if (jit && ++sampled % 8 == 0) {
            check_jit_against_interpreter(jit, pc);
            return;
        }
    }
    if (unit == 1) g_interpreted_calls.fetch_add(1, std::memory_order_relaxed);
    if (count && unit == 1) {
        ++misses[pc];
        if (++interpreted % 5000 == 0) {
            std::fprintf(stderr, "[vu1] compiled %llu interpreted %llu:", static_cast<unsigned long long>(compiled), static_cast<unsigned long long>(interpreted));
            for (const auto &[a, n] : misses) std::fprintf(stderr, " %04X:%llu", a, static_cast<unsigned long long>(n));
            std::fprintf(stderr, "\n");
        }
    }
    if (unit == 1) {
        note_entry_call(pc);
        const std::uint64_t w0 = vu_waited_us();
        std::uint64_t t0;
        {
            const VuDoing doing("VU1 microcode, interpreted");
            t0 = vu_last_us();
            run_fast(unit, pc);
        }
        vu_note_program(pc, true, vu_last_us() - t0 - (vu_waited_us() - w0));
        return;
    }
    run_fast(unit, pc);
}

// Frame capture: one VU_START / VU_END record around each VU1 program run (which implementation runs is recorded with it).
void run_entry(int unit, std::uint32_t pc) {
    if (unit != 1 || !framecap::on()) {
        run_entry_body(unit, pc);
        return;
    }
    static const bool interpret_only = std::getenv("PS2_VU_INTERPRET") != nullptr;
    const ProgramFn fn = interpret_only ? nullptr : lookup(pc);
    const EntryCache &e = g_entries[(pc & 16383u) >> 3];
    framecap::vu_start(pc & 16383u, !fn ? framecap::kInterpreted : e.reference ? framecap::kNative : framecap::kCompiled, e.key, g_top[1], g_itop[1], g_vu1.vi);
    run_entry_body(unit, pc);
    framecap::vu_end(pc & 16383u, g_vu1.tpc);
}

ProgramFn lookup(std::uint32_t address) {
    EntryCache &e = g_entries[(address & 16383u) >> 3];
    g_last_key = 0;
    if (e.generation == g_generation[1]) return e.function;
    e.generation = g_generation[1];
    for (const Candidate &c : e.candidates)
        if (candidate_matches(c)) {
            e.function = c.function;
            e.jit = c.jit;
            e.reference = c.reference;
            e.key = c.key;
            return e.function;
        }
    const std::vector<std::uint32_t> pcs = reachable(g_vu1_code, 16383u, address);
    const std::uint64_t key = program_key(g_vu1_code, pcs, address & 16383u);
    g_last_key = key;
    e.key = key;
    const auto it = g_programs.find(key);
    e.function = it == g_programs.end() ? nullptr : it->second;
    e.jit = nullptr;
    e.reference = nullptr;
    static const bool no_native = std::getenv("PS2_VU_NO_NATIVE") != nullptr;
    if (!no_native) {
        const auto n = native_programs().find(key);
        if (n != native_programs().end()) {
            e.reference = e.function;
            e.function = n->second;
        }
    }
    const int jit_mode = jit::mode();
    if (jit_mode == 2 || (jit_mode >= 1 && jit_mode != 3 && !e.function)) e.function = jit_program(key, address);
    else if (jit_mode == 3) e.jit = jit_program(key, address);
    Candidate c = make_candidate(pcs);
    c.key = key;
    c.function = e.function;
    c.jit = e.jit;
    c.reference = e.reference;
    if (e.candidates.size() < 8) e.candidates.push_back(std::move(c));
    else e.candidates[e.next++ % 8] = std::move(c);
    static const char *record = std::getenv("PS2_VU_RECORD");
    if (!e.function && (record || g_options.on_vu_program)) {
        char name[64];
        std::snprintf(name, sizeof name, "%016llX_%04X.bin", static_cast<unsigned long long>(key), address & 16383u);
        if (g_options.on_vu_program) {
            static std::unordered_set<std::string> reported;
            if (reported.insert(name).second) g_options.on_vu_program(name, g_vu1_code, 16384);
            return e.function;
        }
        const std::filesystem::path path = std::filesystem::path(record) / name;
        if (!std::filesystem::exists(path)) {
            std::filesystem::create_directories(record);
            std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(g_vu1_code), 16384);
        }
    }
    return e.function;
}

void run_fast(int n, std::uint32_t address) {
    Unit u = unit_of(n);
    Vu0Regs &r = *u.regs;
    if (g_scan[n]) scan_flags(n, u.code, u.code_mask + 1);
    const bool flags = g_flags_used[n];
    Decoded *cache = g_decoded[n];
    vuops::FlagPipe pipe;
    pipe.start(r);
    u.pipe = &pipe;
    std::uint32_t pc = address & u.code_mask, npc = (pc + 8u) & u.code_mask;
    bool ending = false;
    UpperOut out;
    static std::uint64_t total = 0, calls = 0;
    static const bool count = std::getenv("PS2_VU_COUNT") != nullptr;
    static const bool record_jumps = std::getenv("PS2_VU_RECORD") != nullptr || static_cast<bool>(g_options.on_vu_program);
    if (count && ++calls % 20000 == 0) std::fprintf(stderr, "[vu1] %llu calls, %llu instructions\n", (unsigned long long)calls, (unsigned long long)total);
    BranchView view;
    for (std::uint32_t steps = 0; steps < 1'000'000; ++steps, ++total) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, u.code + pc, 4);
        std::memcpy(&hi, u.code + pc + 4, 4);
        Decoded &d = cache[pc >> 3];
        if (!d.valid || d.lo != lo || d.hi != hi) {
            d = decode_upper(lo, hi);
            if (g_scan[n]) scan_flags(n, u.code, u.code_mask + 1);
        }
        const std::uint32_t current = pc;
        pc = npc;
        npc = (npc + 8u) & u.code_mask;
        ++pipe.t;
        pipe.stalls += stall_of(u, current);
        read_q(u, pipe, r, current, hi);
        fast_upper(r, d, out);
        std::uint16_t was[16];
        view.snapshot(r, was);
        view.arm(u);
        if (hi & 0x80000000u) {
            r.i = lo;
        } else {
            bool branch = false;
            std::uint32_t target = npc;
            lower(u, lo, current, target, branch);
            if (branch) npc = target;
            if (branch && record_jumps && n == 1 && ((lo >> 25) == 0x24u || (lo >> 25) == 0x25u)) lookup(target);
        }
        u.branch_vi = nullptr;
        view.commit(was, lo, !(hi & 0x80000000u));
        if (out.target > 0) {
            Reg128 &dst = out.target == kAcc ? r.acc : r.vf[out.target];
            for (int i = 0; i < 4; ++i)
                if (out.dest & (8u >> i)) dst.w[i] = out.value.w[i];
        }
        if (out.target >= 0 && out.flags && flags) {
            set_flags(r, out.value, out.dest);
            pipe.set_mac(r.mac, r.status);
        }
        if (u.fsset >= 0) {
            r.status = (r.status & 0x3Fu) | static_cast<std::uint32_t>(u.fsset);
            pipe.force_mac(r.mac, r.status);
            u.fsset = -1;
        }
        if (out.has_clip) {
            r.clip = out.clip;
            pipe.set_clip(out.clip, pipe.now());
        }
        r.vf[0].d[0] = 0;
        r.vf[0].w[2] = 0;
        r.vf[0].w[3] = fp::kOne;
        r.vi[0] = 0;
        if (ending) {
            pipe.flush_q(r);
            r.tpc = pc;
            return;
        }
        if (hi & 0x40000000u) ending = true;
    }
    std::fprintf(stderr, "[vu%d] program at 0x%04X did not end\n", n, address);
}

void run(int n, std::uint32_t address) {
    static const bool exact = std::getenv("PS2_VU_EXACT") != nullptr;
    if (n == 1 && !exact) {
        interpret(n, address);
        return;
    }
    Unit u = unit_of(n);
    Vu0Regs &r = *u.regs;
    vuops::FlagPipe pipe;
    pipe.start(r);
    u.pipe = &pipe;
    std::uint32_t pc = address & u.code_mask, npc = (pc + 8u) & u.code_mask;
    bool ending = false;
    BranchView view;
    for (std::uint32_t steps = 0; steps < 1'000'000; ++steps) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, u.code + pc, 4);
        std::memcpy(&hi, u.code + pc + 4, 4);
        const std::uint32_t current = pc;
        pc = npc;
        npc = (npc + 8u) & u.code_mask;
        ++pipe.t;
        pipe.stalls += stall_of(u, current);
        read_q(u, pipe, r, current, hi);
        UpperOut out = upper(r, hi);
        bool branch = false;
        std::uint16_t was[16];
        view.snapshot(r, was);
        view.arm(u);
        if (hi & 0x80000000u) {
            r.i = lo;
        } else {
            std::uint32_t target = npc;
            lower(u, lo, current, target, branch);
            if (branch) npc = target;
        }
        u.branch_vi = nullptr;
        view.commit(was, lo, !(hi & 0x80000000u));
        commit(r, out);
        if (out.target >= 0 && out.flags) pipe.set_mac(r.mac, r.status);
        if (u.fsset >= 0) {
            r.status = (r.status & 0x3Fu) | static_cast<std::uint32_t>(u.fsset);
            pipe.force_mac(r.mac, r.status);
            u.fsset = -1;
        }
        if (out.has_clip) {
            r.clip = out.clip;
            pipe.set_clip(out.clip, pipe.now());
        }
        r.vf[0].d[0] = 0;
        r.vf[0].w[2] = 0;
        r.vf[0].w[3] = fp::kOne;
        r.vi[0] = 0;
        if (ending) {
            pipe.flush_q(r);
            r.tpc = pc;
            return;
        }
        if (hi & 0x40000000u) ending = true;
    }
    std::fprintf(stderr, "[vu%d] program at 0x%04X did not end\n", n, address);
}

}

namespace ps2 {

void vcallms(Cpu &, std::uint32_t address) { vu::run(0, address); }

}

__attribute__((weak)) void register_generated_vu() {}

namespace ps2::vu {
__attribute__((weak)) void register_native_programs() {}
}

namespace ps2::vu {

void state(ps2::state::Stream &s) {
    s.tag("vu");
    s.pod(g_vu1);
    if (s.version() >= 6) {
        s.pod(g_top);
        s.pod(g_itop);
    } else {
        // One value for both units before
        s.pod(g_top[1]);
        s.pod(g_itop[1]);
        g_top[0] = g_top[1];
        g_itop[0] = g_itop[1];
    }
    s.bytes(g_vu0_code, sizeof g_vu0_code);
    s.bytes(g_vu0_mem, sizeof g_vu0_mem);
    s.bytes(g_vu1_code, sizeof g_vu1_code);
    s.bytes(g_vu1_mem, sizeof g_vu1_mem);
    if (s.loading()) {
        code_changed(0);
        code_changed(1);
    }
}

}
