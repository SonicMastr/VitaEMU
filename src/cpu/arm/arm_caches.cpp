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

// The bytes of a line from this address on, by a bit for each
constexpr std::uint32_t bytes_of(Addr at, std::size_t size) {
    return static_cast<std::uint32_t>((std::uint64_t{1} << size) - 1) << at % ArmCaches::kLine;
}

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
    for (Cache* const cache : {&c.data, &c.code}) {
        for (Line& l : *cache)
            gone(std::exchange(l, Line()).line);
    }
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
    if (check_)
        check_->forget();
    for (unsigned n = 0; n < kCores; n++)
        reset(n);
    shared_.assign(std::size_t{kSharedWays} * kSharedSets, SharedLine());
    shared_random_ = 0x2545'F491;
    shared_on_ = false;
    lock_shared(0, 0);
}

ArmCaches::Line* ArmCaches::find(Cache& cache, std::uint32_t line) {
    Line* const set = &cache[line % kSets * kWays];
    for (Line* l = set; l != set + kWays; l++) {
        if (l->line == line)
            return l;
    }
    return nullptr;
}

// The core does not find the line with this tag by itself any longer.
void ArmCaches::no_longer(std::uint32_t& seen, std::uint32_t& tag) {
    if (tag && (seen & ~kWatched) == tag)
        seen = 0;
    tag = 0;
}

void ArmCaches::forget(Core& core, Line& line, bool code) {
    for (unsigned n = 0; n < (code ? 1u : 2u); n++)
        no_longer(core.seen[code ? 2 : n][line.place[n]], line.tag[n]);
}

// From now on the core finds the line there by itself: at one address of those it may have.
void ArmCaches::note(unsigned n, Line& line, const Touch& t, unsigned which) {
    std::vector<std::uint32_t>& seen = cores_[n].seen[which];
    std::uint32_t& tag = line.tag[which & 1];
    std::uint32_t& place = line.place[which & 1];
    no_longer(seen[place], tag);
    tag = t.tag;
    place = t.address / kLine % kSeen;
    seen[place] = watches(n, line.line, which) ? tag | kWatched : tag;
}

bool ArmCaches::watches(unsigned n, std::uint32_t line, unsigned which) const {
    return check_ && (which == 2 ? check_->watches_code(n, line) : check_->watches_data(line));
}

// Whoever has the line is to tell of each access to it, as data and code or as code alone.
void ArmCaches::watch(std::uint32_t line, bool data) {
    const auto watched = [](std::uint32_t& seen, std::uint32_t tag) {
        if (tag && seen == tag)
            seen |= kWatched;
    };
    for (Core& core : cores_) {
        if (const Line* const l = data ? find(core.data, line) : nullptr) {
            for (unsigned n = 0; n < 2; n++)
                watched(core.seen[n][l->place[n]], l->tag[n]);
        }
        if (const Line* const l = find(core.code, line))
            watched(core.seen[2][l->place[0]], l->tag[0]);
    }
}

ArmCaches::Line& ArmCaches::make_room(unsigned n, Cache& cache, std::uint32_t line, bool code, std::uint64_t at) {
    Core& core = cores_[n];
    Line* const set = &cache[line % kSets * kWays];
    Line* goes = std::find_if(set, set + kWays, [](const Line& l) { return l.line == kNone; });
    if (goes == set + kWays) {
        core.random = turn(core.random);
        goes = set + core.random % kWays;
        forget(core, *goes, code);
        if (written(goes->state) && !code) {
            core.counts.evictions++;
            wrote(core, goes->line, goes_back(goes->line, goes->outer) ? write_back_ : 0, at);
        }
    }
    gone(std::exchange(*goes, Line()).line);
    goes->line = line;
    return *goes;
}

ArmCaches::SharedLine* ArmCaches::find_shared(std::uint32_t line) {
    SharedLine* const set = &shared_[line % kSharedSets * kSharedWays];
    SharedLine* const l = std::find_if(set, set + kSharedWays, [&](const SharedLine& s) { return s.line == line; });
    return l == set + kSharedWays ? nullptr : l;
}

// A line goes from a first cache to the level 2 cache or, if there is none for it, to the memory: whether something
// goes there.
bool ArmCaches::goes_back(std::uint32_t line, bool outer) {
    bool threw_out_dirty = false;
    const bool shared = outer && in_shared(line, true, false, threw_out_dirty).is;
    if (check_)
        check_->data_back(line, shared);
    return threw_out_dirty || !shared;
}

ArmCacheCheck::Where ArmCaches::where(std::uint32_t line) {
    ArmCacheCheck::Where where;
    where.shared = shared_on_ && find_shared(line);
    for (unsigned n = 0; n < kCores; n++) {
        where.data |= find(cores_[n].data, line) != nullptr;
        where.code[n] = find(cores_[n].code, line) != nullptr;
    }
    return where;
}

// A cache no longer has the line.
void ArmCaches::gone(std::uint32_t line) {
    if (check_ && check_->knows(line))
        check_->dropped(line, where(line));
}

// Looks for the line in the level 2 cache, which has it afterwards if there is a way for it.
ArmCaches::InShared ArmCaches::in_shared(std::uint32_t line, bool write, bool fetch, bool& threw_out_dirty) {
    if (!shared_on_)
        return {false, false};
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
        const std::uint32_t locked = fetch ? locked_to_code_ : locked_to_data_;
        if (locked == kEveryWay)
            return {false, false};
        SharedLine* const set = &shared_[line % kSharedSets * kSharedWays];
        const auto open = [&](const SharedLine& s) { return !(locked >> (&s - set) & 1); };
        l = std::find_if(set, set + kSharedWays, [&](const SharedLine& s) { return s.line == kNone && open(s); });
        if (l == set + kSharedWays) {
            shared_random_ = turn(shared_random_);
            l = set + shared_random_ % kSharedWays;
            while (!open(*l))
                l = l + 1 == set + kSharedWays ? set : l + 1;
            shared_counts_.evictions++;
            threw_out_dirty = l->dirty;
            if (check_ && l->dirty)
                check_->shared_back(l->line);
        }
        shared_counts_.allocated++;
        gone(std::exchange(*l, SharedLine{line, false}).line);
        if (check_)
            check_->to_shared(line);
    }
    l->dirty |= write;
    return {there, true};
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
                no_longer(has.seen[1][l->place[1]], l->tag[1]);
                l->state = written(l->state) ? State::Owned : State::Shared;
            }
        }
    }
    bool dirty = false;
    core.counts.asked_others += !fetch;
    core.counts.others_had += found;
    const InShared shared =
        !found && outer ? in_shared(line, false, fetch, dirty) : InShared{false, outer && shared_on_};
    if (check_ && fetch) {
        check_->to_code(n, line, shared.is);
    } else if (check_ && !found && !find(core.data, line)) {
        check_->to_data(line, shared.is);
        for (const Core& writes : cores_) {  // what still waits beside a cache is on its way there
            for (const Store& s : writes.stores) {
                if (s.line == line)
                    check_->written(line, s.bytes);
            }
        }
    }
    const bool here = own && find(core.data, line);  // it only has to become the core's own
    if (found || shared.was || here) {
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
        if (check_)
            check_->written(line, s.bytes);
        s.done = wrote(core, line, goes_back(line, s.outer) ? write_whole_ : 0, at);
        gone(line);
        return;
    }
    core.counts.data_misses++;
    s.done = fill(n, line, true, false, s.outer, at);
    if (check_)
        check_->written(line, s.bytes);
    Line& l = make_room(n, core.data, line, false, at);
    l.ready = s.done;
    l.state = State::Modified;
    l.outer = s.outer;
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
            note(n, *l, t, 0);
            return 0;
        }
        if (t.what == Access::Load) {  // nothing gets ahead of one whose line is on its way
            const std::uint64_t wait = l->ready - t.at;
            core.stall_from = core.stall_until = 0;
            core.counts.load_waits += wait;
            note(n, *l, t, 0);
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
        l->outer = (t.memory & kOuter) != 0;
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
    Line* l = find(core.data, line);
    std::uint64_t wait = 0;
    if (l && (l->state == State::Shared || l->state == State::Owned)) {  // the others are to drop theirs
        Store& s =
            *std::ranges::min_element(core.stores, [](const Store& a, const Store& b) { return a.done < b.done; });
        wait = s.done > t.at ? s.done - t.at : 0;
        send(n, s, t.at);
        l = find(core.data, line);  // unless it had to make room for that one
        if (l)
            s.done = l->ready = fill(n, line, true, false, false, t.at + wait);
    }
    if (l) {
        l->state = State::Modified;
        if (l->ready <= t.at)
            note(n, *l, t, 1);
        core.counts.store_waits += wait;
        return static_cast<unsigned>(wait);
    }
    const std::uint32_t bytes = bytes_of(t.physical, t.size);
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
    wait = free->done > t.at ? free->done - t.at : 0;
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
        const std::uint64_t ready = fill(n, line + ahead, false, true, t.memory & kOuter, t.at);
        make_room(n, core.code, line + ahead, true, t.at).ready = ready;
    }
    Line* const l = find(core.code, line);  // the lines ahead are in other sets
    const auto wait = static_cast<unsigned>(l->ready > t.at ? l->ready - t.at : 0);
    core.counts.code_waits += wait;
    note(n, *l, t, 2);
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
            if (tagged(seen & ~kWatched) >> up == page)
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
    if (!written(line.state))
        return;
    goes_back(line.line, line.outer);
    line.state = line.state == State::Owned ? State::Shared : State::Exclusive;
    no_longer(cores_[n].seen[1][line.place[1]], line.tag[1]);
}

unsigned ArmCaches::touch(unsigned n, const Touch& told) {
    Core& core = cores_[n];
    Touch t = told;
    if (const auto which = static_cast<unsigned>(t.what); check_ && which < core.seen.size()) {
        std::uint32_t& seen = core.seen[which][t.address / kLine % kSeen];
        if (seen == (t.tag | kWatched)) {  // the core would not have asked
            tell_check(n, t);
            if (!watches(n, t.physical / kLine, which))
                seen = t.tag;
            return 0;
        }
    }
    switch (t.what) {
    case Access::Fetch:
    case Access::Load:
    case Access::Preload:
    case Access::Store: {
        const unsigned found = translate(n, t);
        t.at += found;
        const bool kept = (t.memory & kDataOn) && (t.memory & kNormal) && (t.memory & kInner);
        if (t.what == Access::Fetch) {
            const unsigned waited = fetch(n, t);
            if (check_)
                tell_check(n, t);
            return found + waited;
        }
        if (!kept) {
            if (check_ && t.what != Access::Preload)
                past_the_caches(t.physical, t.size, t.what == Access::Store, Via::Memory, {{}, n, t.pc});
            return found + (t.what == Access::Preload ? 0 : not_kept(n, t));
        }
        const unsigned waited = t.what == Access::Store ? store(n, t) : load(n, t);
        if (check_)
            tell_check(n, t);
        return found + waited;
    }
    case Access::Barrier: return barrier(n, t);
    case Access::Way: {
        // Bits 31 and 30 are the way, from 5 on the set.
        if (t.address & 0xE)  // of another level
            return 0;
        for (Store& s : core.stores)
            send(n, s, t.at);
        Line& l = core.data[t.address / kLine % kSets * kWays + (t.address >> 30)];
        if (l.line == kNone)
            return 0;
        const bool goes = (t.slack & 1) && written(l.state);
        if (goes)
            clean(n, l);
        if (t.slack & 2) {
            forget(core, l, false);
            gone(std::exchange(l, Line()).line);
        }
        return goes ? kSharedWrite : 0;
    }
    default: break;
    }
    // By address: in every core, and the core's own stores before it are there by then
    for (Store& s : core.stores) {
        if (s.line == t.physical / kLine)
            send(n, s, t.at);
    }
    unsigned took = 0;
    for (unsigned other = 0; other < kCores; other++) {
        if (Line* const l = find(cores_[other].data, t.physical / kLine)) {
            if (t.what != Access::Drop && written(l->state)) {
                clean(other, *l);
                took = kSharedWrite;
            }
            if (t.what != Access::Clean) {
                forget(cores_[other], *l, false);
                gone(std::exchange(*l, Line()).line);
            }
        }
    }
    return took;
}

void ArmCaches::preload(unsigned n, std::uint32_t line, std::uint64_t at) {
    Core& core = cores_[n];
    bool dirty = false;
    if (!shared_on_ || in_shared(line, false, false, dirty).was)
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
            gone(std::exchange(*l, Line()).line);
        }
        return;
    }
    for (Line& l : core.code)
        gone(std::exchange(l, Line()).line);
    std::ranges::fill(core.seen[2], 0);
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
            gone(std::exchange(shared_[n], SharedLine()).line);
    }
}

void ArmCaches::clean_shared(std::uint32_t ways) {
    for (std::size_t n = 0; n < shared_.size(); n++) {
        if (ways >> n % kSharedWays & 1)
            clean_shared_line(shared_[n]);
    }
}

void ArmCaches::drop_shared_line(Addr physical) {
    if (SharedLine* const l = find_shared(physical / kLine))
        gone(std::exchange(*l, SharedLine()).line);
}

void ArmCaches::clean_shared_line(Addr physical) {
    if (SharedLine* const l = find_shared(physical / kLine))
        clean_shared_line(*l);
}

void ArmCaches::drop_shared_entry(unsigned set, unsigned way) {
    gone(std::exchange(shared_[set * kSharedWays + way], SharedLine()).line);
}

void ArmCaches::clean_shared_entry(unsigned set, unsigned way) { clean_shared_line(shared_[set * kSharedWays + way]); }

void ArmCaches::lock_shared(std::uint32_t data, std::uint32_t code) {
    locked_to_data_ = data;
    locked_to_code_ = code;
}

void ArmCaches::clean_shared_line(SharedLine& line) {
    if (std::exchange(line.dirty, false) && check_)
        check_->shared_back(line.line);
}

void ArmCaches::set_check(ArmCacheCheck* check) {
    check_ = check;
    for (Core& core : cores_) {  // from now on it is to hear of each line
        for (std::vector<std::uint32_t>& seen : core.seen)
            std::ranges::fill(seen, 0);
    }
}

void ArmCaches::tell_check(unsigned n, const Touch& t) {
    const std::uint32_t line = t.physical / kLine;
    const std::uint32_t bytes = bytes_of(t.physical, t.size);
    const ArmCacheCheck::Who who{{}, n, t.pc};
    if (t.what == Access::Load)
        check_->load(line, bytes, who);
    if (t.what == Access::Fetch && (t.memory & kFetchOn) && (t.memory & kInner))
        check_->run(line, who);
    if (t.what != Access::Store)
        return;
    check_->store(line, bytes, who);
    watch(line, false);
}

void ArmCaches::past_the_caches(Addr addr, std::size_t size, bool write, Via via, const ArmCacheCheck::Who& who) {
    if (!write && via == Via::Caches)
        return;  // it finds what everyone finds
    for (std::size_t done = 0; done < size;) {
        const Addr at = addr + static_cast<Addr>(done);
        const std::uint32_t line = at / kLine;
        const std::size_t here = std::min<std::size_t>(size - done, kLine - at % kLine);
        done += here;
        if (!write) {
            check_->load_past(line, bytes_of(at, here), who);
            continue;
        }
        check_->store_past(line, bytes_of(at, here), via, who, where(line));
        watch(line, true);
    }
}

}  // namespace vitaemu
