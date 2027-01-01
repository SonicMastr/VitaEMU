#include "cpu/arm/arm_caches.h"

#include <algorithm>
#include <utility>

#include "cpu/arm/arm_core.h"

namespace vitaemu {

namespace {

constexpr unsigned clocks(unsigned n) { return n * ArmCore::kParts; }

// Measured on a dev kit, at 444 and at 333 MHz, with loops of our own (docs/hardware/cortex-a9.md, "The caches").
// What the level 2 cache takes goes with the cores' clock, what the memory takes does not. The first number
// is how long a load waits, the others are how far apart lines can come and go.
constexpr unsigned kSharedLatency = clocks(21), kSharedEach = 54, kSharedWrite = 34;
constexpr unsigned kMispredicted = clocks(11), kNoTarget = clocks(8);
constexpr unsigned kNearMiss = clocks(7), kWalk = clocks(8);
// While something waits for a load, what comes so soon behind it is worked on nevertheless.
constexpr unsigned kOvertakes = 24, kOvertakesPlain = 48;  // of memory that is kept in a cache, and of other
// How much longer a store to memory that is not kept takes beside others that write: in eighths, and with a second one
constexpr unsigned kPlainHeld = 11, kPlainShutOut = 27;
constexpr std::uint64_t kWeighed = 20'000'000;  // picoseconds, at least, from one weighing to the next
constexpr std::uint32_t kVideoFrom = 0x2000'0000 / ArmCaches::kLine, kVideoTo = 0x3000'0000 / ArmCaches::kLine;

constexpr bool video(std::uint32_t line) { return line >= kVideoFrom && line < kVideoTo; }

std::uint32_t turn(std::uint32_t x) {  // xorshift
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x;
}

}  // namespace

ArmCaches::ArmCaches() {
    reset();
    set_clock(3000);
}

void ArmCaches::set_clock(std::uint64_t picoseconds) {
    const auto parts = [&](std::uint64_t ns) { return static_cast<unsigned>(ns * 1000 * ArmCore::kParts / clock_); };
    clock_ = std::max<std::uint64_t>(picoseconds, 1);
    main_ = {parts(185), parts(70), parts(185) + clocks(20), parts(34), parts(90)};
    video_ = {parts(270), parts(66), parts(282) + clocks(16), parts(46), parts(150)};
    write_back_ = parts(95);
    write_whole_ = parts(71);
    far_ = parts(46);  // more than that if it is far from the line before
    far_each_ = parts(12);
    shared_held_ = parts(30);
    memory_held_ = parts(220);
    write_held_ = parts(32);
    plain_read_held_ = parts(110);
}

void ArmCaches::reach(std::uint64_t now) {
    if (now < weighed_ + kWeighed)
        return;
    const std::uint64_t passed = (now - std::exchange(weighed_, now)) * ArmCore::kParts / clock_;
    const auto share = [&](std::uint64_t busy) {
        return static_cast<unsigned>(std::min<std::uint64_t>(busy * kWhole / passed, kWhole));
    };
    for (Core& core : cores_)
        core.others_to_memory = core.others_write = 0;
    for (Core& core : cores_) {
        const unsigned to_memory = share(core.to_memory);
        const unsigned writes = share(std::max(core.to_memory, core.to_shared));
        for (Core& other : cores_) {
            if (&other != &core) {
                other.others_to_memory += to_memory;
                other.others_write += writes;
            }
        }
        core.to_memory = core.to_shared = 0;
    }
}

void ArmCaches::reset(unsigned core) {
    Core& c = cores_[core];
    const Counts counts = c.counts;
    // The host has the addresses of `seen`.
    std::array<std::vector<std::uint32_t>, 3> seen = std::move(c.seen);
    c = Core();
    for (std::vector<std::uint32_t>& s : seen)
        s.assign(kSeen, 0);
    c.seen = std::move(seen);
    c.data.assign(kWays * kSets, Line());
    c.code.assign(kWays * kSets, Line());
    c.counters.assign(kCounters, 1);
    c.targets.assign(kTargetSets, {});
    c.random = 0x2545'F491 + core;
    c.counts = counts;
}

void ArmCaches::reset() {
    for (unsigned n = 0; n < kCores; n++)
        reset(n);
    shared_.assign(std::size_t{kSharedWays} * kSharedSets, SharedLine());
    shared_random_ = 0x2545'F491;
    shared_on_ = false;
}

ArmCaches::Line* ArmCaches::find(Cache& cache, std::uint32_t line) {
    Line* const set = &cache[line % kSets * kWays];
    for (Line* l = set; l != set + kWays; l++) {
        if (l->line == line)
            return l;
    }
    return nullptr;
}

void ArmCaches::forget(Core& core, Line& line, bool code) {
    for (unsigned n = 0; n < (code ? 1u : 2u); n++) {
        std::uint32_t& seen = core.seen[code ? 2 : n][line.place[n]];
        if (line.tag[n] && seen == line.tag[n])
            seen = 0;
        line.tag[n] = 0;
    }
}

// From now on the core finds the line there by itself: at one address of those it may have.
void ArmCaches::note(Core& core, Line& line, const Touch& t, unsigned which) {
    std::uint32_t& tag = line.tag[which & 1];
    std::uint32_t& place = line.place[which & 1];
    if (tag && core.seen[which][place] == tag)
        core.seen[which][place] = 0;
    tag = t.tag;
    place = t.address / kLine % kSeen;
    core.seen[which][place] = tag;
}

ArmCaches::Line& ArmCaches::make_room(unsigned n, Cache& cache, std::uint32_t line, bool code, std::uint64_t at) {
    Core& core = cores_[n];
    Line* const set = &cache[line % kSets * kWays];
    Line* goes = std::find_if(set, set + kWays, [](const Line& l) { return l.line == kNone; });
    if (goes == set + kWays) {
        core.random = turn(core.random);
        goes = set + core.random % kWays;
        forget(core, *goes, code);
        if (goes->state == State::Modified && !code) {
            core.counts.evictions++;
            bool dirty = false;
            in_shared(goes->line, true, false, dirty);
            wrote(core, goes->line, dirty || !shared_on_ ? write_back_ : 0, at);
        }
    }
    *goes = Line();
    goes->line = line;
    return *goes;
}

ArmCaches::SharedLine* ArmCaches::find_shared(std::uint32_t line) {
    SharedLine* const set = &shared_[line % kSharedSets * kSharedWays];
    SharedLine* const l = std::find_if(set, set + kSharedWays, [&](const SharedLine& s) { return s.line == line; });
    return l == set + kSharedWays ? nullptr : l;
}

// Looks for the line in the level 2 cache, which has it afterwards in any case.
bool ArmCaches::in_shared(std::uint32_t line, bool write, bool fetch, bool& threw_out_dirty) {
    if (!shared_on_)
        return false;
    SharedLine* l = find_shared(line);
    const bool there = l != nullptr;
    // Which of a counter's three the access goes to.
    const auto of_its_kind = [&](std::uint64_t& writes, std::uint64_t& fetches,
                                 std::uint64_t& reads) -> std::uint64_t& {
        if (write)
            return writes;
        return fetch ? fetches : reads;
    };
    of_its_kind(shared_counts_.writes, shared_counts_.fetches, shared_counts_.reads)++;
    if (there) {
        of_its_kind(shared_counts_.write_hits, shared_counts_.fetch_hits, shared_counts_.read_hits)++;
    } else {
        SharedLine* const set = &shared_[line % kSharedSets * kSharedWays];
        l = std::find_if(set, set + kSharedWays, [](const SharedLine& s) { return s.line == kNone; });
        if (l == set + kSharedWays) {
            shared_random_ = turn(shared_random_);
            l = set + shared_random_ % kSharedWays;
            shared_counts_.evictions++;
            threw_out_dirty = l->dirty;
        }
        shared_counts_.allocated++;
        *l = SharedLine{line, false};
    }
    l->dirty |= write;
    return there;
}

std::uint64_t ArmCaches::from_memory(Core& core, std::uint32_t line, bool dirty, std::uint64_t at) {
    const Memory& m = video(line) ? video_ : main_;
    std::uint64_t& memory_free = core.memory_free[video(line)];
    const bool far = (line ^ std::exchange(core.last_far, line)) >> 6 != 0;
    const std::uint64_t start = std::max(at, memory_free);
    if (dirty)
        core.to_memory += write_back_;
    const unsigned held = held_up(memory_held_, core.others_to_memory);
    memory_free = start + m.each + (far ? far_each_ : 0) + (dirty ? write_back_ : 0) + held / 8;
    return start + m.latency + (far ? far_ : 0) + held;
}

// What the core waits as others write so much: no more for two of them than for one.
unsigned ArmCaches::held_up(unsigned most, unsigned others) { return most * std::min(others, kWhole) / kWhole; }

// A line goes to the level 2 cache, and if that takes time there, one to the memory. When that is over
std::uint64_t ArmCaches::wrote(Core& core, std::uint32_t line, unsigned memory_takes, std::uint64_t at) const {
    core.to_shared += kSharedWrite;
    core.shared_free = std::max(core.shared_free, at) + kSharedWrite + write_held_ * core.others_to_memory / kWhole;
    if (!memory_takes)
        return core.shared_free;
    core.to_memory += memory_takes;
    std::uint64_t& free = core.memory_free[video(line)];
    return free = std::max(free, at) + memory_takes + held_up(write_held_, core.others_to_memory);
}

// When a line that the first cache does not have is there. `own`: it is to be written to.
std::uint64_t ArmCaches::fill(unsigned n, std::uint32_t line, bool own, bool fetch, bool outer, std::uint64_t at) {
    Core& core = cores_[n];
    std::uint64_t& slot = *std::ranges::min_element(core.fills);
    std::uint64_t start = std::max(at, slot);
    bool found = false;
    if (!fetch) {
        for (unsigned other = 0; other < kCores; other++) {
            Core& has = cores_[other];
            Line* const l = other == n ? nullptr : find(has.data, line);
            if (!l)
                continue;
            found = true;
            if (own) {
                forget(has, *l, false);
                *l = Line();
            } else {
                if (l->tag[1] && has.seen[1][l->place[1]] == l->tag[1])
                    has.seen[1][l->place[1]] = 0;
                l->tag[1] = 0;
                l->state = State::Shared;
            }
        }
    }
    bool dirty = false;
    core.counts.asked_others += !fetch;
    core.counts.others_had += found;
    if (found || (outer && in_shared(line, false, fetch, dirty))) {
        start = std::max(start, core.shared_free);
        core.shared_free = start + kSharedEach;
        if (core.preloads_until > start && !found) {
            for (const auto& [coming, there] : core.preloaded) {
                if (coming == line)
                    start = std::max(start, there);
            }
        }
        return slot = start + kSharedLatency + held_up(shared_held_, core.others_to_memory);
    }
    return slot = from_memory(core, line, dirty, start) + kSharedLatency;
}

// The line of a store goes to the caches: as it is if all of it has been written, or it has to be read first.
void ArmCaches::send(unsigned n, Store& s, std::uint64_t at) {
    Core& core = cores_[n];
    const std::uint32_t line = std::exchange(s.line, kNone);
    if (line == kNone)
        return;
    if (s.bytes == ~0u) {
        for (unsigned other = 0; other < kCores; other++) {
            if (Line* const l = find(cores_[other].data, line)) {
                forget(cores_[other], *l, false);
                *l = Line();
            }
        }
        bool dirty = false;
        if (s.outer)
            in_shared(line, true, false, dirty);
        s.done = wrote(core, line, dirty || !s.outer || !shared_on_ ? write_whole_ : 0, at);
        return;
    }
    core.counts.data_misses++;
    s.done = fill(n, line, true, false, s.outer, at);
    Line& l = make_room(n, core.data, line, false, at);
    l.ready = s.done;
    l.state = State::Modified;
}

unsigned ArmCaches::barrier(unsigned n, const Touch& t) {
    std::uint64_t done = t.at;
    for (Store& s : cores_[n].stores) {
        send(n, s, t.at);
        done = std::max(done, s.done);
    }
    cores_[n].counts.store_waits += done - t.at;
    return static_cast<unsigned>(done - t.at);
}

// Memory that is not kept in the first cache
unsigned ArmCaches::not_kept(unsigned n, const Touch& t) {
    Core& core = cores_[n];
    const std::uint32_t line = t.physical / kLine;
    const Memory& m = video(line) ? video_ : main_;
    std::uint64_t& memory_free = core.memory_free[video(line)];
    if (t.what == Access::Store) {
        // What goes to one line goes together.
        if (std::exchange(core.last_plain_store, line) == line)
            return 0;
        for (Store& s : core.stores)
            send(n, s, t.at);
        Store* const s =
            &*std::ranges::min_element(core.stores, [](const Store& a, const Store& b) { return a.done < b.done; });
        const std::uint64_t wait = s->done > t.at ? s->done - t.at : 0;
        // Between loads from the same memory it takes longer.
        const bool turns = core.plain_loaded && core.loaded_video == video(line);
        core.plain_loaded -= core.plain_loaded != 0;
        // One other core that writes leaves room for most, two hardly any.
        const unsigned second = std::max(core.others_write, kWhole) - kWhole;
        const unsigned held = held_up(m.plain_write * kPlainHeld / 8, core.others_write) +
                              m.plain_write * kPlainShutOut * second / kWhole;
        s->done = memory_free = std::max(memory_free, t.at + wait) + m.plain_write + (turns ? m.plain_turn : 0) + held;
        core.counts.store_waits += wait;
        return static_cast<unsigned>(wait);
    }
    // Four of 8 bytes at a time are on their way. What one instruction wants beyond 32 bytes comes with them.
    const bool goes_on = core.last_plain_next == t.physical && core.last_plain_at == t.at;
    const std::uint32_t before = goes_on ? core.last_plain_bytes : 0;
    core.last_plain_bytes = before + t.size;
    core.last_plain_next = t.physical + t.size;
    if (before % 8 != 0 || before >= kLine) {
        const std::uint64_t wanted = t.at + t.slack;
        const std::uint64_t wait = core.last_plain_ready > wanted ? core.last_plain_ready - wanted : 0;
        if (core.stall_until > core.stall_from)
            core.stall_until = t.at + wait;
        core.last_plain_at += wait;
        core.counts.load_waits += wait;
        return static_cast<unsigned>(wait);
    }
    std::uint64_t& slot = *std::ranges::min_element(core.fills);
    std::uint64_t issue = t.at;
    if (goes_on) {
        issue = core.last_plain_from;  // all of one instruction's are asked for before it waits
    } else if (t.at - core.stall_until <= kOvertakesPlain && core.stall_until > core.stall_from) {
        issue = core.stall_from + (t.at - core.stall_until);
    }
    core.last_plain_from = issue;
    const std::uint64_t blocked = slot > t.at ? slot - t.at : 0;
    slot = std::max({memory_free, issue, slot}) + m.plain_latency + held_up(plain_read_held_, core.others_to_memory);
    core.plain_loaded = 2;
    core.loaded_video = video(line);
    const std::uint64_t wanted = t.at + t.slack;
    const std::uint64_t waited = slot > wanted ? slot - wanted : 0;
    const std::uint64_t wait = std::max(waited, blocked);
    core.counts.load_waits += wait;
    if (!goes_on)
        core.stall_from = t.at;
    core.stall_until = t.blocks ? core.stall_from : t.at + waited;
    core.last_plain_at = t.at + wait;
    core.last_plain_ready = slot;
    return static_cast<unsigned>(wait);
}

unsigned ArmCaches::load(unsigned n, const Touch& t) {
    Core& core = cores_[n];
    const std::uint32_t line = t.physical / kLine;
    for (Store& s : core.stores) {
        if (s.line == line)
            send(n, s, t.at);
    }
    Line* l = find(core.data, line);
    std::uint64_t blocked = 0;
    if (l) {
        if (l->ready <= t.at) {
            note(core, *l, t, 0);
            return 0;
        }
        if (t.what == Access::Load) {  // nothing gets ahead of one whose line is on its way
            const std::uint64_t wait = l->ready - t.at;
            core.stall_from = core.stall_until = 0;
            core.counts.load_waits += wait;
            note(core, *l, t, 0);
            return static_cast<unsigned>(wait);
        }
    } else {
        core.counts.data_misses += t.what == Access::Load;
        const std::uint64_t slot = *std::ranges::min_element(core.fills);
        blocked = slot > t.at ? slot - t.at : 0;
        std::uint64_t issue = t.at;
        if (t.what == Access::Load && core.stall_until > core.stall_from && t.at - core.stall_until <= kOvertakes)
            issue = core.stall_from + (t.at - core.stall_until);
        const std::uint64_t ready = fill(n, line, false, false, t.memory & kOuter, issue);
        bool alone = true;
        for (unsigned other = 0; other < kCores; other++)
            alone &= other == n || !find(cores_[other].data, line);
        l = &make_room(n, core.data, line, false, t.at);
        l->ready = ready;
        l->state = alone ? State::Exclusive : State::Shared;
    }
    if (t.what == Access::Preload)
        return static_cast<unsigned>(blocked);
    const std::uint64_t wanted = t.at + t.slack;
    const std::uint64_t waited = l->ready > wanted ? l->ready - wanted : 0;
    const std::uint64_t wait = std::max(waited, blocked);
    core.stall_from = t.at;
    core.stall_until = t.at + (t.blocks ? 0 : waited);
    core.counts.load_waits += wait;
    return static_cast<unsigned>(wait);
}

unsigned ArmCaches::store(unsigned n, const Touch& t) {
    Core& core = cores_[n];
    const std::uint32_t line = t.physical / kLine;
    if (Line* const l = find(core.data, line)) {
        std::uint64_t wait = 0;
        if (l->state == State::Shared) {  // the others are to drop theirs
            Store& s =
                *std::ranges::min_element(core.stores, [](const Store& a, const Store& b) { return a.done < b.done; });
            wait = s.done > t.at ? s.done - t.at : 0;
            send(n, s, t.at);
            s.done = l->ready = fill(n, line, true, false, false, t.at + wait);
        }
        l->state = State::Modified;
        if (l->ready <= t.at)
            note(core, *l, t, 1);
        core.counts.store_waits += wait;
        return static_cast<unsigned>(wait);
    }
    const std::uint32_t bytes = static_cast<std::uint32_t>((std::uint64_t{1} << t.size) - 1) << t.physical % kLine;
    Store* free = nullptr;
    for (Store& s : core.stores) {
        if (s.line == line) {
            s.bytes |= bytes;
            return 0;
        }
        send(n, s, t.at);  // it is over with the lines before
        if (!free || s.done < free->done)
            free = &s;
    }
    const std::uint64_t wait = free->done > t.at ? free->done - t.at : 0;
    *free = {line, bytes, (t.memory & kOuter) != 0, 0};
    core.counts.store_waits += wait;
    return static_cast<unsigned>(wait);
}

unsigned ArmCaches::fetch(unsigned n, const Touch& t) {
    Core& core = cores_[n];
    const std::uint32_t line = t.physical / kLine;
    const std::uint32_t before = std::exchange(core.last_code, line);
    if (!(t.memory & kFetchOn))
        return line == before ? 0 : main_.plain_latency;  // what has been fetched of it is still at hand
    // Along a stretch of code without a jump the lines are asked for well before they are needed.
    const bool along = line == before + 1;
    for (std::uint32_t ahead = 0; ahead <= (along ? 3u : 1u); ahead++) {
        if (ahead && (line + ahead) * kLine % 0x1000 < ahead * kLine)
            break;  // another page
        if (find(core.code, line + ahead))
            continue;
        core.counts.code_misses++;
        const std::uint64_t ready = fill(n, line + ahead, false, true, true, t.at);
        make_room(n, core.code, line + ahead, true, t.at).ready = ready;
    }
    Line* const l = find(core.code, line);  // the lines ahead are in other sets
    const auto wait = static_cast<unsigned>(l->ready > t.at ? l->ready - t.at : 0);
    core.counts.code_waits += wait;
    note(core, *l, t, 2);
    return wait;
}

constexpr std::array<unsigned, 4> kPageBits = {12, 16, 20, 24};
// Of a translation's key: the page, the space that it is of or that it is of every one, which of these sizes it has.
constexpr unsigned kKeySpace = 28, kKeySize = 40;
constexpr std::uint32_t kKeyPage = (1u << 20) - 1;
constexpr std::uint64_t kKeyGlobal = std::uint64_t{0x100} << kKeySpace;

// The first TLB no longer has the page: whoever finds a line of it is to ask again.
void ArmCaches::ask_again(Core& core, std::uint64_t key, bool code) {
    if (!key)
        return;
    const unsigned up = kPageBits[key >> kKeySize & 3] - 5;
    const std::uint32_t page = key & kKeyPage;
    const std::uint32_t first = page << up;
    const std::uint32_t count = std::min(1u << up, kSeen);
    for (unsigned which = code ? 2 : 0; which < (code ? 3u : 2u); which++) {
        for (std::uint32_t line = 0; line < count; line++) {
            std::uint32_t& seen = core.seen[which][(first + line) % kSeen];
            if (tagged(seen) >> up == page)
                seen = 0;
        }
    }
}

// Whether the TLBs have the page.
unsigned ArmCaches::translate(unsigned n, const Touch& t) {
    if (!(t.memory & kWalked))
        return 0;
    Core& core = cores_[n];
    const unsigned size = t.memory >> kPageShift & 3;
    const std::uint32_t page = t.address >> kPageBits[size];
    const std::uint64_t key = std::uint64_t{1} << 63 | std::uint64_t{size} << kKeySize |
                              (t.memory & kGlobal ? kKeyGlobal : std::uint64_t{t.space & 0xFF} << kKeySpace) | page;
    const unsigned code = t.what == Access::Fetch;
    auto& near_pages = core.near_pages[code];
    std::uint8_t& likely = core.likely_near[code][page % kLikely];
    if (near_pages[likely] == key)
        return 0;
    if (const auto found = std::ranges::find(near_pages, key); found != near_pages.end()) {
        likely = static_cast<std::uint8_t>(found - near_pages.begin());
        return 0;
    }
    (code ? core.counts.near_code_misses : core.counts.near_data_misses)++;
    std::uint64_t& place = near_pages[core.next_near[code]++ % kNearPages];
    ask_again(core, std::exchange(place, key), code);
    auto& set = core.pages[page % kPageSets];
    if (set[0] == key || set[1] == key)
        return kNearMiss;
    core.counts.table_walks++;
    core.random = turn(core.random);
    const auto way = [&]() -> unsigned {  // an empty one, or any
        if (set[0] == 0)
            return 0;
        return set[1] == 0 ? 1 : core.random & 1;
    };
    set[way()] = key;
    return kNearMiss + kWalk;
}

void ArmCaches::drop_translations(unsigned n, const Translations& which) {
    const auto goes = [&](std::uint64_t key) {
        if (!key || (which.page && (key & kKeyPage) != *which.page >> kPageBits[key >> kKeySize & 3]))
            return false;
        return !which.space || (key & kKeyGlobal ? which.page.has_value() : (key >> kKeySpace & 0xFF) == *which.space);
    };
    Core& core = cores_[n];
    for (const bool code : {false, true}) {
        for (std::uint64_t& key : core.near_pages[code]) {
            if (goes(key))
                ask_again(core, std::exchange(key, 0), code);
        }
    }
    for (auto& set : core.pages)
        std::ranges::replace_if(set, goes, 0);
}

void ArmCaches::drop_branches(unsigned n) { std::ranges::fill(cores_[n].targets, std::array<Target, 2>{}); }

void ArmCaches::clean(unsigned n, Line& line) {
    if (line.state != State::Modified)
        return;
    bool dirty = false;
    in_shared(line.line, true, false, dirty);
    line.state = State::Exclusive;
    Core& core = cores_[n];
    if (line.tag[1] && core.seen[1][line.place[1]] == line.tag[1])
        core.seen[1][line.place[1]] = 0;
    line.tag[1] = 0;
}

unsigned ArmCaches::touch(unsigned n, const Touch& told) {
    Core& core = cores_[n];
    Touch t = told;
    switch (t.what) {
    case Access::Fetch:
    case Access::Load:
    case Access::Preload:
    case Access::Store: {
        const unsigned found = translate(n, t);
        t.at += found;
        const bool kept = (t.memory & kDataOn) && (t.memory & kNormal) && (t.memory & kInner);
        if (t.what == Access::Fetch)
            return found + fetch(n, t);
        if (!kept)
            return found + (t.what == Access::Preload ? 0 : not_kept(n, t));
        return found + (t.what == Access::Store ? store(n, t) : load(n, t));
    }
    case Access::Barrier: return barrier(n, t);
    case Access::Way: {
        // Bits 31 and 30 are the way, from 5 on the set.
        if (t.address & 0xE)  // of another level
            return 0;
        Line& l = core.data[t.address / kLine % kSets * kWays + (t.address >> 30)];
        if (l.line == kNone)
            return 0;
        const bool written = (t.slack & 1) && l.state == State::Modified;
        if (written)
            clean(n, l);
        if (t.slack & 2) {
            forget(core, l, false);
            l = Line();
        }
        return written ? kSharedWrite : 0;
    }
    default: break;
    }
    // By address: in every core
    unsigned took = 0;
    for (unsigned other = 0; other < kCores; other++) {
        if (Line* const l = find(cores_[other].data, t.physical / kLine)) {
            if (t.what != Access::Drop && l->state == State::Modified) {
                clean(other, *l);
                took = kSharedWrite;
            }
            if (t.what != Access::Clean) {
                forget(cores_[other], *l, false);
                *l = Line();
            }
        }
    }
    return took;
}

void ArmCaches::preload(unsigned n, std::uint32_t line, std::uint64_t at) {
    Core& core = cores_[n];
    bool dirty = false;
    if (!shared_on_ || in_shared(line, false, false, dirty))
        return;
    core.preloads_until = from_memory(core, line, dirty, at);
    core.preloaded[core.next_preloaded++ % core.preloaded.size()] = {line, core.preloads_until};
}

unsigned ArmCaches::branch(unsigned n, ArmBranch what, std::uint32_t from, std::uint32_t next, std::uint32_t to) {
    Core& core = cores_[n];
    // Whoever jumps by a table may well go to the instruction behind the jump.
    const bool taken = to != next || (what != ArmBranch::If && what != ArmBranch::Call && what != ArmBranch::Return);
    auto& set = core.targets[(from >> 4) % kTargetSets];
    if (set[0].from != from)  // the one looked for last is the first
        std::swap(set[0], set[1]);
    const bool met = set[0].from == from;
    // The direction, of those with a condition. One that has not been taken yet is not known as a branch.
    bool right = true;
    if (what == ArmBranch::If && (met || taken)) {
        const std::uint32_t h = core.history & ((1u << kHistory) - 1);
        std::uint8_t& counter = core.counters[(h ^ h >> 7 ^ (from & ~3u)) % kCounters];
        right = !met || (counter >= 2) == taken;
        counter = static_cast<std::uint8_t>(taken ? std::min(counter + 1, 3) : std::max(counter - 1, 0));
        core.history = core.history << 1 | (taken ? 1u : 0u);
    }
    if (taken && (what == ArmBranch::Call || what == ArmBranch::CallIndirect))
        core.returns[core.top++ % kReturns] = next;
    // Where it goes
    bool known = true;
    if (taken) {
        known = met && (set[0].to == to || what == ArmBranch::Return);  // a return goes by the stack
        set[0] = {from, to};
        if (what == ArmBranch::Return) {
            right = core.returns[--core.top % kReturns] == to;
        } else if (what == ArmBranch::Indirect || what == ArmBranch::CallIndirect) {
            right = known;
        }
    }
    if (!met && !taken)
        std::swap(set[0], set[1]);
    if (right && known)
        return 0;
    core.counts.mispredicted++;
    return right ? kNoTarget : kMispredicted;
}

void ArmCaches::drop_code(unsigned n, std::optional<Addr> line) {
    Core& core = cores_[n];
    if (line) {
        if (Line* const l = find(core.code, *line / kLine)) {
            forget(core, *l, true);
            *l = Line();
        }
        return;
    }
    core.code.assign(core.code.size(), Line());
    std::fill(core.seen[2].begin(), core.seen[2].end(), 0);
    drop_branches(n);
}

void ArmCaches::set_shared(bool on) { shared_on_ = on; }

std::uint64_t ArmCaches::shared(unsigned event) const {
    const Shared& s = shared_counts_;
    const std::uint64_t by[] = {0,        s.evictions,       s.read_hits,  s.reads,   s.write_hits,
                                s.writes, s.written_through, s.fetch_hits, s.fetches, s.allocated};
    return event < std::size(by) ? by[event] : 0;
}

void ArmCaches::drop_shared(std::uint32_t ways) {
    for (std::size_t n = 0; n < shared_.size(); n++) {
        if (ways >> n % kSharedWays & 1)
            shared_[n] = SharedLine();
    }
}

void ArmCaches::drop_shared_line(Addr physical) {
    if (SharedLine* const l = find_shared(physical / kLine))
        *l = SharedLine();
}

void ArmCaches::clean_shared_line(Addr physical) {
    if (SharedLine* const l = find_shared(physical / kLine))
        l->dirty = false;
}

}  // namespace vitaemu
