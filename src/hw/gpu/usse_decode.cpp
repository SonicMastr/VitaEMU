// The instructions of the shader processor, taken apart.
#include <algorithm>
#include <cstdio>
#include <unordered_map>

#include "hw/gpu/usse.h"

namespace vitaemu {

namespace {
using Operation = UsseInstruction::Operation;
using Bank = UsseOperand::Bank;
using Swizzle = std::array<std::uint8_t, 4>;

constexpr std::uint8_t X = 0, Y = 1, Z = 2, W = 3, One = 5;
constexpr Swizzle kFour[16] = {{X, X, X, X}, {Y, Y, Y, Y}, {Z, Z, Z, Z}, {W, W, W, W}, {X, Y, Z, W}, {Y, Z, W, W}, {X, Y, Z, Z}, {X, X, Y, Z},
                               {X, Y, X, Y}, {X, Y, W, Z}, {Z, X, Y, W}, {Z, W, Z, W}, {Y, Z, X, Z}, {X, X, Y, Y}, {X, Z, W, W}, {X, Y, Z, One}};
constexpr Swizzle kThree[16] = {{X, X, X, W}, {Y, Y, Y, W}, {Z, Z, Z, W}, {W, W, W, W}, {X, Y, Z, W}, {Y, Z, W, W}, {X, X, Y, W}, {X, Y, X, W},
                                {Y, Y, X, W}, {Y, Y, Z, W}, {Z, X, Y, W}, {X, Z, Y, W}, {Y, Z, X, W}, {Z, Y, X, W}, {Z, Z, Y, W}, {X, Y, One, W}};
// The second set of orders.
constexpr std::uint8_t Zero = 4, Two = 6, Half = 7, None = 255;
constexpr Swizzle kFourMore[16] = {{Y, Z, X, W}, {Z, W, X, Y}, {X, Z, W, Y}, {Y, Y, W, W}, {W, Y, Z, W}, {W, Z, W, Z}, {X, Y, Z, X}, {Z, Z, W, W},
                                   {X, W, Z, X}, {Y, Y, Y, X}, {Y, Y, Y, Z}, {X, Z, Y, W}, {X, X, X, Y}, {Z, Y, X, W}, {Y, Y, Z, Z}, {Z, Z, Z, Y}};
constexpr Swizzle kThreeMore[16] = {{X, Y, Y, W}, {Y, X, Y, W}, {X, X, Z, W}, {Y, X, X, W}, {X, Y, Zero, W}, {X, One, Zero, W}, {Zero, Zero, Zero, W}, {One, One, One, W},
                                    {Half, Half, Half, W}, {Two, Two, Two, W}, {X, Zero, Zero, W}, {None}, {None}, {None}, {None}, {None}};
// Of pairs of operations: the last four are fixed values, and the second set has room for what they displaced.
constexpr Swizzle kFixed[4] = {{Zero, Zero, Zero, Zero}, {Half, Half, Half, Half}, {One, One, One, One}, {Two, Two, Two, Two}};
constexpr Swizzle kPairFourMore[5] = {{Z, W, Z, W}, {Y, Z, X, Z}, {X, X, Y, Y}, {X, Z, W, W}, {X, Y, Z, One}};
constexpr Swizzle kPairThreeMore[5] = {{X, Z, Y, W}, {Y, Z, X, W}, {Z, Y, X, W}, {Z, Z, Y, W}, {X, Y, One, W}};
// Of the first multiply-and-add, whose operands choose among eight orders each.
constexpr Swizzle kMad32[3][8] = {{{X, X}, {Y, Y}, {Z, Z}, {W, W}, {X, Y}, {Y, Z}, {X, Y}, {Z, W}},
                                  {{X, X}, {Y, Y}, {Z, Z}, {W, W}, {X, Y}, {X, Y}, {Y, Y}, {W, Y}},
                                  {{X, X}, {Y, Y}, {Z, Z}, {W, W}, {X, Y}, {X, Z}, {X, X}, {X, Y}}};
constexpr Swizzle kMad16[3][8] = {{{X, X, X, X}, {Y, Y, Y, Y}, {Z, Z, Z, Z}, {W, W, W, W}, {X, Y, Z, W}, {Y, Z, X, W}, {X, Y, W, W}, {Z, W, X, Y}},
                                  {{X, X, X, X}, {Y, Y, Y, Y}, {Z, Z, Z, Z}, {W, W, W, W}, {X, Y, Z, W}, {X, Y, Y, Z}, {Y, Y, W, W}, {W, Y, Z, W}},
                                  {{X, X, X, X}, {Y, Y, Y, Y}, {Z, Z, Z, Z}, {W, W, W, W}, {X, Y, Z, W}, {X, Z, W, W}, {X, X, Y, Z}, {X, Y, Z, Z}}};

// Constants that are no numbers but tell where a program runs
constexpr std::uint32_t kPipeNumber = 64 + 17, kCoreNumber = 64 + 45;

struct Decoder {
    std::uint32_t high, low, at;
    bool secondary;

    [[noreturn]] void unknown(const char* what = "") const {
        char text[120];
        std::snprintf(text, sizeof text, "shader instruction 0x%08x'%08x at 0x%08x%s%s", static_cast<unsigned>(high), static_cast<unsigned>(low),
                      static_cast<unsigned>(at), *what ? ": " : "", what);
        throw GpuUnknown(text);
    }
    std::uint32_t h(unsigned top, unsigned bottom) const { return high >> bottom & ((2u << (top - bottom)) - 1); }
    std::uint32_t l(unsigned top, unsigned bottom) const { return low >> bottom & ((2u << (top - bottom)) - 1); }
    bool h(unsigned n) const { return high >> n & 1; }
    bool l(unsigned n) const { return low >> n & 1; }
    void only(std::uint32_t known) const {  // the bits of the high word that are understood or do not matter
        if (high & ~known)
            unknown("an option of it");
    }

    // Predicates, in the three ways in which they are written.
    void when(UsseInstruction& i, std::uint32_t how, unsigned positive) const {
        if (!how)
            return;
        i.unless = how > positive;
        i.when = static_cast<std::int8_t>(i.unless ? how - positive - 1 : how - 1);
        if (how == 7)
            unknown("a predicate");
    }

    // A register; doubled numbers count pairs. The last four temporaries are the internal ones.
    // long_number: of seven bits although it counts pairs.
    UsseOperand reg(Bank bank, std::uint32_t n, bool doubled, bool long_number = false) const {
        UsseOperand o;
        if (secondary && (bank == Bank::Primary || bank == Bank::Secondary))
            bank = bank == Bank::Primary ? Bank::Secondary : Bank::Primary;
        const std::uint32_t first = doubled && !long_number ? 60 : 124;
        if (bank == Bank::Constant && !doubled && (n == kPipeNumber || n == kCoreNumber)) {
            o.bank = Bank::Immediate;  // there is one of each, number 0
            return o;
        }
        if (bank == Bank::Temporary && n >= first) {
            o.bank = Bank::Internal;
            o.reg = static_cast<std::uint8_t>(n - first);
            return o;
        }
        o.bank = bank;
        if (n >= 64 && (bank == Bank::Constant || doubled))
            unknown("a register that is not there");
        o.reg = static_cast<std::uint8_t>(doubled && bank != Bank::Constant ? n * 2 : n);
        return o;
    }
    UsseOperand first_source(bool extended, bool bank, std::uint32_t n, bool doubled, bool long_number = false) const {
        return reg(extended ? (bank ? Bank::Secondary : Bank::Output) : (bank ? Bank::Primary : Bank::Temporary), n, doubled, long_number);
    }
    UsseOperand source(bool extended, std::uint32_t bank, std::uint32_t n, bool doubled, bool long_number = false) const {
        static constexpr Bank kBanks[4] = {Bank::Temporary, Bank::Output, Bank::Primary, Bank::Secondary};
        if (!extended)
            return reg(kBanks[bank], n, doubled, long_number);
        if (bank == 1)
            return reg(Bank::Constant, n, doubled);
        if (bank == 2) {
            UsseOperand o;
            o.bank = Bank::Immediate;
            o.value = n;
            return o;
        }
        unknown("an indexed register");
    }
    // A register number of six bits that counts single registers: the last four are the internal ones.
    UsseOperand six(UsseOperand o) const {
        if (o.bank == Bank::Temporary && o.reg >= 60) {
            o.bank = Bank::Internal;
            o.reg = static_cast<std::uint8_t>(o.reg - 60);
        }
        return o;
    }

    // A register of four bytes. The numbers from 64 on are of 10-bit fixed point instead, each in
    // that register, less 64, and the next.
    UsseOperand four(UsseOperand o) const {
        if (o.bank == Bank::Internal)
            unknown("10-bit fixed point in an internal register");
        if (o.bank != Bank::Constant && o.bank != Bank::Immediate && o.reg >= 64) {
            o.reg = static_cast<std::uint8_t>(o.reg - 64);
            o.ten = true;
        }
        return o;
    }

    UsseOperand target(bool extended, std::uint32_t bank, std::uint32_t n, bool doubled, bool long_number = false) const {
        static constexpr Bank kBanks[3] = {Bank::Temporary, Bank::Output, Bank::Primary};
        if (extended && bank == 0)
            return reg(Bank::Secondary, n, doubled, long_number);
        if (extended || bank == 3)
            unknown("its target");
        return reg(kBanks[bank], n, doubled, long_number);
    }
    UsseOperand ordered(UsseOperand o, const Swizzle& swizzle, bool negate = false, bool absolute = false) const {
        if (swizzle[0] == None)
            unknown("an order of channels");
        o.swizzle = swizzle;
        o.negate = negate;
        o.absolute = absolute;
        return o;
    }

    void mad(UsseInstruction& i) const {
        const bool halves = h(26);
        i.operation = Operation::Mad;
        i.from = i.to = halves ? UsseFormat::F16 : UsseFormat::F32;
        only(0x07FF'FFFF);  // bits 20 and 22 do not change what the disassembler shows: hints for the scheduler
        when(i, h(25, 24), 2);
        i.target = target(h(19), h(1, 0), l(27, 22), true);
        i.mask = static_cast<std::uint8_t>(h(10, 7));
        if (i.target.bank != Bank::Internal) {
            if (halves ? h(8) || h(10) : h(9) || h(10))
                unknown("channels that the target does not have");
            i.mask = static_cast<std::uint8_t>(halves ? (h(7) ? 3 : 0) | (h(9) ? 12 : 0) : h(8, 7));
        }
        const auto& orders = halves ? kMad16 : kMad32;
        i.source[0] = ordered(reg(h(2) ? Bank::Primary : Bank::Temporary, l(17, 12), true), orders[0][h(21) * 4u + l(19, 18)], false, h(18));
        i.source[1] = ordered(source(h(17), l(31, 30), l(11, 6), true), orders[1][h(12) * 4u + l(21, 20)], h(5), h(6));
        i.source[2] = ordered(source(h(16), l(29, 28), l(5, 0), true), orders[2][h(15) * 4u + h(14, 13)], h(3), h(4));
    }

    void arithmetic(UsseInstruction& i, bool halves) const {
        static constexpr Operation kOperations[8] = {Operation::Mul,    Operation::Add, Operation::Fraction, Operation::SlopeX,
                                                     Operation::SlopeY, Operation::Min, Operation::Max,      Operation::Dot};
        i.operation = kOperations[l(14, 12)];
        i.from = i.to = halves ? UsseFormat::F16 : UsseFormat::F32;
        only(0x1FFF'FFFF);
        when(i, h(26, 24), 3);
        i.mask = static_cast<std::uint8_t>(h(10, 7));
        i.target = target(h(19), h(1, 0), l(27, 22), true);
        const Swizzle first = {static_cast<std::uint8_t>(l(17, 15)), static_cast<std::uint8_t>(l(20, 18)), static_cast<std::uint8_t>(h(3, 2) << 1 | l(21, 21)),
                               static_cast<std::uint8_t>(h(22, 21) << 1 | h(18, 18))};
        i.source[0] = ordered(source(h(17), l(31, 30), l(11, 6), true), first, h(5), h(6));
        i.source[1] = ordered(source(h(16), l(29, 28), l(5, 0), true), kFour[h(15, 12)], false, h(4));
    }

    // Gives how often a dot product repeats: then it takes one row after the other, and
    // gives one channel after the other.
    unsigned internal_mad(UsseInstruction& i) const {
        const unsigned repeat = h(13, 12) + 1;
        when(i, h(26, 24), 3);
        if (repeat > 1 && (h(16, 15) || h(21)))
            unknown("how it repeats");
        if (repeat == 1 && h(16, 15) != 3)
            unknown("a repeat mode");
        i.from = i.to = UsseFormat::F32;
        i.mask = static_cast<std::uint8_t>(h(10, 7));
        i.target = target(h(19), h(1, 0), l(27, 22), true);
        const auto& orders = h(20) ? kFour : kThree;
        if (h(21)) {
            i.operation = Operation::Mad;
            const auto& more = h(20) ? kFourMore : kThreeMore;
            i.source[0] = ordered(source(h(17), l(31, 30), l(5, 0), true), (l(10) ? more : orders)[l(9, 6)], h(6), h(5));
            i.source[1] = ordered(reg(Bank::Temporary, 60 + l(29, 28), true), (h(2) ? more : orders)[l(21, 18)], l(11), h(14));
            i.source[2] = ordered(reg(Bank::Temporary, 60 + l(13, 12), true), (h(22) ? more : orders)[l(17, 14)], h(4), h(3));
            return 1;
        }
        i.operation = Operation::Dot;
        only(0x1F9F'FFE3);
        i.channels = h(20) ? 4 : 3;
        const Swizzle first = {static_cast<std::uint8_t>(l(8, 6)), static_cast<std::uint8_t>(l(11, 9)), static_cast<std::uint8_t>(l(14, 12)),
                               static_cast<std::uint8_t>(l(17, 15))};
        i.source[0] = ordered(source(h(17), l(31, 30), l(5, 0), true), first, h(6), h(5));
        i.source[1] = ordered(reg(Bank::Temporary, 60 + l(29, 28), true), orders[l(21, 18)], false, h(14));
        return repeat;
    }

    // Two operations at once. One writes any register, the other an internal one, and of their
    // operands only one is any register.
    void pair(UsseInstruction& a, UsseInstruction& b) const {
        struct Kind {
            Operation operation;
            unsigned sources;
            bool single;
        };
        const auto kind = [&](std::uint32_t n) -> Kind {
            switch (n) {
            case 0:
                return {Operation::Mad, 3, false};
            case 1:
                return {Operation::Dot, 2, true};
            case 2:
                return {Operation::Dot, 1, true};  // with itself
            case 3:
                return {Operation::Mul, 2, false};
            case 4:
                return {Operation::Add, 2, false};
            case 5:
                return {Operation::Move, 1, false};
            case 6:
                return {Operation::ReciprocalRoot, 1, true};
            case 7:
                return {Operation::Reciprocal, 1, true};
            case 8:
                return {Operation::Mad, 3, true};
            case 9:
                return {Operation::Add, 2, true};
            case 10:
                return {Operation::Mul, 2, true};
            case 11:
                return {Operation::Fraction, 2, true};
            case 12:
                return {Operation::Exp2, 1, true};
            case 13:
                return {Operation::Log2, 1, true};
            default:
                unknown("one of the two");
            }
        };
        const bool four = h(27), halves = h(21), first_writes = h(10);
        const Kind first = kind((!four && h(22) ? 8 : 0) | h(14, 12)), second = kind((h(11) ? 8 : 0) | l(20, 18));
        if (!((h(11) ? 8 : 0) | l(20, 18)))
            unknown("the second of the two");
        only(0x2FFF'FFFF);
        if (h(20))
            unknown("an option of it");
        when(a, h(25, 24), 2);
        when(b, h(25, 24), 2);

        const std::uint32_t others = l(9, 7) | (four && h(22) ? 8 : 0);
        const auto set = [&](UsseInstruction& i, const Kind& k, bool writes) {
            i.operation = k.operation;
            i.single = k.single && k.operation != Operation::Dot;
            i.from = i.to = halves ? UsseFormat::F16 : UsseFormat::F32;
            i.channels = four ? 4 : 3;
            if (!writes) {
                i.target = reg(Bank::Temporary, 60 + l(29, 28), true);
                i.mask = static_cast<std::uint8_t>(others);
                return;
            }
            i.target = target(false, h(1, 0), l(27, 21), !k.single, true);
            i.mask = static_cast<std::uint8_t>(i.target.bank == Bank::Internal ? (four ? 15 : 7) : k.single ? (halves ? 3 : 1) : halves ? 15 : 3);
        };
        set(a, first, first_writes);
        set(b, second, !first_writes);
        a.with_next = true;

        // Which operands go where, by how many each has: U any register, 0 to 2 the internal ones.
        static constexpr const char* kFirst[3][4] = {{"U", "0", "1", "2"}, {"U1", "0U", "01", ""}, {"U12", "0U2", "01U", "012"}};
        static constexpr const char* kSecond[3][3][4] = {{{"0", "U", "U", "U"}, {"01", "U1", "0U", "1U"}, {"012", "U12", "0U2", "0U1"}},
                                                         {{"0", "1", "U", ""}, {"02", "12", "2U", ""}, {"", "", "", ""}},
                                                         {{"0", "1", "2", "U"}, {"", "", "", ""}, {"", "", "", ""}}};
        const auto order = [&](std::uint32_t n, bool more = false) -> const Swizzle& {
            if (!more)
                return n >= 12 ? kFixed[n - 12] : (four ? kFour : kThree)[n];
            if (four)
                return n >= 11 ? kPairFourMore[n - 11] : kFourMore[n];
            if (n >= 11)
                unknown("an order of channels");
            return n >= 6 ? kPairThreeMore[n - 6] : kThreeMore[n];
        };
        const auto give = [&](UsseInstruction& i, const Kind& k, const char* places) {
            if (!*places)
                unknown("where its operands are");
            for (unsigned n = 0; n < k.sources; n++) {
                UsseOperand& o = i.source[n];
                switch (places[n]) {
                case 'U':
                    o = ordered(source(false, l(31, 30), l(6, 0), !k.single || k.operation == Operation::Dot, true),
                                order(h(19, 16), first.sources < 2 && l(15)), h(15), first.sources < 2 && l(14));
                    break;
                case '0':
                    o = ordered(reg(Bank::Temporary, 60 + l(11, 10), true), order(h(9, 6)));
                    break;
                case '1':
                    o = ordered(reg(Bank::Temporary, 60 + l(13, 12), true), order(h(5, 2)), h(26));
                    break;
                default:
                    o = reg(Bank::Temporary, 60 + (first.sources >= 2 ? l(15, 14) : 2), true);
                    break;
                }
            }
            if (k.operation == Operation::Dot && k.sources == 1)
                i.source[1] = i.source[0];
        };
        give(a, first, kFirst[first.sources - 1][l(17, 16)]);
        give(b, second, kSecond[first.sources - 1][second.sources - 1][l(17, 16)]);
    }

    void complex(UsseInstruction& i) const {
        static constexpr Operation kOperations[4] = {Operation::Reciprocal, Operation::ReciprocalRoot, Operation::Log2, Operation::Exp2};
        only(0x37FF'FF7B | 0x80);
        when(i, h(26, 24), 4);
        if (h(15, 12) || h(22, 21) > 1 || h(8, 7) > 1)
            unknown();
        i.operation = kOperations[h(10, 9)];
        i.single = true;
        i.from = h(8, 7) ? UsseFormat::F16 : UsseFormat::F32;
        i.to = h(22, 21) ? UsseFormat::F16 : UsseFormat::F32;
        i.mask = static_cast<std::uint8_t>(l(3, 0));
        i.target = target(h(19), h(1, 0), l(27, 21), true, true);
        const std::uint8_t channel = static_cast<std::uint8_t>(h(4, 3));
        i.source[0] = ordered(source(h(17), l(31, 30), l(13, 7), true, true), {channel, channel, channel, channel}, h(5), h(6));
    }

    // A move, or the second or the third by a test of the first: cmov tests each channel by
    // itself, cmov8 by the bytes of one register.
    void move(UsseInstruction& i) const {
        const std::uint32_t kind = h(15, 14), type = h(10, 8);
        static constexpr UsseFormat kTypes[8] = {UsseFormat::U8,  UsseFormat::S16, UsseFormat::S32, UsseFormat::C10,
                                                 UsseFormat::F16, UsseFormat::F32, UsseFormat::C10, UsseFormat::C10};
        i.from = i.to = kTypes[type];
        const bool floats = type == 4 || type == 5, ten = type == 3, pairs = floats || ten;
        only(0x3FFF'FFFF);
        when(i, h(26, 24), 4);
        if (kind > 2 || type > 5 || (ten && kind) || (!kind && (h(22, 21) || h(7))) || (kind && h(21)))
            unknown();
        i.operation = !kind ? Operation::Move : floats ? Operation::Choose : Operation::Select;
        i.by_byte = kind == 2;
        const std::uint32_t mask = l(27, 24);
        const auto whole_or_float = [&](UsseOperand o) { return pairs ? o : six(o); };
        i.target = whole_or_float(target(h(19), h(1, 0), l(23, 18), pairs));
        i.mask = static_cast<std::uint8_t>(mask);
        if (type == 4 && i.target.bank != Bank::Internal) {
            if (mask & 10)
                unknown();
            i.mask = static_cast<std::uint8_t>((mask & 1 ? 3 : 0) | (mask & 4 ? 12 : 0));
        }
        const Swizzle& order = kFour[h(6, 3)];
        if ((!pairs && h(6, 3) != 4) || (ten && h(6, 3) == 15))
            unknown("an order of whole numbers");
        if ((type == 1 && mask > 3) || (type == 2 && mask != 15))
            unknown("a mask of whole numbers");
        i.source[0] = ordered(whole_or_float(source(h(17), l(31, 30), l(11, 6), pairs)), order);
        if (ten && (i.target.bank == Bank::Internal || i.source[0].bank == Bank::Internal || i.source[0].bank == Bank::Constant || i.source[0].bank == Bank::Immediate))
            unknown("10-bit fixed point from there");
        if (!kind)
            return;
        i.source[1] = i.source[0];
        i.source[0] = whole_or_float(first_source(h(18), h(2), l(17, 12), floats));
        i.source[2] = ordered(whole_or_float(source(h(16), l(29, 28), l(5, 0), floats)), order);
        // is zero, is not, is below, is not above
        i.zero = h(22) == h(7) ? 1 : 2;
        i.sign = h(22) ? 1 : 0;
        i.both = !(h(22) && h(7));
        if (!h(22))
            i.zero = h(7) ? 2 : 1;
    }

    // What a test computes, and of what: the field that the tests of predicates and of masks share.
    void tested(UsseInstruction& i) const {
        using Alu = UsseInstruction::Alu;
        const std::uint32_t unit = l(19, 18), operation = l(17, 14);
        i.both = h(7);
        i.zero = static_cast<std::uint8_t>(h(9, 8));
        i.sign = static_cast<std::uint8_t>(h(11, 10));
        if (!i.zero || i.zero == 3 || i.sign == 3 || (!i.sign && !i.both))
            unknown("a test");
        if (unit == 0 && (operation == 2 || operation == 13 || operation == 14)) {
            i.from = h(15) ? UsseFormat::F32 : UsseFormat::F16;
            i.alu = operation == 2 ? Alu::Sum : operation == 13 ? Alu::Product : Alu::Difference;
        } else if (unit == 1 && operation >= 6) {
            static constexpr UsseFormat kTypes[10] = {UsseFormat::S16, UsseFormat::S16, UsseFormat::S16, UsseFormat::U16, UsseFormat::U16,
                                                      UsseFormat::U16, UsseFormat::S32, UsseFormat::U32, UsseFormat::S32, UsseFormat::U32};
            static constexpr Alu kAlu[10] = {Alu::Sum, Alu::Difference, Alu::Product, Alu::Sum, Alu::Difference,
                                             Alu::Product, Alu::Sum, Alu::Sum, Alu::Difference, Alu::Difference};
            i.from = kTypes[operation - 6];
            i.alu = kAlu[operation - 6];
        } else if (unit == 2 && operation == 8) {  // of bytes: the one a compiler compares booleans with
            i.from = UsseFormat::U8;
            i.alu = Alu::Difference;
        } else if (unit == 3 && (operation <= 5 || operation == 7)) {
            static constexpr Alu kAlu[8] = {Alu::And, Alu::Or, Alu::Xor, Alu::ShiftLeft, Alu::ShiftRight, Alu::RotateLeft, Alu::First, Alu::ShiftRightSigned};
            i.from = UsseFormat::U32;
            i.alu = kAlu[operation];
        } else {
            unknown("what it tests");
        }
    }

    void test(UsseInstruction& i) const {
        i.operation = Operation::Test;
        only(0x4FFF'FFFF);
        when(i, h(26, 24), 4);
        if (h(13, 12) || h(6) || l(20))  // it repeats, or it also keeps the value
            unknown("an option of it");
        tested(i);
        i.predicate = static_cast<std::uint8_t>(h(3, 2));
        const std::uint8_t c = static_cast<std::uint8_t>(h(5, 4));
        const bool floats = i.from == UsseFormat::F32 || i.from == UsseFormat::F16;
        const bool fours = i.from == UsseFormat::U8 && h(18);  // some of them, by their numbers, of 10-bit fixed point
        if (!floats && !fours && h(18))
            unknown("an option of it");
        if ((i.from == UsseFormat::S32 || i.from == UsseFormat::U32) && c)
            unknown("a channel of a whole number");
        const std::uint8_t second = floats && h(14) ? std::uint8_t{0} : c;
        i.mask = 1;
        i.source[0] = ordered(source(h(17), l(31, 30), l(13, 7), floats, true), {c, c, c, c}, floats && h(18));
        i.source[1] = ordered(source(h(16), l(29, 28), l(6, 0), floats, true), {second, second, second, second});
        if (fours)
            for (unsigned k = 0; k < 2; k++)
                i.source[k] = four(i.source[k]);
    }

    // The same tests for four channels, or one whole number, written as ones and noughts.
    void compare_mask(UsseInstruction& i) const {
        i.operation = Operation::CompareMask;
        only(0x7FFF'FFFF);
        when(i, h(26, 24), 4);
        if (h(6) || h(3, 2) || !l(20) || h(5, 4) == 3)
            unknown("an option of it");
        tested(i);
        const bool floats = i.from == UsseFormat::F32 || i.from == UsseFormat::F16;
        const bool whole32 = i.from == UsseFormat::S32 || i.from == UsseFormat::U32;
        if ((!floats && !whole32) || (whole32 && (h(14) || h(18))))
            unknown("a mask of that");
        i.marks = static_cast<UsseInstruction::Marks>(h(5, 4));
        i.channels = floats ? 4 : 1;
        i.target = target(h(19), h(1, 0), l(27, 21), floats, true);
        i.source[0] = ordered(source(h(17), l(31, 30), l(13, 7), floats, true), {0, 1, 2, 3}, floats && h(18));
        i.source[1] = source(h(16), l(29, 28), l(6, 0), floats, true);
        // Of the second operand two registers are read: a third and a fourth 32-bit number are 0.
        const bool short_of = i.from == UsseFormat::F32 && i.source[1].bank != Bank::Internal && i.source[1].bank != Bank::Constant;
        i.source[1].swizzle = h(14) ? Swizzle{0, 0, 0, 0} : short_of ? Swizzle{0, 1, 4, 4} : Swizzle{0, 1, 2, 3};
    }

    // a * b + c of 16 bits, twice. Bit 11 says that they have a sign, which nothing that is left shows.
    void mad_short(UsseInstruction& i) const {
        i.operation = Operation::MadShort;
        i.from = i.to = UsseFormat::S16;
        when(i, h(26, 25), 2);
        if (h(24) || h(20) || h(15) || h(10) || h(9, 8) > 1 || h(7, 6) > 1 || h(5, 3))
            unknown();
        i.target = target(h(19), h(1, 0), l(27, 21), false);
        i.source[0] = first_source(false, h(2), l(20, 14), false);
        i.source[1] = source(h(17), l(31, 30), l(13, 7), false);
        i.source[2] = source(h(16), l(29, 28), l(6, 0), false);
        i.source[2].negate = h(21);
        i.offset = (h(6) ? 0xFFu : 0xFFFFu) | (h(8) ? 0xFFu : 0xFFFFu) << 16;  // what counts of b and c
    }

    // Words of memory: one after the other (fetch), or one, at the sum of three operands. A number
    // counts words; a register counts bytes.
    // a * b + c of 32 bits in two steps, by a half of a each; the two together give the low 32
    // bits of the product with the sum, which are the same with and without a sign.
    void mad_wide(UsseInstruction& i) const {
        i.operation = Operation::Mad32;
        i.from = i.to = UsseFormat::U32;
        only(0xFFDF'F387);  // bit 22 is such a hint, 18 the end
        when(i, h(26, 24), 4);
        i.high = h(20);
        i.target = target(h(19), h(1, 0), l(27, 21), false, true);
        i.source[0] = first_source(h(15), h(2), l(20, 14), false, true);
        i.source[1] = source(h(17), l(31, 30), l(13, 7), false, true);
        i.source[2] = source(h(16), l(29, 28), l(6, 0), false, true);
        i.source[1].negate = h(8);
        i.source[2].negate = h(7);
    }

    // a * b + c, of one half of a and one of b.
    void mad_halves(UsseInstruction& i) const {
        i.operation = Operation::Mad16;
        i.from = i.to = UsseFormat::U32;
        only(0xFFEF'7887);  // bit 22 is such a hint, 18 the end
        when(i, h(26, 25), 2);
        i.high = h(24);
        i.second_high = h(21);
        i.is_signed = h(11);
        i.target = target(h(19), h(1, 0), l(27, 21), false, true);
        i.source[0] = first_source(false, h(2), l(20, 14), false, true);
        i.source[1] = source(h(17), l(31, 30), l(13, 7), false, true);
        i.source[2] = source(h(16), l(29, 28), l(6, 0), false, true);
    }

    void load(UsseInstruction& i) const {
        i.operation = Operation::Load;
        only(0xEFFF'FFFF);
        when(i, h(26, 24), 4);
        const bool one = h(21);
        // Bit 10: of the memory that is each instance's own, one word at a time.
        i.local = h(10);
        if (h(11) || h(9, 8) || h(5, 4) || h(3) || h(1) || h(19) || (one && h(15, 12)) || (i.local && !one))
            unknown("a kind of load");
        i.channels = static_cast<std::uint8_t>(h(15, 12) + 1);
        i.target = reg(h(7) ? Bank::Primary : Bank::Temporary, l(27, 21), false);
        i.source[0] = first_source(h(18), h(2), l(20, 14), false);
        // A fetch steps to the next word before it reads: the tables of the programs give the start
        // of a buffer less one word.
        i.offset = one ? 0 : 4;
        const UsseOperand more[2] = {source(h(17), l(31, 30), l(13, 7), false), source(h(16), l(29, 28), l(6, 0), false)};
        for (unsigned k = 0; k < 2; k++) {
            if (more[k].bank == Bank::Immediate) {
                i.offset += more[k].value * 4;
                i.source[1 + k] = more[k];
                i.source[1 + k].value = 0;
            } else {
                i.source[1 + k] = more[k];
            }
        }
        if (i.target.bank == Bank::Internal || i.source[0].bank == Bank::Internal || i.source[1].bank == Bank::Internal || i.source[2].bank == Bank::Internal)
            unknown("where it loads from");
        if (i.local)
            local_offset(i);
    }

    // A local address is a base and, in one register, the offset (low half) and the size of
    // each instance's part (high half). As a number: the word in four bits, and pairs of words.
    static std::uint32_t local_number(std::uint32_t v) { return v >> 4 << 19 | (v & 15) << 2; }
    void local_offset(UsseInstruction& i) const {
        if (i.source[1].bank == Bank::Immediate && i.source[2].bank != Bank::Immediate)
            std::swap(i.source[1], i.source[2]);
        const bool number = i.source[1].bank == Bank::Immediate;
        if (i.source[2].bank != Bank::Immediate || i.offset != (number ? l(13, 7) * 4 : 0))
            unknown("an offset into local memory");
        if (number)
            i.source[1].value = local_number(l(13, 7)), i.offset = 0;
    }

    void store(UsseInstruction& i) const {
        i.operation = Operation::Store;
        i.local = true;
        only(0xF8E7'0404);
        when(i, h(26, 24), 4);
        if (!h(21) || !h(10))
            unknown("a kind of store");
        i.source[0] = first_source(h(18), h(2), l(20, 14), false);
        i.source[1] = source(h(17), l(31, 30), l(13, 7), false);
        i.source[2] = source(h(16), l(29, 28), l(6, 0), false);
        if (l(27, 21) || i.source[2].bank == Bank::Immediate)
            unknown("a kind of store");
        if (i.source[1].bank == Bank::Immediate)
            i.source[1].value = local_number(i.source[1].value);
        for (const UsseOperand& o : i.source)
            if (o.bank == Bank::Internal || o.bank == Bank::Constant)
                unknown("what it stores, or where");
    }

    void pack(UsseInstruction& i) const {
        i.operation = Operation::Pack;
        only(0x47FF'FFFF);
        when(i, h(26, 24), 4);
        i.from = static_cast<UsseFormat>(h(11, 9));
        i.to = static_cast<UsseFormat>(h(8, 6));
        if (i.from == UsseFormat::O8 || i.to == UsseFormat::O8)
            unknown();
        i.normalize = l(18);
        // 10-bit fixed point is a number of its own, not whole: only to and from floats, or moved. The
        // compiler sets the bit of normalizing where it becomes a float, never where it is written.
        const UsseFormat other = i.from == UsseFormat::C10 ? i.to : i.from;
        const bool fixed = i.from == UsseFormat::C10 || i.to == UsseFormat::C10;
        const bool moved = i.from == i.to;
        if (fixed && ((other != UsseFormat::F16 && other != UsseFormat::F32 && !moved) || i.normalize != (i.from == UsseFormat::C10 && !moved)))
            unknown("a conversion of 10-bit fixed point");
        i.mask = static_cast<std::uint8_t>(h(5, 2));
        i.target = target(h(19), h(1, 0), l(27, 21), false);
        const bool wide = i.from == UsseFormat::F32;
        // One for each channel that is written, in their order.
        const Swizzle named = {static_cast<std::uint8_t>(wide ? l(7, 7) << 1 | l(0, 0) : l(1, 0)), static_cast<std::uint8_t>(l(17, 16)),
                               static_cast<std::uint8_t>(l(15, 14)), static_cast<std::uint8_t>(l(20, 19))};
        Swizzle parts{};
        for (unsigned c = 0, n = 0; c < 4; c++)
            if (i.mask >> c & 1)
                parts[c] = named[n++];
        // Four 32-bit floats come out of two pairs of registers, or all out of one internal register.
        i.source[0] = ordered(wide ? source(h(17), l(31, 30), l(13, 8), true) : source(h(17), l(31, 30), l(13, 7), false), parts);
        i.source[1] = wide ? ordered(source(h(16), l(29, 28), l(6, 1), true), parts) : i.source[0];
        if (i.two_sources() && i.source[1].bank == Bank::Internal)
            for (unsigned c = 0; c < 4; c++)
                if ((i.mask >> c & 1) && parts[c] > 1)
                    unknown("half of a pack from an internal register");
        if (i.from == UsseFormat::C10 && (i.source[0].bank == Bank::Internal || i.source[0].bank == Bank::Constant || i.source[0].bank == Bank::Immediate))
            unknown("10-bit fixed point from there");
        if (i.to == UsseFormat::C10 && i.target.bank == Bank::Internal)
            unknown("10-bit fixed point in an internal register");
    }

    void bits(UsseInstruction& i) const {
        const unsigned group = high >> 27;
        i.operation = group == 0x0A   ? (h(3) ? Operation::Or : Operation::And)
                      : group == 0x0B ? Operation::Xor
                      : group == 0x0C ? (h(3) ? Operation::RotateLeft : Operation::ShiftLeft)
                                      : (h(3) ? Operation::ShiftRightSigned : Operation::ShiftRight);
        only(0x7FFF'FFFF);
        when(i, h(26, 24), 4);
        if (group == 0x0B && h(3))
            unknown();
        const bool halves = h(2);
        if (halves && group > 0x0B)  // the others do the same for both halves as for the whole
            i.from = i.to = UsseFormat::U16;
        i.repeat = static_cast<std::uint8_t>(h(15, 12) + 1);
        i.target = target(h(19), h(1, 0), l(27, 21), false);
        i.source[0] = source(h(17), l(31, 30), l(13, 7), false);
        i.source[1] = source(h(16), l(29, 28), l(6, 0), false);
        if (i.source[1].bank == Bank::Immediate) {
            std::uint32_t v = l(6, 0) | l(20, 14) << 7 | h(5, 4) << 14;
            const unsigned by = h(10, 6);
            if (halves && by)
                unknown("a turned number of 16 bits");
            v = by ? v << by | v >> (32 - by) : halves ? v << 16 | v : v;
            i.source[1].value = h(11) ? ~v : v;
        } else if (h(10, 4) || l(20, 14)) {
            unknown();
        } else {
            i.source[1].negate = h(11);
        }
    }

    void blend(UsseInstruction& i) const {
        using Of = UsseInstruction::Factor::Of;
        i.operation = Operation::Blend;
        i.from = i.to = UsseFormat::U8;
        when(i, h(26, 25), 2);
        i.target = four(target(h(19), h(1, 0), l(27, 21), false));
        i.source[0] = four(source(h(17), l(31, 30), l(13, 7), false));
        i.source[1] = four(source(h(16), l(29, 28), l(6, 0), false));
        // The numbers of the factors, by those that there are in each form of it
        const auto among = [&](std::initializer_list<Of> all, std::uint32_t number, bool inverted) -> UsseInstruction::Factor {
            const Of of = number < all.size() ? all.begin()[number] : Of::Zero;
            if (number && of == Of::Zero)
                unknown("a factor");
            return {of, inverted};
        };
        const auto of_alpha = [&](const UsseInstruction::Factor& f) -> UsseInstruction::Factor {
            if (f.of == Of::Saturated && (i.mask & 8))
                unknown("a saturated factor of the alpha");
            const Of of = f.of == Of::FirstColour ? Of::FirstAlpha : f.of == Of::SecondColour ? Of::SecondAlpha : f.of == Of::ThirdColour ? Of::ThirdAlpha : f.of;
            return {of == Of::Saturated ? Of::Zero : of, f.inverted};
        };
        const unsigned group = high >> 27;
        if (group == 0x10) {
            const auto colour = {Of::Zero, Of::FirstColour, Of::SecondColour, Of::FirstAlpha, Of::SecondAlpha, Of::Saturated};
            const auto alpha = {Of::Zero, Of::FirstAlpha, Of::SecondAlpha};
            i.repeat = static_cast<std::uint8_t>(h(14, 12) + 1);
            i.colour = {{among(colour, h(8, 6), h(24)), among(colour, h(5, 3), h(15))}};
            i.alpha = {{among(alpha, h(21, 20), h(11)), among(alpha, h(10, 9), h(2))}};
            i.colour_meets = static_cast<std::uint8_t>(l(19, 18));
            i.alpha_meets = static_cast<std::uint8_t>(l(17, 16));
            i.source[0].less_colour = l(20);
            if (l(15, 14) || (l(20) && (i.colour[0].of == Of::FirstColour || i.colour[1].of == Of::FirstColour)))
                unknown("an option of it");
            if (i.repeat > 1 && (i.target.ten || i.source[0].ten || i.source[1].ten))
                unknown("a repeat of 10-bit fixed point");
        } else if (group == 0x11) {  // of three: what is first here is the second there
            const auto colour = {Of::Zero, Of::Saturated, Of::FirstColour, Of::FirstAlpha, Of::ThirdColour, Of::ThirdAlpha, Of::SecondColour, Of::SecondAlpha};
            const auto alpha = {Of::Zero, Of::ThirdAlpha, Of::FirstAlpha, Of::SecondAlpha};
            if (h(21) || h(11, 10))
                unknown("an option of it");
            i.source[2] = four(first_source(false, h(2), l(20, 14), false));
            i.colour = {{among(colour, h(8, 6), h(24)), among(colour, h(5, 3), h(15))}};
            i.alpha = {{among(alpha, h(13, 12), h(14)), of_alpha(i.colour[1])}};
            i.colour_meets = h(20);
            i.alpha_meets = h(9);
        } else {
            const auto colour = {Of::Zero, Of::Saturated, Of::FirstColour, Of::FirstAlpha, Of::Zero, Of::Zero, Of::SecondColour, Of::SecondAlpha};
            if (h(2))
                unknown("an option of it");
            i.mask = static_cast<std::uint8_t>(h(14, 12) | h(11) << 3);
            i.colour = {{among(colour, h(8, 6), h(24)), among(colour, h(5, 3), h(15))}};
            i.alpha = {{of_alpha(i.colour[0]), of_alpha(i.colour[1])}};
            i.colour_meets = static_cast<std::uint8_t>(h(21, 20));
            i.alpha_meets = static_cast<std::uint8_t>(h(10, 9));
        }
    }

    // a * b + c of four bytes each, whole numbers.
    void mad_four(UsseInstruction& i) const {
        i.operation = Operation::MadFour;
        i.from = i.to = UsseFormat::U8;
        when(i, h(26, 25), 2);
        i.target = four(target(h(19), h(1, 0), l(27, 21), false));
        i.source[0] = four(source(h(17), l(31, 30), l(13, 7), false));
        i.source[1] = four(source(h(16), l(29, 28), l(6, 0), false));
        i.source[2] = four(first_source(false, h(2), l(20, 14), false));
        const bool ten = i.target.ten;
        for (const UsseOperand& o : i.source)
            if (o.ten != ten)
                unknown("bytes and 10-bit fixed point together");
        i.held = h(11);
        i.source[2].negate = h(3);
        i.source[0].less_colour = h(24), i.source[0].less_alpha = h(7);
        i.source[1].less_colour = h(15), i.source[1].less_alpha = h(8);
        i.source[2].less_colour = h(10), i.source[2].less_alpha = h(6);
        constexpr Swizzle kAlphas = {W, W, W, W};
        if (h(5))
            i.source[0].swizzle = kAlphas;
        if (h(4))
            i.source[1].swizzle = kAlphas;
        i.adds_colour = static_cast<std::uint8_t>(h(21, 20));
        i.adds_first_alpha = h(9);
        // What is taken from 1 when a channel goes elsewhere is not known.
        const auto less = [](const UsseOperand& o) { return o.less_colour || o.less_alpha; };
        if ((h(5) && less(i.source[0])) || (h(4) && less(i.source[1])) || ((h(21, 20) || h(9)) && (less(i.source[0]) || less(i.source[2]))))
            unknown("an option of it");
    }

    // Coordinates of one, two or three values, and of a level: none, a bias, the level
    // itself, or how the coordinates move across and down.
    void texture(UsseInstruction& i) const {
        using Detail = UsseInstruction::Detail;
        i.operation = Operation::Texture;
        only(0xE7D7'CF9F | 0x0009'0000);
        when(i, h(26, 24), 4);
        if (h(11, 10) == 3 || h(15, 14) == 1 || h(4, 3) > 1)
            unknown();
        i.dimension = static_cast<std::uint8_t>(h(11, 10) + 1);
        i.partial = h(19);
        i.from = h(3) ? UsseFormat::F16 : UsseFormat::F32;
        i.to = h(15, 14) == 0 ? UsseFormat::U8 : h(15, 14) == 2 ? UsseFormat::F16 : UsseFormat::F32;  // U8: as stored
        i.target = reg(h(7) ? Bank::Primary : Bank::Temporary, l(27, 21), false);
        i.source[0] = first_source(h(18), h(2), l(20, 14), true, true);
        i.source[1] = source(h(17), l(31, 30), l(13, 7), true, true);
        i.detail = static_cast<Detail>(h(9, 8));
        if (i.detail != Detail::Neighbours)
            i.source[2] = source(h(16), l(29, 28), l(6, 0), true, true);
        else if (l(6, 0))
            unknown();
        if (i.source[1].bank != Bank::Secondary)
            unknown("a texture that is not the same for all pixels");
    }
};

// By how much the registers of an instruction move each time that it repeats.
struct Steps {
    std::array<std::int8_t, 4> each{1, 1, 1, 1};  // of the target and of the three sources
    std::array<bool, 4> listed{};                 // two bits for each time instead

    int after(unsigned which, unsigned times) const {
        return listed[which] ? static_cast<std::uint8_t>(each[which]) >> (2 * times) & 3 : each[which] * static_cast<int>(times);
    }
};

// by counts the operand's own registers: pairs of floats, or single whole numbers and constants.
void move_on(const Decoder& d, UsseOperand& o, int by, unsigned each = 2) {
    if (o.bank == Bank::Immediate)
        return;
    // The internal registers are whole ones of four channels, and move one by one.
    const bool single = o.bank == Bank::Constant || o.bank == Bank::Internal;
    const int reg = o.reg + by * static_cast<int>(single ? 1 : each);
    const int last = o.bank == Bank::Internal ? 3 : o.bank == Bank::Constant ? 63 : 127;
    if (reg < 0 || reg > last)
        d.unknown("a repeat that leaves its registers");
    o.reg = static_cast<std::uint8_t>(reg);
}

// A 32-bit constant has two parts that are known.
void check_constants(const Decoder& d, const UsseInstruction& i) {
    // A pack of four floats takes its channels from the two parts of two registers.
    if (i.operation == Operation::Pack && i.from == UsseFormat::F32)
        return;
    const bool raw = i.operation >= Operation::And && i.operation <= Operation::ShiftRightSigned;
    const unsigned used = i.operation == Operation::Dot || i.operation == Operation::CompareMask ? (1u << i.channels) - 1 : i.single ? 1u : i.mask;
    for (const UsseOperand& s : i.source)
        for (unsigned c = 0; c < 4; c++)
            if (s.bank == Bank::Constant && i.from == UsseFormat::F32 && !raw && (used >> c & 1) && (s.swizzle[c] == 2 || s.swizzle[c] == 3))
                d.unknown("the third or fourth part of a constant");
}
}  // namespace

std::uint32_t usse_address(const CodeBases& bases, std::uint32_t program) { return bases[program & 15] + ((program >> 4) << 3 & 0x7F'FFFF); }

UsseProgram read_usse(GpuView& memory, const CodeBases& bases, std::uint32_t program, bool secondary, std::vector<UsseCode>* code) {
    UsseProgram out;
    std::uint32_t at = usse_address(bases, program), next_phase = 0;
    constexpr unsigned kLongest = 4096;
    Steps steps;
    // Branches name an address, and more code follows an end that a branch goes past.
    std::unordered_map<std::uint32_t, std::uint32_t> number_of;
    std::vector<std::size_t> leave;  // the ends in the middle of this phase
    std::uint32_t furthest = 0;
    const auto finish = [&] {
        for (UsseInstruction& i : out.instructions) {
            out.splits |= i.when >= 0 || i.operation == Operation::Branch || i.operation == Operation::Kill;
            if (i.operation != Operation::Branch || i.with_next)
                continue;
            const auto found = number_of.find(i.offset);
            if (found == number_of.end())
                throw GpuUnknown("a shader that branches out of itself");
            i.offset = found->second;
        }
        out.primaries = 0;
        for (UsseInstruction& i : out.instructions) {
            if (i.operation == Operation::Branch)
                i.with_next = false;
            // The most that one instruction reads or writes from a register on, and more
            constexpr unsigned kReach = 16;
            for (const UsseOperand* o : {&i.target, &i.source[0], &i.source[1], &i.source[2]})
                if (o->bank == Bank::Primary)
                    out.primaries = std::min(std::max(out.primaries, o->reg + i.repeat + kReach), kUsseRegisters);
        }
        UsseMachine::prepare(out);
    };
    for (unsigned n = 0; n < kLongest; n++, at += 8) {
        number_of.emplace(at, static_cast<std::uint32_t>(out.instructions.size()));
        const auto words = memory.words<2>(at);
        if (code) {
            if (code->empty() || code->back().at + code->back().words.size() * 4 != at)
                code->push_back({at, {}});
            code->back().words.insert(code->back().words.end(), words.begin(), words.end());
        }
        const Decoder d{words[1], words[0], at, secondary};
        bool end = false;
        UsseInstruction i{};
        // What says how a program runs beside others, and what waits for a texture: here
        // every program has the processor for itself and nothing takes any time.
        switch (d.high) {
        case 0xFA44'0000:
        case 0xFA44'0100:  // the first of two, of which the first may kill
        case 0xFA44'2100:
        case 0xFA44'0800:
        case 0xFA44'2000:  // for one pixel after the other: those that branch
            next_phase = bases[program & 15] + d.low * 8;
            continue;
        case 0xFA44'0700:
            next_phase = 0;
            continue;
        case 0xF800'0140:
        case 0xF800'0940:
        case 0xF880'0140:
        case 0xF880'0940:
            continue;
        case 0xF804'0140:
            end = true;
            break;
        case 0xFB27'5000:  // the vertex, or the state, is complete
        case 0xFB27'4000:
            if (d.low != 0xA020'0000)
                d.unknown();
            end = true;
            break;
        default:
            if ((d.high & ~0x80Fu) == 0xF920'0000 || (d.high == 0x4883'0282 && d.low == 0xA00C'0000) || (d.high == 0xE983'3084 && d.low == 0xA000'0000))
                continue;  // a wait; a test and a load that keep nothing
            // The steps of repeats. The disassembler shows the same for both kinds.
            if (d.high >> 4 == 0xFA1'0000 || (d.high & ~0xFu) == 0xFA14'0000) {
                for (unsigned k = 0; k < 4; k++) {
                    steps.each[k] = static_cast<std::int8_t>(d.low >> (24 - 8 * k));
                    steps.listed[k] = d.high >> (3 - k) & 1;
                }
                continue;
            }
            if ((d.high & ~0x600u) == 0xF930'0006 && d.low >> 16 == 0xF000) {  // kill
                const std::uint32_t how = d.h(10, 9);  // none, !p0, !p1, p0
                i.operation = Operation::Kill;
                i.when = static_cast<std::int8_t>(how == 0 ? -1 : how == 2 ? 1 : 0);
                i.unless = how == 1 || how == 2;
                out.instructions.push_back(i);
                continue;
            }
            if ((d.high & ~0x0008'0604u) == 0xFB30'0000 && (d.low & ~0x001F'C000u) == 0xF000'0000) {  // depthf
                const std::uint32_t how = d.h(10, 9);  // none, p0, p1
                if (how == 3)
                    d.unknown();
                i.operation = Operation::Depth;
                i.when = static_cast<std::int8_t>(static_cast<int>(how) - 1);
                i.from = UsseFormat::F32;
                i.source[0] = d.first_source(d.h(19), d.h(2), d.l(20, 14), false, true);
                out.instructions.push_back(i);
                continue;
            }
            if ((d.high & 0xFF30'000C) == 0xFC20'0000) {  // bit 23 does not show in the disassembly  // 32 bits of a number into a register
                d.when(i, d.h(11, 9), 4);
                i.operation = Operation::Move;
                i.single = true;
                i.mask = 1;
                i.target = d.target(d.h(19), d.h(1, 0), d.l(27, 21), false);
                i.source[0].bank = Bank::Immediate;
                i.source[0].value = d.l(20, 0) | d.h(8, 4) << 21 | d.h(17, 12) << 26;
                if (i.target.bank != Bank::Internal && !secondary && i.target.bank == Bank::Secondary)
                    d.unknown("it changes what all pixels share");
                if (i.target.bank == Bank::Temporary)
                    out.temporaries = std::max(out.temporaries, i.target.reg + 1u);
                out.instructions.push_back(i);
                continue;
            }
            if ((d.high & 0xF87F'FFFF) == 0xF800'0040 && !(d.low >> 20)) {
                d.when(i, d.h(26, 24), 4);
                i.operation = Operation::Branch;
                i.offset = at + static_cast<std::uint32_t>(static_cast<std::int32_t>(d.low << 12) >> 12) * 8;
                furthest = std::max(furthest, i.offset);
                out.instructions.push_back(i);
                continue;
            }
            UsseInstruction second{};
            unsigned repeat = 1;
            switch (d.high >> 27) {
            case 0x00:
                d.mad(i);
                break;
            case 0x01:
            case 0x02:
                d.arithmetic(i, d.high >> 27 == 2);
                break;
            case 0x03:
                repeat = d.internal_mad(i);
                end = d.h(18);
                break;
            case 0x04:
            case 0x05:
                d.pair(i, second);
                break;
            case 0x06:
                d.complex(i);
                end = d.h(18);
                break;
            case 0x07:
                d.move(i);
                repeat = d.h(13, 12) + 1;
                end = d.h(18) && i.operation == Operation::Move;
                break;
            case 0x08:
                d.pack(i);
                repeat = d.h(15, 12) + 1;
                end = d.h(18);
                break;
            case 0x0A:
            case 0x0B:
            case 0x0C:
            case 0x0D:
                d.bits(i);
                end = d.h(18);
                break;
            case 0x09:
                d.test(i);
                break;
            case 0x0F:
                d.compare_mask(i);
                repeat = d.h(13, 12) + 1;
                if (repeat > 1 && i.from != UsseFormat::S32 && i.from != UsseFormat::U32)
                    d.unknown("a repeat of a mask of floats");
                break;
            case 0x13:
                d.mad_four(i);
                repeat = d.h(14, 12) + 1;
                end = d.h(18);
                break;
            case 0x14:
                d.mad_short(i);
                repeat = d.h(14, 12) + 1;
                end = d.h(18);
                break;
            case 0x15:
                d.mad_halves(i);
                repeat = d.h(14, 12) + 1;
                end = d.h(18);
                break;
            case 0x1A:
                d.mad_wide(i);
                repeat = d.h(14, 12) + 1;
                end = d.h(18);
                break;
            case 0x1D:
                d.load(i);
                break;
            case 0x1E:
                d.store(i);
                break;
            case 0x10:
            case 0x11:
            case 0x12:
                d.blend(i);
                end = d.h(18);
                break;
            case 0x1C:
                d.texture(i);
                if (out.textures > 255)
                    d.unknown("too many textures");
                i.texture = static_cast<std::uint8_t>(out.textures++);
                break;
            default:
                d.unknown();
            }
            if (repeat > 1 && (i.from == UsseFormat::C10 || i.to == UsseFormat::C10 || i.target.ten))
                d.unknown("a repeat of 10-bit fixed point");
            if (repeat == 1 && steps.listed != std::array<bool, 4>{})
                d.unknown("a list of steps for what does not repeat");
            // Bits and blends repeat in the machine, one register after the other.
            if (i.repeat > 1 && (steps.listed != std::array<bool, 4>{} || steps.each != std::array<std::int8_t, 4>{1, 1, 1, 1}))
                d.unknown("steps of a repeat that are not followed");
            for (unsigned time = 0; time < repeat + (i.with_next ? 1 : 0); time++) {
                UsseInstruction one = time && i.with_next ? second : i;
                if (time && one.operation == Operation::Dot && !i.with_next) {
                    move_on(d, one.source[0], static_cast<int>(4 * time), 1);
                    one.mask = static_cast<std::uint8_t>((one.mask << time | one.mask >> (4 - time)) & 15);
                } else if (repeat > 1 && one.operation != Operation::Dot) {
                    // Registers of floats are numbered in pairs, of whole numbers one by one.
                    const unsigned each = one.from == UsseFormat::F32 || one.from == UsseFormat::F16 ? 2 : 1;
                    move_on(d, one.target, steps.after(0, time), one.operation == Operation::Pack ? 1 : each);
                    if (one.operation == Operation::Move) {
                        move_on(d, one.source[0], steps.after(2, time), each);
                    } else if (one.operation == Operation::CompareMask) {
                        move_on(d, one.source[0], steps.after(2, time), each);
                        move_on(d, one.source[1], steps.after(3, time), each);
                    } else if (one.operation == Operation::Pack) {
                        const bool both = one.from == UsseFormat::F32;  // the second is a register of its own
                        move_on(d, one.source[0], steps.after(2, time), each);
                        if (both)
                            move_on(d, one.source[1], steps.after(3, time), each);
                        else
                            one.source[1] = one.source[0];
                    } else {  // the steps of four bytes begin with what is added
                        for (unsigned k = 0; k < 3; k++)
                            move_on(d, one.source[one.operation == Operation::MadFour ? (k + 2) % 3 : k], steps.after(k + 1, time), each);
                    }
                }
                check_constants(d, one);
                if (!secondary && one.target.bank == Bank::Secondary && one.operation != Operation::Test)
                    d.unknown("it changes what all pixels share");
                for (const UsseOperand* o : {&one.target, &one.source[0], &one.source[1], &one.source[2]})
                    if (o->bank == Bank::Temporary)
                        out.temporaries = std::max(out.temporaries, o->reg + 3u + one.repeat);
                out.instructions.push_back(one);
            }
        }
        if (!end)
            continue;
        if (furthest > at) {
            UsseInstruction away{};
            away.operation = Operation::Branch;
            away.with_next = true;  // its place is filled in when the phase is complete
            leave.push_back(out.instructions.size());
            out.instructions.push_back(away);
            continue;
        }
        for (const std::size_t place : leave)
            out.instructions[place].offset = static_cast<std::uint32_t>(out.instructions.size());
        leave.clear();
        furthest = 0;
        if (!next_phase) {
            finish();
            return out;
        }
        at = next_phase - 8;
        next_phase = 0;
    }
    throw GpuUnknown("a shader without an end");
}

}  // namespace vitaemu
