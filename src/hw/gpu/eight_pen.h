// What the pens that write EightCode's instructions have in common (eight_x64.h, eight_neon.h).
#pragma once

#include <cstdint>

namespace vitaemu {

// Of a pen that leaves every result in the register it is for at once: nothing is still to be done anywhere.
struct EightPenAtOnce {
    static constexpr bool kJoinsLogic = false;  // whether it has EightOp::Logic
    struct Held {};
    // The pen that does hold something back needs itself for these: whoever writes calls them on a pen.
    // NOLINTBEGIN(readability-convert-member-functions-to-static)
    Held held() const { return {}; }
    void take_up(const Held& /*held*/) {}
    void settle(unsigned /*reg*/) {}
    void let_go(std::uint32_t /*regs*/) {}
    // NOLINTEND(readability-convert-member-functions-to-static)
};

}  // namespace vitaemu
