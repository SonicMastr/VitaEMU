#include "storage/emmc_layout.h"

#include <algorithm>
#include <cstring>
#include <iterator>

namespace vitaemu {

namespace {

constexpr std::string_view kMagic = "Sony Computer Entertainment Inc.";  // 32 characters
constexpr std::size_t kEntries = 16, kEntrySize = 0x11, kEntriesAt = 0x50;

bool known_code(std::uint8_t c) { return c <= 0xE; }
bool known_type(std::uint8_t t) { return t == 0 || t == 6 || t == 7 || t == 0xB || t == 0xDA; }

std::uint64_t align_up(std::uint64_t v, std::uint64_t a) { return (v + a - 1) / a * a; }

}  // namespace

const char* part_name(PartCode code) {
    static const char* const names[] = {"empty", "idstorage", "slb2", "os0", "vs0", "vd0",     "tm0", "ur0",
                                        "ux0",   "gro0",      "grw0", "ud0", "sa0", "mediaid", "pd0"};
    const auto i = static_cast<std::size_t>(code);
    return i < std::size(names) ? names[i] : "unknown";
}

Bytes MasterBlock::serialise() const {
    if (partitions.size() > kEntries)
        throw std::invalid_argument("a master block holds at most 16 partitions");
    Bytes out(0x200, 0);
    std::ranges::copy(kMagic, out.begin());
    wr32(out, 0x20, version);
    wr32(out, 0x24, size);
    wr32(out, 0x30, loader_start);
    wr32(out, 0x34, loader_count);
    wr32(out, 0x38, current_bl_lba);
    wr32(out, 0x3C, bank0_lba);
    wr32(out, 0x40, bank1_lba);
    wr32(out, 0x44, current_os_lba);
    for (std::size_t i = 0; i < partitions.size(); i++) {
        const Partition& p = partitions[i];
        const std::size_t at = kEntriesAt + i * kEntrySize;
        wr32(out, at, p.offset);
        wr32(out, at + 4, p.size);
        out[at + 8] = static_cast<std::uint8_t>(p.code);
        out[at + 9] = static_cast<std::uint8_t>(p.type);
        out[at + 10] = p.active ? 1 : 0;
        wr32(out, at + 11, p.flags);
    }
    out[0x1FE] = 0x55;
    out[0x1FF] = 0xAA;
    return out;
}

MasterBlock MasterBlock::parse(ByteSpan sector0) {
    if (sector0.size() < 0x200)
        throw FormatError("master block is shorter than one sector");
    if (!text_in(sector0).starts_with(kMagic))
        throw FormatError("not an SCE master block: wrong magic");
    MasterBlock mb;
    mb.version = rd32(sector0, 0x20);
    if (mb.version != 3)
        throw FormatError("master block version " + std::to_string(mb.version) + " is not supported (3 expected)");
    if (rd16(sector0, 0x1FE) != 0xAA55)
        throw FormatError("master block has no boot signature");
    mb.size = rd32(sector0, 0x24);
    mb.loader_start = rd32(sector0, 0x30);
    mb.loader_count = rd32(sector0, 0x34);
    mb.current_bl_lba = rd32(sector0, 0x38);
    mb.bank0_lba = rd32(sector0, 0x3C);
    mb.bank1_lba = rd32(sector0, 0x40);
    mb.current_os_lba = rd32(sector0, 0x44);
    for (std::size_t i = 0; i < kEntries; i++) {
        const std::size_t at = kEntriesAt + i * kEntrySize;
        const std::uint8_t code = rd8(sector0, at + 8);
        const std::uint8_t type = rd8(sector0, at + 9);
        if (!known_code(code) || !known_type(type))
            throw FormatError("master block partition " + std::to_string(i) + " has an unknown code or type");
        Partition p;
        p.offset = rd32(sector0, at);
        p.size = rd32(sector0, at + 4);
        p.code = static_cast<PartCode>(code);
        p.type = static_cast<PartType>(type);
        p.active = (rd8(sector0, at + 10) & 1) != 0;
        p.flags = rd32(sector0, at + 11);
        if (p.offset == 0)
            continue;  // unused entry
        if (p.offset > mb.size || p.size > mb.size - p.offset) {
            throw FormatError(std::string("master block partition ") + part_name(p.code) +
                              " passes the end of the device");
        }
        mb.partitions.push_back(p);
    }
    // HENkaku Enso has one entry of os0 begin at the third sector, where its own loader is, and leaves the size as it
    // was. No loader of the console minds.
    std::vector<Partition> sorted;
    std::ranges::copy_if(mb.partitions, std::back_inserter(sorted),
                         [](const Partition& p) { return p.code != PartCode::Os0 || p.offset != kEnsoSector; });
    std::ranges::sort(sorted, [](const Partition& a, const Partition& b) { return a.offset < b.offset; });
    for (std::size_t i = 1; i < sorted.size(); i++) {
        if (sorted[i].offset < sorted[i - 1].offset + sorted[i - 1].size) {
            throw FormatError(std::string("master block partitions ") + part_name(sorted[i - 1].code) + " and " +
                              part_name(sorted[i].code) + " overlap");
        }
    }
    return mb;
}

const Partition* MasterBlock::find(PartCode code, bool active) const {
    for (const Partition& p : partitions) {
        if (p.code == code && p.active == active)
            return &p;
    }
    return nullptr;
}

std::uint64_t layout_sectors(const std::vector<LayoutRequest>& requests) {
    std::uint64_t at = kFirstPartitionSector;
    for (std::size_t i = 0; i < requests.size(); i++) {
        if (i != 0)
            at = align_up(at, kPartitionAlignment);
        at += requests[i].min_sectors;
    }
    return align_up(at, kPartitionAlignment);
}

MasterBlock make_layout(const std::vector<LayoutRequest>& requests, std::uint32_t total_sectors) {
    if (requests.size() > kEntries)
        throw std::invalid_argument("a master block holds at most 16 partitions");
    if (layout_sectors(requests) > total_sectors) {
        throw std::invalid_argument("the partitions need " + std::to_string(layout_sectors(requests)) +
                                    " sectors; the device has " + std::to_string(total_sectors));
    }
    MasterBlock mb;
    mb.size = total_sectors;
    std::uint64_t at = kFirstPartitionSector;
    for (std::size_t i = 0; i < requests.size(); i++) {
        if (requests[i].min_sectors == 0)
            throw std::invalid_argument("a partition cannot be empty");
        if (i != 0)
            at = align_up(at, kPartitionAlignment);
        Partition p;
        p.offset = static_cast<std::uint32_t>(at);
        p.size = requests[i].min_sectors;
        p.code = requests[i].code;
        p.type = requests[i].type;
        p.active = requests[i].active;
        p.flags = requests[i].rights;
        mb.partitions.push_back(p);
        at += p.size;
    }
    return mb;
}

}  // namespace vitaemu
