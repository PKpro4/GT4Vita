#include "ps2/fpu.hpp"
#include "window.hpp"

#include "ps2/stall.hpp"
#include "../runtime/src/framecap.hpp"
#include "ps2/system.hpp"
#ifdef __vita__
#include "vita.hpp"
#endif
#if defined(__vita__) && defined(PS2_HW)
#include <psp2/io/stat.h>
#include <vitaGL.h>
#include <psp2/display.h>
#endif
#ifdef __vita__
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>
#endif

#include <SDL.h>
#include <SDL_syswm.h>
#include <sys/resource.h>
#include <unistd.h>
#ifdef __APPLE__
#include <SDL_metal.h>
#include <mach/mach.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

enum Button : std::uint16_t {
    kSelect = 1u << 0, kL3 = 1u << 1, kR3 = 1u << 2, kStart = 1u << 3,
    kUp = 1u << 4, kRight = 1u << 5, kDown = 1u << 6, kLeft = 1u << 7,
    kL2 = 1u << 8, kR2 = 1u << 9, kL1 = 1u << 10, kR1 = 1u << 11,
    kTriangle = 1u << 12, kCircle = 1u << 13, kCross = 1u << 14, kSquare = 1u << 15,
};

struct KeyBinding {
    SDL_Scancode key;
    std::uint16_t button;
};

constexpr KeyBinding kKeys[] = {
    {SDL_SCANCODE_UP, kUp},         {SDL_SCANCODE_DOWN, kDown},     {SDL_SCANCODE_LEFT, kLeft},
    {SDL_SCANCODE_RIGHT, kRight},   {SDL_SCANCODE_Z, kCross},       {SDL_SCANCODE_X, kCircle},
    {SDL_SCANCODE_A, kSquare},      {SDL_SCANCODE_S, kTriangle},    {SDL_SCANCODE_Q, kL1},
    {SDL_SCANCODE_W, kR1},          {SDL_SCANCODE_1, kL2},          {SDL_SCANCODE_2, kR2},
    {SDL_SCANCODE_RETURN, kStart},  {SDL_SCANCODE_BACKSPACE, kSelect},
};

struct PadBinding {
    SDL_GameControllerButton button;
    std::uint16_t mask;
};

constexpr PadBinding kPadButtons[] = {
    {SDL_CONTROLLER_BUTTON_A, kCross},          {SDL_CONTROLLER_BUTTON_B, kCircle},
    {SDL_CONTROLLER_BUTTON_X, kSquare},         {SDL_CONTROLLER_BUTTON_Y, kTriangle},
    {SDL_CONTROLLER_BUTTON_LEFTSHOULDER, kL1},  {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, kR1},
    {SDL_CONTROLLER_BUTTON_LEFTSTICK, kL3},     {SDL_CONTROLLER_BUTTON_RIGHTSTICK, kR3},
    {SDL_CONTROLLER_BUTTON_BACK, kSelect},      {SDL_CONTROLLER_BUTTON_START, kStart},
    {SDL_CONTROLLER_BUTTON_DPAD_UP, kUp},       {SDL_CONTROLLER_BUTTON_DPAD_DOWN, kDown},
    {SDL_CONTROLLER_BUTTON_DPAD_LEFT, kLeft},   {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, kRight},
};

SDL_Window *g_window = nullptr;
SDL_Renderer *g_renderer = nullptr;
SDL_Texture *g_texture = nullptr;
SDL_AudioDeviceID g_audio = 0;
// the keyboard drives the first controller port along with the first game controller, a second one is player 2
SDL_GameController *g_pads[2] = {};
std::uint32_t g_tex_w = 0, g_tex_h = 0;
std::uint64_t g_last = 0;
std::vector<std::uint32_t> g_pixels;
bool g_gpu_present = false;
bool g_vitagl = false;

#if defined(__vita__) && defined(PS2_HW)
// PS2_ADAPTIVE_VSYNC (default on, 0 = always wait for the vertical blank as before): a frame that took longer than one
// 60 Hz refresh is shown at once instead of waiting for the next blank, so a 40 ms frame is not stretched to 50 ms
// (PaRappa 2 lessons, section 6: its "27 fps scenes" were vsync quantisation). Frames on time still wait.
void swap_adaptive() {
    static const bool on = [] {
        const char *e = std::getenv("PS2_ADAPTIVE_VSYNC");
        const bool b = !e || std::strcmp(e, "0") != 0;
        std::fprintf(stderr, "[window] PS2_ADAPTIVE_VSYNC %s (late frames are shown without waiting for the blank)\n", b ? "on" : "off");
        return b;
    }();
    static std::uint64_t last = 0;
    const std::uint64_t now = sceKernelGetProcessTimeWide();
    if (on) vglWaitVblankStart(last && now - last > 16800u ? GL_FALSE : GL_TRUE);
    vglSwapBuffers(GL_FALSE);
    last = sceKernelGetProcessTimeWide();
}
#endif

#if defined(__vita__) && defined(PS2_HW)
// PS2_CAPTURE=1: what the Vita is about to show (the back buffer, just before the swap), for comparing with capreplay's render.
void capture_screenshot() {
    // The frame on screen now, straight from the display buffer: a plain memory copy. glFinish + glReadPixels
    // here froze the game for ~6 s a shot in test 70 (vitaGL reads back slowly).
    SceDisplayFrameBuf fb{};
    fb.size = sizeof fb;
    if (sceDisplayGetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME) < 0 || !fb.base || fb.width <= 0 || fb.height <= 0) return;
    const int w = fb.width, h = fb.height, pitch = fb.pitch;
    static std::vector<std::uint8_t> pixels;
    pixels.resize(static_cast<std::size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y)
        std::memcpy(pixels.data() + static_cast<std::size_t>(y) * w * 4, static_cast<const std::uint8_t *>(fb.base) + static_cast<std::size_t>(y) * pitch * 4,
                    static_cast<std::size_t>(w) * 4);
    ps2::framecap::screenshot_submit(pixels.data(), w, h, false);
}

// PS2_GS=hw on the Vita: vitaGL draws the frames, so no SDL renderer (it would claim GXM).
// vitaGL compiles its shaders on the console with ur0:data/libshacccg.suprx; without that
// file the software renderer is used.
bool start_vitagl() {
    const char *gs = std::getenv("PS2_GS");
    if (!gs || std::strcmp(gs, "hw") != 0) return false;
    SceIoStat stat;
    if (sceIoGetstat("ur0:data/libshacccg.suprx", &stat) < 0) {
        std::fprintf(stderr, "[window] ur0:data/libshacccg.suprx is missing: software renderer instead of PS2_GS=hw\n");
        setenv("PS2_GS", "cpu", 1);
        setenv("PS2_DRAW_EVERY", "60", 0);  // the software renderer is far too slow for every frame
        return false;
    }
    // Room for 8 scenes in flight on each framebuffer's GXM render target. vitaGL's default is 1,
    // and with 1 a new scene on a target waits until the GPU has finished that target's previous
    // scene; GT4 draws its effect buffers several times a frame (tests 40-48: ~18 switches a race
    // frame, 20-35 ms each, "the switch, not the pixels"). PS2_FBO_SCENES=1 brings the old way back.
    {
        // What a render target costs in driver memory (GXM's own figure, a 640 x 448 target).
        unsigned kb[9] = {};
        for (const unsigned scenes : {1u, 4u, 8u}) {
            SceGxmRenderTargetParams p{};
            p.width = 640, p.height = 448, p.scenesPerFrame = static_cast<uint16_t>(scenes);
            p.multisampleMode = SCE_GXM_MULTISAMPLE_NONE, p.driverMemBlock = -1;
            unsigned bytes = 0;
            if (sceGxmGetRenderTargetMemSize(&p, &bytes) == 0) kb[scenes] = bytes / 1024;
        }
        std::fprintf(stderr, "[window] a 640x448 render target needs %u / %u / %u KB of driver memory with 1 / 4 / 8 scenes (0: GXM would not say)\n", kb[1], kb[4], kb[8]);
        const char *e = std::getenv("PS2_FBO_SCENES");
        // hw.cpp keeps up to 40 render targets: 8 scenes unless that would take more than 32 MB.
        int n = kb[8] && kb[8] * 40 > 32 * 1024 ? 4 : 8;
        if (e) n = std::max(1, std::min(8, std::atoi(e)));
        vglSetupRenderTargetScenesNum(1, static_cast<uint8_t>(n));
        std::fprintf(stderr, "[window] framebuffer render targets: %d scenes in flight%s\n", n, e ? " (PS2_FBO_SCENES)" : "");
    }
    // Textures in CDRAM; leave 64 MB of user RAM to the runtime. The result only says whether
    // vitaGL lowered the resolution (vgl.c returns res_fallback), not whether it started.
    if (vglInitExtended(0, 960, 544, 64 * 1024 * 1024, SCE_GXM_MULTISAMPLE_NONE)) std::fprintf(stderr, "[window] vitaGL lowered the resolution\n");
    return true;
}
#endif

bool create_renderer() {
    g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_ACCELERATED);
    if (!g_renderer) g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_SOFTWARE);
    if (!g_renderer) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
    return true;
}

bool attach_gpu() {
    if (std::getenv("PS2_SDL_RENDERER")) return false;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(g_window, &info)) return false;
    ps2::WindowTarget target;
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(g_window, &w, &h);
    target.width = static_cast<std::uint32_t>(w);
    target.height = static_cast<std::uint32_t>(h);
#ifdef __APPLE__
    if (info.subsystem == SDL_SYSWM_COCOA) {
        SDL_MetalView view = SDL_Metal_CreateView(g_window);
        if (!view) return false;
        target.kind = ps2::WindowTarget::Metal;
        target.surface = SDL_Metal_GetLayer(view);
        SDL_Metal_GetDrawableSize(g_window, &w, &h);
        target.width = static_cast<std::uint32_t>(w);
        target.height = static_cast<std::uint32_t>(h);
        return target.surface && ps2::attach_window(target);
    }
#endif
    switch (info.subsystem) {
#if defined(SDL_VIDEO_DRIVER_X11)
    case SDL_SYSWM_X11:
        target.kind = ps2::WindowTarget::X11;
        target.display = info.info.x11.display;
        target.window = static_cast<std::uint64_t>(info.info.x11.window);
        break;
#endif
#if defined(SDL_VIDEO_DRIVER_WAYLAND)
    case SDL_SYSWM_WAYLAND:
        target.kind = ps2::WindowTarget::Wayland;
        target.display = info.info.wl.display;
        target.surface = info.info.wl.surface;
        break;
#endif
    default: return false;
    }
    return ps2::attach_window(target);
}

std::uint8_t axis(SDL_GameController *pad, SDL_GameControllerAxis a) {
    const int v = SDL_GameControllerGetAxis(pad, a);
    return static_cast<std::uint8_t>(std::clamp((v + 32768) >> 8, 0, 255));
}

void rumble(int port) {
    static double last_strong[2] = {};
    static bool last_weak[2] = {};
    static Uint32 sent[2] = {};
    SDL_GameController *pad = g_pads[port];
    if (!pad) return;
    const std::uint16_t motors = ps2::pad_rumble(port);
    const double strong = (motors >> 8) < 16 ? 0.0 : std::sqrt((motors >> 8) / 255.0);
    const bool weak = motors & 1u;
    const Uint32 now = SDL_GetTicks();
    if (std::fabs(strong - last_strong[port]) <= 0.08 && weak == last_weak[port] && (!(strong > 0.0 || weak) || now - sent[port] < 100)) return;
    last_strong[port] = strong;
    last_weak[port] = weak;
    sent[port] = now;
    SDL_GameControllerRumble(pad, static_cast<Uint16>(strong * 65535.0), weak ? 0xFFFF : 0, strong > 0.0 || weak ? 200 : 0);
}

// a new controller takes the first free port, the second one plugs in player 2
void open_pad(int device) {
    const SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(device);
    for (SDL_GameController *pad : g_pads)
        if (pad && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad)) == id) return;
    for (int port = 0; port < 2; ++port)
        if (!g_pads[port]) {
            g_pads[port] = SDL_GameControllerOpen(device);
            return;
        }
}

void poll_port(int port) {
    static bool plugged[2] = {};
    SDL_GameController *pad = g_pads[port];
    if (port > 0 && plugged[port] != (pad != nullptr)) {
        plugged[port] = pad != nullptr;
        ps2::set_pad_connected(port, plugged[port]);
    }
    std::uint16_t pressed = 0;
    std::uint8_t l2 = 0xFF, r2 = 0xFF;
    std::uint8_t lx = 0x80, ly = 0x80, rx = 0x80, ry = 0x80;
    if (port == 0) {
        const Uint8 *keys = SDL_GetKeyboardState(nullptr);
        for (const KeyBinding &b : kKeys)
            if (keys[b.key]) pressed |= b.button;
        if (keys[SDL_SCANCODE_LEFT]) lx = 0x00;
        if (keys[SDL_SCANCODE_RIGHT]) lx = 0xFF;
        if (keys[SDL_SCANCODE_UP]) ly = 0x00;
        if (keys[SDL_SCANCODE_DOWN]) ly = 0xFF;
    }
    if (pad) {
        for (const PadBinding &b : kPadButtons)
            if (SDL_GameControllerGetButton(pad, b.button)) pressed |= b.mask;
        const auto trigger = [&](SDL_GameControllerAxis a, std::uint16_t bit, std::uint8_t &pressure) {
            const int v = SDL_GameControllerGetAxis(pad, a);
            if (v <= 2000 || (pressed & bit)) return;
            pressed |= bit;
            pressure = static_cast<std::uint8_t>(std::max(1, v * 255 / 32767));
        };
        trigger(SDL_CONTROLLER_AXIS_TRIGGERLEFT, kL2, l2);
        trigger(SDL_CONTROLLER_AXIS_TRIGGERRIGHT, kR2, r2);
        if (lx == 0x80) lx = axis(pad, SDL_CONTROLLER_AXIS_LEFTX);
        if (ly == 0x80) ly = axis(pad, SDL_CONTROLLER_AXIS_LEFTY);
        rx = axis(pad, SDL_CONTROLLER_AXIS_RIGHTX);
        ry = axis(pad, SDL_CONTROLLER_AXIS_RIGHTY);
    }
    rumble(port);
    if (port == 0) ps2::framecap::pad_poll(pressed);
    static std::uint64_t last[2] = {~0ull, ~0ull};
    const std::uint64_t state = pressed | (static_cast<std::uint64_t>(rx) << 16) | (static_cast<std::uint64_t>(ry) << 24) | (static_cast<std::uint64_t>(lx) << 32) |
                                (static_cast<std::uint64_t>(ly) << 40) | (static_cast<std::uint64_t>(l2) << 48) | (static_cast<std::uint64_t>(r2) << 56);
    if (state == last[port]) return;
    last[port] = state;
    ps2::set_pad_pressure(8, l2, port);
    ps2::set_pad_pressure(9, r2, port);
    ps2::set_pad_buttons(pressed, port);
    ps2::set_pad_axis(0, rx, port);
    ps2::set_pad_axis(1, ry, port);
    ps2::set_pad_axis(2, lx, port);
    ps2::set_pad_axis(3, ly, port);
}

void poll() {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) ps2::halt("window closed");
        if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_F11 && !e.key.repeat) {
            const bool full = SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN;
            SDL_SetWindowFullscreen(g_window, full ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
            SDL_ShowCursor(full ? SDL_ENABLE : SDL_DISABLE);
        }
        if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED && g_gpu_present) {
            int w = 0, h = 0;
#ifdef __APPLE__
            SDL_Metal_GetDrawableSize(g_window, &w, &h);
#else
            SDL_GetWindowSizeInPixels(g_window, &w, &h);
#endif
            ps2::resize_window(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
        }
        if (e.type == SDL_CONTROLLERDEVICEADDED) open_pad(e.cdevice.which);
        if (e.type == SDL_CONTROLLERDEVICEREMOVED)
            for (SDL_GameController *&pad : g_pads)
                if (pad && e.cdevice.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad))) {
                    SDL_GameControllerClose(pad);
                    pad = nullptr;
                }
    }
    poll_port(0);
    poll_port(1);
}

void show_pixels(const std::uint32_t *rgba, std::uint32_t w, std::uint32_t h) {
    if (w != g_tex_w || h != g_tex_h) {
        if (g_texture) SDL_DestroyTexture(g_texture);
        g_texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, static_cast<int>(w), static_cast<int>(h));
        SDL_RenderSetLogicalSize(g_renderer, static_cast<int>(w), static_cast<int>(w) * (ps2::g_options.widescreen ? 9 : 3) / (ps2::g_options.widescreen ? 16 : 4));
        g_tex_w = w;
        g_tex_h = h;
    }
    SDL_UpdateTexture(g_texture, nullptr, rgba, static_cast<int>(w * 4));
    SDL_RenderClear(g_renderer);
    SDL_RenderCopy(g_renderer, g_texture, nullptr, nullptr);
    SDL_RenderPresent(g_renderer);
}

void present() {
    if (g_gpu_present) {
        ps2::present_frame();
#if defined(__vita__) && defined(PS2_HW)
        if (g_vitagl && !ps2::gl_thread_post(swap_adaptive)) swap_adaptive();
#endif
        return;
    }
    std::uint32_t w = 0, h = 0;
    if (ps2::display_frame(g_pixels, w, h)) show_pixels(g_pixels.data(), w, h);
}

constexpr Uint32 kAudioBytesPerMs = 48 * 4;

std::atomic<double> g_paced_ms{0.0};
std::atomic<bool> g_pacing{false};  // the emulation thread waits for real time (for the sampler)

struct PaceTimer {
    std::uint64_t start = SDL_GetPerformanceCounter();
    PaceTimer() { g_pacing.store(true, std::memory_order_relaxed); }
    ~PaceTimer() {
        g_pacing.store(false, std::memory_order_relaxed);
        const double ms = static_cast<double>(SDL_GetPerformanceCounter() - start) * 1000.0 / static_cast<double>(SDL_GetPerformanceFrequency());
        g_paced_ms.store(g_paced_ms.load() + ms);
    }
};


// ---- PS2_AUDIO_RT=1|2 (experiment, off by default) --------------------------------------------
// The SPU2 is mixed on the emulation thread in emulated time and calls queue_audio() with 32
// frames per batch. With the switch on, those batches go into a lock-free single-producer ring
// (never blocks, drops when full) and an SDL audio callback thread plays from it: waits for a
// pre-buffer (adaptive, grows on every underrun), fades out cleanly on underrun and fades in on
// restart instead of crackling. Mode 2 additionally plays at the measured production rate (down
// to 0.25x, linear interpolation) so slow emulation gives continuous slowed-down sound instead of
// bursts and silence. The SPU2 itself is untouched: it mixes exactly as with the switch off.
constexpr std::uint32_t kRtFrames = 32768;  // power of two, ~680 ms
constexpr std::uint32_t kRtMinTarget = 48 * 40, kRtMaxTarget = 48 * 400;

struct RtAudio {
    int mode = 0;
    std::int16_t ring[kRtFrames * 2] = {};
    std::atomic<std::uint64_t> head{0}, tail{0};     // frames written / read
    std::atomic<std::uint32_t> target{48 * 80};     // pre-buffer in frames
    std::atomic<std::uint64_t> produced{0}, consumed{0}, dropped{0}, underruns{0}, silence{0};
    // callback-thread state
    bool playing = false;
    std::uint32_t fade_in = 0;
    std::int16_t last[2] = {0, 0};
    double frac = 0.0, rate = 1.0, est = 1.0;
    std::uint64_t last_produced = 0, last_ticks = 0, ok_since = 0;
    // emulation-thread log state
    Uint32 log_at = 0;
    std::uint64_t log_produced = 0, log_consumed = 0, log_under = 0;
};
RtAudio g_rt;

std::uint32_t rt_fill() { return static_cast<std::uint32_t>(g_rt.head.load(std::memory_order_acquire) - g_rt.tail.load(std::memory_order_acquire)); }

void rt_callback(void *, Uint8 *stream, int len) {
    RtAudio &r = g_rt;
    auto *out = reinterpret_cast<std::int16_t *>(stream);
    const int frames = len / 4;
    const Uint32 now = SDL_GetTicks();
    if (r.mode == 2 && now - r.last_ticks >= 250) {  // production rate relative to real time
        if (r.last_ticks) {
            const std::uint64_t p = r.produced.load(std::memory_order_relaxed);
            const double e = static_cast<double>(p - r.last_produced) / (48.0 * (now - r.last_ticks));
            r.est = r.est * 0.7 + std::min(e, 1.0) * 0.3;
            r.last_produced = p;
        }
        r.last_ticks = now;
        if (!r.last_produced) r.last_produced = r.produced.load(std::memory_order_relaxed);
    }
    std::uint64_t tail = r.tail.load(std::memory_order_relaxed);
    const std::uint64_t head = r.head.load(std::memory_order_acquire);
    const std::uint32_t target = r.target.load(std::memory_order_relaxed);
    if (!r.playing && head - tail >= target) {
        r.playing = true;
        r.fade_in = 192;
        r.frac = 0.0;
    }
    int n = 0;
    if (r.playing) {
        double rate = 1.0;
        if (r.mode == 2 && r.est < 0.98) {
            rate = std::max(0.25, r.est);
            const std::uint64_t fill = head - tail;
            if (fill < target / 2) rate *= 0.9;
            else if (fill > target + target / 2) rate = std::min(1.0, rate * 1.05);
        }
        r.rate = rate;
        for (; n < frames; ++n) {
            const std::uint64_t avail = head - tail;
            const std::uint32_t pos = static_cast<std::uint32_t>(tail) & (kRtFrames - 1);
            if (avail < 2) {  // underrun: ramp the last value to zero, then wait for a new pre-buffer
                r.playing = false;
                r.underruns.fetch_add(1, std::memory_order_relaxed);
                r.target.store(std::min(kRtMaxTarget, target + target / 2), std::memory_order_relaxed);
                r.ok_since = now;
                const int ramp = std::min(frames - n, 96);
                for (int i = 0; i < ramp; ++i, ++n) {
                    const std::int32_t g = 96 - i;
                    out[n * 2] = static_cast<std::int16_t>(r.last[0] * g / 96);
                    out[n * 2 + 1] = static_cast<std::int16_t>(r.last[1] * g / 96);
                }
                break;
            }
            const std::uint32_t nx = (pos + 1) & (kRtFrames - 1);
            std::int32_t l, rr;
            if (rate >= 1.0) {
                l = r.ring[pos * 2];
                rr = r.ring[pos * 2 + 1];
            } else {
                l = static_cast<std::int32_t>(r.ring[pos * 2] + (r.ring[nx * 2] - r.ring[pos * 2]) * r.frac);
                rr = static_cast<std::int32_t>(r.ring[pos * 2 + 1] + (r.ring[nx * 2 + 1] - r.ring[pos * 2 + 1]) * r.frac);
            }
            r.last[0] = static_cast<std::int16_t>(l);
            r.last[1] = static_cast<std::int16_t>(rr);
            if (r.fade_in) {
                const std::int32_t g = 192 - static_cast<std::int32_t>(r.fade_in--);
                l = l * g / 192;
                rr = rr * g / 192;
            }
            out[n * 2] = static_cast<std::int16_t>(l);
            out[n * 2 + 1] = static_cast<std::int16_t>(rr);
            r.frac += rate;
            while (r.frac >= 1.0) {
                r.frac -= 1.0;
                ++tail;
            }
        }
        r.tail.store(tail, std::memory_order_release);
        r.consumed.fetch_add(static_cast<std::uint64_t>(n), std::memory_order_relaxed);
        if (r.playing && now - r.ok_since > 5000 && r.target.load(std::memory_order_relaxed) > kRtMinTarget) {  // calm: shrink slowly
            r.target.store(std::max(kRtMinTarget, target - target / 8), std::memory_order_relaxed);
            r.ok_since = now;
        }
    }
    if (n < frames) {
        std::memset(out + n * 2, 0, static_cast<std::size_t>(frames - n) * 4);
        r.silence.fetch_add(static_cast<std::uint64_t>(frames - n), std::memory_order_relaxed);
        if (!r.playing) r.last[0] = r.last[1] = 0;
    }
}

void rt_queue(const std::int16_t *samples, std::size_t frames) {
    static const bool mute = std::getenv("PS2_MUTE") != nullptr;
    if (mute) return;
    RtAudio &r = g_rt;
    const std::uint64_t head = r.head.load(std::memory_order_relaxed);
    const std::uint64_t used = head - r.tail.load(std::memory_order_acquire);
    std::size_t n = frames;
    if (used + n > kRtFrames) {  // never block the emulation: drop what does not fit
        n = used >= kRtFrames ? 0 : kRtFrames - used;
        r.dropped.fetch_add(frames - n, std::memory_order_relaxed);
    }
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint32_t pos = static_cast<std::uint32_t>(head + i) & (kRtFrames - 1);
        r.ring[pos * 2] = samples[i * 2];
        r.ring[pos * 2 + 1] = samples[i * 2 + 1];
    }
    r.head.store(head + n, std::memory_order_release);
    r.produced.fetch_add(n, std::memory_order_relaxed);
    const Uint32 now = SDL_GetTicks();
    if (!r.log_at) r.log_at = now;
    if (now - r.log_at >= 30000) {
        const std::uint64_t p = r.produced.load(), c = r.consumed.load(), u = r.underruns.load();
        std::fprintf(stderr, "[audio-rt] 30 s: produced %llu consumed %llu frames (%.0f%% of real time), underruns %llu (total %llu), silence %llu, dropped %llu, fill %.0f ms, target %.0f ms, rate %.2f\n",
                     static_cast<unsigned long long>(p - r.log_produced), static_cast<unsigned long long>(c - r.log_consumed), 100.0 * static_cast<double>(p - r.log_produced) / (48.0 * (now - r.log_at)),
                     static_cast<unsigned long long>(u - r.log_under), static_cast<unsigned long long>(u), static_cast<unsigned long long>(r.silence.load()),
                     static_cast<unsigned long long>(r.dropped.load()), rt_fill() / 48.0, r.target.load() / 48.0, r.rate);
        r.log_at = now;
        r.log_produced = p;
        r.log_consumed = c;
        r.log_under = u;
    }
}

// Bytes queued for pacing and the limit above which the emulation waits.
Uint32 audio_queued_bytes() { return g_rt.mode ? rt_fill() * 4u : SDL_GetQueuedAudioSize(g_audio); }
Uint32 audio_pace_limit_bytes() {
    if (!g_rt.mode) return 80 * kAudioBytesPerMs;
    return std::max<Uint32>(80 * kAudioBytesPerMs, g_rt.target.load(std::memory_order_relaxed) * 4u + 40 * kAudioBytesPerMs);
}

void pace() {
    const PaceTimer timer;
    if (g_audio) {
        // The audio device clock paces emulation: wait while more than ~80 ms of sound is queued.
        while (audio_queued_bytes() > audio_pace_limit_bytes()) SDL_Delay(1);
        return;
    }
    const std::uint64_t frequency = SDL_GetPerformanceFrequency();
    const std::uint64_t period = frequency / (ps2::g_options.pal ? 50 : 60);
    const std::uint64_t now = SDL_GetPerformanceCounter();
    if (g_last && now - g_last < period) {
        SDL_Delay(static_cast<Uint32>((period - (now - g_last)) * 1000 / frequency));
        g_last += period;
    } else {
        g_last = now;
    }
}

double process_cpu_seconds() {
#ifdef __vita__
    return 0.0; // newlib on the Vita has no getrusage; only the title's CPU figure uses it
#else
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) + static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
#endif
}

double resident_mb() {
#ifdef __APPLE__
    mach_task_basic_info_data_t task{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&task), &count) != KERN_SUCCESS) return 0.0;
    return static_cast<double>(task.resident_size) / (1024.0 * 1024.0);
#endif
    long pages = 0, resident = 0;
    if (std::FILE *f = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(f, "%ld %ld", &pages, &resident) != 2) resident = 0;
        std::fclose(f);
    }
    return static_cast<double>(resident) * static_cast<double>(sysconf(_SC_PAGESIZE)) / (1024.0 * 1024.0);
}

void show_speed() {
    static std::uint64_t start = 0, frames = 0;
    static double cpu_start = 0.0, gpu_start = 0.0, emu_start = 0.0, vu_start = 0.0, gs_start = 0.0;
    static std::uint64_t interpreted_start = 0;
    const auto emu_idle = [] { return ps2::thread_waited_ms(0) + g_paced_ms.load(); };
    const std::uint64_t now = SDL_GetPerformanceCounter();
    if (!start) {
        start = now;
        cpu_start = process_cpu_seconds();
        gpu_start = ps2::gpu_busy_ms();
        emu_start = emu_idle();
        vu_start = ps2::vu_thread_idle_ms();
        gs_start = ps2::thread_waited_ms(2);
        interpreted_start = ps2::vu1_interpreted_calls();
    }
    ++frames;
    const double seconds = static_cast<double>(now - start) / static_cast<double>(SDL_GetPerformanceFrequency());
#ifdef __vita__
    if (seconds < 5.0) return; // into the log file, so less often
#else
    if (seconds < 1.0) return;
#endif
    const double cpu = process_cpu_seconds(), gpu = ps2::gpu_busy_ms(), emu = emu_idle(), vu = ps2::vu_thread_idle_ms(), gs = ps2::thread_waited_ms(2);
    const std::uint64_t interpreted = ps2::vu1_interpreted_calls();
    char title[256];
    const double queued = g_audio ? audio_queued_bytes() / static_cast<double>(kAudioBytesPerMs) : 0.0;
    std::snprintf(title, sizeof title, "ps2-web-recomp  %.1f fps  CPU %.0f%%  GPU %.0f%%  idle emu %.0f%% vu %.0f%% gs %.0f%%  RAM %.0f MB  audio %.0f ms",
                  static_cast<double>(frames) / seconds, (cpu - cpu_start) / seconds * 100.0, (gpu - gpu_start) / (seconds * 10.0),
                  (emu - emu_start) / (seconds * 10.0), (vu - vu_start) / (seconds * 10.0), (gs - gs_start) / (seconds * 10.0), resident_mb(), queued);
    if (interpreted > interpreted_start) {
        const std::size_t used = std::strlen(title);
        std::snprintf(title + used, sizeof title - used, "  vu1 interpreted %.0f/s", static_cast<double>(interpreted - interpreted_start) / seconds);
    }
    SDL_SetWindowTitle(g_window, title);
#ifdef __vita__
    std::fprintf(stderr, "[speed] frame %llu: %s, free %.0f MB\n", static_cast<unsigned long long>(ps2::frame_count()), title, vita_free_mb());
    static int reports = 0;
    if (++reports % 6 == 0) ps2::renderer_stats(); // every 30 s: the app is closed, never exits
    vita_keep_awake();
#endif
    start = now;
    frames = 0;
    emu_start = emu;
    vu_start = vu;
    gs_start = gs;
    interpreted_start = interpreted;
    cpu_start = cpu;
    gpu_start = gpu;
}

// With PS2_DRAW_EVERY=n only every nth frame is complete (gs.cpp, draws), so only those are shown.
bool complete_frame() {
    static const std::uint64_t every = [] {
        const char *e = std::getenv("PS2_DRAW_EVERY");
        return e ? std::strtoull(e, nullptr, 10) : 0ull;
    }();
    return every <= 1 || ps2::frame_count() % every == 0;
}

void on_vblank() {
    show_speed();
    poll();
    if (complete_frame()) present();
    pace();
}

void queue_audio(const std::int16_t *samples, std::size_t frames) {
    // PS2_MUTE=1: no sound out (the SPU2 still mixes, so the game runs as it would). Read at
    // the first call: on the Vita, options.txt sets the environment after static init.
    static const bool mute = std::getenv("PS2_MUTE") != nullptr;
    if (mute) return;
    if (SDL_GetQueuedAudioSize(g_audio) > 500 * kAudioBytesPerMs) return;
    SDL_QueueAudio(g_audio, samples, static_cast<Uint32>(frames * 4));
}

}

bool open_window(bool fullscreen) {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
#ifdef __APPLE__
    const Uint32 metal = std::getenv("PS2_SDL_RENDERER") ? 0u : SDL_WINDOW_METAL;
#else
    const Uint32 metal = 0u;
#endif
    const Uint32 flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | metal | (fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0u);
    g_window = SDL_CreateWindow("ps2-web-recomp", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, ps2::g_options.widescreen ? 1280 : 960, 720, flags);
    if (!g_window) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    SDL_AudioSpec want{}, have{};
    const char *rt_env = std::getenv("PS2_AUDIO_RT");  // options.txt has set the environment by now
    const int rt_mode = rt_env && *rt_env == '2' ? 2 : (rt_env && *rt_env == '1' ? 1 : 0);
    want.freq = 48000;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    if (rt_mode) {
        want.callback = rt_callback;
        g_rt.mode = rt_mode;
        g_audio = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
        if (!g_audio) g_rt.mode = 0;
        else if (have.freq != 48000 || have.channels != 2 || have.format != AUDIO_S16SYS) {
            std::fprintf(stderr, "[audio-rt] device gave %d Hz %d ch, not 48000 Hz stereo s16: switch ignored\n", have.freq, have.channels);
            SDL_CloseAudioDevice(g_audio);
            g_rt.mode = 0;
            want.callback = nullptr;
            g_audio = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
        } else std::fprintf(stderr, "[audio-rt] on (mode %d): ring %u frames, device buffer %d frames\n", rt_mode, kRtFrames, have.samples);
    } else {
        g_audio = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    }
    if (g_audio) {
        SDL_PauseAudioDevice(g_audio, 0);
        ps2::set_audio_sink(g_rt.mode ? rt_queue : queue_audio);
    }
    for (int i = 0; i < SDL_NumJoysticks(); ++i)
        if (SDL_IsGameController(i)) open_pad(i);
    if (fullscreen) SDL_ShowCursor(SDL_DISABLE);
    return true;
}

namespace {

#ifdef __vita__
// The Vita lets a game use three cores. Threads made here get a stack as large as the main
// thread's (pthread's default is far smaller than the translated code needs) and one core
// each: the main thread (GS, vitaGL, input) stays on core 0, emulation runs on 1, VU1 on 2.
struct Spawned {
    std::function<void()> run;
    int core;
};

void *spawned_main(void *arg) {
    const std::unique_ptr<Spawned> spawned(static_cast<Spawned *>(arg));
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_0 << spawned->core);
    spawned->run();
    return nullptr;
}

// A hang leaves no crash dump, so this logs what every thread waits on once emulated frames
// have stopped for 8 s (again every 30 s while it lasts).
void watch_for_stalls() {
    std::uint64_t last = ps2::frame_count();
    for (int still = 0;; ) {
        sceKernelDelayThread(1000 * 1000);
        const std::uint64_t now = ps2::frame_count();
        if (now != last) {
            last = now;
            still = 0;
            continue;
        }
        if (++still == 8 || (still > 8 && still % 30 == 8))
            std::fprintf(stderr, "[stall] frame %llu for %d s: %s\n", static_cast<unsigned long long>(now), still, ps2::thread_waits().c_str());
    }
}

// Where the emulation thread spends its time, sampled every 2 ms and logged every 30 s
// (test 19: the menus are limited by emulation). Game code is placed by the guest PC the
// runtime saw last (a call target or a return address), so a hot function shows as itself
// or as the spots it calls from.
void sample_emulation() {
    std::unordered_map<std::uint32_t, std::uint32_t> pcs, iop_pcs, iop_exact, iop_threads;
    std::unordered_map<const char *, std::uint32_t> waits, render, render_waits, vu, vu_waits, ipu_parts;
    std::uint64_t samples = 0, paced = 0, ipu = 0, iop = 0, spu = 0, idle = 0, game = 0, render_free = 0, vu_free = 0;
    std::uint64_t last = ps2::frame_count();
    // By the clock, not by sleeps: a 2 ms sleep lasts longer on the Vita, and in a race the
    // lines came minutes apart (test 30).
    std::uint64_t printed = static_cast<std::uint64_t>(sceKernelGetSystemTimeWide());
    for (;;) {
        sceKernelDelayThread(2000);
        ++samples;
        if (const char *what = ps2::render_waits_on()) ++render_waits[what];
        else if (const char *doing = ps2::g_render_doing.load(std::memory_order_relaxed)) ++render[doing];
        else ++render_free;
        if (const char *what = ps2::vu_waits_on()) ++vu_waits[what];
        else if (const char *doing = ps2::g_vu_doing.load(std::memory_order_relaxed)) ++vu[doing];
        else ++vu_free;
        if (const char *what = ps2::emulation_waits_on()) ++waits[what];
        else if (g_pacing.load(std::memory_order_relaxed)) ++paced;
        else if (ps2::g_ee_phase.load(std::memory_order_relaxed) == ps2::kPhaseIpu) {
            ++ipu;
            const char *doing = ps2::g_ipu_doing.load(std::memory_order_relaxed);
            ++ipu_parts[doing ? doing : "other IPU work"];
        }
        else if (ps2::g_ee_phase.load(std::memory_order_relaxed) == ps2::kPhaseIop) {
            ++iop;
            const std::uint32_t ipc = ps2::iop_pc();
            ++iop_pcs[ipc & ~0x3Fu];  // 64-byte spans of IOP code
            ++iop_exact[ipc & ~3u];
            ++iop_threads[ps2::iop_thread_entry()];
        } else if (ps2::g_ee_phase.load(std::memory_order_relaxed) == ps2::kPhaseSpu) ++spu;
        else if ((__atomic_load_n(&ps2::g_cpu.pc, __ATOMIC_RELAXED) & ~ps2::kUnwind) == ps2::kIdle) ++idle;
        else {
            ++game;
            ++pcs[__atomic_load_n(&ps2::g_cpu.pc, __ATOMIC_RELAXED)];
        }
        const std::uint64_t now = static_cast<std::uint64_t>(sceKernelGetSystemTimeWide());
        if (now - printed < 30000000u) continue;
        const double seconds = static_cast<double>(now - printed) / 1e6;
        printed = now;
        const std::uint64_t frames = ps2::frame_count() - last;
        last = ps2::frame_count();
        const double k = 100.0 / static_cast<double>(samples);
        std::string line;
        char part[160];
        std::snprintf(part, sizeof part,
                      "game code %.0f%%, movie decoding (IPU) %.0f%%, sound/disc processor (IOP) code %.0f%%, sound mixing (SPU2) %.0f%%, no thread ready %.0f%%, pacing %.0f%%",
                      game * k, ipu * k, iop * k, spu * k, idle * k, paced * k);
        line += part;
        for (const auto &w : waits) {
            std::snprintf(part, sizeof part, ", waits on %s %.0f%%", w.first, w.second * k);
            line += part;
        }
        std::fprintf(stderr, "[ee] emulation thread over %llu frames (%.0f s, %.1f fps): %s\n", static_cast<unsigned long long>(frames), seconds,
                     static_cast<double>(frames) / seconds, line.c_str());
        std::vector<std::pair<std::uint32_t, std::uint32_t>> v(pcs.begin(), pcs.end());
        std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        line.clear();
        for (std::size_t i = 0; i < v.size() && i < 16; ++i) {
            std::snprintf(part, sizeof part, "%s%08X %.1f%%", i ? ", " : "", v[i].first, v[i].second * k);
            line += part;
        }
        std::fprintf(stderr, "[ee] game code by last guest PC (%% of all samples): %s\n", line.c_str());
        std::unordered_map<std::uint32_t, std::uint32_t> areas;  // 4 KB of guest code
        for (const auto &p : pcs) areas[p.first & ~0xFFFu] += p.second;
        v.assign(areas.begin(), areas.end());
        std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        line.clear();
        for (std::size_t i = 0; i < v.size() && i < 10; ++i) {
            std::snprintf(part, sizeof part, "%s%08X %.1f%%", i ? ", " : "", v[i].first, v[i].second * k);
            line += part;
        }
        std::fprintf(stderr, "[ee] game code by 4 KB area: %s\n", line.c_str());
        v.assign(iop_pcs.begin(), iop_pcs.end());
        std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        line.clear();
        for (std::size_t i = 0; i < v.size() && i < 10; ++i) {
            std::snprintf(part, sizeof part, "%s%08X %.1f%%", i ? ", " : "", v[i].first, v[i].second * k);
            line += part;
        }
        if (!line.empty()) std::fprintf(stderr, "[ee] IOP code by 64-byte span (%% of all samples): %s\n", line.c_str());
        for (int which = 0; which < 2; ++which) {
            v.assign((which ? iop_threads : iop_exact).begin(), (which ? iop_threads : iop_exact).end());
            std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
            line.clear();
            for (std::size_t i = 0; i < v.size() && i < 12; ++i) {
                std::snprintf(part, sizeof part, "%s%08X %.1f%%", i ? ", " : "", v[i].first, v[i].second * k);
                line += part;
            }
            if (!line.empty()) std::fprintf(stderr, which ? "[ee] IOP code by thread entry (%% of all samples): %s\n" : "[ee] IOP code by exact PC (%% of all samples): %s\n", line.c_str());
        }
        std::vector<std::pair<const char *, std::uint32_t>> parts(ipu_parts.begin(), ipu_parts.end());
        std::sort(parts.begin(), parts.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        line.clear();
        for (const auto &p : parts) {
            std::snprintf(part, sizeof part, "%s%s %.1f%%", line.empty() ? "" : ", ", p.first, p.second * k);
            line += part;
        }
        if (!line.empty()) std::fprintf(stderr, "[ee] movie decoding (IPU) by part (%% of all samples): %s\n", line.c_str());
        ipu_parts.clear();
        const auto thread_line = [&](const char *title, std::unordered_map<const char *, std::uint32_t> &doing, std::unordered_map<const char *, std::uint32_t> &waiting,
                                     std::uint64_t &free) {
            std::vector<std::pair<const char *, std::uint32_t>> parts(doing.begin(), doing.end());
            for (const auto &w : waiting) parts.push_back(w);
            std::sort(parts.begin(), parts.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
            line.clear();
            for (const auto &p : parts) {
                const bool wait = waiting.count(p.first) && !doing.count(p.first);
                std::snprintf(part, sizeof part, "%s%s%s %.0f%%", line.empty() ? "" : ", ", wait ? "waits on " : "", p.first, p.second * k);
                line += part;
            }
            std::snprintf(part, sizeof part, "%sbetween jobs %.0f%%", line.empty() ? "" : ", ", free * k);
            line += part;
            std::fprintf(stderr, "%s (sampled, innermost part): %s\n", title, line.c_str());
            doing.clear();
            waiting.clear();
            free = 0;
        };
        thread_line("[gs] render thread", render, render_waits, render_free);
        thread_line("[vu] VU1 thread", vu, vu_waits, vu_free);
        ps2::report_vu_time();
        iop_pcs.clear();
        iop_exact.clear();
        iop_threads.clear();
        pcs.clear();
        waits.clear();
        samples = paced = ipu = iop = spu = idle = game = 0;
    }
}

pthread_t spawn(std::function<void()> run, int core) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 2u << 20);
    pthread_t thread{};
    if (pthread_create(&thread, &attr, spawned_main, new Spawned{std::move(run), core}) != 0)
        std::fprintf(stderr, "[window] could not start a thread\n");
    pthread_attr_destroy(&attr);
    return thread;
}
#endif

}  // namespace

int run_window(const std::function<int()> &emulate) {
#if defined(__vita__) && defined(PS2_HW)
    g_vitagl = start_vitagl();
#endif
    ps2::init_graphics();
    g_gpu_present = g_vitagl || attach_gpu();
    std::fprintf(stderr, "[window] %s\n", g_vitagl ? "presenting through vitaGL" : g_gpu_present ? "presenting through WebGPU" : "presenting through SDL");
    if (!g_gpu_present && !create_renderer()) return 1;
#ifdef __vita__
    pthread_detach(spawn(watch_for_stalls, 0));
    pthread_detach(spawn(sample_emulation, 2));
#endif
    const bool threads = !std::getenv("PS2_ONE_THREAD") && !std::getenv("PS2_TIME") && ps2::g_options.frames_dir.empty();
    if (!threads) {
        ps2::g_options.on_vblank = on_vblank;
        return emulate();
    }
    ps2::g_options.on_vblank = [] {
        ps2::post_present();
        pace();
    };
    ps2::start_render_thread();
#ifdef __vita__
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_0);
    // The game's float maths on the VFP unit in the PS2's rounding (ps2/fpu.hpp, fast_mode):
    // only the emulation and VU1 threads switch to it; this thread (vitaGL) keeps its own.
    ps2::fp::g_fast = !std::getenv("PS2_EXACT_FPU");
    std::fprintf(stderr, "[fpu] game float maths: %s\n", ps2::fp::g_fast ? "on the VFP unit, round toward zero (PS2_EXACT_FPU=1: exact integer code)" : "exact integer code");
    if (!std::getenv("PS2_NO_VU_THREAD")) {
        ps2::start_vu_thread();
        pthread_detach(spawn([] {
            ps2::fp::enter_ps2_mode();
            ps2::run_vu_thread();
        }, 2));
    }
#else
    if (!std::getenv("PS2_NO_VU_THREAD")) {
        ps2::start_vu_thread();
        std::thread(ps2::run_vu_thread).detach();
    }
#endif
    std::atomic<bool> done{false};
    int result = 0;
    const auto run_emulation = [&] {
        ps2::fp::enter_ps2_mode();
        result = emulate();
        done.store(true);
        ps2::wake_render_thread();
    };
#ifdef __vita__
    const pthread_t emulation = spawn(run_emulation, 1);
#else
    std::thread emulation(run_emulation);
#endif
    const std::function<void(const std::uint32_t *, std::uint32_t, std::uint32_t)> copy = show_pixels, none;
    while (!done.load()) {
        poll();
        const ps2::Rendered rendered = ps2::render_pending(g_gpu_present, g_gpu_present ? none : copy, show_speed, 8.0);
#if defined(__vita__) && defined(PS2_HW)
        if (rendered == ps2::Rendered::presented && g_vitagl) {
            if (ps2::framecap::screenshot_wanted()) capture_screenshot();
            if (!ps2::gl_thread_post(swap_adaptive)) swap_adaptive();  // PS2_GL_THREAD: the swap runs on the GL thread, after the frame's commands
        }
#endif
        if (rendered == ps2::Rendered::idle) ps2::wait_render_work(4);
    }
#ifdef __vita__
    pthread_join(emulation, nullptr);
#else
    emulation.join();
#endif
    SDL_Quit();
    std::fflush(nullptr);
    std::_Exit(result);
}
