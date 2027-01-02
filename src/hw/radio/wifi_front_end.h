// What the 8051 of the Wi-Fi radio works: the radio's registers, its ports and the special function registers that
// switch the receiver and the transmitter. Its program looks for the best value of about twenty registers, and a
// comparator tells it after each step whether it is still below. Here every best value is the one that the program
// itself begins with, or the middle: docs/STANDINS.md, 438.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <utility>

#include "core/device.h"

namespace vitaemu {

class WifiFrontEnd final : public Device {
public:
    static constexpr std::size_t kRegisters = 0x200;

    // Why the chip interrupts the 8051: bits of port 0, which its program clears.
    enum class Cause : std::uint8_t { Measure = 1u << 6, PowerOff = 1u << 7 };

    // The registers are the chip's too, and must outlive it. `on_interrupt`: whether there is a cause.
    WifiFrontEnd(std::span<std::uint8_t, kRegisters> registers, std::function<void(bool)> on_interrupt)
        : registers_(registers), on_interrupt_(std::move(on_interrupt)) {}

    const char* name() const override { return "the Wi-Fi radio's front end"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override { specials_ = {}; }

    std::uint8_t radio_register(std::uint16_t at) const;
    void ask(Cause cause);

private:
    static constexpr std::uint8_t kFirst = 0x80;

    std::uint8_t number(Addr offset) const;  // of a special function register, or UnmappedOffset
    std::uint8_t special(std::uint8_t n) const;
    void set_special(std::uint8_t n, std::uint8_t value);
    std::uint8_t& kept(std::uint8_t n) { return specials_[n - kFirst]; }
    std::uint8_t kept(std::uint8_t n) const { return specials_[n - kFirst]; }
    std::uint8_t comparators(std::uint16_t at) const;
    std::uint8_t offset_comparators() const;
    std::uint8_t detector() const;
    void line() const;

    std::span<std::uint8_t, kRegisters> registers_;
    std::function<void(bool)> on_interrupt_;
    std::array<std::uint8_t, 0x80> specials_{};
};

}  // namespace vitaemu
