// The radio chip's two copy engines (0x8000E800), which move data between its memories, upwards or downwards.
// docs/STANDINS.md, 427: here a copy takes no time.
#pragma once

#include <array>
#include <cstdint>

#include "core/bus.h"
#include "core/device.h"
#include "core/diagnostics.h"

namespace vitaemu {

class CopyEngines final : public Device {
public:
    CopyEngines(Bus& memories, Diagnostics& diagnostics) : bus_(memories), diag_(diagnostics) {}
    const char* name() const override { return "radio chip copy engines"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override { engines_ = {}; }

private:
    static constexpr unsigned kEngines = 2;
    struct Engine {
        std::uint32_t length = 0, source = 0, destination = 0, config = 0, control = 0, status = 0;
    };

    std::uint32_t& reg(Addr offset, unsigned size);
    void start(Engine& engine);

    Bus& bus_;
    Diagnostics& diag_;
    std::array<Engine, kEngines> engines_{};
};

}  // namespace vitaemu
