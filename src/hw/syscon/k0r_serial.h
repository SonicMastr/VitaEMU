// Serial channel 2 of the syscon's unit 0 as a clock master: a byte each way at a time.
// The touch panels are behind it. docs/hardware/ernie.md.
#pragma once

#include <cstdint>
#include <functional>

#include "core/scheduler.h"
#include "hw/syscon/k0r_interrupt_unit.h"
#include "hw/syscon/k0r_registers.h"

namespace vitaemu {

class K0rSerial {
public:
    K0rSerial(K0rRegisters& registers, K0rInterruptUnit& interrupts, Scheduler& scheduler, Diagnostics& diagnostics);
    K0rSerial(const K0rSerial&) = delete;

    void enable(bool on);  // SS0 and ST0, which all channels share, are K0rHostLink's
    // The other end: takes the byte sent and gives the one received.
    std::function<std::uint8_t(std::uint8_t)> on_byte;

    void state(State& s);  // with no byte on its way

private:
    void send(std::uint8_t value);
    void finished();

    K0rRegisters& registers_;
    K0rInterruptUnit& interrupts_;
    Scheduler& scheduler_;
    bool on_ = false, busy_ = false, full_ = false;
    std::uint8_t sending_ = 0, received_ = 0;
    std::uint64_t event_ = 0;
};

}  // namespace vitaemu
