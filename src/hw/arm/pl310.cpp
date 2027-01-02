#include "hw/arm/pl310.h"

#include <algorithm>
#include <limits>
#include <optional>

namespace vitaemu {

namespace {
constexpr Addr kCacheId = 0x000, kControl = 0x100;
constexpr std::uint32_t kCacheIdValue = 0x410000C7;  // docs/STANDINS.md, 56

// The event counters. They count requests that reach the level 2 cache and what becomes of them.
// Without such a cache they stand at what was written (docs/STANDINS.md, 320).
constexpr Addr kCounterControl = 0x200, kEvent1 = 0x204, kEvent0 = 0x208, kCounter1 = 0x20C, kCounter0 = 0x210;
constexpr std::uint32_t kCount = 1, kClear0 = 2, kClear1 = 4;
constexpr std::uint32_t kCounterMost = std::numeric_limits<std::uint32_t>::max();
bool is_counter(Addr o) { return o == kCounter1 || o == kCounter0; }

// The interrupts: bit 0 is the counters', the others are of errors, which do not happen.
constexpr Addr kMask = 0x214, kMasked = 0x218, kRaw = 0x21C, kClear = 0x220;
constexpr std::uint32_t kInterrupts = 0x1FF, kCounted = 1;
constexpr std::uint32_t kAtEach = 1, kAtTheEnd = 2;  // when a counter asks for it: bits 1:0 of what it counts

// The ways that nothing new goes to, for data and for code. One pair is for everybody; the seven after it are only
// there if the cores' requests can be told apart, which of the console's is not known.
constexpr Addr kLockData = 0x900, kLockCode = 0x904, kLockEnd = 0x940;
constexpr std::uint32_t kWays = 0xFFFF;

// The bits of a setting that stay as they are written, or nothing if it is none.
std::optional<std::uint32_t> kept(Addr o) {
    switch (o) {
    case kControl:  // bit 0 turns the cache on
    case 0x104:     // auxiliary control
    case 0x108:     // tag RAM latency
    case 0x10C:     // data RAM latency
    case 0xF60:     // prefetch control
    case 0xF80:     // power control
        return ~0u;
    case kEvent1:
    case kEvent0: return 0x3F;
    case kLockData:
    case kLockCode: return kWays;
    case kMask: return kInterrupts;
    default: return std::nullopt;
    }
}
}  // namespace

// Reading the register of one of these says whether it is still at work: never.
struct Pl310::Operation {
    enum class Of { Nothing, Line, Entry, Ways };
    Addr at;
    Of of;
    bool cleans, drops;
};

const Pl310::Operation* Pl310::operation(Addr offset) {
    using enum Operation::Of;
    static constexpr Operation kOperations[] = {
        {0x730, Nothing, false, false},                               // sync
        {0x770, Line, false, true},                                   // by its physical address
        {0x77C, Ways, false, true},                                   // by a bit for each
        {0x7B0, Line, true, false},     {0x7B8, Entry, true, false},  // by its set and way
        {0x7BC, Ways, true, false},     {0x7F0, Line, true, true},
        {0x7F8, Entry, true, true},     {0x7FC, Ways, true, true},
    };
    const auto* const it = std::ranges::find(kOperations, offset, &Operation::at);
    return it == std::end(kOperations) ? nullptr : it;
}

void Pl310::operate(const Operation& operation, std::uint32_t value) const {
    const auto tell = [&](const auto& clean, const auto& drop, auto... what) {
        if (operation.cleans && clean)
            clean(what...);
        if (operation.drops && drop)
            drop(what...);
    };
    switch (operation.of) {
    case Operation::Of::Nothing: break;
    case Operation::Of::Line: tell(on_clean_line, on_drop_line, value); break;
    case Operation::Of::Entry:  // 16 ways of 4096 lines
        tell(on_clean_entry, on_drop_entry, value >> 5 & 0xFFF, value >> 28);
        break;
    case Operation::Of::Ways: tell(on_clean_ways, on_drop_ways, value & kWays); break;
    }
}

void Pl310::reset() {
    settings_.clear();
    report();
}

void Pl310::report() const {
    if (on_control)
        on_control(setting(kControl) & 1);
    if (on_lock)
        on_lock(setting(kLockData), setting(kLockCode));
}

std::uint32_t Pl310::setting(Addr offset) const {
    const auto it = settings_.find(offset);
    return it == settings_.end() ? 0 : it->second;
}

std::uint64_t Pl310::so_far(const Counter& c) const {
    const unsigned event = setting(c.event) >> 2 & 0xF;
    return count && event ? count(event) : 0;
}

// Brings a counter up to now. It stops at its end.
void Pl310::settle(Counter& c) {
    const std::uint64_t now = so_far(c);
    const std::uint64_t more = now - c.at;
    c.at = now;
    if (!setting(kCounterControl) || !more)
        return;
    const std::uint64_t sum = setting(c.of) + more;
    settings_[c.of] = static_cast<std::uint32_t>(std::min<std::uint64_t>(sum, kCounterMost));
    const std::uint32_t asks = setting(c.event) & 3;
    if (asks == kAtEach || (asks == kAtTheEnd && sum > kCounterMost))
        settings_[kRaw] |= kCounted;
}

void Pl310::settle() {
    for (Counter& c : counters_)
        settle(c);
}

std::uint32_t Pl310::read(Addr offset, unsigned size) {
    if (size != 4)
        throw UnmappedOffset(name(), offset);
    if (offset == kCacheId)
        return kCacheIdValue;
    if (operation(offset))
        return 0;
    settle();
    if (offset == kMasked)
        return setting(kRaw) & setting(kMask);
    if (!kept(offset) && !is_counter(offset) && offset != kCounterControl && offset != kRaw)
        throw UnmappedOffset(name(), offset);
    return setting(offset);
}

void Pl310::write(Addr offset, unsigned size, std::uint32_t value) {
    if (size != 4)
        throw UnmappedOffset(name(), offset);
    if (const Operation* const asked = operation(offset)) {
        operate(*asked, value);
        return;
    }
    settle();
    if (offset == kCounterControl && !(value & ~(kCount | kClear0 | kClear1))) {
        if (value & kClear0)
            settings_[kCounter0] = 0;
        if (value & kClear1)
            settings_[kCounter1] = 0;
        settings_[offset] = value & kCount;
        return;
    }
    if (is_counter(offset)) {  // written only while they are off
        if (!setting(kCounterControl))
            settings_[offset] = value;
        return;
    }
    if (offset == kClear) {
        settings_[kRaw] &= ~value;
        return;
    }
    if (offset > kLockCode && offset < kLockEnd && !value)  // it is so in any case
        return;
    const std::optional<std::uint32_t> bits = kept(offset);
    const bool event = offset == kEvent0 || offset == kEvent1;
    // Which of the console's interrupts the counters' would be is not known.
    if (!bits || (event && value & ~*bits) || (offset == kMask && value & kCounted))
        throw UnmappedOffset(name(), offset);
    settings_[offset] = value & *bits;
    for (Counter& c : counters_)
        c.at = so_far(c);
    if (offset == kControl || offset == kLockData || offset == kLockCode)
        report();
}

}  // namespace vitaemu
