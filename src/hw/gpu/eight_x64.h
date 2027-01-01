// EightCode's instructions as x86-64 has them: which they are, and the pen that writes them (eight_code.cpp). A normal
// build has AVX2's, for eight lanes at a time. One with VITAEMU_AVX512 has AVX-512's, for two times eight beside each
// other, which each instruction treats alike.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <utility>

#include "hw/gpu/eight_code.h"
#include "hw/gpu/eight_pen.h"

namespace vitaemu {

// How an instruction is written: where its operands and its number go.
enum class EightShape : std::uint8_t { None, Two, TwoNumber, Choice, One, OneNumber, Shift, Out };
struct EightForm {
    EightShape shape = EightShape::None;
    x64::Emitter::Wide what{};
    std::uint8_t digit = 0;  // of a shift
};
constexpr EightForm eight_form_of(EightOp op) {
    using Op = EightOp;
    using Shape = EightShape;
    switch (op) {
    case Op::Add32: return {Shape::Two, {0x66, 0x0FFE}};
    case Op::And: return {Shape::Two, {0x66, 0x0FDB}};
    case Op::Or: return {Shape::Two, {0x66, 0x0FEB}};
    case Op::Xor: return {Shape::Two, {0x66, 0x0FEF}};
    case Op::Equal32: return {Shape::Two, {0x66, 0x0F76}};
    case Op::Min32: return {Shape::Two, {0x66, 0x0F3839}};
    case Op::Max32: return {Shape::Two, {0x66, 0x0F383D}};
    case Op::Multiply32: return {Shape::Two, {0x66, 0x0F3840}};
    case Op::MultiplyWide: return {Shape::Two, {0x66, 0x0FF4, true}};
    case Op::Add16: return {Shape::Two, {0x66, 0x0FFD}};
    case Op::Add8: return {Shape::Two, {0x66, 0x0FFC}};
    case Op::Equal16: return {Shape::Two, {0x66, 0x0F75}};
    case Op::MultiplyAdd16: return {Shape::Two, {0x66, 0x0FF5}};
    case Op::MinBytes: return {Shape::Two, {0x66, 0x0FDA}};
    case Op::MaxBytes: return {Shape::Two, {0x66, 0x0FDE}};
    case Op::AddFloats: return {Shape::Two, {0, 0x0F58}};
    case Op::MultiplyFloats: return {Shape::Two, {0, 0x0F59}};
    case Op::Sub32: return {Shape::Two, {0x66, 0x0FFA}};
    case Op::Sub16: return {Shape::Two, {0x66, 0x0FF9}};
    case Op::AndNot: return {Shape::Two, {0x66, 0x0FDF}};
    case Op::Greater32: return {Shape::Two, {0x66, 0x0F66}};
    case Op::RightEach: return {Shape::Two, {0x66, 0x0F3845}};
    case Op::LeftEach: return {Shape::Two, {0x66, 0x0F3847}};
    case Op::RightSignedEach: return {Shape::Two, {0x66, 0x0F3846}};
    case Op::Shuffle8: return {Shape::Two, {0x66, 0x0F3800}};
    case Op::MultiplyAddBytes: return {Shape::Two, {0x66, 0x0F3804}};
    case Op::Pack32: return {Shape::Two, {0x66, 0x0F382B}};
    case Op::Pack32Signed: return {Shape::Two, {0x66, 0x0F6B}};
    case Op::Pack16: return {Shape::Two, {0x66, 0x0F67}};
    case Op::LowBytes: return {Shape::Two, {0x66, 0x0F60}};
    case Op::HighBytes: return {Shape::Two, {0x66, 0x0F68}};
    case Op::LowHalves: return {Shape::Two, {0x66, 0x0F61}};
    case Op::HighHalves: return {Shape::Two, {0x66, 0x0F69}};
    case Op::SubFloats: return {Shape::Two, {0, 0x0F5C}};
    case Op::DivideFloats: return {Shape::Two, {0, 0x0F5E}};
    case Op::MinFloats: return {Shape::Two, {0, 0x0F5D}};
    case Op::MaxFloats: return {Shape::Two, {0, 0x0F5F}};
    case Op::Blend32: return {Shape::TwoNumber, {0x66, 0x0F3A02}};
    case Op::Blend16: return {Shape::TwoNumber, {0x66, 0x0F3A0E}};
    case Op::Insert: return {Shape::TwoNumber, {0x66, 0x0F3A38}};
    case Op::CompareFloats: return {Shape::TwoNumber, {0, 0x0FC2}};
    case Op::ChooseBytes: return {Shape::Choice, {0x66, 0x0F3A4C}};
    case Op::Logic: return {Shape::Choice};
    case Op::ChooseWords: return {Shape::Choice, {0x66, 0x0F3A4A}};
    case Op::Abs32: return {Shape::One, {0x66, 0x0F381E}};
    case Op::ToFloats: return {Shape::One, {0, 0x0F5B}};
    case Op::ToWhole: return {Shape::One, {0x66, 0x0F5B}};
    case Op::CutToWhole: return {Shape::One, {0xF3, 0x0F5B}};
    case Op::Root: return {Shape::One, {0, 0x0F51}};
    case Op::FromHalves: return {Shape::One, {0x66, 0x0F3813}};
    case Op::Widen16: return {Shape::One, {0x66, 0x0F3833}};
    case Op::Round: return {Shape::OneNumber, {0x66, 0x0F3A08}};
    case Op::Permute64: return {Shape::OneNumber, {0x66, 0x0F3A00, true}};
    case Op::Right32: return {Shape::Shift, {0x66, 0x0F72}, 2};
    case Op::Left32: return {Shape::Shift, {0x66, 0x0F72}, 6};
    case Op::RightSigned32: return {Shape::Shift, {0x66, 0x0F72}, 4};
    case Op::Right64: return {Shape::Shift, {0x66, 0x0F73, true}, 2};
    case Op::Left64: return {Shape::Shift, {0x66, 0x0F73, true}, 6};
    case Op::Right16: return {Shape::Shift, {0x66, 0x0F71}, 2};
    case Op::ToHalves: return {Shape::Out, {0x66, 0x0F3A1D}};
    case Op::Extract: return {Shape::Out, {0x66, 0x0F3A39}};
    default: return {};
    }
}

#ifndef VITAEMU_AVX512
class EightPen : public EightPenAtOnce {
public:
    static constexpr unsigned kRegisters = 16;
    static constexpr bool kGathersByMask = true;  // that is in a register of its own, and lost
    using Pair = unsigned;                        // which register it is
    static constexpr Pair pair(unsigned reg) { return reg; }

    explicit EightPen(x64::Emitter& to) : e_(to) {}

    void load(unsigned reg, x64::Mem from) { e_.wide({0, 0x0F10}, reg, 0, from); }
    void save(x64::Mem to, unsigned reg) { e_.wide({0, 0x0F11}, reg, 0, to); }
    void copy(unsigned to, unsigned from) { e_.wide({0, 0x0F28}, to, 0, static_cast<x64::Xmm>(from)); }
    void zero(unsigned reg) { e_.wide({0x66, 0x0FEF}, reg, reg, static_cast<x64::Xmm>(reg)); }
    // An operand that no register is kept for: the next instruction reads it itself.
    Pair borrow(x64::Mem from, bool /*same_halves*/) {
        lent_ = from;
        return kLent;
    }
    static bool may_borrow(EightOp op) {
        const EightShape shape = eight_form_of(op).shape;
        return shape != EightShape::Shift && shape != EightShape::Out;
    }

    void begin(const void* pool) {
        e_.address(x64::r14, pool);
        e_.mov(x64::rsi, 0u);
    }
    void again(x64::Emitter::Label& top) {
        e_.alu64(x64::Alu::Add, x64::rsi, 32);
        e_.alu64(x64::Alu::Cmp, x64::rsi, x64::r15);
        e_.jump(x64::If::Below, top);
    }
    void end() { e_.end_wide(); }
    void jump_if_any(unsigned mask, bool half, x64::Emitter::Label& to, std::uint32_t /*live*/) {
        e_.wide({0x66, 0x0F3817}, mask, 0, static_cast<x64::Xmm>(mask), half);
        e_.jump(x64::If::NotEqual, to);
    }
    void gather(unsigned to, const void* table, unsigned index, unsigned mask) {
        e_.address(x64::rax, table);
        e_.wide({0x66, 0x0F76}, mask, mask, static_cast<x64::Xmm>(mask));
        e_.gather(static_cast<x64::Xmm>(to), x64::rax, static_cast<x64::Xmm>(index), static_cast<x64::Xmm>(mask));
    }

    // to = a op b, or op b if it has one operand; c is what chooses.
    void work(EightOp op, unsigned to, Pair a, Pair b, Pair c, std::uint32_t number, bool /*full*/, bool /*plain*/) {
        const EightForm form = eight_form_of(op);
        x64::Emitter::Wide what = form.what;
        what.w = op == EightOp::Permute64;  // it says something else for AVX-512 only in the others
        switch (form.shape) {
        case EightShape::Shift: e_.wide(what, form.digit, to, static_cast<x64::Xmm>(b)); break;
        case EightShape::Out: e_.wide(what, b, 0, static_cast<x64::Xmm>(to)); break;
        default: b == kLent ? e_.wide(what, to, a, lent_) : e_.wide(what, to, a, static_cast<x64::Xmm>(b));
        }
        if (form.shape == EightShape::Choice) {
            e_.byte(c << 4);
        } else if (form.shape != EightShape::Two && form.shape != EightShape::One) {
            e_.byte(number & 0xFF);
        }
    }

private:
    static constexpr Pair kLent = kRegisters;
    x64::Emitter& e_;
    x64::Mem lent_{x64::none};
};
#else
// What comes of comparing two values stays in one of the registers for masks as long as nobody asks for the words.
class EightPen {
public:
    static constexpr unsigned kRegisters = 31;
    static constexpr bool kGathersByMask = false;
    static constexpr bool kJoinsLogic = true;
    using Pair = unsigned;  // which register it is
    static constexpr Pair pair(unsigned reg) { return reg; }

    explicit EightPen(x64::Emitter& to) : e_(to) { held_.of.fill(kNobody); }

    void load(unsigned reg, x64::Mem from) {
        forget(reg);
        e_.widest({0, 0x0F10}, reg, 0, from);
    }
    void save(x64::Mem to, unsigned reg) {
        settle(reg);
        e_.widest({0, 0x0F11}, reg, 0, to);
    }
    void copy(unsigned to, unsigned from) {
        settle(from);
        forget(to);
        e_.widest({0, 0x0F28}, to, 0, from);
    }
    void zero(unsigned reg) {
        forget(reg);
        e_.widest({0x66, 0x0FEF}, reg, reg, reg);
    }
    // An operand that no register is kept for: the next instruction reads it itself.
    Pair borrow(x64::Mem from, bool /*same_halves*/) {
        lent_ = from;
        return kLent;
    }
    static bool may_borrow(EightOp op) {
        return eight_form_of(op).shape != EightShape::Out && op != EightOp::FromHalves && op != EightOp::Widen16;
    }

    // Whose words each of the masks that come up stands for, which are not written yet: to go on elsewhere with.
    struct Held {
        std::array<std::uint8_t, 5> of;
    };
    const Held& held() const { return held_; }
    void take_up(const Held& held) {
        held_ = held;
        gone_ = 0;
    }
    // Whom nobody asks for after the next instruction.
    void let_go(std::uint32_t regs) {
        for (unsigned reg = 0; reg < kRegisters; reg++) {
            if (gone_ >> reg & 1)
                forget(reg);
        }
        gone_ = regs;
    }
    void settle(unsigned reg) {
        if (const unsigned mask = mask_of(reg)) {
            forget(reg);
            e_.widest({0xF3, 0x0F38'38}, reg, 0, mask);  // vpmovm2d
        }
    }

    void begin(const void* pool) {
        e_.address(x64::r14, pool);
        set_mask(kOdd, 0xAAAA'AAAA);
        e_.mov(x64::rsi, 0u);
    }
    void again(x64::Emitter::Label& top) {
        e_.alu64(x64::Alu::Add, x64::rsi, 64);
        e_.alu64(x64::Alu::Cmp, x64::rsi, x64::r15);
        e_.jump(x64::If::Below, top);
    }
    void end() { e_.end_wide(); }
    // live: a bit for each register that counts afterwards. These have their words by then, whichever way it goes.
    void jump_if_any(unsigned mask, bool half, x64::Emitter::Label& to, std::uint32_t live) {
        let_go(0);
        unsigned which = mask_of(mask);
        for (unsigned reg = 0; reg < kRegisters; reg++) {
            if (live >> reg & 1)
                settle(reg);
        }
        if (!which) {
            which = kWhich;
            e_.widest({0x66, 0x0F38'27}, kWhich, mask, mask);  // vptestmd
        }
        if (half) {
            masks({0xF2, 0x0F93}, x64::rax, 0, which, true);  // kmovd
            e_.test(x64::rax, kLowerHalves);
        } else {
            masks({0, 0x0F98}, which, 0, which, true);  // kortestw
        }
        e_.jump(x64::If::NotEqual, to);
    }
    void gather(unsigned to, const void* table, unsigned index, unsigned /*mask*/) {
        settle(index);
        forget(to);
        e_.address(x64::rax, table);
        masks({0, 0x0F46}, kWhich, kWhich, kWhich);  // kxnorw: all ones
        e_.gather_widest(to, x64::rax, index, kWhich);
    }

    // to = a op b, or op b if it has one operand; c is what chooses. full: it has the same bits all over a word.
    void work(EightOp op, unsigned to, Pair a, Pair b, Pair c, std::uint32_t number, bool full, bool /*plain*/) {
        using Op = EightOp;
        const EightForm form = eight_form_of(op);
        const bool chooses = form.shape == EightShape::Choice;
        if (is_done_with_masks(op, to, a, b))
            return;
        if (form.shape == EightShape::Two || form.shape == EightShape::TwoNumber || chooses)
            settle(a);
        if (b != kLent)
            settle(b);
        if (const unsigned mask = chooses ? mask_of(c) : 0; mask && op != Op::Logic) {
            forget(to);
            write({0x66, 0x0F38'64}, to, a, b, mask);  // vpblendmd
            return;
        }
        if (chooses)
            settle(c);
        if (op == Op::Equal32 || op == Op::Greater32 || op == Op::CompareFloats) {
            write(form.what, hold(to), a, b);
            if (op == Op::CompareFloats)
                e_.byte(number);
            return;
        }
        forget(to);
        switch (op) {
        case Op::Equal16:
            write(form.what, kWhich, a, b);
            e_.widest({0xF3, 0x0F38'28, true}, to, 0, kWhich);  // vpmovm2w
            break;
        case Op::Logic: join(to, a, b, c, number); break;
        case Op::ChooseBytes:
        case Op::ChooseWords: {
            if (full) {
                join(to, a, b, c, (kThird & kSecond) | (~kThird & kFirst));
                break;
            }
            const bool bytes = op == Op::ChooseBytes;
            e_.widest({0xF3, bytes ? 0x0F38'29u : 0x0F38'39u}, kWhich, 0, c);  // vpmovb2m, vpmovd2m
            write({0x66, bytes ? 0x0F38'66u : 0x0F38'64u}, to, a, b, kWhich);  // vpblendmb, vpblendmd
            break;
        }
        case Op::Blend32: blend({0x66, 0x0F38'64}, to, a, b, number & 0xFF); break;        // vpblendmd
        case Op::Blend16: blend({0x66, 0x0F38'66, true}, to, a, b, number & 0xFF); break;  // vpblendmw
        case Op::Insert:
            write(kPermute, kOwn, 0, b);
            e_.byte(0x44);
            set_mask(kWhich, kLowerHalves << 4);
            e_.widest({0x66, 0x0F38'64}, to, a, kOwn, kWhich);
            break;
        case Op::Extract:
            write(kPermute, to, 0, b);
            e_.byte(0xEE);
            break;
        case Op::ToHalves:  // both eights become one half, and have to be apart again
            e_.widest(form.what, b, 0, kOwn);
            e_.byte(0);
            e_.widest(kQuarters, to, kOwn, kOwn);
            e_.byte(0x50);
            break;
        case Op::FromHalves:
        case Op::Widen16:
            e_.widest(kQuarters, kOwn, b, b);
            e_.byte(0x08);
            e_.widest(form.what, to, 0, kOwn);
            break;
        default:
            form.shape == EightShape::Shift ? write(form.what, form.digit, to, b) : write(form.what, to, a, b);
            if (form.shape != EightShape::Two && form.shape != EightShape::One)
                e_.byte(number & 0xFF);
        }
    }

private:
    static constexpr unsigned kOwn = kRegisters;  // between two instructions for one
    static constexpr Pair kLent = kRegisters + 1;
    static constexpr std::uint8_t kNobody = kRegisters + 2;
    // The registers for masks, a bit for each lane: one for a mask that is used at once, one that stays as it is, and
    // behind them those that are held
    enum Mask : std::uint8_t { kAll, kWhich, kOdd, kHeld };
    static constexpr std::uint32_t kLowerHalves = 0x0F0F;  // of both eights
    // Of Logic's number what each value has alone
    static constexpr std::uint32_t kFirst = 0xF0, kSecond = 0xCC, kThird = 0xAA;
    static constexpr x64::Emitter::Wide kPermute{0x66, 0x0F3A'00, true};   // vpermq, in each eight
    static constexpr x64::Emitter::Wide kQuarters{0x66, 0x0F3A'43, true};  // vshufi64x2

    void set_mask(Mask to, std::uint32_t bits) {
        e_.mov(x64::rax, bits);
        masks({0xF2, 0x0F92}, to, 0, x64::rax, true);  // kmovd
    }
    // An instruction for these registers; of two of them the first one is none, and it is short then.
    void masks(x64::Emitter::Wide what, unsigned to, unsigned first, unsigned second, bool is_short = false) {
        e_.wide(what, to, first, static_cast<x64::Xmm>(second), is_short);
    }

    unsigned mask_of(unsigned reg) const {  // 0: it has its words
        const auto it = std::ranges::find(held_.of, reg);
        return it == held_.of.end() ? 0 : kHeld + static_cast<unsigned>(it - held_.of.begin());
    }
    void forget(unsigned reg) {
        std::ranges::replace(held_.of, static_cast<std::uint8_t>(reg), kNobody);
        gone_ &= ~(1u << reg);
    }
    unsigned hold(unsigned reg) {  // the mask that stands for this register from now on
        forget(reg);
        auto it = std::ranges::find_if(held_.of, [&](std::uint8_t of) { return of == kNobody || gone_ >> of & 1; });
        if (it == held_.of.end()) {
            it = held_.of.begin() + next_;
            next_ = (next_ + 1) % held_.of.size();
            settle(*it);
        }
        *it = static_cast<std::uint8_t>(reg);
        return kHeld + static_cast<unsigned>(it - held_.of.begin());
    }
    static constexpr std::uint32_t of_masks(EightOp op) {
        switch (op) {
        case EightOp::And: return 0x0F41;     // kandw
        case EightOp::AndNot: return 0x0F42;  // kandnw
        case EightOp::Or: return 0x0F45;      // korw
        default: return 0x0F47;               // kxorw
        }
    }
    // And, Or, Xor and AndNot of two masks; And of a mask and words
    bool is_done_with_masks(EightOp op, unsigned to, Pair a, Pair b) {
        using Op = EightOp;
        if (op != Op::And && op != Op::Or && op != Op::Xor && op != Op::AndNot)
            return false;
        const unsigned first = mask_of(a);
        const unsigned second = mask_of(b);
        if (first && second) {
            masks({0, of_masks(op)}, hold(to), first, second);
            return true;
        }
        if (op != Op::And || (!first && !second))
            return false;
        forget(to);
        write({0x66, 0x0F6F}, to, 0, first ? b : a, first | second, true);  // vmovdqa32
        return true;
    }
    void write(x64::Emitter::Wide what, unsigned to, unsigned a, Pair b, unsigned mask = kAll, bool clears = false) {
        b == kLent ? e_.widest(what, to, a, lent_, mask, clears) : e_.widest(what, to, a, b, mask, clears);
    }
    // number: of eight words or halves those that are b's
    void blend(x64::Emitter::Wide what, unsigned to, Pair a, Pair b, std::uint32_t number) {
        if (number == 0x55 && b != kLent) {
            std::swap(a, b);
            number = 0xAA;
        }
        if (number != 0xAA)
            set_mask(kWhich, number * 0x0101'0101);
        write(what, to, a, b, number == 0xAA ? kOdd : kWhich);
    }
    // vpternlogd works on what is in `to` already, and its number has the bits for that one, x and y. `to` can be any
    // of the three.
    void join(unsigned to, Pair a, Pair b, Pair c, std::uint32_t number) {
        const auto write_it = [&](Pair x, Pair y, std::uint32_t of_to, std::uint32_t of_x, std::uint32_t of_y) {
            std::uint32_t turned = 0;
            for (unsigned k = 0; k < 8; k++) {
                const unsigned from = (k & 4 ? of_to : 0) | (k & 2 ? of_x : 0) | (k & 1 ? of_y : 0);
                turned |= (number >> from & 1) << k;
            }
            write({0x66, 0x0F3A'25}, to, x, y);
            e_.byte(turned);
        };
        if (to == c) {
            write_it(a, b, 1, 4, 2);
        } else if (to == b) {
            write_it(a, c, 2, 4, 1);
        } else {
            if (to != a)
                e_.widest({0, 0x0F28}, to, 0, a);
            write_it(c, b, 4, 1, 2);
        }
    }

    x64::Emitter& e_;
    x64::Mem lent_{x64::none};
    Held held_{};
    std::uint32_t gone_ = 0;
    unsigned next_ = 0;
};
#endif

}  // namespace vitaemu
