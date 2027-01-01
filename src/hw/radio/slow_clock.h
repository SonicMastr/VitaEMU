// The radio chip's slow clock and what runs on it while the rest sleeps (0x80002400): a counter of its ticks, one that
// counts down to wake the chip, and the measurement of how long a tick is. docs/STANDINS.md, 432.
#pragma once

#include <cstdint>
#include <functional>

#include "hw/radio/radio_wires.h"
#include "hw/register_list.h"

namespace vitaemu {

class SlowClock final : public RegisterList {
public:
    static constexpr Addr kSize = 0x200;
    static constexpr std::uint64_t kRate = 32'768;  // ticks a second

    SlowClock(RadioWires& wires, std::function<void()> wake);
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

private:
    std::uint64_t ticks() const;
    Picoseconds until(std::uint64_t tick) const;
    void measure();
    void count_down();
    void stop();

    RadioWires& wires_;
    const std::function<void()> wake_;               // the countdown is through
    std::uint64_t measurement_ = 0, countdown_ = 0;  // their events, while they run
    std::uint64_t ends_ = 0;                         // the tick at which the countdown does
    std::uint32_t units_ = 0;                        // ticks that were measured
    bool measured_ = false;
};

}  // namespace vitaemu
