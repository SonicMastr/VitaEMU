// The syscon's side of its link to the SoC: serial channel 0 of unit 0 as the clock
// master, a byte each way at a time, and the two DMA channels that feed it.
// docs/hardware/ernie.md, "The link".
#pragma once

#include <cstdint>
#include <functional>
#include <span>

#include "core/scheduler.h"
#include "hw/syscon/k0r_interrupt_unit.h"
#include "hw/syscon/k0r_registers.h"

namespace vitaemu {

class K0rHostLink {
public:
    // `ram` is the processor's, from K0rCpu::kRamBase, and must outlive this.
    K0rHostLink(std::span<std::uint8_t> ram, K0rRegisters& registers, K0rInterruptUnit& interrupts, Scheduler& scheduler, Diagnostics& diagnostics);
    K0rHostLink(const K0rHostLink&) = delete;

    // The other end: takes the byte sent and gives the one received, at the end of the
    // byte. Without it a transfer stops the run.
    std::function<std::uint8_t(std::uint8_t)> on_byte;
    std::function<void(bool on)> on_channel2;  // it is started or stopped: the registers are shared

    void state(State& s);  // with no byte on its way

private:
    static constexpr std::uint16_t kEndOfByte = 0x1E, kDmaDone[2] = {0x1A, 0x1C};

    void send(std::uint8_t value);
    std::uint8_t receive();
    void finished();
    void move(unsigned channel);
    void start(unsigned channel, std::uint16_t value, std::uint16_t old);

    std::span<std::uint8_t> ram_;
    K0rRegisters& registers_;
    K0rInterruptUnit& interrupts_;
    Scheduler& scheduler_;
    bool on_ = false, busy_ = false, full_ = false;
    std::uint8_t sending_ = 0, received_ = 0;
    std::uint64_t event_ = 0;
};

}  // namespace vitaemu
