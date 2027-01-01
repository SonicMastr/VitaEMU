// A memory card that is a folder of the PC: there is no image. The console's exFAT volume is made up as it is read,
// what is in a file comes out of the PC's file at that moment, and what the console writes goes into the folder.
#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "storage/block_device.h"

namespace vitaemu {

class FolderCard final : public BlockDevice {
public:
    using Say = std::function<void(const std::string&)>;
    // keep: whether what the console writes goes into the folder; if not, it is gone with this. Throws
    // std::runtime_error when the folder cannot be read. watch: does by itself what is below, in a thread of its own.
    FolderCard(const std::filesystem::path& root, bool keep, Say say, bool watch = true);
    ~FolderCard() override;
    FolderCard(const FolderCard&) = delete;
    FolderCard& operator=(const FolderCard&) = delete;
    FolderCard(FolderCard&&) = delete;
    FolderCard& operator=(FolderCard&&) = delete;

    std::uint64_t sector_count() const override { return total_; }
    void read(std::uint64_t lba, std::uint32_t count, std::span<std::uint8_t> out) override;
    void write(std::uint64_t lba, std::uint32_t count, ByteSpan in) override;
    void goes_in() override;

    // Brings the folder up to date with what was written. This happens by itself when the console has not written for
    // a moment. False if the volume is not whole at the moment, or the PC does not take it: then later.
    bool settle();
    // The other way: puts on the volume what the PC has changed in the folder. This happens by itself as well, between
    // two looks of the console at a directory. The firmware (3.65) reads directories again each time it needs them.
    void look_at_folder();

    static constexpr std::uint32_t kVolume = 0x10000;  // the sector at which the volume begins

private:
    using Name = std::u16string;  // from the root on, with / between
    using Sector = std::array<std::uint8_t, kSectorSize>;
    struct HostFile {
        std::filesystem::path path;
        bool complained = false;
        std::filesystem::file_time_type stood;  // when it was last changed, and how long it was, as the volume has it
        std::uint64_t length = 0;
    };
    struct Entry {  // a file or a directory on the volume
        bool directory = false;
        std::uint32_t first = 0;            // cluster, 0 for none
        std::uint64_t size = 0, valid = 0;  // from `valid` on the bytes count as 0
        std::vector<std::uint32_t> clusters;
        std::shared_ptr<HostFile> host;  // of those that the folder has
        std::uint64_t place = 0;         // the byte of the card at which its name begins
        std::uint32_t made = 0;          // when, as the volume says it
        std::uint32_t written = 0;       // last, likewise
        std::uint8_t zone = 0;           // that `written` is in: 0x80 and quarters of an hour from Greenwich
        Bytes before;                    // of what was put there while the card was in: the entry that was at `place`
        // What it was before the PC changed it, as the console may still have it: first cluster and size
        std::vector<std::pair<std::uint32_t, std::uint64_t>> former;
    };
    struct Extent {  // clusters in a row that a file has in a row
        std::uint32_t count = 0;
        std::shared_ptr<HostFile> host;
        std::uint64_t at = 0;
    };
    using Tree = std::map<Name, Entry>;  // a directory is before what is in it
    struct Found;

    void build();
    void leave_out(const std::filesystem::path& path, const std::string& why);
    void scan(const std::filesystem::path& folder, Found& into, std::vector<std::filesystem::path>& above);
    void put_in(Found& one, const Name& prefix);
    void put_directory(const Found& directory);
    static Bytes entries_of(const Found& one);
    std::uint32_t take(std::uint32_t count);

    // What the PC has changed
    void compare(Found& folder, const Name& prefix, const std::vector<std::uint32_t>& clusters, const Tree& now);
    bool add_entries(const std::vector<std::uint32_t>& directory, ByteSpan set, Entry& of);
    void bury(const Name& name, const Entry& there, const Tree& now);
    void forget(const Name& name);
    struct Buried {
        std::uint32_t first = 0, made = 0;
        bool operator==(const Buried&) const = default;
    };
    void put_bytes(std::uint64_t byte, ByteSpan data);
    bool being_written(const Entry& entry) const;
    static void stand(HostFile& host);

    std::uint64_t sector_of(std::uint32_t cluster) const {
        return kVolume + heap_ + std::uint64_t{cluster - 2} * kPerCluster;
    }
    std::optional<std::uint32_t> cluster_at(std::uint64_t lba) const;
    std::pair<const Extent*, std::uint64_t> file_at(std::uint32_t cluster) const;
    void map_out(std::uint32_t first, std::uint32_t count);
    void map_file(const Entry& entry);
    void read_host(HostFile& host, std::uint64_t at, std::span<std::uint8_t> out);
    void look(std::uint64_t lba, std::uint32_t count, std::span<std::uint8_t> out);

    // What the volume says now; throws FormatError when it is not whole.
    Tree volume();
    std::vector<std::uint32_t> chain(std::uint32_t first, std::uint64_t size, bool in_a_row, bool to_the_end);
    void read_directory(const std::vector<std::uint32_t>& clusters, const Name& prefix, Tree& into, unsigned depth);
    bool ours();
    bool bring_up_to_date();
    void rename(const Name& from, const Name& to);
    std::filesystem::path host_path(const Name& name) const;
    bool fill(const Name& name, const Entry& now,
              std::vector<std::pair<std::filesystem::path, std::filesystem::path>>& replace);
    void forget_written(const Entry& entry);
    void keep_watch();

    static constexpr std::uint32_t kPerCluster = 64;
    static constexpr std::uint32_t kCluster = kPerCluster * kSectorSize;

    std::filesystem::path root_;
    bool keep_;
    Say say_;
    std::uint64_t total_ = 0;
    std::uint32_t fat_ = 0, heap_ = 0, clusters_ = 0, top_ = 0;  // top_: the root's first cluster
    Bytes boot_;

    std::mutex mutex_;
    std::unordered_map<std::uint64_t, Sector> sectors_;  // the made-up ones and those that were written
    std::map<std::uint32_t, Extent> extents_;            // by their first cluster
    Tree known_;                                         // what the folder has

    bool building_ = false, foreign_ = false;
    std::unordered_set<std::uint32_t> dirty_;   // clusters written since the folder was up to date
    std::uint32_t next_ = 0, reserve_end_ = 0;  // clusters for what the PC adds; the console counts them as in use
    bool full_ = false;                         // and has been told so
    std::map<Name, Buried> buried_;             // what the PC has deleted
    std::uint64_t turn_ = 0;                    // goes on with each change of known_
    std::set<Name> gone_;                       // missing on the volume the last time already
    std::string complaint_;
    unsigned not_whole_ = 0;  // so many times in a row
    std::set<std::filesystem::path> left_out_;
    using Clock = std::chrono::steady_clock;
    bool written_ = false, again_ = false, stop_ = false;
    Clock::time_point last_write_, first_write_, last_look_;  // the last: at what is no file's content
    std::condition_variable wake_;
    std::thread watch_;
};

}  // namespace vitaemu
