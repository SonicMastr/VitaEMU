#include "hw/radio/radio_units.h"

#include <format>

namespace vitaemu {

namespace {
enum WifiRegister : std::uint16_t { kPower = 0x0C7, kPowered = 0x0C8 };
enum AnalogRegister : std::uint16_t {
    kSupplies = 0x0F,
    kTrim = 0x11,  // of the crystal: bit 6 it is measured, bits 0 to 5 what it shall be
    kRegulator = 0x14,
    kTrimControl = 0x34,
    kRegulatorControl = 0x39,
};
enum BluetoothRegister : std::uint16_t { kMemories = 0x16F, kMemoriesReady = 0x170 };

constexpr std::uint8_t kSuppliesUp = 0x66;
constexpr std::uint8_t kMeasureTrim = 0x06, kTrimMeasured = 1u << 6, kMiddle = 51;
constexpr std::uint8_t kRegulate = 1u << 7, kRegulates = 1u << 4;
}  // namespace

bool RadioUnit::there(std::uint16_t at) const {
    if (at >= kRegisters)
        diag_.stop("radio chip", std::format("register {:04x} of {}", at, name_));
    return at < kRegisters;
}

std::uint8_t RadioUnit::read(std::uint16_t at) { return there(at) ? registers_[at] : 0; }

void RadioUnit::write(std::uint16_t at, std::uint8_t value) {
    if (there(at))
        registers_[at] = value;
}

void RadioUnit::load(std::uint16_t at, std::uint16_t /*value*/) {
    diag_.stop("radio chip", std::format("a program for the processor of {}, at {:04x}", name_, at));
}

// Two stages of its power, each with a switch and an answer
std::uint8_t WifiRadio::read(std::uint16_t at) {
    return at == kPowered ? RadioUnit::read(kPower) >> 1 & 3 : RadioUnit::read(at);
}

std::uint8_t AnalogPart::read(std::uint16_t at) {
    switch (at) {
    case kSupplies: return kSuppliesUp;
    case kTrim:
        return (RadioUnit::read(kTrimControl) & kMeasureTrim) == kMeasureTrim ? kTrimMeasured | kMiddle : kMiddle;
    case kRegulator: return RadioUnit::read(kRegulatorControl) & kRegulate ? kRegulates : 0;
    default: return RadioUnit::read(at);
    }
}

// Each of its four memories is ready when it is told to be.
std::uint8_t BluetoothRadio::read(std::uint16_t at) {
    return at == kMemoriesReady ? RadioUnit::read(kMemories) & 0xF : RadioUnit::read(at);
}

}  // namespace vitaemu
