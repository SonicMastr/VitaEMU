#include "hw/radio/radio_baseband.h"

namespace vitaemu {

namespace {
enum Register : unsigned {
    kVersion = 0x000,
    kSubversion = 0x001,
    kClock = 0x10D,
    kMeasure = 0x3B7,  // bit 7 begins; then the value that a search in the radio has come to
    kMeasured = 0x3B8,
};

constexpr std::uint8_t kAsked = 1u << 7, kRuns = 1u << 6;  // of the clock
constexpr std::uint8_t kDone = 1u << 7;
}  // namespace

std::uint32_t RadioBaseband::read(Addr offset, unsigned /*size*/) {
    if (offset % 4)
        throw UnmappedOffset(name(), offset);
    const unsigned n = offset / 4;
    const std::uint8_t value = registers_[n];
    switch (n) {
    case kClock: return (value & ~kRuns) | (value & kAsked ? kRuns : 0);
    case kMeasured: return (value & ~kDone) | (measured_ ? kDone : 0);
    default: return value;
    }
}

void RadioBaseband::write(Addr offset, unsigned /*size*/, std::uint32_t value) {
    if (offset % 4)
        throw UnmappedOffset(name(), offset);
    const unsigned n = offset / 4;
    if (n == kVersion || n == kSubversion)
        return;
    registers_[n] = static_cast<std::uint8_t>(value);
    if (n == kMeasure)
        measured_ = value & kDone;
}

void RadioBaseband::reset() {
    registers_ = {};
    measured_ = false;
}

}  // namespace vitaemu
