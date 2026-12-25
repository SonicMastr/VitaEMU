// The flash routines in the mask ROM of the syscon's chip, which nobody has: host code
// in their place. docs/STANDINS.md row 84, docs/hardware/ernie.md "The flash library".
#pragma once

#include <cstdint>
#include <span>
#include <string>

#include "common/bytes.h"
#include "cpu/rl78/k0r.h"
#include "hw/syscon/k0r_registers.h"

namespace vitaemu {

class FlashLibrary {
public:
    static constexpr std::uint32_t kEntry = 0xEFFF8;
    static constexpr unsigned kFirstBlock = 240, kLastBlock = 255, kBlockSize = 0x400;  // what it may change

    // `flash` and `ram` are the processor's own, and all of this must outlive it. Adds the
    // registers of the flash and of the library's mailbox.
    FlashLibrary(std::span<std::uint8_t> flash, std::span<const std::uint8_t> ram, K0rRegisters& registers, K0rCpu& cpu, Diagnostics& diagnostics);
    FlashLibrary(const FlashLibrary&) = delete;
    void state(State& s);

private:
    void call();
    std::uint8_t run(unsigned command);
    void write();
    void mode(std::uint16_t value, std::uint16_t old);
    void refuse(const std::string& why);

    std::span<std::uint8_t> flash_;
    std::span<const std::uint8_t> ram_;
    K0rRegisters& registers_;
    K0rCpu& cpu_;
    Diagnostics& diag_;
    unsigned unlocked_ = 0;     // how far a change of FLPMC has come: 0 not begun
    std::uint8_t asked_ = 0;    // the mode it asks for
};

}  // namespace vitaemu
