// What the 8051 of the Wi-Fi radio works. Its program looks for the best value of about twenty registers, and a
// comparator tells it after each step whether it is still below. Here every best value is the one that the program
// itself begins with, or the middle: docs/STANDINS.md, 438.
#pragma once

#include <cstdint>
#include <functional>
#include <utility>

#include "hw/radio/radio_front_end.h"

namespace vitaemu {

class WifiFrontEnd final : public RadioFrontEnd {
public:
    // Why the chip interrupts the 8051: bits of port 0, which its program clears.
    enum class Cause : std::uint8_t { Measure = 1u << 6, PowerOff = 1u << 7 };

    // `on_interrupt`: whether there is a cause.
    WifiFrontEnd(Registers registers, std::function<void(bool)> on_interrupt);

    const char* name() const override { return "the Wi-Fi radio's front end"; }
    std::uint8_t radio_register(std::uint16_t at) const override;
    void ask(Cause cause);

private:
    std::uint8_t special(std::uint8_t n) const override;
    void set_special(std::uint8_t n, std::uint8_t value) override;
    std::uint8_t comparators(std::uint16_t at) const;
    std::uint8_t offset_comparators() const;
    std::uint8_t detector() const;
    void line() const;

    std::function<void(bool)> on_interrupt_;
};

}  // namespace vitaemu
