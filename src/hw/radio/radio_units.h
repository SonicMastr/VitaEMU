// What is behind the radio chip's serial bus, as far as the program asks for it: the analog part and the Bluetooth
// radio, each with what it says of its power, and what the Wi-Fi radio (wifi_radio.h) has in common with them. Any
// other register sets something, and keeps what it gets. What is assumed: docs/STANDINS.md, 433.
#pragma once

#include <array>
#include <cstdint>
#include <span>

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
    virtual void reset() { registers_ = {}; }

protected:
    std::span<std::uint8_t, kRegisters> registers() { return registers_; }

private:
    bool there(std::uint16_t at) const;  // or the run is stopped

    const char* name_;
    Diagnostics& diag_;
    std::array<std::uint8_t, kRegisters> registers_{};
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
