// The Cortex-A9 MPCore's snoop control unit: what its registers say and keep.
// docs/hardware/arm-mpcore.md.
#pragma once

#include <cstdint>
#include <functional>
#include <map>

#include "core/device.h"

namespace vitaemu {

class Scu : public Device {  // 0x1A000000, size 0x100
public:
    Scu() { reset(); }
    const char* name() const override { return "scu"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

    std::function<std::uint32_t()> coherent_cores;  // a bit for each that takes part; none of them if not set

private:
    std::uint32_t word(Addr offset) const;

    std::map<Addr, std::uint32_t> regs_;
};

}  // namespace vitaemu
