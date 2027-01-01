// A card that is a folder of the PC: what the console finds on it, and what of it comes back.
#include <array>
#include <chrono>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <thread>

#include "storage/exfat_volume.h"
#include "storage/folder_card.h"
#include "test_util.h"

namespace vitaemu {

namespace {

namespace fs = std::filesystem;

void leave(const fs::path& path, std::string_view text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

std::string text_of(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

// The volume as a driver would read it and write to it, with nothing but the sectors
struct Driver {
    BlockDevice& card;
    std::uint64_t at = FolderCard::kVolume;
    std::uint32_t fat, heap, root;
    static constexpr std::uint32_t kCluster = 64 * 512;

    explicit Driver(BlockDevice& it) : card(it) {
        const Bytes boot = card.read_bytes(at * 512, 512);
        fat = rd32(boot, 0x50);
        heap = rd32(boot, 0x58);
        root = rd32(boot, 0x60);
    }
    std::uint64_t place(std::uint32_t cluster) const { return at + heap + std::uint64_t{cluster - 2} * 64; }
    std::uint32_t next(std::uint32_t cluster) { return rd32(card.read_bytes((at + fat) * 512 + cluster * 4, 4), 0); }

    struct File {
        std::uint64_t entries = 0;  // the byte of the card at which they are
        std::uint32_t length = 0, first = 0;
        std::uint64_t size = 0;
    };
    // The entries of a file may go on in the directory's next cluster; those of one that is changed are in one,
    // as they are in these tests
    File find(std::string_view path) {
        std::uint32_t in = root;
        File file;
        while (!path.empty()) {
            const std::string_view name = path.substr(0, path.find('/'));
            path.remove_prefix(std::min(path.size(), name.size() + 1));
            file = {};
            std::vector<std::uint32_t> clusters;
            Bytes data;
            for (std::uint32_t c = in; c && c != 0xFFFFFFFF; c = next(c)) {  // 0: it has one, and says no next
                clusters.push_back(c);
                const Bytes more = card.read_bytes(place(c) * 512, kCluster);
                data.insert(data.end(), more.begin(), more.end());
            }
            for (std::size_t i = 0; i < data.size() && data[i] && !file.entries; i += 32) {
                if (data[i] != 0x85)
                    continue;
                std::string found;
                for (unsigned n = 0; n < data[i + 35]; n++)
                    found += static_cast<char>(data[i + 64 + n / 15 * 32 + 2 + n % 15 * 2]);
                if (found == name) {
                    file = {place(clusters[i / kCluster]) * 512 + i % kCluster, (data[i + 1] + 1u) * 32,
                            rd32(data, i + 52), rd64(data, i + 56)};
                }
            }
            if (!file.entries)
                return {};
            in = file.first;
        }
        return file;
    }
    std::string read(std::string_view path) {
        const File file = find(path);
        CHECK(file.entries);
        const Bytes data = file.size ? card.read_bytes(place(file.first) * 512, file.size) : Bytes{};
        return std::string(text_in(data));
    }
    void put(std::uint64_t byte, ByteSpan data) {
        const std::uint64_t first = byte / 512 * 512;
        Bytes whole = card.read_bytes(first, (byte + data.size() - first + 511) / 512 * 512);
        std::ranges::copy(data, whole.begin() + static_cast<std::ptrdiff_t>(byte - first));
        card.write_bytes(first / 512, whole);
    }
    void change(const File& file, const std::function<void(Bytes&)>& how) {
        Bytes set = card.read_bytes(file.entries, file.length);
        how(set);
        std::uint16_t sum = 0;
        for (std::size_t i = 0; i < set.size(); i++) {
            if (i != 2 && i != 3)
                sum = static_cast<std::uint16_t>((sum >> 1 | sum << 15) + set[i]);
        }
        wr16(set, 2, sum);
        put(file.entries, set);
    }
    void drop(const File& file) {
        Bytes set = card.read_bytes(file.entries, file.length);
        for (std::size_t i = 0; i < set.size(); i += 32)
            set[i] &= 0x7F;
        put(file.entries, set);
    }
};

const FolderCard::Say kQuiet = [](const std::string&) {};
constexpr std::uint32_t kWhen = 0x5D9D'0000;

TEST(folder_card_shows_the_folder) {
    const fs::path root = scratch_dir("folder_card_shows");
    leave(root / "data/p3fes/runtime.cfg", "one=1\n");
    leave(root / "a file with quite a long name, of more than one entry.txt", "long");
    leave(root / "empty", "");
    leave(root / ".DS_Store", "the PC's own");
    leave(root / "large.bin", std::string(100'000, 'x') + "end");
    for (unsigned n = 0; n < 600; n++)  // more than a cluster of names
        leave(root / "many" / ("file" + std::to_string(n)), std::to_string(n));
    FolderCard card(root, false, kQuiet, false);
    CHECK(card.sector_count() % (1u << 21) == 0);
    Driver driver(card);
    CHECK(driver.read("data/p3fes/runtime.cfg") == "one=1\n" && driver.read("empty").empty());
    CHECK(driver.read("a file with quite a long name, of more than one entry.txt") == "long");
    CHECK(driver.read("large.bin") == std::string(100'000, 'x') + "end");
    CHECK(driver.read("many/file0") == "0" && driver.read("many/file599") == "599");
    CHECK(!driver.find(".DS_Store").entries);
    // Our other reader of such volumes takes it, and there is room
    CHECK(ExFatVolume(card, FolderCard::kVolume).free_bytes() >= std::uint64_t{1} << 30);
    // What a program of the PC writes over is there at the next look; what is new once the card goes in again
    leave(root / "data/p3fes/runtime.cfg", "one=2\n");
    leave(root / "new", "new");
    CHECK(driver.read("data/p3fes/runtime.cfg") == "one=2\n" && !driver.find("new").entries);
    card.goes_in();
    CHECK(driver.read("new") == "new");
}

TEST(folder_card_takes_what_is_written) {
    const fs::path root = scratch_dir("folder_card_takes");
    leave(root / "data/log", "begin ");
    leave(root / "data/old", "old");
    {
        FolderCard card(root, true, kQuiet, false);
        Driver driver(card);
        // New files, in new directories
        ExFatVolume(card, FolderCard::kVolume).add_file("saves/slot/1.bin", Bytes(70'000, 7), kWhen);
        CHECK(card.settle() && text_of(root / "saves/slot/1.bin") == std::string(70'000, '\7'));
        CHECK(driver.read("saves/slot/1.bin") == std::string(70'000, '\7'));
        // One that grows: the data first, then its size, with the folder brought up to date in between
        const auto log = driver.find("data/log");
        driver.put(driver.place(log.first) * 512 + 6, bytes_in("goes on"));
        CHECK(card.settle() && text_of(root / "data/log") == "begin ");
        driver.change(log, [](Bytes& set) {
            wr64(set, 40, 13);
            wr64(set, 56, 13);
        });
        CHECK(card.settle() && text_of(root / "data/log") == "begin goes on");
        // One that is written over in the middle, and one that gets shorter
        driver.put(driver.place(log.first) * 512, bytes_in("BEGIN"));
        CHECK(card.settle() && text_of(root / "data/log") == "BEGIN goes on");
        driver.change(driver.find("data/log"), [](Bytes& set) {
            wr64(set, 40, 5);
            wr64(set, 56, 5);
            wr32(set, 0x0C, kWhen);
            set[0x17] = 0x88;  // two hours before Greenwich
        });
        CHECK(card.settle() && text_of(root / "data/log") == "BEGIN");
        // One that is taken away: not at once, for it may come back under another name
        driver.drop(driver.find("data/old"));
        CHECK(card.settle() && fs::exists(root / "data/old"));
        CHECK(card.settle() && !fs::exists(root / "data/old") && fs::exists(root / "data/log"));
    }
    CHECK(text_of(root / "data/log") == "BEGIN");
    {  // with the time that the console gave it
        FolderCard card(root, false, kQuiet, false);
        Driver driver(card);
        CHECK(rd32(card.read_bytes(driver.find("saves/slot/1.bin").entries, 32), 0x0C) == kWhen);
        CHECK(rd32(card.read_bytes(driver.find("data/log").entries, 32), 0x0C) == 0x5D9C'B000);
    }
    for (const auto& it : fs::recursive_directory_iterator(root))
        CHECK(it.path().extension() != ".vitaemu-part");
}

TEST(folder_card_other_names) {
    const fs::path root = scratch_dir("folder_card_names");
    leave(root / "save", "the last");
    leave(root / "save_tmp", "the next");
    leave(root / "game/a", "a");
    leave(root / "game/b/c", "c");
    leave(root / "one", "1");
    leave(root / "two", "2");
    FolderCard card(root, true, kQuiet, false);
    Driver driver(card);
    const auto called = [&](std::string_view from, std::string_view to) {  // as many letters
        driver.change(driver.find(from), [&](Bytes& set) {
            for (std::size_t i = 0; i < to.size(); i++)
                set[64 + 2 + 2 * i] = static_cast<std::uint8_t>(to[i]);
        });
    };
    // A directory with all that is in it
    called("game", "play");
    CHECK(card.settle() && !fs::exists(root / "game") && text_of(root / "play/a") == "a");
    CHECK(text_of(root / "play/b/c") == "c" && driver.read("play/b/c") == "c");
    // Two that change names with each other
    called("one", "six");
    called("two", "one");
    called("six", "two");
    CHECK(card.settle() && text_of(root / "one") == "2" && text_of(root / "two") == "1");
    CHECK(driver.read("one") == "2" && driver.read("two") == "1");
    // One that takes the place of another, as games write what they save
    const auto next = driver.find("save_tmp");
    driver.change(driver.find("save"), [&](Bytes& set) { wr32(set, 52, next.first); });
    driver.drop(next);
    CHECK(card.settle() && text_of(root / "save") == "the next" && !fs::exists(root / "save_tmp"));
    CHECK(card.settle() && driver.read("save") == "the next");
}

// What Windows would take for another name, for a device, or for too long
TEST(folder_card_names_as_they_are) {
    const fs::path root = scratch_dir("folder_card_as_they_are");
    leave(root / "save", "the PC's");
    FolderCard card(root, true, kQuiet, false);
    std::string deep = "deep";
    for (unsigned n = 0; n < 5; n++)
        deep += "/" + std::string(60, 'd');
    const std::array<std::string, 4> names{"save.", "save ", "nul", deep + "/file"};
    for (const std::string& name : names)
        ExFatVolume(card, FolderCard::kVolume).add_file(name, bytes_in(name), kWhen);
    CHECK(card.settle() && text_of(root / "save") == "the PC's");
    FolderCard again(root, true, kQuiet, false);
    Driver driver(again);
    for (const std::string& name : names) {
        CHECK(driver.read(name) == name);
        driver.drop(driver.find(name));
    }
    driver.drop(driver.find("deep"));
    CHECK(again.settle() && again.settle() && text_of(root / "save") == "the PC's");
    CHECK(!fs::exists(root / "deep") && std::distance(fs::directory_iterator(root), {}) == 1);
}

// The PC's programs replace and delete what the console has just read, and what they leave beside it is no hindrance.
TEST(folder_card_holds_no_file) {
    const fs::path root = scratch_dir("folder_card_holds");
    leave(root / "read", "first");
    leave(root / "next", "second");
    leave(root / "game/a", "a");
    leave(root / "game/desktop.ini", "of the PC's own");
    leave(root / "other", "stays");
    FolderCard card(root, true, kQuiet, false);
    Driver driver(card);
    CHECK(driver.read("read") == "first" && driver.read("next") == "second");
    fs::rename(root / "next", root / "read");
    card.look_at_folder();
    CHECK(driver.read("read") == "second" && !driver.find("next").entries);
    fs::remove(root / "read");
    card.look_at_folder();
    CHECK(!driver.find("read").entries && !driver.find("game/desktop.ini").entries);
    driver.drop(driver.find("game"));
    CHECK(card.settle() && card.settle() && !fs::exists(root / "game"));
}

TEST(folder_card_leaves_the_folder) {
    const fs::path root = scratch_dir("folder_card_leaves");
    leave(root / "data/a", "a");
    leave(root / "b", "b");
    const auto as_before = [&] { return text_of(root / "data/a") == "a" && text_of(root / "b") == "b"; };
    {
        // Without --keep-writes nothing comes back, and a card that goes in again has the folder's
        FolderCard card(root, false, kQuiet, false);
        Driver driver(card);
        driver.put(driver.place(driver.find("b").first) * 512, bytes_in("B"));
        CHECK(driver.read("b") == "B" && card.settle() && as_before());
        card.goes_in();
        CHECK(driver.read("b") == "b");
    }
    {
        // Entries that are not whole yet: later
        FolderCard card(root, true, kQuiet, false);
        Driver driver(card);
        const auto file = driver.find("b");
        const Bytes was = card.read_bytes(file.entries, file.length);
        driver.put(file.entries + 56, Bytes{9});
        CHECK(!card.settle() && as_before());
        driver.put(file.entries, was);
        CHECK(card.settle() && as_before());
        // Formatting the card does not empty the folder
        Bytes boot = card.read_bytes(FolderCard::kVolume * 512ull, 512);
        wr32(boot, 0x64, 0x1234);
        card.write_bytes(FolderCard::kVolume, boot);
        card.write_bytes(driver.place(driver.root), Bytes(Driver::kCluster));
        CHECK(card.settle() && card.settle() && as_before());
    }
    CHECK(as_before());
    CHECK(throws<std::runtime_error>([&] { FolderCard(root / "b", false, kQuiet, false); }));
}

// What the PC changes while the card is in, and what the console has read and written in between
TEST(folder_card_follows_the_folder) {
    const fs::path root = scratch_dir("folder_card_follows");
    leave(root / "data/cfg", "short");
    leave(root / "data/gone", "gone");
    leave(root / "data/dir/in", "in");
    FolderCard card(root, true, kQuiet, false);
    Driver driver(card);
    const auto directory = driver.find("data");
    const auto names = [&] { return card.read_bytes(driver.place(directory.first) * 512, Driver::kCluster); };
    const auto put_names = [&](const Bytes& all) { card.write_bytes(driver.place(directory.first), all); };
    const Bytes at_first = names();
    leave(root / "data/cfg", "longer");
    leave(root / "data/new", std::string(200'000, 'n'));
    leave(root / "data/more/and/more", "more");
    fs::remove(root / "data/gone");
    fs::remove_all(root / "data/dir");
    card.look_at_folder();
    const auto all_there = [&] {
        return driver.read("data/cfg") == text_of(root / "data/cfg") &&
               driver.read("data/new") == std::string(200'000, 'n') && driver.read("data/more/and/more") == "more" &&
               !driver.find("data/gone").entries && !driver.find("data/dir").entries;
    };
    CHECK(all_there());
    CHECK(card.settle() && all_there() && text_of(root / "data/cfg") == "longer");
    // The console writes a file that the PC has added, and makes one of its own
    driver.put(driver.place(driver.find("data/new").first) * 512, bytes_in("N"));
    CHECK(card.settle() && text_of(root / "data/new") == "N" + std::string(199'999, 'n'));
    ExFatVolume(card, FolderCard::kVolume).add_file("data/own", Bytes(3, 'o'), kWhen);
    CHECK(card.settle() && text_of(root / "data/own") == "ooo" && driver.read("data/more/and/more") == "more");
    leave(root / "data/new", std::string(200'000, 'n'));
    leave(root / "data/cfg", std::string(40'000, 'c'));  // more clusters than it had
    card.look_at_folder();
    CHECK(all_there());
    // It writes over the directory as it was at first: nothing of the PC's is lost for that, or comes back
    put_names(at_first);
    CHECK(card.settle() && card.settle());
    CHECK(text_of(root / "data/cfg") == std::string(40'000, 'c') && text_of(root / "data/new").size() == 200'000);
    CHECK(text_of(root / "data/more/and/more") == "more" && !fs::exists(root / "data/gone"));
    CHECK(!fs::exists(root / "data/dir"));
    card.look_at_folder();
    CHECK(all_there());
    // The PC deletes one, and the console makes another of that name
    fs::remove(root / "data/cfg");
    card.look_at_folder();
    CHECK(!driver.find("data/cfg").entries);
    ExFatVolume(card, FolderCard::kVolume).add_file("data/cfg", Bytes(), kWhen);
    CHECK(card.settle() && fs::exists(root / "data/cfg") && fs::file_size(root / "data/cfg") == 0);
    card.look_at_folder();
    CHECK(driver.find("data/cfg").entries && fs::exists(root / "data/cfg"));
    // And deletes one that the PC has added
    driver.drop(driver.find("data/new"));
    CHECK(card.settle() && card.settle() && !fs::exists(root / "data/new"));
}

TEST(folder_card_by_itself) {
    const fs::path root = scratch_dir("folder_card_by_itself");
    leave(root / "a", "a");
    FolderCard card(root, true, kQuiet);
    Driver driver(card);
    const auto soon = [](const std::function<bool()>& that) {
        for (unsigned n = 0; n < 100; n++) {
            if (that())
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return false;
    };
    leave(root / "b", "from the PC");
    CHECK(soon([&] { return driver.find("b").entries != 0; }) && driver.read("b") == "from the PC");
    ExFatVolume(card, FolderCard::kVolume).add_file("c", Bytes(5, 'c'), kWhen);
    CHECK(soon([&] { return text_of(root / "c") == "ccccc"; }));
}

// Both sides at random: in the end the folder, the volume and what we count on are the same.
TEST(folder_card_both_sides) {
    const fs::path root = scratch_dir("folder_card_both");
    std::mt19937 random(7);
    std::map<std::string, std::string> all;
    const auto pick = [&](std::size_t below) { return static_cast<std::size_t>(random() % below); };
    const auto text = [&] {
        return std::string(pick(4) ? pick(3000) : pick(150'000), static_cast<char>('a' + pick(26)));
    };
    const auto name = [&] { return "d" + std::to_string(pick(3)) + "/f" + std::to_string(pick(12)); };
    for (unsigned d = 0; d < 3; d++)
        fs::create_directories(root / ("d" + std::to_string(d)));
    FolderCard card(root, true, kQuiet, false);
    Driver driver(card);
    for (unsigned step = 0; step < 1500; step++) {
        for (std::size_t n = pick(4); n < 4; n++) {  // the console
            const std::string it = name();
            const bool there = all.contains(it);
            if (!there) {
                const std::string data = text();
                ExFatVolume(card, FolderCard::kVolume).add_file(it, bytes_in(data), kWhen + step);
                all[it] = data;
            } else if (pick(2)) {
                driver.drop(driver.find(it));
                all.erase(it);
            } else if (!all[it].empty()) {
                const std::size_t at = pick(all[it].size());
                driver.put(driver.place(driver.find(it).first) * 512 + at, bytes_in("!"));
                all[it][at] = '!';
            }
        }
        CHECK(card.settle() && card.settle());
        for (std::size_t n = pick(4); n < 4; n++) {  // the PC
            const std::string it = name();
            if (all.contains(it) && pick(3) == 0) {
                fs::remove(root / it);
                all.erase(it);
            } else {
                const std::string data = text();
                leave(root / it, data);
                all[it] = data;
            }
        }
        card.look_at_folder();
        for (unsigned d = 0; d < 3; d++) {
            for (unsigned f = 0; f < 12; f++) {
                const std::string it = "d" + std::to_string(d) + "/f" + std::to_string(f);
                const auto known = all.find(it);
                CHECK((driver.find(it).entries != 0) == (known != all.end()));
                CHECK(fs::exists(root / it) == (known != all.end()));
                if (known != all.end() && step % 10 == 0)
                    CHECK(driver.read(it) == known->second && text_of(root / it) == known->second);
            }
        }
    }
}

}  // namespace

}  // namespace vitaemu
