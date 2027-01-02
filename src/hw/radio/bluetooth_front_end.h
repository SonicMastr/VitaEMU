// What the 8051 of the Bluetooth radio works, and the memory it has for its tables. Its program sets the oscillator to
// each of the channels and counts, and looks for the best value of a dozen registers. What the counters and the
// comparators say here is assumed: docs/STANDINS.md, 439.
#pragma once

#include <array>
#include <cstdint>
#include <functional>

#include "hw/radio/radio_front_end.h"

namespace vitaemu {

class BluetoothFrontEnd final : public RadioFrontEnd {
public:
    // `on_rest`: the 8051 has nothing to do until it is interrupted.
    BluetoothFrontEnd(Registers registers, std::function<void()> on_rest);

    const char* name() const override { return "the Bluetooth radio's front end"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    std::uint8_t radio_register(std::uint16_t at) const override;

private:
    static constexpr Addr kMemory = 0x2D00;

    std::uint8_t special(std::uint8_t n) const override;
    void set_special(std::uint8_t n, std::uint8_t value) override;
    bool is_memory(Addr offset) const { return offset >= kMemory && offset < kMemory + memory_.size(); }
    std::uint16_t frequency() const;
    std::uint16_t time_constant() const;
    std::uint8_t level() const;
    bool balance() const;
    std::uint8_t comparators() const;

    std::function<void()> on_rest_;
    std::array<std::uint8_t, 0x300> memory_{};
};

}  // namespace vitaemu
