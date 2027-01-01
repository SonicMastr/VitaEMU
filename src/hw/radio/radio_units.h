// What is behind the radio chip's serial bus, as far as the program asks for it: the two radios and the analog part,
// each with what it says of its power. Any other register sets something in the radio, and keeps what it gets. The
// processors of the radios are not there yet. What is assumed: docs/STANDINS.md, 433.
#pragma once

#include <array>
#include <cstdint>

#include "core/diagnostics.h"
#include "hw/radio/radio_serial.h"

namespace vitaemu {

class RadioUnit : public SerialUnit {
public:
    static constexpr std::size_t kRegisters = 0x200;

    RadioUnit(const char* name, Diagnostics& diagnostics) : name_(name), diag_(diagnostics) {}
    std::uint8_t read(std::uint16_t at) override;
    void write(std::uint16_t at, std::uint8_t value) override;
    void load(std::uint16_t at, std::uint16_t value) override;
    void reset() { registers_ = {}; }

private:
    bool there(std::uint16_t at) const;  // or the run is stopped

    const char* name_;
    Diagnostics& diag_;
    std::array<std::uint8_t, kRegisters> registers_{};
};

class WifiRadio final : public RadioUnit {
public:
    explicit WifiRadio(Diagnostics& diagnostics) : RadioUnit("the Wi-Fi radio", diagnostics) {}
    std::uint8_t read(std::uint16_t at) override;
};

class AnalogPart final : public RadioUnit {
public:
    explicit AnalogPart(Diagnostics& diagnostics) : RadioUnit("the analog part", diagnostics) {}
    std::uint8_t read(std::uint16_t at) override;
};

class BluetoothRadio final : public RadioUnit {
public:
    explicit BluetoothRadio(Diagnostics& diagnostics) : RadioUnit("the Bluetooth radio", diagnostics) {}
    std::uint8_t read(std::uint16_t at) override;
};

}  // namespace vitaemu
