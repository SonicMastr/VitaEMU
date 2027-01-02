// How long the Cortex-A9 cores of the console wait for their memory: the level 1 caches, the level 2
// cache, the memory behind them, and the prediction of branches.
//
// Only time is decided here, never what is read: every core and device sees one memory. That is what a
// guest that keeps the rules for its caches sees on hardware too, and ArmCacheCheck finds those that do not.
// docs/hardware/cortex-a9.md, "The caches".
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "core/bus.h"
#include "cpu/arm/arm_cache_check.h"
#include "cpu/arm/arm_cost.h"

namespace vitaemu {

class ArmCaches {
public:
    static constexpr unsigned kCores = 4, kSeen = 1024;  // kSeen: a power of 2
    static constexpr Addr kLine = 32;

    enum class Access : std::uint8_t {
        Load,
        Store,
        Fetch,
        Preload,
        Clean,
        Drop,
        CleanAndDrop,  // of the line of an address
        Way,           // of a set and way: `slack` is 1 to clean it, 2 to drop it, 3 for both
        Barrier,
    };
    // What the page tables say of the memory.
    static constexpr std::uint32_t kInner = 0x3, kOuter = 0xC;  // 0: not kept in a cache
    static constexpr std::uint32_t kNormal = 0x10, kGlobal = 0x40, kDataOn = 0x80, kFetchOn = 0x100, kWalked = 0x200;
    static constexpr unsigned kPageShift = 10;  // 0: 4 KiB, 1: 64 KiB, 2: 1 MiB, 3: 16 MiB
    struct Touch {
        std::uint32_t address = 0, physical = 0;
        Access what = Access::Load;
        unsigned size = 4;  // in bytes, of what is in one line
        std::uint32_t memory = 0;
        std::uint32_t space = 0;  // ASID
        std::uint32_t slack = 0;  // ArmHint
        bool blocks = false;      // ArmHint
        std::uint32_t tag = 0;    // of the line at that address, for `seen`
        std::uint64_t at = 0;     // the core's time, in parts of a clock (ArmCore::kParts)
        std::uint32_t pc = 0;     // for `check`
    };

    struct Counts {
        std::uint64_t code_misses = 0, data_misses = 0, evictions = 0, mispredicted = 0;
        std::uint64_t near_code_misses = 0, near_data_misses = 0, table_walks = 0;  // of the TLBs
        std::uint64_t asked_others = 0, others_had = 0;                 // for a line that the first cache did not have
        std::uint64_t code_waits = 0, load_waits = 0, store_waits = 0;  // in parts of a clock
    };
    // Of the level 2 cache: what its event counters can count, by their numbers.
    struct Shared {
        std::uint64_t evictions = 0, read_hits = 0, reads = 0, write_hits = 0, writes = 0, written_through = 0,
                      fetch_hits = 0, fetches = 0, allocated = 0;
    };

    ArmCaches();

    // How long a clock of the cores is, from now on.
    void set_clock(std::uint64_t picoseconds);
    // All cores have come to this time, in picoseconds. What each has written lately is then weighed from time to
    // time: the cores take turns here and on hardware they do not, so that is how they are in each other's way.
    void reach(std::uint64_t now);

    // What stands for a line of 32 bytes in `seen`, in the regime (0 to 15) that its address is of.
    static constexpr std::uint32_t tag(std::uint32_t address, unsigned regime) {
        return (address / kLine << 4 | regime) + 1;
    }
    static constexpr std::uint32_t tagged(std::uint32_t tag) { return (tag - 1) >> 4; }  // address / 32

    // What the core waits for this, in parts of a clock.
    unsigned touch(unsigned n, const Touch& t);
    // The same for a branch at `from` after which the core runs what is at `to`; `next` is what is behind it.
    unsigned branch(unsigned n, ArmBranch what, std::uint32_t from, std::uint32_t next, std::uint32_t to);
    // The core's preload engine asks for a line (physical address / 32), for the level 2 cache alone.
    void preload(unsigned n, std::uint32_t line, std::uint64_t at);

    // For each core the lines that a load, a store or a fetch finds in the first cache at once, whatever
    // else has happened: at address / 32 % kSeen the tag. Whoever has one there need not ask. All may be cleared.
    std::uint32_t* seen(unsigned core, Access what) { return cores_[core].seen[static_cast<unsigned>(what)].data(); }

    void reset(unsigned core);
    void reset();
    void drop_code(unsigned n, std::optional<Addr> line);
    // Which of the TLBs' translations go: those of one address, or all; those of one space and, if it is of one
    // address, what is there for every space, or those of all.
    struct Translations {
        std::optional<std::uint32_t> page, space;
    };
    void drop_translations(unsigned n, const Translations& which = {});
    void drop_branches(unsigned n);  // where they went the last time

    // The level 2 cache's controller
    void set_shared(bool on);
    void drop_shared(std::uint32_t ways);  // by a bit for each
    void clean_shared(std::uint32_t ways);
    void drop_shared_line(Addr physical);
    void clean_shared_line(Addr physical);
    void drop_shared_entry(unsigned set, unsigned way);
    void clean_shared_entry(unsigned set, unsigned way);
    void lock_shared(std::uint32_t data, std::uint32_t code);  // ways that nothing new goes to

    // From now on `check` is told what becomes of the lines; null: nobody. It is to stay.
    void set_check(ArmCacheCheck* check);
    bool checked() const { return check_ != nullptr; }
    // Somebody is about to read or to write this, but for the first caches. For `check` alone.
    void past_the_caches(Addr addr, std::size_t size, bool write, Via via, const ArmCacheCheck::Who& who);

    const Counts& counts(unsigned core) const { return cores_[core].counts; }
    const Shared& shared() const { return shared_counts_; }
    std::uint64_t shared(unsigned event) const;  // by the numbers of the controller's event counters

private:
    static constexpr unsigned kWays = 4, kSets = 256, kSharedWays = 16, kSharedSets = 4096;
    static constexpr std::uint32_t kEveryWay = (1u << kSharedWays) - 1;
    static constexpr unsigned kFills = 4, kStores = 4, kReturns = 8, kHistory = 16, kCounters = 2048;
    static constexpr unsigned kTargetSets = 256, kNearPages = 32, kPageSets = 64, kLikely = 64;
    static constexpr std::uint32_t kNone = ~0u;
    static constexpr unsigned kWhole = 256;

    // Owned: others have it too, and this one is to write it back.
    enum class State : std::uint8_t { Shared, Owned, Exclusive, Modified };
    static constexpr bool written(State s) { return s == State::Modified || s == State::Owned; }
    // In `seen` with a tag: the core would find the line by itself if `check_` did not want to hear of it. The tags
    // leave this bit free, but for one of an address that is no memory.
    static constexpr std::uint32_t kWatched = 1u << 31;
    struct Line {
        std::uint32_t line = kNone;  // physical address / 32
        State state = State::Shared;
        bool outer = true;                            // the level 2 cache is to have it too
        std::uint64_t ready = 0;                      // when it is there
        std::array<std::uint32_t, 2> tag{}, place{};  // in `seen`, for loads (and fetches) and for stores
    };
    using Cache = std::vector<Line>;
    struct Store {                   // a line that is being written to and that the first cache does not have
        std::uint32_t line = kNone;  // none: it is on its way
        std::uint32_t bytes = 0;     // written so far, by a bit for each
        bool outer = false;
        std::uint64_t done = 0;
    };
    struct Target {
        std::uint32_t from = kNone, to = 0;
    };
    struct Core {
        std::array<std::vector<std::uint32_t>, 3> seen;
        Cache data, code;
        std::array<std::uint64_t, kFills> fills{};
        std::array<Store, kStores> stores{};
        std::uint64_t shared_free = 0;
        std::array<std::uint64_t, 2> memory_free{};  // the main memory and the video memory
        std::array<std::pair<std::uint32_t, std::uint64_t>, 8>
            preloaded{};  // lines on their way to the level 2 cache, and when they are there
        unsigned next_preloaded = 0;
        std::uint64_t preloads_until = 0;
        std::uint32_t last_far = 0, last_code = kNone;  // lines: of the memory, of code
        // The last load of memory that is not kept: when it is over, when it began and when it is there; what comes
        // behind it, and how much of it so far.
        std::uint64_t last_plain_at = 0, last_plain_from = 0, last_plain_ready = 0;
        std::uint32_t last_plain_next = kNone, last_plain_bytes = 0;
        // How long what it writes has kept the memory and the level 2 cache busy since the last weighing, and for how
        // much of the time the others did so before it: kWhole for each that did all the time.
        std::uint64_t to_memory = 0, to_shared = 0;
        unsigned others_to_memory = 0, others_write = 0;
        unsigned plain_loaded = 0;  // so many lines that are written next come between loads
        bool loaded_video = false;  // which were from the video memory
        std::uint32_t last_plain_store = kNone;
        std::uint64_t stall_from = 0, stall_until = 0;                      // the last wait for a load
        std::array<std::array<std::uint64_t, kNearPages>, 2> near_pages{};  // the first TLBs, for data and for code
        std::array<unsigned, 2> next_near{};
        std::array<std::array<std::uint8_t, kLikely>, 2> likely_near{};  // where a page was found last: only for speed
        std::array<std::array<std::uint64_t, 2>, kPageSets> pages{};
        std::uint32_t random = 1;
        std::vector<std::uint8_t> counters;  // of the branch predictor
        std::vector<std::array<Target, 2>> targets;
        std::uint32_t history = 0;
        std::array<std::uint32_t, kReturns> returns{};
        unsigned top = 0;
        Counts counts;
    };
    struct SharedLine {
        std::uint32_t line = kNone;
        bool dirty = false;
    };

    static Line* find(Cache& cache, std::uint32_t line);
    static void forget(Core& core, Line& line, bool code);
    void note(unsigned n, Line& line, const Touch& t, unsigned which);
    Line& make_room(unsigned n, Cache& cache, std::uint32_t line, bool code, std::uint64_t at);
    SharedLine* find_shared(std::uint32_t line);
    struct InShared {
        bool was, is;  // there; it is not if every way is locked
    };
    InShared in_shared(std::uint32_t line, bool write, bool fetch, bool& threw_out_dirty);
    bool goes_back(std::uint32_t line, bool outer);
    ArmCacheCheck::Where where(std::uint32_t line);
    void gone(std::uint32_t line);
    std::uint64_t fill(unsigned n, std::uint32_t line, bool own, bool fetch, bool outer, std::uint64_t at);
    std::uint64_t from_memory(Core& core, std::uint32_t line, bool dirty, std::uint64_t at);
    static unsigned held_up(unsigned most, unsigned others);
    std::uint64_t wrote(Core& core, std::uint32_t line, unsigned memory_takes, std::uint64_t at) const;
    void send(unsigned n, Store& s, std::uint64_t at);
    unsigned translate(unsigned n, const Touch& t);
    static void ask_again(Core& core, std::uint64_t key, bool code);
    unsigned load(unsigned n, const Touch& t);
    unsigned store(unsigned n, const Touch& t);
    unsigned fetch(unsigned n, const Touch& t);
    unsigned not_kept(unsigned n, const Touch& t);
    unsigned barrier(unsigned n, const Touch& t);
    void clean(unsigned n, Line& line);
    void clean_shared_line(SharedLine& line);
    void tell_check(unsigned n, const Touch& t);
    static void no_longer(std::uint32_t& seen, std::uint32_t& tag);
    void watch(std::uint32_t line, bool data);
    bool watches(unsigned n, std::uint32_t line, unsigned which) const;

    std::array<Core, kCores> cores_;
    std::vector<SharedLine> shared_;
    std::uint32_t shared_random_ = 1;
    std::uint32_t locked_to_data_ = 0, locked_to_code_ = 0;  // ways of the level 2 cache
    bool shared_on_ = false;
    ArmCacheCheck* check_ = nullptr;
    Shared shared_counts_;
    // In parts of a clock
    struct Memory {
        unsigned latency = 0, each = 0, plain_latency = 0, plain_write = 0, plain_turn = 0;
    };
    Memory main_, video_;
    std::uint64_t clock_ = 0, weighed_ = 0;  // in picoseconds
    unsigned far_ = 0, far_each_ = 0, write_back_ = 0, write_whole_ = 0;
    // What a core waits besides while another writes to the memory all the time
    unsigned shared_held_ = 0, memory_held_ = 0, write_held_ = 0, plain_read_held_ = 0;
};

}  // namespace vitaemu
