// What an 8051 in one of the chip's radios has around it: the radio's registers, which the chip's processor sees too,
// and the special function registers that are neither the 8051's own nor its timers', by which it works the radio.
#pragma once

#include <array>
#include <cstdint>
#include <span>

#include "core/device.h"
#include "hw/radio/radio_units.h"

namespace vitaemu {

class RadioFrontEnd : public Device {
public:
    using Registers = std::span<std::uint8_t, RadioUnit::kRegisters>;

    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override { specials_ = {}; }

    virtual std::uint8_t radio_register(std::uint16_t at) const { return registers_[at]; }

protected:
    // `at`: where the registers are in the 8051's external memory. `there`: the special function registers that its
    // program uses. Both spans must outlive it.
    RadioFrontEnd(Addr at, std::span<const std::uint8_t> there, Registers registers)
        : at_(at), there_(there), registers_(registers) {}

    virtual std::uint8_t special(std::uint8_t n) const { return kept(n); }
    virtual void set_special(std::uint8_t n, std::uint8_t value) { kept(n) = value; }

    // What was written to a special function register last
    std::uint8_t& kept(std::uint8_t n) { return specials_[n - kFirst]; }
    std::uint8_t kept(std::uint8_t n) const { return specials_[n - kFirst]; }
    Registers registers() const { return registers_; }

private:
    static constexpr std::uint8_t kFirst = 0x80;

    bool is_register(Addr offset) const { return offset >= at_ && offset < at_ + registers_.size(); }
    std::uint8_t number(Addr offset) const;  // of a special function register, or UnmappedOffset

    Addr at_;
    std::span<const std::uint8_t> there_;
    Registers registers_;
    std::array<std::uint8_t, 0x80> specials_{};
};

}  // namespace vitaemu
