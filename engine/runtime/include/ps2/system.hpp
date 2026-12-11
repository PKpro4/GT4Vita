#pragma once

#include "cpu.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ps2 {

inline constexpr std::uint64_t kEeClock = 294912000ull;
inline constexpr std::uint32_t kHandlerReturn = 0x00001000u;
inline constexpr std::uint32_t kIdle = 0x00001010u;

extern Cpu g_cpu;

struct Press {
    std::uint64_t frame;
    std::uint32_t frames;
    std::uint16_t buttons;
    std::uint8_t stick = 0;
};

struct Patch {
    std::uint8_t place;
    std::uint8_t bytes;
    std::uint32_t address;
    std::uint64_t value;
};

struct AxisPress {
    std::uint64_t frame;
    std::uint32_t frames;
    int axis;
    std::uint8_t value;
};

struct Options {
    bool trace_syscalls = false;
    bool trace_io = false;
    bool trace_threads = false;
    bool pal = true;
    bool widescreen = false;
    bool rate_forced = false;
    std::uint64_t max_frames = 0;
    std::string misses_path;
    std::string disc_path;
    bool trace_iop_modules = false;
    bool trace_iop_hle = false;
    std::string frames_dir;
    std::uint32_t frame_every = 60;
    std::vector<Press> presses;
    std::vector<AxisPress> axis_presses;
    std::vector<Patch> patches;
    std::function<void()> on_vblank;
    std::function<void(const std::string &name, const std::uint8_t *code, std::size_t size)> on_vu_program;
    std::string memcard_path;
    std::function<void()> on_memcard_saved;
    std::string save_state_path;
    std::uint64_t save_state_frame = 0;
};

extern Options g_options;

struct ThreadContext {
    Reg128 r[32];
    Reg128 hi, lo;
    std::uint32_t sa, pc;
    std::uint32_t f[32];
    std::uint32_t facc, fcr31;
};

void save_context(const Cpu &c, ThreadContext &t);
void load_context(Cpu &c, const ThreadContext &t);

std::uint64_t now();
std::uint64_t hblank_cycles();
void set_budget(Cpu &c, std::int64_t cycles);
void schedule(int event, std::uint64_t at, std::function<void()> action);
std::uint64_t scheduled_at(int event);
bool preempt(Cpu &c);

bool has_code(std::uint32_t pc);
void raise_intc(unsigned cause);
void request_reschedule();
void request_iop_sync();
void sync_iop();

bool load_elf(const std::string &path, std::uint32_t &entry);
void boot(std::uint32_t entry, const std::vector<std::string> &args);
int run();
void halt(const std::string &reason);
bool save_state(const std::string &path);
bool load_state(const std::string &path);
bool load_state(const std::uint8_t *data, std::size_t size);
std::vector<std::uint8_t> snapshot_state();
void restore_state(const std::vector<std::uint8_t> &data);
bool halted();
const std::string &halt_reason();
std::uint64_t frame_count();

bool display_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);

struct WindowTarget {
    enum Kind { X11, Wayland, Canvas, Metal } kind = X11;
    void *display = nullptr;
    std::uint64_t window = 0;
    void *surface = nullptr;
    const char *selector = nullptr;
    std::uint32_t width = 0, height = 0;
};

// Lets the WebGPU renderer present straight to a window or canvas instead of handing frames back.
bool attach_window(const WindowTarget &target);
void resize_window(std::uint32_t width, std::uint32_t height);
bool present_frame();
void init_graphics();
void renderer_stats(); // PS2_GS=hw counters so far, to stderr
void start_render_thread();
void start_vu_thread();
void run_vu_thread();
double vu_thread_idle_ms();
double thread_waited_ms(int role);
// What the emulation thread waits on right now (nullptr while it runs), for the sampler.
const char *emulation_waits_on();
// What the emulation thread does besides game code, for the Vita's sampling profile.
enum EePhase : int { kPhaseGame, kPhaseIpu, kPhaseIop, kPhaseSpu };
std::uint32_t iop_thread_entry();  // for the sampler: entry point of the IOP thread that runs now (0: none)
std::uint32_t iop_pc();  // for the sampler: where the IOP runs now

// What the render thread is doing, for the sampler (a name; nullptr between jobs). Set by
// the render thread's timed parts, the innermost one counting.
extern std::atomic<const char *> g_render_doing;
struct RenderDoing {
    const char *was;
    explicit RenderDoing(const char *what) : was(g_render_doing.load(std::memory_order_relaxed)) { g_render_doing.store(what, std::memory_order_relaxed); }
    ~RenderDoing() { g_render_doing.store(was, std::memory_order_relaxed); }
    RenderDoing(const RenderDoing &) = delete;
    RenderDoing &operator=(const RenderDoing &) = delete;
};
const char *render_waits_on();
// The same for the VU1 thread (VIF1 data, VU1 microcode, GIF packets) and for the IPU's work
// on the emulation thread (commands, input and output), for the sampler.
extern std::atomic<const char *> g_vu_doing, g_ipu_doing;
// platform::clock_us() of the last race frame the GS side recognised (its colour filter), 0: none yet.
extern std::atomic<std::uint64_t> g_race_seen_us;
// VU1 thread timed profile (not sampled): each change of what the thread does or waits on
// charges the time since the previous change to the innermost part (report_vu_time).
std::uint64_t vu_charge();  // returns the clock reading it took
std::uint64_t vu_last_us();  // clock reading of the last vu_charge (VU1 thread only)
std::uint64_t vu_waited_us();  // the VU1 thread's waits so far (to take them out of a program's time)
void vu_note_program(std::uint32_t pc, bool interpreted, std::uint64_t us);
void report_vu_time();
template <std::atomic<const char *> &Slot>
struct Doing {
    const char *was;
    explicit Doing(const char *what) : was(Slot.load(std::memory_order_relaxed)) {
        if constexpr (&Slot == &g_vu_doing) vu_charge();
        Slot.store(what, std::memory_order_relaxed);
    }
    ~Doing() {
        if constexpr (&Slot == &g_vu_doing) vu_charge();
        Slot.store(was, std::memory_order_relaxed);
    }
    Doing(const Doing &) = delete;
    Doing &operator=(const Doing &) = delete;
};
using VuDoing = Doing<g_vu_doing>;
using IpuDoing = Doing<g_ipu_doing>;
const char *vu_waits_on();

// Native versions of hot guest functions (natives.cpp): what they did in the last 30 s.
void report_natives();
extern std::atomic<int> g_ee_phase;
struct PhaseScope {
    int was;
    explicit PhaseScope(int phase) : was(g_ee_phase.load(std::memory_order_relaxed)) { g_ee_phase.store(phase, std::memory_order_relaxed); }
    ~PhaseScope() { g_ee_phase.store(was, std::memory_order_relaxed); }
};
std::uint64_t vu1_interpreted_calls();
void post_present();
enum class Rendered { idle, presented, busy };
Rendered render_pending(bool surface, const std::function<void(const std::uint32_t *rgba, std::uint32_t width, std::uint32_t height)> &copy,
                        const std::function<void()> &before_present, double budget_ms);
void wait_render_work(int timeout_ms);
void wake_render_thread();
// PS2_GL_THREAD: runs fn (the buffer swap) on the GL thread, in order; false = the GL thread is off, run it here.
bool gl_thread_post(void (*fn)());
bool copy_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
bool parse_press(const std::string &spec, Press &press);
bool parse_axis(const std::string &spec, AxisPress &press);
bool load_patches(const std::string &path);
double gpu_busy_ms();
void browser_yield();
std::uint64_t frames_run();
std::uint64_t primitives_drawn();
// pad 0 is the first controller port, pad 1 the second, which starts unplugged
void set_pad_buttons(std::uint16_t pressed, int pad = 0);
void set_pad_axis(int axis, std::uint8_t value, int pad = 0);
void set_pad_pressure(int button, std::uint8_t value, int pad = 0);
void set_pad_connected(int pad, bool connected);
std::uint16_t pad_rumble(int pad = 0);
void set_audio_sink(std::function<void(const std::int16_t *samples, std::size_t frames)> sink);

}
