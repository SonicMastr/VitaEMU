// What the performance monitor of a Cortex-A9 tells apart of the instructions.
#pragma once

#include <array>
#include <cstdint>

#include "cpu/arm/arm_core.h"

namespace vitaemu {

// Instructions of a group count alike, also those whose condition fails. "Moves": it writes the address it has used
// back to its register.
enum class ArmGroup : std::uint8_t {
    Other,  // dsb, dmb
    Alu,
    AluShifted,  // by a register
    AluExtended,
    Hint,  // and what else only the first pipe takes
    MultiplyHalves,
    MultiplyHalvesAdd,
    Multiply,
    MultiplyAdd,
    MultiplyLong,
    MultiplyLongAdd,
    Coprocessor,
    Isb,
    Memory,
    MemoryMoves,
    Float,
    FloatMemory,
    FloatMemoryMoves,
    Vector,
    VectorMemory,
    VectorMemoryMoves,
    Branch,
    Call,
    BranchRegister,
    BranchMemory,
    BranchMemoryMoves,
    // The returns from functions: the last ones, by which the translated code knows them.
    Return,
    ReturnMemory,
    ReturnMemoryMoves,
};
using ArmGroups = std::array<std::uint64_t, 32>;  // how many of each

ArmGroup arm_group(const ArmInstruction& at);

// What the monitor makes of them.
struct ArmGroupCounts {
    std::uint64_t instructions = 0;
    std::uint64_t main = 0, second = 0;  // operations of the two pipes that calculate
    std::uint64_t memory = 0, floats = 0, vectors = 0;
    std::uint64_t branches = 0;
};
ArmGroupCounts arm_group_counts(const ArmGroups& groups);

}  // namespace vitaemu
