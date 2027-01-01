#include "hw/radio/radio_pins.h"

namespace vitaemu {

namespace {
constexpr Addr kSwitches = 0x008;                // so many at the beginning, for the bus that all this is behind
constexpr Addr kPins = 0x200, kPinsEnd = 0x278;  // what each is for, whether it is let go, its level
constexpr Addr kOnce = 0x400, kOnceEnd = 0x440;  // two bytes in every word
constexpr Addr kOnceControl = 0x604, kOnceCommand = 0x608;

constexpr bool within(Addr offset, Addr begin, Addr end) { return offset >= begin && offset < end; }
}  // namespace

std::uint32_t& RadioPins::reg(Addr offset) {
    if (offset % 4 ||
        (offset >= kSwitches && !within(offset, kPins, kPinsEnd) && offset != kOnceControl && offset != kOnceCommand))
        throw UnmappedOffset(name(), offset);
    return registers_[offset / 4];
}

std::uint32_t RadioPins::read(Addr offset, unsigned /*size*/) {
    return within(offset, kOnce, kOnceEnd) && offset % 4 == 0 ? 0 : reg(offset);
}

void RadioPins::write(Addr offset, unsigned /*size*/, std::uint32_t value) { reg(offset) = value; }

}  // namespace vitaemu
