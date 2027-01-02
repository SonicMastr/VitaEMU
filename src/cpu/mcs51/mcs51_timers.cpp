#include "cpu/mcs51/mcs51_timers.h"

#include <algorithm>
#include <utility>

namespace vitaemu {

namespace {
enum Register : Addr {
    kTcon = Mcs51::kSpecial + 0x88,
    kTmod = Mcs51::kSpecial + 0x89,
    kTl0 = Mcs51::kSpecial + 0x8A,
    kTl1 = Mcs51::kSpecial + 0x8B,
    kTh0 = Mcs51::kSpecial + 0x8C,
    kTh1 = Mcs51::kSpecial + 0x8D,
    kIe = Mcs51::kSpecial + 0xA8,
    kIp = Mcs51::kSpecial + 0xB8,
};

// Of TCON, for line n and timer n
constexpr std::uint8_t by_edge(unsigned n) { return static_cast<std::uint8_t>(0x01u << (2 * n)); }
constexpr std::uint8_t line_asks(unsigned n) { return static_cast<std::uint8_t>(0x02u << (2 * n)); }
constexpr std::uint8_t timer_runs(unsigned n) { return static_cast<std::uint8_t>(0x10u << (2 * n)); }
constexpr std::uint8_t timer_asks(unsigned n) { return static_cast<std::uint8_t>(0x20u << (2 * n)); }

constexpr std::uint8_t kGateOrPin = 0xCC;  // of TMOD: what makes a timer depend on a pin
constexpr std::uint8_t kAll = 0x80;        // of IE

// In the order of their urgency within a level: INT0, timer 0, INT1, timer 1
constexpr unsigned kSources = 4;
constexpr std::uint16_t vector_of(unsigned source) { return static_cast<std::uint16_t>(8 * source + 3); }
constexpr std::uint8_t asks(unsigned source) { return source & 1 ? timer_asks(source / 2) : line_asks(source / 2); }
}  // namespace

bool Mcs51Timers::runs(unsigned n) const { return control_ & timer_runs(n); }

// Mode 0 has 13 bits, of which the lower byte has 5; 1 has 16; 2 has 8 and begins again with the upper byte.
std::uint64_t Mcs51Timers::left(unsigned n) const {
    const Timer& timer = timers_[n];
    switch (mode(n)) {
    case 0: return 0x2000u - (timer.high << 5 | (timer.low & 0x1F));
    case 1: return 0x1'0000u - (timer.high << 8 | timer.low);
    default: return 0x100u - timer.low;
    }
}

void Mcs51Timers::count(unsigned n, std::uint64_t cycles) {
    Timer& timer = timers_[n];
    const std::uint64_t first = left(n);
    const bool over = cycles >= first;
    if (over)
        control_ |= timer_asks(n);
    if (mode(n) == 2) {
        const unsigned period = 0x100u - timer.high;
        timer.low = static_cast<std::uint8_t>(over ? timer.high + (cycles - first) % period : timer.low + cycles);
        return;
    }
    const unsigned low_bits = mode(n) ? 8 : 5;
    const std::uint64_t value = (timer.high << low_bits | (timer.low & ((1u << low_bits) - 1))) + cycles;
    timer.low = static_cast<std::uint8_t>(value & ((1u << low_bits) - 1));
    timer.high = static_cast<std::uint8_t>(value >> low_bits);
}

void Mcs51Timers::catch_up() {
    const std::uint64_t now = now_();
    const std::uint64_t cycles = now - std::exchange(seen_, now);
    for (unsigned n = 0; cycles && n < kTimers; n++) {
        if (runs(n))
            count(n, cycles);
    }
}

std::optional<std::uint64_t> Mcs51Timers::until_overflow() {
    catch_up();
    std::optional<std::uint64_t> out;
    for (unsigned n = 0; n < kTimers; n++) {
        if (runs(n))
            out = std::min(out.value_or(left(n)), left(n));
    }
    return out;
}

std::uint32_t Mcs51Timers::read(Addr offset, unsigned size) {
    catch_up();
    switch (offset) {
    case kTcon: return control_;
    case kTmod: return mode_;
    case kTl0:
    case kTl1: return timers_[offset - kTl0].low;
    case kTh0:
    case kTh1: return timers_[offset - kTh0].high;
    case kIe: return enabled_;
    case kIp: return urgent_;
    default: return others_.read(offset, size);
    }
}

void Mcs51Timers::write(Addr offset, unsigned size, std::uint32_t value) {
    catch_up();
    const auto byte = static_cast<std::uint8_t>(value);
    switch (offset) {
    case kTcon: control_ = byte; return;
    case kTmod:
        // Timers that count what comes from outside, and mode 3, which makes one of the two into two
        if (byte & kGateOrPin || (byte & 0x03) == 0x03 || (byte & 0x30) == 0x30)
            throw UnmappedOffset(name(), offset);
        mode_ = byte;
        return;
    case kTl0:
    case kTl1: timers_[offset - kTl0].low = byte; return;
    case kTh0:
    case kTh1: timers_[offset - kTh0].high = byte; return;
    case kIe: enabled_ = byte; return;
    case kIp: urgent_ = byte; return;
    default: others_.write(offset, size, value); return;
    }
}

void Mcs51Timers::set_line(unsigned n, bool active) {
    catch_up();
    const bool before = std::exchange(active_.at(n), active);
    if (active && !before && control_ & by_edge(n))
        control_ |= line_asks(n);
}

std::optional<Mcs51Interrupt> Mcs51Timers::highest() {
    catch_up();
    for (unsigned n = 0; n < active_.size(); n++) {
        if (control_ & by_edge(n))
            continue;  // that one was noted as it came
        control_ = static_cast<std::uint8_t>((control_ & ~line_asks(n)) | (active_[n] ? line_asks(n) : 0));
    }
    std::optional<Mcs51Interrupt> out;
    for (unsigned source = 0; enabled_ & kAll && source < kSources; source++) {
        const unsigned level = urgent_ >> source & 1;
        if (enabled_ >> source & 1 && control_ & asks(source) && (!out || level > out->level))
            out = {vector_of(source), level};
    }
    return out;
}

// What a line asks for by its level it goes on asking for.
void Mcs51Timers::accept(std::uint16_t vector) {
    const unsigned source = vector / 8u;
    if (source & 1 || control_ & by_edge(source / 2))
        control_ &= static_cast<std::uint8_t>(~asks(source));
}

void Mcs51Timers::reset() {
    seen_ = now_();
    timers_ = {};
    control_ = mode_ = enabled_ = urgent_ = 0;
}

}  // namespace vitaemu
