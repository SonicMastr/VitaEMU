// What a program forgets to clean or to drop, found by ArmCacheCheck: with ArmCaches alone, and by a core that runs.
//
#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <source_location>
#include <string>
#include <utility>
#include <vector>

#include "core/bus.h"
#include "core/diagnostics.h"
#include "cpu/arm/arm_cache_check.h"
#include "cpu/arm/arm_caches.h"
#include "cpu/arm/arm_core.h"
#include "cpu/arm/arm_cost.h"
#include "test_util.h"

namespace vitaemu {

namespace {

using Access = ArmCaches::Access;
using What = ArmCacheCheck::What;
constexpr std::uint32_t kKept =
    ArmCaches::kInner | ArmCaches::kOuter | ArmCaches::kNormal | ArmCaches::kDataOn | ArmCaches::kFetchOn;
constexpr std::uint32_t kPlain = ArmCaches::kNormal | ArmCaches::kDataOn | ArmCaches::kFetchOn;  // not kept in a cache
constexpr std::uint32_t kMain = 0x4000'0000, kSize = 0x10'0000, kLine = ArmCaches::kLine;

// Cores that load, store and run, and devices at the same memory.
struct Memory : BlockObserver {
    Bus bus;
    ArmCaches caches;
    ArmCacheCheck check{bus};
    std::vector<ArmCacheCheck::Report> found;
    std::uint64_t at = 0;

    explicit Memory(bool shared = true) {
        bus.map_ram(kMain, std::make_shared<Ram>(kSize), 0, kSize, "ram");
        bus.set_block_observer(this);
        check.on_report = [this](const ArmCacheCheck::Report& r) { found.push_back(r); };
        caches.set_check(&check);
        caches.set_shared(shared);
    }
    void on_block(Addr addr, std::size_t size, bool write, Via via, const std::source_location& who) override {
        caches.past_the_caches(addr, size, write, via, {who.file_name(), 0, 0});
    }
    void touch(unsigned core, Access what, std::uint32_t address, std::uint32_t memory = kKept,
               std::uint32_t slack = 0) {
        ArmCaches::Touch t;
        t.address = t.physical = address;
        t.what = what;
        t.size = 4;
        t.memory = memory;
        t.slack = slack;
        t.at = at += 10'000;
        t.tag = ArmCaches::tag(address, 0);
        t.pc = 0x100 * (core + 1);
        caches.touch(core, t);
    }
    void store(unsigned core, std::uint32_t address, std::uint32_t value, std::uint32_t memory = kKept) {
        touch(core, Access::Store, address, memory);
        bus.write(address, 4, value);
    }
    void load(unsigned core, std::uint32_t address, std::uint32_t memory = kKept) {
        touch(core, Access::Load, address, memory);
    }
    void device_writes(std::uint32_t address, std::uint8_t value, std::size_t size = 4) {
        CHECK(bus.write_block(address, Bytes(size, value)));
    }
    void device_reads(std::uint32_t address, std::size_t size = 4) const {
        Bytes out(size);
        CHECK(bus.read_block(address, out));
    }
    void clean(unsigned core, std::uint32_t address) {
        touch(core, Access::Clean, address);
        caches.clean_shared_line(address);
    }
    void drop(unsigned core, std::uint32_t address) {
        touch(core, Access::Drop, address);
        caches.drop_shared_line(address);
    }
    bool one(What what, std::uint32_t first, unsigned size) const {
        return found.size() == 1 && found[0].what == what && found[0].first == first && found[0].size == size;
    }
};

// A device reads what only the caches have, and a core what was there before a device wrote.
TEST(arm_cache_check_devices) {
    for (const bool shared : {true, false}) {
        Memory m(shared);
        m.store(1, kMain + 8, 0x1122'3344);
        m.touch(1, Access::Barrier, 0);
        m.device_reads(kMain, 64);
        CHECK(m.one(What::NotCleaned, kMain + 8, 4));
        CHECK(m.found[0].writer == ArmCacheCheck::Who({}, 1, 0x200) &&
              m.found[0].text() ==
                  "tests_arm_cache_check reads 0x40000008 (4 bytes) from the memory, but what core 1 at pc 0x00000200 "
                  "wrote "
                  "there is still in the caches");
        m.device_reads(kMain, 64);
        CHECK(m.found.size() == 1);  // that is known

        m.store(1, kMain + 8, 0x5566'7788);
        m.clean(1, kMain);
        m.device_reads(kMain, 64);
        CHECK(m.found.size() == 1);

        m.load(2, kMain + 0x1000);
        m.device_writes(kMain + 0x1000, 0xAA);
        m.load(2, kMain + 0x1000);
        CHECK(m.found.size() == 2 && m.found[1].what == What::NotDropped && m.found[1].reader.pc == 0x300);
        m.device_writes(kMain + 0x1000, 0xBB);
        m.drop(2, kMain + 0x1000);
        m.load(2, kMain + 0x1000);
        CHECK(m.found.size() == 2);
    }
    // The level 2 cache is one to clean and to drop by itself.
    Memory m;
    m.store(0, kMain, 1);
    m.touch(0, Access::Clean, kMain);
    m.device_reads(kMain);
    CHECK(m.one(What::NotCleaned, kMain, 1));
    m.found.clear();
    m.load(0, kMain + 0x40);
    m.device_writes(kMain + 0x40, 7);
    m.touch(0, Access::Drop, kMain + 0x40);
    m.load(0, kMain + 0x40);
    CHECK(m.one(What::NotDropped, kMain + 0x40, 4));
    // By way it is all of them.
    m.found.clear();
    m.store(0, kMain + 0x80, 5);
    m.touch(0, Access::Clean, kMain + 0x80);
    m.caches.clean_shared(0xFFFF);
    m.device_reads(kMain + 0x80);
    CHECK(m.found.empty());
}

// Memory that only the first caches keep: what goes back from there goes past the level 2 cache, however it goes.
TEST(arm_cache_check_first_cache_alone) {
    constexpr std::uint32_t kFirst = kKept & ~ArmCaches::kOuter;
    for (unsigned how = 0; how < 3; how++) {
        Memory m;
        m.store(0, kMain, 0x1122'3344, kFirst);
        m.load(0, kMain + 0x40, kFirst);
        m.store(0, kMain + 0x40, 0x5566'7788, kFirst);
        m.touch(0, Access::Barrier, 0);
        for (const std::uint32_t line : {kMain, kMain + 0x40}) {
            switch (how) {
            case 0: m.touch(0, Access::Clean, line); break;
            case 1: m.touch(0, Access::Way, line % 0x2000, kFirst, 1); break;
            default:
                for (unsigned n = 1; n <= 64; n++)  // until it has to go for others
                    m.load(0, line + n * 0x2000, kFirst);
                break;
            }
        }
        if (how == 1) {  // the other ways too
            for (std::uint32_t way = 1; way < 4; way++) {
                for (const std::uint32_t set : {0x00u, 0x40u})
                    m.touch(0, Access::Way, way << 30 | set, kFirst, 1);
            }
        }
        m.device_reads(kMain, 0x60);
        CHECK(m.found.empty());
    }
}

// Lines that are dropped before they were cleaned, or cleaned over what a device has written.
TEST(arm_cache_check_lost) {
    Memory m;
    m.store(0, kMain, 0x0101'0101);
    m.drop(0, kMain);
    m.load(0, kMain);
    CHECK(m.one(What::Lost, kMain, 4));
    m.load(0, kMain);
    CHECK(m.found.size() == 1);

    m.found.clear();
    m.load(0, kMain + 0x100);
    m.store(0, kMain + 0x100, 0x0202'0202);
    m.device_writes(kMain + 0x110, 3, 8);
    CHECK(m.found.empty());
    m.clean(0, kMain + 0x100);
    CHECK(m.one(What::WrittenOver, kMain + 0x110, 8) && m.found[0].reader.device.empty());

    // Two that write past the caches and never through them have nothing to forget.
    m.found.clear();
    m.store(0, kMain + 0x200, 9, kPlain);
    m.device_reads(kMain + 0x200);
    m.device_writes(kMain + 0x200, 4);
    m.load(0, kMain + 0x200, kPlain);
    CHECK(m.found.empty());
    // One that has the same memory both ways does.
    m.store(0, kMain + 0x200, 10);
    m.load(0, kMain + 0x200, kPlain);
    CHECK(m.one(What::NotCleaned, kMain + 0x200, 4));
}

// Code is to be cleaned out of the data cache and dropped from the code cache, on each core that has it.
TEST(arm_cache_check_code) {
    for (const bool cleans : {false, true}) {
        for (const bool drops : {false, true}) {
            Memory m;
            m.touch(0, Access::Fetch, kMain);
            m.store(0, kMain + 4, 0xE1A0'0000);
            if (cleans)
                m.touch(0, Access::Clean, kMain);
            if (drops)
                m.caches.drop_code(0, kMain);
            m.touch(0, Access::Fetch, kMain);
            CHECK(m.found.size() == (cleans && drops ? 0u : 1u));
            CHECK(m.found.empty() || m.found[0].what == What::OldCode);
        }
    }
}

// What the caches have is what the cores see of each other, and what waits beside them is on its way.
TEST(arm_cache_check_cores) {
    Memory m;
    m.store(0, kMain, 0x1111'1111);  // waits beside the cache
    m.load(1, kMain);
    m.store(1, kMain, 0x2222'2222);
    m.load(0, kMain);
    m.load(2, kMain);
    CHECK(m.found.empty());

    // A clean comes after the stores before it.
    m.store(3, kMain + 0x40, 0x3333'3333);
    m.clean(3, kMain + 0x40);
    m.device_reads(kMain + 0x40);
    // A whole line goes to the level 2 cache as it is.
    for (std::uint32_t n = 0; n < kLine; n += 4)
        m.store(3, kMain + 0x80 + n, n + 1);
    m.touch(3, Access::Barrier, 0);
    m.load(0, kMain + 0x80);
    CHECK(m.found.empty());
    m.caches.clean_shared_line(kMain + 0x80);
    m.device_reads(kMain + 0x80, kLine);
    CHECK(m.found.empty());

    // One that wrote still has to write it back when another has it too: to make room, by way or by address.
    for (unsigned how = 0; how < 3; how++) {
        const std::uint32_t at = kMain + 0xC0 + how * kLine;
        m.store(0, at, 0x4444'4444);
        m.touch(0, Access::Barrier, 0);
        m.load(1, at);
        if (how == 0) {
            for (std::uint32_t n = 1; n < 32; n++)
                m.load(0, at + n * 0x2000);
        } else if (how == 1) {
            for (std::uint32_t way = 0; way < 4; way++)
                m.touch(0, Access::Way, way << 30 | at % 0x2000, kKept, 1);
        } else {
            m.touch(1, Access::Clean, at);
        }
        m.caches.clean_shared_line(at);
        m.device_reads(at);
        CHECK(m.found.empty());
    }

    // What the caches have no room for goes to the memory by itself.
    for (std::uint32_t at = kMain + 0x1'0000; at < kMain + 0x9'0000; at += kLine)
        m.store(0, at, at);
    m.touch(0, Access::Barrier, 0);
    m.caches.reset(0);  // what was still in the first cache is lost
    m.load(1, kMain + 0x1'0000);
    CHECK(m.found.empty());
    m.load(1, kMain + 0x9'0000 - kLine);
    CHECK(m.found.size() == 1 && m.found[0].what == What::Lost);
}

// It looks and changes nothing: the cores wait as long as without it, whatever they do.
TEST(arm_cache_check_only_looks) {
    Memory with;
    ArmCaches without;
    without.set_shared(true);
    std::uint32_t random = 1;
    const auto any = [&](std::uint32_t of) {
        random = random * 1'664'525 + 1'013'904'223;
        return (random >> 8) % of;
    };
    std::array<std::uint64_t, ArmCaches::kCores> at{};
    for (unsigned n = 0; n < 200'000; n++) {
        const unsigned core = any(ArmCaches::kCores);
        ArmCaches::Touch t;
        t.what = static_cast<Access>(any(9));
        t.size = 4;
        // Few lines, of which more share a set than it has room for.
        t.address = t.physical = kMain + any(3) * 0x1'0000 + any(4) * 0x2000 + any(8) * 4;
        t.tag = ArmCaches::tag(t.address, 0);
        t.memory = any(8) ? kKept : kPlain;
        t.slack = t.what == Access::Way ? any(4) : any(64);
        t.at = at[core];
        if (any(16) == 0)
            with.device_writes(t.physical, static_cast<std::uint8_t>(n));
        if (any(4096) == 0) {  // it forgets them all with the translations of its addresses
            for (ArmCaches* const caches : {&with.caches, &without}) {
                for (const Access what : {Access::Load, Access::Store, Access::Fetch})
                    std::fill_n(caches->seen(core, what), ArmCaches::kSeen, 0);
            }
        }
        // A core asks unless it finds the line by itself.
        const auto waits = [&](ArmCaches& caches) -> unsigned {
            if (t.what <= Access::Fetch && caches.seen(core, t.what)[t.address / kLine % ArmCaches::kSeen] == t.tag)
                return 0;
            return caches.touch(core, t);
        };
        const unsigned waited = waits(with.caches);
        CHECK(waits(without) == waited);
        if (t.what == Access::Store)
            CHECK(with.bus.write(t.physical, 4, n));
        at[core] += waited + any(200);
    }
    CHECK(with.found.size() > 1000);
}

// Nothing is stale that only cores use, whatever they have to make room for, nor what devices do through the caches.
TEST(arm_cache_check_nothing_stale) {
    Memory m;
    std::uint32_t random = 1;
    const auto any = [&](std::uint32_t of) {
        random = random * 1'664'525 + 1'013'904'223;
        return (random >> 8) % of;
    };
    for (unsigned n = 0; n < 200'000; n++) {
        const unsigned core = any(ArmCaches::kCores);
        const std::uint32_t address = kMain + any(3) * 0x1'0000 + any(4) * 0x2000 + any(8) * 4;
        switch (any(8)) {
        case 0: CHECK(m.bus.write_block(address, Bytes(4, static_cast<std::uint8_t>(n)), Via::Caches)); break;
        case 1: {
            Bytes out(4);
            CHECK(m.bus.read_block(address, out, Via::Caches));
            break;
        }
        case 2: m.touch(core, any(2) ? Access::Clean : Access::CleanAndDrop, address); break;
        case 3: m.touch(core, Access::Barrier, address); break;
        case 4: m.load(core, address); break;
        default: m.store(core, address, n); break;
        }
        CHECK(m.found.empty());
    }
}

// A core with its MMU and its caches on. The first megabyte is there twice: at the same addresses, and from kAgain as
// another domain's.
struct Running {
    static constexpr std::uint32_t kProgram = 0x200, kData = 0x8'0000, kAgain = 0x10'0000;
    Memory m;
    Bus bus;
    Diagnostics diag;
    std::shared_ptr<Ram> ram = std::make_shared<Ram>(kSize);
    ArmCacheCheck check{bus};
    ArmCore core{0, bus, diag};

    explicit Running(std::initializer_list<std::uint32_t> code) {
        constexpr std::uint32_t kTables = 0x4000;
        constexpr std::uint32_t kStart = 0x100;
        bus.map_ram(0, ram, 0, kSize, "ram");
        bus.set_block_observer(&m);
        check.on_report = m.check.on_report;
        m.caches.set_check(&check);
        put(kTables, {0x0001'1C0E, 0x0001'1C2E});  // sections, kept in both caches
        put(kStart, {
                        0xE3A0'0901,  // mov r0, #0x4000
                        0xEE02'0F10,  // TTBR0
                        0xE3E0'0000,  // mvn r0, #0
                        0xEE03'0F10,  // DACR
                        0xEE11'0F10,  // mrc SCTLR
                        0xE380'0B06,  // orr r0, #0x1800
                        0xE380'0005,  // orr r0, #5
                        0xEE01'0F10,  // mcr SCTLR
                        0xF57F'F06F,  // isb
                        0xEAFF'FFFE,  // b .
                    });
        put(kProgram, code);
        core.map_ram(0, ram->bytes().data(), kSize);
        core.set_cost(&arm_work_hinted, 50);
        core.set_caches(&m.caches);
        run(kStart, kStart + 9 * 4);
    }
    static constexpr std::uint32_t place(unsigned n) { return kProgram + 4 * n; }
    void put(std::uint32_t at, std::initializer_list<std::uint32_t> words) {
        for (const std::uint32_t word : words) {
            CHECK(bus.write(at, 4, word));
            at += 4;
        }
    }
    void run(std::uint32_t from, std::uint32_t to) {  // one that jumps to itself
        core.set_reg(15, from);
        while (core.pc() != to && !diag.stopped())
            core.run(1);
        CHECK(!diag.stopped());
    }
    void device_reads() const {
        Bytes line(kLine);
        CHECK(bus.read_block(kData, line));
    }
    void device_writes() { CHECK(bus.write_block(kData, Bytes(kLine, 0x55))); }
};

// The instructions that do it are the ones that are told of, though the core finds most lines by itself.
TEST(arm_cache_check_on_a_core) {
    Running r{
        0xE3A0'1702,  // mov r1, #0x80000
        0xE591'2000,  // ldr r2, [r1]
        0xE581'1000,  // str r1, [r1]
        0xE581'1004,  // str r1, [r1, #4]
        0xF57F'F05F,  // dmb
        0xEAFF'FFFE,  // b .: a device reads
        0xE591'2000,  // ldr r2, [r1]
        0xEAFF'FFFE,  // b .: a device writes
        0xE591'2000,  // ldr r2, [r1]
        0xE591'2008,  // ldr r2, [r1, #8]
        0xEAFF'FFFE,  // b .
    };
    const std::vector<ArmCacheCheck::Report>& found = r.m.found;
    r.run(Running::place(0), Running::place(5));
    CHECK(found.empty());
    r.device_reads();
    CHECK(r.m.one(What::NotCleaned, Running::kData + 2, 5) && found[0].writer.pc == Running::place(3));
    r.run(Running::place(6), Running::place(7));
    r.device_writes();
    r.run(Running::place(8), Running::place(10));
    CHECK(found.size() == 3);
    for (unsigned n = 1; n < 3; n++)
        CHECK(found[n].what == What::NotDropped && found[n].reader.pc == Running::place(7 + n));
}

// The kernel cleans and drops its programs' memory while it has closed their domains to itself.
TEST(arm_cache_check_closed_domain) {
    Running r{
        0xE3A0'1818,  // mov r1, #0x180000
        0xE581'1000,  // str r1, [r1]
        0xE3A0'0001,  // mov r0, #1
        0xEE03'0F10,  // mcr DACR: the first domain alone
        0xF57F'F06F,  // isb
        0xEE07'1F3A,  // DCCMVAC
        0xF57F'F04F,  // dsb
        0xEAFF'FFFE,  // b .: a device reads, and writes
        0xEE07'1F36,  // DCIMVAC
        0xF57F'F04F,  // dsb
        0xEAFF'FFFE,  // b .
        0xE3A0'0005,  // mov r0, #5
        0xEE03'0F10,  // mcr DACR: both
        0xF57F'F06F,  // isb
        0xE591'2000,  // ldr r2, [r1]
        0xEAFF'FFFE,  // b .
    };
    r.run(Running::place(0), Running::place(7));
    r.m.caches.clean_shared_line(Running::kData);
    r.device_reads();
    CHECK(r.m.found.empty());
    r.device_writes();
    r.run(Running::place(8), Running::place(10));
    r.m.caches.drop_shared_line(Running::kData);
    r.run(Running::place(11), Running::place(15));
    CHECK(r.m.found.empty() && r.core.reg(2) == 0x5555'5555);
}

}  // namespace

}  // namespace vitaemu
