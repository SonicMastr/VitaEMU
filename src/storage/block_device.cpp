#include "storage/block_device.h"

#include <algorithm>
#include <array>
#include <cstring>
#ifdef _MSC_VER
#include <share.h>
#endif

#ifdef _WIN32
#include <windows.h>

#include <winioctl.h>
#endif

namespace vitaemu {

namespace {

// Opens a file that is there to read and write. Only one program may write to it: two consoles
// over the same storage would spoil it. Others can still read.
void open_to_write(std::fstream& file, const std::filesystem::path& path) {
    constexpr std::ios::openmode kMode = std::ios::binary | std::ios::in | std::ios::out;
#ifdef _MSC_VER
    file.open(path.c_str(), kMode, _SH_DENYWR);
#else
    file.open(path, kMode);
#endif
    if (!file)
        throw std::runtime_error("cannot open " + path.string() + " to write; does another program use it?");
}

constexpr std::string_view kOverlayMagic = "VEMUOVL1";
constexpr std::uint64_t kOverlayHeader = 8 + 32;
constexpr std::uint64_t kOverlayRecord = 8 + kSectorSize;

// Lets the file system leave unwritten parts of a large image unallocated.
void mark_sparse(const std::filesystem::path& path) {
#ifdef _WIN32
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return;
    DWORD returned = 0;
    DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr);
    CloseHandle(h);
#else
    (void)path;
#endif
}

}  // namespace

void BlockDevice::check_range(std::uint64_t lba, std::uint32_t count, std::size_t buffer) const {
    if (lba > sector_count() || count > sector_count() - lba) {
        throw std::out_of_range("sectors " + std::to_string(lba) + " to " + std::to_string(lba + count) +
                                " are outside a device of " + std::to_string(sector_count()) + " sectors");
    }
    if (buffer != static_cast<std::size_t>(count) * kSectorSize)
        throw std::invalid_argument("sector buffer has the wrong size");
}

Bytes BlockDevice::read_bytes(std::uint64_t byte_offset, std::uint64_t size, const char* what) {
    const std::uint64_t total = sector_count() * kSectorSize;
    if (byte_offset > total || size > total - byte_offset) {
        throw FormatError(std::string("image ends before ") + what + " (" + std::to_string(size) + " bytes at offset " +
                          std::to_string(byte_offset) + " of a " + std::to_string(total) + "-byte image)");
    }
    if (size == 0)
        return {};
    const std::uint64_t first = byte_offset / kSectorSize;
    const std::uint64_t last = (byte_offset + size - 1) / kSectorSize;
    Bytes sectors(static_cast<std::size_t>((last - first + 1) * kSectorSize));
    // In pieces, so one call never needs a 32-bit count above its range.
    const std::uint64_t step = 1u << 16;
    for (std::uint64_t done = 0; done < last - first + 1; done += step) {
        const std::uint32_t n = static_cast<std::uint32_t>(std::min(step, last - first + 1 - done));
        read(first + done, n,
             std::span(sectors).subspan(static_cast<std::size_t>(done * kSectorSize), n * kSectorSize));
    }
    const auto skip = static_cast<std::size_t>(byte_offset % kSectorSize);
    const auto from = sectors.begin() + static_cast<std::ptrdiff_t>(skip);
    return {from, from + static_cast<std::ptrdiff_t>(size)};
}

void BlockDevice::write_bytes(std::uint64_t lba, ByteSpan data) {
    const std::uint64_t step = 1u << 16;
    std::uint64_t sector = 0;
    while (sector * kSectorSize < data.size()) {
        const auto at = static_cast<std::size_t>(sector * kSectorSize);
        const std::size_t left = data.size() - at;
        const std::uint32_t n =
            static_cast<std::uint32_t>(std::min<std::uint64_t>(step, (left + kSectorSize - 1) / kSectorSize));
        if (left >= static_cast<std::size_t>(n) * kSectorSize) {
            write(lba + sector, n, data.subspan(at, static_cast<std::size_t>(n) * kSectorSize));
        } else {
            Bytes padded(static_cast<std::size_t>(n) * kSectorSize, 0);
            std::memcpy(padded.data(), data.data() + at, left);
            write(lba + sector, n, padded);
        }
        sector += n;
    }
}

// ---------------------------------------------------------------- memory

void MemoryBlockDevice::read(std::uint64_t lba, std::uint32_t count, std::span<std::uint8_t> out) {
    check_range(lba, count, out.size());
    for (std::uint32_t i = 0; i < count; i++) {
        const auto sector = out.subspan(i * kSectorSize, kSectorSize);
        if (const auto it = data_.find(lba + i); it != data_.end()) {
            std::ranges::copy(it->second, sector.begin());
        } else {
            std::ranges::fill(sector, std::uint8_t{0});
        }
    }
}

void MemoryBlockDevice::write(std::uint64_t lba, std::uint32_t count, ByteSpan in) {
    check_range(lba, count, in.size());
    for (std::uint32_t i = 0; i < count; i++) {
        const ByteSpan sector = in.subspan(i * kSectorSize, kSectorSize);
        const bool zero = std::ranges::all_of(sector, [](std::uint8_t b) { return b == 0; });
        if (zero) {
            data_.erase(lba + i);
        } else {
            data_[lba + i].assign(sector.begin(), sector.end());
        }
    }
}

// ---------------------------------------------------------------- file

std::unique_ptr<FileBlockDevice> FileBlockDevice::open(const std::filesystem::path& path, bool writable) {
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec)
        throw std::runtime_error("cannot open image " + path.string());
    if (size % kSectorSize != 0) {
        throw FormatError("image " + path.string() + " is " + std::to_string(size) +
                          " bytes, which is not a whole number of 512-byte sectors");
    }
    std::unique_ptr<FileBlockDevice> dev(new FileBlockDevice);
    if (writable) {
        open_to_write(dev->file_, path);
    } else {
        dev->file_.open(path, std::ios::binary | std::ios::in);
    }
    if (!dev->file_)
        throw std::runtime_error("cannot open image " + path.string());
    dev->path_ = path;
    dev->sectors_ = size / kSectorSize;
    dev->writable_ = writable;
    return dev;
}

std::unique_ptr<FileBlockDevice> FileBlockDevice::create(const std::filesystem::path& path, std::uint64_t sectors) {
    {
        std::ofstream make(path, std::ios::binary | std::ios::trunc);
        if (!make)
            throw std::runtime_error("cannot create image " + path.string());
    }
    mark_sparse(path);
    std::error_code ec;
    std::filesystem::resize_file(path, sectors * kSectorSize, ec);
    if (ec)
        throw std::runtime_error("cannot size image " + path.string() + " to " + std::to_string(sectors) + " sectors");
    return open(path, true);
}

void FileBlockDevice::read(std::uint64_t lba, std::uint32_t count, std::span<std::uint8_t> out) {
    check_range(lba, count, out.size());
    const auto load = [&](std::span<std::uint8_t> to) {
        file_.clear();
        file_.seekg(static_cast<std::streamoff>(lba * kSectorSize));
        file_.read(reinterpret_cast<char*>(to.data()), static_cast<std::streamsize>(to.size()));
        if (!file_)
            throw std::runtime_error("read failed on image " + path_.string());
    };
    const bool goes_on = lba == next_;
    next_ = lba + count;
    if (!goes_on)
        ahead_.clear();
    if (lba < ahead_at_ || lba + count > ahead_at_ + ahead_.size() / kSectorSize) {
        if (!goes_on || count >= kAhead) {
            load(out);
            return;
        }
        ahead_.resize(static_cast<std::size_t>(std::min<std::uint64_t>(kAhead, sectors_ - lba) * kSectorSize));
        ahead_at_ = lba;
        try {
            load(ahead_);
        } catch (...) {
            ahead_.clear();
            throw;
        }
    }
    std::copy_n(ahead_.begin() + static_cast<std::ptrdiff_t>((lba - ahead_at_) * kSectorSize), out.size(), out.begin());
}

void FileBlockDevice::write(std::uint64_t lba, std::uint32_t count, ByteSpan in) {
    check_range(lba, count, in.size());
    if (!writable_)
        throw std::runtime_error("image " + path_.string() + " is open read-only");
    ahead_.clear();
    file_.clear();
    file_.seekp(static_cast<std::streamoff>(lba * kSectorSize));
    file_.write(reinterpret_cast<const char*>(in.data()), static_cast<std::streamsize>(in.size()));
    file_.flush();
    if (!file_)
        throw std::runtime_error("write failed on image " + path_.string());
}

// ---------------------------------------------------------------- overlay

void ScratchBlockDevice::read(std::uint64_t lba, std::uint32_t count, std::span<std::uint8_t> out) {
    base_->read(lba, count, out);
    for (auto it = changed_.lower_bound(lba); it != changed_.end() && it->first < lba + count; ++it) {
        std::copy(it->second.begin(), it->second.end(),
                  out.begin() + static_cast<std::ptrdiff_t>((it->first - lba) * kSectorSize));
    }
}

void ScratchBlockDevice::write(std::uint64_t lba, std::uint32_t count, ByteSpan in) {
    check_range(lba, count, in.size());
    for (std::uint32_t i = 0; i < count; i++) {
        const ByteSpan sector = in.subspan(i * kSectorSize, kSectorSize);
        changed_[lba + i].assign(sector.begin(), sector.end());
    }
}

Bytes OverlayBlockDevice::fingerprint_of(const std::filesystem::path& overlay_file) {
    std::ifstream file(overlay_file, std::ios::binary);
    std::array<char, kOverlayHeader> header{};
    if (!file.read(header.data(), header.size()) ||
        !std::string_view(header.data(), header.size()).starts_with(kOverlayMagic))
        throw FormatError(overlay_file.string() + " is not a VitaEMU overlay file");
    return {header.begin() + kOverlayMagic.size(), header.end()};
}

OverlayBlockDevice::OverlayBlockDevice(std::shared_ptr<BlockDevice> base, const std::filesystem::path& overlay_file,
                                       ByteSpan fingerprint)
    : base_(std::move(base)) {
    if (fingerprint.size() != 32)
        throw std::invalid_argument("overlay fingerprint must be 32 bytes");
    std::error_code ec;
    const bool exists = std::filesystem::exists(overlay_file, ec) && std::filesystem::file_size(overlay_file, ec) > 0;
    if (!exists) {
        std::ofstream make(overlay_file, std::ios::binary | std::ios::trunc);
        make << kOverlayMagic;
        make.write(reinterpret_cast<const char*>(fingerprint.data()), 32);
        if (!make)
            throw std::runtime_error("cannot create overlay " + overlay_file.string());
    }
    open_to_write(file_, overlay_file);
    const std::uint64_t size = std::filesystem::file_size(overlay_file);
    std::array<char, kOverlayHeader> header{};
    const std::string_view shown(header.data(), header.size());
    if (!file_.read(header.data(), header.size()) || !shown.starts_with(kOverlayMagic))
        throw FormatError(overlay_file.string() + " is not a VitaEMU overlay file");
    if (shown.substr(kOverlayMagic.size()) != text_in(fingerprint)) {
        throw FormatError("overlay " + overlay_file.string() +
                          " was made for a different firmware or console; run install again to start a new one");
    }
    // A record cut short by a crash is dropped: the next write goes over it.
    const std::uint64_t records = (size - kOverlayHeader) / kOverlayRecord;
    for (std::uint64_t i = 0; i < records; i++) {
        const std::uint64_t at = kOverlayHeader + i * kOverlayRecord;
        std::uint8_t lba_bytes[8];
        file_.seekg(static_cast<std::streamoff>(at));
        file_.read(reinterpret_cast<char*>(lba_bytes), 8);
        if (!file_)
            throw std::runtime_error("read failed on overlay " + overlay_file.string());
        std::uint64_t lba = 0;
        for (int b = 7; b >= 0; b--)
            lba = (lba << 8) | lba_bytes[b];
        if (lba >= base_->sector_count())
            throw FormatError("overlay " + overlay_file.string() + " names a sector outside the device");
        index_[lba] = at + 8;  // a later record for the same sector wins
    }
    end_ = kOverlayHeader + records * kOverlayRecord;
}

void OverlayBlockDevice::read(std::uint64_t lba, std::uint32_t count, std::span<std::uint8_t> out) {
    check_range(lba, count, out.size());
    base_->read(lba, count, out);
    for (auto it = index_.lower_bound(lba); it != index_.end() && it->first < lba + count; ++it) {
        file_.clear();
        file_.seekg(static_cast<std::streamoff>(it->second));
        file_.read(reinterpret_cast<char*>(out.data() + (it->first - lba) * kSectorSize), kSectorSize);
        if (!file_)
            throw std::runtime_error("read failed on the overlay file");
    }
}

void OverlayBlockDevice::write(std::uint64_t lba, std::uint32_t count, ByteSpan in) {
    check_range(lba, count, in.size());
    for (std::uint32_t i = 0; i < count; i++) {
        const std::uint64_t sector = lba + i;
        const auto known = index_.find(sector);
        file_.clear();
        if (known != index_.end()) {
            file_.seekp(static_cast<std::streamoff>(known->second));  // rewrite in place
        } else {
            std::uint8_t lba_bytes[8];
            for (int b = 0; b < 8; b++)
                lba_bytes[b] = static_cast<std::uint8_t>(sector >> (8 * b));
            file_.seekp(static_cast<std::streamoff>(end_));
            file_.write(reinterpret_cast<const char*>(lba_bytes), 8);
            index_[sector] = end_ + 8;
            end_ += kOverlayRecord;
        }
        file_.write(reinterpret_cast<const char*>(in.data() + i * kSectorSize), kSectorSize);
    }
    file_.flush();
    if (!file_)
        throw std::runtime_error("write failed on the overlay file");
}

}  // namespace vitaemu
