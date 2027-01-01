// Instructions for eight lanes at a time, from the registers to the registers, with the operands
// looked up when the program is read. They give what UsseMachine's own functions give, bit for bit;
// what is not taken here is left to those: textures, memory, slopes, and registers named by others.
#include <algorithm>
#include <bit>
#include <cstddef>

#include "hw/gpu/chip_floats.h"
#include "hw/gpu/lanes.h"
#include "hw/gpu/usse.h"
#include "hw/gpu/usse_translator.h"

namespace vitaemu {

#if VITAEMU_EIGHTS
namespace {
using Operation = UsseInstruction::Operation;
using Bank = UsseOperand::Bank;
using From = UsseEights::From;
using To = UsseEights::To;

using Machine = std::byte*;
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i words_of(Machine machine, const From& from, std::size_t lane) {
    return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(machine + from.at + lane * from.step));
}
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i there_of(Machine machine, std::uint32_t at, std::size_t lane) {
    return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(machine + at + 4 * lane));
}
VITAEMU_AVX2 VITAEMU_ALWAYS void put(Machine machine, std::uint32_t at, __m256i words, const std::uint32_t* active,
                                     std::size_t lane) {
    if (active) {
        words = _mm256_blendv_epi8(there_of(machine, at, lane), words,
                                   _mm256_loadu_si256(reinterpret_cast<const __m256i*>(active + lane)));
    }
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(machine + at + 4 * lane), words);
}
#include "hw/gpu/usse_kernels.inc"

template <Operation kOf, bool kChip>
VITAEMU_AVX2 void arithmetic(std::byte* machine, const UsseEights& op, const std::uint32_t* active, unsigned lanes) {
    for (std::size_t lane = 0; lane < lanes; lane += 8)
        arithmetic_eight<kOf, kChip>(machine, op, active, lane);
    _mm256_zeroupper();
}
template <Operation kOf>
VITAEMU_AVX2 void arithmetic_twos(std::byte* machine, const UsseEights& op, const std::uint32_t* active,
                                  unsigned lanes) {
    for (std::size_t lane = 0; lane < lanes; lane += 8)
        twos_eight<kOf>(machine, op, active, lane);
    _mm256_zeroupper();
}
template <Operation kOf>
VITAEMU_AVX2 void bitwise(std::byte* machine, const UsseEights& op, const std::uint32_t* active, unsigned lanes) {
    for (std::size_t lane = 0; lane < lanes; lane += 8)
        bitwise_eight<kOf>(machine, op, active, lane);
    _mm256_zeroupper();
}
VITAEMU_AVX2 void bytes(std::byte* machine, const UsseEights& op, const std::uint32_t* active, unsigned lanes) {
    const __m256 scale = _mm256_set1_ps(op.scale);
    for (std::size_t lane = 0; lane < lanes; lane += 8)
        bytes_eight(machine, op, scale, active, lane);
    _mm256_zeroupper();
}
VITAEMU_AVX2 void bytes_twos(std::byte* machine, const UsseEights& op, const std::uint32_t* active, unsigned lanes) {
    const __m256 scale = _mm256_set1_ps(op.scale);
    for (std::size_t lane = 0; lane < lanes; lane += 8)
        bytes_twos_eight(machine, op, scale, active, lane);
    _mm256_zeroupper();
}
template <UsseEights::Kind kKind>
VITAEMU_AVX2 void rarer(std::byte* machine, const UsseEights& op, const std::uint32_t* active, unsigned lanes) {
    for (std::size_t lane = 0; lane < lanes; lane += 8)
        rarer_eight(kKind, machine, op, active, lane);
    _mm256_zeroupper();
}
VITAEMU_AVX2 void blend_bytes(std::byte* machine, const UsseEights& op, const std::uint32_t* active, unsigned lanes) {
    const Meets meets = meets_of(op);
    for (std::size_t lane = 0; lane < lanes; lane += 8)
        blend_eight(machine, op, meets, active, lane);
    _mm256_zeroupper();
}

// The kernels for floats: channel by channel, with 32-bit ones the chip's way, and two channels of
// 16-bit floats at once.
struct Kernels {
    UsseEights::Kernel each = nullptr, twos = nullptr;
};
template <Operation kOf, bool kTwos = false>
constexpr Kernels kernels(bool chip) {
    if constexpr (kTwos) {
        return {chip ? arithmetic<kOf, true> : arithmetic<kOf, false>, arithmetic_twos<kOf>};
    } else {
        return {chip ? arithmetic<kOf, true> : arithmetic<kOf, false>, nullptr};
    }
}
Kernels kernels_of(Operation operation, bool chip) {
    switch (operation) {
    case Operation::Mul: return kernels<Operation::Mul, true>(chip);
    case Operation::Add: return kernels<Operation::Add, true>(chip);
    case Operation::Fraction: return kernels<Operation::Fraction, true>(chip);
    case Operation::Mad: return kernels<Operation::Mad, true>(chip);
    case Operation::Min:  // these have nothing to round
        return kernels<Operation::Min, true>(false);
    case Operation::Max: return kernels<Operation::Max, true>(false);
    case Operation::Move: return kernels<Operation::Move, true>(false);
    case Operation::Choose: return kernels<Operation::Choose, true>(false);
    case Operation::Dot: return kernels<Operation::Dot>(chip);
    case Operation::Reciprocal: return kernels<Operation::Reciprocal>(chip);
    case Operation::ReciprocalRoot: return kernels<Operation::ReciprocalRoot>(chip);
    case Operation::Log2: return kernels<Operation::Log2>(chip);
    case Operation::Exp2: return kernels<Operation::Exp2>(chip);
    default: return {};
    }
}
UsseEights::Kernel bitwise_of(Operation operation) {
    switch (operation) {
    case Operation::And: return bitwise<Operation::And>;
    case Operation::Or: return bitwise<Operation::Or>;
    case Operation::Xor: return bitwise<Operation::Xor>;
    case Operation::ShiftLeft: return bitwise<Operation::ShiftLeft>;
    case Operation::RotateLeft: return bitwise<Operation::RotateLeft>;
    case Operation::ShiftRight: return bitwise<Operation::ShiftRight>;
    case Operation::ShiftRightSigned: return bitwise<Operation::ShiftRightSigned>;
    default: return nullptr;
    }
}
constexpr float kFixed[4] = {0.0f, 1.0f, 2.0f, 0.5f};  // the last four parts of a swizzle
}  // namespace

// Finds the kernel for one instruction, and where its numbers are: places are counted in bytes from
// the machine's start.
class UsseMachine::Lookup {
public:
    Lookup(UsseProgram& program, std::size_t number)
        : program_(program),
          op_(program.instructions[number]),
          first_(op_.operation != Operation::Pack && op_.with_next),
          second_(op_.operation != Operation::Pack && number && program.instructions[number - 1].with_next) {}
    // Without a kernel if there is none.
    UsseEights find() {
        out_.what = op_;
        return found() ? out_ : UsseEights{};
    }

private:
    using Kind = UsseEights::Kind;
    static const UsseMachine& measure() {
        static const UsseMachine machine{};
        return machine;
    }
    template <class Member>
    static std::uint32_t place(const Member& member) {
        return static_cast<std::uint32_t>(reinterpret_cast<const std::byte*>(&member) -
                                          reinterpret_cast<const std::byte*>(&measure()));
    }
    template <Kind kKind>
    void take() {
        out_.kernel = rarer<kKind>;
        out_.kind = kKind;
    }

    // Where a word of a register is, if every lane has its own.
    static std::uint32_t own(const UsseOperand& o, unsigned word) {
        switch (o.bank) {
        case Bank::Temporary: return place(measure().temporary[o.reg + word]);
        case Bank::Primary: return place(measure().primary[o.reg + word]);
        case Bank::Output: return place(measure().output[o.reg + word]);
        case Bank::Internal: return place(measure().internal_[o.reg][word & 3]);
        default: return ~0u;
        }
    }
    bool same(UsseProgram::Same what, From& f);
    bool word_of(const UsseOperand& o, unsigned word, From& f);
    bool channel_of(const UsseOperand& o, UsseFormat format, unsigned part, From& f);
    bool number_of(const UsseOperand& o, UsseFormat format, unsigned part, From& f);
    bool two_of(const UsseOperand& o, unsigned first, unsigned second, From& f);
    void place_floats(std::array<To, 4>& to, std::uint8_t& stored, bool one) const;
    void place_numbers(UsseFormat format);

    bool found();
    bool floats();
    bool in_twos(const Kernels& kernels, bool to_bytes);
    bool in_channels(const Kernels& kernels, bool to_bytes);
    bool bits();
    bool blend();
    bool fours();
    bool judged(unsigned channel);
    bool test();
    bool mask();
    bool choose();
    bool select();
    bool whole();
    bool copy();
    bool pack();
    bool note();

    UsseProgram& program_;
    const UsseInstruction& op_;
    const bool first_, second_;  // of a pair
    UsseEights out_{};
};

bool UsseMachine::Lookup::same(UsseProgram::Same what, From& f) {
    std::vector<UsseProgram::Same>& sames = program_.sames;
    const auto at = static_cast<std::size_t>(std::ranges::find(sames, what) - sames.begin());
    if (at == kSames)
        return false;
    if (at == sames.size())
        sames.push_back(what);
    f.at = place(measure().same_[at]);
    f.step = 0;
    return true;
}
bool UsseMachine::Lookup::word_of(const UsseOperand& o, unsigned word, From& f) {
    f.at = own(o, word);
    f.step = 4;
    if (f.at != ~0u)
        return true;
    return same(o.bank == Bank::Secondary ? UsseProgram::Same{true, o.reg + word}
                                          : UsseProgram::Same{false, same_word(o, word)},
                f);
}
bool UsseMachine::Lookup::channel_of(const UsseOperand& o, UsseFormat format, unsigned part, From& f) {
    f = {0, 4, 0, o.absolute ? 0x7FFF'FFFFu : ~0u, o.negate ? 0x8000'0000u : 0};
    if (part >= 4)
        return same({false, std::bit_cast<std::uint32_t>(kFixed[part - 4])}, f);
    if (o.bank == Bank::Internal || format == UsseFormat::F32)
        return word_of(o, part, f);
    f.half = static_cast<std::uint8_t>(1 + part % 2);
    return word_of(o, part / 2, f);
}
// One of the whole numbers that lie side by side from a register on. Not of 10-bit fixed point.
bool UsseMachine::Lookup::number_of(const UsseOperand& o, UsseFormat format, unsigned part, From& f) {
    const unsigned width = width_of(format);
    const unsigned each = 32 / width;
    f.half = static_cast<std::uint8_t>(part % each * width);
    return part < 4 && word_of(o, part / each, f);
}
// Two channels of 16-bit floats, if one register has them both.
bool UsseMachine::Lookup::two_of(const UsseOperand& o, unsigned first, unsigned second, From& f) {
    f = {0, 4, UsseEights::kAsTheyAre, o.absolute ? 0x7FFF'7FFFu : ~0u, o.negate ? 0x8000'8000u : 0};
    if (first >= 4 && second >= 4)
        return same({false, to_half(kFixed[first - 4]) | to_half(kFixed[second - 4]) << 16}, f);
    if (first >= 4 || second >= 4 || first / 2 != second / 2 || o.bank == Bank::Internal)
        return false;
    // by the halves that the first and the second one are
    static constexpr UsseEights::Twos kHalves[2][2] = {{UsseEights::kLowTwice, UsseEights::kAsTheyAre},
                                                       {UsseEights::kTurned, UsseEights::kHighTwice}};
    f.half = kHalves[first % 2][second % 2];
    return word_of(o, first / 2, f);
}

// one: the same result for all channels, else one for each that is written, in their order.
void UsseMachine::Lookup::place_floats(std::array<To, 4>& to, std::uint8_t& stored, bool one) const {
    std::uint8_t result = 0;
    for (unsigned c = 0; c < 4; c++) {
        if (!(op_.mask >> c & 1))
            continue;
        To& next = to[stored++];
        if (op_.target.bank == Bank::Internal || op_.to == UsseFormat::F32) {
            next = {own(op_.target, c), 0, result};
        } else if (c % 2 == 0 && !one && (op_.mask >> c & 2)) {
            next = {own(op_.target, c++ / 2), 3, result++};
        } else {
            next = {own(op_.target, c / 2), static_cast<std::uint8_t>(1 + c % 2), result};
        }
        result += !one;
    }
}
void UsseMachine::Lookup::place_numbers(UsseFormat format) {
    for (std::uint8_t word = 0; word < 2; word++) {
        if (const std::uint32_t bits = bits_of(format, op_.mask, word))
            out_.to[out_.stored++] = {own(op_.target, word), bits == ~0u ? std::uint8_t{0} : std::uint8_t{1}, word};
    }
}

bool UsseMachine::Lookup::found() {
    if (op_.target.bank == Bank::Secondary)
        return false;
    switch (op_.operation) {
    case Operation::Texture:
    case Operation::Load:
    case Operation::Store:
    case Operation::Branch:
    case Operation::Gather:
    case Operation::Scatter: return false;
    case Operation::And:
    case Operation::Or:
    case Operation::Xor:
    case Operation::ShiftLeft:
    case Operation::RotateLeft:
    case Operation::ShiftRight:
    case Operation::ShiftRightSigned: return bits();
    case Operation::Blend: return op_.blends_bytes() ? blend() : fours();
    case Operation::MadFour: return fours();
    case Operation::Test: return test();
    case Operation::CompareMask: return mask();
    case Operation::Choose: return choose();
    case Operation::Select: return select();
    case Operation::Mad32:
    case Operation::Mad16:
    case Operation::MadShort: return whole();
    case Operation::Kill:
    case Operation::Depth: return note();
    case Operation::Move:
        if (!is_float(op_.from))
            return copy();
        break;
    case Operation::Pack:
        if (!is_float(op_.from) || !is_float(op_.to))
            return floats() || pack();
        break;
    default: break;
    }
    return floats();
}

// What computes with floats, and packs of them to floats or to bytes
bool UsseMachine::Lookup::floats() {
    if (!is_float(op_.from))
        return false;
    const bool packs = op_.operation == Operation::Pack;
    const auto done_as = [&] {
        if (packs)
            return Operation::Move;
        return op_.moves_halves() ? Operation::Choose : op_.operation;
    };
    const Operation operation = done_as();
    const Kernels kernels = kernels_of(operation, op_.from == UsseFormat::F32);
    const bool to_bytes = packs && op_.to == UsseFormat::U8 && op_.target.bank != Bank::Internal;
    if (!kernels.each || (!to_bytes && !is_float(op_.to)))
        return false;
    out_.sources = static_cast<std::uint8_t>(sources_of(operation));
    out_.of = operation;
    out_.chip = op_.from == UsseFormat::F32 && operation != Operation::Min && operation != Operation::Max &&
                operation != Operation::Move && operation != Operation::Choose;
    if (to_bytes) {
        out_.of_bytes = true;
        out_.scale = op_.normalize ? 255.0f : 1.0f;
        out_.bits = bits_of(UsseFormat::U8, op_.mask, 0);
        out_.to[0].at = own(op_.target, 0);
    }
    if (in_twos(kernels, to_bytes))
        return true;
    out_.computed = out_.stored = 0;
    return in_channels(kernels, to_bytes);
}

bool UsseMachine::Lookup::in_twos(const Kernels& kernels, bool to_bytes) {
    if (op_.from != UsseFormat::F16 || out_.of == Operation::Dot || first_ || second_ ||
        (op_.single && op_.operation != Operation::Pack) ||
        (!to_bytes && (op_.to != UsseFormat::F16 || !kernels.twos || op_.target.bank == Bank::Internal)))
        return false;
    for (unsigned p = 0; p < 2; p++) {
        const unsigned written = op_.mask >> (2 * p) & 3;
        if (!written && !to_bytes)
            continue;
        for (unsigned n = 0; n < out_.sources; n++) {
            unsigned a = op_.source[n].swizzle[2 * p];
            unsigned b = op_.source[n].swizzle[2 * p + 1];
            if (written != 3) {  // only one of them counts
                const unsigned counted = written == 1 ? a : b;
                a = b = written ? counted : 4;
            }
            if (!two_of(op_.source[n], a, b, out_.from[3 * out_.computed + n]))
                return false;
        }
        out_.computed++;
        if (!to_bytes)
            out_.to[out_.stored++] = {own(op_.target, p), static_cast<std::uint8_t>(written), 0};
    }
    out_.kernel = to_bytes ? bytes_twos : kernels.twos;
    out_.kind = to_bytes ? Kind::BytesTwos : Kind::Twos;
    if (to_bytes)
        out_.stored = 1;
    return true;
}

bool UsseMachine::Lookup::in_channels(const Kernels& kernels, bool to_bytes) {
    out_.kernel = to_bytes ? bytes : kernels.each;
    out_.kind = to_bytes ? Kind::Bytes : Kind::Each;
    const bool dot = out_.of == Operation::Dot;
    const bool one = dot || (op_.single && op_.operation != Operation::Pack);
    const bool two = op_.two_sources();
    const auto computes = [&](unsigned c) {
        if (dot)
            return c < op_.channels;
        return one ? c == 0 : (op_.mask >> c & 1) != 0;
    };
    for (unsigned c = 0; c < 4; c++) {
        if (!computes(c))
            continue;
        for (unsigned n = 0; n < out_.sources; n++) {
            const unsigned part = op_.source[n].swizzle[c];
            if (two && part > 3)
                return false;
            if (!channel_of(op_.source[two ? part >> 1 : n], op_.from, two ? part & 1 : part,
                            out_.from[3 * out_.computed + n]))
                return false;
        }
        if (to_bytes)
            out_.to[out_.computed].half = static_cast<std::uint8_t>(8 * c);
        out_.computed++;
    }
    if (to_bytes) {
        out_.stored = 1;
        return true;
    }
    out_.apart = first_ || second_;
    if (!out_.apart) {
        place_floats(out_.to, out_.stored, one);
        return true;
    }
    // Both of a pair are put apart until both have read.
    for (unsigned c = 0; c < 4; c++) {
        if (op_.mask >> c & 1) {
            out_.to[out_.stored] = {place((first_ ? measure().held_ : measure().result_)[c]), 0,
                                    one ? std::uint8_t{0} : out_.stored};
            out_.stored++;
        }
    }
    place_floats(out_.later, out_.stored_later, one);
    return true;
}

bool UsseMachine::Lookup::bits() {
    if (op_.repeat > out_.to.size())
        return false;
    for (unsigned r = 0; r < op_.repeat; r++) {
        if (!word_of(op_.source[0], r, out_.from[3 * r]) ||
            !word_of(op_.source[1], op_.source[1].bank == Bank::Immediate ? 0 : r, out_.from[3 * r + 1]))
            return false;
        out_.from[3 * r + 1].flip = op_.source[1].negate ? ~0u : 0;
        out_.to[out_.stored++] = {own(op_.target, r), 0, 0};
    }
    out_.computed = out_.stored;
    out_.sources = 2;
    if (op_.from == UsseFormat::U16 && op_.operation >= Operation::ShiftLeft) {
        take<Kind::Shifts>();
        return true;
    }
    out_.kernel = bitwise_of(op_.operation);
    out_.kind = Kind::Bits;
    out_.of = op_.operation;
    return true;
}

bool UsseMachine::Lookup::blend() {
    if (op_.repeat != 1 || op_.target.bank == Bank::Internal || !word_of(op_.source[0], 0, out_.from[0]) ||
        !word_of(op_.source[1], 0, out_.from[1]))
        return false;
    out_.kernel = blend_bytes;
    out_.kind = Kind::Blend;
    out_.of_bytes = true;
    out_.computed = out_.stored = 1;
    out_.sources = 2;
    out_.to[0] = {own(op_.target, 0), 0, 0};
    out_.factors = {op_.colour, op_.alpha};
    out_.meets = {op_.colour_meets, op_.alpha_meets};
    out_.bits = bits_of(UsseFormat::U8, op_.mask, 0);
    return true;
}

// Four numbers at once: a * b + c, and the blends that blend() does not take
bool UsseMachine::Lookup::fours() {
    if (op_.repeat != 1)
        return false;
    const auto of_third = [](const Factor& f) { return f.of >= Factor::Of::ThirdColour; };
    const bool third = op_.operation == Operation::MadFour || std::ranges::any_of(op_.colour, of_third) ||
                       std::ranges::any_of(op_.alpha, of_third);
    out_.sources = third ? 3 : 2;
    out_.computed = 1;
    for (unsigned n = 0; n < out_.sources; n++) {
        const bool ten = op_.source[n].ten;
        if (!word_of(op_.source[n], 0, out_.from[n]) || !word_of(op_.source[n], ten ? 1 : 0, out_.from[3 + n]))
            return false;
        if (ten)
            out_.computed = 2;
    }
    place_numbers(op_.target.ten ? UsseFormat::C10 : UsseFormat::U8);
    take<Kind::Fours>();
    return true;
}

// What a test of this channel looks at: one operand, or two.
bool UsseMachine::Lookup::judged(unsigned channel) {
    From* const from = &out_.from[3 * std::size_t{out_.computed++}];
    out_.sources = op_.alu == Alu::First ? 1 : 2;
    for (unsigned n = 0; n < out_.sources; n++) {
        const UsseOperand& o = op_.source[n];
        const unsigned part = o.swizzle[channel];
        if (is_float(op_.from) ? !channel_of(o, op_.from, part, from[n]) : !number_of(o, op_.from, part, from[n]))
            return false;
    }
    if (op_.from != UsseFormat::U8)
        return true;
    return op_.alu == Alu::Difference &&
           std::ranges::none_of(op_.source, [](const UsseOperand& o) { return o.ten || o.negate || o.absolute; });
}
bool UsseMachine::Lookup::test() {
    if (!judged(0))
        return false;
    out_.to[out_.stored++] = {place(measure().predicate_[op_.predicate]), 0, 0};
    take<Kind::Test>();
    return true;
}
// The same tests written into registers: two of floats, or an internal one with its four channels
bool UsseMachine::Lookup::mask() {
    const bool internal = op_.target.bank == Bank::Internal;
    const bool halves = op_.from == UsseFormat::F16 && !internal;
    const bool in_bytes = op_.marks == UsseInstruction::Marks::Bytes;
    const bool four = op_.channels == 4;
    if (halves && !four)
        return false;
    const unsigned computed = four && !internal && !halves && !in_bytes ? 2 : op_.channels;
    for (unsigned c = 0; c < computed; c++) {
        if (!judged(c))
            return false;
    }
    const auto registers = [&]() -> unsigned {
        if (in_bytes)
            return four && !internal ? 2 : 1;
        return halves ? 2 : computed;
    };
    for (unsigned r = 0; r < registers(); r++) {
        const bool two = halves && !in_bytes;
        out_.to[out_.stored++] = {own(op_.target, r), two ? std::uint8_t{3} : std::uint8_t{0},
                                  static_cast<std::uint8_t>(two ? 2 * r : r)};
    }
    take<Kind::Mask>();
    return true;
}

bool UsseMachine::Lookup::choose() {
    if (first_ || second_ || !is_float(op_.from) || !is_float(op_.to))
        return false;
    const UsseOperand& tested = op_.source[0];
    if (op_.by_byte && (tested.negate || tested.absolute))
        return false;
    out_.sources = 3;
    for (unsigned c = 0; c < 4; c++) {
        if (!(op_.mask >> c & 1))
            continue;
        From* const from = &out_.from[3 * std::size_t{out_.computed++}];
        const unsigned part = tested.swizzle[c];
        if (!(op_.by_byte ? number_of(tested, UsseFormat::U8, part, from[0])
                          : channel_of(tested, op_.from, part, from[0])))
            return false;
        for (unsigned n = 1; n < 3; n++) {
            if (!channel_of(op_.source[n], op_.from, op_.source[n].swizzle[c], from[n]))
                return false;
        }
    }
    place_floats(out_.to, out_.stored, false);
    take<Kind::Choose>();
    return true;
}

bool UsseMachine::Lookup::select() {
    if (op_.from != UsseFormat::U8 && op_.from != UsseFormat::S16 && op_.from != UsseFormat::S32)
        return false;
    out_.sources = 3;
    out_.computed = out_.stored = 1;
    for (unsigned n = 0; n < 3; n++) {
        if (!word_of(op_.source[n], 0, out_.from[n]))
            return false;
    }
    out_.of_bytes = true;
    out_.bits = bits_of(op_.from == UsseFormat::S16 ? UsseFormat::S16 : UsseFormat::U8, op_.mask, 0);
    out_.to[0].at = own(op_.target, 0);
    take<Kind::Select>();
    return true;
}

bool UsseMachine::Lookup::whole() {
    out_.sources = 3;
    out_.computed = out_.stored = 1;
    for (unsigned n = 0; n < 3; n++) {
        if (!word_of(op_.source[n], 0, out_.from[n]))
            return false;
    }
    if (op_.operation != Operation::MadShort) {
        out_.from[0].half = op_.high ? 16 : 0;
        out_.from[1].half = op_.operation == Operation::Mad16 && op_.second_high ? 16 : 0;
    }
    out_.to[0].at = own(op_.target, 0);
    take<Kind::Whole>();
    return true;
}

// A move of whole numbers: of a register as it is, or one by one
bool UsseMachine::Lookup::copy() {
    const UsseOperand& o = op_.source[0];
    if (first_ || second_ || op_.to != op_.from)
        return false;
    constexpr decltype(o.swizzle) kInOrder = {0, 1, 2, 3};
    const bool as_it_is = o.swizzle == kInOrder && op_.from != UsseFormat::C10 && !o.negate && !o.absolute &&
                          bits_of(op_.from, op_.mask, 0) == ~0u && !bits_of(op_.from, op_.mask, 1);
    if (op_.from != UsseFormat::S32 && !as_it_is)
        return pack();
    if (!word_of(o, 0, out_.from[0]) || !same({false, 0}, out_.from[1]))
        return false;
    out_.kernel = bitwise<Operation::Or>;
    out_.kind = Kind::Bits;
    out_.of = Operation::Or;
    out_.sources = 2;
    out_.computed = out_.stored = 1;
    out_.to[0].at = own(op_.target, 0);
    return true;
}

// From any format to any, one of them of whole numbers
bool UsseMachine::Lookup::pack() {
    const auto packs = [](UsseFormat f) { return is_float(f) || width_of(f) < 32; };
    if (!packs(op_.from) || !packs(op_.to))
        return false;
    const bool ten = op_.from == UsseFormat::C10;
    const bool two = op_.two_sources();
    out_.sources = ten ? 2 : 1;
    for (unsigned c = 0; c < 4; c++) {
        if (!(op_.mask >> c & 1))
            continue;
        From* const from = &out_.from[3 * std::size_t{out_.computed++}];
        const unsigned part = op_.source[0].swizzle[c];
        const UsseOperand& o = op_.source[two ? part >> 1 & 1 : 0];
        if (part > 3 && (two || !is_float(op_.from)))
            return false;
        if (is_float(op_.from)) {
            if (!channel_of(o, op_.from, two ? part & 1 : part, from[0]))
                return false;
            continue;
        }
        if (ten ? !word_of(o, 0, from[0]) || !word_of(o, 1, from[1]) : !number_of(o, op_.from, part, from[0]))
            return false;
        if (ten)
            from[0].half = static_cast<std::uint8_t>(10 * part);
        from[0].keep = o.absolute ? 0x7FFF'FFFFu : ~0u;
        from[0].flip = o.negate ? 0x8000'0000u : 0;
    }
    if (is_float(op_.to)) {
        place_floats(out_.to, out_.stored, false);
    } else {
        place_numbers(op_.to);
    }
    const auto [scale, least, most] = op_.range();
    out_.scale = scale;
    out_.least = least;
    out_.most = most;
    take<Kind::Pack>();
    return true;
}

// That a pixel is not drawn, or which depth it has
bool UsseMachine::Lookup::note() {
    if (op_.operation == Operation::Kill) {
        out_.to[out_.stored++].at = place(measure().killed_);
    } else {
        if (!word_of(op_.source[0], 0, out_.from[0]))
            return false;
        out_.sources = out_.computed = 1;
        out_.to[out_.stored++].at = place(measure().depth_);
        out_.to[out_.stored++].at = place(measure().deep_);
    }
    take<Kind::Note>();
    return true;
}

UsseEights UsseMachine::look_up(UsseProgram& program, std::size_t number) { return Lookup(program, number).find(); }

namespace {
// Whether all of a register is written, whatever it was before
bool all_of(const UsseEights& op, const To& to) { return op.of_bytes ? op.bits == ~0u : to.half == 0 || to.half == 3; }

template <typename Work>
void each_source(auto& op, const Work& work) {
    for (unsigned k = 0; k < op.computed; k++) {
        for (unsigned n = 0; n < op.sources; n++)
            work(op.from[3 * k + n]);
    }
}
}  // namespace

void UsseMachine::settle(UsseProgram& program, const Uniforms& uniforms) {
    if (!program.direct)
        return;
    const FlushDenormals flush;
    auto* const start = reinterpret_cast<std::byte*>(this);
    const auto place = [&](unsigned same) {
        return static_cast<std::uint32_t>(reinterpret_cast<std::byte*>(&same_[same]) - start);
    };
    std::vector<UsseProgram::Same> sames = program.sames;
    for (std::size_t n = 0; n < sames.size(); n++) {
        if (sames[n].is_register)
            sames[n] = {false, uniforms[sames[n].value]};
        same_[n].fill(sames[n].value);
    }
    // Registers that have one value for all lanes by now, and which of `sames` that is
    struct Known {
        std::uint32_t at;
        unsigned same;
    };
    std::vector<Known> known;
    const auto find = [&](std::uint32_t at) {
        return std::ranges::find_if(known, [&](const Known& k) { return k.at == at; });
    };
    std::vector<UsseEights> steps;
    const auto put_back = [&](std::vector<Known>::iterator it) {  // into its register, for all lanes
        UsseEights step{};
        step.kernel = bitwise<Operation::Or>;
        step.kind = UsseEights::Kind::Bits;
        step.of = Operation::Or;
        step.computed = step.stored = 1;
        step.sources = 2;
        step.from[0] = step.from[1] = {place(it->same), 0};
        step.to[0] = {it->at};
        steps.push_back(step);
    };
    for (UsseEights step : program.steps) {
        bool same = true;
        each_source(step, [&](From& f) {
            if (const auto it = f.step ? find(f.at) : known.end(); it != known.end()) {
                f.at = place(it->same);
                f.step = 0;
            }
            same &= f.step == 0;
        });
        for (unsigned k = 0; k < step.stored; k++)
            same &= all_of(step, step.to[k]) || find(step.to[k].at) != known.end();
        if (same) {
            step.kernel(start, step, nullptr, 8);
            for (unsigned k = 0; k < step.stored; k++) {
                const UsseProgram::Same value{false, *reinterpret_cast<const std::uint32_t*>(start + step.to[k].at)};
                const auto at = static_cast<std::size_t>(std::ranges::find(sames, value) - sames.begin());
                if (at == kSames)
                    return;  // no room: the program stays as it is
                if (at == sames.size()) {
                    sames.push_back(value);
                    same_[at].fill(value.value);
                }
                if (const auto it = find(step.to[k].at); it != known.end()) {
                    it->same = static_cast<unsigned>(at);
                } else {
                    known.push_back({step.to[k].at, static_cast<unsigned>(at)});
                }
            }
            continue;
        }
        for (unsigned k = 0; k < step.stored; k++) {
            if (const auto it = find(step.to[k].at); it != known.end()) {
                if (!all_of(step, step.to[k]))
                    put_back(it);
                known.erase(it);
            }
        }
        steps.push_back(step);
    }
    program.results = {};
    program.sames = std::move(sames);
    program.steps = std::move(steps);
    for (unsigned o = 0; o < 2; o++) {
        if (const auto it = find(static_cast<std::uint32_t>(reinterpret_cast<std::byte*>(&output[o]) - start));
            it != known.end()) {
            program.results[o].same = true;
            program.results[o].value = program.sames[it->same].value;
        }
    }
    find_results(program, true);
    program.runs = std::make_shared<UsseRuns>();  // it is another one by now
}
#else
UsseEights UsseMachine::look_up(UsseProgram&, std::size_t) { return {}; }
void UsseMachine::settle(UsseProgram&, const Uniforms&) {}
#endif

// Where the first two output registers are when the steps are done, and whether they depend on
// what they were before. leaves_out: a last step that only copies may go.
void UsseMachine::find_results(UsseProgram& program, [[maybe_unused]] bool leaves_out) {
    static const UsseMachine measure{};
    const auto place = [&](const auto& member) {
        return static_cast<std::uint32_t>(reinterpret_cast<const std::byte*>(&member) -
                                          reinterpret_cast<const std::byte*>(&measure));
    };
    for (unsigned o = 0; o < 2; o++) {
        UsseProgram::Result& result = program.results[o];
        const std::uint32_t own = place(measure.output[o]);
        result.at = own;
#if VITAEMU_EIGHTS
        if (!program.direct)
            continue;
        std::vector<UsseEights>& steps = program.steps;
        std::size_t last = steps.size();  // that writes it
        bool touched = false;
        for (std::size_t n = 0; n < steps.size(); n++) {
            bool reads = false;
            bool writes = false;
            bool whole = false;
            each_source(steps[n], [&](const From& f) { reads |= f.step && f.at == own; });
            for (unsigned k = 0; k < steps[n].stored; k++) {
                if (steps[n].to[k].at == own) {
                    writes = true;
                    whole = all_of(steps[n], steps[n].to[k]);
                }
            }
            if (!touched && (reads || writes)) {
                touched = true;
                result.needs_there = reads || !whole;
            }
            if (writes)
                last = n;
        }
        if (!touched)
            result.needs_there = false;
        if (result.same)
            continue;
        if (last == steps.size()) {
            result.untouched = true;
            continue;
        }
        // If that is only a copy of another register, which stays as it is, that one will do.
        const UsseEights& copy = steps[last];
        const From& a = copy.from[0];
        const From& b = copy.from[1];
        bool stays = leaves_out && copy.stored == 1 && a.step && a.at != own;
        if (copy.kernel == bitwise<Operation::Or>) {
            stays &=
                !b.step && !b.flip &&
                program.sames[(b.at - place(measure.same_)) / sizeof measure.same_[0]] == UsseProgram::Same{false, 0};
        } else {
            stays &= (copy.kernel == arithmetic<Operation::Move, false> ||
                      copy.kernel == arithmetic<Operation::Choose, false>) &&
                     copy.to[0].half == 0 && !a.half && a.keep == ~0u && !a.flip;
        }
        for (std::size_t n = last + 1; stays && n < steps.size(); n++) {
            each_source(steps[n], [&](const From& f) { stays &= !(f.step && f.at == own); });
            for (unsigned k = 0; k < steps[n].stored; k++)
                stays &= steps[n].to[k].at != a.at;
        }
        if (stays) {
            result.at = a.at;
            steps.erase(steps.begin() + static_cast<std::ptrdiff_t>(last));
        }
#endif
    }
}

void UsseMachine::prepare(UsseProgram& program) {
    program.internals = false;
    program.branches = program.marks = false;
    bool changes = false;  // what is the same for all lanes: then it is not looked up before
    for (const UsseInstruction& op : program.instructions) {
        program.branches |= op.operation == UsseInstruction::Operation::Branch;
        program.marks |=
            op.operation == UsseInstruction::Operation::Kill || op.operation == UsseInstruction::Operation::Depth;
        program.internals |= op.target.bank == UsseOperand::Bank::Internal;
        for (const UsseOperand& o : op.source)
            program.internals |= o.bank == UsseOperand::Bank::Internal;
        changes |= op.target.bank == UsseOperand::Bank::Secondary;
    }
    program.eights.clear();
    program.steps.clear();
    program.sames.clear();
    program.results = {};
    program.direct = false;
    if (!changes) {  // on a PC that cannot run them they still tell what the program does
        program.eights.resize(program.instructions.size());
        program.direct = !program.splits && !program.marks;
        for (std::size_t n = 0; n < program.instructions.size(); n++) {
            program.eights[n] = look_up(program, n);
            program.direct &= program.eights[n].kernel && !program.eights[n].apart;
        }
        if (program.direct)
            program.steps = program.eights;
    }
    find_results(program, false);
    if (!eights()) {
        program.eights.clear();
        program.steps.clear();
        program.sames.clear();
        program.direct = false;
        for (UsseProgram::Result& result : program.results)
            result = {.at = result.at, .untouched = result.untouched, .needs_there = result.needs_there};
    }
    program.runs = program.eights.empty() ? nullptr : std::make_shared<UsseRuns>();
}

}  // namespace vitaemu
