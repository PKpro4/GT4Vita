#include "queue.hpp"
namespace ps2 { void vu_charge(); }

#include "ps2/platform.hpp"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/threading.h>
#elif defined(__linux__)
#include <ctime>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(__vita__)
#include <psp2/kernel/threadmgr.h>
#else
#include <thread>
#endif
#include <cstdio>

namespace ps2::gs::queue {

namespace {

constexpr std::uint64_t align16(std::uint64_t n) { return (n + 15) & ~15ull; }

Ring g_render, g_vu;
thread_local Role g_role = Role::Emulation;
std::atomic<std::uint64_t> g_waited_us[4] = {};

// What each role waits on right now (for describe_waits), set for the length of a wait.
std::atomic<const char *> g_waiting_on[4] = {};
std::atomic<std::uint32_t> g_waiting_seen[4] = {};
std::atomic<const std::atomic<std::uint32_t> *> g_waiting_value[4] = {};

struct WaitTimer {  // platform::clock_us: steady_clock is a slow system call on the Vita
    std::uint64_t start = platform::clock_us();
    explicit WaitTimer(const char *what, const std::atomic<std::uint32_t> *value = nullptr, std::uint32_t seen = 0) {
        const int r = static_cast<int>(g_role);
        if (g_role == Role::Vu) vu_charge();
        g_waiting_seen[r].store(seen);
        g_waiting_value[r].store(value);
        g_waiting_on[r].store(what);
    }
    ~WaitTimer() {
        const int r = static_cast<int>(g_role);
        if (g_role == Role::Vu) vu_charge();
        g_waiting_on[r].store(nullptr);
        g_waited_us[r].fetch_add(platform::clock_us() - start, std::memory_order_relaxed);
    }
};

#if !defined(__EMSCRIPTEN__) && !defined(__linux__)
// Without futexes a wait checks its condition every 100 us. On the Vita, pthread condition
// variables lost wake-ups and their timed waits never timed out (test 7: the VU thread slept
// on ring space the render thread had freed, and the render thread's 4 ms wait for work
// lasted minutes). Polling cannot lose a wake-up, and 100 us is nothing next to a frame.
// PS2_RING_SPIN (default 400; 0 = off): before sleeping 100 us (which on the Vita lasts longer, one scheduler
// slice), poll the condition for about 10-30 us: a ring hand-off between two cores costs a few us, not a sleep.
// Each thread has its own core, so the short spin takes nothing from the others.
std::atomic<std::uint64_t> g_spin_ok{0}, g_spin_nap{0};
template <typename F>
bool spin_until(F done) {
    static const int budget = [] {
        // PS2_RING_SPIN_LONG (default 0 = off): a longer spin (iterations of `yield`, about 25 ns each, so 6000 is
        // roughly 150 us) before the 100 us sleep, which on the Vita lasts a whole scheduler slice. In the showroom
        // 511,507 waits per 30 s went to sleep; a hand-off between two cores should cost microseconds.
        const char *l = std::getenv("PS2_RING_SPIN_LONG");
        const int lng = l ? std::atoi(l) : 0;
        if (lng > 0) return lng;
        const char *e = std::getenv("PS2_RING_SPIN");
        return e ? std::atoi(e) : 400;
    }();
    for (int i = 0; i < budget; ++i) {
        if (done()) return g_spin_ok.fetch_add(1, std::memory_order_relaxed), true;
#if defined(__arm__) || defined(__aarch64__)
        __asm__ volatile("yield");
#endif
    }
    g_spin_nap.fetch_add(1, std::memory_order_relaxed);
    return false;
}

void nap() {
#ifdef __vita__
    sceKernelDelayThread(100);
#else
    std::this_thread::sleep_for(std::chrono::microseconds(100));
#endif
}
#endif

#if defined(__linux__) && !defined(__EMSCRIPTEN__)
void futex_wait(std::atomic<std::uint32_t> &word, std::uint32_t seen, int timeout_ms) {
    timespec limit{timeout_ms / 1000, static_cast<long>(timeout_ms % 1000) * 1000000L};
    syscall(SYS_futex, reinterpret_cast<std::uint32_t *>(&word), FUTEX_WAIT_PRIVATE, seen, timeout_ms < 0 ? nullptr : &limit, nullptr, 0);
}

void futex_wake(std::atomic<std::uint32_t> &word) { syscall(SYS_futex, reinterpret_cast<std::uint32_t *>(&word), FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0); }
#endif

}

#ifdef __EMSCRIPTEN__
EM_ASYNC_JS(void, ps2_wait_async, (std::atomic<std::uint32_t> *word, std::uint32_t seen, int timeout_ms), {
    const result = Atomics.waitAsync(HEAP32, word >> 2, seen, timeout_ms);
    if (result.async) await result.value;
});
#endif

double waited_ms(Role role) { return static_cast<double>(g_waited_us[static_cast<int>(role)].load(std::memory_order_relaxed)) / 1000.0; }

void wait(std::atomic<std::uint32_t> &value, std::uint32_t seen, const char *what) {
    const WaitTimer timer(what, &value, seen);
#ifdef __EMSCRIPTEN__
    emscripten_futex_wait(&value, seen, INFINITY);
#elif defined(__linux__)
    futex_wait(value, seen, -1);
#else
    while (value.load() == seen) {
        if (spin_until([&] { return value.load() != seen; })) break;
        nap();
    }
#endif
}

void spin_report() {
#ifdef __vita__
    static const bool dbg = [] { const char *e = std::getenv("PS2_SPEED_DEBUG"); return e && *e && *e != '0'; }();
    if (dbg)
        std::fprintf(stderr, "[speed2] ring waits: %llu ended within the spin (no sleep), %llu went on to sleep 100 us\n",
                     static_cast<unsigned long long>(g_spin_ok.load()), static_cast<unsigned long long>(g_spin_nap.load()));
#endif
}

const char *waiting_on(Role role) { return g_waiting_on[static_cast<int>(role)].load(std::memory_order_relaxed); }

std::string describe_waits() {
    static const char *const kRole[4] = {"emulation", "vu", "render", "gl"};
    std::string out;
    for (int r = 0; r < 4; ++r) {
        const char *what = g_waiting_on[r].load();
        const std::atomic<std::uint32_t> *value = g_waiting_value[r].load();
        char line[160];
        if (!what) std::snprintf(line, sizeof line, "%s: running", kRole[r]);
        else if (value) std::snprintf(line, sizeof line, "%s: waits on %s (seen %u, now %u)", kRole[r], what, g_waiting_seen[r].load(), value->load());
        else std::snprintf(line, sizeof line, "%s: waits on %s", kRole[r], what);
        out += (r ? "; " : "") + std::string(line);
    }
    char rings[160];
    std::snprintf(rings, sizeof rings, "; rings: vu %s, render %s", g_vu.idle() ? "empty" : "has work", g_render.idle() ? "empty" : "has work");
    return out + rings;
}

void notify(std::atomic<std::uint32_t> &value) {
#ifdef __EMSCRIPTEN__
    emscripten_futex_wake(&value, INT_MAX);
#elif defined(__linux__)
    futex_wake(value);
#else
    (void)value;  // waiters poll
#endif
}

Ring &render() { return g_render; }
Ring &vu() { return g_vu; }
Role &role() { return g_role; }

Ring &outbox() {
    if (g_role == Role::Emulation && g_vu.active()) return g_vu;
    return g_render;
}

bool active() { return g_render.active(); }
bool vu_active() { return g_vu.active(); }

void post(Type type, std::uint32_t arg0, std::uint32_t arg1, const void *data, std::uint32_t bytes) { outbox().post(type, arg0, arg1, data, bytes); }

void Ring::start(std::size_t capacity) {
    buffer_ = std::make_unique<std::uint8_t[]>(capacity);
    capacity_ = capacity;
}

void Ring::post(Type type, std::uint32_t arg0, std::uint32_t arg1, const void *data, std::uint32_t bytes) {
    const std::uint64_t need = sizeof(Header) + align16(bytes);
    std::uint64_t head = head_.load(std::memory_order_relaxed);
    for (;;) {
        const std::uint64_t pos = head % capacity_;
        const std::uint64_t pad = pos + need > capacity_ ? capacity_ - pos : 0;
        const std::uint32_t seen = freed_.load(std::memory_order_acquire);
        if (head + pad + need - tail_.load(std::memory_order_acquire) <= capacity_) {
            if (pad) {
                const Header wrap{kWrap, 0, 0, 0};
                std::memcpy(buffer_.get() + pos, &wrap, sizeof wrap);
                head += pad;
            }
            break;
        }
        producer_waiting_.store(1);
        if (head + pad + need - tail_.load() > capacity_) wait(freed_, seen, space_name_ ? space_name_ : this == &g_vu ? "space in the vu ring" : "space in the render ring");
    }
    std::uint8_t *at = buffer_.get() + head % capacity_;
    const Header h{type, bytes, arg0, arg1};
    std::memcpy(at, &h, sizeof h);
    if (bytes) std::memcpy(at + sizeof h, data, bytes);
    head_.store(head + need, std::memory_order_release);
    posted_.fetch_add(1);
    wake_consumer();
}

std::uint8_t *Ring::reserve(Type type, std::uint32_t arg0, std::uint32_t arg1, std::uint32_t max_bytes) {
    const std::uint64_t need = sizeof(Header) + align16(max_bytes);
    std::uint64_t head = head_.load(std::memory_order_relaxed);
    for (;;) {
        const std::uint64_t pos = head % capacity_;
        const std::uint64_t pad = pos + need > capacity_ ? capacity_ - pos : 0;
        const std::uint32_t seen = freed_.load(std::memory_order_acquire);
        if (head + pad + need - tail_.load(std::memory_order_acquire) <= capacity_) {
            if (pad) {
                const Header wrap{kWrap, 0, 0, 0};
                std::memcpy(buffer_.get() + pos, &wrap, sizeof wrap);
                head += pad;
            }
            break;
        }
        producer_waiting_.store(1);
        if (head + pad + need - tail_.load() > capacity_) wait(freed_, seen, space_name_ ? space_name_ : "space in the render ring");
    }
    reserved_at_ = head;
    reserved_ = Header{type, 0, arg0, arg1};
    return buffer_.get() + head % capacity_ + sizeof(Header);
}

void Ring::publish(std::uint32_t used_bytes) {
    reserved_.bytes = used_bytes;
    std::memcpy(buffer_.get() + reserved_at_ % capacity_, &reserved_, sizeof reserved_);
    head_.store(reserved_at_ + sizeof(Header) + align16(used_bytes), std::memory_order_release);
    posted_.fetch_add(1);
    wake_consumer();
}

bool Ring::peek(Header &header, const std::uint8_t *&payload) {
    std::uint64_t tail = tail_.load(std::memory_order_relaxed);
    const std::uint64_t head = head_.load(std::memory_order_acquire);
    while (tail != head) {
        const std::uint64_t pos = tail % capacity_;
        std::memcpy(&header, buffer_.get() + pos, sizeof header);
        if (header.type != kWrap) {
            payload = buffer_.get() + pos + sizeof header;
            return true;
        }
        tail += capacity_ - pos;
        tail_.store(tail, std::memory_order_release);
    }
    return false;
}

void Ring::pop(const Header &header) {
    tail_.store(tail_.load(std::memory_order_relaxed) + sizeof(Header) + align16(header.bytes), std::memory_order_release);
    freed_.fetch_add(1);
    if (producer_waiting_.exchange(0)) notify(freed_);
}

void Ring::wake() {
    posted_.fetch_add(1);
    wake_consumer();
}

// Wakes a consumer in wait_for_work (without futexes it polls and needs no wake-up).
void Ring::wake_consumer() {
    if (consumer_waiting_.exchange(0)) notify(posted_);
}

void Ring::wait_for_work(int timeout_ms) {
    const std::uint32_t seen = posted_.load();
    consumer_waiting_.store(1);
    if (head_.load() != tail_.load()) {
        consumer_waiting_.store(0);
        return;
    }
    const WaitTimer timer(work_name_ ? work_name_ : this == &g_vu ? "work in the vu ring" : "work in the render ring");
#ifdef __EMSCRIPTEN__
    if (emscripten_is_main_browser_thread()) ps2_wait_async(&posted_, seen, timeout_ms);
    else emscripten_futex_wait(&posted_, seen, timeout_ms);
#elif defined(__linux__)
    futex_wait(posted_, seen, timeout_ms);
#else
    const std::uint64_t until = platform::clock_us() + static_cast<std::uint64_t>(timeout_ms < 0 ? 0 : timeout_ms) * 1000u;
    while (posted_.load() == seen && head_.load() == tail_.load() && (timeout_ms < 0 || platform::clock_us() < until)) {
        if (spin_until([&] { return posted_.load() != seen || head_.load() != tail_.load(); })) break;
        nap();
    }
    consumer_waiting_.store(0);
#endif
}

}
