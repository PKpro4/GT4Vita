// C++ port of scripts/gt4_core.py. CORE.GT4 is a 6-byte header (flags u16, inflated
// size u32) and a raw deflate stream. Inflated: two length-prefixed strings, a section
// count and the entry point, then (address, size, bytes) sections, which are merged
// (overlaps must agree) and written as one ELF program header each.

#include "gt4_core.hpp"

#include "ps2/disc.hpp"

#include <zlib.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr std::uint32_t kR5900Flags = 0x20924001u;

template <typename T>
T get(const Bytes &b, std::size_t at) {
    T v;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

void put16(Bytes &b, std::uint16_t v) { b.insert(b.end(), {static_cast<std::uint8_t>(v), static_cast<std::uint8_t>(v >> 8)}); }
void put32(Bytes &b, std::uint32_t v) {
    put16(b, static_cast<std::uint16_t>(v));
    put16(b, static_cast<std::uint16_t>(v >> 16));
}

bool fail(const char *what) {
    std::fprintf(stderr, "[core] %s\n", what);
    return false;
}

}

bool extract_gt4_core(const std::string &elf_path) {
    const auto file = ps2::disc::find("CORE.GT4");
    if (!file || file->directory) return fail("no CORE.GT4 on the disc");
    Bytes core((static_cast<std::size_t>(file->size) + ps2::disc::kSector - 1) / ps2::disc::kSector * ps2::disc::kSector);
    if (core.size() < 6 || !ps2::disc::read(file->sector, static_cast<std::uint32_t>(core.size() / ps2::disc::kSector), core.data()))
        return fail("cannot read CORE.GT4");
    core.resize(file->size);

    Bytes image(get<std::uint32_t>(core, 2));
    z_stream z{};
    if (inflateInit2(&z, -15) != Z_OK) return fail("zlib init failed");
    z.next_in = core.data() + 6;
    z.avail_in = static_cast<uInt>(core.size() - 6);
    z.next_out = image.data();
    z.avail_out = static_cast<uInt>(image.size());
    const int inflated = inflate(&z, Z_FINISH);
    const bool whole = inflated == Z_STREAM_END && z.total_out == image.size();
    inflateEnd(&z);
    if (!whole) return fail("CORE.GT4 is not a deflate stream of the size its header gives");

    std::size_t at = 0;
    for (int i = 0; i < 2; ++i) at += 2 + get<std::uint16_t>(image, at);
    const std::int32_t count = get<std::int32_t>(image, at);
    const std::uint32_t entry = get<std::uint32_t>(image, at + 4);
    at += 8;
    struct Part {
        std::uint32_t address;
        std::size_t offset, size;
    };
    std::vector<Part> parts;
    for (std::int32_t i = 0; i < count; ++i) {
        const std::uint32_t address = get<std::uint32_t>(image, at), size = get<std::uint32_t>(image, at + 4);
        parts.push_back({address, at + 8, size});
        at += 8 + size;
    }
    if (at != image.size()) return fail("CORE.GT4 section table does not end at the end of the image");

    std::stable_sort(parts.begin(), parts.end(), [](const Part &a, const Part &b) { return a.address != b.address ? a.address < b.address : a.size > b.size; });
    std::vector<std::pair<std::uint32_t, Bytes>> segments;
    for (const Part &p : parts) {
        const std::uint8_t *data = image.data() + p.offset;
        if (!segments.empty()) {
            auto &[start, body] = segments.back();
            if (p.address < start + body.size()) {
                const std::size_t from = p.address - start, overlap = std::min(p.size, body.size() - from);
                if (std::memcmp(body.data() + from, data, overlap) != 0) return fail("CORE.GT4 sections overlap with different bytes");
                body.insert(body.end(), data + overlap, data + p.size);
                continue;
            }
        }
        segments.emplace_back(p.address, Bytes(data, data + p.size));
    }

    constexpr std::uint32_t kHeader = 52, kProgramHeader = 32;
    const std::uint32_t first = (kHeader + kProgramHeader * static_cast<std::uint32_t>(segments.size()) + 0xFFFu) & ~0xFFFu;
    Bytes headers, bodies;
    for (const auto &[address, data] : segments) {
        bodies.resize(bodies.size() + ((0u - (first + static_cast<std::uint32_t>(bodies.size()))) & 0x7Fu));
        for (const std::uint32_t v : {1u, first + static_cast<std::uint32_t>(bodies.size()), address, address, static_cast<std::uint32_t>(data.size()),
                                      static_cast<std::uint32_t>(data.size()), 7u, 0x80u})
            put32(headers, v);
        bodies.insert(bodies.end(), data.begin(), data.end());
    }
    Bytes elf{0x7F, 'E', 'L', 'F', 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    put16(elf, 2);
    put16(elf, 8);
    put32(elf, 1);
    put32(elf, entry);
    put32(elf, kHeader);
    put32(elf, 0);
    put32(elf, kR5900Flags);
    for (const std::uint16_t v : {kHeader, kProgramHeader, static_cast<std::uint32_t>(segments.size()), 40u, 0u, 0u}) put16(elf, v);
    elf.insert(elf.end(), headers.begin(), headers.end());
    elf.resize(first);
    elf.insert(elf.end(), bodies.begin(), bodies.end());

    std::FILE *out = std::fopen(elf_path.c_str(), "wb");
    const bool written = out && std::fwrite(elf.data(), 1, elf.size(), out) == elf.size();
    if (out && std::fclose(out) != 0) return fail("cannot finish writing the ELF");
    if (!written) return fail("cannot write the ELF");
    std::fprintf(stderr, "[core] CORE.GT4: %llu segments, entry 0x%08X -> %s\n", static_cast<unsigned long long>(segments.size()), entry, elf_path.c_str());
    return true;
}
