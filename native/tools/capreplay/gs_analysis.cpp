// gs_analysis: offline GS traffic analysis of a frame capture (separate tool, own main; see docs/PROGRESS.md "GS traffic on real capture").
//   gs_analysis cap.bin
// Replays every recorded GIF packet (all paths, in record order) into the real GS (CPU GS, PS2_GS=cpu) and reports per frame:
//  - frame/display targets (FRAME writes, kicks per target, DISPFB), TEX0 reads of targets
//  - image uploads: bytes written vs bytes that changed GS memory (identical re-uploads), per destination
//  - CLUT loads (TEX0 CLD) and how many repeat the previous load with no upload in between
//  - downloads (TRXDIR 1) and local copies (TRXDIR 2)
#include "framecap.hpp"
#include "gs/gif.hpp"
#include "gs/gs.hpp"
#include "gs/hw/hw.hpp"
#include "gs/queue.hpp"
#include "render/render.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <thread>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <ctime>
#include <dlfcn.h>
#include <sys/time.h>
#include <ucontext.h>
#include <map>
#include <string>
#include <vector>

void register_generated_vu();
namespace fc = ps2::framecap;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

namespace {
struct Rec { u32 type, length, frame, role; const std::uint8_t *body; u32 size; };

std::vector<std::uint8_t> g_data;
std::vector<Rec> g_recs;

bool load(const char *path) {
    std::FILE *f = std::fopen(path, "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    g_data.resize(static_cast<std::size_t>(std::ftell(f)));
    std::fseek(f, 0, SEEK_SET);
    const bool ok = std::fread(g_data.data(), 1, g_data.size(), f) == g_data.size();
    std::fclose(f);
    if (!ok || std::memcmp(g_data.data(), fc::kMagic, 8) != 0) return false;
    std::size_t at = sizeof(fc::FileHeader);
    while (at + sizeof(fc::RecordHeader) <= g_data.size()) {
        fc::RecordHeader rh;
        std::memcpy(&rh, g_data.data() + at, sizeof rh);
        const std::size_t padded = (static_cast<std::size_t>(rh.length) + 7) & ~static_cast<std::size_t>(7);
        if (rh.length < sizeof(fc::Prefix) || at + sizeof rh + padded > g_data.size()) break;
        fc::Prefix p;
        std::memcpy(&p, g_data.data() + at + sizeof rh, sizeof p);
        g_recs.push_back({rh.type, rh.length, p.frame, p.role, g_data.data() + at + sizeof rh + sizeof p, rh.length - static_cast<u32>(sizeof p)});
        at += sizeof rh + padded;
    }
    return true;
}

template <typename T> T get(const Rec &r, std::size_t off = 0) { T v{}; if (off + sizeof v <= r.size) std::memcpy(&v, r.body + off, sizeof v); return v; }

u64 bits(u64 v, int lo, int n) { return (v >> lo) & ((1ull << n) - 1); }

u32 bpp_of(u32 psm) {
    switch (psm) {
    case 0x00: case 0x30: case 0x01: case 0x31: case 0x1B: case 0x24: case 0x2C: return 32;
    case 0x02: case 0x0A: case 0x32: case 0x3A: return 16;
    case 0x13: return 8;
    default: return 4;
    }
}

struct Target {
    u32 bp = 0, bw = 0, psm = 0;
    u32 height = 0;
    u64 kicks[8] = {};   // per frame
    u64 tex_reads[8] = {};
};

struct Upload { u64 bytes = 0, changed_bytes = 0, recs = 0, same_recs = 0, mixed = 0; };

struct PathState { u32 body = 0, total = 0; bool image = false; bool ad = false; u32 nreg = 0; u32 regs_left = 0; u64 desc = 0; u32 loops = 0; u32 flg = 0; };

struct Ctx {
    u64 frame[2] = {}, tex0[2] = {}, scissor[2] = {};
    u64 prim = 0, bitbltbuf = 0, trxpos = 0, trxreg = 0, trxdir = 0;
    u32 xferleft = 0;  // image qwords left in the current transfer
    std::string key; bool hit_target = false;
};

Ctx c;
u64 g_dbg[4][4][2];
PathState ps[4];
std::map<std::string, Target> targets;  // key "bp/bw/psm"
std::map<std::string, Upload> uploads[8];
std::map<std::string, u64> clut_loads[8], clut_in_target[8], copy_draws[8];
struct FrameStat {
    u64 img_bytes = 0, img_changed = 0, img_same_bytes = 0, img_mixed_bytes = 0, p3_img_bytes = 0, p2_img_bytes = 0, p1_img_bytes = 0;
    u64 xfers = 0, xfers_same = 0, hits_target = 0, hits_target_bytes = 0, hits_target_same = 0, hits_target_same_bytes = 0;
    u64 clut = 0, clut_redundant = 0, clut_after_upload = 0, dl = 0, dl_bytes = 0, local = 0, local_bytes = 0, texflush = 0, kicks = 0, fb_switches = 0;
    u64 tex0_changes = 0, tex2 = 0, clut_from_target = 0;
} fs[8];
u32 g_frame = 0;
// content of each upload (any destination): hash of the transfer's data, first frame it was seen in
struct XferSeen { u32 frame; std::string dest; };
std::map<u64, XferSeen> g_seen;
u64 g_hash = 14695981039346656037ull; u64 g_hash_bytes = 0;
struct ContentStat { u64 xfers = 0, bytes = 0, dup_xfers = 0, dup_bytes = 0, dup_prev_frame_bytes = 0, dup_same_dest_bytes = 0; } g_cs[8];

u32 clut_key_last_valid = 0; u64 clut_key_last = 0; bool clut_dirty = true;
u32 last_frame_bp = ~0u;

std::string tkey(u32 bp, u32 bw, u32 psm) { char b[64]; std::snprintf(b, sizeof b, "bp %u bw %u psm %02X", bp, bw, psm); return b; }

u32 target_blocks(const Target &t0) {
    Target t = t0;
    if (t.height > 512) t.height = 448;  // scissor of a clear can say 2048
    // PSMCT32/Z32 page = 32 blocks, 64x32 px; 16-bit page 64x64 px
    const u32 ph = bpp_of(t.psm) == 16 ? 64 : 32;
    return t.bw * ((t.height + ph - 1) / ph) * 32;
}
u32 xfer_blocks(u32 psm, u32 w, u32 h) {
    const u64 bytes = static_cast<u64>(w) * h * bpp_of(psm) / 8;
    return static_cast<u32>((bytes + 255) / 256);
}

// per-record state for upload accounting
struct RecAcc { u64 image_qw = 0; bool kick = false; std::string key; u32 dbp = 0, dpsm = 0, dw = 0, dh = 0, dbw = 0; bool hit_target = false; };

void reg_write(u32 path, u32 reg, u64 v, RecAcc &acc) {
    (void)path;
    switch (reg) {
    case 0x00: c.prim = v; break;
    case 0x4C: case 0x4D: {
        const int i = reg - 0x4C;
        if (c.frame[i] != v) {
            c.frame[i] = v;
        }
        const u32 bp = static_cast<u32>(bits(v, 0, 9)) * 32, bw = static_cast<u32>(bits(v, 16, 6)), psm = static_cast<u32>(bits(v, 24, 6));
        Target &t = targets[tkey(bp, bw, psm)];
        t.bp = bp, t.bw = bw, t.psm = psm;
        const u32 sy = static_cast<u32>(bits(c.scissor[i], 48, 11)) + 1;
        if (sy > t.height) t.height = sy;
        if (bp != last_frame_bp) { ++fs[g_frame].fb_switches; last_frame_bp = bp; }
        break;
    }
    case 0x40: case 0x41: c.scissor[reg - 0x40] = v; break;
    case 0x06: case 0x07: case 0x16: case 0x17: {  // TEX0 / TEX2 (TEX2 loads a CLUT without touching TEX0's texture)
        const int i = reg & 1;
        const bool tex2 = reg >= 0x16;
        const u32 cld = static_cast<u32>(bits(v, 61, 3));
        if (!tex2 && (v & 0x1FFFFFFFFFFFFFFFull) != (c.tex0[i] & 0x1FFFFFFFFFFFFFFFull)) ++fs[g_frame].tex0_changes;
        if (tex2) ++fs[g_frame].tex2; else c.tex0[i] = v;
        if (cld) {
            ++fs[g_frame].clut;
            const u64 key = bits(v, 37, 27);  // cbp cpsm csm csa
            char kb[64];
            std::snprintf(kb, sizeof kb, "cbp %u cpsm %u csm %u csa %u cld %u", static_cast<u32>(bits(v, 37, 14)), static_cast<u32>(bits(v, 51, 4)), static_cast<u32>(bits(v, 55, 1)), static_cast<u32>(bits(v, 56, 5)), cld);
            ++clut_loads[g_frame][kb];
            {
                const u32 cbp = static_cast<u32>(bits(v, 37, 14));
                bool inside = false;
                for (auto &kv : targets) {
                    const Target &t = kv.second;
                    if (!t.height || (t.bp == 6720 && t.bw == 2)) continue;
                    if (cbp >= t.bp && cbp < t.bp + target_blocks(t)) { ++clut_in_target[g_frame][kv.first]; inside = true; break; }
                }
                if (inside) ++fs[g_frame].clut_from_target;
            }
            if (clut_key_last_valid && clut_key_last == key && !clut_dirty) ++fs[g_frame].clut_redundant;
            if (clut_dirty && clut_key_last_valid && clut_key_last == key) ++fs[g_frame].clut_after_upload;
            clut_key_last = key, clut_key_last_valid = 1, clut_dirty = false;
        }
        break;
    }
    case 0x50: c.bitbltbuf = v; break;
    case 0x51: c.trxpos = v; break;
    case 0x52: c.trxreg = v; break;
    case 0x53: {
        c.trxdir = v;
        const u32 dir = static_cast<u32>(v & 3);
        const u32 w = static_cast<u32>(bits(c.trxreg, 0, 12)), h = static_cast<u32>(bits(c.trxreg, 32, 12));
        if (dir == 0) {
            const u32 psm = static_cast<u32>(bits(c.bitbltbuf, 56, 6));
            acc.dbp = static_cast<u32>(bits(c.bitbltbuf, 32, 14)), acc.dpsm = psm, acc.dbw = static_cast<u32>(bits(c.bitbltbuf, 48, 6)), acc.dw = w, acc.dh = h;
            char kb[96];
            std::snprintf(kb, sizeof kb, "dbp %u dbw %u psm %02X %ux%u", acc.dbp, acc.dbw, psm, w, h);
            acc.key = kb; c.key = kb;
            ++fs[g_frame].xfers;
            c.xferleft = static_cast<u32>((static_cast<u64>(w) * h * bpp_of(psm) + 127) / 128);
            g_hash = 14695981039346656037ull, g_hash_bytes = 0;
            // does it hit a render target?
            const u32 nb = xfer_blocks(psm, w, h);
            acc.hit_target = false;
            for (auto &kv : targets) {
                const Target &t = kv.second;
                if (!t.height) continue;
                const u32 tb = target_blocks(t);
                if (acc.dbp < t.bp + tb && t.bp < acc.dbp + nb) { acc.hit_target = true; break; }
            }
            c.hit_target = acc.hit_target;
            if (acc.hit_target) ++fs[g_frame].hits_target;
            // an upload touching the CLUT page invalidates the clut: approximate with the last key's cbp
            if (clut_key_last_valid) {
                const u32 cbp = static_cast<u32>(clut_key_last & 0x3FFF);
                if (cbp >= acc.dbp && cbp < acc.dbp + nb + 1) clut_dirty = true;
            }
        } else if (dir == 1) {
            ++fs[g_frame].dl;
            const u32 psm = static_cast<u32>(bits(c.bitbltbuf, 24, 6));
            fs[g_frame].dl_bytes += static_cast<u64>(w) * h * bpp_of(psm) / 8;
            char kb[96];
            std::snprintf(kb, sizeof kb, "DOWNLOAD sbp %u sbw %u psm %02X %ux%u", static_cast<u32>(bits(c.bitbltbuf, 0, 14)), static_cast<u32>(bits(c.bitbltbuf, 16, 6)), psm, w, h);
            ++uploads[g_frame][kb].recs;
        } else if (dir == 2) {
            ++fs[g_frame].local;
            const u32 psm = static_cast<u32>(bits(c.bitbltbuf, 56, 6));
            fs[g_frame].local_bytes += static_cast<u64>(w) * h * bpp_of(psm) / 8;
            char kb[128];
            std::snprintf(kb, sizeof kb, "LOCAL sbp %u -> dbp %u dbw %u psm %02X %ux%u", static_cast<u32>(bits(c.bitbltbuf, 0, 14)), static_cast<u32>(bits(c.bitbltbuf, 32, 14)), static_cast<u32>(bits(c.bitbltbuf, 48, 6)), psm, w, h);
            ++uploads[g_frame][kb].recs;
        }
        break;
    }
    case 0x3F: ++fs[g_frame].texflush; break;
    case 0x05: case 0x04: {  // XYZ2 / XYZF2 vertex kick
        ++fs[g_frame].kicks;
        const int ctx = static_cast<int>(bits(c.prim, 9, 1));
        const u64 f = c.frame[ctx];
        Target &t = targets[tkey(static_cast<u32>(bits(f, 0, 9)) * 32, static_cast<u32>(bits(f, 16, 6)), static_cast<u32>(bits(f, 24, 6)))];
        ++t.kicks[g_frame];
        if ((c.prim & 7) == 6) {  // sprite: what does it read, where does it go
            char kb[160];
            std::snprintf(kb, sizeof kb, "sprites into bp %u bw %u psm %02X <- tex bp %u bw %u psm %02X tme %u",
                          static_cast<u32>(bits(f, 0, 9)) * 32, static_cast<u32>(bits(f, 16, 6)), static_cast<u32>(bits(f, 24, 6)),
                          static_cast<u32>(bits(c.tex0[ctx], 0, 14)), static_cast<u32>(bits(c.tex0[ctx], 14, 6)), static_cast<u32>(bits(c.tex0[ctx], 20, 6)), static_cast<u32>(bits(c.prim, 4, 1)));
            ++copy_draws[g_frame][kb];
        }
        break;
    }
    default: break;
    }
    (void)acc;
}

// Walks one record's packets; returns image qwords inside; sets acc.kick if any kick/draw.
void walk(u32 path, const std::uint8_t *d, u32 qwc, RecAcc &acc, std::vector<std::pair<u32, u32>> &img_spans) {
    PathState &s = ps[path];
    u32 i = 0;
    while (i < qwc) {
        if (s.body == 0) {
            u64 lo, hi;
            std::memcpy(&lo, d + i * 16, 8);
            std::memcpy(&hi, d + i * 16 + 8, 8);
            ++i;
            s.loops = lo & 0x7FFF, s.flg = (lo >> 58) & 3, s.nreg = (lo >> 60) & 15;
            if (!s.nreg) s.nreg = 16;
            s.desc = hi;
            s.image = s.flg >= 2;
            s.ad = s.flg == 0 && s.nreg == 1 && hi == 0xE;
            if ((lo >> 46) & 1) { c.prim = (lo >> 47) & 0x7FF; }
            u32 body = s.flg == 0 ? s.loops * s.nreg : s.flg == 1 ? (s.loops * s.nreg + 1) / 2 : s.loops;
            if (s.flg == 3) { body = s.loops; s.image = true; }
            s.body = body; s.total = body;
            s.regs_left = 0;
            if (!body) continue;
        }
        const u32 take = std::min(s.body, qwc - i);
        g_dbg[path][s.flg][s.ad ? 1 : 0] += take;
        if (s.image) {
            acc.image_qw += take;
            img_spans.emplace_back(i, take);
            // image data: do not parse
        } else if (s.ad) {
            for (u32 k = 0; k < take; ++k) {
                u64 v, a;
                std::memcpy(&v, d + (i + k) * 16, 8);
                std::memcpy(&a, d + (i + k) * 16 + 8, 8);
                reg_write(path, static_cast<u32>(a & 0xFF), v, acc);
            }
        } else if (s.flg == 1) {
            for (u32 k = 0; k < take * 2; ++k) {
                const u32 dw = (s.total - s.body) * 2 + k;
                const u32 reg = static_cast<u32>((s.desc >> ((dw % s.nreg) * 4)) & 15);
                if (dw < s.loops * s.nreg && (reg == 5 || reg == 4)) reg_write(path, reg, 0, acc);
            }
        } else if (s.flg == 0) {
            // packed non-AD: count XYZ2 (desc 5) / XYZF2 (4) / XYZ3 (0xD) kicks that are not ADC: approximate with all of reg 5/4
            for (u32 k = 0; k < take; ++k) {
                const u32 slot = ((s.total - s.body) + k) % s.nreg;
                const u32 reg = static_cast<u32>((s.desc >> (slot * 4)) & 15);
                if (reg == 5 || reg == 4) { reg_write(path, reg, 0, acc); }
            }
        }
        i += take;
        s.body -= take;
    }
}

struct Sum { u64 v = 0; };
// GSA_PROF=1: SIGPROF sampler (self time by program counter, resolved with dladdr/nm afterwards; perf is not installed here).
std::vector<std::uintptr_t> g_pcs;
void prof_handler(int, siginfo_t *, void *uc) {
    if (g_pcs.size() < g_pcs.capacity()) g_pcs.push_back(static_cast<std::uintptr_t>(static_cast<ucontext_t *>(uc)->uc_mcontext.gregs[REG_EIP]));
}
void prof_start() {
    g_pcs.reserve(4000000);
    struct sigaction sa{};
    sa.sa_sigaction = prof_handler, sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGPROF, &sa, nullptr);
    itimerval it{{0, 1000}, {0, 1000}};
    setitimer(ITIMER_PROF, &it, nullptr);
}
void prof_dump(const char *path) {
    itimerval it{};
    setitimer(ITIMER_PROF, &it, nullptr);
    std::FILE *f = std::fopen(path, "w");
    if (!f) return;
    for (std::uintptr_t pc : g_pcs) {
        Dl_info di;
        if (dladdr(reinterpret_cast<void *>(pc), &di) && di.dli_fname) std::fprintf(f, "%s %lx %s\n", di.dli_fname, static_cast<unsigned long>(pc - reinterpret_cast<std::uintptr_t>(di.dli_fbase)), di.dli_sname ? di.dli_sname : "-");
        else std::fprintf(f, "? %lx -\n", static_cast<unsigned long>(pc));
    }
    std::fclose(f);
}
}  // namespace

extern "C" double ps2_gl_thread_cpu_ms();
extern "C" void ps2_gl_fence();
int main(int argc, char **argv) {
    if (argc < 2 || !load(argv[1])) { std::fprintf(stderr, "usage: gs_analysis cap.bin\n"); return 2; }
    if (!std::getenv("PS2_GS")) setenv("PS2_GS", "none", 1);  // no drawing: memory identity of uploads outside draw targets is exact; PS2_GS=cpu to include draws
    register_generated_vu();
    ps2::init_graphics();
    const Rec *meta = nullptr, *state = nullptr, *priv = nullptr;
    for (const Rec &r : g_recs) {
        if (r.type == fc::kMeta) meta = &r;
        if (r.type == fc::kSnapState) state = &r;
        if (r.type == fc::kSnapGsPriv) priv = &r;
    }
    if (!meta || !state) return 2;
    const auto m = get<fc::Meta>(*meta);
    ps2::g_options.pal = m.pal != 0;
    ps2::restore_capture_state(state->body, state->size, m.state_version, m.vu_thread != 0);
    if (priv) {
        u64 p[19];
        std::memcpy(p, priv->body, sizeof p);
        std::printf("snapshot priv: PMODE %016llX DISPFB1 %016llX DISPLAY1 %016llX DISPFB2 %016llX DISPLAY2 %016llX\n", (unsigned long long)p[0], (unsigned long long)p[7], (unsigned long long)p[8], (unsigned long long)p[9], (unsigned long long)p[10]);
    }
    if (const char *bn = std::getenv("GSA_BENCH")) {
        // Benchmark: replay the captured frames N times (snapshot restored each loop) through the real renderer (use PS2_GS=hw), role-1 PATH3 only.
        // Prints thread CPU time per loop and per frame, and the oracle hashes (GS memory + displayed picture) after every loop.
        const int loops = std::max(1, std::atoi(bn));
        u32 nframes = 0;
        for (const Rec &r : g_recs) nframes = std::max(nframes, r.frame + 1);  // frames 0..N-1 (the last one is cut off)
        const bool norestore = std::getenv("GSA_NORESTORE") != nullptr;  // warm caches: replay again on the end state of the previous loop
        std::vector<double> times;
        const bool vt = m.vu_thread != 0;
        auto cpu_ms = [] { timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; };
        auto hash_all = [](u64 &hm, u64 &hp) {
            hm = hp = 1469598103934665603ull;
            const std::uint8_t *mm = ps2::gs::memory();
            for (u32 k = 0; k < ps2::gs::kMemorySize; ++k) hm = (hm ^ mm[k]) * 1099511628211ull;
            if (const char *mp = std::getenv("GSA_MEMDUMP"))  // GS memory as hashed (before the display read-back of this function), to find which pages two runs disagree on
                if (std::FILE *f = std::fopen(mp, "wb")) { std::fwrite(mm, 1, ps2::gs::kMemorySize, f); std::fclose(f); }
            std::vector<std::uint32_t> rgba;
            u32 w = 0, hh = 0;
            if (ps2::gs::display(rgba, w, hh)) for (std::uint32_t v : rgba) hp = (hp ^ v) * 1099511628211ull;
        };
        double best = 1e30, total = 0;
        const bool native_mode = std::getenv("GSA_NATIVE") != nullptr;  // PS2_RENDERER=native PS2_NATIVE_BATCH=1 as on the device
        if (native_mode) {
            setenv("PS2_RENDERER", "native", 1);
            setenv("PS2_NATIVE_BATCH", "1", 1);
            ps2::gs::queue::render().start(ps2::gs::queue::kRingBytes);
        }
        const bool prof = std::getenv("GSA_PROF") != nullptr;
        for (int it = 0; it < loops; ++it) {
            if (native_mode) {
                // with the render ring on, the state load is a message to the render thread (this thread): run the load on a helper and serve the ring here
                std::atomic<bool> done{false};
                std::thread th([&] { ps2::restore_capture_state(state->body, state->size, m.state_version, vt); done = true; });
                while (!done) ps2::gs::render_pending([](const ps2::gs::DisplayRegs &) {}, 1e9);
                th.join();
            } else {
                ps2::restore_capture_state(state->body, state->size, m.state_version, vt);
            }
            if (prof && it == 1) prof_start();
            const double t0 = cpu_ms(), gl0 = ps2_gl_thread_cpu_ms();
            timespec w0; clock_gettime(CLOCK_MONOTONIC, &w0);
            double vu_ms = 0;
            bool pending = false;
            u32 nposted = 0;
            auto drain = [&] {  // render thread work: serve the ring
                if (!pending) return;
                ps2::gs::render_pending([](const ps2::gs::DisplayRegs &) {}, 1e9);
                pending = false;
            };
            for (const Rec &r : g_recs) {
                if (r.type == fc::kGsPriv) { drain(); const auto w = get<fc::GsPrivBody>(r); ps2::gs::write_privileged(w.address, w.value); continue; }
                if (r.type != fc::kGif) continue;
                const auto g = get<fc::GifBody>(r);
                if (g.path < 1 || g.path > 3 || (g.path == 3 && vt && r.role == 0)) continue;
                if (native_mode && g.path == 1) {
                    // As on the device: the VU thread (role Vu) offers the packet to render::vu_packet; what it consumes becomes batches on the render ring,
                    // what it refuses goes down the ring as a plain GIF packet. The ring is drained after every packet, so the order is the VU thread's order.
                    // The time of vu_packet (VU thread work) is counted apart from the drain (render thread work).
                    const double a = cpu_ms();
                    ps2::gs::queue::role() = ps2::gs::queue::Role::Vu;
                    if (!ps2::render::vu_packet(1, r.body + sizeof g, g.qwc)) ps2::gs::queue::post(ps2::gs::queue::kGif, 1, g.qwc, r.body + sizeof g, g.qwc * 16);
                    vu_ms += cpu_ms() - a;
                    pending = true;
                    if (++nposted % 32 == 0) drain();  // the ring is a FIFO: anything not on it waits for a drain first (below)
                    continue;
                }
                drain();
                ps2::gif::render(g.path, r.body + sizeof g, g.qwc);
            }
            drain();
            ps2::gs::flush_and_wait();
            const double prod_ms = cpu_ms() - t0;  // producer thread CPU (with PS2_GL_THREAD=1: GL calls are on the other thread)
            ps2_gl_fence();  // the GL thread has run everything recorded so far
            timespec w1; clock_gettime(CLOCK_MONOTONIC, &w1);
            const double wall_ms = (w1.tv_sec - w0.tv_sec) * 1e3 + (w1.tv_nsec - w0.tv_nsec) / 1e6, gl_ms = ps2_gl_thread_cpu_ms() - gl0;
            const double dt_all = cpu_ms() - t0, dt = dt_all - vu_ms;
            u64 hm, hp;
            hash_all(hm, hp);
            u64 hs = 0;
            if (std::getenv("GSA_SYNC")) {  // GSA_SYNC=1: also the hash of GS memory after every GPU-held page was read back (RAM may lag the GPU by when downloads happen, batching moves that)
                ps2::gs::hw::before_read(0, ps2::gs::kMemorySize);
                hs = 1469598103934665603ull;
                const std::uint8_t *mm = ps2::gs::memory();
                for (u32 k = 0; k < ps2::gs::kMemorySize; ++k) hs = (hs ^ mm[k]) * 1099511628211ull;
                if (const char *mp = std::getenv("GSA_MEMDUMP"))  // and the synced memory next to it (<path>.sync)
                    if (std::FILE *f = std::fopen((std::string(mp) + ".sync").c_str(), "wb")) { std::fwrite(mm, 1, ps2::gs::kMemorySize, f); std::fclose(f); }
            }
            if (it > 0) { best = std::min(best, dt); total += dt; times.push_back(dt); }
            if (native_mode) std::printf("  (VU-thread decode %.2f ms/frame, not counted)\n", vu_ms / std::max(1u, nframes));
            if (ps2_gl_thread_cpu_ms() > 0) std::printf("  (GL thread on: producer %.2f ms/frame CPU, GL thread %.2f ms/frame CPU, wall %.2f ms/frame)\n", prod_ms / std::max(1u, nframes), gl_ms / std::max(1u, nframes), wall_ms / std::max(1u, nframes));
            std::printf("loop %2d: %.2f ms CPU (%.2f ms/frame over %u frames) mem %016llX pic %016llX", it, dt, dt / std::max(1u, nframes), nframes, (unsigned long long)hm, (unsigned long long)hp);
            if (std::getenv("GSA_SYNC")) std::printf(" synced %016llX", (unsigned long long)hs);
            std::printf("\n");
        }
        if (const char *pp = std::getenv("GSA_PPM")) {  // the displayed picture of the last loop as PPM
            std::vector<std::uint32_t> rgba;
            u32 w = 0, hh = 0;
            if (ps2::gs::display(rgba, w, hh)) if (std::FILE *f = std::fopen(pp, "wb")) {
                std::fprintf(f, "P6\n%u %u\n255\n", w, hh);
                for (std::uint32_t v : rgba) { const unsigned char px[3] = {(unsigned char)v, (unsigned char)(v >> 8), (unsigned char)(v >> 16)}; std::fwrite(px, 1, 3, f); }
                std::fclose(f);
            }
        }
        if (native_mode) ps2::render::report();
        if (std::getenv("GSA_STATS")) ps2::gs::stats();
        if (prof) prof_dump(std::getenv("GSA_PROF"));
        if (loops > 1) {
            std::sort(times.begin(), times.end());
            const double med = times[times.size() / 2], nf = std::max(1u, nframes);
            std::printf("BENCH loops 1..%d (%u frames/loop%s): min %.2f ms/frame, median %.2f ms/frame, avg %.2f ms/frame\n", loops - 1, nframes, norestore ? ", warm" : "", best / nf, med / nf, total / (loops - 1) / nf);
        }
        return 0;
    }
    // where each GIF path stood inside a tag when the snapshot was taken
    for (int path = 1; path <= 3; ++path) {
        u32 flg, nloop, loop, nreg, reg;
        u64 regs;
        bool ad;
        if (!ps2::gif::path_state(path, flg, nloop, loop, nreg, reg, regs, ad)) continue;
        PathState &st = ps[path];
        st.flg = flg, st.nreg = nreg, st.loops = nloop, st.desc = regs;
        st.image = flg >= 2;
        st.ad = flg == 0 && nreg == 1 && regs == 0xE;
        const u32 total = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        const u32 done = flg == 0 ? loop * nreg + reg : flg == 1 ? (loop * nreg + reg) / 2 : loop;
        st.total = total, st.body = total > done ? total - done : 0;
        std::printf("snapshot: path %d is inside a tag (flg %u nloop %u loop %u nreg %u reg %u): %u qwords left\n", path, flg, nloop, loop, nreg, reg, st.body);
    }
    // seed the CPU-side register mirror from the snapshot GS state
    for (int i = 0; i < 2; ++i) {
        c.frame[i] = ps2::gs::g_state.ctx[i].frame, c.tex0[i] = ps2::gs::g_state.ctx[i].tex0, c.scissor[i] = ps2::gs::g_state.ctx[i].scissor;
    }
    c.prim = ps2::gs::g_state.prim, c.bitbltbuf = ps2::gs::g_state.bitbltbuf, c.trxreg = ps2::gs::g_state.trxreg;
    // pre-register the snapshot targets
    for (int i = 0; i < 2; ++i) {
        RecAcc a;
        reg_write(0, 0x4C + i, c.frame[i], a);
    }
    const u32 mem_size = ps2::gs::kMemorySize;
    std::vector<std::uint8_t> before(mem_size);
    u32 frame_idx = 0;
    u64 nrec = 0, dbgn = 0, p3_dup_qwords = 0;
    const bool vu_thread = m.vu_thread != 0;
    std::map<u32, std::vector<std::pair<u32, u64>>> dispfb;  // frame -> (addr, value)
    u64 same_total_bytes = 0, img_total = 0;
    struct XferRow { u64 bytes = 0, same = 0, n = 0, nsame = 0; };
    std::map<std::string, XferRow> by_key;
    for (const Rec &r : g_recs) {
        if (r.type == fc::kFrame) { ++frame_idx; continue; }
        if (!(++nrec % 1000)) std::fprintf(stderr, "record %llu of %zu\n", (unsigned long long)nrec, g_recs.size());
        g_frame = std::min<u32>(r.frame, 7);
        if (r.type == fc::kGsPriv) {
            const auto w = get<fc::GsPrivBody>(r);
            dispfb[g_frame].emplace_back(w.address, w.value);
            ps2::gs::write_privileged(w.address, w.value);
            continue;
        }
        if (r.type != fc::kGif) continue;
        const auto g = get<fc::GifBody>(r);
        if (g.path < 1 || g.path > 3) continue;
        // With the VU1 thread on, PATH3 is recorded twice: role 0 (emulation thread, when the packet is queued) and role 1 (VU thread, after the
        // MSKPATH3 hold logic = the order the GIF really sees). Only role 1 is the GS stream (role 0 would duplicate and interleave it).
        if (g.path == 3 && vu_thread && r.role == 0) { p3_dup_qwords += g.qwc; continue; }
        const std::uint8_t *d = r.body + sizeof g;
        // Replay a copy of the packet's pre-state: need acc info first, so walk once with a dry run on saved state
        RecAcc acc;
        Ctx saved_c = c;
        PathState saved_ps = ps[g.path];
        std::vector<std::pair<u32, u32>> spans;
        const u32 saved_clut_dirty = clut_dirty;
        // dry: we need the destination before applying; the walk itself updates the mirror, which is what we want. Snapshot memory first.
        std::memcpy(before.data(), ps2::gs::memory(), mem_size);
        if (std::getenv("GSA_TRACE") && g.path == 3 && ++dbgn < 40) std::printf("rec seq? p3 qwc %u body_before %u flg %u\n", g.qwc, ps[3].body, ps[3].flg);
        walk(g.path, d, g.qwc, acc, spans);
        (void)saved_c; (void)saved_ps; (void)saved_clut_dirty;
        ps2::gif::render(g.path, d, g.qwc);
        for (const auto &sp : spans) {
            for (u32 k = 0; k < sp.second && c.xferleft; ++k, --c.xferleft) {
                u64 q[2];
                std::memcpy(q, d + (sp.first + k) * 16, 16);
                g_hash = (g_hash ^ q[0]) * 1099511628211ull;
                g_hash = (g_hash ^ q[1]) * 1099511628211ull;
                g_hash_bytes += 16;
                if (c.xferleft == 1) {
                    ContentStat &cs = g_cs[g_frame];
                    ++cs.xfers;
                    cs.bytes += g_hash_bytes;
                    auto it = g_seen.find(g_hash ^ g_hash_bytes);
                    if (it != g_seen.end()) {
                        ++cs.dup_xfers;
                        cs.dup_bytes += g_hash_bytes;
                        if (it->second.frame + 1 == g_frame || it->second.frame == g_frame) cs.dup_prev_frame_bytes += g_hash_bytes;
                        if (it->second.dest == c.key) cs.dup_same_dest_bytes += g_hash_bytes;
                    } else {
                        g_seen[g_hash ^ g_hash_bytes] = {g_frame, c.key};
                    }
                }
            }
        }
        if (acc.image_qw) {
            const std::uint8_t *after = ps2::gs::memory();
            u64 changed = 0;
            const std::uint32_t *a32 = reinterpret_cast<const std::uint32_t *>(after), *b32 = reinterpret_cast<const std::uint32_t *>(before.data());
            for (u32 k = 0; k < mem_size / 4; ++k) changed += a32[k] != b32[k];
            const u64 bytes = acc.image_qw * 16, cb = changed * 4;
            FrameStat &f = fs[g_frame];
            const std::uint64_t kicks_in_rec = 0;
            (void)kicks_in_rec;
            if (g.path == 3) f.p3_img_bytes += bytes; else if (g.path == 2) f.p2_img_bytes += bytes; else f.p1_img_bytes += bytes;
            f.img_bytes += bytes;
            f.img_changed += std::min(cb, bytes);
            const bool same = cb == 0;
            if (same) { f.img_same_bytes += bytes; ++f.xfers_same; }
            if (c.hit_target) { f.hits_target_bytes += bytes; if (same) { ++f.hits_target_same; f.hits_target_same_bytes += bytes; } }
            Upload &u = uploads[g_frame][c.key.empty() ? std::string("?") : c.key];
            u.bytes += bytes, u.changed_bytes += std::min(cb, bytes), ++u.recs;
            if (same) ++u.same_recs;
            XferRow &x = by_key[c.key];
            x.bytes += bytes, ++x.n;
            if (same) { x.same += bytes; ++x.nsame; }
            same_total_bytes += same ? bytes : 0, img_total += bytes;
        }
    }
    for (int a = 1; a < 4; ++a) for (int b = 0; b < 4; ++b) for (int d2 = 0; d2 < 2; ++d2) if (g_dbg[a][b][d2]) std::printf("path %d flg %d ad %d: %llu qwords\n", a, b, d2, (unsigned long long)g_dbg[a][b][d2]);
    {
        // fingerprint of the end state: GS memory (RAM master) and the displayed picture
        ps2::gs::flush_and_wait();
        u64 h = 1469598103934665603ull;
        const std::uint8_t *m = ps2::gs::memory();
        for (u32 k = 0; k < ps2::gs::kMemorySize; ++k) h = (h ^ m[k]) * 1099511628211ull;
        std::vector<std::uint32_t> rgba;
        u32 w = 0, hh = 0;
        u64 h2 = 1469598103934665603ull;
        if (ps2::gs::display(rgba, w, hh)) for (std::uint32_t v : rgba) h2 = (h2 ^ v) * 1099511628211ull;
        std::printf("end state: GS memory hash %016llX, displayed picture %ux%u hash %016llX\n", (unsigned long long)h, w, hh, (unsigned long long)h2);
    }
    if (const char *g = std::getenv("PS2_GS"); g && !std::strcmp(g, "hw")) {
        ps2::gs::flush_and_wait();
        ps2::gs::stats();
    }
    for (u32 f = 0; f < 4; ++f)
        if (g_cs[f].xfers) std::printf("content (any destination): frame %u: %llu transfers %.2f MB; content already uploaded earlier in the capture: %llu transfers %.2f MB (%.1f%%), of which same destination %.2f MB, from this or the previous frame %.2f MB\n", f, (unsigned long long)g_cs[f].xfers, g_cs[f].bytes / 1e6,
                    (unsigned long long)g_cs[f].dup_xfers, g_cs[f].dup_bytes / 1e6, g_cs[f].bytes ? 100.0 * g_cs[f].dup_bytes / g_cs[f].bytes : 0.0, g_cs[f].dup_same_dest_bytes / 1e6, g_cs[f].dup_prev_frame_bytes / 1e6);
    std::printf("PATH3 role-0 duplicate records skipped (VU thread capture): %llu qwords = %.2f MB\n", (unsigned long long)p3_dup_qwords, p3_dup_qwords * 16 / 1e6);
    std::printf("\n==== per frame ====\n");
    for (u32 f = 0; f < 4; ++f) {
        const FrameStat &s = fs[f];
        if (!s.img_bytes && !s.kicks) continue;
        std::printf("frame %u: kicks %llu fb switches %llu | image data %.2f MB (p3 %.2f p2 %.2f p1 %.2f): bytes in records that changed nothing %.2f MB, changed words %.2f MB | transfer records w/ image %llu, fully-identical %llu | hitting a known target: %llu records %.2f MB (identical %llu rec %.2f MB)\n",
                    f, (unsigned long long)s.kicks, (unsigned long long)s.fb_switches, s.img_bytes / 1048576.0, s.p3_img_bytes / 1048576.0, s.p2_img_bytes / 1048576.0, s.p1_img_bytes / 1048576.0,
                    s.img_same_bytes / 1048576.0, s.img_changed / 1048576.0, (unsigned long long)s.xfers, (unsigned long long)s.xfers_same, (unsigned long long)s.hits_target,
                    s.hits_target_bytes / 1048576.0, (unsigned long long)s.hits_target_same, s.hits_target_same_bytes / 1048576.0);
        std::printf("         CLUT loads %llu (same key as previous load and no upload in between: %llu; same key after an upload to its page: %llu) | CLUT loads inside a render target %llu | TEX0 changes %llu (TEX2 writes %llu) | TEXFLUSH %llu | downloads %llu (%.2f MB) | local copies %llu (%.2f MB)\n",
                    (unsigned long long)s.clut, (unsigned long long)s.clut_redundant, (unsigned long long)s.clut_after_upload, (unsigned long long)s.clut_from_target, (unsigned long long)s.tex0_changes, (unsigned long long)s.tex2, (unsigned long long)s.texflush,
                    (unsigned long long)s.dl, s.dl_bytes / 1048576.0, (unsigned long long)s.local, s.local_bytes / 1048576.0);
    }
    std::printf("\nTOTAL image %.2f MB, in records that changed no GS memory word: %.2f MB (%.1f%%)\n", img_total / 1048576.0, same_total_bytes / 1048576.0, img_total ? 100.0 * same_total_bytes / img_total : 0.0);
    std::printf("\n==== render targets (FRAME writes seen, with kicks per frame) ====\n");
    for (auto &kv : targets) {
        const Target &t = kv.second;
        std::printf("  %s height<=%u kicks f0 %llu f1 %llu f2 %llu\n", kv.first.c_str(), t.height, (unsigned long long)t.kicks[0], (unsigned long long)t.kicks[1], (unsigned long long)t.kicks[2]);
    }
    std::printf("\n==== privileged writes (DISPFB/DISPLAY/PMODE) ====\n");
    for (auto &kv : dispfb)
        for (auto &w : kv.second) std::printf("  frame %u addr %08X value %016llX\n", kv.first, w.first, (unsigned long long)w.second);
    std::printf("\n==== upload destinations by total bytes (all frames) ====\n");
    std::vector<std::pair<std::string, XferRow>> rows(by_key.begin(), by_key.end());
    std::sort(rows.begin(), rows.end(), [](auto &a, auto &b) { return a.second.bytes > b.second.bytes; });
    for (std::size_t i = 0; i < rows.size() && i < 25; ++i)
        std::printf("  %-44s %8.2f MB in %llu records, identical %llu records (%.2f MB)\n", rows[i].first.c_str(), rows[i].second.bytes / 1048576.0, (unsigned long long)rows[i].second.n, (unsigned long long)rows[i].second.nsame, rows[i].second.same / 1048576.0);
    std::printf("\n==== CLUT loads by key, frame 1 (top 12) ====\n");
    {
        std::vector<std::pair<std::string, u64>> v(clut_loads[1].begin(), clut_loads[1].end());
        std::sort(v.begin(), v.end(), [](auto &a, auto &b) { return a.second > b.second; });
        for (std::size_t i = 0; i < v.size() && i < 12; ++i) std::printf("  %-48s x%llu\n", v[i].first.c_str(), (unsigned long long)v[i].second);
    }
    std::printf("\n==== CLUT loads whose CBP lies inside a render target, frame 1 ====\n");
    for (auto &kv : clut_in_target[1]) std::printf("  %-32s x%llu (frame 1 total CLUT loads %llu)\n", kv.first.c_str(), (unsigned long long)kv.second, (unsigned long long)fs[1].clut);
    std::printf("\n==== sprite draws (kick counts are per vertex), frame 1, top 25 by count ====\n");
    {
        std::vector<std::pair<std::string, u64>> v(copy_draws[1].begin(), copy_draws[1].end());
        std::sort(v.begin(), v.end(), [](auto &a, auto &b) { return a.second > b.second; });
        for (std::size_t i = 0; i < v.size() && i < 25; ++i) std::printf("  %-90s x%llu\n", v[i].first.c_str(), (unsigned long long)v[i].second);
    }
    std::printf("\n==== downloads / local copies, frame 1 ====\n");
    for (auto &kv : uploads[1])
        if (kv.first.rfind("DOWNLOAD", 0) == 0 || kv.first.rfind("LOCAL", 0) == 0) std::printf("  %-60s x%llu\n", kv.first.c_str(), (unsigned long long)kv.second.recs);
    return 0;
}
