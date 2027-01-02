#include "cpu/arm/arm_group.h"

#include <cstddef>

#include "cpu/arm/arm_step.h"

namespace vitaemu {
namespace {

using G = ArmGroup;
using K = ArmKind;

// What one of a group counts for. Of the pipes in halves of an operation: a calculation goes to the one that is free.
struct Share {
    ArmGroup group{};
    std::uint8_t instructions = 0, main = 0, second = 0;
    bool memory = false, floats = false, vectors = false, branches = false;
};

// Each measured on a dev kit, with loops of one kind of instruction.
constexpr Share kShares[] = {
    {.group = G::Other, .instructions = 1, .main = 0, .second = 0},
    {.group = G::Alu, .instructions = 1, .main = 1, .second = 1},
    {.group = G::AluShifted, .instructions = 1, .main = 4, .second = 0},
    {.group = G::AluExtended, .instructions = 1, .main = 2, .second = 2},
    {.group = G::Hint, .instructions = 1, .main = 2, .second = 0},
    {.group = G::MultiplyHalves, .instructions = 1, .main = 2, .second = 0},
    {.group = G::MultiplyHalvesAdd, .instructions = 1, .main = 2, .second = 2},
    {.group = G::Multiply, .instructions = 1, .main = 4, .second = 0},
    {.group = G::MultiplyAdd, .instructions = 1, .main = 4, .second = 3},
    {.group = G::MultiplyLong, .instructions = 1, .main = 4, .second = 4},
    {.group = G::MultiplyLongAdd, .instructions = 1, .main = 6, .second = 2},
    {.group = G::Coprocessor, .instructions = 0, .main = 2, .second = 0},
    {.group = G::Isb, .instructions = 2, .main = 2, .second = 0},
    {.group = G::Memory, .instructions = 1, .main = 0, .second = 0, .memory = true},
    {.group = G::MemoryMoves, .instructions = 1, .main = 1, .second = 1, .memory = true},
    {.group = G::Float, .instructions = 1, .main = 0, .second = 0, .floats = true},
    {.group = G::FloatMemory, .instructions = 1, .main = 0, .second = 0, .memory = true, .floats = true},
    {.group = G::FloatMemoryMoves, .instructions = 1, .main = 1, .second = 1, .memory = true, .floats = true},
    {.group = G::Vector, .instructions = 1, .main = 0, .second = 0, .vectors = true},
    {.group = G::VectorMemory, .instructions = 1, .main = 0, .second = 0, .memory = true, .vectors = true},
    {.group = G::VectorMemoryMoves, .instructions = 1, .main = 1, .second = 1, .memory = true, .vectors = true},
    {.group = G::Branch, .instructions = 1, .main = 0, .second = 0, .branches = true},
    {.group = G::Call, .instructions = 1, .main = 1, .second = 1, .branches = true},
    {.group = G::BranchRegister, .instructions = 1, .main = 1, .second = 1, .branches = true},
    {.group = G::BranchMemory, .instructions = 1, .main = 0, .second = 0, .memory = true, .branches = true},
    {.group = G::BranchMemoryMoves, .instructions = 1, .main = 1, .second = 1, .memory = true, .branches = true},
    {.group = G::Return, .instructions = 1, .main = 1, .second = 1, .branches = true},
    {.group = G::ReturnMemory, .instructions = 1, .main = 0, .second = 0, .memory = true, .branches = true},
    {.group = G::ReturnMemoryMoves, .instructions = 1, .main = 1, .second = 1, .memory = true, .branches = true},
};

// A calculation: one of them if the other operand is shifted by a register or extended first.
ArmGroup calculation(std::uint32_t code, ArmCode written) {
    const std::uint32_t rn = code >> 16 & 15;
    if (written == ArmCode::Thumb16)
        return G::Alu;
    if (written == ArmCode::Thumb32)
        return (code & 0xFF80'F080) == 0xFA00'F080 && rn != 15 ? G::AluExtended : G::Alu;
    if ((code & 0x0F80'00F0) == 0x0680'0070 && rn != 15)
        return G::AluExtended;
    const bool by_register = (code & 0x0E00'0090) == 0x0000'0010 && (code & 0x0190'0000) != 0x0100'0000;
    const bool moves = (code & 0x01A0'0000) == 0x01A0'0000;  // mov, mvn: nothing but the shift
    return by_register && !moves ? G::AluShifted : G::Alu;
}

// Whether a product that is not a long one is of whole words: mul, mla, mls and smmul, smmla, smmls.
bool of_words(std::uint32_t code, ArmCode written) {
    const std::uint32_t op = code >> 20 & 7;
    switch (written) {
    case ArmCode::Thumb16: return true;
    case ArmCode::Thumb32: return op == 0 || op == 5 || op == 6;
    default: return (code & 0x0E00'0000) == 0 || op == 5;
    }
}

ArmGroup product(const ArmStep& s, std::uint32_t code, ArmCode written) {
    const bool adds = s.late != 0;
    if (s.kind == K::MultiplyLong)
        return adds ? G::MultiplyLongAdd : G::MultiplyLong;
    if (s.kind == K::Multiply && of_words(code, written))
        return adds ? G::MultiplyAdd : G::Multiply;
    return adds ? G::MultiplyHalvesAdd : G::MultiplyHalves;
}

ArmGroup barrier(std::uint32_t code) {
    switch (code >> 4 & 15) {
    case 4:
    case 5: return G::Other;
    case 6: return G::Isb;
    default: return G::Hint;  // clrex
    }
}

bool comes_from_memory(std::uint32_t code, ArmCode written) {
    switch (written) {
    case ArmCode::Thumb16: return code >> 12 == 11;  // pop
    case ArmCode::Thumb32: return true;
    default: return (code & 0x0C00'0000) == 0x0400'0000 || (code & 0x0E00'0000) == 0x0800'0000;
    }
}

// movs pc, lr and the like, and an ldm of pc with ^.
bool leaves_exception(std::uint32_t code, ArmCode written) {
    return written == ArmCode::Arm && ((code & 0x0C10'0000) == 0x0010'0000 || (code & 0x0E40'0000) == 0x0840'0000);
}

ArmGroup jump(const ArmStep& s, std::uint32_t code, ArmCode written) {
    const bool returns = arm_branch(s) == ArmBranch::Return && !leaves_exception(code, written);
    if (!comes_from_memory(code, written))
        return returns ? G::Return : G::BranchRegister;
    if (s.base)
        return returns ? G::ReturnMemoryMoves : G::BranchMemoryMoves;
    return returns ? G::ReturnMemory : G::BranchMemory;
}

}  // namespace

ArmGroup arm_group(const ArmInstruction& at) {
    const ArmStep s = arm_step(at.code, at.written, at.address);
    switch (s.kind) {
    case K::Nothing:
    case K::Preload: return G::Hint;
    case K::Alu: return calculation(at.code, at.written);
    case K::Saturate:
    case K::System: return G::Alu;
    case K::Multiply:
    case K::MultiplyLong:
    case K::MultiplyHalves: return product(s, at.code, at.written);
    case K::Barrier: return barrier(at.code);
    case K::Coprocessor: return G::Coprocessor;
    case K::Branch:
    case K::BranchIf: return G::Branch;
    case K::Call: return G::Call;
    case K::Jump: return jump(s, at.code, at.written);
    default: break;
    }
    if (s.kind < K::FloatMove)
        return s.base ? G::MemoryMoves : G::Memory;
    if (s.kind < K::FloatLoad)
        return G::Float;
    if (s.kind < K::Vector)
        return s.base ? G::FloatMemoryMoves : G::FloatMemory;
    if (s.kind < K::VectorLoad)
        return G::Vector;
    return s.base ? G::VectorMemoryMoves : G::VectorMemory;
}

ArmGroupCounts arm_group_counts(const ArmGroups& groups) {
    ArmGroupCounts c;
    for (const Share& s : kShares) {
        const std::uint64_t n = groups[static_cast<std::size_t>(s.group)];
        c.instructions += n * s.instructions;
        c.main += n * s.main;
        c.second += n * s.second;
        c.memory += s.memory ? n : 0;
        c.floats += s.floats ? n : 0;
        c.vectors += s.vectors ? n : 0;
        c.branches += s.branches ? n : 0;
    }
    c.main /= 2;
    c.second /= 2;
    return c;
}

}  // namespace vitaemu
