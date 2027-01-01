// The radio chip's four timers (0x80003000). Each counts down from its reload value to 0 and then once more, where it
// asks for its interrupt and begins again, or stops. Their clock: docs/STANDINS.md, 426.
#pragma once

#include <array>
#include <cstdint>

#include "core/device.h"
#include "hw/radio/radio_wires.h"

namespace vitaemu {

class RadioTimers final : public Device {
public:
    explicit RadioTimers(RadioWires& wires) : wires_(wires) {}
    const char* name() const override { return "radio chip timers"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

private:
    static constexpr unsigned kTimers = 4;
    struct Timer {
        std::uint32_t reload = 0;
        std::uint32_t from = 0;  // what it began with, or stands at
        Picoseconds since = 0;   // when it began
        std::uint64_t event = 0;
        bool runs = false;
    };

    bool option(unsigned n, unsigned which) const { return control_ >> (4 * n + which) & 1; }
    Picoseconds tick(unsigned n) const;
    std::uint32_t count(unsigned n) const;
    void begin(unsigned n, std::uint32_t from);
    void halt(unsigned n);
    void expire(unsigned n);
    void control(std::uint32_t value);
    void lines() const;

    RadioWires& wires_;
    std::array<Timer, kTimers> timers_;
    std::array<std::uint32_t, 2> dividers_{};  // timer 0's, and that of the others
    std::uint32_t control_ = 0, status_ = 0, enabled_ = 0;
};

}  // namespace vitaemu
