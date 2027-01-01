#include "boot/install.h"

#include <algorithm>
#include <array>
#include <format>
#include <optional>
#include <stdexcept>
#include <string_view>

#include "crypto/crypto.h"
#include "firmware/card_seed.h"
#include "firmware/motion_update.h"
#include "firmware/slb2.h"
#include "firmware/syscon_update.h"
#include "firmware/vs0_patch.h"
#include "hw/motion/motion_calibration.h"
#include "storage/fat16_volume.h"
#include "storage/volume_format.h"

namespace vitaemu {

namespace {

constexpr std::uint32_t kMiB = 0x800;  // sectors
constexpr std::uint32_t kSlb2Sectors = 0x2000;
constexpr std::uint32_t kMaxLoaderSectors = 0xDE;  // the first loader refuses 0xDF and up
constexpr std::uint32_t kSysconPackage = 0x08, kCpPackage = 0x0B, kMotionPackage = 0x0C;  // package types

std::uint32_t sectors_for(std::uint64_t bytes) {
    return static_cast<std::uint32_t>((bytes + kSectorSize - 1) / kSectorSize);
}

// The size a FAT or exFAT volume says it has, in sectors; 0 when the image has no usable boot sector.
std::uint64_t volume_sectors(const Bytes& image) {
    if (image.size() < 0x200 || image[0x1FE] != 0x55 || image[0x1FF] != 0xAA)
        return 0;
    // The factory's pd0 is exFAT, and its image ends with the last cluster in use.
    constexpr std::string_view kExFat = "EXFAT   ";
    if (std::equal(kExFat.begin(), kExFat.end(), image.begin() + 3)) {
        const std::uint64_t total = rd64(image, 0x48);
        const unsigned shift = image[0x6C];
        if (shift < 9 || shift > 12)
            return 0;
        return total > 0xFFFFFFFF ? total : total << (shift - 9);  // the caller refuses what is too large
    }
    const std::uint32_t bytes_per_sector = rd16(image, 0x0B);
    if (bytes_per_sector < 512 || bytes_per_sector > 4096 || (bytes_per_sector & (bytes_per_sector - 1)) != 0)
        return 0;
    const std::uint64_t total = rd16(image, 0x13) != 0 ? rd16(image, 0x13) : rd32(image, 0x20);
    return total * bytes_per_sector / kSectorSize;
}

const Bytes* image_of(const PupImages& pup, const char* name) {
    const auto it = pup.images.find(name);
    return it == pup.images.end() || it->second.empty() ? nullptr : &it->second;
}

std::uint32_t partition_sectors(const PupImages& pup, const char* name, std::uint32_t blank) {
    const Bytes* image = image_of(pup, name);
    if (!image)
        return blank;
    const std::uint64_t sectors = std::max<std::uint64_t>(sectors_for(image->size()), volume_sectors(*image));
    if (sectors > 0x7FFFFFFF)
        throw FormatError(std::string(name) + " image declares an impossible size");
    return static_cast<std::uint32_t>(sectors);
}

// The partitions of an installed console, in order. The first of each pair is the active one.
// Types and sizes of those no package fills are a PCH-2000's (Research/wiki/emmc.wiki), the rights those seen on
// consoles (Research/wiki/partitions.wiki). With 0 the access manager keeps the PSP emulator from the console's ID.
std::vector<LayoutRequest> layout_requests(const PupImages& pup) {
    const Bytes* slb2 = image_of(pup, "boot_slb2");
    const std::uint32_t boot = std::max(kSlb2Sectors, slb2 ? sectors_for(slb2->size()) : 0);
    const std::uint32_t os0 = partition_sectors(pup, "os0", 16 * kMiB);
    constexpr std::uint16_t kIds = 0x0F1F;
    constexpr std::uint16_t kFirmware = 0x0F0F;
    constexpr std::uint16_t kData = 0x0FFF;
    return {
        {PartCode::IdStorage, PartType::Raw, false, static_cast<std::uint32_t>(kIdStorageSectors), kIds},
        {PartCode::Slb2, PartType::Raw, true, boot, kFirmware},
        {PartCode::Slb2, PartType::Raw, false, boot, kFirmware},
        {PartCode::Os0, PartType::Fat16, true, os0, kFirmware},
        {PartCode::Os0, PartType::Fat16, false, os0, kFirmware},
        {PartCode::Vs0, PartType::Fat16, false, partition_sectors(pup, "vs0", 256 * kMiB), kFirmware},
        {PartCode::Vd0, PartType::Fat16, false, 32 * kMiB, kData},
        {PartCode::Tm0, PartType::Fat16, false, 32 * kMiB, kData},
        {PartCode::Ur0, PartType::ExFat, false, 1536 * kMiB, kData},
        {PartCode::Ux0, PartType::ExFat, false, 992 * kMiB, kData},
        {PartCode::Ud0, PartType::Fat16, false, 256 * kMiB, kData},
        {PartCode::Sa0, PartType::Fat16, false, partition_sectors(pup, "sa0", 96 * kMiB), kData},
        {PartCode::Pd0, PartType::ExFat, false, partition_sectors(pup, "pd0", 304 * kMiB), kData},
    };
}

// The update's boot partition with both loaders personalised for this console. The updater does
// that to the .enc file where it lies and renames it to .enp, and the update's .enp to .enp_.
Bytes boot_bank(const Bytes& stored, const Console& console, const LoaderKeys& keys, BootBanks banks) {
    Bytes slb2 = stored;
    const Bytes slot8 = derive_slot8(console.slot(0x206), keys);
    for (const char* loader : {"second_loader", "secure_kernel"}) {
        const std::string enc = std::string(loader) + ".enc";
        const std::string enp = std::string(loader) + ".enp";
        const Bytes own = personalise(slb2_read(slb2, enc), slot8);
        slb2_replace(slb2, banks == BootBanks::Updater ? enc : enp, own);
        if (banks == BootBanks::Updater) {
            slb2_rename(slb2, enp, enp + "_");
            slb2_rename(slb2, enc, enp);
        }
    }
    return slb2;
}

std::string describe(const Partition& p) {
    return std::format("  {:9} {} sector 0x{:08X}, {} sectors ({:.1f} MiB)", part_name(p.code),
                       p.active ? "active  " : "        ", p.offset, p.size, p.size / 2048.0);
}

}  // namespace

void add_system_data(PupImages& pup, PupImages data) {
    bool any = false;
    // The partition, and its package's type.
    for (const auto& [name, type] : {std::pair{"sa0", 0x17u}, std::pair{"pd0", 0x18u}}) {
        const Bytes* image = image_of(data, name);
        if (!image)
            continue;
        any = true;
        pup.images[name] = std::move(data.images[name]);
        if (const auto it = data.package_versions.find(type); it != data.package_versions.end())
            pup.package_versions[type] = it->second;
    }
    if (!any)
        throw FormatError("the system data has neither sa0 nor pd0");
}

std::uint32_t required_sectors(const PupImages& pup) {
    const std::uint64_t sectors = layout_sectors(layout_requests(pup));
    if (sectors > 0xFFFFFFFFull)
        throw FormatError("the firmware's partitions do not fit a 32-bit sector count");
    return static_cast<std::uint32_t>(sectors);
}

void adopt_firmware(Console& console, const PupImages& pup, const SmiKeys& keys, const ConsoleSeeds& seeds,
                    const LoaderKeys& loader) {
    console.set_installed_version(pup.version, keys);
    std::map<std::uint32_t, std::uint32_t> versions = pup.package_versions;
    // The kit's board if the update has it, else the first handhelds'. A PS TV takes its own alone.
    const std::vector<std::uint32_t> boards =
        console.television() ? std::vector{kTelevisionSysconBoard} : std::vector{kSysconBoard, kRetailSysconBoard};
    bool have_syscon = false;
    for (const std::uint32_t board : boards) {
        for (const Bytes& package : pup.syscon_updates) {
            if (const SysconUpdateHeader header = syscon_update_header(package);
                !have_syscon && header.hardware_info == board) {
                console.syscon_update() = package;
                versions[kSysconPackage] = header.version;
                have_syscon = true;
            }
        }
    }
    if (const auto it = pup.motion_updates.find(kMotionBoardType); it != pup.motion_updates.end()) {
        give_motion_chip(console, it->second);
        versions[kMotionPackage] = parse_motion_program(it->second).version;
    }
    if (pup.cp_version)
        console.cp_firmware() = versions[kCpPackage] = pup.cp_version;
    Bytes digest;
    if (const Bytes* stored = image_of(pup, "boot_slb2"))
        digest = sha256(slb2_contents(boot_bank(*stored, console, loader, BootBanks::Updater)));
    seal_console_data(console, seeds, pup.version, versions, digest);
}

void give_motion_chip(Console& console, ByteSpan package) {
    Bytes flash = motion_flash_image(parse_motion_program(package), kMotionBoardType, console.motion_flash());
    const SensorScale scale;
    const Bytes blocks[] = {neutral_inertial_block(scale, kMotionBoardType), neutral_compass_block(scale)};
    // Block 0 was made with the accelerometer in whole counts at first: such a one is made anew.
    SensorScale whole = scale;
    whole.accel_zero /= 16;
    whole.accel_per_g /= 16;
    const Bytes former = neutral_inertial_block(whole, kMotionBoardType);
    if (const auto at = flash.begin() + kMotionBlockAt[0]; std::equal(former.begin(), former.end(), at))
        std::ranges::copy(blocks[0], at);
    for (std::size_t n = 0; n < std::size(blocks); n++) {
        const auto at = flash.begin() + kMotionBlockAt[n];
        if (std::all_of(at, at + 0x400, [](std::uint8_t b) { return b == 0xFF; }))  // its page is erased
            std::ranges::copy(blocks[n], at);
    }
    console.motion_flash() = std::move(flash);
}

ConsoleSeeds console_seeds_for(const PupImages& pup, const Console& console, const LoaderKeys& keys) {
    return console_seeds_for(pup, console, keys, known_second_loaders());
}

ConsoleSeeds console_seeds_for(const PupImages& pup, const Console& console, const LoaderKeys& keys,
                               const std::vector<KnownImage>& table) {
    const Bytes* slb2 = image_of(pup, "boot_slb2");
    if (!slb2)
        throw FormatError("the update has no boot partition (boot_slb2), so there is nothing to boot from");
    const Bytes enp = personalise(slb2_read(*slb2, "second_loader.enc"), derive_slot8(console.slot(0x206), keys));
    return console_seeds_from(load_loader(enp, console.slot(0x206), keys).body, table);
}

InstallResult install_console_image(Console& console, const std::filesystem::path& console_dir, const PupImages& pup,
                                    const LoaderKeys& keys, const SmiKeys& smi, const std::filesystem::path& image) {
    const ConsoleSeeds seeds = console_seeds_for(pup, console, keys);  // refuses an unknown loader build here
    adopt_firmware(console, pup, smi, seeds, keys);
    return install_image(pup, console, keys, image, [&] { console.save_state(console_dir); });
}

InstallResult write_firmware(const PupImages& pup, const Console& console, const LoaderKeys& keys, BlockDevice& dev,
                             BootBanks banks) {
    const Bytes* stored = image_of(pup, "boot_slb2");
    if (!stored)
        throw FormatError("the update has no boot partition (boot_slb2), so there is nothing to boot from");
    InstallResult result;

    const Bytes slb2 = boot_bank(*stored, console, keys, banks);
    result.log.emplace_back("personalised second_loader.enp and secure_kernel.enp");

    if (dev.sector_count() > 0xFFFFFFFFull)
        throw FormatError("the device is too large for a master block");
    MasterBlock mb;
    try {
        mb = make_layout(layout_requests(pup), static_cast<std::uint32_t>(dev.sector_count()));
    } catch (const std::invalid_argument& e) {
        throw FormatError(std::string("the device is too small for this firmware: ") + e.what());
    }
    const Partition boot_active = *mb.find(PartCode::Slb2, true);
    const Partition boot_other = *mb.find(PartCode::Slb2, false);
    const Partition os_active = *mb.find(PartCode::Os0, true);

    Slb2Entry loader{};
    for (const Slb2Entry& entry : parse_slb2(slb2)) {
        if (entry.name == "second_loader.enp")
            loader = entry;
    }
    const std::uint32_t loader_sectors = sectors_for(loader.size);
    if (loader_sectors == 0 || loader_sectors > kMaxLoaderSectors) {
        throw FormatError("second_loader.enp is " + std::to_string(loader.size) +
                          " bytes; the first loader reads at most " + std::to_string(kMaxLoaderSectors) + " sectors");
    }
    mb.loader_start = boot_active.offset + static_cast<std::uint32_t>(loader.offset / kSectorSize);
    mb.loader_count = loader_sectors;
    mb.current_bl_lba = boot_active.offset;
    mb.bank0_lba = boot_active.offset;
    mb.bank1_lba = boot_other.offset;
    if (banks == BootBanks::Former)
        std::swap(mb.bank0_lba, mb.bank1_lba);
    mb.current_os_lba = os_active.offset;

    // Everything is checked by now; the master block goes on last, so storage that was
    // only partly written is not mistaken for a complete installation.
    Bytes digests;
    const auto put = [&](std::uint32_t sector, ByteSpan data) {
        dev.write_bytes(sector, data);
        const Bytes digest = sha256(data);
        std::uint8_t where[4];
        for (int i = 0; i < 4; i++)
            where[i] = static_cast<std::uint8_t>(sector >> (8 * i));
        digests.insert(digests.end(), where, where + 4);
        digests.insert(digests.end(), digest.begin(), digest.end());
    };
    put(mb.find(PartCode::IdStorage, false)->offset, console.idstorage().bytes());
    put(boot_active.offset, slb2);
    put(boot_other.offset, slb2);
    const struct {
        const char* name;
        PartCode code;
    } system[] = {{"os0", PartCode::Os0}, {"vs0", PartCode::Vs0}, {"sa0", PartCode::Sa0}, {"pd0", PartCode::Pd0}};
    for (const auto& part : system) {
        const Bytes* image = image_of(pup, part.name);
        if (!image) {
            if (part.code != PartCode::Pd0 && part.code != PartCode::Sa0)
                result.log.push_back(std::string(part.name) + ": not in this update, left blank");
            continue;
        }
        for (const Partition& p : mb.partitions) {
            if (p.code == part.code)
                put(p.offset, *image);
        }
    }
    // The partitions no package fills are formatted where the console is made.
    const auto format = [&](PartCode code) {
        const Partition& p = *mb.find(code, false);
        const std::uint32_t serial = 0x56454D00u | static_cast<std::uint32_t>(code);
        (p.type == PartType::ExFat ? format_exfat : format_fat16)(dev, p.offset, p.size, serial);
        result.log.push_back(std::string(part_name(code)) + ": formatted, empty");
    };
    for (const PartCode code : {PartCode::Vd0, PartCode::Tm0, PartCode::Ur0, PartCode::Ux0, PartCode::Ud0})
        format(code);
    if (!image_of(pup, "sa0"))
        format(PartCode::Sa0);  // an update for shop consoles has no fonts: see add_system_data
    if (!image_of(pup, "pd0"))
        format(PartCode::Pd0);
    put(0, mb.serialise());
    result.content_digest = sha256(digests);
    result.log.emplace_back("partitions:");
    for (const Partition& p : mb.partitions)
        result.log.push_back(describe(p));
    result.layout = mb;
    return result;
}

std::vector<std::string> apply_vs0_patches(const PupImages& pup, BlockDevice& dev) {
    if (pup.vs0_tars.empty() && pup.vs0_lists.empty())
        return {};
    // Everything is read before anything is written.
    std::map<std::string, ByteSpan> contents;
    for (const Bytes& tar : pup.vs0_tars) {
        for (const TarEntry& e : read_tar(tar)) {
            if (!e.directory)
                contents.emplace(e.path, e.data);
        }
    }
    std::vector<Vs0List> lists;
    for (const Bytes& text : pup.vs0_lists) {
        lists.push_back(read_vs0_list(text));
        for (const Vs0Entry& e : lists.back().entries) {
            if (!e.directory && !contents.contains(e.path))
                throw FormatError("the update lists " + e.path + " for vs0, but no archive has it");
        }
    }
    if (lists.empty())
        throw FormatError("the update has archives for vs0, but no list of what goes where");

    const MasterBlock mb = MasterBlock::parse(dev.read_bytes(0, kSectorSize, "the master block"));
    std::vector<std::string> log;
    for (const Partition& p : mb.partitions) {
        if (p.code != PartCode::Vs0)
            continue;
        Fat16Volume volume(dev, p.offset, p.size);
        volume.make_directory("SceIoTrash", 0750, lists.front().when);  // the firmware's, as it mounts vs0 to write to
        std::size_t files = 0;
        for (const Vs0List& list : lists) {
            for (const Vs0Entry& e : list.entries) {
                if (e.directory) {
                    volume.make_directory(e.path, e.mode, list.when);
                } else {
                    volume.write_file(e.path, contents.at(e.path), e.mode, list.when);
                    files++;
                }
            }
        }
        log.push_back("vs0: " + std::to_string(files) + " files added from the update's archives");
    }
    if (log.empty())
        throw FormatError("this storage has no vs0 partition");
    return log;
}

InstallResult install_image(const PupImages& pup, const Console& console, const LoaderKeys& keys,
                            const std::filesystem::path& path, const std::function<void()>& before_commit) {
    std::filesystem::path temporary = path;
    temporary += ".tmp";
    std::error_code ec;
    InstallResult result;
    try {
        {
            auto dev = FileBlockDevice::create(temporary, required_sectors(pup));
            result = write_firmware(pup, console, keys, *dev);
            for (const std::string& line : apply_vs0_patches(pup, *dev))
                result.log.push_back(line);
        }
        before_commit();
    } catch (...) {
        std::filesystem::remove(temporary, ec);
        throw;
    }
    std::filesystem::rename(temporary, path, ec);
    if (ec) {
        std::filesystem::remove(temporary, ec);
        throw std::runtime_error("cannot put the finished image at " + path.string());
    }
    return result;
}

Bytes base_fingerprint(const InstallResult& installed, const Console& console) {
    Bytes data = installed.content_digest;
    const Bytes id = console.fingerprint();
    data.insert(data.end(), id.begin(), id.end());
    return sha256(data);
}

std::shared_ptr<BlockDevice> open_overlay(const PupImages& pup, const Console& console, const LoaderKeys& keys,
                                          const std::filesystem::path& file) {
    if (console.installed_version() != pup.version)
        throw std::runtime_error("this console does not have that firmware installed; run vitaemu-fw install first");
    std::error_code ec;
    if (!std::filesystem::exists(file, ec))
        throw std::runtime_error("no overlay file " + file.string() + "; vitaemu-fw install with --overlay creates it");
    const Bytes mark = OverlayBlockDevice::fingerprint_of(file);
    for (const BootBanks banks : {BootBanks::Updater, BootBanks::Former}) {
        auto base = std::make_shared<MemoryBlockDevice>(required_sectors(pup));
        const Bytes ours = base_fingerprint(write_firmware(pup, console, keys, *base, banks), console);
        if (ours == mark || banks == BootBanks::Former)
            return std::make_shared<OverlayBlockDevice>(base, file, ours);
    }
    throw std::logic_error("no layout was tried");
}

LoadedLoader run_stage0(BlockDevice& dev, const Console& console, const LoaderKeys& keys, LoaderName which) {
    const MasterBlock mb = MasterBlock::parse(dev.read_bytes(0, kSectorSize, "the master block"));
    if (mb.size > dev.sector_count()) {
        throw FormatError("image ends before the end of the device its master block describes (" +
                          std::to_string(dev.sector_count()) + " of " + std::to_string(mb.size) + " sectors)");
    }
    Bytes image;
    if (which == LoaderName::SecondLoader) {
        if (mb.loader_count == 0 || mb.loader_count > kMaxLoaderSectors) {
            throw FormatError("the master block gives the loader " + std::to_string(mb.loader_count) +
                              " sectors; the first loader accepts 1 to " + std::to_string(kMaxLoaderSectors));
        }
        image = dev.read_bytes(std::uint64_t{mb.loader_start} * kSectorSize,
                               std::uint64_t{mb.loader_count} * kSectorSize, "the second_loader image");
    } else {
        const Partition* boot = nullptr;
        for (const Partition& p : mb.partitions) {
            if (p.code == PartCode::Slb2 && p.offset == mb.current_bl_lba)
                boot = &p;
        }
        if (!boot)
            throw FormatError("the master block's active boot partition is not in its partition table");
        const Bytes slb2 = dev.read_bytes(std::uint64_t{boot->offset} * kSectorSize,
                                          std::uint64_t{boot->size} * kSectorSize, "the boot partition");
        image = slb2_read(slb2, "secure_kernel.enp");
    }
    return load_loader(image, console.slot(0x206), keys);
}

std::array<std::uint8_t, 32> rmauth_seed_from_emmc(BlockDevice& emmc, const KeyStore& keys) {
    const MasterBlock mb = MasterBlock::parse(emmc.read_bytes(0, kSectorSize, "the master block"));
    for (const Partition& p : mb.partitions) {
        if (p.code == PartCode::Os0 && p.offset != kEnsoSector) {
            Fat16Volume os0(emmc, p.offset, p.size);
            const std::optional<Bytes> self = os0.read_file("sm/rmauth_sm.self");
            if (!self)
                throw std::runtime_error("os0 has no sm/rmauth_sm.self");
            return rmauth_media_seed_from_self(*self, keys);
        }
    }
    throw std::runtime_error("this storage image has no os0 partition");
}

}  // namespace vitaemu
