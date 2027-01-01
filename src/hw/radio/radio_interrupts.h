// The radio chip's interrupt controller (0x80002800): 32 lines, each level-sensitive, all to the processor's IRQ but
// those that are chosen for FIQ.
#pragma once

#include <cstdint>
#include <functional>

#include "core/device.h"

namespace vitaemu {

class RadioInterrupts final : public Device {
public:
    const char* name() const override { return "radio chip interrupts"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

    void set_line(unsigned line, bool level);

    std::function<void(bool irq, bool fiq)> on_change;

private:
    std::uint32_t pending() const { return lines_ & enabled_ & ~fast_; }
    void tell() const { on_change(pending(), lines_ & fast_); }

    std::uint32_t lines_ = 0, enabled_ = 0, fast_ = 0;
};

}  // namespace vitaemu
