#include "cpu/arm/arm_cost.h"

#include <algorithm>
#include <array>
#include <bit>

#include "cpu/arm/arm_step.h"
#include "cpu/arm/arm_waits.h"

namespace vitaemu {
namespace {

// The core takes in two instructions a clock and begins each as soon as what it needs is there and
// the unit that does it is free, also before an earlier one that has to wait; but what has to do with the
// floating-point registers begins in order.
enum class Unit : std::uint8_t { Alu, OtherAlu, Multiply, Memory, Float, Branch, Count };

struct Timing {
    ArmKind kind;
    Unit unit;
    std::uint8_t busy;  // parts until the unit takes the next one
    std::uint8_t late;  // parts until the result can be used
};

// Set with the loops of one kind of instruction each, and checked with ordinary routines, that a
// program of our own ran on a dev kit.
constexpr Timing kTimings[] = {
    {ArmKind::Nothing, Unit::Alu, 4, 0},
    {ArmKind::Alu, Unit::Alu, 8, 8},
    {ArmKind::AluShifted, Unit::Alu, 8, 10},
    {ArmKind::AluByRegister, Unit::Alu, 8, 16},
    {ArmKind::Extend, Unit::Alu, 8, 16},
    {ArmKind::Saturate, Unit::Multiply, 8, 16},
    {ArmKind::Multiply, Unit::Multiply, 16, 32},
    {ArmKind::MultiplyLong, Unit::Multiply, 16, 40},
    {ArmKind::Load, Unit::Memory, 8, 32},
    {ArmKind::LoadNarrow, Unit::Memory, 8, 32},
    {ArmKind::LoadTwo, Unit::Memory, 16, 32},
    {ArmKind::LoadMany, Unit::Memory, 0, 32},  // and by the number of registers
    {ArmKind::Store, Unit::Memory, 8, 8},
    {ArmKind::StoreTwo, Unit::Memory, 16, 8},
    {ArmKind::StoreMany, Unit::Memory, 0, 8},
    {ArmKind::Preload, Unit::Memory, 32, 8},
    {ArmKind::Exclusive, Unit::Memory, 80, 80},
    {ArmKind::Barrier, Unit::Memory, 67, 67},
    {ArmKind::System, Unit::Alu, 8, 8},
    {ArmKind::Coprocessor, Unit::Multiply, 30, 30},
    {ArmKind::Branch, Unit::Branch, 4, 0},
    {ArmKind::BranchIf, Unit::Branch, 8, 0},
    {ArmKind::Call, Unit::Branch, 8, 8},
    {ArmKind::Jump, Unit::Branch, 8, 0},
    {ArmKind::FloatMove, Unit::Float, 12, 16},
    {ArmKind::FloatAdd, Unit::Float, 10, 40},
    {ArmKind::FloatMultiply, Unit::Float, 12, 48},
    {ArmKind::FloatMultiplyAdd, Unit::Float, 8, 72},
    {ArmKind::FloatCompare, Unit::Float, 8, 16},
    {ArmKind::FloatConvert, Unit::Float, 20, 40},
    {ArmKind::FloatDivide, Unit::Float, 80, 120},
    {ArmKind::FloatRoot, Unit::Float, 104, 130},
    {ArmKind::DoubleAdd, Unit::Float, 20, 40},
    {ArmKind::DoubleMultiply, Unit::Float, 28, 56},
    {ArmKind::DoubleMultiplyAdd, Unit::Float, 27, 80},
    {ArmKind::DoubleConvert, Unit::Float, 20, 40},
    {ArmKind::DoubleDivide, Unit::Float, 200, 200},
    {ArmKind::DoubleRoot, Unit::Float, 200, 240},
    {ArmKind::ToFloat, Unit::Float, 15, 24},
    {ArmKind::FromFloat, Unit::Float, 16, 40},
    {ArmKind::FlagsFromFloat, Unit::Float, 8, 24},
    {ArmKind::FloatLoad, Unit::Memory, 9, 24},
    {ArmKind::FloatStore, Unit::Memory, 11, 8},
    {ArmKind::FloatLoadMany, Unit::Memory, 0, 24},
    {ArmKind::FloatStoreMany, Unit::Memory, 0, 8},
    {ArmKind::Vector, Unit::Float, 8, 24},
    {ArmKind::VectorQ, Unit::Float, 8, 24},
    {ArmKind::VectorMultiply, Unit::Float, 8, 48},
    {ArmKind::VectorMultiplyQ, Unit::Float, 16, 48},
    {ArmKind::VectorMultiplyWords, Unit::Float, 16, 56},
    {ArmKind::VectorMultiplyWordsQ, Unit::Float, 32, 64},
    {ArmKind::VectorFloatAdd, Unit::Float, 8, 40},
    {ArmKind::VectorFloatAddQ, Unit::Float, 16, 48},
    {ArmKind::VectorFloatMultiply, Unit::Float, 8, 40},
    {ArmKind::VectorFloatMultiplyQ, Unit::Float, 16, 48},
    {ArmKind::VectorFloatMultiplyAdd, Unit::Float, 8, 72},
    {ArmKind::VectorFloatMultiplyAddQ, Unit::Float, 16, 100},
    {ArmKind::VectorPermute, Unit::Float, 8, 16},
    {ArmKind::VectorPermuteQ, Unit::Float, 16, 24},
    {ArmKind::VectorLoad, Unit::Memory, 24, 24},
    {ArmKind::VectorStore, Unit::Memory, 40, 8},
    {ArmKind::VectorLoadApart, Unit::Memory, 38, 32},
    {ArmKind::VectorStoreApart, Unit::Memory, 92, 8},
};

constexpr auto kByKind = [] {
    std::array<Timing, static_cast<std::size_t>(ArmKind::Count)> all{};
    for (const Timing& t : kTimings)
        all[static_cast<std::size_t>(t.kind)] = t;
    return all;
}();
static_assert(std::size(kTimings) == kByKind.size());

constexpr int kTogether = 7;      // instructions that are looked at with one another
constexpr int kTakenIn = 4;       // parts for each
constexpr int kTaken = 4;         // after a branch that is taken, from the next clock on
constexpr int kStoredLater = 16;  // what is stored is needed later than where to,
constexpr int kAddedLater = 16;   // and what is added to a product later than what is multiplied,
constexpr int kAddedLaterFloat = 32;
constexpr int kMovedOn = 8;  // the address of a load or store, when that moves it
// What the caches miss, for each instruction: a mean. In user code it is little; for the kernel's, a start of the
// console then takes two clocks an instruction, as measured.
constexpr unsigned kMissesUser = 1, kMissesKernel = 10;

constexpr int kHidden = 96;  // instructions that the core works on at most while a load waits
constexpr int kAhead = 64;   // parts: where nobody can say what comes next
constexpr int kMostSlack = 2047;
constexpr unsigned kStoredFirst = 72;  // parts: a barrier waits until the store before it is in the cache

constexpr int clocks_up(int parts) { return (parts + 7) & ~7; }

// The core at work on some instructions, one after the other. Times are in parts, from when it takes the first in.
struct Work {
    std::array<int, 17> ready{};
    std::array<int, 64> ready_f{};
    std::array<int, static_cast<std::size_t>(Unit::Count)> free{};
    int in = 0, end = 0, float_from = 0;

    struct Began {
        int at, result;  // when it begins, and when what it makes can be used
    };
    Began begin(const ArmStep& s) {
        Timing t = kByKind[static_cast<std::size_t>(s.kind)];
        int busy = t.busy;
        int late = t.late;
        if (s.kind == ArmKind::LoadMany || s.kind == ArmKind::StoreMany || (s.kind == ArmKind::Jump && s.registers)) {
            busy = std::max(8, 4 * s.registers);  // two registers a clock
            late += busy - 8;
            t.unit = Unit::Memory;
        } else if (s.kind == ArmKind::FloatLoadMany || s.kind == ArmKind::FloatStoreMany) {
            busy = 8 + 4 * s.registers;
            late += busy - 8;
        }
        int at = in;
        int stored = 0;  // when it can begin; when a store has what it stores
        in += kTakenIn;
        const bool memory = t.unit == Unit::Memory;
        for (std::uint32_t v = s.reads; v; v &= v - 1)
            at = std::max(at, ready[std::countr_zero(v)]);
        for (std::uint32_t v = s.late; v; v &= v - 1) {
            const int then = ready[std::countr_zero(v)];
            if (memory) {
                stored = std::max(stored, then - kStoredLater);  // the next access need not wait for it
            } else {
                at = std::max(at, then - kAddedLater);
            }
        }
        for (std::uint64_t v = s.reads_f; v; v &= v - 1)
            at = std::max(at, ready_f[std::countr_zero(v)]);
        for (std::uint64_t v = s.late_f; v; v &= v - 1)
            at = std::max(at, ready_f[std::countr_zero(v)] - (memory ? kStoredLater : kAddedLaterFloat));
        if (t.unit == Unit::Alu &&
            free[static_cast<std::size_t>(Unit::OtherAlu)] < free[static_cast<std::size_t>(Unit::Alu)])
            t.unit = Unit::OtherAlu;
        int& unit = free[static_cast<std::size_t>(t.unit)];
        at = std::max(at, unit);
        if (s.kind >= ArmKind::FloatMove)
            float_from = at = std::max(at, float_from);
        unit = at + busy;
        for (std::uint32_t v = s.writes; v; v &= v - 1)
            ready[std::countr_zero(v)] = at + late;
        for (std::uint32_t v = s.base; v; v &= v - 1)
            ready[std::countr_zero(v)] = at + kMovedOn;
        for (std::uint64_t v = s.writes_f; v; v &= v - 1)
            ready_f[std::countr_zero(v)] = at + late;
        end = std::max({end, at + std::max(busy, 4), stored + 4});
        if (s.goes || s.ends)
            in = clocks_up(in) + kTaken;
        return {at, at + late};
    }
    int over() const { return std::max(end, in); }
};

// How long these take together.
int together(const ArmStep* step, int count) {
    Work work;
    for (const ArmStep* s = step; s != step + count; s++)
        work.begin(*s);
    return work.over();
}

std::uint32_t half(const std::uint8_t* at) { return at[0] | std::uint32_t{at[1]} << 8; }

// The instructions from one on, the way that the code is likely to go, as far as it stays in the page.
class Following {
public:
    explicit Following(const ArmInstruction& at)
        : at_(at), thumb_(at.written != ArmCode::Arm), step(arm_step(at.code, at.written, at.address)) {}
    bool next() {
        constexpr std::uint32_t kPage = 0x1000;
        if (!at_.page || step.ends)
            return false;
        if (step.goes)
            thumb_ = step.thumb;
        const std::uint32_t next = step.next;
        const std::uint32_t place = next % kPage;
        if ((next ^ at_.address) / kPage != 0 || place + 4 > kPage)
            return false;
        const std::uint32_t first = half(at_.page + place);
        const std::uint32_t second = half(at_.page + place + 2);
        if (!thumb_) {
            step = arm_step(first | second << 16, ArmCode::Arm, next);
        } else if (first >> 11 >= 29) {
            step = arm_step(first << 16 | second, ArmCode::Thumb32, next);
        } else {
            step = arm_step(first, ArmCode::Thumb16, next);
        }
        return true;
    }

private:
    const ArmInstruction& at_;
    bool thumb_;

public:
    ArmStep step;
};

// More for a store that a barrier comes after, in which the store has to get out.
unsigned stored_first(const ArmInstruction& at) {
    Following code(at);
    const ArmKind kind = code.step.kind;
    const bool stores = kind == ArmKind::Store || kind == ArmKind::StoreTwo || kind == ArmKind::StoreMany;
    return stores && code.next() && code.step.kind == ArmKind::Barrier ? kStoredFirst : 0;
}

}  // namespace

unsigned arm_work(const ArmInstruction& at) {
    std::array<ArmStep, kTogether> steps;
    int count = 0;
    Following code(at);
    do {
        steps[count++] = code.step;
    } while (count < kTogether && code.next());
    return static_cast<unsigned>(std::max(together(steps.data(), count) - together(steps.data() + 1, count - 1), 1));
}

ArmHint arm_hint(const ArmInstruction& at) {
    Following code(at);
    const ArmStep first = code.step;
    ArmHint hint;
    switch (first.kind) {
    case ArmKind::Branch: hint.branch = ArmBranch::Direct; return hint;
    case ArmKind::BranchIf: hint.branch = ArmBranch::If; return hint;
    case ArmKind::Call: hint.branch = ArmBranch::Call; return hint;
    case ArmKind::Jump:
        if (first.writes & 1u << 14) {
            hint.branch = ArmBranch::CallIndirect;
        } else {
            hint.branch = first.reads & (1u << 13 | 1u << 14) ? ArmBranch::Return : ArmBranch::Indirect;
        }
        return hint;
    default: break;
    }
    Work work;
    const int there = work.begin(first).result;
    std::uint32_t wanted = first.writes & ~ArmStep::kFlags;
    std::uint64_t wanted_f = first.writes_f;
    if (kByKind[static_cast<std::size_t>(first.kind)].unit != Unit::Memory || !(wanted | wanted_f))
        return hint;
    int waits = 0;
    int count = 0;
    for (; (wanted | wanted_f) && count < kHidden && code.next(); count++) {
        const ArmStep& s = code.step;
        waits = work.begin(s).at - there;
        if ((s.reads | s.late) & wanted || (s.reads_f | s.late_f) & wanted_f) {
            // Others get ahead of one that waits, but not if it is for where to load from or store to.
            hint.blocks = s.reads & wanted && kByKind[static_cast<std::size_t>(s.kind)].unit == Unit::Memory;
            hint.slack = static_cast<unsigned>(std::clamp(waits, 0, kMostSlack));
            return hint;
        }
        wanted &= ~s.writes;
        wanted_f &= ~s.writes_f;
    }
    hint.slack = static_cast<unsigned>(wanted | wanted_f && count < kHidden ? std::clamp(waits + kAhead, 0, kMostSlack)
                                                                            : kMostSlack);
    return hint;
}

unsigned arm_work_hinted(const ArmInstruction& at) {
    return ArmCore::hinted(arm_work(at) + stored_first(at), arm_hint(at));
}

unsigned arm_cost(const ArmInstruction& at) {
    if (at.waits)
        return arm_work(at) + stored_first(at) + at.waits->share(at);
    return arm_work(at) + (at.privileged ? kMissesKernel : kMissesUser);
}

}  // namespace vitaemu
