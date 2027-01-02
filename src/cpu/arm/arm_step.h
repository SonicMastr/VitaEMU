// What an ARM instruction needs, changes and keeps busy: as much of its meaning as its timing takes.
#pragma once

#include <cstdint>

#include "cpu/arm/arm_core.h"

namespace vitaemu {

enum class ArmKind : std::uint8_t {
    Nothing,  // it, and hints
    Alu,
    Saturate,
    Multiply,
    MultiplyLong,
    MultiplyHalves,  // of 16 bits
    Load,
    LoadSigned,  // of less than a word, with its sign
    LoadTwo,
    LoadMany,
    Store,
    StoreTwo,
    StoreMany,
    Preload,
    Exclusive,
    Barrier,
    System,
    Coprocessor,
    Branch,
    BranchIf,
    Call,
    Jump,  // to an address in the instruction, the same with a condition, with a link, and to one from a register or
           // memory
    FloatMove,
    FloatAdd,
    FloatMultiply,
    FloatMultiplyAdd,
    FloatCompare,
    FloatConvert,
    FloatDivide,
    FloatRoot,
    DoubleAdd,
    DoubleMultiply,
    DoubleMultiplyAdd,
    DoubleConvert,
    DoubleDivide,
    DoubleRoot,
    ToFloat,
    FromFloat,
    FlagsFromFloat,
    FloatLoad,
    FloatStore,
    FloatLoadMany,
    FloatStoreMany,
    // Of vectors: of 64 bits, and of 128
    Vector,
    VectorQ,
    VectorShift,  // to another size too
    VectorMultiply,
    VectorMultiplyQ,
    VectorMultiplyWords,
    VectorMultiplyWordsQ,
    VectorFloatAdd,
    VectorFloatAddQ,
    VectorFloatMultiply,
    VectorFloatMultiplyQ,
    VectorFloatMultiplyAdd,
    VectorFloatMultiplyAddQ,
    VectorPermute,
    VectorPermuteQ,
    VectorLoad,
    VectorStore,
    VectorLoadApart,
    VectorStoreApart,
    Count
};

// Where a load or store goes, as far as the instruction tells: so far from what the register `base` holds.
struct ArmPlace {
    static constexpr std::uint8_t kUnknown = 15;

    std::uint8_t base = kUnknown;
    std::uint8_t bytes = 0;
    std::int32_t offset = 0;  // from the register before the instruction moves it,
    std::int32_t moves = 0;   // and how far it does that
};

struct ArmStep {
    static constexpr std::uint32_t kFlags = 1u << 16;

    ArmKind kind = ArmKind::Nothing;
    std::uint8_t size = 4;       // bytes of code
    std::uint8_t registers = 0;  // of a load or store of many: words, or double words of vectors
    bool goes = false;           // the code goes on at `next`: a branch, by which way it is likely to go
    bool ends = false;           // where it goes on is not known
    bool thumb = false;          // how the code there is written
    bool conditional = false;    // it may not be done; of Thumb's, whose condition is not in the code, never set
    std::uint32_t address = 0;
    std::uint32_t next = 0;
    std::uint32_t to = 0;                           // the address in a branch, whether it is likely to go there or not
    std::uint32_t reads = 0, late = 0, writes = 0;  // r0 to r14, and kFlags; `late`: what a store puts away
    std::uint32_t shifted = 0;                      // of `reads`: what is shifted or extended first
    std::uint32_t base = 0;  // the address a load or store moves on: written too, and before what is loaded
    ArmPlace place;
    std::uint64_t reads_f = 0, late_f = 0,
                  writes_f = 0;  // a bit for each half of d0 to d31; `late_f`: also what is added to a product
};

ArmStep arm_step(std::uint32_t code, ArmCode written, std::uint32_t address);

// Which branch it is for the branch predictor.
enum class ArmBranch : std::uint8_t { None, If, Direct, Call, CallIndirect, Return, Indirect };
ArmBranch arm_branch(const ArmStep& s);

// What of an instruction a core remembers (ArmWay): kind, link, wide, and in `to` the address in a Branch.
ArmWay arm_way(std::uint32_t code, ArmCode written, std::uint32_t address);

}  // namespace vitaemu
