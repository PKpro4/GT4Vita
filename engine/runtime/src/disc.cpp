#include "ps2/disc.hpp"

#include "ps2/platform.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <map>
#include <vector>
#include <mutex>

namespace ps2::disc {

namespace {

Reader g_reader;
Probe g_probe;
std::uint64_t g_size = 0;
std::uint32_t g_layer1 = 0;
std::map<std::string, Entry> g_index;

// PS2_DISC_CACHE (default on; 0 = off): the Vita reads the image with one sceIoPread per request, and the game's
// streaming asks for small pieces. Requests of up to 256 KB are served from 256 KB aligned chunks (8 kept,
// least recently used goes first); bigger ones read straight through. The bytes are the same.
constexpr std::size_t kChunk = 256 * 1024, kChunks = 8;
struct Chunk {
    std::uint64_t at = ~0ull, used = 0;
    std::size_t got = 0;
    std::vector<std::uint8_t> data;
};
Chunk g_chunks[kChunks];
std::mutex g_chunk_mutex;
std::uint64_t g_chunk_clock = 0, g_chunk_hits = 0, g_chunk_loads = 0, g_chunk_direct = 0;
bool cache_on() {
    static const bool on = [] {
        const char *e = std::getenv("PS2_DISC_CACHE");
        return !e || std::strcmp(e, "0") != 0;
    }();
    return on;
}
std::size_t cached_read(std::uint64_t offset, void *out, std::size_t bytes) {
    auto *dst = static_cast<std::uint8_t *>(out);
    std::size_t done = 0;
    std::lock_guard<std::mutex> lock(g_chunk_mutex);
    while (done < bytes) {
        const std::uint64_t pos = offset + done, base = pos / kChunk * kChunk;
        Chunk *c = nullptr;
        for (Chunk &k : g_chunks)
            if (k.at == base) c = &k;
        if (c) {
            ++g_chunk_hits;
        } else {
            c = &g_chunks[0];
            for (Chunk &k : g_chunks)
                if (k.used < c->used) c = &k;
            if (c->data.empty()) c->data.resize(kChunk);
            c->got = g_reader(base, c->data.data(), kChunk);
            c->at = base;
            ++g_chunk_loads;
        }
        c->used = ++g_chunk_clock;
        const std::size_t in = static_cast<std::size_t>(pos - base);
        if (in >= c->got) break;
        const std::size_t n = std::min(bytes - done, c->got - in);
        std::memcpy(dst + done, c->data.data() + in, n);
        done += n;
        if (c->got < kChunk) break;
    }
    return done;
}

std::uint32_t u32(const std::uint8_t *p) {
    std::uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

std::string upper(std::string s) {
    for (char &c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

void walk(std::uint32_t base, std::uint32_t lba, std::uint32_t size, const std::string &prefix, int depth) {
    if (depth > 16) return;
    std::vector<std::uint8_t> data((size + kSector - 1) / kSector * kSector);
    if (!read(base + lba, static_cast<std::uint32_t>(data.size() / kSector), data.data())) return;
    std::size_t off = 0;
    while (off < size) {
        const std::uint8_t length = data[off];
        if (!length) {
            off = (off / kSector + 1) * kSector;
            continue;
        }
        const std::uint8_t *rec = &data[off];
        off += length;
        const std::uint8_t name_len = rec[32];
        std::string name(reinterpret_cast<const char *>(rec + 33), name_len);
        if (name_len == 1 && (name[0] == 0 || name[0] == 1)) continue;
        const auto semi = name.find(';');
        if (semi != std::string::npos) name = name.substr(0, semi);
        const std::string path = prefix + upper(name);
        const bool dir = rec[25] & 2;
        const Entry entry{base + u32(rec + 2), u32(rec + 10), dir};
        g_index[path] = entry;
        if (dir) walk(base, u32(rec + 2), u32(rec + 10), path + "/", depth + 1);
    }
}

void index_layer(std::uint32_t pvd_sector, std::uint32_t base) {
    std::uint8_t pvd[kSector];
    if (!read(pvd_sector, 1, pvd) || std::memcmp(pvd, "\x01" "CD001", 6) != 0) return;
    walk(base, u32(pvd + 158), u32(pvd + 166), "", 0);
}

}

bool open(const std::string &path) {
    // FAT32 (for example a Vita memory card on an SD2Vita adapter) holds no file of 4 GB or
    // more, so when <path> is missing the image may be split into <path>.0, <path>.1, ...
    struct Part {
        platform::File *file;
        std::uint64_t start, size;
    };
    std::vector<Part> parts;
    if (platform::File *whole = platform::open_read(path.c_str())) {
        parts.push_back({whole, 0, platform::size(whole)});
    } else {
        for (std::uint64_t start = 0;; start += parts.back().size) {
            platform::File *file = platform::open_read((path + "." + std::to_string(parts.size())).c_str());
            if (!file) break;
            parts.push_back({file, start, platform::size(file)});
        }
    }
    if (parts.empty()) return false;
    if (parts.size() > 1) std::fprintf(stderr, "[disc] %s is split into %llu parts\n", path.c_str(), static_cast<unsigned long long>(parts.size()));
    return open(path, parts.back().start + parts.back().size, [parts](std::uint64_t offset, void *out, std::size_t bytes) {
        std::size_t done = 0;
        for (const Part &p : parts) {
            const std::uint64_t at = offset + done;
            if (done == bytes || at < p.start || at >= p.start + p.size) continue;
            const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(bytes - done, p.start + p.size - at));
            const std::size_t got = platform::read_at(p.file, at - p.start, static_cast<std::uint8_t *>(out) + done, n);
            done += got;
            if (got != n) break;
        }
        return done;
    });
}

bool open(const std::string &name, std::uint64_t size, Reader reader, Probe probe) {
    g_reader = std::move(reader);
    g_probe = std::move(probe);
    g_size = size;
    g_index.clear();
    index_layer(16, 0);
    std::uint8_t pvd[kSector];
    read(16, 1, pvd);
    const std::uint32_t layer0 = u32(pvd + 80);
    for (std::uint32_t s = layer0; s < layer0 + 64 && static_cast<std::uint64_t>(s) * kSector < g_size; ++s) {
        std::uint8_t probe[kSector];
        if (read(s, 1, probe) && std::memcmp(probe, "\x01" "CD001", 6) == 0) {
            g_layer1 = s - 16;
            index_layer(s, g_layer1);
            break;
        }
    }
    std::fprintf(stderr, "[disc] %s: %llu files, %llu sectors, layer 1 at %u\n", name.c_str(), static_cast<unsigned long long>(g_index.size()),
                 static_cast<unsigned long long>(g_size / kSector), g_layer1);
    return true;
}

bool is_open() { return static_cast<bool>(g_reader); }

bool read(std::uint32_t sector, std::uint32_t count, void *out) {
    if (!g_reader) return false;
    const std::size_t want = static_cast<std::size_t>(count) * kSector;
    const std::uint64_t offset = static_cast<std::uint64_t>(sector) * kSector;
    const bool cached = !g_probe && want <= kChunk && cache_on();
    if (!cached) {
        std::lock_guard<std::mutex> lock(g_chunk_mutex);
        ++g_chunk_direct;
    }
    const std::size_t got = cached ? cached_read(offset, out, want) : g_reader(offset, out, want);
    if (got < want) std::memset(static_cast<std::uint8_t *>(out) + got, 0, want - got);
    return got > 0 || !count;
}

void report() {
    static const bool dbg = [] { const char *e = std::getenv("PS2_SPEED_DEBUG"); return e && *e && *e != '0'; }();
    if (!dbg) return;
    std::lock_guard<std::mutex> lock(g_chunk_mutex);
    std::fprintf(stderr, "[speed2] disc cache (%s): %llu chunk hits, %llu chunk loads of %llu KB, %llu direct reads\n", cache_on() ? "on" : "off",
                 static_cast<unsigned long long>(g_chunk_hits), static_cast<unsigned long long>(g_chunk_loads), static_cast<unsigned long long>(kChunk / 1024), static_cast<unsigned long long>(g_chunk_direct));
}

bool ready(std::uint32_t sector, std::uint32_t count) {
    return !g_probe || g_probe(static_cast<std::uint64_t>(sector) * kSector, static_cast<std::size_t>(count) * kSector);
}

std::optional<Entry> find(const std::string &raw) {
    std::string path = raw;
    const auto colon = path.find(':');
    if (colon != std::string::npos) path = path.substr(colon + 1);
    std::replace(path.begin(), path.end(), '\\', '/');
    const auto semi = path.find(';');
    if (semi != std::string::npos) path = path.substr(0, semi);
    while (!path.empty() && path.front() == '/') path.erase(path.begin());
    auto it = g_index.find(upper(path));
    if (it == g_index.end()) return std::nullopt;
    return it->second;
}

std::uint32_t layer1_start() { return g_layer1; }
std::uint64_t sector_count() { return g_size / kSector; }

}
