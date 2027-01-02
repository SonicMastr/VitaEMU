// The watchdog of the syscon's chip: a counter with a clock of its own that the program has to
// feed before it runs out. The first option byte of the flash says whether and how it runs.
// docs/hardware/ernie.md.
#pragma once

#include <cstdint>

#include "core/scheduler.h"
#include "core/state.h"
#include "hw/syscon/k0r_interrupt_unit.h"
#include "hw/syscon/k0r_registers.h"

namespace vitaemu {

class K0rWatchdog {
public:
    // FormatError for an option byte with which it would stand still while the chip sleeps: that is not modelled.
    K0rWatchdog(K0rRegisters& registers, K0rInterruptUnit& interrupts, Scheduler& scheduler, std::uint8_t option);
    ~K0rWatchdog() = default;
    K0rWatchdog(const K0rWatchdog&) = delete;
    K0rWatchdog& operator=(const K0rWatchdog&) = delete;
    K0rWatchdog(K0rWatchdog&&) = delete;
    K0rWatchdog& operator=(K0rWatchdog&&) = delete;

    void start();  // the chip's reset is over. Not for one whose state is put back
    void state(State& s);

private:
    void written(std::uint16_t value);
    void wait();
    void look();
    void reset_chip(const char* why);

    K0rRegisters& registers_;
    K0rInterruptUnit& interrupts_;
    Scheduler& scheduler_;
    const bool on_, asks_;  // asks_: for an interrupt when three quarters of the time are over
    const Picoseconds time_, closed_;
    Picoseconds fed_ = 0;
    std::uint64_t event_ = 0;
    bool first_ = true, asked_ = false;
};

}  // namespace vitaemu
