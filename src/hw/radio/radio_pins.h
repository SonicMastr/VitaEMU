// The radio chip's pins (0x90000200) and its 32 bytes of memory that can be written once (0x90000400), where a maker
// of consoles keeps what was measured of this chip. Here nothing is written in them: docs/STANDINS.md, 435.
#pragma once

#include <array>
#include <cstdint>

#include "core/device.h"

namespace vitaemu {

class RadioPins final : public Device {
public:
    static constexpr Addr kSize = 0x800;

    const char* name() const override { return "radio chip pins"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override { registers_ = {}; }

private:
    std::uint32_t& reg(Addr offset);

    std::array<std::uint32_t, kSize / 4> registers_{};
};

}  // namespace vitaemu
