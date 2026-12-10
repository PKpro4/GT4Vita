// capreplay: offline checks of a frame capture (docs/CAPTURE_FORMAT.md, engine/runtime/src/framecap.cpp).
// Links the real runtime (VIF1, VU1 translated programs, hand-written natives, GIF, GS) from the i386 build.
//   capreplay info cap.bin
//   capreplay replay cap.bin               run with the translated VU1 programs, compare the PATH1 output with the recording
//   capreplay native cap.bin               same with the hand-written programs enabled
//   capreplay dump cap.bin --program <hex addr> --out dir/ [--native]
//   capreplay nativecheck cap.bin          native batch conversion (render::decode_tag/plan_runs) against the GS vertex kick, per path-1 tag
//   capreplay render cap.bin out.(ppm|tga) [--frame n]   replay, then write the GS display picture
//   capreplay synth out_dir                write a small synthetic capture (no game data) through the real capture code
#include "framecap.hpp"
#include "gs/gif.hpp"
#include "gs/gs.hpp"
#include "hw.hpp"
#include "render/render.hpp"
#include "vif.hpp"
#include "vu_micro.hpp"

#include "ps2/system.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include <sys/stat.h>

void register_generated_vu();

// `nativecheck`: the GS rasteriser entry point is wrapped at link time (build.sh: -Wl,--wrap) so the primitives the GS vertex kick logic really produces
// can be recorded instead of drawn. Every other command lets the call through.
namespace ps2::gs { struct State; struct Vertex; }
extern "C" void __real__ZN3ps22gs6raster4drawERKNS0_5StateEPKNS0_6VertexEi(const ps2::gs::State &, const ps2::gs::Vertex *, int);
namespace {
bool g_ref_on = false;
struct RefDraw {
    int needed;
    std::uint32_t prim_type;
    ps2::gs::Vertex v[3];
};
std::vector<RefDraw> g_ref;
}  // namespace
extern "C" void __wrap__ZN3ps22gs6raster4drawERKNS0_5StateEPKNS0_6VertexEi(const ps2::gs::State &s, const ps2::gs::Vertex *v, int needed) {
    if (!g_ref_on) {
        __real__ZN3ps22gs6raster4drawERKNS0_5StateEPKNS0_6VertexEi(s, v, needed);
        return;
    }
    RefDraw d{};
    d.needed = needed;
    d.prim_type = static_cast<std::uint32_t>(s.prim) & 7u;
    for (int i = 0; i < needed && i < 3; ++i) d.v[i] = v[i];
    g_ref.push_back(d);
}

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

std::vector<Bytes> g_inputs, g_input_regs;
std::vector<std::uint64_t> g_start_fed;  // VIF1 bytes fed to the replay when each program started
std::uint64_t g_fed = 0;
bool g_collect_inputs = true;
std::uint32_t g_only_pc = ~0u;  // collect the inputs of this program only (~0: all)
bool replay(const Cap &cap, bool native, bool observe, Bytes &out);
bool parse_mem(const Bytes &bytes, Cap &cap);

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
        ++p.calls, p.out += c.out.size(), p.key = c.key;
        if (c.mode < 3) ++p.modes[c.mode];
    }
    {  // bytes in: from a replay (PS2_GS=none), where the VIF1 data of each program is known exactly. The recording cannot say: with the VU1
       // thread the Vif1Data records run ahead of the VuStart records by the thread's queue.
        setenv("PS2_GS", "none", 1);
        g_start_fed.clear();
        g_collect_inputs = false;
        Bytes out;
        std::fflush(stdout);
        if (replay(cap, true, true, out)) {
            Cap mine;
            parse_mem(out, mine);
            const std::vector<Call> got = calls_of(mine);
            for (std::size_t i = 0; i < got.size() && i < g_start_fed.size(); ++i) progs[got[i].pc].in += g_start_fed[i] - (i ? g_start_fed[i - 1] : 0);
        }
    }
    std::printf("VU1 programs (bytes in = VIF1 data of each Vif1Data record, credited to the first program that starts inside it; from a replay):\n");
    for (const auto &[pc, p] : progs)
        std::printf("  %04X key %016llX: %llu calls (compiled %llu, native %llu, interpreted %llu), %llu B in, %llu B PATH1 out\n", pc, static_cast<unsigned long long>(p.key),
                    static_cast<unsigned long long>(p.calls), static_cast<unsigned long long>(p.modes[0]), static_cast<unsigned long long>(p.modes[1]), static_cast<unsigned long long>(p.modes[2]),
                    static_cast<unsigned long long>(p.in), static_cast<unsigned long long>(p.out));
    return 0;
}

// ---- replay ----

void observe_start(std::uint32_t pc) {
    g_start_fed.push_back(g_fed);
    if (!g_collect_inputs || (g_only_pc != ~0u && pc != g_only_pc)) return;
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
        case fc::kVif1Data: g_fed += r.size, ps2::vif::transfer(1, r.body, r.size / 16); break;
        case fc::kVif1Write: {
            const auto w = get<fc::Vif1WriteBody>(r);
            ps2::vif::write(1, w.reg, w.value);
            break;
        }
        case fc::kGif: {
            const auto g = get<fc::GifBody>(r);
            if (g.path == 3 && !((cap.flags & fc::kFlagVuThread) && r.role == 0)) ps2::gif::render(3, r.body + sizeof g, g.qwc);  // with the VU1 thread PATH3 is recorded twice: role 0 when queued, role 1 in the order the GIF sees it  // PATH1 and PATH2 come out of the replay itself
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
    const std::vector<Call> want_all = calls_of(cap), got_all = calls_of(mine);
    // With the VU1 thread on, the capture starts while the thread still has queued work from before the snapshot, and the record order of
    // thread-crossing events is only approximate: align the two program sequences (banded edit distance on the program counters) and
    // compare only the programs that pair up. Unpaired ones are reported.
    std::vector<Call> want, got;
    std::uint64_t only_rec = 0, only_rep = 0;
    {
        const long n = static_cast<long>(want_all.size()), m = static_cast<long>(got_all.size()), band = 700;
        const long width = 2 * band + 1;
        std::vector<std::uint32_t> cost(static_cast<std::size_t>((n + 1) * width), 0xFFFFFFFFu);
        std::vector<std::uint8_t> how(static_cast<std::size_t>((n + 1) * width), 0);  // 1 pair, 2 skip recorded, 3 skip replayed
        auto at = [&](long i, long j) -> long { const long d = j - i + band; return d < 0 || d >= width ? -1 : i * width + d; };
        cost[static_cast<std::size_t>(at(0, 0))] = 0;
        for (long i = 0; i <= n; ++i)
            for (long j = std::max(0L, i - band); j <= std::min(m, i + band); ++j) {
                const long c = at(i, j);
                if (c < 0 || (i == 0 && j == 0)) continue;
                std::uint32_t best = 0xFFFFFFFFu;
                std::uint8_t h = 0;
                if (i > 0 && j > 0 && at(i - 1, j - 1) >= 0 && cost[static_cast<std::size_t>(at(i - 1, j - 1))] != 0xFFFFFFFFu) {
                    const std::uint32_t v = cost[static_cast<std::size_t>(at(i - 1, j - 1))] + (want_all[static_cast<std::size_t>(i - 1)].pc == got_all[static_cast<std::size_t>(j - 1)].pc ? 0u : 3u);
                    if (v < best) best = v, h = 1;
                }
                if (i > 0 && at(i - 1, j) >= 0 && cost[static_cast<std::size_t>(at(i - 1, j))] != 0xFFFFFFFFu && cost[static_cast<std::size_t>(at(i - 1, j))] + 1 < best) best = cost[static_cast<std::size_t>(at(i - 1, j))] + 1, h = 2;
                if (j > 0 && at(i, j - 1) >= 0 && cost[static_cast<std::size_t>(at(i, j - 1))] != 0xFFFFFFFFu && cost[static_cast<std::size_t>(at(i, j - 1))] + 1 < best) best = cost[static_cast<std::size_t>(at(i, j - 1))] + 1, h = 3;
                cost[static_cast<std::size_t>(c)] = best, how[static_cast<std::size_t>(c)] = h;
            }
        std::vector<std::pair<long, long>> pairs;
        for (long i = n, j = m; i > 0 || j > 0;) {
            const long c = at(i, j);
            const std::uint8_t h = c >= 0 ? how[static_cast<std::size_t>(c)] : 0;
            if (h == 1) { pairs.emplace_back(i - 1, j - 1); --i, --j; }
            else if (h == 2) { ++only_rec; --i; }
            else if (h == 3) { ++only_rep; --j; }
            else break;
        }
        std::reverse(pairs.begin(), pairs.end());
        for (const auto &[i, j] : pairs)
            if (want_all[static_cast<std::size_t>(i)].pc == got_all[static_cast<std::size_t>(j)].pc) {
                want.push_back(want_all[static_cast<std::size_t>(i)]);
                got.push_back(got_all[static_cast<std::size_t>(j)]);
            } else {
                ++only_rec, ++only_rep;
            }
    }
    std::printf("%s replay: recorded %llu VU1 programs, replayed %llu; %llu paired by program counter, %llu only recorded (backlog from before the snapshot / order differences), %llu only replayed\n",
                native ? "native" : "translated", static_cast<unsigned long long>(want_all.size()), static_cast<unsigned long long>(got_all.size()), static_cast<unsigned long long>(want.size()),
                static_cast<unsigned long long>(only_rec), static_cast<unsigned long long>(only_rep));
    std::map<std::uint32_t, std::uint64_t> shown, bad, total;
    std::uint64_t mismatches = 0, bytes_ok = 0, near_calls = 0;
    std::map<std::uint32_t, std::uint64_t> near_bad;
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
        // Float rounding of the device's ARM code against this PC: every 32 bit word within 2 units (or 0.25%% as a float) of the recorded one, same size
        bool near_ok = a.out.size() == b.out.size() && a.pc == b.pc;
        std::uint64_t words_off = 0;
        for (std::size_t k = 0; near_ok && k + 4 <= a.out.size(); k += 4) {
            std::uint32_t x, y;
            std::memcpy(&x, a.out.data() + k, 4);
            std::memcpy(&y, b.out.data() + k, 4);
            if (x != y) {
                ++words_off;
                float fx, fy;
                std::memcpy(&fx, &x, 4);
                std::memcpy(&fy, &y, 4);
                const bool close_float = (x >> 23) != 0 && (x >> 23) < 0xFF && (y >> 23) != 0 && (y >> 23) < 0xFF && std::fabs(fx - fy) <= 2.5e-3f * std::fabs(fx);
                if ((x > y ? x - y : y - x) > 2 && !close_float) near_ok = false;
            }
        }
        if (std::getenv("CAPREPLAY_WORDS") && !near_ok && a.out.size() == b.out.size() && a.pc == b.pc) {
            std::uint64_t off = 0;
            std::uint32_t maxd = 0, first_big = 0xFFFFFFFFu;
            for (std::size_t k = 0; k + 4 <= a.out.size(); k += 4) {
                std::uint32_t x, y;
                std::memcpy(&x, a.out.data() + k, 4);
                std::memcpy(&y, b.out.data() + k, 4);
                if (x != y) { ++off; const std::uint32_t d = x > y ? x - y : y - x; if (d > maxd) maxd = d; if (d > 2 && first_big == 0xFFFFFFFFu) first_big = static_cast<std::uint32_t>(k); }
            }
            std::printf("  call %llu pc %04X: %llu of %llu words differ, max diff %u, first big at byte %u (qword %u word %u) recorded %08X replayed %08X\n", static_cast<unsigned long long>(i), a.pc,
                        static_cast<unsigned long long>(off), static_cast<unsigned long long>(a.out.size() / 4), maxd, first_big, first_big / 16, (first_big % 16) / 4,
                        *reinterpret_cast<const std::uint32_t *>(a.out.data() + first_big), *reinterpret_cast<const std::uint32_t *>(b.out.data() + first_big));
        }
        if (near_ok && diff < n) {
            ++near_calls;
            ++near_bad[a.pc];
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
    std::printf("per program: ");
    for (const auto &[pc, n] : total) std::printf("%04X %llu/%llu bad  ", pc, static_cast<unsigned long long>(bad[pc]), static_cast<unsigned long long>(n));
    std::printf("\nfloat-rounding only (every word within 2 units or 0.25%% as a float, same layout): ");
    for (const auto &[pc, n] : near_bad) std::printf("%04X %llu  ", pc, static_cast<unsigned long long>(n));
    std::printf("\ntotals: %llu calls paired, %llu exact, %llu differ only by float rounding, %llu really mismatching (%.2f%% of paired calls match), %llu PATH1 bytes identical\n",
                static_cast<unsigned long long>(want.size()), static_cast<unsigned long long>(want.size() - mismatches - near_calls), static_cast<unsigned long long>(near_calls),
                static_cast<unsigned long long>(mismatches), want.empty() ? 0.0 : 100.0 * static_cast<double>(want.size() - mismatches) / static_cast<double>(want.size()), static_cast<unsigned long long>(bytes_ok));
    return mismatches ? 1 : 0;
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

// ---- modelcheck ----
// The CPU model of the 27A8 draw stage (render/model.cpp, PS2_RENDER_SHADOW and PS2_RENDER_GPU_XFORM) against the kicks of every 27A8 call of a replay
// (hand-written programs on): the same function the Vita calls on every 16th call, here on all of them, with its `[render-shadow]` / `[render-gpuxf]` lines.
int cmd_modelcheck(const Cap &cap) {
    setenv("PS2_GS", "none", 1);
    setenv("PS2_RENDER_SHADOW", "1", 1);
    setenv("PS2_RENDER_GPU_XFORM", "1", 1);
    setenv("PS2_RENDER_GPUXF_MAX", "100000", 1);
    g_inputs.clear();
    g_input_regs.clear();
    g_only_pc = 0x27A8;
    Bytes out;
    if (!replay(cap, true, true, out)) return 2;
    Cap mine;
    parse_mem(out, mine);
    std::fprintf(stderr, "[modelcheck] the 1-in-16 sample the VU1 hook took during the replay (discarded):\n");
    ps2::render::report();  // the counters start from zero for the full pass below
    std::fprintf(stderr, "[modelcheck] all calls:\n");
    // per call: the path-1 kicks between its VuStart and VuEnd, separately
    std::vector<std::vector<std::vector<std::uint8_t>>> kicks;
    std::vector<std::uint32_t> tops;
    bool open = false, want = false;
    for (const Rec &r : mine.recs) {
        if (r.type == fc::kVuStart) {
            const auto b = get<fc::VuStartBody>(r);
            open = true, want = b.pc == 0x27A8;
            if (want) kicks.emplace_back(), tops.push_back(b.top);
        } else if (r.type == fc::kVuEnd) {
            open = false;
        } else if (r.type == fc::kGif && open && want) {
            const auto g = get<fc::GifBody>(r);
            if (g.path == 1) kicks.back().emplace_back(r.body + sizeof g, r.body + sizeof g + static_cast<std::size_t>(g.qwc) * 16);
        }
    }
    std::printf("modelcheck: %llu calls of program 27A8 (inputs collected %llu)\n", static_cast<unsigned long long>(kicks.size()), static_cast<unsigned long long>(g_inputs.size()));
    for (std::size_t i = 0; i < kicks.size() && i < g_inputs.size(); ++i) {
        const auto *regs = reinterpret_cast<const ps2::Vu0Regs *>(g_input_regs[i].data());
        ps2::render::model_shadow(g_inputs[i].data(), tops[i], kicks[i], reinterpret_cast<const std::uint8_t *>(&regs->vf[0]));
    }
    ps2::render::report();
    return 0;
}

// ---- nativecheck ----
// For every path-1 packet of the recording: cut it into tags like render::split_packet, run the native conversion (render::decode_tag +
// plan_runs) on every geometry tag, feed the same tag to the real GS code (gif::render -> gs vertex kick, PS2_GS=cpu) and compare the
// triangle list the GS would draw with the one the native runs expand to. Offline, needs no VU replay.
const char *tag_shape(std::uint64_t d0, std::uint64_t d1, char *buf, std::size_t n) {
    std::snprintf(buf, n, "flg %u nreg %u PRE %u PRIM %03X regs %03X", static_cast<unsigned>((d0 >> 58) & 3u), static_cast<unsigned>((d0 >> 60) & 15u), static_cast<unsigned>((d0 >> 46) & 1u),
                  static_cast<unsigned>((d0 >> 47) & 0x7FFu), static_cast<unsigned>(d1 & 0xFFFu));
    return buf;
}

bool same_vertex(const ps2::gs::Vertex &a, const ps2::gs::Vertex &b, bool xyzf) {
    return a.x == b.x && a.y == b.y && a.z == b.z && (!xyzf || a.f == b.f) && a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a && std::memcmp(&a.s, &b.s, 4) == 0 && std::memcmp(&a.t, &b.t, 4) == 0 &&
           std::memcmp(&a.q, &b.q, 4) == 0;
}

int cmd_nativecheck(const Cap &cap) {
    setenv("PS2_GS", "cpu", 1);
    register_generated_vu();
    ps2::init_graphics();
    for (const Rec &r : cap.recs)
        if (r.type == fc::kMeta) ps2::g_options.pal = get<fc::Meta>(r).pal != 0;
    for (const Rec &r : cap.recs)
        if (r.type == fc::kSnapState) {
            const Rec *meta = nullptr;
            for (const Rec &m : cap.recs) if (m.type == fc::kMeta) meta = &m;
            if (meta) {
                const auto m = get<fc::Meta>(*meta);
                try { ps2::restore_capture_state(r.body, r.size, m.state_version, m.vu_thread != 0); } catch (const std::exception &e) { std::fprintf(stderr, "snapshot: %s\n", e.what()); }
            }
        }
    std::uint64_t packets = 0, tags = 0, geom = 0, converted = 0, plain = 0, with_adc = 0, mism = 0, tris_ref = 0, tris_nat = 0, ref_nontri = 0, verts_geom = 0, verts_conv = 0;
    std::map<std::string, std::uint64_t> reasons, shapes_not;
    std::uint64_t shown = 0;
    static ps2::gs::Vertex verts[700], planned[3 * 700];
    static std::uint8_t adc[700];
    static ps2::render::Run runs[700];
    static std::uint8_t piece[16 * (1 + 3 * 700) + 16];
    for (const Rec &r : cap.recs) {
        if (r.type != fc::kGif) continue;
        const auto g = get<fc::GifBody>(r);
        const std::uint8_t *data = r.body + sizeof g;
        if (std::getenv("CAPREPLAY_PROGRESS")) std::fprintf(stderr, "gif seq %llu path %u qwc %u\n", static_cast<unsigned long long>(r.seq), g.path, g.qwc);
        if (g.path != 1) continue;  // path 2/3 (texture uploads, the 2D layer) change nothing the path-1 vertex kick depends on, and uploads are slow to replay
        ++packets;
        for (std::uint32_t q = 0; q < g.qwc;) {
            std::uint64_t d0, d1;
            std::memcpy(&d0, data + 16 * static_cast<std::size_t>(q), 8);
            std::memcpy(&d1, data + 16 * static_cast<std::size_t>(q) + 8, 8);
            const std::uint32_t nloop = static_cast<std::uint32_t>(d0 & 0x7FFFu), flg = static_cast<std::uint32_t>(d0 >> 58) & 3u;
            std::uint32_t nreg = static_cast<std::uint32_t>(d0 >> 60) & 0xFu;
            if (!nreg) nreg = 16;
            const std::uint32_t body = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
            if (flg == 3 || q + 1 + body > g.qwc || 1 + body > 1 + 3 * 700 + 8) break;
            const std::uint32_t len = 1 + body;
            ++tags;
            // is it geometry: a register list with a vertex register (XYZF2 4... ids 0x4 XYZ2 0x5 XYZF? see GS: 0x4 XYZF2, 0x5 XYZ2, 0xC XYZF3, 0xD XYZ3)
            bool geometry = false;
            if (flg != 2)
                for (std::uint32_t k = 0; k < nreg && k < 16; ++k) {
                    const std::uint32_t id = static_cast<std::uint32_t>(d1 >> (4 * k)) & 0xFu;
                    if (id == 4 || id == 5 || id == 0xC || id == 0xD) geometry = true;
                }
            else
                geometry = true;
            std::memcpy(piece, data + 16 * static_cast<std::size_t>(q), 16 * static_cast<std::size_t>(len));
            d0 |= 1ull << 15;
            std::memcpy(piece, &d0, 8);
            g_ref.clear();
            g_ref_on = true;
            ps2::gif::render(1, piece, len);
            g_ref_on = false;
            if (geometry) {
                ++geom;
                std::uint32_t n = 0;
                std::uint64_t prim = 0;
                bool xyzf = false;
                char buf[96];
                const int why = ps2::render::decode_tag(piece, len, verts, adc, &n, &prim, &xyzf);
                if (why && std::getenv("CAPREPLAY_REFSHAPE")) {
                    std::string k = "ref draws:";
                    for (const RefDraw &d : g_ref) k += " " + std::to_string(d.needed) + "/p" + std::to_string(d.prim_type);
                    if (k.size() > 60) k.resize(60);
                    std::printf("refshape %s\n", k.c_str());
                }
                if (why) {
                    ++reasons[ps2::render::why_name(why)];
                    ++shapes_not[(flg == 1 && std::getenv("CAPREPLAY_FULLREGS") ? (std::snprintf(buf, sizeof buf, "regs %016llX ", static_cast<unsigned long long>(d1)), std::string(buf)) : std::string()) + std::string(ps2::render::why_name(why)) + " | " + tag_shape(d0, d1, buf, sizeof buf) + " qwc " + std::to_string(len)];
                    verts_geom += n ? n : nloop;
                } else {
                    verts_geom += n;
                    const std::uint32_t type = static_cast<std::uint32_t>(prim) & 7u;
                    bool any = false;
                    for (std::uint32_t i = 0; i < n; ++i) any |= adc[i] != 0;
                    std::uint32_t nv = 0;
                    const std::uint32_t nr = ps2::render::plan_runs(type, verts, adc, n, planned, runs, &nv);
                    if (type == 5 && !any) {
                        ++reasons["fan without ADC (left to the GIF path)"];
                        q += len;
                        continue;
                    }
                    ++converted, verts_conv += n;
                    with_adc += any, plain += !any;
                    std::vector<std::array<ps2::gs::Vertex, 3>> nat;
                    if (!any) {  // old path: whole tag as one strip / list
                        if (type == 3) for (std::uint32_t i = 0; i + 3 <= n; i += 3) nat.push_back({verts[i], verts[i + 1], verts[i + 2]});
                        else for (std::uint32_t i = 2; i < n; ++i) nat.push_back({verts[i - 2], verts[i - 1], verts[i]});
                    } else {
                        for (std::uint32_t k = 0; k < nr; ++k) {
                            const auto &run = runs[k];
                            if (run.type == 3) for (std::uint32_t i = 0; i + 3 <= run.count; i += 3) nat.push_back({planned[run.first + i], planned[run.first + i + 1], planned[run.first + i + 2]});
                            else for (std::uint32_t i = 2; i < run.count; ++i) nat.push_back({planned[run.first + i - 2], planned[run.first + i - 1], planned[run.first + i]});
                        }
                    }
                    std::vector<std::array<ps2::gs::Vertex, 3>> ref;
                    for (const RefDraw &d : g_ref) {
                        if (d.needed == 3) ref.push_back({d.v[0], d.v[1], d.v[2]});
                        else ++ref_nontri;
                    }
                    tris_ref += ref.size(), tris_nat += nat.size();
                    bool ok = ref.size() == nat.size();
                    for (std::size_t i = 0; ok && i < ref.size(); ++i)
                        for (int k = 0; k < 3; ++k) ok = ok && same_vertex(ref[i][static_cast<std::size_t>(k)], nat[i][static_cast<std::size_t>(k)], xyzf);
                    if (!ok) {
                        ++mism;
                        if (shown++ < 5) std::printf("MISMATCH tag %llu (record seq %llu, frame %u, PRIM %03llX, %u vertices, ADC %d): GS drew %llu triangles, native %llu\n", static_cast<unsigned long long>(tags),
                                                     static_cast<unsigned long long>(r.seq), r.frame, static_cast<unsigned long long>(prim), n, any ? 1 : 0, static_cast<unsigned long long>(ref.size()),
                                                     static_cast<unsigned long long>(nat.size()));
                    }
                }
            } else {
                ++plain;  // state tag: not part of the geometry counts
                --plain;
            }
            q += len;
        }
    }
    std::printf("nativecheck: %llu path-1 packets, %llu tags, %llu geometry tags (%llu vertices)\n", static_cast<unsigned long long>(packets), static_cast<unsigned long long>(tags), static_cast<unsigned long long>(geom),
                static_cast<unsigned long long>(verts_geom));
    std::printf("  converted natively: %llu of %llu geometry tags (%.2f%%; %.2f%% of their vertices); %llu without ADC, %llu with ADC\n", static_cast<unsigned long long>(converted), static_cast<unsigned long long>(geom),
                geom ? 100.0 * static_cast<double>(converted) / static_cast<double>(geom) : 0.0, verts_geom ? 100.0 * static_cast<double>(verts_conv) / static_cast<double>(verts_geom) : 0.0,
                static_cast<unsigned long long>(plain), static_cast<unsigned long long>(with_adc));
    std::printf("  triangles: GS vertex kick %llu, native %llu; tags whose triangle lists differ: %llu; non-triangle GS draws in those tags %llu\n", static_cast<unsigned long long>(tris_ref),
                static_cast<unsigned long long>(tris_nat), static_cast<unsigned long long>(mism), static_cast<unsigned long long>(ref_nontri));
    std::printf("  not converted, by reason:\n");
    for (const auto &[k, n] : reasons) std::printf("    %8llu  %s\n", static_cast<unsigned long long>(n), k.c_str());
    std::vector<std::pair<std::uint64_t, std::string>> top;
    for (const auto &[k, n] : shapes_not) top.emplace_back(n, k);
    std::sort(top.rbegin(), top.rend());
    std::printf("  most common tag shapes that were not converted:\n");
    for (std::size_t i = 0; i < top.size() && i < 12; ++i) std::printf("    %8llu  %s\n", static_cast<unsigned long long>(top[i].first), top[i].second.c_str());
    return mism ? 1 : 0;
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
    if (cmd == "modelcheck") return cmd_modelcheck(cap);
    if (cmd == "nativecheck") return cmd_nativecheck(cap);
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
