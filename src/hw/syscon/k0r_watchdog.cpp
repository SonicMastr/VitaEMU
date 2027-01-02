#include "hw/syscon/k0r_watchdog.h"

#include "common/bytes.h"

namespace vitaemu {
namespace {

constexpr std::uint32_t kWdte = 0xFFFAB;
constexpr std::uint16_t kFood = 0xAC;
constexpr std::uint16_t kInterrupt = 0x04;
constexpr std::uint8_t kAsks = 0x80, kOn = 0x10, kRunsAsleep = 0x01;
constexpr unsigned kCounts[] = {10, 11, 12, 13, 15, 17, 18, 20};  // it runs out after 2 to so many
// The maker promises 216 to 264 kHz.
constexpr std::uint64_t kClockHz = 240'000, kSecond = 1'000'000'000'000;

constexpr Picoseconds time_of(std::uint8_t option) { return (kSecond << kCounts[option >> 1 & 7]) / kClockHz; }

// How long it may not be fed yet: none, one, two or three quarters of its time.
constexpr Picoseconds closed_of(std::uint8_t option) { return time_of(option) / 4 * (3 - (option >> 5 & 3)); }

}  // namespace

K0rWatchdog::K0rWatchdog(K0rRegisters& registers, K0rInterruptUnit& interrupts, Scheduler& scheduler,
                         std::uint8_t option)
    : registers_(registers),
      interrupts_(interrupts),
      scheduler_(scheduler),
      on_(option & kOn),
      asks_(option & kAsks),
      time_(time_of(option)),
      closed_(closed_of(option)) {
    if (on_ && !(option & kRunsAsleep))
        throw FormatError("the syscon's watchdog is to stand still while the chip sleeps, which is not modelled");
    const std::uint16_t reads = on_ ? 0x9A : 0x1A;
    registers_.add(kWdte, {.name = "WDTE",
                           .reset = reads,
                           .read = [reads] { return reads; },
                           .write = [this](std::uint16_t value, std::uint16_t) { written(value); }});
}

void K0rWatchdog::start() {
    if (!on_)
        return;
    fed_ = scheduler_.now();
    wait();
}

void K0rWatchdog::written(std::uint16_t value) {
    if (value != kFood) {
        reset_chip("the program resets itself through its watchdog");
        return;
    }
    if (!on_)
        return;
    const Picoseconds now = scheduler_.now();
    if (!first_ && now - fed_ < closed_) {
        reset_chip("the watchdog is fed too early, and the chip resets");
        return;
    }
    fed_ = now;
    first_ = asked_ = false;
}

// A program feeds it far more often than it runs out: `event_` stays where it was, and that is never too late.
void K0rWatchdog::wait() {
    const Picoseconds next = fed_ + (asks_ && !asked_ ? time_ / 4 * 3 : time_);
    event_ = scheduler_.schedule(next - scheduler_.now(), [this] { look(); });
}

void K0rWatchdog::look() {
    const Picoseconds passed = scheduler_.now() - fed_;
    if (passed >= time_) {
        event_ = 0;
        reset_chip("nobody feeds the watchdog, and the chip resets");
        return;
    }
    if (asks_ && !asked_ && passed >= time_ / 4 * 3) {
        asked_ = true;
        interrupts_.request(kInterrupt);
    }
    wait();
}

void K0rWatchdog::reset_chip(const char* why) { registers_.unsupported(kWdte, why); }

void K0rWatchdog::state(State& s) {
    s.value(fed_);
    s.value(first_);
    s.value(asked_);
    s.event(scheduler_, event_, [this] { look(); });
}

}  // namespace vitaemu
