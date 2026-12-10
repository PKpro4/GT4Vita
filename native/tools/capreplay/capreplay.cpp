// capreplay: offline checks of a frame capture (docs/CAPTURE_FORMAT.md, engine/runtime/src/framecap.cpp).
// Links the real runtime (VIF1, VU1 translated programs, hand-written natives, GIF, GS) from the i386 build.
//   capreplay info cap.bin
//   capreplay replay cap.bin               run with the translated VU1 programs, compare the PATH1 output with the recording
//   capreplay native cap.bin               same with the hand-written programs enabled
//   capreplay dump cap.bin --program <hex addr> --out dir/ [--native]
//   capreplay render cap.bin out.(ppm|tga) [--frame n]   replay, then write the GS display picture
//   capreplay synth out_dir                write a small synthetic capture (no game data) through the real capture code
#include "framecap.hpp"
#include "gs/gif.hpp"
#include "gs/gs.hpp"
#include "hw.hpp"
#include "vif.hpp"
#include "vu_micro.hpp"

#include "ps2/system.hpp"

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include <sys/stat.h>

void register_generated_vu();

namespace fc = ps2::framecap;
using Bytes = std::vector<std::uint8_t>;

namespace {

struct Rec {
    std::uint32_t type = 0, length = 0, frame = 0, role = 0;
    std::uint64_t seq = 0;
    const std::uint8_t *body = nullptr;  // after the prefix
    std::uint32_t size = 0;              // body bytes
};

struct Cap {
    Bytes data;
    std::uint32_t flags = 0;
    std::vector<Rec> recs;
};

struct Call {
    std::uint32_t pc = 0, mode = 0, frame = 0, top = 0, itop = 0;
    std::uint64_t key = 0, vif_bytes_before = 0;
    std::uint16_t vi[16] = {};
    Bytes out;  // PATH1 packets, concatenated
};

bool load(const char *path, Cap &cap) {
    std::FILE *f = std::fopen(path, "rb");
    if (!f) {
        std::fprintf(stderr, "cannot open %s\n", path);
        return false;
    }
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    cap.data.resize(static_cast<std::size_t>(size));
    const bool ok = std::fread(cap.data.data(), 1, cap.data.size(), f) == cap.data.size();
    std::fclose(f);
    if (!ok || cap.data.size() < sizeof(fc::FileHeader) || std::memcmp(cap.data.data(), fc::kMagic, 8) != 0) {
        std::fprintf(stderr, "%s: not a GT4CAP1 file\n", path);
        return false;
    }
    fc::FileHeader h;
    std::memcpy(&h, cap.data.data(), sizeof h);
    if (h.version != fc::kVersion) {
        std::fprintf(stderr, "%s: version %u not supported\n", path, h.version);
        return false;
    }
    cap.flags = h.flags;
    std::size_t at = sizeof h;
    while (at + sizeof(fc::RecordHeader) <= cap.data.size()) {
        fc::RecordHeader rh;
        std::memcpy(&rh, cap.data.data() + at, sizeof rh);
        const std::size_t padded = (static_cast<std::size_t>(rh.length) + 7) & ~static_cast<std::size_t>(7);
        if (rh.length < sizeof(fc::Prefix) || at + sizeof rh + padded > cap.data.size()) {
            std::fprintf(stderr, "%s: record at %llu runs past the end of the file\n", path, static_cast<unsigned long long>(at));
            break;
        }
        fc::Prefix p;
        std::memcpy(&p, cap.data.data() + at + sizeof rh, sizeof p);
        Rec r;
        r.type = rh.type, r.length = rh.length, r.seq = rh.seq, r.frame = p.frame, r.role = p.role;
        r.body = cap.data.data() + at + sizeof rh + sizeof p;
        r.size = rh.length - static_cast<std::uint32_t>(sizeof p);
        cap.recs.push_back(r);
        at += sizeof rh + padded;
    }
    return true;
}

template <typename T>
T get(const Rec &r, std::size_t off = 0) {
    T v{};
    if (off + sizeof v <= r.size) std::memcpy(&v, r.body + off, sizeof v);
    return v;
}

std::vector<Call> calls_of(const Cap &cap, std::uint64_t *p2 = nullptr, std::uint64_t *p3 = nullptr) {
    std::vector<Call> calls;
    Call *open = nullptr;
    std::uint64_t vif_bytes = 0;
    for (const Rec &r : cap.recs) {
        switch (r.type) {
        case fc::kVif1Data: vif_bytes += r.size; break;
        case fc::kVuStart: {
            const auto b = get<fc::VuStartBody>(r);
            calls.emplace_back();
            open = &calls.back();
            open->pc = b.pc, open->mode = b.mode, open->frame = r.frame, open->top = b.top, open->itop = b.itop, open->key = b.key;
            std::memcpy(open->vi, b.vi, sizeof open->vi);
            open->vif_bytes_before = vif_bytes;
            vif_bytes = 0;
            break;
        }
        case fc::kVuEnd: open = nullptr; break;
        case fc::kGif: {
            const auto g = get<fc::GifBody>(r);
            if (g.path == 1 && open) open->out.insert(open->out.end(), r.body + sizeof g, r.body + sizeof g + static_cast<std::size_t>(g.qwc) * 16);
            if (g.path == 2 && p2) *p2 += g.qwc;
            if (g.path == 3 && p3) *p3 += g.qwc;
            break;
        }
        default: break;
        }
    }
    return calls;
}

const char *mode_name(std::uint32_t m) { return m == fc::kNative ? "native" : m == fc::kInterpreted ? "interpreted" : "compiled"; }

// ---- GIF tag walking (counts only) ----
struct GifCount {
    std::uint64_t tags = 0, prims = 0, qwords = 0;
};

void count_gif(const std::uint8_t *d, std::uint32_t qwc, GifCount &c) {
    std::uint32_t i = 0;
    while (i < qwc) {
        std::uint64_t lo, hi;
        std::memcpy(&lo, d + i * 16, 8);
        std::memcpy(&hi, d + i * 16 + 8, 8);
        ++i;
        ++c.tags;
        const std::uint32_t nloop = lo & 0x7FFF, flg = (lo >> 58) & 3;
        std::uint32_t nreg = (lo >> 60) & 15;
        if (!nreg) nreg = 16;
        if ((lo >> 46) & 1) ++c.prims;  // PRE: the tag carries a PRIM
        std::uint32_t body = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        if (flg == 0 && hi == 0xE && nreg == 1) {  // A+D: PRIM writes
            for (std::uint32_t k = 0; k < nloop && i + k < qwc; ++k) {
                std::uint64_t a;
                std::memcpy(&a, d + (i + k) * 16 + 8, 8);
                if ((a & 0xFF) == 0x00) ++c.prims;
            }
        }
        body = std::min(body, qwc - i);
        c.qwords += body + 1;
        i += body;
    }
}

int cmd_info(const Cap &cap) {
    static const char *const names[] = {"?", "meta", "snap_vu1", "snap_vif1", "snap_state", "snap_gs_priv"};
    std::map<std::uint32_t, std::uint64_t> count, bytes;
    struct Frame {
        std::uint64_t vif = 0, gif[4] = {}, priv = 0, vu = 0;
        GifCount gc[4];
    };
    std::map<std::uint32_t, Frame> frames;
    for (const Rec &r : cap.recs) {
        ++count[r.type];
        bytes[r.type] += r.length;
        Frame &f = frames[r.frame];
        if (r.type == fc::kVif1Data) f.vif += r.size;
        if (r.type == fc::kGsPriv) ++f.priv;
        if (r.type == fc::kVuStart) ++f.vu;
        if (r.type == fc::kGif) {
            const auto g = get<fc::GifBody>(r);
            if (g.path < 4) {
                f.gif[g.path] += g.qwc;
                count_gif(r.body + sizeof g, g.qwc, f.gc[g.path]);
            }
        }
    }
    std::printf("file: %llu bytes, %llu records, flags 0x%X%s%s\n", static_cast<unsigned long long>(cap.data.size()), static_cast<unsigned long long>(cap.recs.size()), cap.flags,
                cap.flags & fc::kFlagTruncated ? " TRUNCATED" : "", cap.flags & fc::kFlagVuThread ? " (VU1 thread was on)" : "");
    for (const Rec &r : cap.recs)
        if (r.type == fc::kMeta) {
            const auto m = get<fc::Meta>(r);
            std::printf("meta: state version %u, %u frames requested, capture #%u, EE frame %llu, %s\n", m.state_version, m.frames, m.index, static_cast<unsigned long long>(m.ee_frame), m.pal ? "PAL" : "NTSC");
        }
    std::printf("records by type:\n");
    for (const auto &[t, n] : count) {
        const char *name = t < 6 ? names[t] : t == fc::kFrame ? "frame" : t == fc::kVif1Data ? "vif1_data" : t == fc::kVif1Write ? "vif1_write" : t == fc::kGif ? "gif" : t == fc::kGsPriv ? "gs_priv" :
                           t == fc::kVuStart ? "vu_start" : t == fc::kVuEnd ? "vu_end" : t == fc::kTruncated ? "truncated" : t == fc::kEnd ? "end" : "?";
        std::printf("  %-12s %8llu records %12llu bytes\n", name, static_cast<unsigned long long>(n), static_cast<unsigned long long>(bytes[t]));
    }
    std::printf("per frame (0 = before the first vblank mark):\n");
    for (const auto &[i, f] : frames)
        std::printf("  frame %u: VIF1 %llu B, VU1 calls %llu, GIF qwords p1 %llu p2 %llu p3 %llu, GIF tags %llu, PRIMs %llu, GS priv writes %llu\n", i, static_cast<unsigned long long>(f.vif),
                    static_cast<unsigned long long>(f.vu), static_cast<unsigned long long>(f.gif[1]), static_cast<unsigned long long>(f.gif[2]), static_cast<unsigned long long>(f.gif[3]),
                    static_cast<unsigned long long>(f.gc[1].tags + f.gc[2].tags + f.gc[3].tags), static_cast<unsigned long long>(f.gc[1].prims + f.gc[2].prims + f.gc[3].prims),
                    static_cast<unsigned long long>(f.priv));
    struct Prog {
        std::uint64_t calls = 0, in = 0, out = 0, key = 0, modes[3] = {};
    };
    std::map<std::uint32_t, Prog> progs;
    for (const Call &c : calls_of(cap)) {
        Prog &p = progs[c.pc];
        ++p.calls, p.in += c.vif_bytes_before, p.out += c.out.size(), p.key = c.key;
        if (c.mode < 3) ++p.modes[c.mode];
    }
    std::printf("VU1 programs (bytes in = VIF1 data received since the previous program):\n");
    for (const auto &[pc, p] : progs)
        std::printf("  %04X key %016llX: %llu calls (compiled %llu, native %llu, interpreted %llu), %llu B in, %llu B PATH1 out\n", pc, static_cast<unsigned long long>(p.key),
                    static_cast<unsigned long long>(p.calls), static_cast<unsigned long long>(p.modes[0]), static_cast<unsigned long long>(p.modes[1]), static_cast<unsigned long long>(p.modes[2]),
                    static_cast<unsigned long long>(p.in), static_cast<unsigned long long>(p.out));
    return 0;
}

// ---- replay ----
std::vector<Bytes> g_inputs, g_input_regs;

void observe_start(std::uint32_t) {
    g_inputs.emplace_back(ps2::g_vu1_mem, ps2::g_vu1_mem + 16384);
    const auto *r = reinterpret_cast<const std::uint8_t *>(&ps2::vu::regs(1));
    g_input_regs.emplace_back(r, r + sizeof(ps2::Vu0Regs));
}

// Loads the snapshot and feeds the recorded input; returns the recording the replay made (empty on failure).
bool replay(const Cap &cap, bool native, bool observe, Bytes &out) {
    if (!native) setenv("PS2_VU_NO_NATIVE", "1", 1);
    setenv("PS2_VU_NATIVE_CHECK", "0", 1);
    if (!std::getenv("PS2_GS")) setenv("PS2_GS", "cpu", 1);
    register_generated_vu();
    ps2::init_graphics();
    const Rec *meta = nullptr, *state = nullptr;
    for (const Rec &r : cap.recs) {
        if (r.type == fc::kMeta) meta = &r;
        if (r.type == fc::kSnapState) state = &r;
    }
    if (!meta || !state) {
        std::fprintf(stderr, "capture has no snapshot\n");
        return false;
    }
    const auto m = get<fc::Meta>(*meta);
    ps2::g_options.pal = m.pal != 0;
    try {
        ps2::restore_capture_state(state->body, state->size, m.state_version, m.vu_thread != 0);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "cannot load the snapshot: %s\n", e.what());
        return false;
    }
    static const fc::Observer obs{observe_start};
    if (observe) fc::set_observer(&obs);
    fc::begin_memory();
    for (const Rec &r : cap.recs) {
        switch (r.type) {
        case fc::kVif1Data: ps2::vif::transfer(1, r.body, r.size / 16); break;
        case fc::kVif1Write: {
            const auto w = get<fc::Vif1WriteBody>(r);
            ps2::vif::write(1, w.reg, w.value);
            break;
        }
        case fc::kGif: {
            const auto g = get<fc::GifBody>(r);
            if (g.path == 3) ps2::gif::render(3, r.body + sizeof g, g.qwc);  // PATH1 and PATH2 come out of the replay itself
            break;
        }
        case fc::kGsPriv: {
            const auto w = get<fc::GsPrivBody>(r);
            ps2::gs::write_privileged(w.address, w.value);
            break;
        }
        default: break;
        }
    }
    out = fc::end_memory();
    return true;
}

bool parse_mem(const Bytes &bytes, Cap &cap) {
    cap.data = bytes;
    std::size_t at = sizeof(fc::FileHeader);
    while (at + sizeof(fc::RecordHeader) <= cap.data.size()) {
        fc::RecordHeader rh;
        std::memcpy(&rh, cap.data.data() + at, sizeof rh);
        fc::Prefix p;
        std::memcpy(&p, cap.data.data() + at + sizeof rh, sizeof p);
        Rec r;
        r.type = rh.type, r.length = rh.length, r.seq = rh.seq, r.frame = p.frame, r.role = p.role;
        r.body = cap.data.data() + at + sizeof rh + sizeof p;
        r.size = rh.length - static_cast<std::uint32_t>(sizeof p);
        cap.recs.push_back(r);
        at += sizeof rh + ((static_cast<std::size_t>(rh.length) + 7) & ~static_cast<std::size_t>(7));
    }
    return true;
}

void dump_qword(const char *label, const std::uint8_t *p, std::size_t avail) {
    std::printf("      %s ", label);
    if (avail < 16) {
        std::printf("(missing)\n");
        return;
    }
    for (int i = 0; i < 16; ++i) std::printf("%02X%s", p[i], i % 4 == 3 && i < 15 ? " " : "");
    std::printf("\n");
}

int cmd_replay(const Cap &cap, bool native) {
    Bytes out;
    if (!replay(cap, native, false, out)) return 2;
    Cap mine;
    parse_mem(out, mine);
    const std::vector<Call> want = calls_of(cap), got = calls_of(mine);
    std::printf("%s replay: recorded %llu VU1 programs, replayed %llu\n", native ? "native" : "translated", static_cast<unsigned long long>(want.size()), static_cast<unsigned long long>(got.size()));
    std::map<std::uint32_t, std::uint64_t> shown, bad, total;
    std::uint64_t mismatches = 0, bytes_ok = 0;
    for (std::size_t i = 0; i < want.size() && i < got.size(); ++i) {
        const Call &a = want[i], &b = got[i];
        ++total[a.pc];
        std::size_t diff = 0;
        const std::size_t n = std::min(a.out.size(), b.out.size());
        while (diff < n && a.out[diff] == b.out[diff]) ++diff;
        if (diff == n && a.out.size() == b.out.size() && a.pc == b.pc) {
            bytes_ok += n;
            continue;
        }
        ++mismatches;
        ++bad[a.pc];
        if (shown[a.pc]++) continue;
        std::printf("MISMATCH program %04X (call %llu, frame %u, recorded as %s, replayed pc %04X): recorded %llu B, replayed %llu B, first difference at byte %llu (qword %llu, +%llu)\n", a.pc,
                    static_cast<unsigned long long>(i), a.frame, mode_name(a.mode), b.pc, static_cast<unsigned long long>(a.out.size()), static_cast<unsigned long long>(b.out.size()),
                    static_cast<unsigned long long>(diff), static_cast<unsigned long long>(diff / 16), static_cast<unsigned long long>(diff % 16));
        const std::size_t q = diff & ~static_cast<std::size_t>(15);
        dump_qword("recorded", a.out.data() + q, a.out.size() > q ? a.out.size() - q : 0);
        dump_qword("replayed", b.out.data() + q, b.out.size() > q ? b.out.size() - q : 0);
    }
    if (want.size() != got.size()) std::printf("program count differs (%llu recorded, %llu replayed)\n", static_cast<unsigned long long>(want.size()), static_cast<unsigned long long>(got.size()));
    std::printf("per program: ");
    for (const auto &[pc, n] : total) std::printf("%04X %llu/%llu bad  ", pc, static_cast<unsigned long long>(bad[pc]), static_cast<unsigned long long>(n));
    std::printf("\ntotals: %llu calls, %llu mismatching, %llu PATH1 bytes identical\n", static_cast<unsigned long long>(want.size()), static_cast<unsigned long long>(mismatches),
                static_cast<unsigned long long>(bytes_ok));
    return mismatches || want.size() != got.size() ? 1 : 0;
}

bool write_file(const std::string &path, const void *p, std::size_t n) {
    std::FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    std::fwrite(p, 1, n, f);
    std::fclose(f);
    return true;
}

int cmd_dump(const Cap &cap, std::uint32_t pc, const std::string &dir, bool native) {
    mkdir(dir.c_str(), 0777);
    g_inputs.clear();
    g_input_regs.clear();
    Bytes out;
    if (!replay(cap, native, true, out)) return 2;
    Cap mine;
    parse_mem(out, mine);
    const std::vector<Call> got = calls_of(mine), want = calls_of(cap);
    if (g_inputs.size() != got.size()) std::fprintf(stderr, "warning: %llu inputs for %llu calls\n", static_cast<unsigned long long>(g_inputs.size()), static_cast<unsigned long long>(got.size()));
    unsigned n = 0;
    for (std::size_t i = 0; i < got.size() && i < g_inputs.size(); ++i) {
        if (got[i].pc != pc) continue;
        char base[512];
        std::snprintf(base, sizeof base, "%s/call_%04u", dir.c_str(), n);
        write_file(std::string(base) + "_in.vumem", g_inputs[i].data(), g_inputs[i].size());
        write_file(std::string(base) + "_in.regs", g_input_regs[i].data(), g_input_regs[i].size());
        write_file(std::string(base) + "_out.gif", got[i].out.data(), got[i].out.size());
        if (i < want.size()) write_file(std::string(base) + "_recorded.gif", want[i].out.data(), want[i].out.size());
        std::FILE *t = std::fopen((std::string(base) + ".txt").c_str(), "w");
        if (t) {
            std::fprintf(t, "call %zu of the capture, program %04X key %016llX, recorded as %s, frame %u, TOP %u ITOP %u\nvi:", i, pc, static_cast<unsigned long long>(got[i].key),
                         i < want.size() ? mode_name(want[i].mode) : "?", got[i].frame, got[i].top, got[i].itop);
            for (int k = 0; k < 16; ++k) std::fprintf(t, " %04X", got[i].vi[k]);
            std::fprintf(t, "\n_in.vumem: 16384 bytes of VU1 data memory at the program start; _in.regs: struct Vu0Regs; _out.gif: PATH1 packets the replay made; _recorded.gif: what the device made\n");
            std::fclose(t);
        }
        ++n;
    }
    std::printf("dump: %u calls of program %04X written to %s\n", n, pc, dir.c_str());
    return n ? 0 : 1;
}

int cmd_render(const Cap &cap, const std::string &path) {
    Bytes out;
    if (!replay(cap, true, false, out)) return 2;
    std::vector<std::uint32_t> rgba;
    std::uint32_t w = 0, h = 0;
    if (!ps2::copy_frame(rgba, w, h) || !w || !h) {
        std::fprintf(stderr, "render: the GS has no display picture (PMODE off or no DISPFB)\n");
        return 1;
    }
    std::FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) return 1;
    const bool tga = path.size() > 4 && path.substr(path.size() - 4) == ".tga";
    if (tga) {
        std::uint8_t head[18] = {};
        head[2] = 2, head[12] = static_cast<std::uint8_t>(w), head[13] = static_cast<std::uint8_t>(w >> 8), head[14] = static_cast<std::uint8_t>(h), head[15] = static_cast<std::uint8_t>(h >> 8), head[16] = 24;
        std::fwrite(head, 1, sizeof head, f);
    } else {
        std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    }
    for (std::uint32_t y = 0; y < h; ++y) {
        const std::uint32_t sy = tga ? h - 1 - y : y;
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::uint32_t c = rgba[static_cast<std::size_t>(sy) * w + x];  // R in the low byte
            const std::uint8_t rgb[3] = {static_cast<std::uint8_t>(c), static_cast<std::uint8_t>(c >> 8), static_cast<std::uint8_t>(c >> 16)};
            const std::uint8_t px[3] = {rgb[tga ? 2 : 0], rgb[1], rgb[tga ? 0 : 2]};
            std::fwrite(px, 1, 3, f);
        }
    }
    std::fclose(f);
    std::printf("render: wrote %s (%ux%u)\n", path.c_str(), w, h);
    return 0;
}

// ---- synthetic capture ----
// A one-instruction VU1 program that XGKICKs the GIF packet at the start of VU1 data memory, uploaded and run through VIF1,
// recorded by the real capture code (trigger, snapshot, hooks, file writer).
int cmd_synth(const std::string &dir) {
    setenv("PS2_CAPTURE", "1", 1);
    setenv("PS2_CAPTURE_DIR", dir.c_str(), 1);
    setenv("PS2_CAPTURE_FRAMES", "2", 1);
    setenv("PS2_CAPTURE_MB", "32", 1);
    if (!std::getenv("PS2_GS")) setenv("PS2_GS", "cpu", 1);
    register_generated_vu();
    ps2::init_graphics();
    // hold L1+R1+SELECT for 1 s
    constexpr std::uint16_t combo = (1u << 0) | (1u << 10) | (1u << 11);
    fc::pad_poll(combo);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    fc::pad_poll(combo);
    fc::tick_vblank();  // starts the capture: snapshot of the fresh machine
    if (!fc::on()) {
        std::fprintf(stderr, "synth: capture did not start\n");
        return 1;
    }
    const std::uint32_t nop_hi = 0x000002FF, nop_lo = 0x8000033C, xgkick_vi0 = 0x800006FC;
    std::uint32_t words[16] = {};
    int n = 0;
    words[n++] = 0x4A000000u | (3u << 16);  // MPG 3 instructions at 0
    words[n++] = xgkick_vi0, words[n++] = nop_hi;
    words[n++] = nop_lo, words[n++] = nop_hi | 0x40000000u;  // E bit
    words[n++] = nop_lo, words[n++] = nop_hi;
    words[n++] = 0x6C010000u;  // UNPACK V4-32, 1 qword, VU address 0
    const std::uint64_t tag_lo = 1ull | (1ull << 15) | (1ull << 60);  // NLOOP 1, EOP, PACKED, NREG 1
    words[n++] = static_cast<std::uint32_t>(tag_lo), words[n++] = static_cast<std::uint32_t>(tag_lo >> 32);
    words[n++] = 0xE, words[n++] = 0;  // REGS = A+D
    words[n++] = 0x14000000u;          // MSCAL 0
    // The packet has one qword after the tag, which this UNPACK does not provide: a second UNPACK at address 1
    ps2::vif::transfer(1, reinterpret_cast<const std::uint8_t *>(words), 4);
    const std::uint32_t more[8] = {0x6C010001u, 0x3, 0x0, 0x0 /*PRIM triangle, addr PRIM*/, 0x14000000u, 0, 0, 0};
    // the tag asks for one A+D qword, so the first MSCAL above kicked a tag with a stale body; run it again now that the body is there
    ps2::vif::transfer(1, reinterpret_cast<const std::uint8_t *>(more), 2);
    fc::frame_mark();
    fc::tick_vblank();
    const std::uint32_t again[4] = {0x14000000u, 0, 0, 0};
    ps2::gs::write_privileged(0x12000000u, 1);                                  // PMODE: circuit 1 on
    ps2::gs::write_privileged(0x12000070u, 10u << 9);                           // DISPFB1: base 0, 640 wide, PSMCT32
    ps2::gs::write_privileged(0x12000080u, (639ull << 32) | (447ull << 44));    // DISPLAY1: 640x448
    ps2::vif::transfer(1, reinterpret_cast<const std::uint8_t *>(again), 1);
    fc::frame_mark();
    fc::tick_vblank();  // writes the file
    return fc::on() ? 1 : 0;
}

int usage() {
    std::fprintf(stderr, "usage: capreplay info|replay|native cap.bin\n       capreplay dump cap.bin --program <hex> --out dir [--native]\n       capreplay render cap.bin out.ppm|out.tga\n       capreplay synth out_dir\n");
    return 2;
}

}  // namespace

int main(int argc, char **argv) {
    if (argc < 3) return usage();
    const std::string cmd = argv[1];
    if (cmd == "synth") return cmd_synth(argv[2]);
    Cap cap;
    if (!load(argv[2], cap)) return 2;
    if (cmd == "info") return cmd_info(cap);
    if (cmd == "replay") return cmd_replay(cap, false);
    if (cmd == "native") return cmd_replay(cap, true);
    if (cmd == "dump") {
        std::uint32_t pc = ~0u;
        std::string dir;
        bool native = false;
        for (int i = 3; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--program" && i + 1 < argc) pc = static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 16));
            else if (a == "--out" && i + 1 < argc) dir = argv[++i];
            else if (a == "--native") native = true;
            else return usage();
        }
        if (pc == ~0u || dir.empty()) return usage();
        return cmd_dump(cap, pc, dir, native);
    }
    if (cmd == "render" && argc >= 4) return cmd_render(cap, argv[3]);
    return usage();
}
