// Sector-addressed storage: the level below the eMMC device model.
#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <span>

#include "common/bytes.h"

namespace vitaemu {

inline constexpr std::size_t kSectorSize = 512;

// read and write throw std::out_of_range when the range passes the end of the device
// and std::invalid_argument when the buffer is not count * 512 bytes.
class BlockDevice {
public:
    virtual ~BlockDevice() = default;
    virtual std::uint64_t sector_count() const = 0;
    virtual void read(std::uint64_t lba, std::uint32_t count, std::span<std::uint8_t> out) = 0;
    virtual void write(std::uint64_t lba, std::uint32_t count, ByteSpan in) = 0;
    virtual void goes_in() {}  // a card that is put into the console's slot, before the console sees it

    // Any byte range. Throws FormatError("image ends before ...") when it passes the end.
    Bytes read_bytes(std::uint64_t byte_offset, std::uint64_t size, const char* what = "the requested data");
    // Whole sectors from a byte buffer; a short last sector is padded with zeros.
    void write_bytes(std::uint64_t lba, ByteSpan data);

protected:
    void check_range(std::uint64_t lba, std::uint32_t count, std::size_t buffer) const;
};

// Sparse and in memory: sectors never written read as zero.
class MemoryBlockDevice final : public BlockDevice {
public:
    explicit MemoryBlockDevice(std::uint64_t sectors) : sectors_(sectors) {}
    std::uint64_t sector_count() const override { return sectors_; }
    void read(std::uint64_t lba, std::uint32_t count, std::span<std::uint8_t> out) override;
    void write(std::uint64_t lba, std::uint32_t count, ByteSpan in) override;

private:
    std::uint64_t sectors_;
    std::map<std::uint64_t, Bytes> data_;
};

// An image file.
class FileBlockDevice final : public BlockDevice {
public:
    // Throws FormatError when the file's size is not a whole number of sectors.
    static std::unique_ptr<FileBlockDevice> open(const std::filesystem::path& path, bool writable);
    // Creates or replaces the file at its full length without writing the zeros.
    static std::unique_ptr<FileBlockDevice> create(const std::filesystem::path& path, std::uint64_t sectors);
    std::uint64_t sector_count() const override { return sectors_; }
    void read(std::uint64_t lba, std::uint32_t count, std::span<std::uint8_t> out) override;
    void write(std::uint64_t lba, std::uint32_t count, ByteSpan in) override;

private:
    FileBlockDevice() = default;
    std::fstream file_;
    std::filesystem::path path_;
    std::uint64_t sectors_ = 0;
    bool writable_ = false;
    // A reader that goes on where it was, a sector or a few at a time, gets them from here.
    static constexpr std::uint32_t kAhead = 64;
    std::uint64_t next_ = 0, ahead_at_ = 0;  // behind the last read; where ahead_ begins
    Bytes ahead_;
};

// A base that stays as it is: what is written is kept in memory and gone with this.
class ScratchBlockDevice final : public BlockDevice {
public:
    explicit ScratchBlockDevice(std::shared_ptr<BlockDevice> base) : base_(std::move(base)) {}
    std::uint64_t sector_count() const override { return base_->sector_count(); }
    void read(std::uint64_t lba, std::uint32_t count, std::span<std::uint8_t> out) override;
    void write(std::uint64_t lba, std::uint32_t count, ByteSpan in) override;
    std::size_t changed_sectors() const { return changed_.size(); }

private:
    std::shared_ptr<BlockDevice> base_;
    std::map<std::uint64_t, Bytes> changed_;
};

// A read-only base with the changed sectors kept in a file of their own. The file
// records which base it belongs to (a 32-byte fingerprint the caller supplies) and is
// refused over any other.
class OverlayBlockDevice final : public BlockDevice {
public:
    // Opens the overlay file, creating it when missing. Throws FormatError when the file
    // is not an overlay or carries another fingerprint.
    OverlayBlockDevice(std::shared_ptr<BlockDevice> base, const std::filesystem::path& overlay_file,
                       ByteSpan fingerprint);
    // The fingerprint an overlay file carries. Throws FormatError when the file is not one.
    static Bytes fingerprint_of(const std::filesystem::path& overlay_file);
    std::uint64_t sector_count() const override { return base_->sector_count(); }
    void read(std::uint64_t lba, std::uint32_t count, std::span<std::uint8_t> out) override;
    void write(std::uint64_t lba, std::uint32_t count, ByteSpan in) override;
    std::size_t changed_sectors() const { return index_.size(); }

private:
    std::shared_ptr<BlockDevice> base_;
    std::fstream file_;
    std::map<std::uint64_t, std::uint64_t> index_;  // sector -> offset of its data in the file
    std::uint64_t end_ = 0;                         // where the next record goes
};

}  // namespace vitaemu
