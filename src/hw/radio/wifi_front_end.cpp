#include "hw/radio/wifi_front_end.h"

#include <algorithm>
#include <cstdlib>

#include "cpu/mcs51/mcs51.h"

namespace vitaemu {

namespace {
constexpr Addr kRadio = 0xF000;  // where the registers are in the external memory

enum Register : std::uint16_t {
    kPower = 0x002,
    kPeak = 0x072,
    kEvents = 0x0B2,
    kComparators = 0x0B7,
    kMoreComparators = 0x0B8,
    kWaits = 0x0C4,
    kPathComparators = 0x141,
};
constexpr std::uint8_t kOn = 1u << 1;  // of kPower

enum Special : std::uint8_t {
    kPort0 = 0x80,
    kPort1 = 0x90,
    kPort2 = 0xA0,
    kPort3 = 0xB0,
    kTransmitPaths = 0xC0,
    kMoreCauses = 0xC8,
    kReceivePaths = 0xE8,
    kOffsetLow = 0xE9,
    kOffsetHigh = 0xEA,
    kFine = 0xEB,
    kCoarse = 0xEC,
    kFineSet = 0xED,
    kCoarseSet = 0xEE,
    kState = 0xF1,
    kDetector = 0xF3,
    kPeakStart = 0xF5,
};
// All that its program uses. What those without a name switch is not known, and nothing here depends on it.
constexpr std::array<std::uint8_t, 29> kThere = {
    kPort0, 0x86,    0x8E,     kPort1,     kPort2, kPort3, kTransmitPaths, kMoreCauses,   0xD9,       0xDA,
    0xDB,   0xDC,    0xDD,     0xDE,       0xE3,   0xE4,   0xE6,           kReceivePaths, kOffsetLow, kOffsetHigh,
    kFine,  kCoarse, kFineSet, kCoarseSet, kState, 0xF2,   kDetector,      0xF4,          kPeakStart};

// Of port 1, which are all inputs but the last
constexpr std::uint8_t kBelow = 1u << 0, kAbove = 1u << 1, kCompares = 1u << 2, kConverted = 1u << 5, kLimit = 1u << 7;
// Of port 3
constexpr std::uint8_t kConvert = 1u << 1, kSwitchedOn = 1u << 4, kInputs = 3u << 4;

// In its program's own numbers: where it waits for the chip's processor in the middle of a calibration, and where it
// has nothing to do
enum State : std::uint8_t { kFirstWait = 0x0E, kSecondWait = 0x10, kThirdWait = 0x12, kIdle = 0x17 };
constexpr std::uint8_t kAtFirstWait = 1u << 0, kAtSecondWait = 1u << 1;    // of kWaits
constexpr std::uint8_t kCameToIdle = 1u << 0, kCameToThirdWait = 1u << 1;  // of kEvents

// A register that the program searches: a bit of a comparator says that it is below its best value. Some share a
// comparator, and a special function register says whose turn it is.
struct Search {
    std::uint16_t at = 0;
    std::uint8_t best = 0;
    std::uint16_t comparator = 0;
    std::uint8_t bit = 0;
    std::uint8_t paths = 0;  // 0: it has one for itself
    std::uint8_t path = 0;
};
constexpr std::array<Search, 18> kSearches = {{
    {0x055, 0x04, kComparators, 0x01},
    {0x053, 0x05, kComparators, 0x02},
    {0x056, 0x0F, kComparators, 0x08},
    {0x054, 0x0F, kComparators, 0x20},
    {0x071, 0x08, kComparators, 0x80},
    {0x06D, 0x08, kMoreComparators, 0x06},
    {0x1C9, 0x3F, kPathComparators, 0x01, kTransmitPaths, 0x01},
    {0x1CB, 0x3F, kPathComparators, 0x02, kTransmitPaths, 0x02},
    {0x1CA, 0x3F, kPathComparators, 0x01, kTransmitPaths, 0x10},
    {0x1CC, 0x3F, kPathComparators, 0x02, kTransmitPaths, 0x20},
    {0x18E, 0x0F, kPathComparators, 0x04, kReceivePaths, 0x01},
    {0x192, 0x0F, kPathComparators, 0x08, kReceivePaths, 0x02},
    {0x18F, 0x3F, kPathComparators, 0x04, kReceivePaths, 0x04},
    {0x193, 0x3F, kPathComparators, 0x08, kReceivePaths, 0x08},
    {0x190, 0x3F, kPathComparators, 0x04, kReceivePaths, 0x10},
    {0x194, 0x3F, kPathComparators, 0x08, kReceivePaths, 0x20},
    {0x191, 0x3F, kPathComparators, 0x04, kReceivePaths, 0x40},
    {0x195, 0x3F, kPathComparators, 0x08, kReceivePaths, 0x80},
}};
constexpr const Search& kFollowed = kSearches[2];  // this one the program also follows later, by a step at a time,
constexpr std::uint8_t kApart = 0x10;              // unless this bit of its comparator says that it is there

constexpr int kBestOffset = 0x100, kOffsetsPerCoarse = 16;
constexpr int kBestPeak = 8, kHighest = 0x80, kPerStep = 8;
}  // namespace

std::uint8_t WifiFrontEnd::comparators(std::uint16_t at) const {
    std::uint8_t out = 0;
    for (const Search& search : kSearches) {
        const bool on = !search.paths || (kept(search.paths) & search.path);
        if (search.comparator == at && on && registers_[search.at] < search.best)
            out |= search.bit;
    }
    if (at == kFollowed.comparator && registers_[kFollowed.at] != kFollowed.best)
        out |= kApart;
    return out;
}

// The converter that takes away the direct current: what it gets is in two parts, of which one is 16 times the other.
std::uint8_t WifiFrontEnd::offset_comparators() const {
    const int offset = kOffsetsPerCoarse * kept(kCoarseSet) + kept(kFineSet);
    return kCompares | (offset < kBestOffset ? kBelow : 0) | (offset > kBestOffset ? kAbove : 0);
}

std::uint8_t WifiFrontEnd::detector() const {
    return static_cast<std::uint8_t>(kHighest -
                                     kPerStep * std::min(std::abs(registers_[kPeak] - kBestPeak), kBestPeak));
}

std::uint8_t WifiFrontEnd::radio_register(std::uint16_t at) const {
    switch (at) {
    case kComparators:
    case kMoreComparators:
    case kPathComparators: return comparators(at);
    case kWaits: {
        const std::uint8_t state = kept(kState);
        return (state == kFirstWait ? kAtFirstWait : 0) | (state == kSecondWait ? kAtSecondWait : 0);
    }
    default: return registers_[at];
    }
}

std::uint8_t WifiFrontEnd::special(std::uint8_t n) const {
    switch (n) {
    case kPort1: return (kept(n) & kLimit) | offset_comparators() | (kept(kPort3) & kConvert ? kConverted : 0);
    case kPort3: return (kept(n) & ~kInputs) | (registers_[kPower] & kOn ? kSwitchedOn : 0);
    case kFine: return kept(kOffsetLow) % kOffsetsPerCoarse;
    case kCoarse: return static_cast<std::uint8_t>((kept(kOffsetHigh) << 8 | kept(kOffsetLow)) / kOffsetsPerCoarse);
    case kDetector: return detector();
    case kPeakStart: return kBestPeak;
    default: return kept(n);
    }
}

void WifiFrontEnd::set_special(std::uint8_t n, std::uint8_t value) {
    kept(n) = value;
    if (n == kState && value == kIdle)
        registers_[kEvents] |= kCameToIdle;
    if (n == kState && value == kThirdWait)
        registers_[kEvents] |= kCameToThirdWait;
    if (n == kPort0 || n == kMoreCauses)
        line();
}

std::uint8_t WifiFrontEnd::number(Addr offset) const {
    const auto n = static_cast<std::uint8_t>(offset);
    if (offset < Mcs51::kSpecial || std::ranges::find(kThere, n) == kThere.end())
        throw UnmappedOffset(name(), offset);
    return n;
}

std::uint32_t WifiFrontEnd::read(Addr offset, unsigned /*size*/) {
    if (offset >= kRadio && offset < kRadio + kRegisters)
        return radio_register(static_cast<std::uint16_t>(offset - kRadio));
    return special(number(offset));
}

void WifiFrontEnd::write(Addr offset, unsigned /*size*/, std::uint32_t value) {
    const auto byte = static_cast<std::uint8_t>(value);
    if (offset >= kRadio && offset < kRadio + kRegisters) {
        registers_[offset - kRadio] = byte;
    } else {
        set_special(number(offset), byte);
    }
}

void WifiFrontEnd::ask(Cause cause) {
    kept(kPort0) |= static_cast<std::uint8_t>(cause);
    line();
}

void WifiFrontEnd::line() const { on_interrupt_(kept(kPort0) || kept(kMoreCauses)); }

}  // namespace vitaemu
