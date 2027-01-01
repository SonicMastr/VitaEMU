#include "cpu/arm/arm_cost.h"

#include <algorithm>
#include <array>
#include <bit>
#include <optional>

#include "cpu/arm/arm_step.h"
#include "cpu/arm/arm_waits.h"

namespace vitaemu {
namespace {

// The core takes in two instructions a clock, the first for one unit that calculates and the second for the other
// (which does none that has a condition),
// and begins each as soon as what it needs is there and its unit is free, also before an earlier one that has to
// wait; but what has to do with the floating-point registers begins in order.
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
    {ArmKind::Nothing, Unit::Alu, 8, 0},
    {ArmKind::Alu, Unit::Alu, 8, 8},
    {ArmKind::Saturate, Unit::Multiply, 8, 8},
    {ArmKind::Multiply, Unit::Multiply, 16, 32},
    {ArmKind::MultiplyLong, Unit::Multiply, 16, 40},
    {ArmKind::MultiplyHalves, Unit::Multiply, 16, 24},
    {ArmKind::Load, Unit::Memory, 8, 24},
    {ArmKind::LoadSigned, Unit::Memory, 8, 32},
    {ArmKind::LoadTwo, Unit::Memory, 16, 24},
    {ArmKind::LoadMany, Unit::Memory, 0, 24},  // and by the number of registers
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
    {ArmKind::FloatMove, Unit::Float, 12, 24},
    {ArmKind::FloatAdd, Unit::Float, 10, 40},
    {ArmKind::FloatMultiply, Unit::Float, 12, 48},
    {ArmKind::FloatMultiplyAdd, Unit::Float, 8, 72},
    {ArmKind::FloatCompare, Unit::Float, 8, 16},
    {ArmKind::FloatConvert, Unit::Float, 20, 40},
    {ArmKind::FloatDivide, Unit::Float, 76, 120},
    {ArmKind::FloatRoot, Unit::Float, 100, 130},
    {ArmKind::DoubleAdd, Unit::Float, 20, 40},
    {ArmKind::DoubleMultiply, Unit::Float, 28, 56},
    {ArmKind::DoubleMultiplyAdd, Unit::Float, 28, 80},
    {ArmKind::DoubleConvert, Unit::Float, 20, 40},
    {ArmKind::DoubleDivide, Unit::Float, 184, 200},
    {ArmKind::DoubleRoot, Unit::Float, 200, 240},
    {ArmKind::ToFloat, Unit::Float, 15, 8},
    {ArmKind::FromFloat, Unit::Float, 16, 32},
    {ArmKind::FlagsFromFloat, Unit::Float, 8, 24},
    {ArmKind::FloatLoad, Unit::Memory, 9, 32},
    {ArmKind::FloatStore, Unit::Memory, 11, 8},
    {ArmKind::FloatLoadMany, Unit::Memory, 0, 24},
    {ArmKind::FloatStoreMany, Unit::Memory, 0, 8},
    {ArmKind::Vector, Unit::Float, 8, 16},
    {ArmKind::VectorQ, Unit::Float, 8, 16},
    {ArmKind::VectorShift, Unit::Float, 8, 24},
    {ArmKind::VectorMultiply, Unit::Float, 8, 40},
    {ArmKind::VectorMultiplyQ, Unit::Float, 16, 40},
    {ArmKind::VectorMultiplyWords, Unit::Float, 16, 48},
    {ArmKind::VectorMultiplyWordsQ, Unit::Float, 32, 48},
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

constexpr int kTogether = 10;     // instructions that are looked at with one another
constexpr int kTakenIn = 4;       // parts for each
constexpr unsigned kGroup = 16;   // bytes of code that come at a time,
constexpr int kFetched = 8;       // one such group a clock,
constexpr int kTaken = 16;        // and after a branch that is taken so much later,
constexpr unsigned kQuick = 64;   // unless it closes a loop of no more bytes
constexpr int kMayBeTaken = 1;    // after one that likely is not: for those that are
constexpr int kShifted = 8;       // what is shifted or extended first is needed earlier,
constexpr int kToAddress = 8;     // and what comes from memory, a shift or a product gets later into an address
constexpr int kStoredLater = 16;  // what is stored is needed later than where to,
constexpr int kAddedLater = 16;   // and what is added to a product later than what is multiplied,
constexpr int kAddedLaterFloat = 32;
constexpr int kMovedOn = 8;   // the address of a load or store, when that moves it
constexpr int kTooSoon = 24;  // a load so soon after the store of what it loads
constexpr int kPutAway = 24;  // waits until so long after that, when it is in the cache
// What the caches miss, for each instruction: a mean. In user code it is little; for the kernel's, a start of the
// console then takes two clocks an instruction, as measured.
constexpr unsigned kMissesUser = 1, kMissesKernel = 10;

constexpr int kHidden = 96;  // instructions that the core works on at most while a load waits
constexpr int kAhead = 64;   // parts: where nobody can say what comes next
constexpr int kMostSlack = 2047;
constexpr unsigned kStoredFirst = 72;  // parts: a barrier waits until the store before it is in the cache

constexpr int clocks_up(int parts) { return (parts + 7) & ~7; }

// The core at work on some instructions, one after the other. Times are in parts, from when it takes the first in.
class Work {
public:
    struct Began {
        int at, result;  // when it begins, and when what it makes can be used
    };
    Began begin(const ArmStep& s) {
        Timing t = kByKind[static_cast<std::size_t>(s.kind)];
        int busy = t.busy;
        int late = t.late;
        const bool many =
            s.kind == ArmKind::LoadMany || s.kind == ArmKind::StoreMany || (s.kind == ArmKind::Jump && s.registers);
        if (many) {
            busy = std::max(8, 4 * s.registers);  // two registers a clock
            t.unit = Unit::Memory;
        } else if (s.kind == ArmKind::VectorLoad) {
            busy = 16 + 8 * ((s.registers + 1) / 2);
        } else if (s.kind == ArmKind::VectorStore) {
            busy = std::max(24, 24 * s.registers - 8);
        } else if (s.kind == ArmKind::FloatLoadMany || s.kind == ArmKind::FloatStoreMany) {
            busy = std::max(8, 5 * s.registers);
            late += busy - 8;
        }
        fetch(s);
        if (t.unit == Unit::Alu && in_ % 8 >= kTakenIn && !s.conditional)
            t.unit = Unit::OtherAlu;
        int at = in_;
        in_ += many ? busy : kTakenIn;  // nothing comes in beside one of many registers
        int stored = 0;                 // when a store has what it stores
        const bool memory = t.unit == Unit::Memory;
        const auto when = [&](const Ready& r) {
            if (memory)
                return r.address;
            return t.unit == Unit::Multiply ? r.factor : r.value;
        };
        for (std::uint32_t v = s.reads; v; v &= v - 1) {
            const int n = std::countr_zero(v);
            at = std::max(at, when(ready_[n]) + (s.shifted >> n & 1 ? kShifted : 0));
        }
        for (std::uint32_t v = s.late; v; v &= v - 1) {
            const int then = ready_[std::countr_zero(v)].value;
            if (memory) {
                stored = std::max(stored, then - kStoredLater);  // the next access need not wait for it
            } else {
                at = std::max(at, then - kAddedLater);
            }
        }
        for (std::uint64_t v = s.reads_f; v; v &= v - 1)
            at = std::max(at, ready_f_[std::countr_zero(v)]);
        for (std::uint64_t v = s.late_f; v; v &= v - 1)
            at = std::max(at, ready_f_[std::countr_zero(v)] - (memory ? kStoredLater : kAddedLaterFloat));
        if (s.writes & ArmStep::kFlags && s.size == 4 && t.unit != Unit::Multiply && s.kind < ArmKind::FloatMove)
            at = std::max(at, flags_from_);  // one a clock, but for the short ones of Thumb
        int& unit = free_[static_cast<std::size_t>(t.unit)];
        at = std::max(at, unit);
        if (s.kind >= ArmKind::FloatMove)
            float_from_ = at = std::max(at, float_from_);
        unit = at + busy;
        if (s.writes & ArmStep::kFlags)
            flags_from_ = at + 8;
        if (memory)
            at = in_order(s, at);
        remember(s, at, at + busy);
        const bool later = memory || s.shifted || (s.kind >= ArmKind::Multiply && s.kind <= ArmKind::MultiplyHalves);
        const int result = at + late;
        const Ready ready{result, result + (memory ? kToAddress : 0), result + (later ? kToAddress : 0)};
        for (std::uint32_t v = s.writes; v; v &= v - 1)
            ready_[std::countr_zero(v)] = ready;
        for (std::uint32_t v = s.base; v; v &= v - 1)
            ready_[std::countr_zero(v)] = {at + kMovedOn, at + kMovedOn, at + kMovedOn};
        for (std::uint64_t v = s.writes_f; v; v &= v - 1)
            ready_f_[std::countr_zero(v)] = result;
        end_ = std::max({end_, at + std::max(busy, 4), stored + 4});
        go_on(s);
        return {at, result};
    }
    int over() const { return std::max({end_, in_, ended_}); }

private:
    static constexpr int kLongAgo = -64;

    // When what a register holds can be used: in a calculation, to multiply it, and for an address.
    struct Ready {
        int value = kLongAgo, factor = kLongAgo, address = kLongAgo;
    };
    struct Access {
        ArmPlace place;  // from what the register holds now
        int at = 0, over = 0;
        bool load = false;
    };

    // The code comes a group at a time, and only what came can be taken in.
    void fetch(const ArmStep& s) {
        const std::uint32_t group = s.address / kGroup;
        if (group_ && (later_ || *group_ != group))
            fetched_ += kFetched + later_;
        group_ = group;
        later_ = 0;
        in_ = std::max(in_, fetched_);
        if (s.kind == ArmKind::Nothing)
            in_ = clocks_up(in_);  // it is always the first of two
    }
    void go_on(const ArmStep& s) {
        const bool closes_loop =
            s.kind == ArmKind::BranchIf && s.goes && s.next <= s.address && s.address + s.size - s.next <= kQuick;
        if (s.goes || s.ends) {
            later_ = closes_loop ? 0 : kTaken;
        } else if (s.kind == ArmKind::BranchIf) {
            later_ = kMayBeTaken;
        }
        if (s.ends)
            ended_ = fetched_ + kFetched + later_;
    }
    // When a load or store can begin that could at `at`, for those before it of the same bytes.
    int in_order(const ArmStep& s, int at) const {
        const bool load = (s.writes | s.writes_f) != 0;
        const ArmPlace& p = s.place;
        if (p.base == ArmPlace::kUnknown)
            return at;
        for (const Access& a : accesses_) {
            const bool same = a.place.base == p.base && a.place.offset < p.offset + p.bytes &&
                              p.offset < a.place.offset + a.place.bytes;
            if (!same || load == a.load)
                continue;
            if (!load) {
                at = std::max(at, a.at + 8);
            } else if (at - a.at < kTooSoon) {
                at = a.over + kPutAway;
            }
        }
        return at;
    }
    void remember(const ArmStep& s, int at, int over) {
        for (Access& a : accesses_) {
            if (a.place.base == ArmPlace::kUnknown)
                continue;
            const std::uint32_t base = 1u << a.place.base;
            if (s.place.base == a.place.base && !(s.writes & base)) {
                a.place.offset -= s.place.moves;
            } else if ((s.writes | s.base) & base) {
                a.place.base = ArmPlace::kUnknown;
            }
        }
        if (s.place.base == ArmPlace::kUnknown || s.writes >> s.place.base & 1)
            return;
        Access& a = accesses_[next_access_++ % accesses_.size()];
        a = {s.place, at, over, (s.writes | s.writes_f) != 0};
        a.place.offset -= s.place.moves;
    }

    std::array<Ready, 17> ready_{};  // the registers and the flags,
    std::array<int, 64> ready_f_ = [] {
        std::array<int, 64> all{};
        all.fill(kLongAgo);
        return all;
    }();  // and the halves of the floating-point ones
    std::array<int, static_cast<std::size_t>(Unit::Count)> free_{};
    std::array<Access, 4> accesses_{};  // the last ones
    std::size_t next_access_ = 0;
    int in_ = 0, end_ = 0, float_from_ = 0, flags_from_ = kLongAgo;
    std::optional<std::uint32_t> group_;  // the code that came last,
    int fetched_ = 0, later_ = 0;         // when that was, and how much later the next comes
    int ended_ = 0;                       // when that would be if nobody knows where it goes on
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
