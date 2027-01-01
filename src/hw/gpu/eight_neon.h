// Writes what EightCode notes down as ARM64's instructions: eight lanes are two registers of the processor, one
// for each four. What comes out is what x86-64's instructions of the same purpose give. Included by eight_code.cpp.
#pragma once

#include <cstdint>
#include <stdexcept>

#include "cpu/jit/x64_emitter.h"
#include "hw/gpu/eight_code.h"
#include "hw/gpu/eight_pen.h"

namespace vitaemu {

class EightPen : public EightPenAtOnce {
public:
    using Op = EightOp;
    static constexpr unsigned kRegisters = 14;     // of eight lanes: v0 to v27
    static constexpr bool kGathersByMask = false;  // that is in a register of its own
    // Where eight lanes are. A constant whose halves are the same takes one register for both.
    struct Pair {
        unsigned low, high;
    };
    static constexpr Pair pair(unsigned reg) { return {2 * reg, 2 * reg + 1}; }

    explicit EightPen(x64::Emitter& to) : e_(to) {}

    void load(unsigned reg, x64::Mem from) { load(pair(reg), from); }
    void save(x64::Mem to, unsigned reg) { memory(0xAD000000, 0x3D800000, pair(reg), to); }
    void copy(unsigned to, unsigned from) { copy(pair(to), pair(from)); }
    void zero(unsigned reg) { zero(pair(reg)); }
    // An operand that no register is kept for; it is there until the next instruction is written.
    Pair borrow(x64::Mem from, bool same_halves) {
        if (same_halves) {
            memory(0, 0x3DC00000, {kLent, kLent}, from);
        } else {
            load({kLent, kLent + 1}, from);
        }
        return {kLent, same_halves ? kLent : kLent + 1};
    }
    // Whether its second operand may be a borrowed one.
    static bool may_borrow(Op op) { return op != Op::MultiplyAddBytes && op != Op::Columns; }

    // What the loop over the lanes needs: rsi goes from rbx, rdi is the end.
    void begin(const void* pool) {
        e_.address(x64::r14, pool);
        code(0xAA1303F5);  // mov x21, x19
        code(0x8B1A0276);  // add x22, x19, x26
    }
    void again(x64::Emitter::Label& top) {
        code(0x910082B5);               // add x21, x21, #32
        code(0xEB1602BF);               // cmp x21, x22
        e_.jump_with(0x54000003, top);  // b.lo
    }
    void end() {}
    void jump_if_any(unsigned mask, bool half, x64::Emitter::Label& to, std::uint32_t /*live*/) {
        const Pair m = pair(mask);
        if (!half)
            three(0x4EA01C00, kOwn, m.low, m.high);
        three(0x6EA0A400, kOwn, half ? m.low : kOwn, half ? m.low : kOwn);  // umaxp
        code(0x9E660000 | kOwn << 5 | 12);                                  // fmov x12, d
        e_.jump_with(0xB500000C, to);                                       // cbnz x12
    }

    void gather(unsigned to, const void* table, unsigned index, unsigned /*mask*/) {
        e_.address(x64::rax, table);
        const Pair from = pair(index);
        const Pair out = pair(to);
        for (const bool high : {false, true}) {
            const unsigned i = high ? from.high : from.low;
            for (unsigned two = 0; two < 2; two++) {
                code(0x4E083C00 | two << 20 | i << 5 | 12);                                // mov x12, v.d[two]
                code(0xBC60D800 | 12 << 16 | 8 << 5 | (kLent + 2 * two));                  // ldr s, [x8, w12, sxtw #2]
                code(0x9360FC00 | 12 << 5 | 12);                                           // asr x12, x12, #32
                code(0xBC607800 | 12 << 16 | 8 << 5 | (kLent + 2 * two + 1));              // ldr s, [x8, x12, lsl #2]
                three(0x4E803800, kLent + 2 * two, kLent + 2 * two, kLent + 2 * two + 1);  // zip1 .4s
            }
            // The other half's index is still to be read if it is in the same register.
            three(0x4EC03800, high ? out.high : out.low, kLent, kLent + 2);  // zip1 .2d
        }
    }

    // to = a op b, or op b if it has one operand; c is what chooses. `to` may be any of them. full: all bits of what
    // chooses are the same in each byte or word. plain: no byte of the second operand is 16 to 127.
    void work(Op op, unsigned to_reg, Pair a, Pair b, Pair c, std::uint32_t number, bool full, bool plain) {
        const Pair to = pair(to_reg);
        const auto both = [&](std::uint32_t what) {
            three(what, to.low, a.low, b.low);
            three(what, to.high, a.high, b.high);
        };
        const auto turned = [&](std::uint32_t what) {
            three(what, to.low, b.low, a.low);
            three(what, to.high, b.high, a.high);
        };
        const auto one = [&](std::uint32_t what) {
            three(what, to.low, b.low, 0);
            three(what, to.high, b.high, 0);
        };
        const auto halves = [&](auto&& work) {
            work(to.low, a.low, b.low, c.low);
            work(to.high, a.high, b.high, c.high);
        };
        const auto shift = [&](std::uint32_t what, unsigned size, bool right) {
            if (number >= size && what != kShiftSigned)
                return zero(to);
            const unsigned by = std::min(number, size - 1);
            one(what | (right ? 2 * size - by : size + by) << 16);
        };
        switch (op) {
        case Op::Add32: return both(0x4EA08400);
        case Op::Add16: return both(0x4E608400);
        case Op::Add8: return both(0x4E208400);
        case Op::Sub32: return both(0x6EA08400);
        case Op::Sub16: return both(0x6E608400);
        case Op::And: return both(0x4E201C00);
        case Op::Or: return both(0x4EA01C00);
        case Op::Xor: return both(0x6E201C00);
        case Op::AndNot: return turned(0x4E601C00);
        case Op::Equal32: return both(0x6EA08C00);
        case Op::Equal16: return both(0x6E608C00);
        case Op::Greater32: return both(0x4EA03400);
        case Op::Min32: return both(0x4EA06C00);
        case Op::Max32: return both(0x4EA06400);
        case Op::MinBytes: return both(0x6E206C00);
        case Op::MaxBytes: return both(0x6E206400);
        case Op::Multiply32: return both(0x4EA09C00);
        case Op::MultiplyWide:
            three(0x4E801800, kOwn, a.low, a.high);  // uzp1 .4s: the even ones
            three(0x4E801800, kOwn + 1, b.low, b.high);
            three(0x2EA0C000, to.low, kOwn, kOwn + 1);  // umull
            return three(0x6EA0C000, to.high, kOwn, kOwn + 1);
        case Op::MultiplyAdd16:
            return halves([&](unsigned t, unsigned x, unsigned y, unsigned) {
                three(0x0E60C000, kOwn, x, y);         // smull
                three(0x4E60C000, kOwn + 1, x, y);     // smull2
                three(0x4EA0BC00, t, kOwn, kOwn + 1);  // addp
            });
        case Op::MultiplyAddBytes:
            return halves([&](unsigned t, unsigned x, unsigned y, unsigned) {
                three(0x2F08A400, kLent, x, 0);
                three(0x0F08A400, kLent + 1, y, 0);  // uxtl, sxtl
                three(0x6F08A400, kOwn, x, 0);
                three(0x4F08A400, kOwn + 1, y, 0);
                three(0x4E609C00, kLent, kLent, kLent + 1);
                three(0x4E609C00, kOwn, kOwn, kOwn + 1);
                three(0x4E401800, kLent + 1, kLent, kOwn);
                three(0x4E405800, kOwn + 1, kLent, kOwn);   // uzp1, uzp2 .8h
                three(0x4E600C00, t, kLent + 1, kOwn + 1);  // sqadd
            });
        case Op::AddFloats: return both(0x4E20D400);
        case Op::SubFloats: return both(0x4EA0D400);
        case Op::MultiplyFloats: return both(0x6E20DC00);
        case Op::DivideFloats: return both(0x6E20FC00);
        case Op::MinFloats:
        case Op::MaxFloats:  // the second one if they are the same, or one is no number
            return halves([&](unsigned t, unsigned x, unsigned y, unsigned) {
                op == Op::MinFloats ? three(0x6EA0E400, kOwn, y, x) : three(0x6EA0E400, kOwn, x, y);
                three(0x6E601C00, kOwn, x, y);         // bsl
                three(0x4EA0D800, kOwn + 1, kOwn, 0);  // fcmeq #0: 0, or too small to be normal, which gives 0
                three(0x6F3F0400, kOwn + 1, kOwn + 1, 0);
                three(0x4E601C00, t, kOwn, kOwn + 1);  // all but the sign
            });
        case Op::RightEach:
        case Op::LeftEach:
        case Op::RightSignedEach:
            return halves([&](unsigned t, unsigned x, unsigned y, unsigned) {
                code(0x4F010400 | kOwn);  // movi .4s, #32
                three(0x6EA06C00, kOwn, kOwn, y);
                if (op != Op::LeftEach)
                    three(0x6EA0B800, kOwn, kOwn, 0);  // neg
                three(op == Op::RightSignedEach ? 0x4EA04400 : 0x6EA04400, t, x, kOwn);
            });
        case Op::MoveEach: return both(0x6EA04400);  // ushl
        case Op::MostUnsigned32: return both(0x6EA06400);
        case Op::AboveUnsigned32: return both(0x6EA03400);
        case Op::ChooseBits:
            return halves([&](unsigned t, unsigned x, unsigned y, unsigned which) { choose(t, x, y, which); });
        case Op::Shuffle8:
            if (plain)
                return both(0x4E000000);  // tbl
            code(0x4F04E5E0 | kOwn);      // movi .16b, #0x8F
            return halves([&](unsigned t, unsigned x, unsigned y, unsigned) {
                three(0x4E201C00, kOwn + 1, y, kOwn);
                three(0x4E000000, t, x, kOwn + 1);
            });
        case Op::Pack32: return pack(to, a, b, 0x2E612800);
        case Op::Pack32Signed: return pack(to, a, b, 0x0E614800);
        case Op::Pack16: return pack(to, a, b, 0x2E212800);
        case Op::LowBytes: return both(0x4E003800);
        case Op::HighBytes: return both(0x4E007800);
        case Op::LowHalves: return both(0x4E403800);
        case Op::HighHalves: return both(0x4E407800);
        case Op::Blend32:
            blend(to.low, a.low, b.low, number & 15);
            return blend(to.high, a.high, b.high, number >> 4 & 15);
        case Op::Blend16: {
            std::uint32_t bytes = 0;  // of the first half and of the second one, which movi can only have the same
            for (unsigned n = 0; n < 8; n++)
                bytes |= (number >> n & 1 ? 3u : 0u) << 2 * n;
            code(0x6F00E400 | (bytes >> 5 & 7) << 16 | (bytes & 31) << 5 | kOwn);
            if ((bytes & 0xFF) != bytes >> 8) {
                code(0x6F00E400 | (bytes >> 13 & 7) << 16 | (bytes >> 8 & 31) << 5 | (kOwn + 1));
                three(0x4EC03800, kOwn, kOwn, kOwn + 1);
            }
            return halves([&](unsigned t, unsigned x, unsigned y, unsigned) { choose(t, x, y, kOwn); });
        }
        case Op::Insert: move(to.high, b.low); return move(to.low, a.low);
        case Op::CompareFloats:
            return halves([&](unsigned t, unsigned x, unsigned y, unsigned) {
                switch (number) {
                case kOrdered:
                case kUnordered:
                    three(0x4E20E400, kOwn, x, x);
                    if (x != y) {
                        three(0x4E20E400, kOwn + 1, y, y);
                        three(0x4E201C00, kOwn, kOwn, kOwn + 1);
                    }
                    return number == kOrdered ? move(t, kOwn) : three(0x6E205800, t, kOwn, 0);
                case kEqual: return three(0x4E20E400, t, x, y);
                case kLess: return three(0x6EA0E400, t, y, x);
                case kGreater: return three(0x6EA0E400, t, x, y);
                case kNotLess: return three(0x6E20E400, t, x, y);
                case kNotNotLess: three(0x6E20E400, kOwn, x, y); return three(0x6E205800, t, kOwn, 0);
                default: throw std::logic_error("a comparison that no shader needs");
                }
            });
        case Op::ChooseBytes:
        case Op::ChooseWords:
            return halves([&](unsigned t, unsigned x, unsigned y, unsigned which) {
                if (!full)
                    three(op == Op::ChooseBytes ? 0x4E20A800 : 0x4EA0A800, kOwn, which, 0);  // below 0?
                choose(t, x, y, full ? which : kOwn);
            });
        case Op::Columns:
            return halves([&](unsigned t, unsigned x, unsigned y, unsigned back) {
                constexpr unsigned kLow = kLent;
                constexpr unsigned kHigh = kLent + 1;
                constexpr unsigned kSum = kOwn;
                constexpr unsigned kMeet = kOwn + 1;
                three(0x4E201C00, kSum, x, back);
                three(0x4E205800, kSum, kSum, 0);  // and, cnt
                for (unsigned n = 1; n < 4; n++) {
                    three(0x6F000400 | (64 - n) << 16, kMeet, back, 0);
                    three(0x4E201C00, kMeet, x, kMeet);
                    three(0x4E205800, kMeet, kMeet, 0);
                    three(0x4E208400, kSum, kSum, kSum);
                    three(n == 1 ? 0x6E208400 : 0x4E208400, kSum, kMeet,
                          kSum);  // the first ones count as less than nothing
                }
                three(0x4E202800, kSum, kSum, 0);
                three(0x4E602800, kSum, kSum, 0);  // saddlp twice
                code(0x4F022400 | kMeet);          // movi .4s, #1, lsl #14
                three(0x2EA0C000, kLow, x, y);
                three(0x6EA0C000, kHigh, x, y);  // umull
                three(0x0EA0A000, kLow, kSum, kMeet);
                three(0x4EA0A000, kHigh, kSum, kMeet);  // smlsl
                if (number == 5) {
                    three(0x0F298C00, t, kLow, 0);  // rshrn #23, which adds 16 times 2^18 on the way
                    return three(0x4F298C00, t, kHigh, 0);
                }
                three(0x0F2D8400, t, kLow, 0);
                three(0x4F2D8400, t, kHigh, 0);  // shrn #19
                code(0x4F000500 | kMeet);        // movi .4s, #8
                three(0x4EA08400, t, t, kMeet);
            });
        case Op::TurnLow:
            return halves([&](unsigned t, unsigned, unsigned y, unsigned) {
                three(0x6E605800, kOwn, y, 0);
                three(0x6E200800, kOwn, kOwn, 0);  // rbit .16b, rev32 .16b
                three(0x6F320400, t, kOwn, 0);     // ushr #14
            });
        case Op::Abs32: return one(0x4EA0B800);
        case Op::ToFloats: return one(0x4E21D800);
        case Op::ToWhole:
        case Op::CutToWhole:  // the lowest number for whatever has no place
            return halves([&](unsigned t, unsigned, unsigned y, unsigned) {
                three(op == Op::ToWhole ? 0x4E21A800 : 0x4EA1B800, kOwn, y, 0);
                code(0x4F0265E0 | (kOwn + 1));  // movi .4s, #0x4F, lsl #24
                three(0x6EA0E400, kOwn + 1, kOwn + 1, y);
                code(0x4F046400 | t);  // movi .4s, #0x80, lsl #24
                three(0x6EA01C00, t, kOwn, kOwn + 1);
            });
        case Op::Root: return one(0x6EA1F800);
        case Op::FromHalves: three(0x4E217800, to.high, b.low, 0); return three(0x0E217800, to.low, b.low, 0);
        case Op::Widen16: three(0x6F10A400, to.high, b.low, 0); return three(0x2F10A400, to.low, b.low, 0);
        case Op::Round:
            if (number != 1)
                throw std::logic_error("a way to round that no shader needs");
            return one(0x4E219800);
        case Op::Permute64: {
            const auto two = [&](unsigned t, unsigned first, unsigned second) {
                const unsigned x = first & 2 ? b.high : b.low;
                const unsigned y = second & 2 ? b.high : b.low;
                if (first & 1) {
                    second & 1 ? three(0x4EC07800, t, x, y) : three(0x6E004000, t, x, y);  // zip2 .2d, ext #8
                } else if (second & 1) {
                    move(t, y);
                    code(0x6E080400 | x << 5 | t);  // mov t.d[0], x.d[0]
                } else {
                    three(0x4EC03800, t, x, y);
                }
            };
            two(kOwn, number & 3, number >> 2 & 3);
            two(kOwn + 1, number >> 4 & 3, number >> 6 & 3);
            return copy(to, {kOwn, kOwn + 1});
        }
        case Op::Right32: return shift(0x6F000400, 32, true);
        case Op::RightSigned32: return shift(kShiftSigned, 32, true);
        case Op::Left32: return shift(0x4F005400, 32, false);
        case Op::Right64: return shift(0x6F000400, 64, true);
        case Op::Left64: return shift(0x4F005400, 64, false);
        case Op::Right16: return shift(0x6F000400, 16, true);
        case Op::ToHalves:
            three(0x0E216800, kOwn, b.low, 0);
            three(0x4E216800, kOwn, b.high, 0);
            move(to.low, kOwn);
            return nothing(to.high);
        case Op::Extract: move(to.low, b.high); return nothing(to.high);
        default: throw std::logic_error("no instruction to write");
        }
    }

private:
    // v28 and v29 are lent, v30 and v31 are for what takes more than one instruction.
    static constexpr unsigned kLent = 28, kOwn = 30;
    static constexpr std::uint32_t kShiftSigned = 0x4F000400;
    static constexpr std::uint32_t kEqual = 0, kUnordered = 3, kOrdered = 7, kLess = 0x11, kNotNotLess = 0x19,
                                   kNotLess = 0x1D, kGreater = 0x1E;  // as _mm256_cmp_ps has them

    void code(std::uint32_t c) { e_.code(c); }
    void three(std::uint32_t what, unsigned to, unsigned a, unsigned b) { code(what | b << 16 | a << 5 | to); }
    void move(unsigned to, unsigned from) {
        if (to != from)
            three(0x4EA01C00, to, from, from);
    }
    void nothing(unsigned to) { code(0x6F00E400 | to); }
    void copy(Pair to, Pair from) {
        move(to.low, from.low);
        move(to.high, from.high);
    }
    void zero(Pair p) {
        nothing(p.low);
        nothing(p.high);
    }
    // The bits of b where `which` has ones, those of a elsewhere.
    void choose(unsigned to, unsigned a, unsigned b, unsigned which) {
        if (to == which)
            return three(0x6E601C00, to, b, a);  // bsl
        if (to == b)
            return three(0x6EE01C00, to, a, which);  // bif
        move(to, a);
        three(0x6EA01C00, to, b, which);  // bit
    }
    void blend(unsigned to, unsigned a, unsigned b, unsigned which) {
        if (which == 0 || which == 15)
            return move(to, which ? b : a);
        std::uint32_t bytes = 0;
        if ((which & 3) == which >> 2) {
            bytes = (which & 1 ? 0x0Fu : 0u) | (which & 2 ? 0xF0u : 0u);
            code(0x6F00E400 | bytes >> 5 << 16 | (bytes & 31) << 5 | kOwn);
            return choose(to, a, b, kOwn);
        }
        move(kOwn, a);
        for (unsigned n = 0; n < 4; n++) {
            if (which >> n & 1)
                code(0x6E000400 | (n << 3 | 4) << 16 | n << 13 | b << 5 | kOwn);  // mov .s[n], .s[n]
        }
        move(to, kOwn);
    }
    void pack(Pair to, Pair a, Pair b, std::uint32_t what) {
        for (const bool high : {false, true}) {
            three(what, kOwn, high ? a.high : a.low, 0);
            three(what | 0x40000000, kOwn, high ? b.high : b.low, 0);
            move(high ? to.high : to.low, kOwn);
        }
    }
    void load(Pair to, x64::Mem from) { memory(0xAD400000, 0x3DC00000, to, from); }
    // Both at once where that reaches, or each; two: none if there is only one.
    void memory(std::uint32_t two, std::uint32_t one, Pair p, x64::Mem m) {
        unsigned base = m.index != x64::none ? 21 : m.base == x64::r14 ? 25 : 19;
        auto d = static_cast<std::uint32_t>(m.disp);
        if (d + 16 > 0xFFF0) {
            code(0x91400000 | d >> 12 << 10 | base << 5 | 12);  // add x12, base, #.., lsl #12
            base = 12;
            d &= 0xFFF;
        }
        if (two && d <= 1008)
            return code(two | d / 16 << 15 | p.high << 10 | base << 5 | p.low);
        code(one | d / 16 << 10 | base << 5 | p.low);
        if (two)
            code(one | (d / 16 + 1) << 10 | base << 5 | p.high);
    }

    x64::Emitter& e_;
};

}  // namespace vitaemu
