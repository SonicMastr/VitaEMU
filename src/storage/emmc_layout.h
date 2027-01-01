// The SCE master block: sector 0 of the eMMC, with the partition table and the
// locations the boot loaders read. Field meanings are in docs/boot and in psp2
// (sys/internal/include/driver/mbr.h, first_loader/boot.c, second_loader/partition.c).
#pragma once

#include <cstdint>
#include <vector>

#include "common/bytes.h"

namespace vitaemu {

enum class PartCode : std::uint8_t {
    Empty = 0,
    IdStorage = 1,
    Slb2 = 2,
    Os0 = 3,
    Vs0 = 4,
    Vd0 = 5,
    Tm0 = 6,
    Ur0 = 7,
    Ux0 = 8,
    Gro0 = 9,
    Grw0 = 0xA,
    Ud0 = 0xB,
    Sa0 = 0xC,
    MediaId = 0xD,
    Pd0 = 0xE,
};
enum class PartType : std::uint8_t { None = 0, Fat16 = 6, ExFat = 7, Unknown = 0xB, Raw = 0xDA };

const char* part_name(PartCode code);

struct Partition {
    std::uint32_t offset = 0, size = 0;  // in sectors
    PartCode code = PartCode::Empty;
    PartType type = PartType::None;
    bool active = false;
    std::uint32_t flags = 0;  // the lower half is who may use it, as the kernel's access manager reads it
    bool operator==(const Partition&) const = default;
};

inline constexpr std::uint32_t kEnsoSector = 2;

struct MasterBlock {
    std::uint32_t version = 3;
    std::uint32_t size = 0;  // of the device, in sectors
    // first_loader reads loader_count sectors (1 to 0xDE) from loader_start and expects
    // the second_loader image there.
    std::uint32_t loader_start = 0, loader_count = 0;
    // The boot partition in use, and both of them: bank 0 at 0x3C, bank 1 at 0x40.
    // second_loader and the updater number the bank in use by comparing current_bl_lba with
    // one of the two; the number picks its word among the versions (docs/boot/snvs.md).
    std::uint32_t current_bl_lba = 0, bank0_lba = 0, bank1_lba = 0, current_os_lba = 0;
    std::vector<Partition> partitions;  // at most 16

    Bytes serialise() const;
    // Throws FormatError on a wrong magic, version or signature, an unknown partition
    // code or type, and partitions that overlap or pass the end of the device. An os0 at kEnsoSector may overlap.
    static MasterBlock parse(ByteSpan sector0);
    // The n-th partition with this code and active state; nullptr when there is none.
    const Partition* find(PartCode code, bool active) const;
    bool operator==(const MasterBlock&) const = default;
};

struct LayoutRequest {
    PartCode code{};
    PartType type{};
    bool active = false;
    std::uint32_t min_sectors = 0;
    std::uint16_t rights = 0;
};

inline constexpr std::uint32_t kFirstPartitionSector = 0x200;
inline constexpr std::uint32_t kPartitionAlignment = 0x800;  // 1 MiB

// Sectors needed for these partitions, laid out in order.
std::uint64_t layout_sectors(const std::vector<LayoutRequest>& requests);
// Lays the partitions out in order: the first at sector 0x200, the others on 1 MiB
// boundaries. Throws std::invalid_argument when there are more than 16 or they do not fit.
MasterBlock make_layout(const std::vector<LayoutRequest>& requests, std::uint32_t total_sectors);

}  // namespace vitaemu
