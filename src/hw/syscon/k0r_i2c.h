// The syscon's I2C unit (IICA) as a master, and the chips on its bus. Nothing answers an
// address without a chip. docs/hardware/board-power.md.
#pragma once

#include "core/scheduler.h"
#include "hw/soc/i2c.h"  // I2cDevice
#include "hw/syscon/k0r_interrupt_unit.h"
#include "hw/syscon/k0r_registers.h"

namespace vitaemu {

class K0rI2c {
public:
    K0rI2c(K0rRegisters& registers, K0rInterruptUnit& interrupts, Scheduler& scheduler, Diagnostics& diagnostics);
    K0rI2c(const K0rI2c&) = delete;

    // `address`: the byte that writes to it (even). The chip must outlive the bus. It
    // acknowledges its address and every byte: one it does not know stops the run.
    void attach(std::uint8_t address, I2cDevice& device);

    void state(State& s);  // between two transfers

private:
    enum class Transfer {
        Idle,
        Started,    // a start with no address behind it yet
        Sending,    // to the chip that acknowledged
        Receiving,  // a read address acknowledged, no byte asked for yet
        Held,       // a byte in IICA, its ninth clock not yet given
        Over,       // nobody listens any more, until a start or stop
    };

    void control(std::uint16_t value);
    void release();
    void receive(unsigned bits);
    void address(std::uint16_t value);
    void interrupt_after(unsigned bits);
    void interrupt();
    void cancel();

    K0rRegisters& registers_;
    K0rInterruptUnit& interrupts_;
    Scheduler& scheduler_;
    Diagnostics& diag_;
    I2cDevice* devices_[128] = {};
    I2cDevice* device_ = nullptr;  // in the transfer
    std::uint64_t event_ = 0;
    Transfer state_ = Transfer::Idle;
};

}  // namespace vitaemu
