#pragma once

// Frame capture (PS2_CAPTURE=1): records a few frames of VIF1 input, VU1 program runs, GIF packets and GS register writes,
// plus a snapshot of the machine at the start, into one file that native/tools/capreplay replays on a PC.
// File format: docs/CAPTURE_FORMAT.md. Off by default: every hook is one relaxed atomic load.
// (The older PS2_CAPTURE=<frame>,<dir>[,n] in gs.cpp is a different feature; a value of exactly "1" selects this one.)

#include <atomic>
#include <cstdint>
#include <vector>

namespace ps2::framecap {

enum Type : std::uint32_t {
    kMeta = 1,       // Meta
    kSnapVu1 = 2,    // VU1 micro memory, data memory, registers
    kSnapVif1 = 3,   // VIF1 registers (24 words)
    kSnapState = 4,  // runtime state blob: vif, vu, gs (all registers + 4 MB local memory), gif sections
    kSnapGsPriv = 5, // privileged GS registers (kPrivRegs qwords)
    kFrame = 0x10,   // frame boundary (vblank)
    kVif1Data = 0x11,
    kVif1Write = 0x12,
    kGif = 0x13,
    kGsPriv = 0x14,
    kVuStart = 0x15,
    kVuEnd = 0x16,
    kTruncated = 0x17,
    kEnd = 0x18,
};

constexpr char kMagic[8] = {'G', 'T', '4', 'C', 'A', 'P', '1', 0};
constexpr std::uint32_t kVersion = 1;
constexpr std::uint32_t kFlagTruncated = 1, kFlagVuThread = 2;
constexpr int kPrivRegs = 19;

struct FileHeader {
    char magic[8];
    std::uint32_t version, flags;
};
struct RecordHeader {  // followed by `length` payload bytes, then padding to a multiple of 8
    std::uint32_t type, length;
    std::uint64_t seq;
};
struct Prefix {  // first 8 bytes of every payload
    std::uint32_t frame;  // capture frame index (0 = before the first vblank mark)
    std::uint32_t role;   // thread that recorded it: 0 emulation, 1 VU1, 2 render
};
struct Meta {
    std::uint32_t state_version, vu_thread, frames, index;
    std::uint64_t ee_frame;
    std::uint32_t pal, vu1_regs_size;
};
struct GifBody {  // then qwc * 16 bytes
    std::uint32_t path, qwc;
};
struct Vif1WriteBody {
    std::uint32_t reg, value;
};
struct GsPrivBody {
    std::uint32_t address, pad;
    std::uint64_t value;
};
enum VuMode : std::uint32_t { kCompiled = 0, kNative = 1, kInterpreted = 2 };
struct VuStartBody {
    std::uint32_t pc, mode, top, itop;
    std::uint64_t key;
    std::uint16_t vi[16];
};
struct VuEndBody {
    std::uint32_t pc, tpc;
};

extern std::atomic<bool> g_on;
inline bool on() { return g_on.load(std::memory_order_relaxed); }

// Hooks (call only when on()).
void vif1_data(const std::uint8_t *data, std::uint32_t qwc);
void vif1_write(std::uint32_t reg, std::uint32_t value);
void gif_packet(int path, const std::uint8_t *data, std::uint32_t qwc);
void gs_priv(std::uint32_t address, std::uint64_t value);
void vu_start(std::uint32_t pc, std::uint32_t mode, std::uint64_t key, std::uint32_t top, std::uint32_t itop, const std::uint16_t *vi);
void vu_end(std::uint32_t pc, std::uint32_t tpc);
void frame_mark();  // a vblank, in the order the VU1 thread (or the emulation thread without one) sees it

// Control.
bool enabled();                 // PS2_CAPTURE=1
void tick_vblank();             // emulation thread, once per vblank, after hw::vblank_start
void pad_poll(std::uint16_t pressed);  // host input thread: L1+R1+SELECT held for 1 s starts a capture
bool screenshot_wanted();       // render thread, just before presenting
void screenshot_submit(const std::uint8_t *rgba, std::uint32_t width, std::uint32_t height, bool bottom_up);

// Replay (capreplay): record into memory with no snapshot or trigger.
struct Observer {
    void (*vu_start)(std::uint32_t pc) = nullptr;
};
void set_observer(const Observer *o);
void begin_memory();
std::vector<std::uint8_t> end_memory();

}

namespace ps2 {
// system.cpp: the vif, vu, gs and gif state sections as one blob (the VU1 thread is drained first), and back.
std::vector<std::uint8_t> capture_state_blob(std::uint32_t &version, bool &vu_thread);
void restore_capture_state(const std::uint8_t *data, std::size_t size, std::uint32_t version, bool vu_thread);
}
