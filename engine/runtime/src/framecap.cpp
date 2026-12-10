#include "framecap.hpp"

#include "gs/gs.hpp"
#include "gs/queue.hpp"
#include "hw.hpp"
#include "vif.hpp"
#include "vu_micro.hpp"

#include "ps2/platform.hpp"
#include "ps2/system.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <vector>
#include <atomic>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

namespace ps2::vu {
std::uint32_t top(int unit);
std::uint32_t itop(int unit);
}

namespace ps2::framecap {

std::atomic<bool> g_on{false};

namespace {

enum class Phase { idle, recording, finishing };

std::mutex g_lock;
std::vector<std::uint8_t> g_buf;
std::size_t g_limit = 0;
bool g_memory = false, g_truncated = false, g_vu_thread = false;
std::uint64_t g_seq = 0;
std::uint32_t g_frame = 0, g_frames_wanted = 4, g_index = 0, g_done = 0;
std::atomic<Phase> g_phase{Phase::idle};
const Observer *g_observer = nullptr;

// trigger
std::atomic<std::uint64_t> g_hold_since{0};
std::atomic<bool> g_pad_trigger{false};
bool g_hold_fired = false;

// screenshots
std::atomic<std::uint32_t> g_shots_left{0};
std::atomic<bool> g_periodic{false};
std::uint32_t g_shot_cap = 0, g_periodic_n = 0, g_shot_frame = 0;
constexpr std::uint32_t kMaxShots = 200;

const char *dir() {
    static const std::string d = [] {
        if (const char *e = std::getenv("PS2_CAPTURE_DIR")) return std::string(e);
#ifdef __vita__
        return std::string("ux0:data/gt4vita/capture");
#else
        return std::string("capture");
#endif
    }();
    return d.c_str();
}

void make_dir() {
    std::string path = dir();
    for (std::size_t i = 1; i <= path.size(); ++i)
        if (i == path.size() || path[i] == '/') {
            const std::string part = path.substr(0, i);
            if (part.back() == ':') continue;
            ::mkdir(part.c_str(), 0777);
        }
}

std::uint32_t env_u32(const char *name, std::uint32_t fallback) {
    const char *v = std::getenv(name);
    return v && *v ? static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10)) : fallback;
}

std::uint32_t role_now() {
    switch (gs::queue::role()) {
    case gs::queue::Role::Vu: return 1;
    case gs::queue::Role::Render: return 2;
    default: return 0;
    }
}

// g_lock held. Returns false (and ends the capture as truncated) when the buffer is full.
bool append(std::uint32_t type, const void *a, std::uint32_t an, const void *b = nullptr, std::uint32_t bn = 0) {
    const std::uint32_t length = static_cast<std::uint32_t>(sizeof(Prefix)) + an + bn;
    const std::size_t total = sizeof(RecordHeader) + ((static_cast<std::size_t>(length) + 7) & ~static_cast<std::size_t>(7));
    if (g_buf.size() + total + 64 > g_limit) {
        if (!g_truncated) {
            g_truncated = true;
            g_on.store(false);
            g_phase.store(Phase::finishing);
            const std::uint64_t seq = g_seq++;
            const RecordHeader h{kTruncated, sizeof(Prefix), seq};
            const Prefix p{g_frame, role_now()};
            const auto *hp = reinterpret_cast<const std::uint8_t *>(&h);
            const auto *pp = reinterpret_cast<const std::uint8_t *>(&p);
            g_buf.insert(g_buf.end(), hp, hp + sizeof h);
            g_buf.insert(g_buf.end(), pp, pp + sizeof p);
            std::fprintf(stderr, "[capture] buffer full (%llu MB): capture truncated at frame %u\n", static_cast<unsigned long long>(g_limit >> 20), g_frame);
        }
        return false;
    }
    const RecordHeader h{type, length, g_seq++};
    const Prefix p{g_frame, role_now()};
    const auto *hp = reinterpret_cast<const std::uint8_t *>(&h);
    const auto *pp = reinterpret_cast<const std::uint8_t *>(&p);
    g_buf.insert(g_buf.end(), hp, hp + sizeof h);
    g_buf.insert(g_buf.end(), pp, pp + sizeof p);
    if (an) g_buf.insert(g_buf.end(), static_cast<const std::uint8_t *>(a), static_cast<const std::uint8_t *>(a) + an);
    if (bn) g_buf.insert(g_buf.end(), static_cast<const std::uint8_t *>(b), static_cast<const std::uint8_t *>(b) + bn);
    g_buf.resize(g_buf.size() + (((length + 7) & ~7u) - length), 0);
    return true;
}

void record(std::uint32_t type, const void *a, std::uint32_t an, const void *b = nullptr, std::uint32_t bn = 0) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (!g_on.load()) return;
    append(type, a, an, b, bn);
}

void begin_file(std::uint32_t flags_unused) {
    (void)flags_unused;
    g_buf.clear();
    FileHeader h{};
    std::memcpy(h.magic, kMagic, 8);
    h.version = kVersion;
    h.flags = 0;
    g_buf.resize(sizeof h);
    std::memcpy(g_buf.data(), &h, sizeof h);
    g_seq = 0;
    g_frame = 0;
    g_truncated = false;
}

void start() {
    const std::uint32_t mb = std::max<std::uint32_t>(4, env_u32("PS2_CAPTURE_MB", 96));
    g_frames_wanted = std::max<std::uint32_t>(1, env_u32("PS2_CAPTURE_FRAMES", 4));
    std::fprintf(stderr, "[capture] start %u: %u frames, buffer %u MB, file %s/cap_%03u.bin\n", g_done, g_frames_wanted, mb, dir(), g_done);
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_limit = static_cast<std::size_t>(mb) << 20;
        g_buf = std::vector<std::uint8_t>();
        try {
            g_buf.reserve(g_limit);
        } catch (...) {
            std::fprintf(stderr, "[capture] cannot allocate %u MB: capture cancelled\n", mb);
            g_buf = std::vector<std::uint8_t>();
            g_phase.store(Phase::idle);
            return;
        }
        begin_file(0);
    }
    std::uint32_t version = 0;
    bool vu_thread = false;
    const std::vector<std::uint8_t> blob = capture_state_blob(version, vu_thread);
    g_vu_thread = vu_thread;
    std::lock_guard<std::mutex> lock(g_lock);
    Meta meta{};
    meta.state_version = version;
    meta.vu_thread = vu_thread;
    meta.frames = g_frames_wanted;
    meta.index = g_done;
    meta.ee_frame = frame_count();
    meta.pal = g_options.pal;
    meta.vu1_regs_size = static_cast<std::uint32_t>(sizeof(Vu0Regs));
    append(kMeta, &meta, sizeof meta);
    {
        const std::size_t head = 2 * 16384 + sizeof(Vu0Regs) + 8;
        std::vector<std::uint8_t> v(head);
        std::memcpy(v.data(), g_vu1_code, 16384);
        std::memcpy(v.data() + 16384, g_vu1_mem, 16384);
        std::memcpy(v.data() + 32768, &vu::regs(1), sizeof(Vu0Regs));
        const std::uint32_t tops[2] = {vu::top(1), vu::itop(1)};
        std::memcpy(v.data() + 32768 + sizeof(Vu0Regs), tops, 8);
        append(kSnapVu1, v.data(), static_cast<std::uint32_t>(v.size()));
    }
    std::uint32_t vif[24];
    vif::dump(1, vif);
    append(kSnapVif1, vif, sizeof vif);
    std::uint64_t priv[kPrivRegs];
    gs::dump_privileged(priv);
    append(kSnapGsPriv, priv, sizeof priv);
    append(kSnapState, blob.data(), static_cast<std::uint32_t>(blob.size()));
    g_shot_cap = g_done;
    g_shot_frame = 0;
    g_shots_left.store(g_frames_wanted);
    g_phase.store(Phase::recording);
    g_on.store(true);
}

void write_file() {
    std::vector<std::uint8_t> buf;
    bool truncated;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        buf.swap(g_buf);
        truncated = g_truncated;
    }
    if (truncated) buf[offsetof(FileHeader, flags)] |= kFlagTruncated;
    if (g_vu_thread) buf[offsetof(FileHeader, flags)] |= kFlagVuThread;
    make_dir();
    char path[512];
    std::snprintf(path, sizeof path, "%s/cap_%03u.bin", dir(), g_done);
    if (std::FILE *f = std::fopen(path, "wb")) {
        const std::size_t n = std::fwrite(buf.data(), 1, buf.size(), f);
        std::fclose(f);
        std::fprintf(stderr, "[capture] end file %s %llu bytes%s\n", path, static_cast<unsigned long long>(n), truncated ? " (truncated)" : "");
    } else {
        std::fprintf(stderr, "[capture] end: cannot write %s\n", path);
    }
    ++g_done;
    g_phase.store(Phase::idle);
}

}  // namespace

bool enabled() {
    static const bool on = [] {
        const char *v = std::getenv("PS2_CAPTURE");
        return v && std::strcmp(v, "1") == 0;
    }();
    return on;
}

void vif1_data(const std::uint8_t *data, std::uint32_t qwc) { record(kVif1Data, data, qwc * 16); }

void vif1_write(std::uint32_t reg, std::uint32_t value) {
    const Vif1WriteBody b{reg, value};
    record(kVif1Write, &b, sizeof b);
}

void gif_packet(int path, const std::uint8_t *data, std::uint32_t qwc) {
    const GifBody b{static_cast<std::uint32_t>(path), qwc};
    record(kGif, &b, sizeof b, data, qwc * 16);
}

void gs_priv(std::uint32_t address, std::uint64_t value) {
    const GsPrivBody b{address, 0, value};
    record(kGsPriv, &b, sizeof b);
}

void vu_start(std::uint32_t pc, std::uint32_t mode, std::uint64_t key, std::uint32_t top, std::uint32_t itop, const std::uint16_t *vi) {
    if (g_observer && g_observer->vu_start) g_observer->vu_start(pc);
    VuStartBody b{};
    b.pc = pc;
    b.mode = mode;
    b.top = top;
    b.itop = itop;
    b.key = key;
    std::memcpy(b.vi, vi, sizeof b.vi);
    record(kVuStart, &b, sizeof b);
}

void vu_end(std::uint32_t pc, std::uint32_t tpc) {
    const VuEndBody b{pc, tpc};
    record(kVuEnd, &b, sizeof b);
}

void frame_mark() {
    std::lock_guard<std::mutex> lock(g_lock);
    if (!g_on.load()) return;
    append(kFrame, nullptr, 0);
    ++g_frame;
    if (!g_memory && g_frame >= g_frames_wanted) {
        append(kEnd, nullptr, 0);
        g_on.store(false);
        g_phase.store(Phase::finishing);
    }
}

void tick_vblank() {
    if (!enabled()) return;
    static const std::uint32_t after_s = env_u32("PS2_CAPTURE_AFTER_S", 0);
    static const std::uint32_t shot_s = env_u32("PS2_SHOT_EVERY_S", 0);
    static const std::uint64_t t0 = platform::clock_us();
    static std::uint64_t last_shot = t0;
    static bool after_done = false;
    const std::uint64_t now = platform::clock_us();
    if (g_phase.load() == Phase::finishing) write_file();
    if (shot_s && now - last_shot >= static_cast<std::uint64_t>(shot_s) * 1000000u) {
        last_shot = now;
        g_periodic.store(true);
    }
    if (g_phase.load() != Phase::idle || g_done >= 3) return;
    bool go = false;
    if (g_pad_trigger.exchange(false)) go = true;
    if (after_s && !after_done && now - t0 >= static_cast<std::uint64_t>(after_s) * 1000000u) {
        after_done = true;
        go = true;
    }
    if (go) {
        g_phase.store(Phase::recording);
        start();
    }
}

void pad_poll(std::uint16_t pressed) {
    if (!enabled()) return;
    constexpr std::uint16_t kCombo = (1u << 0) | (1u << 10) | (1u << 11);  // SELECT, L1, R1
    if ((pressed & kCombo) != kCombo) {
        g_hold_since.store(0);
        g_hold_fired = false;
        return;
    }
    const std::uint64_t now = platform::clock_us();
    std::uint64_t since = g_hold_since.load();
    if (!since) {
        g_hold_since.store(now);
        return;
    }
    if (!g_hold_fired && now - since >= 1000000u) {
        g_hold_fired = true;
        g_pad_trigger.store(true);
    }
}

bool screenshot_wanted() { return enabled() && (g_shots_left.load() > 0 || g_periodic.load()); }

namespace {
void write_tga(const char *path, const std::uint8_t *rgba, std::uint32_t w, std::uint32_t h, bool bottom_up) {
    std::FILE *f = std::fopen(path, "wb");
    if (!f) {
        std::fprintf(stderr, "[capture] cannot write %s\n", path);
        return;
    }
    // Uncompressed 24-bit truecolour; origin bottom-left means the first row in the file is the bottom one.
    std::uint8_t head[18] = {};
    head[2] = 2;
    head[12] = static_cast<std::uint8_t>(w), head[13] = static_cast<std::uint8_t>(w >> 8);
    head[14] = static_cast<std::uint8_t>(h), head[15] = static_cast<std::uint8_t>(h >> 8);
    head[16] = 24;
    head[17] = 0;
    // One buffer, one fwrite: a write per row was hundreds of slow card writes.
    std::vector<std::uint8_t> out(sizeof head + static_cast<std::size_t>(w) * h * 3);
    std::memcpy(out.data(), head, sizeof head);
    std::uint8_t *o = out.data() + sizeof head;
    for (std::uint32_t y = 0; y < h; ++y) {
        const std::uint32_t src_y = bottom_up ? y : h - 1 - y;
        const std::uint8_t *p = rgba + static_cast<std::size_t>(src_y) * w * 4;
        for (std::uint32_t x = 0; x < w; ++x, o += 3) {
            o[0] = p[x * 4 + 2];
            o[1] = p[x * 4 + 1];
            o[2] = p[x * 4];
        }
    }
    std::fwrite(out.data(), 1, out.size(), f);
    std::fclose(f);
}
}  // namespace

std::atomic<bool> g_shot_busy{false};

// Encoding and writing run on a short-lived thread so the render thread only pays for one copy of the pixels.
void write_tga_async(const char *path, const std::uint8_t *rgba, std::uint32_t w, std::uint32_t h, bool bottom_up) {
    std::vector<std::uint8_t> copy(rgba, rgba + static_cast<std::size_t>(w) * h * 4);
    std::string p = path;
    g_shot_busy.store(true);
    std::thread([copy = std::move(copy), p = std::move(p), w, h, bottom_up]() {
        write_tga(p.c_str(), copy.data(), w, h, bottom_up);
        std::fprintf(stderr, "[capture] shot %s %ux%u\n", p.c_str(), w, h);
        g_shot_busy.store(false);
    }).detach();
}

void screenshot_submit(const std::uint8_t *rgba, std::uint32_t width, std::uint32_t height, bool bottom_up) {
    if (g_shot_busy.load()) return;  // previous shot still writing: skip this one rather than stall
    make_dir();
    char path[512];
    if (g_shots_left.load() > 0) {
        std::snprintf(path, sizeof path, "%s/cap_%03u_f%u.tga", dir(), g_shot_cap, g_shot_frame++);
        g_shots_left.fetch_sub(1);
        write_tga_async(path, rgba, width, height, bottom_up);
        return;
    }
    if (g_periodic.exchange(false)) {
        if (g_periodic_n >= kMaxShots) return;
        std::snprintf(path, sizeof path, "%s/shot_%04u.tga", dir(), g_periodic_n++);
        write_tga_async(path, rgba, width, height, bottom_up);
    }
}

void set_observer(const Observer *o) { g_observer = o; }

void begin_memory() {
    std::lock_guard<std::mutex> lock(g_lock);
    g_memory = true;
    g_limit = static_cast<std::size_t>(-1) / 2;
    begin_file(0);
    g_on.store(true);
}

std::vector<std::uint8_t> end_memory() {
    std::lock_guard<std::mutex> lock(g_lock);
    g_on.store(false);
    g_memory = false;
    return std::move(g_buf);
}

}
