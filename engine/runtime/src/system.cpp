#include "dmac.hpp"
#include "framecap.hpp"
#include "gs/gif.hpp"
#include "vif.hpp"
#include "vu_micro.hpp"
#include "gs/gs.hpp"
#include "gs/hw/hw.hpp"
#include "gs/queue.hpp"
#include "render/render.hpp"
#include "hw.hpp"
#include "iop/iop.hpp"
#include "iop/kernel.hpp"
#include "iop/sif.hpp"
#include "iop/sio2.hpp"
#include "iop/spu2.hpp"
#include "ipu/ipu.hpp"
#include "ps2/disc.hpp"
#include "kernel.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/platform.hpp"
#include "ps2/state.hpp"
#include "ps2/state_request.hpp"
#include "ps2/system.hpp"
#include "ps2/stall.hpp"
#include "ps2/video.hpp"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <cstdlib>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <stdexcept>

namespace ps2 {

Cpu g_cpu;
Options g_options;

namespace {

constexpr std::int64_t kMaxSlice = 20000;

struct Event {
    int id;
    std::uint64_t at;
    std::function<void()> action;
};

std::uint64_t g_base = 0;
std::int64_t g_given = 0;
std::vector<Event> g_events;
bool g_halted = false;
std::string g_halt_reason;
std::uint64_t g_frames = 0;
std::uint64_t g_iop_synced = 0;
bool g_state_request = false;
bool g_resumed = false;
std::atomic<int> g_state_operation{0};
std::mutex g_state_mutex;
std::string g_state_path;
void (*g_state_complete)(bool, bool) = nullptr;

std::atomic<std::uint32_t> g_video_options{0};

std::uint64_t next_event_time() {
    std::uint64_t t = UINT64_MAX;
    for (const Event &e : g_events) t = std::min(t, e.at);
    return t;
}

void run_due_events() {
    sync_iop();
    for (;;) {
        const std::uint64_t t = now();
        auto it = std::min_element(g_events.begin(), g_events.end(), [](const Event &a, const Event &b) { return a.at < b.at; });
        if (it == g_events.end() || it->at > t) return;
        auto action = std::move(it->action);
        g_events.erase(it);
        action();
    }
}

void refill(Cpu &c) {
    const std::uint64_t t = now(), next = next_event_time();
    std::int64_t slice = kMaxSlice;
    if (next != UINT64_MAX) slice = std::clamp<std::int64_t>(static_cast<std::int64_t>(next - std::min(next, t)), 1, kMaxSlice);
    set_budget(c, slice);
}

std::uint64_t frame_cycles() { return kEeClock / (g_options.pal ? 50u : 60u); }

void dump_frame() {
    std::vector<std::uint32_t> rgba;
    std::uint32_t w = 0, h = 0;
    if (!gs::display(rgba, w, h)) return;
    char name[512];
    std::snprintf(name, sizeof name, "%s/frame_%05llu.ppm", g_options.frames_dir.c_str(), static_cast<unsigned long long>(g_frames));
    std::FILE *f = std::fopen(name, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (std::uint32_t p : rgba) {
        const std::uint8_t px[3] = {static_cast<std::uint8_t>(p), static_cast<std::uint8_t>(p >> 8), static_cast<std::uint8_t>(p >> 16)};
        std::fwrite(px, 1, 3, f);
    }
    std::fclose(f);
    // PS2_FRAME_GSMEM=1: also GS memory as GL has it, hashed in 16 pieces of 256 KB, so two
    // renderer paths can be compared where the picture does not show a difference.
    static const bool gsmem = std::getenv("PS2_FRAME_GSMEM") != nullptr;
    if (!gsmem) return;
    gs::hw::before_read(0, gs::kMemorySize);
    std::string line;
    for (std::size_t c = 0; c < 16; ++c) {
        std::uint64_t h = 0xCBF29CE484222325ull;
        for (std::size_t i = c * (gs::kMemorySize / 16); i < (c + 1) * (gs::kMemorySize / 16); ++i) h = (h ^ gs::memory()[i]) * 0x100000001B3ull;
        char part[24];
        std::snprintf(part, sizeof part, " %016llx", static_cast<unsigned long long>(h));
        line += part;
    }
    std::fprintf(stderr, "[gsmem] frame %llu%s\n", static_cast<unsigned long long>(g_frames), line.c_str());
}

// PS2_HASH_EVERY=n prints hashes of EE, IOP and SPU2 RAM, GS memory and VU data memory every n frames,
// so two builds can be compared frame by frame (tools/regress.sh).
void hash_state() {
    static const std::uint64_t every = [] {
        const char *e = std::getenv("PS2_HASH_EVERY");
        return e ? std::strtoull(e, nullptr, 10) : 0ull;
    }();
    if (!every || g_frames % every) return;
    const auto hash = [](const void *data, std::size_t bytes) {
        const auto *p = static_cast<const std::uint8_t *>(data);
        std::uint64_t h = 0xCBF29CE484222325ull;
        for (std::size_t i = 0; i + 8 <= bytes; i += 8) {
            std::uint64_t w;
            std::memcpy(&w, p + i, 8);
            h = (h ^ w) * 0x100000001B3ull;
        }
        return static_cast<unsigned long long>(h);
    };
    std::fprintf(stderr, "[hash] frame %llu ee %016llx iop %016llx spu2 %016llx gs %016llx vu0 %016llx vu1 %016llx\n", static_cast<unsigned long long>(g_frames),
                 hash(g_ram, kRamSize), hash(iop::ram_ptr(0), iop::kRamSize), hash(iop::spu2::ram(), 2u << 20), hash(gs::memory(), gs::kMemorySize),
                 hash(g_vu0_mem, sizeof g_vu0_mem), hash(g_vu1_mem, sizeof g_vu1_mem));
}

void apply_presses() {
    // Once the last press is over the pad is left alone, so the web page's live input works after a scripted start.
    std::uint64_t last = 0;
    for (const Press &p : g_options.presses) last = std::max<std::uint64_t>(last, p.frame + p.frames);
    if (!g_options.presses.empty() && g_frames <= last) {
        std::uint16_t mask = 0;
        std::uint8_t stick = 0;
        for (const Press &p : g_options.presses)
            if (g_frames >= p.frame && g_frames < p.frame + p.frames) {
                mask |= p.buttons;
                stick |= p.stick;
            }
        iop::sio2::set_buttons(0, mask);
        iop::sio2::set_axis(0, 2, (stick & 4u) ? 0x00 : (stick & 8u) ? 0xFF : 0x80);
        iop::sio2::set_axis(0, 3, (stick & 1u) ? 0x00 : (stick & 2u) ? 0xFF : 0x80);
    }
    if (!g_options.axis_presses.empty()) {
        // Outside a hold the stick rests; within one it takes the given tilt.
        std::uint8_t axes[4] = {0x80, 0x80, 0x80, 0x80};
        for (const AxisPress &p : g_options.axis_presses)
            if (g_frames >= p.frame && g_frames < p.frame + p.frames) axes[p.axis] = p.value;
        for (int a = 0; a < 4; ++a) iop::sio2::set_axis(0, a, axes[a]);
    }
}

void time_frames() {
    static const char *spec = std::getenv("PS2_TIME");
    if (!spec) return;
    static const std::uint64_t from = (spec[0] == '+' ? g_frames : 0) + std::strtoull(spec + (spec[0] == '+'), nullptr, 10);
    static const std::uint64_t count = std::strchr(spec, ',') ? std::strtoull(std::strchr(spec, ',') + 1, nullptr, 10) : 500;
    static std::chrono::steady_clock::time_point start;
    if (g_frames == from) {
        gs::flush_and_wait();
        start = std::chrono::steady_clock::now();
    } else if (g_frames == from + count) {
        gs::flush_and_wait();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        std::fprintf(stderr, "[time] frames %llu-%llu: %.2f ms per frame\n", static_cast<unsigned long long>(from), static_cast<unsigned long long>(from + count), ms / static_cast<double>(count));
    }
}

void apply_patches(bool boot) {
    for (const Patch &p : g_options.patches) {
        if (boot ? p.place == 1 : p.place == 0) continue;
        switch (p.bytes) {
        case 1: st8(p.address, static_cast<std::uint8_t>(p.value)); break;
        case 2: st16(p.address, static_cast<std::uint16_t>(p.value)); break;
        case 4: st32(p.address, static_cast<std::uint32_t>(p.value)); break;
        default: st64(p.address, p.value); break;
        }
    }
}

namespace {
// Menus at 30 Hz: the game's main loop waits for D_006186E4 vblanks per turn ("flip cycle", 1 at
// start; the game sets 2 itself in its media scenes and in 30 Hz races). At 1 a menu turn costs
// 100+ ms on the Vita but the game wants 16.7 ms of emulated time, so it runs at a seventh of its
// speed; at 2 each turn spans two vblanks, so the game's own timers, animations and the music
// run twice as fast in real time for the same cost per turn (the number of new pictures per
// second stays the number of turns per second). The UI scales its steps by the flip cycle
// (PlayStation3::RenderLoopGetFlipCycle), as in the game's own 30 Hz scenes. Not in races
// (the GS side saw a race frame in the last 2 s): there the game's value stays. PS2_MENU_FLIP2=0
// turns this off.
void menu_flip_cycle() {
    static const bool enabled = [] {
        const char *v = std::getenv("PS2_MENU_FLIP2");
        return !v || std::strcmp(v, "0") != 0;
    }();
    if (!enabled) return;
    constexpr std::uint32_t kFlipCycle = 0x006186E4u;
    // Only on GT4 (retail SCUS-97328): 0x00107AB8 must be its setter, lui v0,0x62; jr ra; sw a0,-0x791c(v0).
    static const bool is_gt4 = ld32(0x00107AB8u) == 0x3C020062u && ld32(0x00107ABCu) == 0x03E00008u && ld32(0x00107AC0u) == 0xAC4486E4u;
    if (!is_gt4) return;
    static bool forced = false;
    const std::uint64_t seen = g_race_seen_us.load(std::memory_order_relaxed);
    const bool race = seen && platform::clock_us() - seen < 2000000u;
    const std::uint32_t now_value = ld32(kFlipCycle);
    if (race) {
        if (forced && now_value == 2) st32(kFlipCycle, 1);  // back to the game's own value
        forced = false;
    } else if (now_value == 1) {
        st32(kFlipCycle, 2);
        forced = true;
    }
}
}

// PS2_DUMP_RAM=<n>[:path]: after n vblanks of race (the GS side saw a race frame in the last 2 s) the 32 MB of guest RAM and the
// scratchpad go to <path>.ram / <path>.spr (default ux0:data/gt4vita/race or ./race), once. For reading the display list and models
// of a race frame offline (docs/STUDY_DECOMP.md 4.2, level 1 of the native renderer). The files are the owner's game data: never committed.
void dump_ram_in_race() {
    static const char *const spec = std::getenv("PS2_DUMP_RAM");
    if (!spec) return;
    static std::uint64_t race_frames = 0;
    static bool done = false;
    if (done) return;
    const std::uint64_t seen = g_race_seen_us.load(std::memory_order_relaxed);
    if (!seen || platform::clock_us() - seen >= 2000000u) return;
    char *end = nullptr;
    const unsigned long n = std::strtoul(spec, &end, 10);
    if (++race_frames < n) return;
    done = true;
    std::string path = *end == ':' ? std::string(end + 1) : std::string("race");
    for (const char *ext : {".ram", ".spr"}) {
        std::FILE *f = std::fopen((path + ext).c_str(), "wb");
        if (!f) {
            std::fprintf(stderr, "[dump] cannot write %s%s\n", path.c_str(), ext);
            continue;
        }
        if (ext[1] == 'r') std::fwrite(g_ram, 1, kRamSize, f);
        else std::fwrite(g_spr, 1, kScratchpadSize, f);
        std::fclose(f);
        std::fprintf(stderr, "[dump] wrote %s%s\n", path.c_str(), ext);
    }
}

void vblank() {
    ++g_frames;
    dump_ram_in_race();
    menu_flip_cycle();
    time_frames();
    apply_presses();
    apply_patches(false);
    if (g_options.on_vblank) g_options.on_vblank();
    iop::sio2::flush_cards();
    if (g_options.trace_iop_modules && g_frames % 25 == 0) std::fprintf(stderr, "[frame] %llu prims %llu\n", static_cast<unsigned long long>(g_frames), static_cast<unsigned long long>(gs::primitives_drawn()));
    if (!g_options.frames_dir.empty() && g_options.frame_every && g_frames % g_options.frame_every == 0) dump_frame();
    hash_state();
    {
        static std::uint64_t reported = platform::clock_us();
        const std::uint64_t t = platform::clock_us();
        if (t - reported >= 30000000u) {
            reported = t;
            ipu::report();
            report_natives();
        }
    }
    hw::vblank_start();
    framecap::tick_vblank();
    iop::vblank(true);
    schedule(hw::kEventVblankEnd + 100, now() + hblank_cycles() * 22u, [] { iop::vblank(false); });
    kernel::on_vblank_start();
    if (g_options.max_frames && g_frames >= g_options.max_frames) halt("frame limit reached");
    if (g_options.save_state_frame && g_frames == g_options.save_state_frame) g_state_request = true;
    schedule(hw::kEventVblank, now() + frame_cycles(), vblank);
}

void idle(Cpu &c) {
    std::uint64_t next = next_event_time();
    if (next == UINT64_MAX && iop::idle()) {
        halt("deadlock: every thread waits and no event is pending");
        return;
    }
    next = std::min(next, now() + kEeClock / 2000);
    g_base = std::max(now(), next);
    g_given = 0;
    c.budget = 0;
    run_due_events();
}

}

void save_context(const Cpu &c, ThreadContext &t) {
    std::memcpy(t.r, c.r, sizeof t.r);
    t.hi = c.hi;
    t.lo = c.lo;
    t.sa = c.sa;
    t.pc = c.pc & ~kUnwind;
    std::memcpy(t.f, c.f, sizeof t.f);
    t.facc = c.facc;
    t.fcr31 = c.fcr31;
}

void load_context(Cpu &c, const ThreadContext &t) {
    std::memcpy(c.r, t.r, sizeof t.r);
    c.hi = t.hi;
    c.lo = t.lo;
    c.sa = t.sa;
    c.pc = t.pc;
    std::memcpy(c.f, t.f, sizeof t.f);
    c.facc = t.facc;
    c.fcr31 = t.fcr31;
}

std::uint64_t now() { return g_base + static_cast<std::uint64_t>(g_given - g_cpu.budget); }

std::uint64_t hblank_cycles() { return frame_cycles() * 2u / (g_options.pal ? 625u : 525u); }

void set_budget(Cpu &c, std::int64_t cycles) {
    g_base = now();
    g_given = cycles;
    c.budget = static_cast<std::int32_t>(cycles);
}

void schedule(int event, std::uint64_t at, std::function<void()> action) {
    g_events.erase(std::remove_if(g_events.begin(), g_events.end(), [&](const Event &e) { return e.id == event; }), g_events.end());
    g_events.push_back({event, at, std::move(action)});
}

std::uint64_t scheduled_at(int event) {
    for (const Event &e : g_events)
        if (e.id == event) return e.at;
    return UINT64_MAX;
}

bool preempt(Cpu &c) {
    run_due_events();
    refill(c);
    return g_halted || g_state_request || g_state_operation.load(std::memory_order_relaxed) || kernel::must_unwind();
}

void halt(const std::string &reason) {
    if (!g_halted) std::fprintf(stderr, "[ee] halted: %s\n", reason.c_str());
    g_halted = true;
    g_halt_reason = reason;
}

bool halted() { return g_halted; }
const std::string &halt_reason() { return g_halt_reason; }

bool request_state_operation(bool loading, const char *path, void (*complete)(bool, bool)) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (g_state_operation.load(std::memory_order_acquire)) return false;
    g_state_path = path;
    g_state_complete = complete;
    g_state_operation.store(loading ? 2 : 1, std::memory_order_release);
    return true;
}

void set_video_options(std::uint32_t options) { g_video_options.store(options, std::memory_order_relaxed); }
std::uint32_t video_options() { return g_video_options.load(std::memory_order_relaxed); }

namespace {

constexpr char kStateMagic[8] = {'P', 'S', '2', 'S', 'T', 'A', 'T', 'E'};
constexpr std::uint32_t kStateVersion = 6;

std::function<void()> event_action(int id, std::uint64_t at) {
    if (id == hw::kEventVblank) return vblank;
    if (id == hw::kEventVblankEnd + 100) return [] { iop::vblank(false); };
    if (id >= hw::kEventCount) return kernel::alarm_action(id - hw::kEventCount);
    return hw::event_action(id, at);
}

std::atomic<std::uint32_t> g_vu_fence{0};

void sync_vu_thread() {
    if (!gs::queue::vu_active()) return;
    const std::uint32_t seen = g_vu_fence.load();
    gs::queue::vu().post(gs::queue::kVuFence, 0, 0, nullptr, 0);
    while (g_vu_fence.load() == seen) gs::queue::wait(g_vu_fence, seen, "the VU thread (fence)");
}

void machine_state(state::Stream &s) {
    char magic[8];
    std::memcpy(magic, kStateMagic, sizeof magic);
    s.bytes(magic, sizeof magic);
    std::uint32_t version = kStateVersion;
    s.pod(version);
    if (std::memcmp(magic, kStateMagic, sizeof magic) != 0) throw std::runtime_error("not a state file");
    if (version != kStateVersion && !(s.loading() && version >= 2 && version < kStateVersion)) throw std::runtime_error("state file from another version");
    s.set_version(version);
    s.tag("ee");
    s.pod(g_cpu);
    s.bytes(g_ram, kRamSize);
    s.bytes(g_spr, kScratchpadSize);
    s.pod(g_base);
    s.pod(g_given);
    s.pod(g_frames);
    s.pod(g_iop_synced);
    s.pod(g_options.pal);
    s.vec(g_events, [&s](Event &e) {
        s.pod(e.id);
        s.pod(e.at);
        if (s.loading()) e.action = event_action(e.id, e.at);
    });
    kernel::state(s);
    hw::state(s);
    dmac::state(s);
    sync_vu_thread();
    vif::state(s);
    vu::state(s);
    ipu::state(s);
    gs::state(s);
    gif::state(s);
    iop::state(s);
    sif::state(s);
    s.tag("end");
}

}

// Frame capture (framecap.cpp): the sections the VU1/VIF1/GIF/GS replay needs, without the EE and IOP.
std::vector<std::uint8_t> capture_state_blob(std::uint32_t &version, bool &vu_thread) {
    sync_vu_thread();
    vu_thread = gs::queue::vu_active();
    version = kStateVersion;
    state::Writer w;
    w.set_version(kStateVersion);
    vif::state(w);
    vu::state(w);
    gs::state(w);
    gif::state(w);
    return std::move(w.out);
}

void restore_capture_state(const std::uint8_t *data, std::size_t size, std::uint32_t version, bool vu_thread) {
    state::Reader r(data, size);
    r.set_version(version);
    vif::state(r);
    vu::state(r);
    gs::state(r);
    gif::state(r);
    if (vu_thread) vif::adopt_vu_side();
}

bool save_state(const std::string &path) {
    try {
        state::Writer w;
        machine_state(w);
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char *>(w.out.data()), static_cast<std::streamsize>(w.out.size()));
        if (!out) throw std::runtime_error("cannot write " + path);
        std::fprintf(stderr, "[state] saved frame %llu to %s (%llu KB)\n", static_cast<unsigned long long>(g_frames), path.c_str(), static_cast<unsigned long long>(w.out.size() >> 10));
        return true;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[state] cannot save: %s\n", e.what());
        return false;
    }
}

bool load_state(const std::uint8_t *data, std::size_t size) {
    try {
        state::Reader r(data, size);
        machine_state(r);
        g_resumed = true;
        std::fprintf(stderr, "[state] loaded frame %llu\n", static_cast<unsigned long long>(g_frames));
        return true;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[state] cannot load: %s\n", e.what());
        return false;
    }
}

// The whole machine as bytes, and back (PS2_NATIVE_SHADOW: natives.cpp compares a native with
// the translated function it replaces, both run from the same state).
std::vector<std::uint8_t> snapshot_state() {
    state::Writer w;
    machine_state(w);
    return std::move(w.out);
}

void restore_state(const std::vector<std::uint8_t> &data) {
    state::Reader r(data.data(), data.size());
    machine_state(r);
}

bool load_state(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "[state] cannot open %s\n", path.c_str());
        return false;
    }
    const std::vector<std::uint8_t> data{std::istreambuf_iterator<char>(in), {}};
    return load_state(data.data(), data.size());
}

std::uint64_t frame_count() { return g_frames; }

bool load_elf(const std::string &path, std::uint32_t &entry) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return false;
    const std::vector<std::uint8_t> data{std::istreambuf_iterator<char>(file), {}};
    if (data.size() < 52 || std::memcmp(data.data(), "\x7f" "ELF", 4) != 0) return false;
    const auto u32 = [&](std::size_t o) { std::uint32_t v; std::memcpy(&v, data.data() + o, 4); return v; };
    const auto u16 = [&](std::size_t o) { std::uint16_t v; std::memcpy(&v, data.data() + o, 2); return v; };
    entry = u32(24);
    const std::uint32_t phoff = u32(28);
    for (std::uint32_t i = 0; i < u16(44); ++i) {
        const std::size_t ph = phoff + i * u16(42);
        if (u32(ph) != 1) continue;
        const std::uint32_t offset = u32(ph + 4), filesz = u32(ph + 16), memsz = u32(ph + 20);
        if (offset + filesz > data.size() || filesz > memsz) return false;
        if (const std::uint32_t at = u32(ph + 8); (at >> 14) == (kScratchpadBase >> 14)) {
            const std::uint32_t start = at & (kScratchpadSize - 1);
            if (start + memsz > kScratchpadSize) return false;
            std::memcpy(g_spr + start, data.data() + offset, filesz);
            std::memset(g_spr + start + filesz, 0, memsz - filesz);
            continue;
        }
        const std::uint32_t vaddr = physical(u32(ph + 8));
        if (vaddr + memsz > kRamSize) return false;
        std::memcpy(g_ram + vaddr, data.data() + offset, filesz);
        watch_span(vaddr, filesz, "boot:load_exec");
        std::memset(g_ram + vaddr + filesz, 0, memsz - filesz);
    }
    return true;
}

void sync_iop() {
    const PhaseScope phase(kPhaseIop);
    const std::uint64_t t = now();
    if (t > g_iop_synced) {
        iop::run(t - g_iop_synced);
        g_iop_synced = t;
    }
    sif::pump();
}

void request_iop_sync() {
    if (g_cpu.budget > 64) set_budget(g_cpu, 64);
}

void boot(std::uint32_t entry, const std::vector<std::string> &args) {
    init_watch();
    hw::reset();
    kernel::reset();
    if (!g_options.disc_path.empty() && !disc::open(g_options.disc_path))
        std::fprintf(stderr, "[ee] cannot open disc image %s\n", g_options.disc_path.c_str());
    iop::set_trace(g_options.trace_iop_modules, g_options.trace_iop_hle);
    iop::reset();
    std::vector<std::string> guest_args = args;
    if (!guest_args.empty() && guest_args[0].find(':') == std::string::npos) {
        std::string name = guest_args[0].substr(guest_args[0].find_last_of("/\\") + 1);
        for (char &ch : name) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        guest_args[0] = "cdrom0:\\" + name + ";1";
    }
    std::uint32_t argv = 0x00000800u, payload = argv + 4u * static_cast<std::uint32_t>(guest_args.size() + 1);
    for (std::size_t i = 0; i < guest_args.size(); ++i) {
        store<std::uint32_t>(g_ram + argv + 4 * i, payload);
        std::memcpy(g_ram + payload, guest_args[i].c_str(), guest_args[i].size() + 1);
        payload += static_cast<std::uint32_t>(guest_args[i].size() + 1);
    }
    store<std::uint32_t>(g_ram + argv + 4 * guest_args.size(), 0);
    kernel::start_main_thread(entry, 0, static_cast<std::uint32_t>(guest_args.size()), argv);
    apply_patches(true);
    schedule(hw::kEventVblank, frame_cycles(), vblank);
}

int run() {
    Cpu &c = g_cpu;
    if (!g_resumed) set_budget(c, kMaxSlice);
    while (!g_halted) {
        if (const int operation = g_state_operation.load(std::memory_order_acquire)) {
            // Request fields stay immutable until completion; never serialize
            // from the browser thread while the emulated CPUs are running.
            const bool loading = operation == 2;
            const bool success = loading ? load_state(g_state_path) : save_state(g_state_path);
            const auto complete = g_state_complete;
            g_state_operation.store(0, std::memory_order_release);
            if (complete) complete(loading, success);
            // A malformed state may have partially replaced machine memory.
            if (loading && !success) halt("Quick load failed. Reload the player to continue safely.");
            if (g_halted) break;
        }
        if (g_state_request) {
            g_state_request = false;
            save_state(g_options.save_state_path);
        }
        c.pc &= ~kUnwind;
        run_due_events();
        kernel::service(c);
        if (g_halted) break;
        if (c.pc == kIdle) {
            idle(c);
            continue;
        }
        if (c.budget <= 0) refill(c);
        dispatch(c, 0, 0);
    }
    kernel::dump();
    iop::dump();
    sif::dump();
    if (const char *peek = std::getenv("PS2_PEEK")) {
        std::uint32_t at = 0, len = 0;
        if (std::sscanf(peek, "%x,%x", &at, &len) == 2)
            for (std::uint32_t i = 0; i < len; i += 16) {
                std::fprintf(stderr, "[peek] %08X:", at + i);
                for (std::uint32_t j = 0; j < 16 && i + j < len; j += 4) std::fprintf(stderr, " %08X", ld32(at + i + j));
                std::fprintf(stderr, "\n");
            }
    }
    if (const char *path = std::getenv("PS2_DUMP")) {
        if (std::FILE *f = std::fopen(path, "wb")) {
            std::fwrite(g_ram, 1, kRamSize, f);
            std::fwrite(iop::ram_ptr(0), 1, iop::kRamSize, f);
            std::fwrite(iop::spu2::ram(), 2, 1u << 20, f);
            std::fclose(f);
        }
    }
    gs::stats();
    ipu::stats();
    if (const char *path = std::getenv("PS2_DUMP_AUDIO")) iop::spu2::dump_audio(path);
    if (std::getenv("PS2_TRACE_SPU2")) iop::spu2::dump_voices();
    dmac::stats();
    gif::stats();
    vif::stats();
    std::fprintf(stderr, "[ee] stopped after %llu frames, %llu cycles: %s\n",
                 static_cast<unsigned long long>(g_frames), static_cast<unsigned long long>(now()), g_halt_reason.c_str());
    return 0;
}

bool display_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) { return gs::display(rgba, width, height); }
bool attach_window(const WindowTarget &t) { return gs::attach_window(static_cast<int>(t.kind), t.display, t.window, t.surface, t.selector, t.width, t.height); }
void resize_window(std::uint32_t width, std::uint32_t height) { gs::resize_window(width, height); }
bool present_frame() { return gs::present(); }
void init_graphics() { gs::init(); }
void renderer_stats() {
    gs::hw::stats();
    if (gs::queue::active()) gs::render_times();
}
void start_render_thread() { gs::start_thread(); }
void start_vu_thread() { gs::queue::vu().start(gs::queue::kRingBytes); }

std::atomic<double> g_vu_idle_ms{0.0};

double vu_thread_idle_ms() { return g_vu_idle_ms.load(); }
double thread_waited_ms(int role) { return gs::queue::waited_ms(static_cast<gs::queue::Role>(role)); }
std::string thread_waits() { return gs::queue::describe_waits(); }
const char *emulation_waits_on() { return gs::queue::waiting_on(gs::queue::Role::Emulation); }
std::atomic<int> g_ee_phase{kPhaseGame};
std::uint32_t iop_thread_entry() { return __atomic_load_n(&iop::kernel::g_current_entry, __ATOMIC_RELAXED); }
std::uint32_t iop_pc() { return __atomic_load_n(&iop::g_cpu.pc, __ATOMIC_RELAXED); }
std::atomic<const char *> g_render_doing{nullptr};
const char *render_waits_on() { return gs::queue::waiting_on(gs::queue::Role::Render); }
std::atomic<std::uint64_t> g_race_seen_us{0};
std::atomic<const char *> g_vu_doing{nullptr}, g_ipu_doing{nullptr};
const char *vu_waits_on() { return gs::queue::waiting_on(gs::queue::Role::Vu); }
std::uint64_t vu1_interpreted_calls() { return vu::interpreted_calls(); }

namespace {
// Timed profile of the VU1 thread (test 49: the race waits on it, and the sampler, which only
// runs when the VU1 thread's core is free, only ever saw its waits).
struct VuPart {
    const char *what;
    bool wait;
    std::uint64_t us;
};
// Single writer (the VU1 thread), the 30 s report thread only drains with exchange(0): no mutex, no map in the per-program path.
struct PartSlot {
    std::atomic<const char *> what{nullptr};
    std::atomic<std::uint8_t> wait{0};
    std::atomic<std::uint64_t> us{0};
};
constexpr int kPartSlots = 64;
PartSlot g_part_slots[kPartSlots];
std::atomic<int> g_part_count{0};
struct VuProgramSlot {
    std::atomic<std::uint64_t> calls{0}, us{0};
};
VuProgramSlot g_vu_prog_slots[2][2048];
struct VuProgram {
    std::uint64_t calls, us;
};
std::uint64_t g_vu_time_last = 0, g_vu_time_since = 0;
std::atomic<std::uint64_t> g_vu_wait_us{0};
}  // namespace

std::uint64_t vu_charge() {
    const std::uint64_t now = platform::clock_us();
    const char *waiting = gs::queue::waiting_on(gs::queue::Role::Vu);
    const char *doing = g_vu_doing.load(std::memory_order_relaxed);
    if (g_vu_time_last) {
        const std::uint64_t us = now - g_vu_time_last;
        if (waiting) g_vu_wait_us.fetch_add(us, std::memory_order_relaxed);
        const char *what = waiting ? waiting : doing ? doing : "between jobs";
        const std::uint8_t wait = waiting != nullptr;
        const int n = g_part_count.load(std::memory_order_relaxed);
        int i = 0;
        while (i < n && !(g_part_slots[i].what.load(std::memory_order_relaxed) == what && g_part_slots[i].wait.load(std::memory_order_relaxed) == wait)) ++i;
        if (i == n && n < kPartSlots) {
            g_part_slots[n].what.store(what, std::memory_order_relaxed);
            g_part_slots[n].wait.store(wait, std::memory_order_relaxed);
            g_part_count.store(n + 1, std::memory_order_release);
        }
        if (i < kPartSlots) g_part_slots[i].us.fetch_add(us, std::memory_order_relaxed);
    }
    g_vu_time_last = now;
    return now;
}

std::uint64_t vu_last_us() { return g_vu_time_last; }

std::uint64_t vu_waited_us() { return g_vu_wait_us.load(std::memory_order_relaxed); }

void vu_note_program(std::uint32_t pc, bool interpreted, std::uint64_t us) {
    VuProgramSlot &p = g_vu_prog_slots[interpreted ? 1 : 0][(pc & 0x3FFFu) >> 3];
    p.calls.fetch_add(1, std::memory_order_relaxed);
    p.us.fetch_add(us, std::memory_order_relaxed);
}

void report_vu_time() {
    std::vector<VuPart> parts;
    std::vector<std::pair<std::uint32_t, VuProgram>> programs;
    {
        const int n = g_part_count.load(std::memory_order_acquire);
        for (int i = 0; i < n; ++i) {
            const std::uint64_t us = g_part_slots[i].us.exchange(0, std::memory_order_relaxed);
            if (us) parts.push_back({g_part_slots[i].what.load(std::memory_order_relaxed), g_part_slots[i].wait.load(std::memory_order_relaxed) != 0, us});
        }
        for (int k = 0; k < 2; ++k)
            for (int i = 0; i < 2048; ++i) {
                const std::uint64_t calls = g_vu_prog_slots[k][i].calls.exchange(0, std::memory_order_relaxed);
                if (!calls) continue;
                programs.push_back({static_cast<std::uint32_t>(i << 3) | (k ? 0x80000000u : 0u), VuProgram{calls, g_vu_prog_slots[k][i].us.exchange(0, std::memory_order_relaxed)}});
            }
    }
    const std::uint64_t now = platform::clock_us();
    const double span = g_vu_time_since ? static_cast<double>(now - g_vu_time_since) / 1e3 : 0.0;
    g_vu_time_since = now;
    std::sort(parts.begin(), parts.end(), [](const VuPart &a, const VuPart &b) { return a.us > b.us; });
    std::string line;
    char part[160];
    for (const VuPart &p : parts) {
        std::snprintf(part, sizeof part, "%s%s%s %.0f", line.empty() ? "" : ", ", p.wait ? "waits on " : "", p.what, static_cast<double>(p.us) / 1e3);
        line += part;
    }
    std::fprintf(stderr, "[vu] VU1 thread ms since last (timed, over %.0f ms): %s\n", span, line.empty() ? "nothing" : line.c_str());
    std::sort(programs.begin(), programs.end(), [](const auto &a, const auto &b) { return a.second.us > b.second.us; });
    line.clear();
    std::uint64_t total = 0, calls = 0;
    for (const auto &p : programs) total += p.second.us, calls += p.second.calls;
    for (std::size_t i = 0; i < programs.size() && i < 10; ++i) {
        const auto &p = programs[i];
        std::snprintf(part, sizeof part, "%sentry %04X%s %.0f ms in %llu calls (%.0f us each)", i ? "; " : "", p.first & 0x3FFFu, p.first & 0x80000000u ? " interpreted" : "",
                      static_cast<double>(p.second.us) / 1e3, static_cast<unsigned long long>(p.second.calls),
                      static_cast<double>(p.second.us) / static_cast<double>(p.second.calls));
        line += part;
    }
    if (vu::native_calls())
        std::fprintf(stderr, "[vu] hand-written VU1 programs so far: %llu calls, %llu checked against the translated ones, %llu differed%s\n",
                     static_cast<unsigned long long>(vu::native_calls()), static_cast<unsigned long long>(vu::native_checks()),
                     static_cast<unsigned long long>(vu::native_mismatches()), vu::native_mismatches() ? " (see [vu-native] lines)" : "");
    vu::print_native_stats();
    vu::print_debug();
    vu::print_entry_counters();
    vif::unpack_report();
    disc::report();
    gs::queue::spin_report();
    vu::memo_report();
    render::report();
    if (!programs.empty())
        std::fprintf(stderr, "[vu] VU1 programs since last (own time, waits taken out): %.0f ms in %llu calls; slowest: %s\n", static_cast<double>(total) / 1e3,
                     static_cast<unsigned long long>(calls), line.c_str());
}

void run_vu_thread() {
    gs::queue::role() = gs::queue::Role::Vu;
    gs::queue::Ring &in = gs::queue::vu();
    for (;;) {
        gs::queue::Header h;
        const std::uint8_t *payload = nullptr;
        while (in.peek(h, payload)) {
            render::note_other(h.type);
            if (h.type == gs::queue::kVblank && framecap::on()) framecap::frame_mark();
            switch (h.type) {
            case gs::queue::kVif1: {
                const VuDoing doing("VIF1 data (unpacks)");
                vif::transfer(1, payload, h.arg0);
                break;
            }
            case gs::queue::kVif1Write: vif::write(1, h.arg0, h.arg1); break;
            case gs::queue::kGif: {
                const VuDoing doing("GIF packets from the EE (PATH3)");
                gif::transfer(static_cast<int>(h.arg0), payload, h.arg1);
                break;
            }
            case gs::queue::kPath3Idle: gif::vif1_idle(); break;
            case gs::queue::kGifReset:
                gif::drop_held();
                gs::queue::render().post(gs::queue::kGifReset, h.arg0, h.arg1, payload, h.bytes);
                break;
            case gs::queue::kVuReset:
                vif::reset_vu_side();
                vu::reset();
                break;
            case gs::queue::kVuFence:
                g_vu_fence.fetch_add(1);
                gs::queue::notify(g_vu_fence);
                break;
            default: gs::queue::render().post(static_cast<gs::queue::Type>(h.type), h.arg0, h.arg1, payload, h.bytes); break;
            }
            in.pop(h);
        }
        const std::uint64_t start = platform::clock_us();
        in.wait_for_work(50);
        g_vu_idle_ms.store(g_vu_idle_ms.load() + static_cast<double>(platform::clock_us() - start) / 1000.0);
    }
}
void post_present() { gs::post_present(); }

Rendered render_pending(bool surface, const std::function<void(const std::uint32_t *, std::uint32_t, std::uint32_t)> &copy,
                        const std::function<void()> &before_present, double budget_ms) {
    static std::vector<std::uint32_t> frame;
    return gs::render_pending([&](const gs::DisplayRegs &regs) {
        if (before_present) before_present();
        if (surface) {
            gs::present(regs);
            if (!copy) return;
        }
        std::uint32_t width = 0, height = 0;
        if (copy && gs::copy_frame(regs, frame, width, height)) copy(frame.data(), width, height);
    }, budget_ms);
}

void wait_render_work(int timeout_ms) { gs::queue::render().wait_for_work(timeout_ms); }
void wake_render_thread() { gs::queue::render().wake(); }
bool gl_thread_post(void (*fn)()) { return gs::hw::gl_post(fn); }
bool copy_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) { return gs::copy_frame(rgba, width, height); }

bool parse_press(const std::string &spec, Press &press) {
    static const char *const kNames[16] = {"select", "l3", "r3", "start", "up", "right", "down", "left",
                                           "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square"};
    const auto colon = spec.find(':');
    if (colon == std::string::npos) return false;
    press.frame = std::strtoull(spec.c_str(), nullptr, 10);
    std::string rest = spec.substr(colon + 1);
    press.frames = 6;
    const auto second = rest.find(':');
    if (second != std::string::npos) {
        press.frames = static_cast<std::uint32_t>(std::strtoul(rest.c_str() + second + 1, nullptr, 10));
        rest = rest.substr(0, second);
    }
    press.buttons = 0;
    press.stick = 0;
    static const char *const kStick[4] = {"lup", "ldown", "lleft", "lright"};
    std::size_t start = 0;
    while (start <= rest.size()) {
        const auto plus = rest.find('+', start);
        const std::string name = rest.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        int bit = -1;
        for (int i = 0; i < 16; ++i)
            if (name == kNames[i]) bit = i;
        int axis = -1;
        for (int i = 0; i < 4; ++i)
            if (name == kStick[i]) axis = i;
        if (bit < 0 && axis < 0) return false;
        if (bit >= 0) press.buttons |= static_cast<std::uint16_t>(1u << bit);
        else press.stick |= static_cast<std::uint8_t>(1u << axis);
        if (plus == std::string::npos) break;
        start = plus + 1;
    }
    return true;
}

bool load_patches(const std::string &path) {
    std::FILE *f = std::fopen(path.c_str(), "r");
    if (!f) return false;
    unsigned place = 0, bytes = 0;
    unsigned long address = 0;
    unsigned long long value = 0;
    while (std::fscanf(f, "%u %lx %u %llx", &place, &address, &bytes, &value) == 4)
        g_options.patches.push_back({static_cast<std::uint8_t>(place), static_cast<std::uint8_t>(bytes), static_cast<std::uint32_t>(address), value});
    std::fclose(f);
    return true;
}

bool parse_axis(const std::string &spec, AxisPress &press) {
    static const char *const kNames[4] = {"rx", "ry", "lx", "ly"};
    std::size_t at = 0;
    const auto field = [&](std::string &out) {
        const auto colon = spec.find(':', at);
        if (colon == std::string::npos) return false;
        out = spec.substr(at, colon - at);
        at = colon + 1;
        return true;
    };
    std::string frame, axis, value;
    if (!field(frame) || !field(axis)) return false;
    const auto tail = spec.find(':', at);
    value = spec.substr(at, tail == std::string::npos ? std::string::npos : tail - at);
    press.frame = std::strtoull(frame.c_str(), nullptr, 10);
    press.axis = -1;
    for (int i = 0; i < 4; ++i)
        if (axis == kNames[i]) press.axis = i;
    if (press.axis < 0) return false;
    press.value = static_cast<std::uint8_t>(std::strtoul(value.c_str(), nullptr, 0));
    press.frames = 6;
    if (tail != std::string::npos) press.frames = static_cast<std::uint32_t>(std::strtoul(spec.c_str() + tail + 1, nullptr, 10));
    return press.frame || press.frames;
}

double gpu_busy_ms() { return gs::gpu_busy_ms(); }

#ifdef __EMSCRIPTEN__
EM_ASYNC_JS(void, ps2_browser_yield, (), {
    if (!Module.yieldPort) {
        const channel = new MessageChannel();
        Module.yieldWaiters = [];
        channel.port1.onmessage = () => Module.yieldWaiters.shift()();
        Module.yieldPort = channel.port2;
    }
    await new Promise((resolve) => { Module.yieldWaiters.push(resolve); Module.yieldPort.postMessage(0); });
});
void browser_yield() { ps2_browser_yield(); }
#else
void browser_yield() {}
#endif

std::uint64_t frames_run() { return g_frames; }
std::uint64_t primitives_drawn() { return gs::primitives_drawn(); }
void set_pad_buttons(std::uint16_t pressed, int pad) { iop::sio2::set_buttons(pad, pressed); }
void set_pad_axis(int axis, std::uint8_t value, int pad) { iop::sio2::set_axis(pad, axis, value); }
void set_pad_pressure(int button, std::uint8_t value, int pad) { iop::sio2::set_pressure(pad, button, value); }
void set_pad_connected(int pad, bool connected) { iop::sio2::set_connected(pad, connected); }
std::uint16_t pad_rumble(int pad) { return iop::sio2::rumble(pad); }
void set_audio_sink(std::function<void(const std::int16_t *, std::size_t)> sink) { iop::spu2::set_sink(std::move(sink)); }

}
