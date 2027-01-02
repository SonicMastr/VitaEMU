#include "hw/radio/bluetooth_front_end.h"

#include <algorithm>
#include <array>
#include <utility>

namespace vitaemu {

namespace {
constexpr Addr kRadio = 0x3C00;  // where the registers are in the external memory

// Those without a word are only named by what the program looks for in them.
enum Register : std::uint16_t {
    kState = 0x056,  // what the special function register of that name says, for the chip's processor
    kCurrent = 0x05E,
    kFineTune = 0x06E,
    kBalanceA = 0x077,
    kBalanceB = 0x078,
    kBalanceChoice = 0x07B,  // bits 5 and 4: which is judged; its lower half is the third
    kBalanceC = 0x07E,
    kBalanceD = 0x080,
    kTimeConstant = 0x082,
    kCurrentMore = 0x086,
    kOffsetE = 0x092,
    kOffsetsAB = 0x094,
    kOffsetsCD = 0x096,
};

enum Special : std::uint8_t {
    kPort1 = 0x90,
    kPort3 = 0xB0,
    kSwitches = 0xC0,
    kStateNow = 0xC1,
    kCoarseTune = 0xC2,
    kResults = 0xC8,
    kPort4 = 0xE8,
    kRest = 0xEB,
    kInput = 0xED,
    kLevel = 0xF2,
    kFrequencyLow = 0xF3,
    kFrequencyHigh = 0xF4,
    kTimeLow = 0xF5,
    kTimeHigh = 0xF6,
};
// All that its program uses. What those without a name switch is not known, and nothing here depends on it.
constexpr auto kThere = std::to_array<std::uint8_t>(
    {0x80,     0x86,      0x8E,  kPort1, 0xA0,   kPort3, kSwitches, kStateNow, kCoarseTune,   kResults,
     0xDA,     0xDE,      0xDF,  0xE2,   0xE3,   0xE4,   0xE5,      0xE6,      0xE7,          kPort4,
     0xE9,     0xEA,      kRest, 0xEC,   kInput, 0xEE,   0xEF,      kLevel,    kFrequencyLow, kFrequencyHigh,
     kTimeLow, kTimeHigh, 0xF8,  0xF9,   0xFA,   0xFB,   0xFC,      0xFD,      0xFE,          0xFF});

constexpr std::uint8_t kReady = 1;              // on port 1: what the radio shall do
constexpr std::uint8_t kPause = 1u << 5;        // of port 3
constexpr std::uint8_t kMayRest = 1u << 0;      // of kRest
constexpr std::uint8_t kMoreCurrent = 1u << 2;  // of port 4

// Of kSwitches
constexpr std::uint8_t kSecondBalance = 1u << 0, kWithout = 1u << 4, kBalances = 1u << 5;
// Of kResults: the comparators are its lower half, and what is counted or converted is there at once
constexpr std::uint8_t kReference = 1u << 4, kTimed = 1u << 5, kConverted = 1u << 6, kCounted = 1u << 7;
// Of kInput
constexpr std::uint8_t kOffsetEIsJudged = 1u << 7, kInputs = 3u << 4, kThermometer = 3u << 4;

constexpr std::uint8_t kStates = 0x3F;

// The oscillator, in steps of 20 kHz above 2.26 GHz
constexpr int kPerCoarse = 80, kPerFine = 30, kFineMiddle = 0x20;
constexpr int kLongest = 0x1000, kPerTimeStep = 0x20;
constexpr std::uint8_t kTemperature = 64;
constexpr std::uint8_t kBestHalf = 7, kBestBalance = 0x1F, kAbove = 0x80;

constexpr std::uint8_t upper(std::uint8_t value) { return value >> 4; }
constexpr std::uint8_t lower(std::uint8_t value) { return value & 0xF; }
constexpr std::uint8_t low(std::uint16_t value) { return static_cast<std::uint8_t>(value); }
constexpr std::uint8_t high(std::uint16_t value) { return static_cast<std::uint8_t>(value >> 8); }
}  // namespace

BluetoothFrontEnd::BluetoothFrontEnd(Registers registers, std::function<void()> on_rest)
    : RadioFrontEnd(kRadio, kThere, registers), on_rest_(std::move(on_rest)) {}

std::uint32_t BluetoothFrontEnd::read(Addr offset, unsigned size) {
    return is_memory(offset) ? memory_[offset - kMemory] : RadioFrontEnd::read(offset, size);
}

void BluetoothFrontEnd::write(Addr offset, unsigned size, std::uint32_t value) {
    if (is_memory(offset)) {
        memory_[offset - kMemory] = static_cast<std::uint8_t>(value);
    } else {
        RadioFrontEnd::write(offset, size, value);
    }
}

std::uint8_t BluetoothFrontEnd::radio_register(std::uint16_t at) const {
    return at == kState ? kept(kStateNow) & kStates : RadioFrontEnd::radio_register(at);
}

std::uint16_t BluetoothFrontEnd::frequency() const {
    const int count = kPerCoarse * kept(kCoarseTune) + kPerFine * (kFineMiddle - registers()[kFineTune]);
    return static_cast<std::uint16_t>(std::max(count, 0));
}

// Of a filter: the more of it is switched on, the shorter
std::uint16_t BluetoothFrontEnd::time_constant() const {
    return static_cast<std::uint16_t>(std::max(kLongest - kPerTimeStep * registers()[kTimeConstant], 0));
}

// Whether what is judged is too high. Two of them are judged together, and the other way round.
bool BluetoothFrontEnd::balance() const {
    const auto now = registers();
    if (kept(kSwitches) & kSecondBalance)
        return now[kBalanceC] + lower(now[kBalanceD]) < kBestBalance + kBestHalf;
    switch (upper(now[kBalanceChoice]) & 3) {
    case 1: return now[kBalanceA] > kBestBalance;
    case 2: return now[kBalanceB] > kBestBalance;
    default: return lower(now[kBalanceChoice]) < kBestHalf;
    }
}

std::uint8_t BluetoothFrontEnd::level() const {
    if ((kept(kInput) & kInputs) == kThermometer)
        return kTemperature;
    if (kept(kSwitches) & kBalances)
        return balance() ? kAbove : 0;
    if (kept(kSwitches) & kWithout)
        return 0;
    const int more = kept(kPort4) & kMoreCurrent ? registers()[kCurrentMore] : 0;
    return static_cast<std::uint8_t>((registers()[kCurrent] + more) / 2);
}

std::uint8_t BluetoothFrontEnd::comparators() const {
    const std::uint8_t ab = registers()[kOffsetsAB];
    const std::uint8_t cd = registers()[kOffsetsCD];
    const std::uint8_t e = registers()[kOffsetE];
    const std::array judged = {upper(ab), lower(ab), upper(kept(kInput) & kOffsetEIsJudged ? e : cd), lower(cd)};
    std::uint8_t out = 0;
    for (unsigned n = 0; n < judged.size(); n++)
        out |= judged[n] > kBestHalf ? 1u << n : 0u;
    return out;
}

std::uint8_t BluetoothFrontEnd::special(std::uint8_t n) const {
    switch (n) {
    case kPort1: return kReady;
    case kResults: return (kept(n) & kReference) | kTimed | kConverted | kCounted | comparators();
    case kLevel: return level();
    case kFrequencyLow: return low(frequency());
    case kFrequencyHigh: return high(frequency());
    case kTimeLow: return low(time_constant());
    case kTimeHigh: return high(time_constant());
    default: return kept(n);
    }
}

void BluetoothFrontEnd::set_special(std::uint8_t n, std::uint8_t value) {
    const std::uint8_t before = std::exchange(kept(n), value);
    if (n == kPort3 && value & ~before & kPause && kept(kRest) & kMayRest)
        on_rest_();
}

}  // namespace vitaemu
