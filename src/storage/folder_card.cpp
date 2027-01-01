#include "storage/folder_card.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <fstream>
#include <ranges>
#include <span>
#include <string_view>
#include <utility>

#include "common/file_time.h"
#include "storage/exfat_volume.h"
#include "storage/volume_format.h"

namespace vitaemu {

namespace fs = std::filesystem;

namespace {

constexpr std::size_t kEntry = 32, kCharacters = 15;  // of a name in one entry
constexpr std::uint8_t kFile = 0x85, kStream = 0xC0, kName = 0xC1;
constexpr std::uint32_t kEnd = 0xFFFFFFFF;
constexpr std::uint16_t kIsDirectory = 0x10, kArchive = 0x20;
constexpr std::uint32_t kSerial = 0x56454D55;
constexpr std::uint32_t kReserve = 1u << 19;  // 16 GB
constexpr std::size_t kSpare = 256 * kEntry;  // of a directory, for what the PC adds
constexpr std::string_view kUnfinished = ".vitaemu-part";

std::uint16_t rotate_and_add(std::uint16_t sum, std::uint8_t byte) {
    return static_cast<std::uint16_t>(std::rotr(sum, 1) + byte);
}

char16_t upper(char16_t c) {
    return c >= 'a' && c <= 'z' ? static_cast<char16_t>(c - 32) : c;
}  // as the volume's table

bool can_be_a_name(const std::u16string& name) {
    return !name.empty() && name.size() <= 255 && std::ranges::all_of(name, [](char16_t c) {
        return c >= ' ' && std::u16string_view(u"\"*/:<>?\\|").find(c) == std::u16string_view::npos;
    });
}

// What the PC's own programs leave in any folder. It goes with the folder.
constexpr std::array<std::string_view, 3> kLitter{".DS_Store", "desktop.ini", "Thumbs.db"};

// That, what they leave at the top of a volume, and what this was in the middle of
bool not_for_the_console(const std::string& name) {
    return std::ranges::find(kLitter, name) != kLitter.end() || name.starts_with("._") || name == ".Trashes" ||
           name == ".fseventsd" || name.starts_with(".Spotlight-") || name == "$RECYCLE.BIN" ||
           name == "System Volume Information" || name.ends_with(kUnfinished);
}

// Windows takes a path that begins so as it is. In any other it drops a dot or a space at the end of a name, finds
// devices like NUL, and allows 260 characters.
constexpr std::u8string_view kAsItIs = u8"\\\\?\\";

fs::path as_it_is(const fs::path& path) {
#ifdef _WIN32
    const std::u8string whole = fs::canonical(path).u8string();
    if (whole.starts_with(kAsItIs))
        return whole;
    const bool on_another_pc = whole.starts_with(u8"\\\\");
    return std::u8string(kAsItIs) + (on_another_pc ? u8"UNC" + whole.substr(1) : whole);
#else
    return path;
#endif
}

std::string readable(const fs::path& path) {
    const std::u8string text = path.u8string();
    const std::u8string_view shown = std::u8string_view(text).substr(text.starts_with(kAsItIs) ? kAsItIs.size() : 0);
    return {shown.begin(), shown.end()};
}

std::uint32_t volume_time(fs::file_time_type time) {
    namespace chrono = std::chrono;
    const auto at = chrono::floor<chrono::seconds>(system_time(time));
    const auto day = chrono::floor<chrono::days>(at);
    const chrono::year_month_day date(day);
    const chrono::hh_mm_ss clock(at - day);
    const int year = static_cast<int>(date.year());
    if (year < 1980 || year > 2107)
        return exfat_time(1980, 1, 1, 0, 0, 0);
    return exfat_time(static_cast<unsigned>(year), static_cast<unsigned>(date.month()),
                      static_cast<unsigned>(date.day()), static_cast<unsigned>(clock.hours().count()),
                      static_cast<unsigned>(clock.minutes().count()), static_cast<unsigned>(clock.seconds().count()));
}

// The other way round; none for one that is no time
std::optional<fs::file_time_type> host_time(std::uint32_t written, std::uint8_t zone) {
    namespace chrono = std::chrono;
    const chrono::year_month_day date(chrono::year(static_cast<int>(1980 + (written >> 25))),
                                      chrono::month(written >> 21 & 15), chrono::day(written >> 16 & 31));
    const unsigned hour = written >> 11 & 31, minute = written >> 5 & 63, second = (written & 31) * 2;
    if (!date.ok() || hour > 23 || minute > 59 || second > 59)
        return std::nullopt;
    int quarters = zone & 0x80 ? zone & 0x7F : 0;
    if (quarters >= 64)
        quarters -= 128;
    return file_time(chrono::sys_days(date) + chrono::hours(hour) +
                     chrono::minutes(static_cast<int>(minute) - quarters * 15) + chrono::seconds(second));
}

std::uint16_t sum_of(ByteSpan set) {  // of a file's entries, but for the sum itself
    std::uint16_t sum = 0;
    for (std::size_t i = 0; i < set.size(); i++) {
        if (i != 2 && i != 3)
            sum = rotate_and_add(sum, set[i]);
    }
    return sum;
}

std::uint32_t clusters_for(std::uint64_t bytes, std::uint32_t each) {
    return static_cast<std::uint32_t>((bytes + each - 1) / each);
}

}  // namespace

// What is in the folder, before it has a place on the volume
struct FolderCard::Found {
    std::u16string name;
    fs::path path;
    bool directory = false;
    std::uint64_t size = 0;
    std::uint32_t time = 0;
    fs::file_time_type stood;
    std::vector<Found> in;
    std::vector<std::uint32_t> clusters;
    std::size_t entries() const { return 2 + (name.size() + kCharacters - 1) / kCharacters; }
    std::uint64_t bytes() const {  // that it takes
        if (!directory)
            return size;
        std::uint64_t all = 0;
        for (const Found& one : in)
            all += one.entries() * kEntry;
        return all + kSpare;
    }
    std::uint64_t all_clusters() const {
        std::uint64_t all = clusters_for(bytes(), kCluster);
        for (const Found& one : in)
            all += one.all_clusters();
        return all;
    }
};

FolderCard::FolderCard(const fs::path& root, bool keep, Say say, bool watch) : keep_(keep), say_(std::move(say)) {
    if (!fs::is_directory(root))
        throw std::runtime_error(readable(root) + " is not a folder");
    root_ = as_it_is(root);
    const std::scoped_lock lock(mutex_);
    build();
    if (watch)
        watch_ = std::thread([this] { keep_watch(); });
}

FolderCard::~FolderCard() {  // NOLINT(bugprone-exception-escape): only for lack of memory, which may end the program
    if (watch_.joinable()) {
        {
            const std::scoped_lock lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        watch_.join();
    }
    // Twice: what is missing goes only when it was missing the last time too.
    if (!settle() || !settle())
        say_("the last that the console wrote is not in the folder" + (complaint_.empty() ? "" : ": " + complaint_));
}

void FolderCard::goes_in() {
    if (keep_ && (!settle() || !settle())) {
        say_("the folder is not read again: what the console wrote is not in it yet");
        return;
    }
    const std::scoped_lock lock(mutex_);
    build();
}

// The folder as a volume

void FolderCard::leave_out(const fs::path& path, const std::string& why) {
    if (left_out_.insert(path).second)
        say_(readable(path) + " " + why + ": left out");
}

void FolderCard::scan(const fs::path& folder, Found& into, std::vector<fs::path>& above) {
    std::error_code error;
    const fs::path real = fs::canonical(folder, error);
    if (error || std::ranges::find(above, real) != above.end()) {
        leave_out(folder, error ? "cannot be read" : "leads back to a folder that it is in");
        return;
    }
    above.push_back(real);
    std::set<std::u16string> names;
    for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
        const fs::path& path = it->path();
        if (not_for_the_console(readable(path.filename())))
            continue;
        Found one;
        one.path = path;
        std::error_code problem;
        const fs::file_status status = it->status(problem);
        one.directory = fs::is_directory(status);
        std::u16string same;
        try {
            one.name = path.filename().u16string();
            std::ranges::transform(one.name, std::back_inserter(same), upper);
        } catch (const std::exception&) {
            one.name.clear();
        }
        if (problem || (!one.directory && !fs::is_regular_file(status)) || !can_be_a_name(one.name) ||
            !names.insert(same).second) {
            leave_out(path, "has a name or a kind that the console's card cannot have");
            continue;
        }
        const fs::file_time_type time = it->last_write_time(problem);
        one.stood = problem ? fs::file_time_type{} : time;
        one.time = volume_time(problem ? fs::file_time_type::clock::now() : time);
        if (one.directory) {
            scan(path, one, above);
        } else {
            one.size = it->file_size(problem);
            if (problem)
                one.size = 0;
        }
        into.in.push_back(std::move(one));
    }
    if (error)
        throw std::runtime_error(readable(folder) + " cannot be read: " + error.message());
    std::ranges::sort(into.in, {}, &Found::name);
    above.pop_back();
}

void FolderCard::build() {
    Found top;
    top.directory = true;
    top.path = root_;
    std::vector<fs::path> above;
    scan(root_, top, above);

    const std::uint64_t used = top.all_clusters();
    if (!total_) {
        // Room for as much as the PC has, within reason, and a card of a whole number of gigabytes
        constexpr std::uint64_t kGiga = std::uint64_t{1} << 30;
        std::error_code error;
        const fs::space_info space = fs::space(root_, error);
        const std::uint64_t room = std::clamp<std::uint64_t>(error ? 0 : space.available, 2 * kGiga, 64 * kGiga);
        const std::uint64_t bytes = ((used + kReserve) * kCluster + room + kGiga - 1) / kGiga * kGiga;
        if (bytes >= std::uint64_t{2048} * kGiga)
            throw std::runtime_error(readable(root_) + " holds too much for a card");
        total_ = bytes / kSectorSize;
    }

    building_ = true;
    sectors_.clear();
    extents_.clear();
    known_.clear();
    dirty_.clear();
    gone_.clear();
    buried_.clear();
    foreign_ = written_ = again_ = full_ = false;
    turn_++;

    // The first sector says where the parts are, in Sony's way and in the PC's.
    const auto size = static_cast<std::uint32_t>(total_ - kVolume);
    Bytes head(kSectorSize);
    std::ranges::copy(bytes_in("Sony Computer Entertainment Inc."), head.begin());
    wr32(head, 0x20, 3);
    wr32(head, 0x24, static_cast<std::uint32_t>(total_));
    const auto part = [&head](std::size_t at, std::uint32_t first, std::uint32_t sectors, std::uint16_t kind) {
        wr32(head, at, first);
        wr32(head, at + 4, sectors);
        wr16(head, at + 8, kind);
        head[at + 10] = 1;
        wr16(head, at + 11, 0x0FFF);
    };
    part(0x50, 0x8000, 0x8000, 0xDA0D);  // what the console knows the card by
    part(0x61, kVolume, size, 0x0708);
    head[0x1C2] = 7;
    wr32(head, 0x1C6, kVolume);
    wr32(head, 0x1CA, size);
    wr16(head, 0x1FE, 0xAA55);
    write(0, 1, head);

    format_exfat(*this, kVolume, size, kSerial);
    boot_ = Bytes(kSectorSize);
    look(kVolume, 1, boot_);
    fat_ = rd32(boot_, 0x50);
    heap_ = rd32(boot_, 0x58);
    clusters_ = rd32(boot_, 0x5C);
    top_ = rd32(boot_, 0x60);
    if (used + top_ > clusters_)
        throw std::runtime_error(readable(root_) + " has come to hold more than its card: start the console again");

    next_ = top_ + 1;
    reserve_end_ = clusters_ + 2;
    // The root begins where it always does, and goes on after the rest of the beginning.
    top.clusters = {top_};
    for (std::uint32_t n = clusters_for(top.bytes() + 2 * kEntry, kCluster); n > 1; n--)
        top.clusters.push_back(take(1));
    for (Found& one : top.in)
        put_in(one, {});
    put_directory(top);

    // The table of chains. What lies in a row says so in its entries, and needs none; it does no harm.
    Bytes table(kSectorSize * clusters_for(std::uint64_t{next_} * 4, kSectorSize));
    look(kVolume + fat_, static_cast<std::uint32_t>(table.size() / kSectorSize), table);
    const auto chain_up = [&table](const std::vector<std::uint32_t>& clusters) {
        for (std::size_t n = 0; n < clusters.size(); n++)
            wr32(table, std::size_t{clusters[n]} * 4, n + 1 < clusters.size() ? clusters[n + 1] : kEnd);
    };
    chain_up(top.clusters);
    for (const auto& [name, entry] : known_)
        chain_up(entry.clusters);
    write_bytes(kVolume + fat_, table);
    reserve_end_ = std::min(next_ + kReserve, next_ + (clusters_ + 2 - next_) / 2);
    Bytes bitmap(kSectorSize * clusters_for((reserve_end_ - 2 + 7) / 8, kSectorSize));
    for (std::uint32_t c = 0; c < reserve_end_ - 2; c++)
        bitmap[c / 8] |= static_cast<std::uint8_t>(1u << (c % 8));
    write_bytes(sector_of(2), bitmap);
    building_ = false;
}

std::uint32_t FolderCard::take(std::uint32_t count) {
    if (count > reserve_end_ - next_)
        throw std::runtime_error("the card has no more room for what the PC adds: start the console again");
    return std::exchange(next_, next_ + count);
}

void FolderCard::put_in(Found& one, const Name& prefix) {
    Entry entry;
    entry.directory = one.directory;
    const std::uint32_t count = clusters_for(one.bytes(), kCluster);
    entry.first = count ? take(count) : 0;
    for (std::uint32_t n = 0; n < count; n++)
        one.clusters.push_back(entry.first + n);
    entry.size = entry.valid = one.directory ? std::uint64_t{count} * kCluster : one.size;
    entry.clusters = one.clusters;
    entry.host = std::make_shared<HostFile>();
    entry.host->path = one.path;
    entry.host->stood = one.stood;
    entry.host->length = one.size;
    if (!one.directory)
        map_file(entry);
    known_.insert_or_assign(prefix + one.name, std::move(entry));
    for (Found& inside : one.in)
        put_in(inside, prefix + one.name + u'/');
    if (one.directory)
        put_directory(one);
}

Bytes FolderCard::entries_of(const Found& one) {
    Bytes set(one.entries() * kEntry);
    const std::uint64_t size = one.directory ? one.clusters.size() * std::uint64_t{kCluster} : one.size;
    set[0] = kFile;
    set[1] = static_cast<std::uint8_t>(one.entries() - 1);
    wr16(set, 4, one.directory ? kIsDirectory : kArchive);
    for (const std::size_t time : {0x08, 0x0C, 0x10})
        wr32(set, time, one.time);
    for (const std::size_t zone : {0x16, 0x17, 0x18})
        set[zone] = 0x80;  // the times are of Greenwich
    set[kEntry] = kStream;
    set[kEntry + 1] = one.clusters.empty() ? 1 : 3;  // it may have clusters, and they are in a row
    set[kEntry + 3] = static_cast<std::uint8_t>(one.name.size());
    wr64(set, kEntry + 8, size);
    wr32(set, kEntry + 0x14, one.clusters.empty() ? 0 : one.clusters[0]);
    wr64(set, kEntry + 0x18, size);
    std::uint16_t hash = 0;
    for (std::size_t i = 0; i < one.name.size(); i++) {
        const char16_t c = upper(one.name[i]);
        hash = rotate_and_add(rotate_and_add(hash, static_cast<std::uint8_t>(c)), static_cast<std::uint8_t>(c >> 8));
        set[(2 + i / kCharacters) * kEntry] = kName;
        wr16(set, (2 + i / kCharacters) * kEntry + 2 + i % kCharacters * 2, one.name[i]);
    }
    wr16(set, kEntry + 4, hash);
    wr16(set, 2, sum_of(set));
    return set;
}

void FolderCard::put_directory(const Found& directory) {
    Bytes data(directory.clusters.size() * kCluster);
    std::size_t at = 0;
    if (directory.clusters[0] == top_) {  // the root's own first entries stay: the bitmap and the table
        look(sector_of(top_), kPerCluster, std::span(data).first(kCluster));
        at = 2 * kEntry;
    }
    for (const Found& one : directory.in) {
        const Bytes set = entries_of(one);
        std::ranges::copy(set, data.begin() + static_cast<std::ptrdiff_t>(at));
        at += set.size();
    }
    for (std::size_t n = 0; n < directory.clusters.size(); n++)
        write_bytes(sector_of(directory.clusters[n]), ByteSpan(data).subspan(n * kCluster, kCluster));
}

// What the PC has changed since

void FolderCard::stand(HostFile& host) {
    std::error_code error;
    host.stood = fs::last_write_time(host.path, error);
    host.length = error ? 0 : fs::file_size(host.path, error);
}

bool FolderCard::being_written(const Entry& entry) const {
    return !dirty_.empty() &&
           std::ranges::any_of(entry.clusters, [this](std::uint32_t c) { return dirty_.contains(c); });
}

void FolderCard::put_bytes(std::uint64_t byte, ByteSpan data) {
    const std::uint64_t first = byte / kSectorSize;
    Bytes whole((byte + data.size() + kSectorSize - 1) / kSectorSize * kSectorSize - first * kSectorSize);
    look(first, static_cast<std::uint32_t>(whole.size() / kSectorSize), whole);
    std::ranges::copy(data, whole.begin() + static_cast<std::ptrdiff_t>(byte - first * kSectorSize));
    write_bytes(first, whole);
}

// Remembers what was in its place: if that is there again later, the console has written over it without knowing of it,
// and has not deleted it.
bool FolderCard::add_entries(const std::vector<std::uint32_t>& directory, ByteSpan set, Entry& of) {
    Bytes data(directory.size() * kCluster);
    for (std::size_t n = 0; n < directory.size(); n++)
        look(sector_of(directory[n]), kPerCluster, std::span(data).subspan(n * kCluster, kCluster));
    std::size_t end = 0;
    std::size_t run = 0;
    for (; end < data.size() && run < set.size(); end += kEntry)
        run = data[end] & 0x80 ? 0 : run + kEntry;
    if (run < set.size()) {
        if (!std::exchange(full_, true))
            say_("a directory is full: the console finds what else the PC adds to it once it is started again");
        return false;
    }
    const std::size_t at = end - run;
    const auto byte_of = [&](std::size_t n) { return sector_of(directory[n / kCluster]) * kSectorSize + n % kCluster; };
    of.place = byte_of(at);
    of.before.assign(data.begin() + static_cast<std::ptrdiff_t>(at),
                     data.begin() + static_cast<std::ptrdiff_t>(at + kEntry));
    for (std::size_t n = set.size(); n; n -= kEntry)  // the first one last: with it the others count
        put_bytes(byte_of(at + n - kEntry), set.subspan(n - kEntry, kEntry));
    return true;
}

// With all that is in it
void FolderCard::forget(const Name& name) {
    for (auto it = known_.lower_bound(name); it != known_.end() && it->first.starts_with(name);) {
        const bool in_it = it->first.size() == name.size() || it->first[name.size()] == u'/';
        it = in_it ? known_.erase(it) : std::next(it);
    }
}

// The PC has deleted it. Its clusters stay in use until the console is started again.
void FolderCard::bury(const Name& name, const Entry& there, const Tree& now) {
    const std::size_t slash = name.rfind(u'/');
    const std::vector<std::uint32_t> directory =
        slash == Name::npos ? chain(top_, 0, false, true) : now.at(name.substr(0, slash)).clusters;
    const auto in = std::ranges::find(directory, cluster_at(there.place / kSectorSize).value_or(0));
    std::size_t at = static_cast<std::size_t>(in - directory.begin()) * kCluster +
                     (there.place / kSectorSize % kPerCluster) * kSectorSize + there.place % kSectorSize;
    if (in == directory.end())
        return;
    std::size_t left = 1;
    for (std::size_t n = 0; n < left && at < directory.size() * kCluster; n++, at += kEntry) {
        const std::uint64_t byte = sector_of(directory[at / kCluster]) * kSectorSize + at % kCluster;
        Bytes sector(kSectorSize);
        look(byte / kSectorSize, 1, sector);
        const std::uint8_t* const entry = &sector[byte % kSectorSize];
        if (!n)
            left += entry[1];
        put_bytes(byte, Bytes{static_cast<std::uint8_t>(entry[0] & 0x7F)});
    }
    buried_[name] = {there.first, there.made};
    forget(name);
}

void FolderCard::compare(Found& folder, const Name& prefix, const std::vector<std::uint32_t>& clusters,
                         const Tree& now) {
    std::set<Name> has;
    for (Found& one : folder.in) {
        const Name name = prefix + one.name;
        has.insert(name);
        const auto known = known_.find(name);
        const auto there = now.find(name);
        if (known == known_.end()) {
            Name same = name;  // the console has made one meanwhile, or deletes it
            std::ranges::transform(same, same.begin(), upper);
            const bool taken = std::ranges::any_of(
                now, [&same](const auto& it) { return std::ranges::equal(it.first, same, {}, upper); });
            if (taken)
                continue;
            const std::uint32_t before = next_;
            put_in(one, prefix);
            Entry& entry = known_.at(name);
            if (!add_entries(clusters, entries_of(one), entry)) {
                next_ = before;
                forget(name);
                continue;
            }
            buried_.erase(name);
            continue;
        }
        Entry& entry = known->second;
        if (there == now.end() || there->second.directory != entry.directory)
            continue;  // the console is about to change it
        if (entry.directory != one.directory) {
            bury(name, there->second, now);  // the new one the next time
            continue;
        }
        if (entry.directory) {
            compare(one, name + u'/', there->second.clusters, now);
            continue;
        }
        HostFile& host = *entry.host;
        if ((host.stood == one.stood && host.length == one.size) || being_written(entry) ||
            there->second.first != entry.first || there->second.size != entry.size)
            continue;
        for (const std::uint32_t c : entry.clusters) {  // what the console once wrote behind its end
            for (std::uint32_t n = 0; n < kPerCluster; n++)
                sectors_.erase(sector_of(c) + n);
        }
        if (one.size != entry.size) {
            const std::uint32_t count = clusters_for(one.size, kCluster);
            Entry next = entry;
            next.former.emplace_back(entry.first, entry.size);
            next.size = next.valid = one.size;
            next.place = there->second.place;
            const bool stays = count <= entry.clusters.size() && count;
            if (stays) {
                next.clusters.resize(count);
            } else {
                next.first = count ? take(count) : 0;
                next.clusters.clear();
                for (std::uint32_t n = 0; n < count; n++)
                    next.clusters.push_back(next.first + n);
                map_file(next);
            }
            Bytes set(one.entries() * kEntry);
            // Its entries may go on in another cluster of the directory: they are written as they are read.
            one.clusters = next.clusters;
            const Bytes fresh = entries_of(one);
            const auto in = std::ranges::find(clusters, *cluster_at(next.place / kSectorSize));
            if (in == clusters.end())
                continue;
            const std::size_t from = static_cast<std::size_t>(in - clusters.begin()) * kCluster +
                                     (next.place - sector_of(*in) * kSectorSize);
            const auto byte_of = [&](std::size_t n) {
                return sector_of(clusters[n / kCluster]) * kSectorSize + n % kCluster;
            };
            for (std::size_t n = 0; n < set.size(); n += kEntry) {
                Bytes old(kSectorSize);
                const std::uint64_t byte = byte_of(from + n);
                look(byte / kSectorSize, 1, old);
                std::copy_n(old.begin() + static_cast<std::ptrdiff_t>(byte % kSectorSize), kEntry,
                            set.begin() + static_cast<std::ptrdiff_t>(n));
            }
            if (set[0] != kFile || set[1] != fresh[1] || set[kEntry] != kStream)
                continue;
            wr32(set, 0x0C, one.time);
            if (!stays)
                set[kEntry + 1] = fresh[kEntry + 1];
            wr64(set, kEntry + 8, one.size);
            wr32(set, kEntry + 0x14, next.first);
            wr64(set, kEntry + 0x18, one.size);
            wr16(set, 2, sum_of(set));
            for (std::size_t n = 0; n < set.size(); n += kEntry)
                put_bytes(byte_of(from + n), ByteSpan(set).subspan(n, kEntry));
            entry = std::move(next);
        }
        host.stood = one.stood;
        host.length = one.size;
    }
    std::vector<Name> lost;
    for (auto it = known_.lower_bound(prefix); it != known_.end() && it->first.starts_with(prefix); ++it) {
        if (it->first.find(u'/', prefix.size()) == Name::npos && !has.contains(it->first))
            lost.push_back(it->first);
    }
    for (const Name& name : lost) {
        const auto there = now.find(name);
        if (there != now.end() && there->second.first == known_.at(name).first && !being_written(there->second))
            bury(name, there->second, now);
    }
}

void FolderCard::look_at_folder() {
    std::uint64_t turn = 0;
    {
        const std::scoped_lock lock(mutex_);
        turn = turn_;
    }
    Found top;
    top.directory = true;
    std::vector<fs::path> above;
    scan(root_, top, above);

    const std::scoped_lock lock(mutex_);
    if (turn != turn_ || foreign_ || (keep_ && (written_ || again_)))
        return;  // the folder was brought up to date meanwhile, or is about to be
    Tree now;
    try {
        now = volume();
    } catch (const FormatError&) {
        return;
    }
    building_ = true;
    try {
        for (auto it = buried_.begin(); it != buried_.end();) {
            const auto there = now.find(it->first);
            const Name name = it->first;
            const bool back = there != now.end() && Buried{there->second.first, there->second.made} == it->second;
            ++it;
            if (back && !being_written(there->second))
                bury(name, there->second, now);
        }
        compare(top, {}, chain(top_, 0, false, true), now);
    } catch (const std::exception& e) {
        building_ = false;
        if (complaint_ != e.what())
            say_(complaint_ = e.what());
        return;
    }
    building_ = false;
}

// Where the bytes are

std::optional<std::uint32_t> FolderCard::cluster_at(std::uint64_t lba) const {
    if (lba < kVolume + heap_)
        return std::nullopt;
    const std::uint64_t n = (lba - kVolume - heap_) / kPerCluster;
    return n < clusters_ ? std::optional(static_cast<std::uint32_t>(n) + 2) : std::nullopt;
}

std::pair<const FolderCard::Extent*, std::uint64_t> FolderCard::file_at(std::uint32_t cluster) const {
    auto it = extents_.upper_bound(cluster);
    if (it == extents_.begin())
        return {};
    --it;
    const std::uint32_t in = cluster - it->first;
    if (in >= it->second.count)
        return {};
    return {&it->second, it->second.at + std::uint64_t{in} * kCluster};
}

void FolderCard::map_out(std::uint32_t first, std::uint32_t count) {
    auto it = extents_.upper_bound(first);
    if (it != extents_.begin())
        --it;
    while (it != extents_.end() && it->first < first + count) {
        const std::uint32_t begin = it->first;
        const Extent was = it->second;
        if (begin + was.count <= first) {
            ++it;
            continue;
        }
        it = extents_.erase(it);
        if (begin < first)
            extents_[begin] = {first - begin, was.host, was.at};
        if (begin + was.count > first + count) {
            const std::uint32_t cut = first + count - begin;
            it = extents_
                     .emplace(first + count, Extent{was.count - cut, was.host, was.at + std::uint64_t{cut} * kCluster})
                     .first;
        }
    }
}

void FolderCard::map_file(const Entry& entry) {
    for (std::size_t n = 0; n < entry.clusters.size();) {
        std::size_t end = n + 1;
        while (end < entry.clusters.size() && entry.clusters[end] == entry.clusters[end - 1] + 1)
            end++;
        const auto count = static_cast<std::uint32_t>(end - n);
        map_out(entry.clusters[n], count);
        extents_[entry.clusters[n]] = {count, entry.host, std::uint64_t{n} * kCluster};
        n = end;
    }
}

// What the PC's file has now. What is behind its end counts as 0. It does not stay open: on Windows no program could
// replace or delete it as long as it is.
void FolderCard::read_host(HostFile& host, std::uint64_t at, std::span<std::uint8_t> out) {
    std::ranges::fill(out, std::uint8_t{0});
    std::ifstream file(host.path, std::ios::binary);
    if (!file) {
        if (!std::exchange(host.complained, true))
            say_(readable(host.path) + " cannot be read any more: the console finds zeros in it");
        return;
    }
    file.seekg(static_cast<std::streamoff>(at));
    file.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
}

void FolderCard::look(std::uint64_t lba, std::uint32_t count, std::span<std::uint8_t> out) {
    for (std::uint32_t n = 0; n < count;) {
        const std::span<std::uint8_t> to = out.subspan(std::size_t{n} * kSectorSize);
        if (const auto it = sectors_.find(lba + n); it != sectors_.end()) {
            std::ranges::copy(it->second, to.begin());
            n++;
            continue;
        }
        const auto cluster = cluster_at(lba + n);
        const auto [extent, at] = cluster ? file_at(*cluster) : std::pair<const Extent*, std::uint64_t>{};
        if (!extent) {
            std::ranges::fill(to.first(kSectorSize), std::uint8_t{0});
            n++;
            continue;
        }
        // As many as follow in the same file and were not written
        const std::uint64_t inside = lba + n - sector_of(*cluster);
        const std::uint64_t left = (extent->at + std::uint64_t{extent->count} * kCluster - at) / kSectorSize - inside;
        std::uint32_t run = 1;
        while (n + run < count && run < left && !sectors_.contains(lba + n + run))
            run++;
        read_host(*extent->host, at + inside * kSectorSize, to.first(std::size_t{run} * kSectorSize));
        n += run;
    }
}

void FolderCard::read(std::uint64_t lba, std::uint32_t count, std::span<std::uint8_t> out) {
    check_range(lba, count, out.size());
    const std::scoped_lock lock(mutex_);
    const auto cluster = cluster_at(lba);
    if (!cluster || !file_at(*cluster).first)
        last_look_ = Clock::now();
    look(lba, count, out);
}

void FolderCard::write(std::uint64_t lba, std::uint32_t count, ByteSpan in) {
    check_range(lba, count, in.size());
    std::unique_lock lock(mutex_, std::defer_lock);
    if (!building_)
        lock.lock();
    for (std::uint32_t n = 0; n < count; n++) {
        const ByteSpan sector = in.subspan(std::size_t{n} * kSectorSize, kSectorSize);
        if (building_ && !sectors_.contains(lba + n) &&
            std::ranges::all_of(sector, [](std::uint8_t b) { return b == 0; }))
            continue;  // it is so already
        std::ranges::copy(sector, sectors_[lba + n].begin());
        if (const auto cluster = cluster_at(lba + n); cluster && !building_)
            dirty_.insert(*cluster);
    }
    if (building_)
        return;
    last_write_ = Clock::now();
    if (!std::exchange(written_, true))
        first_write_ = last_write_;
}

// The volume as a folder

std::vector<std::uint32_t> FolderCard::chain(std::uint32_t first, std::uint64_t size, bool in_a_row, bool to_the_end) {
    std::vector<std::uint32_t> all;
    const std::uint64_t wanted = to_the_end ? clusters_ : clusters_for(size, kCluster);
    std::uint64_t held = kEnd;
    Bytes table(kSectorSize);
    for (std::uint32_t c = first; all.size() < wanted;) {
        if (c < 2 || c - 2 >= clusters_)
            throw FormatError("a chain leads to cluster " + std::to_string(c));
        all.push_back(c);
        if (in_a_row) {
            c++;
            continue;
        }
        const std::uint64_t sector = kVolume + fat_ + c / (kSectorSize / 4);
        if (sector != held)
            look(held = sector, 1, table);
        c = rd32(table, c % (kSectorSize / 4) * 4);
        if (to_the_end && c == kEnd)
            break;
    }
    return all;
}

void FolderCard::read_directory(const std::vector<std::uint32_t>& clusters, const Name& prefix, Tree& into,
                                unsigned depth) {
    if (depth > 64)
        throw FormatError("directories in each other without end");
    Bytes data(clusters.size() * kCluster);
    for (std::size_t n = 0; n < clusters.size(); n++)
        look(sector_of(clusters[n]), kPerCluster, std::span(data).subspan(n * kCluster, kCluster));
    for (std::size_t at = 0; at < data.size() && data[at] != 0; at += kEntry) {
        if (data[at] != kFile)
            continue;
        const std::uint64_t place = sector_of(clusters[at / kCluster]) * kSectorSize + at % kCluster;
        const std::size_t length = (data[at + 1] + std::size_t{1}) * kEntry;
        const std::size_t stream = at + kEntry;
        if (length < 3 * kEntry || at + length > data.size() || data[stream] != kStream)
            throw FormatError("a file's entries are not whole");
        const std::uint16_t sum = sum_of(ByteSpan(data).subspan(at, length));
        const std::size_t characters = data[stream + 3];
        if (sum != rd16(data, at + 2) || (2 + (characters + kCharacters - 1) / kCharacters) * kEntry > length)
            throw FormatError("a file's entries are not whole");
        Name name;
        for (std::size_t i = 0; i < characters; i++) {
            const std::size_t entry = stream + (1 + i / kCharacters) * kEntry;
            name += static_cast<char16_t>(rd16(data, entry + 2 + i % kCharacters * 2));
        }
        // Nothing that would lead out of the folder
        if (!can_be_a_name(name) || name == u"." || name == u"..")
            throw FormatError("a name that cannot be one");
        Entry one;
        one.directory = rd16(data, at + 4) & kIsDirectory;
        one.place = place;
        one.made = rd32(data, at + 8);
        one.written = rd32(data, at + 0x0C);
        one.zone = data[at + 0x17];
        one.first = rd32(data, stream + 0x14);
        one.valid = rd64(data, stream + 8);
        one.size = rd64(data, stream + 0x18);
        if (one.size > std::uint64_t{clusters_} * kCluster || one.valid > one.size)
            throw FormatError("a size that cannot be");
        if (one.size)
            one.clusters = chain(one.first, one.size, data[stream + 1] & 2, false);
        const Name whole = prefix + name;
        const std::vector<std::uint32_t> inside = one.directory ? one.clusters : std::vector<std::uint32_t>{};
        if (!into.emplace(whole, std::move(one)).second)
            throw FormatError("two files of one name");
        if (!inside.empty())
            read_directory(inside, whole + u'/', into, depth + 1);
        at += length - kEntry;
    }
}

FolderCard::Tree FolderCard::volume() {
    Tree all;
    read_directory(chain(top_, 0, false, true), {}, all, 0);
    return all;
}

// Whether it is still the volume that was made here
bool FolderCard::ours() {
    Bytes boot(kSectorSize);
    look(kVolume, 1, boot);
    wr16(boot, 0x6A, rd16(boot_, 0x6A));  // the flags and the share in use may change
    boot[0x70] = boot_[0x70];
    return boot == boot_;
}

fs::path FolderCard::host_path(const Name& name) const {
    const std::size_t slash = name.rfind(u'/');
    if (slash == Name::npos)
        return root_ / fs::path(name);
    return known_.at(name.substr(0, slash)).host->path / fs::path(name.substr(slash + 1));
}

// Of what the folder has: `from` gets the name `to`, whose directory is there.
void FolderCard::rename(const Name& from, const Name& to) {
    const fs::path was = known_.at(from).host->path;
    const fs::path is = host_path(to);
    fs::rename(was, is);
    Tree moved;
    for (auto it = known_.lower_bound(from); it != known_.end() && it->first.starts_with(from);) {
        if (it->first != from && it->first[from.size()] != u'/') {
            ++it;
            continue;
        }
        auto node = known_.extract(it++);
        const Name rest = node.key().substr(from.size());
        HostFile& host = *node.mapped().host;
        host.path = rest.empty() ? is : is / host.path.lexically_relative(was);
        node.key() = to + rest;
        moved.insert(std::move(node));
    }
    for (auto it = moved.begin(); it != moved.end();) {
        known_.erase(it->first);
        known_.insert(moved.extract(it++));
    }
}

// What was written of a file is in the PC's file now, but for what is behind its end.
void FolderCard::forget_written(const Entry& entry) {
    for (std::size_t n = 0; n < entry.clusters.size(); n++) {
        for (std::uint32_t s = 0; s < kPerCluster; s++) {
            const auto it = sectors_.find(sector_of(entry.clusters[n]) + s);
            if (it == sectors_.end())
                continue;
            const std::uint64_t at = std::uint64_t{n} * kCluster + std::uint64_t{s} * kSectorSize;
            const std::uint64_t in = at < entry.valid ? std::min<std::uint64_t>(entry.valid - at, kSectorSize) : 0;
            if (std::ranges::all_of(ByteSpan(it->second).subspan(in), [](std::uint8_t b) { return b == 0; }))
                sectors_.erase(it);
        }
    }
}

// Writes what is new of a file: in its place where the rest stays as it is, else into a file that takes its place
// later.
bool FolderCard::fill(const Name& name, const Entry& now, std::vector<std::pair<fs::path, fs::path>>& replace) {
    const auto it = known_.find(name);
    const bool same = it != known_.end() && !it->second.directory && it->second.first == now.first && now.first;
    const auto bytes = [&](std::size_t n, Bytes& data) {
        look(sector_of(now.clusters[n]), kPerCluster, data);
        const std::uint64_t at = std::uint64_t{n} * kCluster;
        if (at + kCluster > now.valid) {
            const std::uint64_t valid = now.valid > at ? now.valid - at : 0;
            std::ranges::fill(std::span(data).subspan(static_cast<std::size_t>(valid)), std::uint8_t{0});
        }
        data.resize(static_cast<std::size_t>(std::min<std::uint64_t>(kCluster, now.size - at)));
    };
    const auto put = [&](std::fstream& to, std::size_t n) {
        Bytes data(kCluster);
        bytes(n, data);
        to.seekp(static_cast<std::streamoff>(n * std::uint64_t{kCluster}));
        to.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    };
    const auto done = [](std::fstream& to, const fs::path& path) {
        to.close();
        if (!to)
            throw std::runtime_error(readable(path) + " cannot be written; is the disk full?");
    };

    std::vector<std::size_t> changed;
    bool in_place = same;
    if (same) {
        const Entry& was = it->second;
        const bool resized = was.size != now.size || was.valid != now.valid;
        const std::uint64_t from = std::min({was.size, was.valid, now.size, now.valid}) / kCluster;
        for (std::size_t n = 0; n < now.clusters.size(); n++) {
            const auto [extent, at] = file_at(now.clusters[n]);
            const bool here = extent && extent->host == was.host && at == std::uint64_t{n} * kCluster;
            if (extent && !here)
                in_place = false;  // it would be written over before it is read
            if (!here || dirty_.contains(now.clusters[n]) || (resized && n >= from))
                changed.push_back(n);
        }
        if (in_place && changed.empty() && !resized)
            return false;
    } else if (it != known_.end() && !now.size && !it->second.size) {
        return false;
    }

    Entry next = now;
    if (in_place) {
        next.host = it->second.host;
        next.place = it->second.place;
        next.before = it->second.before;
        std::fstream to(next.host->path, std::ios::binary | std::ios::in | std::ios::out);
        if (!to)
            throw std::runtime_error(readable(next.host->path) + " cannot be written");
        for (const std::size_t n : changed)
            put(to, n);
        done(to, next.host->path);
        if (fs::file_size(next.host->path) != now.size)
            fs::resize_file(next.host->path, now.size);
    } else {
        next.host = std::make_shared<HostFile>();
        next.host->path = host_path(name);
        // A link stays one: its file is replaced.
        std::error_code error;
        fs::path target = next.host->path;
        if (fs::is_symlink(fs::symlink_status(target, error))) {
            const fs::path real = fs::canonical(target, error);
            if (!error)
                target = real;
        }
        fs::path part = target;
        part += kUnfinished;
        std::fstream to(part, std::ios::binary | std::ios::out | std::ios::trunc);
        if (!to)
            throw std::runtime_error(readable(part) + " cannot be written");
        for (std::size_t n = 0; n < now.clusters.size(); n++)
            put(to, n);
        done(to, part);
        replace.emplace_back(part, target);
    }
    known_.insert_or_assign(name, std::move(next));
    return true;
}

bool FolderCard::settle() {
    const std::scoped_lock lock(mutex_);
    if (!keep_ || foreign_ || (!written_ && !again_))
        return true;
    const bool was_written = std::exchange(written_, false);
    std::string why;
    try {
        if (!ours()) {
            foreign_ = true;
            say_("the console has formatted the card: from now on nothing goes into the folder, which stays as it is");
            return true;
        }
        if (bring_up_to_date()) {
            complaint_.clear();
            not_whole_ = 0;
            return true;
        }
        // It should not take the console that long.
        why = ++not_whole_ == 20 ? "the console has left the card's directories in a state that cannot be read"
                                 : complaint_;
    } catch (const std::exception& e) {
        why = e.what();
    }
    written_ = written_ || was_written;
    first_write_ = last_write_ = Clock::now();
    again_ = true;
    if (why != complaint_) {
        complaint_ = why;
        if (!why.empty())
            say_("not in the folder yet: " + why);
    }
    return false;
}

bool FolderCard::bring_up_to_date() {
    Tree now;
    try {
        now = volume();
    } catch (const FormatError&) {
        return false;  // in the middle of something
    }
    if (now.empty() && !known_.empty())
        return false;  // no console empties a card at one go
    again_ = false;
    turn_++;

    // Where the console has written over what the PC had changed, without knowing of it, the PC's is put there again.
    for (auto it = buried_.begin(); it != buried_.end();) {
        const auto there = now.find(it->first);
        if (there == now.end() ||
            (Buried{there->second.first, there->second.made} == it->second && !being_written(there->second))) {
            const Name name = it->first;
            std::erase_if(now, [&name](const auto& one) {
                return one.first.starts_with(name) &&
                       (one.first.size() == name.size() || one.first[name.size()] == u'/');
            });
            ++it;
        } else {
            it = buried_.erase(it);
        }
    }
    for (auto it = known_.begin(); it != known_.end();) {
        Entry& entry = it->second;
        const auto there = now.find(it->first);
        if (there == now.end() && !entry.before.empty()) {
            Bytes sector(kSectorSize);
            look(entry.place / kSectorSize, 1, sector);
            if (std::ranges::equal(ByteSpan(sector).subspan(entry.place % kSectorSize, kEntry), entry.before)) {
                const Name name = it->first;
                while (it != known_.end() && it->first.starts_with(name)) {
                    const bool in_it = it->first.size() == name.size() || it->first[name.size()] == u'/';
                    it = in_it ? known_.erase(it) : std::next(it);
                }
                continue;
            }
        } else if (there != now.end() &&
                   std::pair(entry.first, entry.size) != std::pair(there->second.first, there->second.size) &&
                   std::ranges::find(entry.former, std::pair(there->second.first, there->second.size)) !=
                       entry.former.end() &&
                   !being_written(there->second)) {
            const std::shared_ptr<HostFile> host = entry.host;
            entry = there->second;
            entry.host = host;
            host->stood = {};
            map_file(entry);
        }
        ++it;
    }

    // Directories first, those above before those in them, and what has only got another name or place
    std::unordered_map<std::uint32_t, Name> where;
    const auto find_all = [&] {
        where.clear();
        for (const auto& [name, entry] : known_) {
            if (entry.first)
                where[entry.first] = name;
        }
    };
    find_all();
    unsigned aside = 0;
    for (const auto& [name, entry] : now) {
        const auto known = known_.find(name);
        if (known != known_.end() && known->second.directory == entry.directory &&
            (known->second.first == entry.first || entry.directory))
            continue;
        const auto from = entry.first ? where.find(entry.first) : where.end();
        bool moved = from != where.end() && known_.at(from->second).directory == entry.directory;
        if (moved) {
            const auto there = now.find(from->second);
            moved = there == now.end() || there->second.first != entry.first;
        }
        if (known != known_.end() && (moved || known->second.directory != entry.directory)) {
            // What had the name may be wanted under another one.
            rename(name, name + u" " + fs::path(std::to_string(++aside) + std::string(kUnfinished)).u16string());
            find_all();
        }
        if (moved) {
            rename(Name(where.at(entry.first)), name);
            find_all();
        } else if (entry.directory) {
            Entry made = entry;
            made.host = std::make_shared<HostFile>();
            made.host->path = host_path(name);
            fs::create_directory(made.host->path);
            known_.insert_or_assign(name, std::move(made));
        }
    }

    std::vector<std::pair<fs::path, fs::path>> replace;
    std::vector<Name> files;
    for (const auto& [name, entry] : now) {
        if (entry.directory) {
            Entry& known = known_.at(name);
            const Entry was = known;
            known = entry;
            known.host = was.host;
            known.place = was.place;
            known.before = was.before;
            for (const std::uint32_t c : entry.clusters)
                map_out(c, 1);
        } else {
            files.push_back(name);
        }
    }
    std::set<Name> changed;
    Tree before = known_;
    try {
        for (const Name& name : files) {
            if (fill(name, now.at(name), replace))
                changed.insert(name);
        }
        for (const auto& [part, target] : replace)
            fs::rename(part, target);
    } catch (...) {
        known_ = std::move(before);
        throw;
    }
    for (const Name& name : files) {
        const Entry& entry = known_.at(name);
        map_file(entry);
        forget_written(entry);
        if (changed.contains(name)) {
            // Its time is the console's too: some games look whether what they installed still has the same.
            std::error_code error;
            if (const auto time = host_time(entry.written, entry.zone))
                fs::last_write_time(entry.host->path, *time, error);
            stand(*entry.host);
        }
    }
    dirty_.clear();

    // What the volume has no more: only when it was so the last time too, for a console that gives a file another name
    // may take the old one away first.
    std::set<Name> missing;
    for (const auto& [name, entry] : known_) {
        if (!now.contains(name))
            missing.insert(name);
    }
    // For the PC a file whose name differs in small and capital letters alone may be the same.
    const auto capitals = [](Name name) {
        std::ranges::transform(name, name.begin(), upper);
        return name;
    };
    std::set<Name> there;
    if (!missing.empty()) {
        for (const auto& [name, entry] : now)
            there.insert(capitals(name));
    }
    for (const Name& name : std::views::reverse(missing)) {  // what is in a directory before it
        if (!gone_.contains(name)) {
            again_ = true;
            continue;
        }
        const Entry& entry = known_.at(name);
        const HostFile& host = *entry.host;
        std::error_code error;
        if (!there.contains(capitals(name))) {
            if (entry.directory && !fs::is_symlink(fs::symlink_status(host.path, error))) {
                for (const std::string_view litter : kLitter)
                    fs::remove(host.path / litter, error);
            }
            fs::remove(host.path, error);
        }
        if (error)
            say_(readable(host.path) + " stays, though the console has deleted it: " + error.message());
        for (const std::uint32_t c : entry.clusters) {
            if (const auto [extent, at] = file_at(c); extent && extent->host.get() == &host)
                map_out(c, 1);
        }
        known_.erase(name);
    }
    gone_ = std::move(missing);
    return true;
}

void FolderCard::keep_watch() {
    using namespace std::chrono_literals;
    std::unique_lock lock(mutex_);
    Clock::time_point next = Clock::now() + 1s;
    Clock::duration pause = 100ms;
    while (!wake_.wait_for(lock, pause, [this] { return stop_; })) {
        pause = 100ms;
        const Clock::time_point now = Clock::now();
        const bool quiet = now - last_write_ > 500ms;
        if (keep_ && ((written_ && (quiet || now - first_write_ > 10s)) || (again_ && quiet))) {
            lock.unlock();
            settle();
            lock.lock();
        } else if (now > next && quiet && now - last_look_ <= 50ms) {
            pause = 15ms;  // or whoever reads every 100 ms would always just have done so
        } else if (now > next && quiet) {
            lock.unlock();
            try {
                look_at_folder();
            } catch (const std::exception&) {
                pause = 500ms;  // the folder cannot be read at the moment
            }
            lock.lock();
            // A large folder takes its time: one twentieth of a processor at most
            next = Clock::now() + std::max<Clock::duration>(1s, 20 * (Clock::now() - now));
        }
    }
}

}  // namespace vitaemu
