// The baseband of the Wi-Fi radio (0x90002000): registers of a byte, one in every word. Without anything in the air
// most of them only keep what they get. It answers when the program asks whether its clock runs and when it lets the
// baseband measure the radio; what it then finds is assumed: docs/STANDINS.md, 434.
#pragma once

#include <array>
#include <cstdint>

#include "core/device.h"

namespace vitaemu {

class RadioBaseband final : public Device {
public:
    static constexpr Addr kSize = 0x1800;

    RadioBaseband() { reset(); }
    const char* name() const override { return "radio chip baseband"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

private:
    std::array<std::uint8_t, kSize / 4> registers_{};
    bool measured_ = false;
};

}  // namespace vitaemu
