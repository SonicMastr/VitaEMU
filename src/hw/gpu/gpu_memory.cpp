#include "hw/gpu/gpu_memory.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace vitaemu {

namespace {
std::uint32_t little(const std::uint8_t* b) { return b[0] | b[1] << 8 | b[2] << 16 | static_cast<std::uint32_t>(b[3]) << 24; }
}  // namespace

Addr GpuMemory::entry(Addr at) const {
    std::uint8_t bytes[4];
    if (!bus_.read_block(at, bytes)) {
        char text[80];
        std::snprintf(text, sizeof text, "its page tables are not in memory: 0x%08x", static_cast<unsigned>(at));
        throw GpuFault(text);
    }
    return little(bytes);
}

std::optional<Addr> GpuMemory::physical(std::uint32_t at) const {
    // An entry of the directory: valid, the size of the pages, and where the table is, which
    // is as long as it has pages and lies on a multiple of its length.
    static constexpr unsigned kShifts[8] = {12, 14, 16, 18, 20, 22, 0, 0};
    const Addr table = entry(directory_ + 4 * (at >> 22));
    const unsigned shift = kShifts[table >> 1 & 7];
    if (!(table & 1) || !shift)
        return std::nullopt;
    const Addr page = entry((table & ~15u) + 4 * ((at & 0x3FFFFF) >> shift));
    if (!(page & 1))
        return std::nullopt;
    const Addr inside = (1u << shift) - 1;
    return (page & ~inside & ~0xFFFu) | (at & inside);
}

template <typename Piece>
void GpuMemory::pieces(std::uint32_t at, std::size_t size, const char* what, Piece&& piece) const {
    for (std::size_t done = 0; done < size;) {
        const std::uint32_t here = at + static_cast<std::uint32_t>(done);
        const std::size_t length = std::min<std::size_t>(size - done, 0x1000 - (here & 0xFFF));
        const std::optional<Addr> where = physical(here);
        if (!where || !piece(*where, done, length)) {
            char text[80];
            std::snprintf(text, sizeof text, "it %s 0x%08x, which %s", what, static_cast<unsigned>(here), where ? "is no memory" : "has no page");
            throw GpuFault(text);
        }
        done += length;
    }
}

void GpuMemory::read(std::uint32_t at, void* out, std::size_t size) const {
    pieces(at, size, "reads", [&](Addr where, std::size_t done, std::size_t length) {
        return bus_.read_block(where, {static_cast<std::uint8_t*>(out) + done, length});
    });
}

void GpuMemory::write(std::uint32_t at, const void* data, std::size_t size) {
    pieces(at, size, "writes", [&](Addr where, std::size_t done, std::size_t length) {
        return bus_.write_block(where, {static_cast<const std::uint8_t*>(data) + done, length});
    });
}

std::uint32_t GpuMemory::word(std::uint32_t at) const {
    std::uint8_t bytes[4];
    read(at, bytes, 4);
    return little(bytes);
}

void GpuMemory::set_word(std::uint32_t at, std::uint32_t value) {
    const std::uint8_t bytes[4] = {static_cast<std::uint8_t>(value), static_cast<std::uint8_t>(value >> 8), static_cast<std::uint8_t>(value >> 16),
                                   static_cast<std::uint8_t>(value >> 24)};
    write(at, bytes, 4);
}

std::uint8_t* GpuView::page(std::uint32_t at) {
    auto& table = pages_[at >> 22];
    if (!table)
        table = std::make_unique<std::array<std::uint8_t*, 1024>>();
    std::uint8_t*& page = (*table)[at >> 12 & 1023];
    if (!page) {
        const std::optional<Addr> where = memory_.physical(at & ~(kPage - 1));
        page = where ? bus_.ram(*where, kPage) : nullptr;
        if (!page) {
            char text[80];
            std::snprintf(text, sizeof text, "it needs 0x%08x, which %s", static_cast<unsigned>(at), where ? "is no memory" : "has no page");
            throw GpuFault(text);
        }
    }
    return page;
}

void GpuView::read(std::uint32_t at, void* out, std::size_t size) {
    for (std::size_t done = 0; done < size;) {
        const std::uint32_t here = at + static_cast<std::uint32_t>(done), inside = here % kPage;
        const std::size_t length = std::min<std::size_t>(size - done, kPage - inside);
        std::memcpy(static_cast<std::uint8_t*>(out) + done, page(here) + inside, length);
        done += length;
    }
}

std::uint32_t GpuView::word(std::uint32_t at) {
    if (at % kPage <= kPage - 4)
        return little(page(at) + at % kPage);
    std::uint8_t bytes[4];
    read(at, bytes, 4);
    return little(bytes);
}

}  // namespace vitaemu
