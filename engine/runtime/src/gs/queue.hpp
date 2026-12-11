#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace ps2::gs::queue {

enum Type : std::uint32_t { kWrap, kGif, kGifReset, kReset, kSoftReset, kVblank, kPresent, kDownload, kVif1, kVif1Write, kVuReset, kState, kVuFence, kDownloadAsync, kPath3Idle, kNativeBatch };

enum class Role { Emulation, Vu, Render, Gl };

// Bytes per thread ring. The Vita's heap is 128 MB in all, so its rings are smaller; a single
// message (at most a 1 MB DMA chain) still fits many times over.
#ifdef __vita__
constexpr std::size_t kRingBytes = 4u << 20;
#else
constexpr std::size_t kRingBytes = 32u << 20;
#endif

struct Header {
    std::uint32_t type, bytes, arg0, arg1;
};

class Ring {
public:
    void start(std::size_t capacity);
    bool active() const { return capacity_ != 0; }
    void post(Type type, std::uint32_t arg0, std::uint32_t arg1, const void *data, std::uint32_t bytes);
    // PS2_GL_THREAD: write a message in place. reserve() waits for room for `max_bytes` of payload and returns where it goes;
    // publish(used) makes it visible with `used` (<= max_bytes) bytes. One reservation at a time, producer thread only.
    std::uint8_t *reserve(Type type, std::uint32_t arg0, std::uint32_t arg1, std::uint32_t max_bytes);
    void publish(std::uint32_t used_bytes);
    void set_names(const char *space, const char *work) { space_name_ = space, work_name_ = work; }
    std::uint64_t capacity() const { return capacity_; }
    bool peek(Header &header, const std::uint8_t *&payload);
    void pop(const Header &header);
    void wait_for_work(int timeout_ms);
    void wake();
    bool idle() const { return head_.load() == tail_.load(); }

private:
    void wake_consumer();
    std::unique_ptr<std::uint8_t[]> buffer_;
    std::uint64_t capacity_ = 0;
    alignas(64) std::atomic<std::uint64_t> head_{0};
    alignas(64) std::atomic<std::uint64_t> tail_{0};
    alignas(64) std::atomic<std::uint32_t> posted_{0};
    alignas(64) std::atomic<std::uint32_t> freed_{0};
    std::atomic<std::uint32_t> consumer_waiting_{0}, producer_waiting_{0};
    const char *space_name_ = nullptr, *work_name_ = nullptr;
    std::uint64_t reserved_at_ = 0;
    Header reserved_{};
};

Ring &render();
Ring &vu();
Role &role();
Ring &outbox();

bool active();
bool vu_active();
void post(Type type, std::uint32_t arg0, std::uint32_t arg1, const void *data, std::uint32_t bytes);

// Blocks until value differs from seen; `what` names the wait in stall reports.
void wait(std::atomic<std::uint32_t> &value, std::uint32_t seen, const char *what);
double waited_ms(Role role);
void spin_report();  // PS2_SPEED_DEBUG (Vita): how ring waits ended
// What `role` waits on right now (nullptr while it runs).
const char *waiting_on(Role role);
// One line per thread role: what it waits on now, if anything (for a stalled game).
std::string describe_waits();
void notify(std::atomic<std::uint32_t> &value);

}
