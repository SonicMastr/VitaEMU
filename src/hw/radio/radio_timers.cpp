#include "hw/radio/radio_timers.h"

#include <string>

namespace vitaemu {

namespace {
enum Register : Addr {
    kReload = 0x00,  // one for each timer
    kControl = 0x10,
    kCount = 0x14,  // likewise
    kStatus = 0x24,
    kEnable = 0x28,
    kDivider = 0x2C,  // two
    kEnd = 0x34,
};
enum Option : unsigned { kAgain = 0, kRuns = 1, kDivided = 3 };  // four bits of the control register for each timer

constexpr Picoseconds kClock = 125'000;  // 8 MHz
}  // namespace

Picoseconds RadioTimers::tick(unsigned n) const { return kClock * (std::uint64_t{dividers_[n ? 1 : 0]} + 1); }

std::uint32_t RadioTimers::count(unsigned n) const {
    const Timer& timer = timers_[n];
    if (!timer.runs)
        return timer.from;
    return timer.from - static_cast<std::uint32_t>((wires_.now() - timer.since) / tick(n));
}

void RadioTimers::begin(unsigned n, std::uint32_t from) {
    halt(n);
    if (!option(n, kDivided)) {
        wires_.diag.stop("radio chip", "timer " + std::to_string(n) + " without its divider");
        return;
    }
    Timer& timer = timers_[n];
    timer.from = from;
    timer.since = wires_.now();
    timer.runs = true;
    timer.event = wires_.later((std::uint64_t{from} + 1) * tick(n), [this, n] { expire(n); });
}

void RadioTimers::halt(unsigned n) {
    Timer& timer = timers_[n];
    timer.from = count(n);
    timer.runs = false;
    wires_.scheduler.cancel(std::exchange(timer.event, 0));
}

void RadioTimers::expire(unsigned n) {
    Timer& timer = timers_[n];
    timer.event = 0;
    timer.runs = false;
    timer.from = 0;
    status_ |= 1u << n;
    if (option(n, kAgain)) {
        begin(n, timer.reload);
    } else {
        control_ &= ~(1u << (4 * n + kRuns));
    }
    lines();
}

void RadioTimers::lines() const {
    for (unsigned n = 0; n < kTimers; n++)
        wires_.irq(static_cast<unsigned>(RadioLine::Timer0) + n, (status_ & enabled_) >> n & 1);
}

void RadioTimers::control(std::uint32_t value) {
    control_ = value & 0xFFFF;
    for (unsigned n = 0; n < kTimers; n++) {
        if (option(n, kRuns) == timers_[n].runs)
            continue;
        if (option(n, kRuns)) {
            begin(n, timers_[n].reload);
        } else {
            halt(n);
        }
    }
}

std::uint32_t RadioTimers::read(Addr offset, unsigned size) {
    if (size != 4 || offset % 4 || offset >= kEnd)
        throw UnmappedOffset(name(), offset);
    switch (offset) {
    case kControl: return control_;
    case kStatus: return status_;
    case kEnable: return enabled_;
    default: break;
    }
    if (offset >= kDivider)
        return dividers_[(offset - kDivider) / 4];
    return offset >= kCount ? count((offset - kCount) / 4) : timers_[offset / 4].reload;
}

void RadioTimers::write(Addr offset, unsigned size, std::uint32_t value) {
    if (size != 4 || offset % 4 || offset >= kEnd || (offset >= kCount && offset < kStatus))
        throw UnmappedOffset(name(), offset);
    switch (offset) {
    case kControl: control(value); return;
    case kStatus: status_ &= value; break;
    case kEnable: enabled_ = value & ((1u << kTimers) - 1); break;
    default:
        if (offset >= kDivider) {
            dividers_[(offset - kDivider) / 4] = value;
            return;
        }
        timers_[offset / 4].reload = value;
        if (timers_[offset / 4].runs)
            begin(offset / 4, value);
        return;
    }
    lines();
}

void RadioTimers::reset() {
    for (Timer& timer : timers_) {
        wires_.scheduler.cancel(timer.event);
        timer = {};
    }
    dividers_ = {};
    control_ = status_ = enabled_ = 0;
    lines();
}

}  // namespace vitaemu
