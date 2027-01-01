// The serial bus inside the radio chip (0x90000800) and what is behind it: the Wi-Fi radio, the analog part with the
// power supplies, and the Bluetooth radio, each a list of registers of a byte. Both radios have a small processor with
// a memory for its program, which comes over the same bus. A flash or an EEPROM of the board could be there too; this
// console has none. What is assumed: docs/STANDINS.md, 433.
#pragma once

#include <array>
#include <cstdint>
#include <functional>

#include "core/device.h"

namespace vitaemu {

// What answers on the bus.
class SerialUnit {
public:
    virtual ~SerialUnit() = default;
    virtual std::uint8_t read(std::uint16_t at) = 0;
    virtual void write(std::uint16_t at, std::uint8_t value) = 0;
    virtual void load(std::uint16_t at, std::uint16_t value) = 0;  // into the memory of its processor
};

class RadioSerial final : public Device {
public:
    static constexpr Addr kSize = 0x40;

    struct Units {
        SerialUnit& wifi;
        SerialUnit& analog;
        SerialUnit& bluetooth;
    };

    explicit RadioSerial(Units units) : units_(units) {}
    const char* name() const override { return "radio chip serial bus"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override { registers_ = {}; }

private:
    SerialUnit* unit() const;  // nullptr: one that is not there

    Units units_;
    std::array<std::uint16_t, kSize / 4> registers_{};
};

}  // namespace vitaemu
