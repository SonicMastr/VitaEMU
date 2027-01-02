// What the ARM cores wait for: ArmCaches by itself, a core with it, and the level 2 cache's controller.
//
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/bus.h"
#include "core/diagnostics.h"
#include "cpu/arm/arm_caches.h"
#include "cpu/arm/arm_core.h"
#include "cpu/arm/arm_cost.h"
#include "cpu/arm/arm_monitor.h"
#include "cpu/arm/arm_waits.h"
#include "hw/arm/pl310.h"
#include "machine/vita_machine.h"
#include "test_util.h"

namespace vitaemu {

namespace {

using Access = ArmCaches::Access;
constexpr unsigned kClock = ArmCore::kParts;
constexpr std::uint32_t kKept =
    ArmCaches::kInner | ArmCaches::kOuter | ArmCaches::kNormal | ArmCaches::kDataOn | ArmCaches::kFetchOn;
constexpr std::uint32_t kPlain = ArmCaches::kNormal | ArmCaches::kDataOn | ArmCaches::kFetchOn;  // not kept in a cache
constexpr std::uint32_t kMain = 0x4000'0000;

struct Caches : ArmCaches {
    std::uint64_t at = 0;
    unsigned core = 0;
    // The core waits, and then this long after.
    unsigned go(Access what, std::uint32_t address, unsigned size = 4, std::uint32_t memory = kKept,
                std::uint32_t slack = 0, std::uint64_t after = 10'000) {
        Touch t;
        t.address = t.physical = address;
        t.what = what;
        t.size = size;
        t.memory = memory;
        t.slack = slack;
        t.at = at;
        t.tag = tag(address, 0);
        const unsigned waited = touch(core, t);
        at += waited + after;
        return waited;
    }
    unsigned load(std::uint32_t address, std::uint64_t after = 10'000) {
        return go(Access::Load, address, 4, kKept, 0, after);
    }
    unsigned store(std::uint32_t address, std::uint64_t after = 10'000) {
        return go(Access::Store, address, 4, kKept, 0, after);
    }
    bool at_once(Access what, std::uint32_t address) {
        return seen(core, what)[address / kLine % kSeen] == tag(address, 0);
    }
    const Counts& now() const { return counts(core); }
};

// A line comes from the memory, then from the level 2 cache, and then it is there.
TEST(arm_caches_levels) {
    Caches c;
    const unsigned memory = c.load(kMain);
    CHECK(memory > 90 * kClock && memory < 105 * kClock && c.now().data_misses == 1);  // about 295 ns at 333 MHz
    CHECK(c.load(kMain) == 0 && c.load(kMain + 28) == 0 && c.now().data_misses == 1 && c.at_once(Access::Load, kMain));
    CHECK(!c.at_once(Access::Store, kMain));
    c.set_clock(6000);  // what the memory takes of it does not go with the clock
    const unsigned slower = c.load(kMain + 0x1'0000);
    CHECK(slower > memory * 55 / 100 && slower < memory * 65 / 100);
    c.set_clock(3000);

    // Four ways: four lines that share a set stay, and of five one has to go, which nobody finds by itself any longer.
    for (unsigned round = 0; round < 3; round++) {
        for (unsigned n = 0; n < 4; n++)
            c.load(kMain + 0x20 + n * 0x2000);
    }
    CHECK(c.now().data_misses == 2 + 4);
    c.load(kMain + 0x20 + 4 * 0x2000);
    unsigned found = 0;
    for (unsigned n = 0; n < 4; n++)
        found += c.at_once(Access::Load, kMain + 0x20 + n * 0x2000);
    CHECK(found == 3 && c.now().data_misses == 7);

    // With the level 2 cache it is there faster, and that goes with the clock.
    c.reset();
    c.set_shared(true);
    c.load(kMain);
    CHECK(c.go(Access::Drop, kMain) == 0 && !c.at_once(Access::Load, kMain));
    CHECK(c.load(kMain) == 21 * kClock && c.shared().reads == 2 && c.shared().read_hits == 1 && c.shared(3) == 2 &&
          c.shared(2) == 1);
    c.go(Access::Drop, kMain);
    c.drop_shared_line(kMain + 4);
    CHECK(c.load(kMain) > 75 * kClock);
    c.go(Access::Drop, kMain);
    c.drop_shared(0xFFFF);
    CHECK(c.load(kMain) > 75 * kClock);

    // What has been written is brought to the memory as another line takes its place, unless it was cleaned before.
    const auto in_place_of_written = [](bool cleaned) {
        constexpr std::uint32_t kApart = 0x2'0000;  // the same set
        Caches l2;
        l2.set_shared(true);
        for (std::uint32_t at = kMain; at < kMain + 16 * kApart; at += kApart) {
            l2.store(at);
            l2.go(Access::Barrier, 0);
            l2.go(Access::Clean, at);
            if (cleaned)
                l2.clean_shared_line(at + 4);
        }
        std::uint64_t waited = 0;
        for (std::uint32_t n = 16; n < 32; n++)  // four on their way at a time
            waited += l2.go(n % 4 == 3 ? Access::Load : Access::Preload, kMain + n * kApart, 4, kKept, 0, 0);
        return waited;
    };
    CHECK(in_place_of_written(true) + 100 * kClock < in_place_of_written(false));

    // Nobody waits for what is needed only later, and a load on the way does not stop the core.
    c.reset();
    CHECK(c.go(Access::Load, kMain, 4, kKept, memory * 2) == 0);
    CHECK(c.go(Access::Preload, kMain + 0x20, 4, kKept, 0, 0) == 0);
    CHECK(c.load(kMain + 0x20) > 75 * kClock);  // the line is on its way, and the core waits for the rest
    CHECK(c.go(Access::Preload, kMain + 0x40) == 0 && c.load(kMain + 0x40) == 0);

    // What is not kept is fetched each time, and the video memory is the slower one.
    const unsigned plain = c.go(Access::Load, kMain + 0x100, 4, kPlain);
    const unsigned video = c.go(Access::Load, 0x2000'0000, 4, kPlain);
    CHECK(plain > 75 * kClock && c.go(Access::Load, kMain + 0x100, 4, kPlain) > 75 * kClock && video > plain);
    CHECK(!c.at_once(Access::Load, kMain + 0x100));
}

// Nothing new goes to a way of the level 2 cache that is locked, for data and for code apart; what is there stays.
TEST(arm_caches_locked_ways) {
    constexpr std::uint32_t kApart = 0x2'0000;  // the same set of both
    const auto brings = [](Caches& c, Access what, std::uint32_t from, unsigned lines) {
        for (std::uint32_t n = 0; n < lines; n++)
            c.go(what, kMain + (from + n) * kApart);
    };
    Caches c;
    c.set_shared(true);
    brings(c, Access::Load, 0, 2);
    c.lock_shared(0xFFF3, 0xFFFF);
    brings(c, Access::Load, 2, 6);
    CHECK(c.shared().allocated == 8 && c.shared().evictions == 4);
    c.go(Access::Drop, kMain);
    c.load(kMain);
    CHECK(c.shared().read_hits == 1);  // in the first way since before
    // With every way locked what is fetched, with the line after it, goes past it, and so does what is written.
    brings(c, Access::Fetch, 8, 3);
    CHECK(c.shared().fetches == 6 && c.shared().fetch_hits == 0 && c.shared().allocated == 8);
    c.lock_shared(0xFFFF, 0);
    c.store(kMain + 20 * kApart);
    c.go(Access::Barrier, 0);
    c.go(Access::Clean, kMain + 20 * kApart);
    CHECK(c.shared().allocated == 8 && c.shared().writes == 1);
    brings(c, Access::Fetch, 11, 1);
    CHECK(c.shared().allocated == 10);

    // One line by where it is, and not by its address.
    Caches one;
    one.set_shared(true);
    one.load(kMain + 0x40);
    const auto there = [&] {
        one.go(Access::Drop, kMain + 0x40);
        const std::uint64_t before = one.shared().read_hits;
        one.load(kMain + 0x40);
        return one.shared().read_hits != before;
    };
    CHECK(there());
    one.drop_shared_entry(2, 1);
    one.drop_shared_entry(3, 0);
    one.clean_shared_entry(2, 0);
    CHECK(there());
    one.drop_shared_entry(2, 0);
    CHECK(!there());
}

// A store waits only if too many are on their way, and a line that is written as a whole is not read before.
TEST(arm_caches_stores) {
    Caches c;
    for (std::uint32_t at = 0; at < 0x400; at += 4)
        CHECK(c.store(kMain + at) == 0);
    CHECK(c.now().data_misses == 0);
    CHECK(c.go(Access::Store, kMain + 0x800, 32) == 0 && c.go(Access::Store, kMain + 0x820, 4) == 0 &&
          c.now().data_misses == 0);
    CHECK(c.go(Access::Store, kMain + 0x840, 4) == 0 && c.now().data_misses == 1);  // the line before was not whole
    c.go(Access::Barrier, 0);
    CHECK(c.store(kMain + 0x820) == 0 && c.now().data_misses == 2 && c.at_once(Access::Store, kMain + 0x820));

    // One after the other without a rest
    Caches fast;
    std::uint64_t waited = 0;
    for (std::uint32_t n = 0; n < 64; n++)
        waited += fast.store(kMain + n * 0x40, 8);
    CHECK(waited > 64 * 20 * kClock && fast.now().store_waits == waited);
    CHECK(fast.go(Access::Barrier, 0, 4, kKept, 0, 0) > 20 * kClock && fast.go(Access::Barrier, 0) == 0);

    // What has been written goes to the level 2 cache before it is forgotten.
    c.set_shared(true);
    const std::uint64_t writes = c.shared().writes;
    CHECK(c.go(Access::Clean, kMain + 0x820) > 0 && c.shared().writes == writes + 1 &&
          !c.at_once(Access::Store, kMain + 0x820));
    CHECK(c.go(Access::Clean, kMain + 0x820) == 0 && c.load(kMain + 0x820) == 0);
}

// Four cores see one memory: who writes to a line takes it from the others.
TEST(arm_caches_cores) {
    Caches c;
    c.set_shared(true);
    c.load(kMain);
    c.load(kMain);
    c.store(kMain);
    CHECK(c.at_once(Access::Store, kMain) && c.at_once(Access::Load, kMain) && c.now().others_had == 0);
    c.core = 1;
    CHECK(c.load(kMain) == 21 * kClock && c.now().others_had == 1 && c.now().asked_others == 1);
    c.core = 0;
    CHECK(!c.at_once(Access::Store, kMain) && c.at_once(Access::Load, kMain));  // it is to ask before it writes again
    c.store(kMain);
    c.core = 1;
    CHECK(!c.at_once(Access::Load, kMain));
    const std::uint64_t misses = c.now().data_misses;
    CHECK(c.load(kMain) == 21 * kClock && c.now().data_misses == misses + 1);

    // Operations by address reach all, those on the first core's code do not touch the second's.
    c.go(Access::CleanAndDrop, kMain);
    CHECK(!c.at_once(Access::Load, kMain));
    c.go(Access::Fetch, kMain + 0x1000);
    c.core = 0;
    CHECK(!c.at_once(Access::Load, kMain));
    c.go(Access::Fetch, kMain + 0x1000);
    c.drop_code(0, kMain + 0x1000);
    CHECK(!c.at_once(Access::Fetch, kMain + 0x1000) && c.now().code_misses >= 1);
    c.core = 1;
    CHECK(c.at_once(Access::Fetch, kMain + 0x1000) && c.go(Access::Fetch, kMain + 0x1000) == 0);
    c.drop_code(1, std::nullopt);
    CHECK(!c.at_once(Access::Fetch, kMain + 0x1000) && c.go(Access::Fetch, kMain + 0x1000) > 0);

    // By set and way, as the kernel empties the first cache
    c.core = 2;
    c.store(kMain + 0x40);
    c.go(Access::Barrier, 0);
    CHECK(c.load(kMain + 0x40) == 0);
    for (std::uint32_t way = 0; way < 4; way++)
        c.go(Access::Way, way << 30 | 0x40, 4, 0, 2);
    CHECK(!c.at_once(Access::Load, kMain + 0x40) && c.load(kMain + 0x40) > 0);
}

// The level 2 cache and the memory are one for all: what the others write holds a core up, as programs of our own
// measured on a dev kit at 444 MHz.
TEST(arm_caches_others_write) {
    constexpr std::uint64_t kPicoseconds = 2250;
    constexpr std::uint64_t kTurn = 1000 * std::uint64_t{kClock};
    constexpr std::uint32_t kLines = 0x4'0000;  // bytes that the level 2 cache holds, and the first one does not
    struct Work {
        Access what;
        std::uint32_t from, bytes, memory;
        unsigned size;
    };
    constexpr Work kLoads{Access::Load, kMain, kLines, kKept, 4};
    constexpr Work kPlainStores{Access::Store, kMain + 0x10'0000, kLines, kPlain, 32};
    constexpr Work kLoadsFar{Access::Load, kMain + 0x80'0000, 0x20'0000, kKept, 32};
    constexpr Work kStores{Access::Store, kMain + 0x80'0000, kLines, kKept, 32};
    constexpr Work kStoresFar{Access::Store, kMain + 0x80'0000, 0x40'0000, kKept, 32};
    // How many clocks a line takes core 0 while so many others do the same thing again and again, each elsewhere.
    const auto clocks = [&](const Work& mine, const Work& theirs, unsigned others) {
        Caches c;
        c.set_shared(true);
        c.set_clock(kPicoseconds);
        std::array<std::uint64_t, 3> at{};
        std::array<std::uint32_t, 3> lines{};
        std::uint64_t began = 0;
        std::uint32_t before = 0;
        constexpr unsigned kTurns = 2400;  // the first half fills the caches
        for (unsigned turn = 1; turn <= kTurns; turn++) {
            for (unsigned n = 0; n <= others; n++) {
                const Work& w = n == 0 ? mine : theirs;
                c.core = n;
                c.at = at[n];
                while (c.at < turn * kTurn) {
                    const std::uint32_t line = lines[n]++ * ArmCaches::kLine % w.bytes;
                    c.go(w.what, w.from + n * 0x100'0000 + line, w.size, w.memory, 0, 6 * std::uint64_t{kClock});
                }
                at[n] = c.at;
            }
            c.reach(turn * kTurn * kPicoseconds / kClock);
            if (turn == kTurns / 2) {
                began = at[0];
                before = lines[0];
            }
        }
        return static_cast<double>(at[0] - began) / kClock / (lines[0] - before);
    };
    const double loads = clocks(kLoads, kStores, 0);
    CHECK(loads > 20 && loads < 30);
    CHECK(clocks(kLoads, kLoadsFar, 2) < loads * 1.3);  // what they read hardly matters
    CHECK(clocks(kLoads, kStores, 2) < loads * 1.1);    // nor what they write if it stays in the cache
    const double beside_one = clocks(kLoads, kStoresFar, 1);
    CHECK(beside_one > 75 && beside_one < 135);               // measured: 101 and 106
    CHECK(clocks(kLoads, kStoresFar, 2) < beside_one * 1.5);  // measured: no more than with one

    // What is not kept in the caches gets through between what one other core writes, and hardly between that of two.
    const double stores = clocks(kPlainStores, kStores, 0);
    CHECK(stores > 11 && stores < 18);
    const double stores_beside_one = clocks(kPlainStores, kStores, 1);
    CHECK(stores_beside_one > 26 && stores_beside_one < 38);  // measured: 31.5
    const double stores_beside_two = clocks(kPlainStores, kStores, 2);
    CHECK(stores_beside_two > 170 && stores_beside_two < 280);  // measured: 217
}

// 32 pages at once, 128 behind them. Of a large page one entry is enough.
TEST(arm_caches_translations) {
    const auto round = [](Caches& c, unsigned pages, std::uint32_t apart, std::uint32_t size) {
        std::uint64_t waited = 0;
        for (unsigned n = 0; n < pages; n++) {
            waited += c.go(Access::Load, kMain + n * apart + n * 0x20 % 0x1000, 4,
                           kKept | ArmCaches::kWalked | ArmCaches::kGlobal | size << ArmCaches::kPageShift);
        }
        return waited;
    };
    Caches c;
    round(c, 32, 0x1000, 0);
    CHECK(c.now().near_data_misses == 32 && c.now().table_walks == 32);
    CHECK(round(c, 32, 0x1000, 0) == 0 && c.now().near_data_misses == 32);
    c.drop_translations(0);
    CHECK(round(c, 32, 0x1000, 0) == 32 * 15 * kClock && c.now().table_walks == 64);
    round(c, 64, 0x1000, 0);
    const std::uint64_t walks = c.now().table_walks;
    CHECK(round(c, 64, 0x1000, 0) == 64 * 7 * kClock &&
          c.now().table_walks == walks);  // each has gone when its turn comes

    // One page goes, whichever address of it is named, and is looked up again although its line was found at once.
    c.reset();
    round(c, 8, 0x1000, 0);
    round(c, 8, 0x1000, 0);
    const std::uint64_t before_it = c.now().table_walks;
    c.drop_translations(0, {.page = kMain + 0x3FFC, .space = 5});  // these are of every space
    CHECK(!c.at_once(Access::Load, kMain + 0x3060) && c.at_once(Access::Load, kMain + 0x2040));
    CHECK(round(c, 8, 0x1000, 0) == 15 * kClock && c.now().table_walks == before_it + 1);
    c.drop_translations(1);
    c.drop_translations(0, {.page = {}, .space = 0});
    CHECK(round(c, 8, 0x1000, 0) == 0 && c.now().table_walks == before_it + 1);
    c.drop_translations(0);
    CHECK(round(c, 8, 0x1000, 0) == 8 * 15 * kClock && c.now().table_walks == before_it + 9);
    c.reset();
    const std::uint64_t before = c.now().near_data_misses;
    round(c, 64, 0x1000, 2);
    CHECK(round(c, 64, 0x1000, 2) == 0 && c.now().near_data_misses == before + 1);
}

// Branches: patterns that the console's cores learn, and those they do not.
TEST(arm_caches_branches) {
    constexpr std::uint32_t kLoop = 0x8000;
    constexpr std::uint32_t kIf = 0x8010;
    // One that is not taken once in `period` turns of a loop, and how many of 1000 turns are guessed wrongly
    const auto wrong = [](unsigned period) {
        ArmCaches c;
        std::uint64_t before = 0;
        for (unsigned n = 0; n < 5000; n++) {
            if (n == 4000)
                before = c.counts(0).mispredicted;
            c.branch(0, ArmBranch::If, kIf, kIf + 4, n % period ? kIf + 8 : kIf + 4);
            c.branch(0, ArmBranch::If, kIf + 8, kIf + 12, kLoop);
        }
        return c.counts(0).mispredicted - before;
    };
    for (unsigned period = 1; period < 9; period++)
        CHECK(wrong(period) == 0);
    CHECK(wrong(20) >= 50 && wrong(20) <= 150);

    ArmCaches c;
    CHECK(c.branch(0, ArmBranch::If, 0x100, 0x104, 0x104) == 0);  // not known, and not taken
    CHECK(c.branch(0, ArmBranch::Direct, 0x200, 0x204, 0x300) ==
          8 * kClock);  // where it goes is seen only when it is there
    CHECK(c.branch(0, ArmBranch::Direct, 0x200, 0x204, 0x300) == 0);
    for (const bool with_code : {false, true}) {  // it is told to forget
        if (with_code) {
            c.drop_code(0, std::nullopt);
        } else {
            c.drop_branches(0);
        }
        CHECK(c.branch(0, ArmBranch::Direct, 0x200, 0x204, 0x300) == 8 * kClock);
        CHECK(c.branch(0, ArmBranch::Direct, 0x200, 0x204, 0x300) == 0);
    }
    // Three in 16 bytes are more than it keeps.
    for (unsigned n = 0; n < 10; n++) {
        for (std::uint32_t at = 0x400; at < 0x40C; at += 4)
            CHECK(c.branch(0, ArmBranch::Direct, at, at + 4, 0x500) != 0);
    }
    // A return goes to where the last call came from, whoever called.
    c.branch(0, ArmBranch::Call, 0x600, 0x604, 0x700);
    c.branch(0, ArmBranch::Return, 0x710, 0x714, 0x604);
    c.branch(0, ArmBranch::Call, 0x640, 0x644, 0x700);
    CHECK(c.branch(0, ArmBranch::Return, 0x710, 0x714, 0x644) == 0);
    CHECK(c.branch(0, ArmBranch::Return, 0x710, 0x714, 0x900) == 11 * kClock);
    // One to a register's address is taken to go where it went last.
    c.branch(0, ArmBranch::Indirect, 0x800, 0x804, 0x900);
    CHECK(c.branch(0, ArmBranch::Indirect, 0x800, 0x804, 0x900) == 0 &&
          c.branch(0, ArmBranch::Indirect, 0x800, 0x804, 0xA00) == 11 * kClock);
    CHECK(c.counts(1).mispredicted == 0);
}

// What the preload engine asks for is in the level 2 cache then, once the memory has given it.
TEST(arm_caches_preloaded) {
    Caches c;
    c.set_shared(true);
    const unsigned memory = c.load(kMain);
    const unsigned shared = [&] {  // of a line that was thrown out of the first cache
        for (unsigned n = 1; n < 20; n++)
            c.load(kMain + n * 0x2000);
        return c.load(kMain);
    }();
    CHECK(shared < memory / 3);
    const std::uint64_t before = c.now().data_misses;
    const std::uint64_t from = c.at;
    c.preload(0, (kMain + 0x10'0000) / 32, c.at);
    CHECK(c.now().data_misses == before && !c.at_once(Access::Load, kMain + 0x10'0000));
    c.at += 100'000;
    CHECK(c.load(kMain + 0x10'0000) == shared && c.now().data_misses == before + 1);
    // Wanted at once it is still on its way, and comes no sooner than by itself.
    c.preload(0, (kMain + 0x20'0000) / 32, c.at);
    const unsigned at_once = c.load(kMain + 0x20'0000);
    CHECK(at_once > memory * 9 / 10 && at_once < memory * 12 / 10);
    // Of no use without that cache.
    c.set_shared(false);
    c.preload(0, (kMain + 0x30'0000) / 32, c.at);
    c.at += 100'000;
    CHECK(c.load(kMain + 0x30'0000) > memory * 9 / 10 && c.at > from);
}

// What no cache keeps comes in pieces of 8 bytes, four at a time, and what
// one instruction loads beyond 32 bytes comes with them.
TEST(arm_caches_plain_memory) {
    Caches c;
    // `count` instructions, one right after the other, that load so many words each
    const auto loads = [](Caches& from, std::uint32_t at, unsigned count, unsigned words) {
        from.at += 100'000;
        const std::uint64_t begin = from.at;
        for (unsigned n = 0; n < count; n++) {
            for (unsigned w = 0; w < words; w++, at += 4)
                from.go(Access::Load, at, 4, kPlain, 0, 0);
            from.at += kClock;
        }
        return static_cast<unsigned>(from.at - begin);
    };
    const unsigned one = loads(c, kMain, 1, 1);  // about 245 ns at 333 MHz
    CHECK(one > 75 * kClock && one < 90 * kClock);
    CHECK(loads(c, kMain + 0x1000, 1, 2) == one);
    CHECK(loads(c, kMain + 0x2000, 1, 8) < one * 12 / 10 && loads(c, kMain + 0x3000, 1, 16) < one * 12 / 10);
    const unsigned many = loads(c, kMain + 0x4000, 16, 8);  // each is as many as can be on their way
    CHECK(many > one * 14 && many < one * 18);
    CHECK(loads(c, kMain + 0x5000, 8, 16) < many * 6 / 10);
    CHECK(loads(c, 0x2000'0000, 16, 8) > many * 11 / 10);

    // Writing between loads from the same memory takes longer than between loads from the other one.
    const auto copies = [&c](std::uint32_t from, std::uint32_t to) {
        c.at += 100'000;
        const std::uint64_t begin = c.at;
        for (std::uint32_t n = 0; n < 0x2000; n += 32) {
            c.go(Access::Load, from + n, 32, kPlain, 0, 0);
            c.go(Access::Store, to + n, 32, kPlain, 0, kClock);
        }
        return c.at - begin;
    };
    CHECK(copies(kMain + 0x1'0000, kMain + 0x2'0000) > copies(kMain + 0x1'0000, 0x2000'0000) + 256 * 5 * kClock);
}

// Thumb's preloads reach the caches as ARM's do.
TEST(arm_caches_thumb_preloads) {
    struct Clock : Device {
        std::function<void()> on_read;
        const char* name() const override { return "clock"; }
        std::uint32_t read(Addr /*offset*/, unsigned /*size*/) override {
            on_read();
            return 0;
        }
        void write(Addr offset, unsigned /*size*/, std::uint32_t /*value*/) override {
            throw UnmappedOffset(name(), offset);
        }
        void reset() override {}
    };
    const auto run = [](std::uint32_t hint) {
        constexpr std::uint32_t kSize = 0x20'0000;
        constexpr std::uint32_t kTables = 0x4000;
        Bus bus;
        Diagnostics diag;
        const auto ram = std::make_shared<Ram>(kSize);
        const auto clock = std::make_shared<Clock>();
        bus.map_ram(0, ram, 0, kSize, "ram");
        bus.map_device(0xE000'0000, 0x100, clock);
        ArmCaches caches;
        ArmCore core(0, bus, diag);
        core.map_ram(0, ram->bytes().data(), kSize);
        const auto put = [&](std::uint32_t at, std::initializer_list<std::uint32_t> words) {
            for (const std::uint32_t w : words) {
                CHECK(bus.write(at, 4, w));
                at += 4;
            }
        };
        put(kTables, {0x0001'1C0E, 0x0011'1C0E});  // sections, kept in the caches
        put(kTables + 0xE00 * 4, {0xE000'0C06});   // a device
        put(0, {0xE3A0'0901u /* mov r0, #0x4000 */, 0xEE02'0F10u /* TTBR0 */, 0xE3E0'0000u /* mvn r0, #0 */,
                0xEE03'0F10u /* DACR */, 0xEE11'0F10u /* mrc SCTLR */, 0xE380'0B06u /* orr r0, #0x1800 */,
                0xE380'0005u /* orr r0, #5 */, 0xEE01'0F10u, 0xF57F'F06Fu /* isb */,
                0xE3A0'120Eu /* mov r1, #0xE0000000 */, 0xE3A0'6000u /* mov r6, #0 */, 0xFA00'0034u /* blx 0x104 */});
        put(0x104, {0x1280'F44Fu /* mov.w r2, #0x100000 */, 0x3300'F502u /* add.w r3, r2, #0x20000 */,
                    0x4B20'F852u /* 10C: ldr.w r4, [r2], #32 */, hint, 0x429A'1936u /* adds r6, r6, r4; cmp r2, r3 */,
                    0xF3BF'D3F8u /* bcc 0x10C; dmb */, 0x780D'8F5Fu /* ldrb r5, [r1] */, 0x0000'E7F0u /* b 0x104 */});
        std::vector<std::uint64_t> when;
        clock->on_read = [&] { when.push_back(core.clocks()); };
        core.set_cost(&arm_work_hinted, 50);
        core.set_caches(&caches);
        while (when.size() < 3 && !diag.stopped())
            core.run(1'000'000);
        if (diag.stopped())
            throw TestFailure("the program stopped: " + diag.report().detail);
        return when[2] - when[1];
    };
    const std::uint64_t without = run(0x8000'F3AF /* nop.w */);
    const std::uint64_t with = run(0xF0C0'F892 /* pld [r2, #192] */);
    CHECK(with < without * 6 / 10);
    CHECK(run(0xF0C0'F8B2 /* pldw [r2, #192] */) < without * 6 / 10);
}

// A core with an MMU, caches and a program that reads and writes more than they hold. What it computes is the
// same as without them, it takes longer, and what comes when does not depend on how long the runs are.
TEST(arm_caches_on_a_core) {
    struct Clock : Device {
        std::function<void()> on_read;
        const char* name() const override { return "clock"; }
        std::uint32_t read(Addr /*offset*/, unsigned /*size*/) override {
            on_read();
            return 0;
        }
        void write(Addr offset, unsigned /*size*/, std::uint32_t /*value*/) override {
            throw UnmappedOffset(name(), offset);
        }
        void reset() override {}
    };
    struct Seen {
        std::vector<std::uint64_t> when, instructions;
        std::vector<std::uint32_t> values, misses;
        ArmCaches::Counts counts;
    };
    const auto run = [](bool with, std::uint64_t (*length)(std::uint32_t&), std::uint32_t state) {
        constexpr std::uint32_t kSize = 0x20'0000;
        constexpr std::uint32_t kTables = 0x4000;
        Bus bus;
        Diagnostics diag;
        const auto ram = std::make_shared<Ram>(kSize);
        const auto clock = std::make_shared<Clock>();
        bus.map_ram(0, ram, 0, kSize, "ram");
        bus.map_device(0xE000'0000, 0x100, clock);
        ArmCaches caches;
        ArmCore core(0, bus, diag);
        core.map_ram(0, ram->bytes().data(), kSize);
        const auto put = [&](std::uint32_t at, std::initializer_list<std::uint32_t> words) {
            for (const std::uint32_t w : words) {
                CHECK(bus.write(at, 4, w));
                at += 4;
            }
        };
        put(kTables, {0x0001'1C0E, 0x0011'1C0E});  // sections, kept in both caches
        put(kTables + 0xE00 * 4, {0xE000'0C06});   // a device
        put(0, {0xE3A0'0901u /* mov r0, #0x4000 */, 0xEE02'0F10u /* TTBR0 */, 0xE3E0'0000u /* mvn r0, #0 */,
                0xEE03'0F10u /* DACR */, 0xEE11'0F10u /* mrc SCTLR */, 0xE380'0B06u /* orr r0, #0x1800 */,
                0xE380'0005u /* orr r0, #5 */, 0xEE01'0F10u, 0xF57F'F06Fu /* isb */,
                0xE3A0'120Eu /* mov r1, #0xE0000000 */, 0xE3A0'6000u /* mov r6, #0 */,
                // Event counter 0 counts what the data cache does not have.
                0xE3A0'0000u /* mov r0, #0 */, 0xEE09'0FBCu /* PMSELR */, 0xE3A0'0003u /* mov r0, #3 */,
                0xEE09'0F3Du /* PMXEVTYPER */, 0xE3A0'0001u /* mov r0, #1 */, 0xEE09'0F3Cu /* PMCNTENSET */,
                0xEE09'0F1Cu /* PMCR */, 0xEA00'002Du /* b 0x104 */});
        put(0x104,
            {0xE3A0'2601u /* mov r2, #0x100000 */, 0xE282'3802u /* add r3, r2, #0x20000 */,
             0xE492'4020u /* 10C: ldr r4, [r2], #32 */, 0xE086'6004u /* add r6, r6, r4 */,
             0xE286'6001u /* add r6, r6, #1 */, 0xE502'6010u /* str r6, [r2, #-16] */, 0xE312'0060u /* tst r2, #0x60 */,
             0x0286'6003u /* addeq r6, r6, #3 */, 0xE152'0003u /* cmp r2, r3 */, 0x3AFF'FFF7u /* blo 0x10C */,
             0xF57F'F05Fu /* dmb */, 0xEE19'8F5Du /* mrc r8, PMXEVCNTR */, 0xE5D1'5000u /* ldrb r5, [r1] */,
             0xEAFF'FFF1u /* b 0x104 */});
        Seen seen;
        clock->on_read = [&] {
            seen.when.push_back(core.clocks());
            seen.instructions.push_back(core.instructions());
            seen.values.push_back(core.reg(6));
            seen.misses.push_back(core.reg(8));
        };
        core.set_cost(with ? &arm_work_hinted : &arm_work, 50);
        if (with) {
            caches.set_shared(true);
            core.set_caches(&caches);
        }
        while (seen.when.size() < 6 && !diag.stopped())
            core.run(length(state));
        if (diag.stopped())
            throw TestFailure("the program stopped: " + diag.report().detail);
        seen.counts = caches.counts(0);
        seen.misses.resize(6);
        seen.when.resize(6);
        seen.instructions.resize(6);
        seen.values.resize(6);
        return seen;
    };
    const auto whole = [](std::uint32_t&) -> std::uint64_t { return 1'000'000; };
    const Seen with = run(true, whole, 0);
    const Seen without = run(false, whole, 0);
    CHECK(with.values == without.values && with.instructions == without.instructions);
    const std::uint64_t took = with.when[5] - with.when[4];
    const std::uint64_t bare = without.when[5] - without.when[4];
    // 4096 lines, of which few are still in the first cache and nearly all in the second
    CHECK(took > bare + 4096 * 5 && took < bare + 4096 * 30);
    CHECK(with.when[1] - with.when[0] < took * 2 && with.when[0] > took + 4096 * 10 &&
          with.counts.data_misses > 6 * 3000 && with.counts.mispredicted < 100 && with.counts.evictions > 6 * 2000);
    CHECK(without.misses[5] == 0 && with.misses[5] > 6 * 3000 && with.misses[5] <= with.counts.data_misses);
    CHECK(run(
              true, [](std::uint32_t& s) -> std::uint64_t { return (s = s * 1'103'515'245 + 12'345) >> 16 & 255; }, 1)
              .when == with.when);
    CHECK(run(true, [](std::uint32_t&) -> std::uint64_t { return 1; }, 0).when == with.when);
}

// What the caches cost is learnt in one run, and another one without them then takes nearly as long: also when the
// program is somewhere else, and after a way through a file.
TEST(arm_waits_learnt) {
    const auto rounds = [](ArmCaches* caches, ArmWaits* waits, Addr at, std::uint64_t instructions,
                           std::uint64_t without = 0) {  // so many of them are done before it has the caches
        constexpr std::uint32_t kSize = 0x80'0000;
        Bus bus;
        Diagnostics diag;
        const auto ram = std::make_shared<Ram>(kSize);
        bus.map_ram(0, ram, 0, kSize, "ram");
        ArmCore core(0, bus, diag);
        core.map_ram(0, ram->bytes().data(), kSize);
        const auto put = [&](Addr to, std::initializer_list<std::uint32_t> words) {
            for (const std::uint32_t w : words) {
                CHECK(bus.write(to, 4, w));
                to += 4;
            }
        };
        for (std::uint32_t n = 0; n < 8; n++)
            put(0x4000 + 4 * n, {n << 20 | 0x1'1C0E});  // sections, kept in both caches
        put(0, {0xE3A0'0901u /* mov r0, #0x4000 */, 0xEE02'0F10u /* TTBR0 */, 0xE3E0'0000u /* mvn r0, #0 */,
                0xEE03'0F10u /* DACR */, 0xEE11'0F10u /* mrc SCTLR */, 0xE380'0B06u /* orr r0, #0x1800 */,
                0xE380'0005u /* orr r0, #5 */, 0xEE01'0F10u, 0xF57F'F06Fu /* isb */,
                0xEA00'0000u | ((at - 0x24 - 8) >> 2 & 0xFF'FFFF) /* b at */});
        put(at, {0xE3A0'2601u /* mov r2, #0x100000 */, 0xE282'3601u /* add r3, r2, #0x100000 */,
                 0xE492'4020u /* ldr r4, [r2], #32 */, 0xE086'6004u /* add r6, r6, r4 */, 0xE152'0003u /* cmp r2, r3 */,
                 0x3AFF'FFFBu /* blo the ldr */, 0xE3A0'5A01u /* mov r5, #0x1000 */, 0xE255'5001u /* subs r5, #1 */,
                 0x1AFF'FFFDu /* bne the subs */, 0xEAFF'FFF5u /* b at */});
        core.set_cost(&arm_cost, 50);
        while (core.instructions() < without)
            core.run(10'000);
        const std::uint64_t before = core.clocks();
        instructions += without;
        core.set_cost(caches ? &arm_work_hinted : &arm_cost, 50);
        if (caches)
            caches->set_shared(true);
        core.set_caches(caches);
        core.set_waits(waits);
        while (core.instructions() < instructions)
            core.run(10'000);
        CHECK(!diag.stopped());
        core.set_caches(nullptr);
        return core.clocks() - before;
    };
    constexpr std::uint64_t kLong = 3'000'000;
    const auto near = [](std::uint64_t a, std::uint64_t b) { return a * 100 > b * 97 && a * 100 < b * 103; };
    ArmCaches caches;
    ArmCaches others;
    ArmWaits learnt;
    const std::uint64_t plain = rounds(nullptr, nullptr, 0x100, kLong);
    const std::uint64_t slow = rounds(&caches, &learnt, 0x100, kLong);
    CHECK(slow == rounds(&others, nullptr, 0x100, kLong));  // to learn takes no time
    ArmCaches late;
    CHECK(near(rounds(&late, nullptr, 0x100, kLong, kLong / 2), slow));  // had while it runs
    CHECK(learnt.size() == 0);
    learnt.learn();
    const ArmWaits::Mean all = learnt.all(true);
    CHECK(slow > plain * 5 / 4 && learnt.size() > 10 && near(all.ran, kLong) && !learnt.all(false).ran);
    CHECK(near(rounds(nullptr, &learnt, 0x100, kLong), slow) && near(rounds(nullptr, &learnt, 0x50'0980, kLong), slow));

    const std::filesystem::path file = scratch_dir("arm_waits") / "waits";
    learnt.save(file);
    ArmWaits read;
    read.load(file);
    CHECK(near(rounds(nullptr, &read, 0x100, kLong), slow));  // what ran a few times only is not in it
    std::filesystem::resize_file(file, std::filesystem::file_size(file) - 1);
    CHECK(throws<std::runtime_error>([&] { read.load(file); }));
    CHECK(read.size() > 5 && throws<std::runtime_error>([&] { read.load(file / "none"); }));

    // One that nobody has seen waits like the mean of its kind.
    ArmWaits few;
    const std::array<std::uint8_t, 4096> page{};
    ArmInstruction one{0xE1A0'0000, ArmCode::Arm, 0x1000, true, page.data()};
    CHECK(few.share(one) == 0);
    ArmWaits::Block& block = few.begin();
    few.add(one);
    block = {.runs = 1000, .waited = 2500};
    few.learn();
    unsigned here = 0;
    unsigned elsewhere = 0;
    for (std::uint32_t n = 0; n < 512; n += 2) {
        one.address = 0x1000 + n;
        one.code = 0xE1A0'0000;
        one.page = nullptr;
        elsewhere += few.share(one);
        one.privileged = false;
        CHECK(few.share(one) == 0);
        one.privileged = true;
    }
    CHECK(elsewhere == 640);  // 2.5 each
    one = {0xE1A0'0000, ArmCode::Arm, 0x1000, true, page.data()};
    here = few.share(one);
    CHECK(here == 2 || here == 3);
}

// What moves with a program is no part of an instruction's key; what it does is.
TEST(arm_waits_keys) {
    std::array<std::uint8_t, 4096> page{};
    const auto thumb = [&](std::initializer_list<std::uint16_t> halves, std::uint32_t at) {
        page = {};
        std::uint32_t to = at % 4096;
        for (const std::uint16_t h : halves) {
            page[to++] = static_cast<std::uint8_t>(h);
            page[to++] = static_cast<std::uint8_t>(h >> 8);
        }
        const std::uint16_t first = *halves.begin();
        const bool wide = first >= 0xE800;
        return ArmWaits::key({wide ? std::uint32_t{first} << 16 | halves.begin()[1] : first,
                              wide ? ArmCode::Thumb32 : ArmCode::Thumb16, at, false, page.data()});
    };
    // movw r0, #0x1234; movt r0, #0x8104; bl; ldr r1, [r0]
    const std::uint64_t it = thumb({0xF241, 0x2034, 0xF2C8, 0x1004, 0xF000, 0xF810, 0x6801}, 0x81041100);
    CHECK(it == thumb({0xF645, 0x70CC, 0xF2C8, 0x2017, 0xF7FF, 0xFE00, 0x6801}, 0x81234562));
    CHECK(it != thumb({0xF645, 0x71CC, 0xF2C8, 0x2017, 0xF7FF, 0xFE00, 0x6801}, 0x81234562));  // another register
    CHECK(it != thumb({0xF241, 0x2034, 0xF2C8, 0x1004, 0xF000, 0xF810, 0x6841}, 0x81041100));  // another word loaded
    CHECK(thumb({0x6801}, 0x81041FFE) == thumb({0x6801}, 0x80000FFE));  // nothing is looked at beyond the page
}

// A core that goes takes its caches from the translator, which would still clear what they keep for it when it ends.
TEST(arm_caches_outlived) {
    Bus bus;
    Diagnostics diag;
    const auto ram = std::make_shared<Ram>(0x1000);
    bus.map_ram(0, ram, 0, 0x1000, "ram");
    ArmCaches caches;
    {
        ArmCore first(0, bus, diag);
        ArmCore second(1, bus, diag, &first);
        first.map_ram(0, ram->bytes().data(), 0x1000);
        first.set_caches(&caches);
        for (ArmCore* const core : {&first, &second})
            core->run(1000);
        for (unsigned n = 0; n < 2; n++)
            caches.seen(n, Access::Load)[7] = 0x1234 + n;
    }
    CHECK(caches.seen(0, Access::Load)[7] == 0x1234 && caches.seen(1, Access::Load)[7] == 0x1235);
}

// Which translations an instruction takes from the TLBs, of its own core or of both.
TEST(arm_caches_pages_that_go) {
    struct Case {
        std::uint32_t operation;  // with r3
        std::uint32_t r3;
        unsigned own, other;  // pages looked up again, of these: the code's, one of every space, one of space 0
    };
    constexpr std::uint32_t kAll = 0xEE08'3F17;
    constexpr std::uint32_t kPage = 0xEE08'3F37;
    constexpr std::uint32_t kSpace = 0xEE08'3F57;
    constexpr std::uint32_t kPageOfAll = 0xEE08'3F77;
    constexpr std::uint32_t kEverywhere = 0xEE08'3F13 ^ kAll;
    for (const Case& c : std::initializer_list<Case>{{kAll, 0, 3, 0},
                                                     {kAll ^ kEverywhere, 0, 3, 3},
                                                     {kPage, 0x10'0000, 1, 0},
                                                     {kPage, 0x1F'F007, 1, 0},
                                                     {kPage ^ kEverywhere, 0x10'0000, 1, 1},
                                                     {kPage, 0x20'0000, 1, 0},
                                                     {kPage, 0x20'0007, 0, 0},
                                                     {kPage, 0x30'0000, 0, 0},
                                                     {kPageOfAll, 0x20'0007, 1, 0},
                                                     {kPageOfAll ^ kEverywhere, 0x20'0007, 1, 1},
                                                     {kSpace, 0, 1, 0},
                                                     {kSpace, 7, 0, 0},
                                                     {kSpace ^ kEverywhere, 0, 1, 1}}) {
        constexpr std::uint32_t kSize = 0x20'0000;
        constexpr std::uint32_t kTables = 0x4000;
        constexpr std::array<std::uint32_t, 17> kProgram = {
            0xE3A0'0901,  // mov r0, #0x4000
            0xEE02'0F10,  // TTBR0
            0xE3E0'0000,  // mvn r0, #0
            0xEE03'0F10,  // DACR
            0xEE11'0F10,  // mrc SCTLR
            0xE380'0B06,  // orr r0, #0x1800
            0xE380'0005,  // orr r0, #5
            0xEE01'0F10,  // mcr SCTLR
            0xF57F'F06F,  // isb
            0xE3A0'1601,  // mov r1, #0x100000
            0xE3A0'2602,  // mov r2, #0x200000
            0xE591'4000,  // ldr r4, [r1]
            0xE592'4000,  // ldr r4, [r2]
            0,            // the operation
            0xE591'4000,  // ldr r4, [r1]
            0xE592'4000,  // ldr r4, [r2]
            0xEAFF'FFFE,  // b .
        };
        constexpr std::uint32_t kOperation = 13 * 4;
        constexpr std::uint32_t kEnd = 16 * 4;
        Bus bus;
        Diagnostics diag;
        const auto ram = std::make_shared<Ram>(kSize);
        bus.map_ram(0, ram, 0, kSize, "ram");
        const auto put = [&](std::uint32_t at, std::uint32_t word) { CHECK(bus.write(at, 4, word)); };
        for (std::uint32_t n = 0; n < kProgram.size(); n++)
            put(4 * n, kProgram[n]);
        put(kOperation, c.operation);
        put(kTables, 0x0001'1C0E);
        put(kTables + 4, 0x0011'1C0E);
        put(kTables + 8, 0x0013'1C0E);  // the same memory, for one space
        ArmCaches caches;
        ArmCore one(0, bus, diag);
        ArmCore two(1, bus, diag);
        one.on_shared_maintenance = [&](const ArmMaintenance& m) { two.apply(m); };
        const auto run_to = [&](ArmCore& core, std::uint32_t at) {
            while (core.pc() != at && !diag.stopped())
                core.run(1);
        };
        for (ArmCore* const core : {&one, &two}) {
            core->map_ram(0, ram->bytes().data(), kSize);
            core->set_cost(&arm_work_hinted, 50);
            core->set_caches(&caches);
            run_to(*core, kOperation);
        }
        const auto walks = [&](unsigned n) { return caches.counts(n).table_walks; };
        CHECK(walks(0) == 3 && walks(1) == 3);
        one.set_reg(3, c.r3);
        run_to(one, kEnd);
        two.set_reg(15, kOperation + 4);
        run_to(two, kEnd);
        if (diag.stopped() || walks(0) != 3 + c.own || walks(1) != 3 + c.other)
            throw TestFailure(std::format("{:08X} of {:X}: {} and {}", c.operation, c.r3, walks(0) - 3, walks(1) - 3));
    }
}

// The controller tells whoever has the cache, and its counters count what that one does.
TEST(arm_caches_controller) {
    std::string told;
    std::uint64_t reads = 5;
    Pl310 l2;
    l2.on_control = [&](bool on) { told += on ? "on " : "off "; };
    l2.on_clean_ways = [&](std::uint32_t ways) { told += "clean ways " + std::to_string(ways) + " "; };
    l2.on_drop_ways = [&](std::uint32_t ways) { told += "ways " + std::to_string(ways) + " "; };
    l2.on_drop_line = [&](std::uint32_t line) { told += "line " + std::to_string(line) + " "; };
    l2.on_clean_line = [&](std::uint32_t line) { told += "clean " + std::to_string(line) + " "; };
    l2.on_drop_entry = [&](unsigned set, unsigned way) { told += std::format("drop {}:{} ", set, way); };
    l2.on_clean_entry = [&](unsigned set, unsigned way) { told += std::format("clean {}:{} ", set, way); };
    l2.count = [&](unsigned event) { return event == 3 ? reads : 0; };
    l2.write(0x77C, 4, 0xFFFF);
    l2.write(0x100, 4, 1);
    l2.write(0x770, 4, 0x40);
    l2.write(0x7B0, 4, 0x60);
    l2.write(0x7FC, 4, 3);
    l2.write(0x7F0, 4, 0x80);
    CHECK(told == "ways 65535 on line 64 clean 96 clean ways 3 ways 3 clean 128 line 128 ");
    told.clear();
    l2.write(0x7BC, 4, 5);
    l2.write(0x7B8, 4, 0xF001'FFE0);  // the last way and the last of 4096 sets
    l2.write(0x7F8, 4, 0x3000'0040);
    CHECK(told == "clean ways 5 clean 4095:15 clean 2:3 drop 2:3 ");
    l2.write(0x208, 4, 3 << 2);
    l2.write(0x200, 4, 3);
    reads += 7;
    CHECK(l2.read(0x210, 4) == 7 && l2.read(0x20C, 4) == 0);
    l2.write(0x200, 4, 0);
    reads += 100;
    CHECK(l2.read(0x210, 4) == 7);
    l2.write(0x200, 4, 1);
    reads += 2;
    CHECK(l2.read(0x210, 4) == 9);
    l2.reset();
    CHECK(told.ends_with("off "));

    // The performance monitor of a core counts what the caches say.
    ArmCounts counts;
    const std::pair<unsigned, std::uint64_t ArmCounts::*> events[] = {
        {0x01, &ArmCounts::code_misses},      {0x02, &ArmCounts::near_code_misses}, {0x03, &ArmCounts::data_misses},
        {0x05, &ArmCounts::near_data_misses}, {0x10, &ArmCounts::mispredicted},     {0x50, &ArmCounts::asked_others},
        {0x51, &ArmCounts::others_had},       {0x60, &ArmCounts::code_waits},       {0x61, &ArmCounts::load_waits},
        {0x65, &ArmCounts::evictions},        {0x81, &ArmCounts::store_waits}};
    for (const auto& [event, member] : events) {
        ArmMonitor monitor;
        counts.*member += 9;
        monitor.write(0xD1, event, counts);
        monitor.write(0xC1, 1, counts);
        monitor.write(0xC0, 1, counts);
        counts.asked_others += 100;  // so that there are as many as were answered
        const std::uint32_t before = monitor.read(0xD2, counts);
        counts.*member += 5;
        CHECK(monitor.read(0xD2, counts) - before == 5);
    }

    VitaMachine plain;
    VitaMachine timed;
    timed.time_arm_caches();
    CHECK(!plain.arm_caches() && timed.arm_caches());
    timed.pl310().write(0x208, 4, 3 << 2);
    timed.pl310().write(0x200, 4, 1);
    CHECK(timed.pl310().read(0x210, 4) == 0);
}

}  // namespace

}  // namespace vitaemu
