#include "hw/radio/radio_clocks.h"

#include <initializer_list>
#include <map>

namespace vitaemu {

namespace {
enum Register : Addr {
    kStraps = 0x00,    // bits 0 to 2 whence the program comes, 4 a slow clock from outside, 9 to 11 which crystal
    kRevision = 0x18,  // in its lowest byte
    kStatus = 0x70,
    kFatalIndex = 0x74,  // bit 31 for a write
    kFatalData = 0x78,
    kEventsAsked = 0x80,
    kEvents = 0x8C,
    kThermometer = 0xE4,
    kTemperature = 0xF8,
    kChoice = 0x108,      // bits 16 to 19 the processor's speed, one of 16
    kFastTable = 0x10C,   // for each of the 16 the clock that it means, if it comes from the multiplier; 4 bits each
    kMultiplier = 0x118,  // two words; it runs with bit 26 in both
    kClock = 0x120,       // which one it is
    kSlowTable = 0x17C,   // from the second multiplier
    kLowTable = 0x184,    // from the crystal: how far it is divided
    kLowTableEnd = 0x1A0,
    kAirAsked = 0x190,
    kAirEvents = 0x19C,
};

constexpr std::uint32_t kWithMultiplier = 1u << 26, kFromMultiplier = 2u << 30;
constexpr std::uint32_t kTuned = 1u << 17;
constexpr std::uint32_t kMeasure = 1u << 13, kMeasured = 1u << 17;
constexpr std::uint32_t kFromTheCard = 5, kCrystal26 = 4u << 9, kStepB2 = 0x40;
constexpr unsigned kDegrees = 0x40;  // what the thermometer says

constexpr unsigned kLineEvents = 22, kLineAir = 30;

// The clocks that the multiplier makes, in units of 100 kHz
constexpr std::array<std::uint16_t, 16> kFast = {40,  80,  160, 200,  320,  20,   400,  400,
                                                 640, 800, 800, 1066, 1280, 1422, 1600, 1600};
constexpr std::array<std::uint8_t, 8> kDivided = {32, 16, 8, 4, 2, 1, 1, 1};

std::map<Addr, RegisterList::Kind> registers() {
    using Kind = RegisterList::Kind;
    std::map<Addr, Kind> out;
    for (const Addr at : {0x0C,  0x1C,  0x24,  0x28,  0x2C,  0x30,  0x3C,  0x40,  0x44,  0x48,  0x4C,  0x5C,  0x60,
                          0x64,  0x68,  0x74,  0x7C,  0x80,  0x88,  0x90,  0x94,  0x9C,  0xA8,  0xAC,  0xB4,  0xE4,
                          0xFC,  0x108, 0x10C, 0x110, 0x118, 0x11C, 0x130, 0x134, 0x138, 0x140, 0x144, 0x150, 0x16C,
                          0x178, 0x17C, 0x180, 0x184, 0x188, 0x18C, 0x190, 0x198, 0x1A0, 0x1A8, 0x1AC, 0x200, 0x204,
                          0x208, 0x20C, 0x210, 0x214, 0x218, 0x228, 0x248, 0x24C, 0x250})
        out.emplace(at, Kind::ReadWrite);
    for (const Addr at : {kStraps, kRevision, kStatus, kTemperature, kClock})
        out.emplace(at, Kind::ReadZero);
    return out;
}

unsigned nibble(std::uint64_t table, unsigned n) { return table >> (4 * n) & 0xF; }
}  // namespace

RadioClocks::RadioClocks(RadioWires& wires) : RegisterList("radio chip clocks", registers()), wires_(wires) { begin(); }

// The program takes 40 MHz for granted when it begins, and the ROM has not chosen them.
void RadioClocks::begin() {
    RegisterList::write(kFastTable, 4, 6);
    RegisterList::write(kMultiplier, 4, kWithMultiplier);
    RegisterList::write(kMultiplier + 4, 4, kWithMultiplier);
}

RadioClocks::Clock RadioClocks::clock() const {
    const auto table = [this](Addr low, Addr high) { return std::uint64_t{peek(high)} << 32 | peek(low); };
    const unsigned choice = peek(kChoice) >> 16 & 0xF;
    const unsigned fast = nibble(table(kFastTable, kFastTable + 4), choice);
    const unsigned slow = nibble(table(kSlowTable, kSlowTable + 4), choice);
    const unsigned low = nibble(table(kLowTable, kLowTableEnd), choice) & 7;
    const std::uint32_t all = low << 8 | slow << 4 | fast;
    if (peek(kMultiplier) & peek(kMultiplier + 4) & kWithMultiplier)
        return {kFromMultiplier | all, kFast.at(fast)};
    return {all, kCrystal / unsigned{kDivided.at(low)}};
}

Picoseconds RadioClocks::cycle() const { return 10'000'000 / clock().rate; }

void RadioClocks::tell() {
    wires_.irq(kLineEvents, (events_ & peek(kEventsAsked)) != 0);
    wires_.irq(kLineAir, (air_ & peek(kAirAsked)) != 0);
}

void RadioClocks::raise(std::uint32_t events) {
    events_ |= events;
    tell();
}

std::uint32_t RadioClocks::read(Addr offset, unsigned size) {
    if (size != 4)
        return offset == kRevision && size == 2 ? kStepB2 : RegisterList::read(offset, size);
    switch (offset) {
    case kStraps: return kFromTheCard | kCrystal26;
    case kRevision: return kStepB2;
    case kStatus: return tuned_ ? kTuned : 0;
    case kFatalData: return fatal_.at(peek(kFatalIndex) & 0xF);
    case kEvents: return events_;
    case kTemperature: return peek(kThermometer) & kMeasure ? kMeasured | kDegrees << 10 : 0;
    case kClock: return clock().source;
    case kAirEvents: return air_;
    default: return RegisterList::read(offset, size);
    }
}

void RadioClocks::write(Addr offset, unsigned size, std::uint32_t value) {
    if (size == 4 && offset == kFatalData) {
        if (peek(kFatalIndex) >> 31)
            fatal_.at(peek(kFatalIndex) & 0xF) = value;
        return;
    }
    if (size == 4 && (offset == kEvents || offset == kAirEvents)) {
        (offset == kEvents ? events_ : air_) &= value;  // a 0 clears
        tell();
        return;
    }
    const Picoseconds before = cycle();
    RegisterList::write(offset, size, value);
    tell();
    if (cycle() != before)
        wires_.look();
}

void RadioClocks::reset() {
    RegisterList::reset();
    begin();
    events_ = air_ = 0;
    fatal_ = {};
    tuned_ = false;
    tell();
}

}  // namespace vitaemu
