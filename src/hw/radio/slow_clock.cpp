#include "hw/radio/slow_clock.h"

#include <initializer_list>
#include <map>
#include <utility>

#include "hw/radio/radio_clocks.h"

namespace vitaemu {

namespace {
enum Register : Addr {
    kAwoken = 0x00,
    kControl = 0x04,
    kMode = 0x08,
    kCrystalCycles = 0x24,  // what was measured: so many of the crystal's in
    kTicks = 0x2C,          // so many of these
    kExtent = 0x30,         // of the crystal's cycles, at least
    kNow = 0x34,
    kState = 0x38,
    kCount = 0x8C,
    kReload = 0x90,
};

constexpr std::uint32_t kMeasure = 1u << 15;    // in the control register
constexpr std::uint32_t kCountsDown = 1u << 5;  // in the mode register
// The state: a measurement is through, and both multipliers are ready
constexpr std::uint32_t kMeasured = 1, kReady = 1u << 1 | 1u << 3;

constexpr std::uint64_t kCrystalHz = std::uint64_t{RadioClocks::kCrystal} * 100'000;
constexpr Picoseconds kSecond = 1'000'000'000'000;

std::map<Addr, RegisterList::Kind> registers() {
    using Kind = RegisterList::Kind;
    std::map<Addr, Kind> out;
    for (const Addr at : {0x04, 0x08, 0x0C, 0x10, 0x14, 0x18, 0x1C, 0x20, 0x30,  0x3C, 0x80,
                          0x84, 0x90, 0x94, 0x98, 0xA0, 0xA4, 0xC0, 0xC4, 0x100, 0x104})
        out.emplace(at, Kind::ReadWrite);
    for (const Addr at : {kAwoken, kCrystalCycles, kTicks, kNow, kState, kCount})
        out.emplace(at, Kind::ReadZero);
    return out;
}
}  // namespace

SlowClock::SlowClock(RadioWires& wires, std::function<void()> wake)
    : RegisterList("radio chip slow clock", registers()), wires_(wires), wake_(std::move(wake)) {}

// Ticks since the beginning of time, in whole seconds and the rest: the product of both would not fit.
std::uint64_t SlowClock::ticks() const {
    const Picoseconds now = wires_.now();
    return now / kSecond * kRate + now % kSecond * kRate / kSecond;
}

Picoseconds SlowClock::until(std::uint64_t tick) const {
    const Picoseconds at = tick / kRate * kSecond + (tick % kRate * kSecond + kRate - 1) / kRate;
    return at - wires_.now();
}

void SlowClock::measure() {
    wires_.scheduler.cancel(measurement_);
    measured_ = false;
    units_ = static_cast<std::uint32_t>((peek(kExtent) * kRate + kCrystalHz - 1) / kCrystalHz);
    measurement_ = wires_.later(until(ticks() + units_ + 1), [this] {
        measurement_ = 0;
        measured_ = true;
    });
}

void SlowClock::count_down() {
    wires_.scheduler.cancel(countdown_);
    ends_ = ticks() + peek(kReload);
    countdown_ = wires_.later(until(ends_ + 1), [this] {
        countdown_ = 0;
        wake_();
    });
}

std::uint32_t SlowClock::read(Addr offset, unsigned size) {
    const std::uint32_t kept = RegisterList::read(offset, size);
    switch (offset) {
    case kCrystalCycles: return static_cast<std::uint32_t>(units_ * kCrystalHz / kRate);
    case kTicks: return units_;
    case kNow: return static_cast<std::uint32_t>(ticks());
    case kState: return kReady | (measured_ ? kMeasured : 0);
    case kCount: return countdown_ ? static_cast<std::uint32_t>(ends_ - ticks()) : 0;
    default: return kept;
    }
}

void SlowClock::write(Addr offset, unsigned size, std::uint32_t value) {
    const std::uint32_t before = peek(offset);
    RegisterList::write(offset, size, value);
    const std::uint32_t begun = value & ~before;
    const std::uint32_t ended = before & ~value;
    if (offset == kControl) {
        if (begun & kMeasure)
            measure();
        if (ended & kMeasure)
            measured_ = false;
    } else if (offset == kMode) {
        if (begun & kCountsDown)
            count_down();
        if (ended & kCountsDown)
            wires_.scheduler.cancel(std::exchange(countdown_, 0));
    }
}

void SlowClock::stop() {
    wires_.scheduler.cancel(std::exchange(measurement_, 0));
    wires_.scheduler.cancel(std::exchange(countdown_, 0));
}

void SlowClock::reset() {
    RegisterList::reset();
    stop();
    units_ = 0;
    measured_ = false;
}

}  // namespace vitaemu
