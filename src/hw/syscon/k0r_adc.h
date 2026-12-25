// The A/D converter of the syscon's chip: one channel at a time, again and again while it is
// on, with an interrupt at the end of each conversion. The sticks and the multi connector
// are behind it. docs/hardware/ernie.md.
#pragma once

#include <array>
#include <cstdint>

#include "core/scheduler.h"
#include "hw/syscon/k0r_interrupt_unit.h"
#include "hw/syscon/k0r_registers.h"

namespace vitaemu {

class K0rAdc {
public:
    K0rAdc(K0rRegisters& registers, K0rInterruptUnit& interrupts, Scheduler& scheduler);
    K0rAdc(const K0rAdc&) = delete;

    // What is at a channel: ten bits. std::logic_error for a channel above 15 or a level
    // above 0x3FF. A channel nobody set has nothing connected, and converting it stops the run.
    void set_level(unsigned channel, std::uint16_t level);

    void state(State& s);

private:
    void start();
    void finished();

    static constexpr std::uint16_t kNothing = 0xFFFF;
    K0rRegisters& registers_;
    K0rInterruptUnit& interrupts_;
    Scheduler& scheduler_;
    std::array<std::uint16_t, 16> levels_;
    std::uint64_t event_ = 0;
};

}  // namespace vitaemu
